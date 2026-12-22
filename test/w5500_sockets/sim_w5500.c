#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uncounted.h"

#include "wizchip_conf.h"
#include "socket.h"
#include "sim_w5500.h"

#define CHECK(x) do { if(!(x)) { fprintf(stderr, "%s:%d: driver broke a rule of the chip: %s\n", __FILE__, __LINE__, #x); abort(); } } while(0)

#define RETRY_MS 12600

typedef struct {
    uint8_t r[0x40];
    uint8_t tx[16384], rx[16384];
    uint16_t una, nxt, max;     // TX: acknowledged, transmitted, handed over by SEND
    uint16_t rd, wr;            // RX: released by RECV, received
    uint16_t wr_reg, rd_reg;    // as written, not yet acted on
    bool send_busy, fin_out, ever_sent, torn;
    uint8_t cr_reads;
    uint16_t segments;
    uint32_t t_send, t_ack, t_progress, t_state;
    peer_t *peer;
} sock_t;

sim_t sim;

static uint8_t common[0x40];
static sock_t s[8];
static uint32_t t_phy;
static struct { bool pending; uint32_t at; uint8_t msg[1100]; uint16_t len; } dhcp_reply;

static unsigned rnd (unsigned n) { return (unsigned)rand() % n; }
static uint16_t tx_size (const sock_t *k) { return k->r[0x1F] * 1024; }
static uint16_t rx_size (const sock_t *k) { return k->r[0x1E] * 1024; }
static bool link_up (void) { return sim.cable && sim.now >= t_phy; }

static void set_sr (sock_t *k, uint8_t sr) { k->r[3] = sr; k->t_state = sim.now; }

static void detach (sock_t *k, bool rst)
{
    if(k->peer) {
        if(rst)
            k->peer->got_rst = true;
        k->peer->sn = -1;
        k->peer = NULL;
    }
}

static void chip_defaults (void)
{
    memset(common, 0, sizeof(common));
    common[0x39] = 4;
    for(int i = 0; i < 8; i++) {
        detach(&s[i], true);
        memset(&s[i], 0, sizeof(sock_t));
        s[i].r[0x1E] = s[i].r[0x1F] = 2;
    }
}

static void dhcp_server (sock_t *k, const uint8_t *m, uint16_t len)
{
    static const uint8_t broadcast[4] = { 255, 255, 255, 255 }, server[4] = { 192, 168, 1, 1 };
    uint8_t type = 0, want = 0;

    if(memcmp(&k->r[0x0C], broadcast, 4)) {
        CHECK(!memcmp(&k->r[0x0C], server, 4));
        sim.dhcp_unicasts++;
    }
    CHECK(len >= 300 && m[0] == 1 && m[236] == 99 && !memcmp(&m[28], &common[9], 6));
    for(uint16_t i = 240; m[i] != 255; i += 2 + m[i + 1]) {
        CHECK(i < len);
        if(m[i] == 53) type = m[i + 2];
        if(m[i] == 50) want = m[i + 5];
    }
    if(type == 1) sim.dhcp_discovers++; else sim.dhcp_requests++;
    if(want == 0) want = m[15];
    if(!sim.dhcp_on)
        return;

    uint8_t *a = dhcp_reply.msg, *o = &a[8 + 240];
    memset(a, 0, sizeof(dhcp_reply.msg));
    memcpy(a, server, 4);
    a[5] = 67;
    memcpy(&a[8], m, 240);
    a[8] = 2;
    a[8 + 16] = 192; a[8 + 17] = 168; a[8 + 18] = 1; a[8 + 19] = sim.dhcp_ip;
    bool nak = type == 3 && (sim.dhcp_nak || want != sim.dhcp_ip);
    *o++ = 53; *o++ = 1; *o++ = type == 1 ? 2 : (nak ? 6 : 5);
    *o++ = 54; *o++ = 4; memcpy(o, server, 4); o += 4;
    *o++ = 1; *o++ = 4; *o++ = 255; *o++ = 255; *o++ = 255; *o++ = 0;
    *o++ = 3; *o++ = 4; memcpy(o, server, 4); o += 4;
    *o++ = 51; *o++ = 4; *o++ = sim.dhcp_lease >> 24; *o++ = sim.dhcp_lease >> 16; *o++ = sim.dhcp_lease >> 8; *o++ = sim.dhcp_lease;
    *o++ = 255;
    dhcp_reply.len = 548; // the largest a server may send unasked
    a[6] = dhcp_reply.len >> 8; a[7] = dhcp_reply.len;
    dhcp_reply.at = sim.now + 3;
    dhcp_reply.pending = true;
    if(type == 3 && !nak) sim.dhcp_acks++;
}

