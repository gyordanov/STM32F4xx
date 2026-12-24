/*
  w5500_tcp.c - lwIP's raw TCP (and the little UDP grblHAL needs) on the W5500's own sockets

  Part of grblHAL driver for STM32F4xx

  Provides the tcp_...() functions that networking/httpd.c, telnetd.c and websocketd.c call, in place of lwIP's.
  Data goes straight between the servers and the chip's buffers: nothing is queued in RAM.

  Everything runs in the foreground, from the 1 ms task in w5500_net.c. The API functions never call back, except
  tcp_abort() which calls the error callback as lwIP's does.

  grblHAL is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  grblHAL is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with grblHAL. If not, see <http://www.gnu.org/licenses/>.
*/

#if NET_W5500_SOCKETS

#include "driver.h"

#include <string.h>

#include "lwip/opt.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"

#include "wizchip_conf.h"
#include "socket.h"
#include "w5500_tcp.h"

#include "grbl/state_machine.h"

#if _WIZCHIP_ != 5500
#error "NET_W5500_SOCKETS needs a W5500"
#endif

#if LWIP_ALTCP
#error "NET_W5500_SOCKETS needs LWIP_ALTCP off: the servers' altcp_...() calls must be lwIP's macros for tcp_...()"
#endif

#define CMD_SPINS       100     // the chip takes a command within microseconds
#define HOUSEKEEPING_MS 50      // how often a quiet connection is looked at anyway
#define POLL_UNIT_MS    500     // tcp_poll()'s interval counts these, as in lwIP
#define FSR_SETTLED_MS  100     // the chip's free space is believed after this long even without a SENDOK
#define REFUSED_MS      20      // before data a server refused is offered again
#define FIN_HOLD_MS     2000    // how long a server may leave data untaken after the peer has closed
#define CLOSE_STALL_MS  10000   // closing: the peer may go this long without acknowledging any of the remaining data
#define FIN_WAIT_MS     1000    // our FIN is out: how long the peer may keep its side open
#define ABORT_MS        20      // for the FIN that stands in for a RST to get out
#define IDLE_MS         100     // a kept-alive connection this idle may be closed to have a socket listening
#define HTTP_BUSY_MS    20      // machine busy: one HTTP connection is served, then none for this long
#define KEEPALIVE_5S    2       // x 5 s without traffic, then the chip checks that the peer is there
#define WS_RESERVE      256     // room only tcp_write() knows of: websocketd drops a pong or short frame that does not fit
#define RETRIES         5       // retransmissions, 200 ms doubling: a dead peer is noticed in about 13 s

// Two full segments get an acknowledge at once, an odd small one waits for the peer's delayed-ACK timer.
#define SEND_UNIT (2 * TCP_MSS)

typedef enum {
    Conn_Closed = 0,
    Conn_Listen,
    Conn_Open,
    Conn_Closing,   // closed by the server, data left to deliver
    Conn_Fin,       // our FIN is out
    Conn_Aborted
} conn_state_t;

typedef struct {
    struct tcp_pcb pcb;
    uint8_t sn;
    net_service_t service;
    uint16_t tx_size, rx_size;
    conn_state_t state;
    bool app;           // the pcb is the server's: callbacks may be made
    bool busy;          // in one of its callbacks
    bool sending;       // a SEND command is not reported complete
    bool rx_look;       // there may be received data that no interrupt will tell of
    bool rx_last;       // the last thing that happened was that data came in
    bool fin_told;
    uint16_t tx_wr;     // the chip's send pointer: end of the data handed over with SEND
    uint16_t unsent;    // in the chip's buffer beyond tx_wr
    uint16_t inflight;  // handed over and not acknowledged
    uint16_t reserve;   // free space tcp_sndbuf() does not tell of
    uint16_t acked;     // acknowledged, the server not told yet
    uint16_t rx_rd;     // the chip's receive pointer
    uint16_t unrecved;  // given to the server, which has not called tcp_recved() for it
    uint32_t t_send, t_rx, t_state;
} conn_t;

#define PLAN_TX(sn, svc, tx, rx) tx,
#define PLAN_RX(sn, svc, tx, rx) rx,
#define PLAN_TX_SUM(sn, svc, tx, rx) + tx
#define PLAN_RX_SUM(sn, svc, tx, rx) + rx
#define PLAN_TCP(sn, svc, tx, rx) + (svc != NetSvc_Unused && svc != NetSvc_Dhcp)
#define PLAN_SOCKET(sn, svc, tx, rx) { sn, svc, tx * 1024, rx * 1024 },

