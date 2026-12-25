/* Host test for the output side of Src/usb_serial.c: output written by the realtime hooks while a line
   waits for the port must neither damage that line nor get lost. The driver file is compiled as is, the
   headers it includes are replaced by the ones in run.sh's stub directory. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "stubs.h"

static char wire[1 << 20];
static size_t wire_len;
static const uint8_t *tx_buf;       // what the port is reading, NULL when idle
static uint16_t tx_len;
static unsigned busy_polls, callbacks, fails, checks;
static bool abort_now, connected = true;
static int depth, nested_mode;

USBD_HandleTypeDef hUsbDeviceFS = { USBD_STATE_CONFIGURED };
hal_t hal;

#define CHECK(c) do { checks++; if(!(c)) { fails++; if(fails < 20) printf("FAIL line %d: %s\n", __LINE__, #c); } } while(0)

static uint32_t ticks (void) { return 1000; }

/* The port copies the data out when the transfer ENDS, so a buffer reused too early shows as damage. */
static void port_done (void)
{
    if(tx_buf) {
        memcpy(&wire[wire_len], tx_buf, tx_len);
        wire_len += tx_len;
        tx_buf = NULL;
    }
}

uint8_t CDC_Transmit_FS (uint8_t *buf, uint16_t len)
{
    if(tx_buf) {
        if(busy_polls) { busy_polls--; return USBD_BUSY; }
        port_done();
    }
    tx_buf = buf; tx_len = len;
    busy_polls = rand() % 4;
    return USBD_OK;
}

void MX_USB_DEVICE_Init (void) {}
bool protocol_enqueue_realtime_command (uint8_t c) { (void)c; return false; }
bool stream_rx_suspend (stream_rx_buffer_t *b, bool s) { (void)b; (void)s; return false; }

#include "usb_serial.c"

static unsigned nested_sent;
static bool callback (void)
{
    callbacks++;
    if(abort_now)
        return false;
    if(nested_mode && depth == 0) {
        depth++;
        if(nested_mode == 2 || rand() % 3 == 0) {
            char s[40];
            snprintf(s, sizeof(s), "N%u", nested_sent);
            usbWriteS("<"); usbWriteS(s);
            if(rand() & 1) usbPutC('+');
            usbWriteS(">\n");
            nested_sent++;
        }
        depth--;
    }
    return true;
}

static void reset (void)
{
    port_done();
    wire_len = 0; tx_buf = NULL; busy_polls = 0; nested_sent = 0; abort_now = false; nested_mode = 0;
    hUsbDeviceFS.dev_state = USBD_STATE_CONFIGURED;
}

static void finish (void) { port_done(); wire[wire_len] = 0; }

/* Lines of every length, in pieces, with hooks writing meanwhile: each outer line arrives whole and in
   order, and every nested line whole (they are few enough to fit). */
static void t_random (unsigned seed)
{
    static char line[700];
    srand(seed); reset(); nested_mode = 1;
    unsigned n = 40;
    for(unsigned i = 0; i < n; i++) {
        int len = 1 + rand() % 600, p = snprintf(line, sizeof(line), "L%u:", i);
        for(; p < len; p++) line[p] = 'a' + (i + p) % 26;
        line[p++] = '\n'; line[p] = 0;
        int at = 0;
        while(at < p) {
            int m = 1 + rand() % (rand() & 1 ? 300 : 20);
            if(m > p - at) m = p - at;
            char keep = line[at + m]; line[at + m] = 0;
            usbWriteS(&line[at]); line[at + m] = keep; at += m;
        }
    }
    nested_mode = 0;
    usbWriteS("end\n");
    finish();

    unsigned outer = 0, nested = 0;
    for(char *s = strtok(wire, "\n"); s; s = strtok(NULL, "\n")) {
        unsigned i; int used = 0;
        if(sscanf(s, "L%u:%n", &i, &used) == 1 && used) {
            bool ok = i == outer;
            for(size_t p = used; s[p]; p++) ok = ok && s[p] == (char)('a' + (i + p) % 26);
            CHECK(ok); outer++;
        } else if(s[0] == '<') {
            CHECK(sscanf(s, "<N%u", &i) == 1 && i == nested && s[strlen(s) - 1] == '>'); nested++;
        } else
            CHECK(!strcmp(s, "end"));
    }
    CHECK(outer == n);
    CHECK(nested == nested_sent);
}

/* A hook that writes on every pass: the caller must get out, and what is dropped is whole lines. */
static void t_flood (void)
{
    srand(1); reset(); nested_mode = 2;
    for(int i = 0; i < 200; i++) { busy_polls = 200; usbWriteS("status ok\n"); }
    CHECK(callbacks < 10000000);
    nested_mode = 0; usbWriteS("end\n"); finish();
    unsigned outer = 0;
    for(char *s = strtok(wire, "\n"); s; s = strtok(NULL, "\n")) {
        if(!strcmp(s, "status ok")) outer++;
        else CHECK(!strcmp(s, "end") || (s[0] == '<' && s[strlen(s) - 1] == '>' && !strchr(s + 1, '<')));
    }
    CHECK(outer == 200);
}

/* An abort or a pulled cable leaves nothing behind for the next line, and never hangs. */
static void t_abort (void)
{
    reset(); usbWriteS("first\n"); busy_polls = 1000000; abort_now = true;
    usbWriteS("lost\n"); usbWriteS("half");
    abort_now = false; busy_polls = 0; usbWriteS(" line\n"); finish();
    CHECK(!strcmp(wire, "first\nhalf line\n"));
    reset(); usbWriteS("part"); hUsbDeviceFS.dev_state = 0; usbWriteS("gone\n"); CHECK(usbPutC('x'));
    hUsbDeviceFS.dev_state = USBD_STATE_CONFIGURED; usbWriteS("back\n"); finish();
    CHECK(!strcmp(wire, "back\n"));
}

/* Characters sent one after the other while the port is busy. */
static void t_chars (void)
{
    reset(); srand(3);
    for(int i = 0; i < 500; i++) usbPutC('A' + i % 26);
    finish();
    bool ok = wire_len == 500;
    for(int i = 0; ok && i < 500; i++) ok = wire[i] == 'A' + i % 26;
    CHECK(ok);
}

/* write_n sends at once, any size, multiples of 64 included. */
static void t_block (void)
{
    static uint8_t b[1100];
    for(unsigned i = 0; i < sizeof(b); i++) b[i] = i * 7;
    for(unsigned n = 1; n < sizeof(b); n++) {
        reset(); usbWrite(b, n); finish();
        CHECK(wire_len == n && !memcmp(wire, b, n));
    }
}

int main (int argc, char **argv)
{
    unsigned seeds = argc > 1 ? strtoul(argv[1], NULL, 0) : 3000;
    (void)connected;
    hal.get_elapsed_ticks = ticks; hal.stream_blocking_callback = callback;
    usb_linestate.pin.dtr = 1; usb_linestate.timestamp = 0;
    usbInit();
    t_block(); t_chars(); t_abort(); t_flood();
    for(unsigned s = 1; s <= seeds; s++) t_random(s);
    printf("%u checks, %u failed\n", checks, fails);
    return fails != 0;
}