static void command (int sn, uint8_t cmd)
{
    sock_t *k = &s[sn];
    uint8_t sr = k->r[3];

    switch(cmd) {

        case Sn_CR_OPEN:
            CHECK(tx_size(k) && rx_size(k));
            k->una = k->nxt = k->max = k->wr_reg = (uint16_t)rand();
            k->rd = k->wr = k->rd_reg = (uint16_t)rand();
            k->send_busy = k->fin_out = k->ever_sent = false;
            set_sr(k, (k->r[0] & 0xF) == Sn_MR_TCP ? SOCK_INIT : SOCK_UDP);
            break;

        case Sn_CR_LISTEN:
            CHECK(sr == SOCK_INIT);
            set_sr(k, SOCK_LISTEN);
            break;

        case Sn_CR_DISCON:
            if(sr != SOCK_ESTABLISHED && sr != SOCK_CLOSE_WAIT)
                break;
            if(k->una != k->max) {
                sim.lossy_discon++;
                k->nxt = k->max = k->una;
            }
            k->fin_out = true;
            set_sr(k, sr == SOCK_ESTABLISHED ? SOCK_FIN_WAIT : SOCK_LAST_ACK);
            break;

        case Sn_CR_CLOSE:
            if(k->una != k->max && k->peer && !k->peer->vanished)
                sim.lossy_discon++;
            detach(k, !(k->peer && k->peer->got_fin));
            k->una = k->max = k->nxt;
            set_sr(k, SOCK_CLOSED);
            break;

        case Sn_CR_SEND: {
            uint16_t n = k->wr_reg - k->max;
            if(sr == SOCK_UDP) {
                uint8_t m[2048];
                CHECK(n <= tx_size(k));
                for(uint16_t i = 0; i < n; i++)
                    m[i] = k->tx[(uint16_t)(k->max + i) % tx_size(k)];
                k->una = k->nxt = k->max = k->wr_reg;
                k->r[2] |= Sn_IR_SENDOK;
                if(link_up() && k->r[0x11] == 67)
                    dhcp_server(k, m, n);
                break;
            }
            if(sr != SOCK_ESTABLISHED && sr != SOCK_CLOSE_WAIT)
                break;
            CHECK(!k->send_busy);
            CHECK((uint16_t)(k->wr_reg - k->una) <= tx_size(k));
            k->max = k->wr_reg;
            k->send_busy = k->ever_sent = true;
            k->t_send = k->t_progress = sim.now;
            break;
        }

        case Sn_CR_RECV:
            if(sr == SOCK_CLOSED) // the driver has not noticed yet
                break;
            CHECK((uint16_t)(k->rd_reg - k->rd) <= (uint16_t)(k->wr - k->rd));
            k->rd = k->rd_reg;
            break;

        default:
            CHECK(!"known command");
    }
}

static uint16_t fsr (const sock_t *k)
{
    if(k->send_busy && sim.now - k->t_send < sim.fsr_lag)   // not updated yet: looks as if all was acknowledged
        return tx_size(k);
    return tx_size(k) - (uint16_t)(k->max - k->una);
}

static uint8_t reg_read (int sn, uint16_t a)
{
    sock_t *k = &s[sn];
    uint16_t v;

    switch(a) {
        case 0x01:
            if(k->cr_reads) { k->cr_reads--; return 0x40; }
            return 0;
        case 0x20: case 0x21: v = fsr(k); break;
        case 0x24: case 0x25: v = k->max; break;
        case 0x26: case 0x27:
            v = k->wr - k->rd;
            if(a == 0x26)
                k->torn = !k->torn && rnd(20) == 0; // caught mid-update, which the next reading is not
            if(k->torn)
                v ^= 0x0101;
            break;
        case 0x28: case 0x29: v = k->rd; break;
        default: CHECK(a < 0x40); return k->r[a];
    }
    return a & 1 ? v & 0xFF : v >> 8;
}

static void reg_write (int sn, uint16_t a, uint8_t b)
{
    sock_t *k = &s[sn];

    switch(a) {
        case 0x01: k->cr_reads = rnd(4); command(sn, b); break;
        case 0x02: k->r[2] &= ~b; break;
        case 0x03: break;
        case 0x24: k->wr_reg = (k->wr_reg & 0xFF) | (b << 8); break;
        case 0x25: k->wr_reg = (k->wr_reg & 0xFF00) | b; break;
        case 0x28: k->rd_reg = (k->rd_reg & 0xFF) | (b << 8); break;
        case 0x29: k->rd_reg = (k->rd_reg & 0xFF00) | b; break;
        default: CHECK(a < 0x40); k->r[a] = b; break;
    }
}

// ---- SPI: address (2), control (1), data ----

static bool selected;
static unsigned spi_n, cris;
static uint8_t spi_ctl;
static uint16_t spi_addr;