#define N_CONNS (0 W5500_SOCKET_PLAN(PLAN_TCP))
#define N_LISTENERS 3

_Static_assert(0 W5500_SOCKET_PLAN(PLAN_TX_SUM) <= 16, "the W5500 has 16 KB of send buffer");
_Static_assert(0 W5500_SOCKET_PLAN(PLAN_RX_SUM) <= 16, "the W5500 has 16 KB of receive buffer");

const uint8_t w5500_socket_memory[2][8] = { { W5500_SOCKET_PLAN(PLAN_TX) }, { W5500_SOCKET_PLAN(PLAN_RX) } };

static const struct {
    uint8_t sn;
    net_service_t service;
    uint16_t tx_size, rx_size;
} plan[8] = { W5500_SOCKET_PLAN(PLAN_SOCKET) };

w5500_tcp_stats_t w5500_tcp_stats;

static conn_t conns[N_CONNS];
static struct tcp_pcb listeners[N_LISTENERS]; // state CLOSED: free or being set up, told apart by prio
static uint16_t service_port[NetSvc_N];
static uint8_t udp_sn;
static struct udp_pcb udp_server;

// ---- the chip ----

static inline uint32_t ms (void)
{
    return hal.get_elapsed_ticks();
}

static bool command (uint8_t sn, uint8_t cmd)
{
    uint_fast8_t spins = CMD_SPINS;

    setSn_CR(sn, cmd);

    do {
        uint8_t cr = getSn_CR(sn);
        if(cr == 0)
            return true;
        if(cr == 0xFF) // SPI failure: every further read would be a time-out too
            break;
    } while(--spins);

    w5500_tcp_stats.cmd_stuck++;

    return false;
}

// The chip updates its 16-bit registers a byte at a time: good when read twice the same.
static bool read16 (uint32_t reg, uint16_t *value)
{
    uint8_t b[2];
    uint32_t v, last = UINT32_MAX;
    uint_fast8_t tries = 4;

    do {
        WIZCHIP_READ_BUF(reg, b, 2);
        v = (b[0] << 8) | b[1];
        if(v == last) {
            *value = (uint16_t)v;
            return true;
        }
        last = v;
    } while(--tries);

    return false;
}

static void write16 (uint32_t reg, uint16_t value)
{
    uint8_t b[2] = { value >> 8, value & 0xFF };

    WIZCHIP_WRITE_BUF(reg, b, 2);
}

// The chip wraps the 16-bit pointers inside the socket's buffer itself.
static void buffer_write (uint8_t sn, uint16_t ptr, const void *data, uint16_t len)
{
    WIZCHIP_WRITE_BUF(((uint32_t)ptr << 8) + (WIZCHIP_TXBUF_BLOCK(sn) << 3), (uint8_t *)data, len);
}

static void buffer_read (uint8_t sn, uint16_t ptr, void *data, uint16_t len)
{
    WIZCHIP_READ_BUF(((uint32_t)ptr << 8) + (WIZCHIP_RXBUF_BLOCK(sn) << 3), data, len);
}

static uint8_t take_interrupts (uint8_t sn)
{
    uint8_t ir = getSn_IR(sn);

    if(ir)
        setSn_IR(sn, ir);

    return ir;
}

// ---- connections ----

static conn_t *conn_of (const struct tcp_pcb *pcb)
{
    for(uint_fast8_t i = 0; i < N_CONNS; i++) {
        if(pcb == &conns[i].pcb)
            return conns[i].app ? &conns[i] : NULL;
    }

    return NULL;
}

static struct tcp_pcb *listener_of (net_service_t service)
{
    for(uint_fast8_t i = 0; i < N_LISTENERS; i++) {
        if(listeners[i].state == LISTEN && listeners[i].local_port == service_port[service])
            return &listeners[i];
    }

    return NULL;
}

static uint16_t tx_free (const conn_t *c)
{
    return c->tx_size - c->unsent - c->inflight;
}

