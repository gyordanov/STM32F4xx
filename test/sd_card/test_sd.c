/* Host test for Src/diskio.c against a simulated SD card in SPI mode: a transfer that reports success must
   have the right data, whatever the wires do; a fast clock that gives errors must be left; a card that stops
   answering must not hang the controller. usage: test [rounds] [old: only what the previous driver can run] */
#include <stdio.h>
#include <stdlib.h>
#include "stubs.h"
#include "ff.h"
#include "diskio.h"
#ifndef OLD
#include "sd_stats.h"
#else
static struct { unsigned prescaler, errors, read_us, busy_us; bool crc; } sd_stats;
#endif

#define SECTORS 64
static unsigned checks, fails;
#define CHECK(c) do { checks++; if(!(c)) { if(++fails < 15) printf("FAIL line %d: %s\n", __LINE__, #c); } } while(0)

static dwt_t dwt; dwt_t *DWT = &dwt;
uint32_t SystemCoreClock = 180000000;
system_t sys; hal_t hal;
static uint32_t br = 0x38;

/* ---- motion ---- */
static uint32_t last_feed, feed_gap; static bool moving;
int state_get (void) { return moving ? STATE_CYCLE : 0; }
void st_prep_buffer (void) { uint32_t g = dwt.CYCCNT - last_feed; if(g > feed_gap) feed_gap = g; last_feed = dwt.CYCCNT; }

/* ---- the card ---- */
static uint8_t disk[SECTORS][512];
static struct {
    bool cs, idle, app, crc, no_crc_support; int dead;          // dead: 1 answers FF, 2 answers 00
    uint8_t cmd[6]; int ncmd;
    uint8_t out[600]; int nout, iout;
    enum { None, Read, WriteWait, WriteData } mode; bool multi;
    uint32_t sector; uint8_t rx[514]; int nrx;
    uint32_t busy_until, ready_at; bool busy, pending_read;
    uint32_t max_busy_us, max_read_us; int acmd41;
} c;
static double noise[8];                                           // chance of a flipped bit per byte, by clock step
static unsigned flips;

static uint8_t ref_crc7 (const uint8_t *d, int n)
{
    unsigned r = 0;
    for(int i = 0; i < n * 8; i++) { r = (r << 1) | ((d[i / 8] >> (7 - i % 8)) & 1); if(r & 0x80) r ^= 0x89; }
    for(int i = 0; i < 7; i++) { r <<= 1; if(r & 0x80) r ^= 0x89; }
    return (r << 1) | 1;
}
static uint16_t ref_crc16 (const uint8_t *d, int n)
{
    unsigned r = 0;
    while(n--) { r ^= *d++ << 8; for(int i = 0; i < 8; i++) r = r & 0x8000 ? (r << 1) ^ 0x1021 : r << 1; r &= 0xFFFF; }
    return r;
}
static uint32_t us (uint32_t n) { return n * 180; }
static uint32_t rnd (uint32_t n) { return n ? (uint32_t)rand() % n : 0; }
static void put (uint8_t b) { c.out[c.nout++] = b; }
static void put_block (const uint8_t *d, int n)
{
    put(0xFE); memcpy(&c.out[c.nout], d, n); c.nout += n;
    uint16_t crc = ref_crc16(d, n); put(crc >> 8); put(crc);
}
static void start_read (void) { c.pending_read = true; c.ready_at = dwt.CYCCNT + us(rnd(c.max_read_us)); }

static void command (void)
{
    uint8_t n = c.cmd[0] & 0x3F; bool app = c.app;
    uint32_t arg = (uint32_t)c.cmd[1] << 24 | c.cmd[2] << 16 | c.cmd[3] << 8 | c.cmd[4];
    c.app = false; c.nout = c.iout = 0; c.pending_read = false;
    if(n == 12) put(rand());                                      // stuff byte
    put(0xFF);
    if((c.crc || n == 0 || n == 8) && ref_crc7(c.cmd, 5) != c.cmd[5]) {
        put(0x08 | c.idle);
        if(c.mode == Read) c.pending_read = true;                 // a rejected CMD12 doesn't stop the data
        return;
    }
    if(n != 12 && n != 13) c.mode = None;
    switch(n) {
        case 0: c.idle = true; c.crc = false; c.acmd41 = 3; put(1); break;
        case 8: put(1); put(0); put(0); put(1); put(0xAA); break;
        case 55: c.app = true; put(c.idle); break;
        case 41: if(app && !--c.acmd41) c.idle = false; put(app ? c.idle : 4); break;
        case 58: put(0); put(0xC0); put(0xFF); put(0x80); put(0); break;
        case 59: if(c.no_crc_support) put(4); else { c.crc = arg & 1; put(0); } break;
        case 23: put(app ? 0 : 4); break;
        case 12: put(0); c.mode = None; break;
        case 17: case 18: if(arg >= SECTORS) { put(0x40); break; }
            put(0); c.mode = Read; c.multi = n == 18; c.sector = arg; start_read(); break;
        case 24: case 25: if(arg >= SECTORS) { put(0x40); break; }
            put(0); c.mode = WriteWait; c.multi = n == 25; c.sector = arg; break;
        default: put(4);
    }
}