static uint8_t spi_byte (uint8_t out)
{
    uint8_t in = 0;

    CHECK(selected && cris);
    sim.spi_bytes++;

    if(sim.spi_dead)
        return 0xFF;

    switch(spi_n++) {
        case 0: spi_addr = out << 8; break;
        case 1: spi_addr |= out; break;
        case 2: spi_ctl = out; break;
        default: {
            bool write = spi_ctl & 4;
            int block = spi_ctl >> 3, sn = block >> 2;
            sock_t *k = &s[sn];
            switch(block & 3) {
                case 0:
                    CHECK(block == 0);
                    if(!write) {
                        in = common[spi_addr];
                        if(spi_addr == 0x17) {
                            in = 0;
                            for(int i = 0; i < 8; i++)
                                in |= (s[i].r[2] & s[i].r[0x2C]) ? 1 << i : 0;
                        } else if(spi_addr == 0x2E)
                            in = 0xB8 | link_up();
                    } else if(spi_addr == 0 && (out & 0x80))
                        chip_defaults();
                    else if(spi_addr == 0x2E) {
                        if(!(out & 0x80))
                            t_phy = sim.now + 100;
                    } else {
                        CHECK(spi_addr < 0x39);
                        common[spi_addr] = out;
                    }
                    break;
                case 1:
                    if(write) reg_write(sn, spi_addr, out); else in = reg_read(sn, spi_addr);
                    break;
                case 2:
                    CHECK(write);
                    CHECK((uint16_t)(spi_addr - k->una) < tx_size(k) || k->r[3] == SOCK_UDP || k->r[3] == SOCK_CLOSED);
                    k->tx[spi_addr % tx_size(k)] = out;
                    break;
                case 3:
                    CHECK(!write);
                    CHECK((uint16_t)(spi_addr - k->rd) < (uint16_t)(k->wr - k->rd));
                    in = k->rx[spi_addr % rx_size(k)];
                    break;
            }
            spi_addr++;
        }
    }

    return in;
}

static void cs_on (void) { CHECK(!selected); selected = true; spi_n = 0; sim.spi_frames++; }
static void cs_off (void) { selected = false; }
static void cris_in (void) { cris++; }
static void cris_out (void) { cris--; }
static uint8_t rb (void) { return spi_byte(0xFF); }
static void wb (uint8_t b) { spi_byte(b); }
static void rburst (uint8_t *p, uint16_t n) { while(n--) *p++ = spi_byte(0xFF); }
static void wburst (uint8_t *p, uint16_t n) { while(n--) spi_byte(*p++); }

void sim_attach (void)
{
    reg_wizchip_cris_cbfunc(cris_in, cris_out);
    reg_wizchip_cs_cbfunc(cs_on, cs_off);
    reg_wizchip_spi_cbfunc(rb, wb);
    reg_wizchip_spiburst_cbfunc(rburst, wburst);
}

void sim_power_cycle (void)
{
    chip_defaults();
}

void sim_init (void)
{
    memset(&sim, 0, sizeof(sim));
    memset(&dhcp_reply, 0, sizeof(dhcp_reply));
    memset(s, 0, sizeof(s));
    t_phy = 0;
    sim.now = 1000;
    sim.cable = sim.dhcp_on = true;
    sim.dhcp_lease = 86400;
    sim.dhcp_ip = 112;
    chip_defaults();
}

// ---- the cable ----

void sim_connect (peer_t *p, uint16_t port)
{
    p->sn = -1;
    p->refused = p->connected = p->got_fin = p->got_rst = p->sent_fin = false;
    p->out_pos = p->in_len = 0;

    if(link_up()) for(int i = 0; i < 8; i++) {
        sock_t *k = &s[i];
        if(k->r[3] == SOCK_LISTEN && ((k->r[4] << 8) | k->r[5]) == port) {
            CHECK(k->peer == NULL);
            k->peer = p;
            p->sn = i;
            set_sr(k, SOCK_SYNRECV);
            k->r[0x0C] = 192; k->r[0x0D] = 168; k->r[0x0E] = 1; k->r[0x0F] = 50;
            k->r[0x10] = 0xC0; k->r[0x11] = 1;
            return;
        }
    }
    p->refused = true;
}

void sim_peer_reset (peer_t *p)
{
    if(p->sn >= 0) {
        sock_t *k = &s[p->sn];
        set_sr(k, SOCK_CLOSED);
        k->una = k->nxt = k->max;
        k->r[2] |= Sn_IR_DISCON;
        detach(k, false);
    }
}

void sim_peer_free (peer_t *p)
{
    if(p->sn >= 0)
        sim_peer_reset(p);
    free(p->in);
    memset(p, 0, sizeof(peer_t));
    p->sn = -1;
}