static void tell_free (conn_t *c)
{
    uint16_t free = tx_free(c);

    c->pcb.snd_buf = free > c->reserve ? free - c->reserve : 0;
    c->pcb.snd_queuelen = 0;
}

static void set_state (conn_t *c, conn_state_t state)
{
    c->state = state;
    c->t_state = ms();
}

static void release (conn_t *c)
{
    c->app = false;
    c->pcb.state = CLOSED;
    if(c->pcb.refused_data) {
        pbuf_free(c->pcb.refused_data);
        c->pcb.refused_data = NULL;
    }
}

static void conn_listen (conn_t *c)
{
    struct tcp_pcb *listener = listener_of(c->service);

    if(getSn_SR(c->sn) != SOCK_CLOSED)
        command(c->sn, Sn_CR_CLOSE);

    set_state(c, Conn_Closed);

    if(listener == NULL)
        return;

    setSn_IR(c->sn, 0xFF);
    setSn_MR(c->sn, Sn_MR_TCP | Sn_MR_ND);
    setSn_PORT(c->sn, listener->local_port);
    setSn_IMR(c->sn, (Sn_IR_CON | Sn_IR_DISCON | Sn_IR_RECV | Sn_IR_TIMEOUT | Sn_IR_SENDOK));
    setSn_KPALVTR(c->sn, KEEPALIVE_5S);

    if(!command(c->sn, Sn_CR_OPEN))
        return;

    uint_fast8_t spins = CMD_SPINS;
    while(getSn_SR(c->sn) == SOCK_CLOSED && --spins);

    if(getSn_SR(c->sn) == SOCK_INIT && command(c->sn, Sn_CR_LISTEN))
        set_state(c, Conn_Listen);
}

// Counts what the peer has acknowledged; the server is told later, from conn_run().
static void tx_refresh (conn_t *c)
{
    uint16_t fsr, used;
    bool settled = !c->sending || ms() - c->t_send >= FSR_SETTLED_MS;

    if(c->inflight == 0 || !settled || !read16(Sn_TX_FSR(c->sn), &fsr) || fsr > c->tx_size)
        return;

    if((used = c->tx_size - fsr) < c->inflight) {
        uint16_t acked = c->inflight - used;
        c->inflight = used;
        c->acked += acked;
        tell_free(c);
        c->t_state = ms();
    }

    if(c->inflight == 0)
        c->sending = false;
}

// The chip takes a SEND only when the one before is complete.
static void tx_send (conn_t *c)
{
    uint16_t len = c->unsent;

    if(len == 0 || c->sending)
        return;

    if(len > SEND_UNIT)
        len -= len % SEND_UNIT;

    c->tx_wr += len;
    write16(Sn_TX_WR(c->sn), c->tx_wr);
    c->sending = true;
    c->t_send = ms();
    c->unsent -= len;
    c->inflight += len;
    command(c->sn, Sn_CR_SEND);
}

static void rx_release (conn_t *c, uint16_t len)
{
    c->rx_rd += len;
    write16(Sn_RX_RD(c->sn), c->rx_rd);
    command(c->sn, Sn_CR_RECV);
}

static struct pbuf *rx_take (conn_t *c, uint16_t avail)
{
    struct pbuf *p;
    // Whole for websocketd, which has trouble with some frames that come in parts: only the peer's segments may split them.
    uint16_t len = c->service == NetSvc_Websocket ? avail : LWIP_MIN(avail, TCP_MSS);

    // One byte more, for a terminator: httpd searches the request with string functions.
    while((p = pbuf_alloc(PBUF_RAW, len + 1, PBUF_RAM)) == NULL && len > 128)
        len /= 2;

    if(p) {
        p->len = p->tot_len = len;
        buffer_read(c->sn, c->rx_rd, p->payload, len);
        ((uint8_t *)p->payload)[len] = '\0';
    } else
        w5500_tcp_stats.no_mem++;

    return p;
}

static void conn_lost (conn_t *c, err_t err)
{
    tcp_err_fn errf = c->pcb.errf;
    void *arg = c->pcb.callback_arg;

    release(c);
    set_state(c, Conn_Closed);

    if(errf)
        errf(arg, err);
}