static uint8_t card (uint8_t in)
{
    uint8_t out = 0xFF;
    if(c.dead) return c.dead == 1 ? 0xFF : 0x00;
    if(!c.cs) return 0xFF;
    if(c.busy) { if((int32_t)(dwt.CYCCNT - c.busy_until) < 0) out = 0; else c.busy = false; }
    if(c.iout < c.nout) out = c.out[c.iout++];
    else if(c.pending_read && (int32_t)(dwt.CYCCNT - c.ready_at) >= 0) {
        c.nout = c.iout = 0; c.pending_read = false;
        put_block(disk[c.sector++ % SECTORS], 512);
        if(c.multi) start_read(); else c.mode = None;
    }
    if(c.mode == WriteData) {
        c.rx[c.nrx++] = in;
        if(c.nrx == 514) {
            bool ok = !c.crc || ref_crc16(c.rx, 512) == (c.rx[512] << 8 | c.rx[513]);
            c.nout = c.iout = 0; put(ok ? 0xE5 : 0xEB);
            if(ok) memcpy(disk[c.sector++ % SECTORS], c.rx, 512);
            c.busy = true; c.busy_until = dwt.CYCCNT + us(rnd(c.max_busy_us));
            c.mode = c.multi ? WriteWait : None;
        }
    } else if(c.mode == WriteWait && c.ncmd == 0 && !c.busy && in == (c.multi ? 0xFC : 0xFE)) {
        c.mode = WriteData; c.nrx = 0;
    } else if(c.mode == WriteWait && c.multi && c.ncmd == 0 && !c.busy && in == 0xFD) {
        c.mode = None; c.nout = c.iout = 0; put(0xFF); c.busy = true; c.busy_until = dwt.CYCCNT + us(rnd(c.max_busy_us));
    } else if(c.ncmd || (in & 0xC0) == 0x40) {
        c.cmd[c.ncmd++] = in;
        if(c.ncmd == 6) { c.ncmd = 0; command(); }
    }
    return out;
}

/* ---- the bus ---- */
static uint8_t flip (uint8_t b)
{
    if(noise[br / 8] > 0 && rand() < noise[br / 8] * RAND_MAX) { b ^= 1 << rnd(8); flips++; }
    return b;
}
static uint8_t xchg (uint8_t b) { dwt.CYCCNT += 16 * (2 << (br / 8)); return flip(card(flip(b))); }
void spi_start (spi_slave_t *d) { (void)d; }
bool spi_select (spi_slave_t *d) { br = d->f_clock; c.cs = true; return true; }
bool spi_deselect (spi_slave_t *d) { (void)d; c.cs = false; c.ncmd = 0; c.mode = None; c.nout = c.iout = 0; c.pending_read = false; return true; }
uint8_t spi_get_byte (void) { return xchg(0xFF); }
uint8_t spi_put_byte (uint8_t b) { return xchg(b); }
bool spi_read (uint8_t *d, uint16_t n) { while(n--) { *d = xchg(*d); d++; } return true; }
bool spi_write (uint8_t *d, uint16_t n) { while(n--) xchg(*d++); return true; }

/* ---- tests ---- */
static uint8_t shadow[SECTORS][512], before[SECTORS][512];
static void mount (void)
{
    double keep[8]; memcpy(keep, noise, sizeof(keep)); memset(noise, 0, sizeof(noise));
    c.dead = 0; c.busy = false; c.mode = None; c.cs = false; c.ncmd = 0;
    disk_initialize(0); CHECK(!(disk_status(0) & STA_NOINIT));
    memcpy(noise, keep, sizeof(keep));
}