static void dead_peer (sock_t *k)
{
    bool waiting = k->una != k->max || k->fin_out,
         keepalive = k->r[0x2F] && k->ever_sent && sim.now - k->t_progress >= k->r[0x2F] * 5000u + RETRY_MS;

    if((waiting && sim.now - k->t_progress >= RETRY_MS) || keepalive) {
        k->una = k->max;
        k->r[2] |= Sn_IR_TIMEOUT;
        detach(k, true);
        set_sr(k, SOCK_CLOSED);
    }
}

static void sock_step (sock_t *k)
{
    peer_t *p = k->peer;
    uint8_t sr = k->r[3];
    unsigned n;

    if(sr == SOCK_TIME_WAIT && sim.now - k->t_state >= 200) {
        detach(k, false);
        set_sr(k, SOCK_CLOSED);
        return;
    }
    if(p == NULL)
        return;
    if(!link_up() || p->vanished) {
        dead_peer(k);
        return;
    }
    if(sr == SOCK_SYNRECV) {
        set_sr(k, SOCK_ESTABLISHED);
        k->r[2] |= Sn_IR_CON;
        k->t_progress = sim.now;
        p->connected = true;
        return;
    }

    n = (uint16_t)(k->max - k->nxt);
    if(n > p->rate_in)
        n = p->rate_in;
    if(n) {
        if(p->in_len + n > p->in_cap)
            p->in = realloc(p->in, p->in_cap = (p->in_len + n) * 2);
        if(k->nxt == k->una) {
            k->t_ack = sim.now + (p->delayed_ack ? p->delayed_ack : p->ack_delay);
            k->segments = 0;
        }
        if((k->segments += (n + 1459) / 1460) >= 2 && p->delayed_ack)
            k->t_ack = sim.now;
        while(n--)
            p->in[p->in_len++] = k->tx[k->nxt++ % tx_size(k)];
        k->t_progress = sim.now;
    }
    if(k->una != k->nxt && (int32_t)(sim.now - k->t_ack) >= 0) {
        k->una = k->nxt;
        k->t_progress = sim.now;
    }
    if(k->send_busy && (sim.sendok_on_transmit ? k->nxt : k->una) == k->max) {
        k->send_busy = false;
        k->r[2] |= Sn_IR_SENDOK;
    }

    if(sr == SOCK_ESTABLISHED || sr == SOCK_FIN_WAIT) {
        n = rx_size(k) - (uint16_t)(k->wr - k->rd);
        unsigned most = p->out_pos < p->head ? p->head - p->out_pos : p->rate_out;
        if(n > most)
            n = most;
        if(n > p->out_len - p->out_pos)
            n = p->out_len - p->out_pos;
        if(n) {
            while(n--)
                k->rx[k->wr++ % rx_size(k)] = p->out[p->out_pos++];
            k->r[2] |= Sn_IR_RECV;
            k->t_progress = sim.now;
        }
        if(p->fin_after_out && !p->sent_fin && p->out_pos == p->out_len) {
            p->sent_fin = true;
            k->r[2] |= Sn_IR_DISCON;
            set_sr(k, sr == SOCK_ESTABLISHED ? SOCK_CLOSE_WAIT : SOCK_TIME_WAIT);
            return;
        }
    }

    if(k->fin_out && k->una == k->max) {
        p->got_fin = true;
        if(sr == SOCK_LAST_ACK) {
            detach(k, false);
            set_sr(k, SOCK_CLOSED);
        } else if(sr == SOCK_FIN_WAIT && !p->stubborn && p->out_pos == p->out_len) {
            p->sent_fin = true;
            set_sr(k, SOCK_TIME_WAIT);
        }
    }
}

void sim_step (void)
{
    sim.now++;

    for(int i = 0; i < 8; i++) {
        if((s[i].r[0] & 0xF) == Sn_MR_TCP)
            sock_step(&s[i]);
    }

    if(dhcp_reply.pending && (int32_t)(sim.now - dhcp_reply.at) >= 0) {
        sock_t *k = &s[1];
        dhcp_reply.pending = false;
        if(link_up() && k->r[3] == SOCK_UDP && rx_size(k) - (uint16_t)(k->wr - k->rd) >= dhcp_reply.len + 8) {
            for(uint16_t i = 0; i < dhcp_reply.len + 8; i++)
                k->rx[k->wr++ % rx_size(k)] = dhcp_reply.msg[i];
            k->r[2] |= Sn_IR_RECV;
        }
    }
}

int sim_listening (uint16_t port)
{
    int n = 0;

    for(int i = 0; i < 8; i++)
        n += s[i].r[3] == SOCK_LISTEN && ((s[i].r[4] << 8) | s[i].r[5]) == port;

    return n;
}

uint8_t sim_sr (int sn)
{
    return s[sn].r[3];
}