static void give (conn_t *c, struct pbuf *p)
{
    err_t err;

    c->pcb.refused_data = NULL;
    c->t_rx = ms();

    if(c->pcb.recv == NULL) {
        if(p) {
            tcp_recved(&c->pcb, p->tot_len);
            pbuf_free(p);
        } else
            tcp_close(&c->pcb);
        return;
    }

    c->busy = true;
    err = c->pcb.recv(c->pcb.callback_arg, &c->pcb, p, ERR_OK);
    c->busy = false;

    if(p && err != ERR_OK && err != ERR_ABRT && c->app)
        c->pcb.refused_data = p;
}

// One buffer at a time: the next is read when the server has called tcp_recved() for all of the last.
// Until then the data stays in the chip and closes the peer's window.
static void conn_receive (conn_t *c, uint8_t sr)
{
    bool empty = false;
    struct pbuf *p = c->pcb.refused_data;

    if(p) {
        if(ms() - c->t_rx < REFUSED_MS)
            return;
    } else if(c->unrecved == 0) {

        uint16_t avail;

        if(!read16(Sn_RX_RSR(c->sn), &avail) || avail > c->rx_size)
            return;

        if((c->rx_look = !(empty = avail == 0)) && (p = rx_take(c, avail))) {
            c->unrecved = p->len;
            c->rx_last = true;
        }
    }

    if(p)
        give(c, p);
    else if(sr == SOCK_CLOSE_WAIT && !c->fin_told && (empty || ms() - c->t_rx >= FIN_HOLD_MS)) {
        c->fin_told = true;
        give(c, NULL);
    }
}

static void conn_run (conn_t *c, uint8_t sr, bool timeout)
{
    if(sr == SOCK_CLOSED) {
        conn_lost(c, timeout ? ERR_ABRT : ERR_RST);
        return;
    }

    if(sr != SOCK_ESTABLISHED && sr != SOCK_CLOSE_WAIT)
        return;

    tx_refresh(c);

    if(c->acked) {
        uint16_t acked = c->acked;
        c->acked = 0;
        c->rx_last = false;
        if(c->pcb.sent) {
            c->busy = true;
            c->pcb.sent(c->pcb.callback_arg, &c->pcb, acked);
            c->busy = false;
        }
    }

    if(c->app)
        conn_receive(c, sr);

    if(c->app)
        tx_send(c);
}

static void conn_accept (conn_t *c)
{
    err_t err = ERR_VAL;
    struct tcp_pcb *listener = listener_of(c->service);
    tcp_accept_fn accept;
    uint8_t ip[4];

    memset(&c->pcb, 0, sizeof(struct tcp_pcb));
    c->app = c->sending = c->fin_told = c->rx_last = false;
    c->unsent = c->inflight = c->acked = c->unrecved = 0;

    if(listener == NULL || !read16(Sn_TX_WR(c->sn), &c->tx_wr) || !read16(Sn_RX_RD(c->sn), &c->rx_rd)) {
        conn_listen(c);
        return;
    }

    getSIPR(ip);
    IP4_ADDR(ip_2_ip4(&c->pcb.local_ip), ip[0], ip[1], ip[2], ip[3]);
    getSn_DIPR(c->sn, ip);
    IP4_ADDR(ip_2_ip4(&c->pcb.remote_ip), ip[0], ip[1], ip[2], ip[3]);
    c->pcb.remote_port = getSn_DPORT(c->sn);
    c->pcb.local_port = listener->local_port;
    c->pcb.callback_arg = listener->callback_arg;
    c->pcb.prio = listener->prio;
    c->pcb.mss = TCP_MSS;
    tell_free(c);
    c->pcb.state = ESTABLISHED;
    c->t_rx = ms();
    c->rx_look = c->app = true;
    set_state(c, Conn_Open);

    if((accept = listener->connected)) {
        c->busy = true;
        err = accept(listener->callback_arg, &c->pcb, ERR_OK);
        c->busy = false;
    }

    if(err != ERR_OK && c->app)
        tcp_abort(&c->pcb);
}

static void force_listen (conn_t *c)
{
    w5500_tcp_stats.forced++;
    conn_listen(c);
}

// What the peer still sends is dropped: its FIN comes after that data.
static void rx_drop (conn_t *c)
{
    uint16_t avail;

    if(read16(Sn_RX_RSR(c->sn), &avail) && avail && avail <= c->rx_size)
        rx_release(c, avail);
}