static unsigned wrong, errors;                                    // success with wrong data; reported failures
static void traffic (int rounds)
{
    static uint8_t buf[8 * 512];
    while(rounds--) {
        unsigned n = 1 + rnd(8), s = rnd(SECTORS - n + 1);
        if(rand() & 1) {
            for(unsigned i = 0; i < n * 512; i++) buf[i] = rnd(4) ? rand() : 0xFE;
            memcpy(before, disk, sizeof(disk));
            if(disk_write(0, buf, s, n) == RES_OK) memcpy(shadow[s], buf, n * 512);
            else { errors++;                                      // each sector either old or new
                for(unsigned i = 0; i < n; i++)
                    if(memcmp(disk[s + i], before[s + i], 512) && memcmp(disk[s + i], &buf[i * 512], 512)) wrong++;
                memcpy(shadow[s], disk[s], n * 512);
            }
            if(memcmp(disk, shadow, sizeof(disk))) { wrong++; memcpy(shadow, disk, sizeof(disk)); }
        } else if(disk_read(0, buf, s, n) == RES_OK) { if(memcmp(buf, shadow[s], n * 512)) wrong++; }
        else errors++;
    }
}
static void fresh (double fast, double all)
{
    memset(&c, 0, sizeof(c)); c.max_busy_us = 300; c.max_read_us = 200;
    for(int i = 0; i < 8; i++) noise[i] = i <= 1 ? fast : all;
    for(int i = 0; i < SECTORS * 512; i++) disk[i / 512][i % 512] = shadow[i / 512][i % 512] = rand();
    wrong = errors = flips = 0; mount();
}

int main (int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 20000;
    setvbuf(stdout, NULL, _IOLBF, 0); srand(1);

    fresh(0, 0); traffic(rounds);
    printf("clean: 1/%u wrong %u failed %u\n", sd_stats.prescaler, wrong, errors);
    CHECK(wrong == 0 && errors == 0);
#ifndef OLD
    CHECK(sd_stats.prescaler == 4 && sd_stats.errors == 0 && sd_stats.crc);
#endif
    fresh(1e-4, 0);
#ifdef OLD
    noise[3] = 1e-4;                                              // the old driver only knows this clock
#endif
    traffic(rounds);
    printf("noise at the fast clocks: 1/%u wrong %u failed %u, %u bits flipped\n", sd_stats.prescaler, wrong, errors, flips);
    CHECK(wrong == 0 && errors == 0 && flips);
#ifndef OLD
    CHECK(sd_stats.prescaler > 4 && sd_stats.errors > 0);
    mount(); CHECK(sd_stats.prescaler == 4 && sd_stats.errors == 0);
    for(int i = 0; i < 40; i++) { srand(i); fresh(1e-3, 1e-4); traffic(rounds / 20); CHECK(wrong == 0);
        if(i == 0) printf("noise at every clock: wrong %u failed %u of %d, %u bits flipped\n", wrong, errors, rounds / 20, flips); }

    fresh(0, 0); c.no_crc_support = true; mount(); traffic(1000);
    CHECK(sd_stats.prescaler == 16 && !sd_stats.crc && wrong == 0 && errors == 0);
#endif
    fresh(0, 0); c.max_busy_us = 250000; moving = true; last_feed = dwt.CYCCNT; feed_gap = 0; traffic(300); moving = false;
    printf("slow card: %u ms longest without feeding the motion, busy %u ms\n", feed_gap / 180000, sd_stats.busy_us / 1000);
    CHECK(feed_gap < us(20000) && wrong == 0 && errors == 0);

    for(int how = 1; how <= 2; how++) {
        static uint8_t b[1024];
        fresh(0, 0); c.dead = how;
        uint32_t t = dwt.CYCCNT; CHECK(disk_read(0, b, 0, 1) == RES_ERROR);
        t = (dwt.CYCCNT - t) / 180000; printf("dead card %d: read given up after %u ms", how, t); CHECK(t < 2000);
        t = dwt.CYCCNT; CHECK(disk_write(0, b, 0, 2) == RES_ERROR);
        t = (dwt.CYCCNT - t) / 180000; printf(", write after %u ms\n", t); CHECK(t < 1100);
        disk_initialize(0); CHECK(disk_status(0) == 0); mount(); traffic(50); CHECK(wrong == 0 && errors == 0);
    }
    printf("%u checks, %u failed\n", checks, fails);
    return fails != 0;
}