static void conn_service (conn_t *c)
{
    uint8_t ir = take_interrupts(c->sn), sr = getSn_SR(c->sn);

    if(ir & Sn_IR_SENDOK)
        c->sending = false;

    switch(c->state) {

        case Conn_Closed:
            conn_listen(c);
            break;

        case Conn_Listen:
            if(sr == SOCK_ESTABLISHED || sr == SOCK_CLOSE_WAIT) {
                conn_accept(c);
                if(c->app)
                    conn_run(c, sr, false);
            } else if(sr == SOCK_CLOSED)
                conn_listen(c);
            break;

        case Conn_Open:
            conn_run(c, sr, !!(ir & Sn_IR_TIMEOUT));
            break;

        case Conn_Closing:
            if(sr == SOCK_CLOSED)
                conn_listen(c);
            else {
                rx_drop(c);
                tx_refresh(c);
                tx_send(c);
                if(c->unsent + c->inflight == 0) {
                    command(c->sn, Sn_CR_DISCON);
                    set_state(c, Conn_Fin);
                } else if(ms() - c->t_state >= CLOSE_STALL_MS)
                    force_listen(c);
            }
            break;

        case Conn_Fin:
            if(sr == SOCK_CLOSED || sr == SOCK_TIME_WAIT)
                conn_listen(c);
            else if(ms() - c->t_state >= FIN_WAIT_MS)
                force_listen(c);
            else
                rx_drop(c);
            break;

        case Conn_Aborted:
            if(sr == SOCK_CLOSED || sr == SOCK_TIME_WAIT || ms() - c->t_state >= ABORT_MS)
                conn_listen(c);
            break;
    }
}

// The chip has no backlog: with no socket listening a new client is refused. httpd marks a connection it only keeps
// for a further request by turning Nagle off; the longest idle of those gives way.
static void keep_one_listening (net_service_t service)
{
    conn_t *idle = NULL;
    uint16_t avail;
    uint32_t now = ms();

    for(uint_fast8_t i = 0; i < N_CONNS; i++) {

        conn_t *c = &conns[i];

        if(c->service != service)
            continue;

        if(c->state != Conn_Open)
            return;

        if(tcp_nagle_disabled(&c->pcb) && c->unsent + c->inflight + c->unrecved == 0 && !c->rx_last && !c->fin_told &&
            now - c->t_state >= IDLE_MS && (idle == NULL || now - c->t_state > now - idle->t_state))
            idle = c;
    }

    if(idle && read16(Sn_RX_RSR(idle->sn), &avail) && avail == 0) {
        w5500_tcp_stats.reclaimed++;
        idle->fin_told = true;
        give(idle, NULL);
    }
}

// Not kept waiting for the SD card while several HTTP connections read or write files: realtime commands come this way.
static void streams_first (void)
{
    for(uint_fast8_t i = 0; i < N_CONNS; i++) {
        if(conns[i].service != NetSvc_Http && conns[i].state == Conn_Open)
            conn_service(&conns[i]);
    }
}

static bool wants_service (conn_t *c, uint8_t sir)
{
    return (sir & (1 << c->sn)) || c->unsent || c->inflight || c->acked || c->state > Conn_Open ||
            (c->state == Conn_Closed && listener_of(c->service)) ||
            (c->state == Conn_Open && c->rx_look && c->unrecved == 0);
}

// A web page may take its time while the machine works: one step of one request, reading or writing the SD card for a
// few ms, then a pause. Returns the connection to serve in this poll, NULL for none. Telnet and websocket are not held
// back, they carry the commands that stop the machine.
static conn_t *http_turn (uint8_t sir, bool house)
{
    static uint32_t t_last;
    static uint_fast8_t last;

    if(ms() - t_last < HTTP_BUSY_MS)
        return NULL;

    for(uint_fast8_t k = 1; k <= N_CONNS; k++) {

        conn_t *c = &conns[(last + k) % N_CONNS];

        if(c->service == NetSvc_Http && (house || wants_service(c, sir))) {
            last = c - conns;
            t_last = ms();
            return c;
        }
    }

    return NULL;
}

static bool machine_busy (void)
{
    return !(state_get() == STATE_IDLE || (state_get() & (STATE_ALARM|STATE_ESTOP|STATE_SLEEP|STATE_CHECK_MODE))) ||
            sys.tool_change_macro;
}

void w5500_tcp_poll (bool link_up)
{
    static uint32_t t_house, t_timer;

    uint32_t now = ms(), t_streams = now;
    uint8_t sir = getSIR();
    bool house = now - t_house >= HOUSEKEEPING_MS, timer = now - t_timer >= POLL_UNIT_MS;

    if(sir == 0xFF) // SPI failure: the UDP socket's interrupts are masked
        return;

    if(house)
        t_house = now;
    if(timer)
        t_timer = now;

    bool busy = machine_busy();
    conn_t *http = busy ? http_turn(sir, house) : NULL;

    for(uint_fast8_t i = 0; i < N_CONNS; i++) {

        conn_t *c = &conns[i];

        if(!link_up && (c->state == Conn_Closing || c->state == Conn_Fin))
            force_listen(c);
        else if(busy && c->service == NetSvc_Http ? c == http : (house || wants_service(c, sir)))
            conn_service(c);

        if(link_up && ms() != t_streams) {
            t_streams = ms();
            streams_first();
        }

        if(timer && c->app && ++c->pcb.polltmr >= c->pcb.pollinterval) {
            c->pcb.polltmr = 0;
            if(c->pcb.poll) {
                c->busy = true;
                c->pcb.poll(c->pcb.callback_arg, &c->pcb);
                c->busy = false;
                if(c->app)
                    tx_send(c);
            }
        }
    }

    if(house)
        keep_one_listening(NetSvc_Http);
}

void w5500_tcp_pump (net_service_t service)
{
    for(uint_fast8_t i = 0; i < N_CONNS; i++) {

        conn_t *c = &conns[i];

        if(c->service != service || c->state != Conn_Open)
            continue;

        if(!c->busy)
            conn_service(c);
        else {
            if(getSn_IR(c->sn) & Sn_IR_SENDOK) {
                setSn_IR(c->sn, Sn_IR_SENDOK);
                c->sending = false;
            }
            tx_refresh(c);
            tx_send(c);
        }
    }
}

bool w5500_tcp_busy (net_service_t service)
{
    for(uint_fast8_t i = 0; i < N_CONNS; i++) {
        if(conns[i].service == service && conns[i].busy)
            return true;
    }

    return false;
}

void w5500_tcp_drop_all (void)
{
    for(uint_fast8_t i = 0; i < N_CONNS; i++) {
        if(conns[i].app)
            tcp_abort(&conns[i].pcb);
    }
}

void w5500_tcp_reset (void)
{
    uint_fast8_t n = 0;

    for(uint_fast8_t i = 0; i < 8; i++) {

        if(plan[i].service == NetSvc_Dhcp)
            udp_sn = plan[i].sn;

        else if(plan[i].service != NetSvc_Unused) {

            conn_t *c = &conns[n++];

            if(c->app)
                conn_lost(c, ERR_ABRT);

            c->sn = plan[i].sn;
            c->service = plan[i].service;
            c->tx_size = plan[i].tx_size;
            c->rx_size = plan[i].rx_size;
            c->reserve = plan[i].service == NetSvc_Websocket ? WS_RESERVE : 0;
            c->unsent = c->inflight = c->acked = 0;
            set_state(c, Conn_Closed);
        }
    }
}

void w5500_tcp_chip_setup (void)
{
    setSIMR(0); // polled: the chip's interrupt pin stays quiet
    setRCR(RETRIES);
}

void w5500_tcp_set_port (net_service_t service, uint16_t port)
{
    service_port[service] = port;
}

// ---- lwIP's raw TCP API ----

struct tcp_pcb *tcp_new_ip_type (u8_t type)
{
    LWIP_UNUSED_ARG(type);

    for(uint_fast8_t i = 0; i < N_LISTENERS; i++) {
        if(listeners[i].prio == 0) {
            memset(&listeners[i], 0, sizeof(struct tcp_pcb));
            listeners[i].prio = TCP_PRIO_NORMAL;
            return &listeners[i];
        }
    }

    return NULL;
}

struct tcp_pcb *tcp_new (void)
{
    return tcp_new_ip_type(IPADDR_TYPE_V4);
}

err_t tcp_bind (struct tcp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port)
{
    LWIP_UNUSED_ARG(ipaddr);

    if(pcb == NULL)
        return ERR_ARG;

    for(uint_fast8_t i = 0; i < N_LISTENERS; i++) {
        if(listeners[i].state == LISTEN && listeners[i].local_port == port)
            return ERR_USE;
    }

    pcb->local_port = port;

    return ERR_OK;
}

struct tcp_pcb *tcp_listen_with_backlog (struct tcp_pcb *pcb, u8_t backlog)
{
    LWIP_UNUSED_ARG(backlog);

    if(pcb)
        pcb->state = LISTEN; // the sockets are opened from w5500_tcp_poll()

    return pcb;
}

void tcp_accept (struct tcp_pcb *pcb, tcp_accept_fn accept)
{
    if(pcb)
        pcb->connected = accept; // unused in a listener, and of the same type
}

void tcp_arg (struct tcp_pcb *pcb, void *arg)
{
    if(pcb)
        pcb->callback_arg = arg;
}

void tcp_recv (struct tcp_pcb *pcb, tcp_recv_fn recv)
{
    if(pcb)
        pcb->recv = recv;
}

void tcp_sent (struct tcp_pcb *pcb, tcp_sent_fn sent)
{
    if(pcb)
        pcb->sent = sent;
}

void tcp_err (struct tcp_pcb *pcb, tcp_err_fn err)
{
    if(pcb)
        pcb->errf = err;
}

void tcp_poll (struct tcp_pcb *pcb, tcp_poll_fn poll, u8_t interval)
{
    if(pcb) {
        pcb->poll = poll;
        pcb->pollinterval = interval;
    }
}

void tcp_setprio (struct tcp_pcb *pcb, u8_t prio)
{
    if(pcb)
        pcb->prio = LWIP_MAX(prio, 1);
}

// The servers may acknowledge data twice (httpd does, for a POST): anything beyond what they were given is ignored.
void tcp_recved (struct tcp_pcb *pcb, u16_t len)
{
    conn_t *c = conn_of(pcb);

    if(c && (len = LWIP_MIN(len, c->unrecved))) {
        c->unrecved -= len;
        c->t_rx = ms();
        c->rx_look = true;
        rx_release(c, len);
    }
}

// All or nothing, and copied into the chip at once whatever the flags say. A queue length at its limit after ERR_MEM
// tells the servers to wait instead of trying a smaller piece: telnetd loses a character after a partial write.
err_t tcp_write (struct tcp_pcb *pcb, const void *data, u16_t len, u8_t flags)
{
    conn_t *c = conn_of(pcb);

    LWIP_UNUSED_ARG(flags);

    if(c == NULL)
        return ERR_CONN;

    // httpd does this when it had no memory for its file buffer; it gives the connection up after a few retries.
    if(data == NULL && len)
        return ERR_ARG;

    if(len > tx_free(c)) {
        pcb->snd_queuelen = TCP_SND_QUEUELEN;
        return ERR_MEM;
    }

    if(len) {
        buffer_write(c->sn, c->tx_wr + c->unsent, data, len);
        c->unsent += len;
        c->rx_last = false;
        tell_free(c);
    }

    return ERR_OK;
}

err_t tcp_output (struct tcp_pcb *pcb)
{
    conn_t *c = conn_of(pcb);

    if(c)
        tx_send(c);

    return c ? ERR_OK : ERR_CONN;
}

static bool listener_close (struct tcp_pcb *pcb)
{
    if(pcb < listeners || pcb >= &listeners[N_LISTENERS])
        return false;

    net_service_t service = NetSvc_Unused;

    for(uint_fast8_t i = 0; i < N_CONNS; i++) {
        if(listener_of(conns[i].service) == pcb)
            service = conns[i].service;
    }

    memset(pcb, 0, sizeof(struct tcp_pcb));

    for(uint_fast8_t i = 0; service != NetSvc_Unused && i < N_CONNS; i++) {
        if(conns[i].service == service && conns[i].state == Conn_Listen)
            conn_listen(&conns[i]);
    }

    return true;
}

// Always succeeds: what is in the chip's buffer is delivered from w5500_tcp_poll(), then the FIN.
err_t tcp_close (struct tcp_pcb *pcb)
{
    conn_t *c;

    if(!listener_close(pcb) && (c = conn_of(pcb))) {
        release(c);
        set_state(c, Conn_Closing);
        tx_send(c);
    }

    return ERR_OK;
}

// The chip cannot send a RST: the peer gets a FIN, and a RST when it sends anything more.
void tcp_abort (struct tcp_pcb *pcb)
{
    conn_t *c;

    if(!listener_close(pcb) && (c = conn_of(pcb))) {
        command(c->sn, Sn_CR_DISCON);
        c->unsent = c->inflight = c->acked = 0;
        conn_lost(c, ERR_ABRT);
        set_state(c, Conn_Aborted);
    }
}

// ---- UDP, one socket ----

bool w5500_udp_open (uint16_t port)
{
    if(getSn_SR(udp_sn) == SOCK_UDP)
        return true;

    command(udp_sn, Sn_CR_CLOSE);
    setSn_IR(udp_sn, 0xFF);
    setSn_MR(udp_sn, Sn_MR_UDP);
    setSn_PORT(udp_sn, port);
    setSn_IMR(udp_sn, 0);
    command(udp_sn, Sn_CR_OPEN);

    return false;
}

bool w5500_udp_send (const ip4_addr_t *ip, uint16_t port, const void *data, uint16_t len)
{
    uint16_t fsr, wr;

    take_interrupts(udp_sn);

    if(getSn_SR(udp_sn) != SOCK_UDP || !read16(Sn_TX_FSR(udp_sn), &fsr) || fsr < len || !read16(Sn_TX_WR(udp_sn), &wr))
        return false;

    setSn_DIPR(udp_sn, (uint8_t *)&ip->addr);
    setSn_DPORT(udp_sn, port);
    buffer_write(udp_sn, wr, data, len);
    write16(Sn_TX_WR(udp_sn), wr + len);

    return command(udp_sn, Sn_CR_SEND);
}

// The chip puts the sender's address and port and the length in front of each datagram.
struct pbuf *w5500_udp_receive (ip4_addr_t *ip, uint16_t *port)
{
    uint8_t hdr[8];
    uint16_t avail, rd, len;
    struct pbuf *p;

    if(!read16(Sn_RX_RSR(udp_sn), &avail) || avail <= sizeof(hdr) || !read16(Sn_RX_RD(udp_sn), &rd))
        return NULL;

    buffer_read(udp_sn, rd, hdr, sizeof(hdr));
    len = (hdr[6] << 8) | hdr[7];

    if(len == 0 || len > avail - sizeof(hdr)) { // out of step with the chip: start over with an empty buffer
        command(udp_sn, Sn_CR_CLOSE);
        return NULL;
    }

    if((p = pbuf_alloc(PBUF_RAW, len, PBUF_RAM))) {
        buffer_read(udp_sn, rd + sizeof(hdr), p->payload, len);
        IP4_ADDR(ip, hdr[0], hdr[1], hdr[2], hdr[3]);
        *port = (hdr[4] << 8) | hdr[5];
    } else
        w5500_tcp_stats.no_mem++;

    write16(Sn_RX_RD(udp_sn), rd + sizeof(hdr) + len);
    command(udp_sn, Sn_CR_RECV);

    return p;
}

void w5500_udp_poll (void)
{
    struct pbuf *p;
    ip_addr_t ip;
    uint16_t port;

    if(udp_server.recv && w5500_udp_open(udp_server.local_port) && (p = w5500_udp_receive(ip_2_ip4(&ip), &port)))
        udp_server.recv(udp_server.recv_arg, &udp_server, p, &ip, port);
}

struct udp_pcb *udp_new (void)
{
    return udp_server.recv ? NULL : &udp_server;
}

void udp_remove (struct udp_pcb *pcb)
{
    memset(pcb, 0, sizeof(struct udp_pcb));
    command(udp_sn, Sn_CR_CLOSE);
}

err_t udp_bind (struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port)
{
    LWIP_UNUSED_ARG(ipaddr);

    pcb->local_port = port;

    return ERR_OK;
}

void udp_recv (struct udp_pcb *pcb, udp_recv_fn recv, void *arg)
{
    pcb->recv = recv;
    pcb->recv_arg = arg;
}

err_t udp_sendto (struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *ip, u16_t port)
{
    LWIP_UNUSED_ARG(pcb);

    return p->next == NULL && w5500_udp_send(ip_2_ip4(ip), port, p->payload, p->len) ? ERR_OK : ERR_MEM;
}

#endif // NET_W5500_SOCKETS
