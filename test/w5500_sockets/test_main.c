// Runs the firmware's own networking code against sim_w5500.c. Each test is a process of its own: the servers keep
// their state in statics.
#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <signal.h>

#include "lwip/stats.h"
#include "lwip/memp.h"
#include "lwip/tcp.h"
#include "grbl/nvs_buffer.h"
#include "networking/networking.h"
#include "networking/http_upload.h"
#include "w5x00_ll_driver.h"
#include "w5500_tcp.h"
#include "sim_w5500.h"
#include "grbl/state_machine.h"
#include "grbl/fs_ram.h"
#include "webui/webui.h"
#include <malloc.h>
#include "uncounted.h"

#define OK(x) do { if(!(x)) { fprintf(stderr, "%s:%d: at %u ms: not true: %s\n", __FILE__, __LINE__, (unsigned)sim.now, #x); exit(1); } } while(0)

bool enet_init (void);
bool enet_start (void);
void webui_init (void);

// ---- grblHAL ----

grbl_hal_t hal;
grbl_t grbl;
struct stats_ lwip_stats;

static char usb_out[65536];
static size_t usb_len;
static uint8_t nvs[1024];
static setting_details_t *net_settings;
static struct { foreground_task_ptr fn; void *data; bool lock; } systick[8], immediate[64];
static unsigned n_systick, n_immediate, blocked;
static unsigned ip_events;
static unsigned sd_stall; // ms each access to the card takes
static int files_open;
static io_stream_t usb;

static uint32_t ticks (void) { return sim.now; }

static void tick (void)
{
    sim_step();
    for(unsigned i = 0; i < n_systick; i++) {
        if(!systick[i].lock) {
            systick[i].lock = true;
            systick[i].fn(systick[i].data);
            systick[i].lock = false;
        }
    }
    while(n_immediate) {
        n_immediate--;
        immediate[n_immediate].fn(immediate[n_immediate].data);
    }
}

static void run (unsigned t) { while(t--) tick(); }

#define UNTIL(cond, limit) do { unsigned t_ = limit; while(!(cond) && t_--) tick(); OK(cond); } while(0)

static bool stream_blocked (void)
{
    static uint32_t t0;
    if(blocked++ == 0) t0 = sim.now;
    OK(blocked < 2000000);
    tick();
    return true;
}

bool task_add_systick (foreground_task_ptr fn, void *data) { OK(n_systick < 8); systick[n_systick].fn = fn; systick[n_systick++].data = data; return true; }
bool task_add_immediate (foreground_task_ptr fn, void *data) { OK(n_immediate < 64); immediate[n_immediate].fn = fn; immediate[n_immediate++].data = data; return true; }
bool task_run_on_startup (foreground_task_ptr fn, void *data) { fn(data); return true; }
void report_warning (void *message) { fprintf(stderr, "warning: %s\n", (char *)message); }
void task_execute (bool wait) { tick(); }
bool task_add_delayed (foreground_task_ptr fn, void *data, uint32_t delay_ms) { return true; }
void task_delete (foreground_task_ptr fn, void *data) {}
void system_register_commands (sys_commands_t *commands) {}
bool settings_register (setting_details_t *details) { net_settings = details; return true; }
nvs_address_t nvs_alloc (size_t size) { return 16; }
uint32_t sys_now (void) { return sim.now; }
bool bmac_eth_get (uint8_t mac[6]) { memcpy(mac, "\x02\x08\xDC\x01\x02\x03", 6); return true; }

// Realtime commands, and when the last came through
static unsigned rt_count;
static uint8_t rt_last;
static uint32_t rt_time;

bool protocol_enqueue_realtime_command (uint8_t c)
{
    if(!(c == '?' || c == '!' || c == '~' || c == 0x18 || c == 0x85))
        return false;
    rt_last = c;
    rt_count++;
    rt_time = sim.now;
    return true;
}

static bool messages; // as sent to the streams when one takes over

void report_message (const char *msg, message_type_t type)
{
    if(messages) {
        hal.stream.write_all("[MSG:");
        hal.stream.write_all(msg);
        hal.stream.write_all("]\r\n");
    }
}

static void init_message (stream_write_ptr write) { if(messages) write("\r\nGrblHAL 1.1f ['$' or '$HELP' for help]\r\n"); }

// libc heap used by the firmware's code

static size_t libc_used, libc_peak;

static void *counted (void *p)
{
    if(p && (libc_used += malloc_usable_size(p)) > libc_peak)
        libc_peak = libc_used;
    return p;
}

void *__wrap_malloc (size_t size) { return counted(malloc(size)); }
void *__wrap_calloc (size_t n, size_t size) { return counted(calloc(n, size)); }
void __wrap_free (void *p) { if(p) libc_used -= malloc_usable_size(p); free(p); }
void *__wrap_realloc (void *p, size_t size) { if(p) libc_used -= malloc_usable_size(p); return counted(realloc(p, size)); }

static int32_t usb_read (void) { return -1; }
static uint16_t usb_tx_count (void) { return 0; }
static enqueue_realtime_command_ptr usb_rt (enqueue_realtime_command_ptr handler) { return protocol_enqueue_realtime_command; }
static bool on_usb (void) { return hal.stream.type == StreamType_Serial; }

static void usb_write (const char *s)
{
    size_t n = strlen(s);
    if(usb_len + n >= sizeof(usb_out))
        usb_len = 0;
    strcpy(usb_out + usb_len, s);
    usb_len += n;
}

static bool nvs_get (uint8_t *dest, uint32_t source, uint32_t size, bool sum)
{
    if(nvs[source + size] != 0xA5)
        return false;
    memcpy(dest, &nvs[source], size);
    return true;
}

static bool nvs_put (uint32_t dest, uint8_t *source, uint32_t size, bool sum)
{
    OK(dest + size < sizeof(nvs));
    memcpy(&nvs[dest], source, size);
    nvs[dest + size] = 0xA5;
    return true;
}

static on_network_event_ptr event_chain;
static void on_event (const char *interface, network_status_t status)
{
    if(status.changed.ip_aquired) ip_events++;
    event_chain(interface, status);
}
static void options_nop (bool newopt) {}

// ---- the W5500 board ----

wizchip_init_err_t wizchip_initialize (void) { sim_attach(); return getVERSIONR() == 4 ? WizChipInit_OK : WizChipInit_WrongChip; }
void wizchip_reset (void) { sim.spi_dead = false; sim_power_cycle(); }

// ---- the SD card ----

typedef struct { char name[64]; uint8_t *data; size_t len; } memfile_t;
typedef struct { vfs_file_t f; memfile_t *m; size_t pos; } open_t;

static memfile_t card[16];

static memfile_t *card_find (const char *name)
{
    for(int i = 0; i < 16; i++)
        if(card[i].data && !strcmp(card[i].name, name))
            return &card[i];
    return NULL;
}

static memfile_t *card_put (const char *name, size_t len, unsigned seed)
{
    memfile_t *m = card_find(name);
    for(int i = 0; m == NULL; i++) {
        OK(i < 16);
        if(card[i].data == NULL)
            strcpy((m = &card[i])->name, name);
    }
    free(m->data);
    m->data = malloc(len + 1);
    m->len = len;
    for(size_t i = 0; i < len; i++) {
        seed = seed * 1103515245 + 12345;
        m->data[i] = seed >> 16;
    }
    return m;
}

static vfs_file_t *sd_open (const char *name, const char *mode)
{
    while(name[0] == '/' && name[1] == '/') name++;
    char path[80] = "/";
    strncat(path, *name == '/' ? name + 1 : name, 70);
    memfile_t *m = *mode == 'w' ? card_put(path, 0, 0) : card_find(path);
    if(m == NULL)
        return NULL;
    open_t *o = calloc(1, sizeof(open_t));
    o->m = m;
    o->f.size = m->len;
    files_open++;
    return &o->f;
}

static void sd_wait (void) { for(unsigned i = 0; i < sd_stall; i++) sim_step(); } // the card holds up the foreground
static void sd_close (vfs_file_t *f) { files_open--; free(f); }
static size_t sd_read (void *b, size_t size, size_t count, vfs_file_t *f)
{
    open_t *o = (open_t *)f;
    size_t n = LWIP_MIN(size * count, o->m->len - o->pos);
    sd_wait();
    memcpy(b, o->m->data + o->pos, n);
    o->pos += n;
    return n;
}
static size_t sd_write (const void *b, size_t size, size_t count, vfs_file_t *f)
{
    open_t *o = (open_t *)f;
    size_t n = size * count;
    if((o->m->len + n) / 512 != o->m->len / 512) // FatFs keeps a part of a sector
        sd_wait();
    o->m->data = realloc(o->m->data, o->m->len + n + 1);
    memcpy(o->m->data + o->m->len, b, n);
    o->m->len += n;
    return n;
}
static size_t sd_tell (vfs_file_t *f) { return ((open_t *)f)->pos; }
static int sd_seek (vfs_file_t *f, size_t pos) { ((open_t *)f)->pos = pos; return 0; }
static bool sd_eof (vfs_file_t *f) { return ((open_t *)f)->pos >= ((open_t *)f)->m->len; }
static int sd_unlink (const char *name) { memfile_t *m = card_find(name); if(m) { free(m->data); m->data = NULL; } return 0; }
static int sd_stat (const char *name, vfs_stat_t *st) { memfile_t *m = card_find(name); if(m == NULL) return -1; memset(st, 0, sizeof(*st)); st->st_size = m->len; return 0; }

static vfs_dir_t *sd_opendir (const char *path) { vfs_dir_t *d = calloc(1, sizeof(vfs_dir_t)); files_open++; return d; }
static void sd_closedir (vfs_dir_t *d) { files_open--; free(d); }
static char *sd_readdir (vfs_dir_t *d, vfs_dirent_t *e)
{
    memset(e, 0, sizeof(*e));
    for(size_t i = (size_t)d->handle; i < 16; i++) if(card[i].data) {
        d->handle = (void *)(i + 1);
        strcpy(e->name, card[i].name + 1);
        e->size = card[i].len;
        break;
    }
    return e->name;
}
static bool sd_getfree (vfs_free_t *f) { f->size = 1000000000; f->used = 5000000; return true; }

static const vfs_t sd = {
    .fs_name = "SD", .removable = true, .fopendir = sd_opendir, .readdir = sd_readdir, .fclosedir = sd_closedir, .fgetfree = sd_getfree, .fopen = sd_open, .fclose = sd_close, .fread = sd_read, .fwrite = sd_write, .ftell = sd_tell,
    .fseek = sd_seek, .feof = sd_eof, .funlink = sd_unlink, .fstat = sd_stat
};

// ---- /upload, as in webui/fs_handlers.c ----

static unsigned uploads_done, uploads_started;

static err_t up_data (http_request_t *request, struct pbuf *p)
{
    for(struct pbuf *q = p; q; q = q->next)
        http_upload_chunk(request, q->payload, q->len);
    httpd_free_pbuf(request, p);
    return ERR_OK;
}

static void up_finished (http_request_t *request, char *uri, u16_t len)
{
    if(request->private_data && ((file_upload_t *)request->private_data)->state == Upload_Complete)
        uploads_done++;
    if(request->on_request_completed) {
        request->on_request_completed(request->private_data);
        request->private_data = NULL;
        request->on_request_completed = NULL;
    }
    strcpy(uri, "/ok.txt");
}

static const char *up_handler (http_request_t *request)
{
    char ct[200], *boundary;
    int len = http_get_header_value_len(request, "Content-Type");
    OK(len >= 0 && len < 200);
    http_get_header_value(request, "Content-Type", ct, len);
    OK((boundary = strstr(ct, "boundary=")));
    if(http_upload_start(request, boundary + 9, true)) {
        uploads_started++;
        request->post_receive_data = up_data;
        request->post_finished = up_finished;
    }
    return NULL;
}

static const httpd_uri_handler_t handlers[] = { { .uri = "/upload", .method = HTTP_Post, .handler = up_handler } };

// ---- helpers ----

static size_t heap_base;
static bool telnet_on = true, http_on = true, ws_on = true, fixed_ip = false, webui = false;

static network_settings_t *stored (void) { return (network_settings_t *)&nvs[16]; }

static void power_on (void)
{
    usb.type = StreamType_Serial;
    usb.write = usb_write;
    usb.read = usb_read;
    usb.get_tx_buffer_count = usb_tx_count;
    usb.set_enqueue_rt_handler = usb_rt;
    grbl.report.init_message = init_message;
    sys.driver_started = true;
    hal.info = "W5500 test";
    hal.driver_version = "1";
    stream_connect(&usb);
    hal.get_elapsed_ticks = ticks;
    hal.stream_blocking_callback = stream_blocked;
    hal.nvs.memcpy_from_nvs = nvs_get;
    hal.nvs.memcpy_to_nvs = nvs_put;
    grbl.on_report_options = options_nop;

    OK(vfs_mount(NULL, "/", &sd, (vfs_st_mode_t){0}));
    card_put("/ok.txt", 20, 1);
    card_put("/big.bin", 100000, 2);
    card_put("/small.bin", 700, 3);

    OK(enet_init());
    event_chain = networking.event;
    networking.event = on_event;
    net_settings->load();
    if(!telnet_on || !http_on || !ws_on || fixed_ip) {
        stored()->services.websocket = ws_on;
        stored()->services.telnet = telnet_on;
        stored()->services.http = http_on;
        if(fixed_ip)
            stored()->ip_mode = IpMode_Static;
        net_settings->load();
    }
    OK(enet_start());
    if(webui)
        webui_init();
    else if(http_on)
        httpd_register_uri_handlers(handlers, 1);
}

static void up (void)
{
    power_on();
    UNTIL(sim_listening(80) == 4 * http_on && sim_listening(23) == telnet_on && sim_listening(81) == 2 * ws_on, 3000);
    run(50);
    heap_base = lwip_stats.mem.used;
}

static void quiet (void)
{
    if(lwip_stats.mem.used != heap_base || files_open || sim_listening(80) != 4 * http_on || sim_listening(23) != telnet_on || sim_listening(81) != 2 * ws_on) {
        fprintf(stderr, "left over: lwIP heap %u (was %u), files %d, listening http %d telnet %d ws %d\n", (unsigned)lwip_stats.mem.used,
                 (unsigned)heap_base, files_open, sim_listening(80), sim_listening(23), sim_listening(81));
        exit(1);
    }
    OK(memp_pools[MEMP_PBUF]->stats->used == 0);
}

static peer_t client (const char *out)
{
    return (peer_t){ .out = (const uint8_t *)out, .out_len = strlen(out), .rate_in = 1460, .rate_out = 1460, .ack_delay = 1, .sn = -1 };
}

static const char *get_req (const char *name, bool keep)
{
    static char s[8][200];
    static int i;
    i = (i + 1) & 7;
    sprintf(s[i], "GET %s HTTP/1.1\r\nHost: cnc\r\nConnection: %s\r\n\r\n", name, keep ? "keep-alive" : "close");
    return s[i];
}

// Bytes of the first response in the peer's input, 0: not complete, or not (yet) right as far as it goes.
static size_t response (peer_t *p, size_t from, const char *file, bool *wrong)
{
    memfile_t *m = card_find(file);
    char *h;
    *wrong = false;
    if(p->in_len <= from || (h = memmem(p->in + from, p->in_len - from, "\r\n\r\n", 4)) == NULL)
        return 0;
    size_t head = (uint8_t *)h + 4 - p->in, body = p->in_len - head;
    if(memcmp(p->in + from, "HTTP/1.", 7))
        *wrong = true;
    if(memcmp(p->in + head, m->data, LWIP_MIN(body, m->len)))
        *wrong = true;
    return body >= m->len ? head + m->len - from : 0;
}

static bool got (peer_t *p, size_t from, const char *file)
{
    bool wrong;
    size_t n = response(p, from, file, &wrong);
    OK(!wrong);
    return n != 0;
}

static size_t head_len (const uint8_t *req) { return strstr((const char *)req, "\r\n\r\n") + 4 - (const char *)req; }

static uint8_t *upload_req (const char *name, const memfile_t *src, size_t *len)
{
    char head[600], body[300];
    static const char tail[] = "\r\n--XyZ123--\r\n";
    int b = sprintf(body, "--XyZ123\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\nContent-Type: application/octet-stream\r\n\r\n", name);
    int h = sprintf(head, "POST /upload HTTP/1.1\r\nHost: cnc\r\nContent-Type: multipart/form-data; boundary=XyZ123\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                     (unsigned)(b + src->len + strlen(tail)));
    uint8_t *r = malloc(*len = h + b + src->len + strlen(tail));
    memcpy(r, head, h);
    memcpy(r + h, body, b);
    memcpy(r + h + b, src->data, src->len);
    memcpy(r + h + b + src->len, tail, strlen(tail));
    return r;
}

// ---- tests: start-up ----

static void t_dhcp (void)
{
    up();
    OK(sim.dhcp_discovers == 1 && sim.dhcp_acks == 1 && ip_events == 1);
    unsigned long bytes = sim.spi_bytes;
    run(10000);
    printf("    idle: %lu SPI bytes per ms\n", (sim.spi_bytes - bytes) / 10000);
    grbl.on_report_options(false);
    OK(strstr(usb_out, "[WIZCHIP:") && strstr(usb_out, "hardware sockets"));
    quiet();
}

static void t_dhcp_renew (void)
{
    peer_t p = client(get_req("/big.bin", false));
    sim.dhcp_lease = 100;
    up();
    p.rate_in = 1;
    sim_connect(&p, 80);
    UNTIL(sim.dhcp_acks == 2, 60000);       // at half the lease
    OK(sim.dhcp_unicasts == 1 && p.sn >= 0);
    UNTIL(got(&p, 0, "/big.bin"), 100000);  // a renewal does not disturb a transfer
    sim.dhcp_on = false;
    run(110000);                            // no answer: the address is given up
    OK(sim_sr(1) == 0x22 && ip_events == 2 && sim.dhcp_discovers > 1);
    sim.dhcp_on = true;
    sim.dhcp_ip = 113;
    run(40000);
    OK(ip_events == 3);
    sim_peer_free(&p);
    quiet();
}

static void t_dhcp_replug (void)
{
    up();
    sim.cable = false;
    run(3000);
    sim.cable = true;
    run(1000);
    OK(sim.dhcp_discovers == 1 && sim.dhcp_acks == 2);  // same address confirmed
    sim.cable = false;
    run(1000);
    sim.dhcp_ip = 120;                                  // now somebody else's
    sim.cable = true;
    run(3000);
    OK(sim.dhcp_discovers == 2 && sim.dhcp_acks == 3);
    peer_t p = client(get_req("/small.bin", false));
    sim_connect(&p, 80);
    UNTIL(got(&p, 0, "/small.bin"), 1000);
    run(500);
    sim_peer_free(&p);
    quiet();
}

static void t_no_dhcp (void)
{
    sim.dhcp_on = false;
    power_on();
    run(60000);
    OK(sim_listening(80) == 0 && sim.dhcp_discovers >= 3 && sim.dhcp_discovers < 12);
    sim.dhcp_on = true;
    UNTIL(sim_listening(80) == 4, 40000);
}

static void t_static (void)
{
    fixed_ip = true;
    up();
    OK(sim.dhcp_discovers == 0);
    peer_t p = client(get_req("/small.bin", false));
    sim_connect(&p, 80);
    UNTIL(got(&p, 0, "/small.bin"), 1000);
    run(500);
    sim_peer_free(&p);
    quiet();
}

static void t_settings (void)
{
    power_on();
    OK(stored()->services.websocket && stored()->websocket_port == 81);
    const setting_detail_t *s = net_settings->settings;
    status_code_t (*set)(setting_id_t, uint_fast16_t) = s[0].value;
    uint32_t (*get)(setting_id_t) = s[0].get_value;
    network_services_t v = { .mask = get(Setting_NetworkServices) };
    OK(v.telnet && v.http && v.websocket);
    v.telnet = Off;
    set(Setting_NetworkServices, v.mask);
    net_settings->save();
    OK(stored()->services.websocket && stored()->services.http && !stored()->services.telnet);
    network_settings_t before = *stored();
    net_settings->load();
    net_settings->save();
    OK(!memcmp(&before, stored(), sizeof(before)));
}

static void t_watchdog (void)
{
    up();
    peer_t p = client(get_req("/big.bin", false)), q = client(get_req("/small.bin", false));
    p.rate_in = 5;
    sim_connect(&p, 80);
    run(500);
    sim.spi_dead = true;
    run(6000);
    OK(strstr(usb_out, "watchdog"));
    UNTIL(sim_listening(80) == 4, 3000);
    sim_power_cycle();                      // now it resets by itself: registers gone, still answering
    run(8000);
    OK(sim_listening(80) == 4);
    sim_connect(&q, 80);
    UNTIL(got(&q, 0, "/small.bin"), 1000);
    run(500);
    sim_peer_free(&p);
    sim_peer_free(&q);
    quiet();
}

// ---- tests: HTTP ----

static void t_get_small (void)
{
    up();
    peer_t p = client(get_req("/small.bin", false));
    sim_connect(&p, 80);
    UNTIL(got(&p, 0, "/small.bin") && p.got_fin, 1000);
    run(500);
    sim_peer_free(&p);
    quiet();
}

static void t_get_big (void)
{
    up();
    for(int i = 0; i < 4; i++) {
        peer_t p = client(get_req("/big.bin", false));
        p.ack_delay = i * 20;
        uint32_t t = sim.now;
        sim_connect(&p, 80);
        UNTIL(got(&p, 0, "/big.bin") && p.got_fin, 100000);
        printf("    100 KB with %d ms acknowledge delay: %u simulated ms\n", p.ack_delay, (unsigned)(sim.now - t));
        run(500);
        sim_peer_free(&p);
        quiet();
    }
}

static void t_404 (void)
{
    up();
    peer_t p = client(get_req("/none", false));
    sim_connect(&p, 80);
    run(500);
    OK(p.in_len && memmem(p.in, p.in_len, "404", 3));
    sim_peer_free(&p);
    run(500);
    quiet();
}

static void t_keepalive (void)
{
    up();
    peer_t p = client(get_req("/small.bin", true));
    sim_connect(&p, 80);
    size_t from = 0;
    for(int i = 0; i < 5; i++) {
        const char *file = i & 1 ? "/big.bin" : "/small.bin";
        UNTIL(got(&p, from, file), 5000);
        from = p.in_len;
        OK(p.sn >= 0 && !p.got_fin);
        run(300);
        const char *next = get_req(i & 1 ? "/small.bin" : "/big.bin", true);
        p.out = (const uint8_t *)next;
        p.out_len = strlen(next);
        p.out_pos = 0;
    }
    UNTIL(p.got_fin, 60000);                // idle: httpd gives up on it
    run(500);
    sim_peer_free(&p);
    quiet();
}

static void t_many (void)
{
    peer_t p[12];
    bool done[12] = {0};
    int left = 12, refused = 0;
    up();
    for(int i = 0; i < 12; i++) {
        p[i] = client(get_req("/big.bin", i & 1));
        sim_connect(&p[i], 80);
    }
    for(unsigned t = 0; left && t < 60000; t++) {
        tick();
        for(int i = 0; i < 12; i++) if(!done[i]) {
            if(p[i].refused) {              // as a browser: try again
                refused++;
                if(t % 200 == 0)
                    sim_connect(&p[i], 80);
            } else if(got(&p[i], 0, "/big.bin")) {
                done[i] = true;
                left--;
            } else
                OK(p[i].sn >= 0);
        }
    }
    OK(left == 0 && refused && w5500_tcp_stats.reclaimed);
    for(int i = 0; i < 12; i++) sim_peer_free(&p[i]);
    run(1000);
    quiet();
}

extern sys_state_t machine_state;

// While the machine works requests are served slowly, but all of them, and commands are not slowed down.
static void t_busy (void)
{
    peer_t p[4];
    unsigned left = 4;
    bool done[4] = {0};

    up();
    uint32_t t = sim.now;
    peer_t one = client(get_req("/big.bin", false));
    sim_connect(&one, 80);
    UNTIL(got(&one, 0, "/big.bin") && one.got_fin, 100000);
    unsigned idle_ms = sim.now - t;
    sim_peer_free(&one);
    run(500);

    machine_state = STATE_CYCLE;
    t = sim.now;
    for(int i = 0; i < 4; i++) {
        p[i] = client(get_req("/big.bin", false));
        sim_connect(&p[i], 80);
    }
    for(unsigned n = 0; left && n < 60000; n++) {
        tick();
        for(int i = 0; i < 4; i++) if(!done[i] && got(&p[i], 0, "/big.bin"))
            done[i] = true, left--;
    }
    unsigned busy_ms = sim.now - t;
    printf("    100 KB: %u ms idle; 4 x 100 KB: %u ms busy\n", idle_ms, busy_ms);
    OK(left == 0 && busy_ms > 4 * 100 * 1024 / 4096 * 20);
    run(5000);
    for(int i = 0; i < 4; i++) sim_peer_free(&p[i]);
    machine_state = STATE_IDLE;
    run(1000);
    quiet();
}

static void upload_one (size_t len, unsigned stall, unsigned rate, bool half_close)
{
    memfile_t *src = card_put("/src", len, len);
    size_t n;
    uint8_t *req = upload_req("/up.nc", src, &n);
    unsigned before = uploads_done;
    peer_t p = client("");
    p.out = req;
    p.out_len = n;
    p.head = head_len(req);
    p.rate_out = rate;
    p.fin_after_out = half_close;
    sd_stall = stall;
    sim_connect(&p, 80);
    UNTIL(uploads_done > before, 600000);
    sd_stall = 0;
    memfile_t *m = card_find("/up.nc");
    src = card_find("/src");
    OK(m && m->len == len && !memcmp(m->data, src->data, len));
    if(!half_close)
        UNTIL(got(&p, 0, "/ok.txt"), 5000);
    run(2000);
    sim_peer_free(&p);
    free(req);
    quiet();
}

static void t_upload (void)
{
    up();
    upload_one(50, 0, 1460, false);
    upload_one(300000, 0, 1460, false);
    upload_one(300000, 7, 1460, false);
    upload_one(60000, 150, 1460, false);    // the card stalls longer than anything polls
    upload_one(5000, 1, 3, false);
    upload_one(40000, 20, 1460, true);
}

static void t_upload_cut (void)
{
    up();
    for(int how = 0; how < 3; how++) {
        size_t n;
        uint8_t *req = upload_req("/cut.nc", card_put("/src", 100000, 9), &n);
        peer_t p = client("");
        p.out = req;
        p.out_len = how == 1 ? n / 2 : n;
        p.fin_after_out = how == 1;
        p.rate_out = 100;
        sim_connect(&p, 80);
        run(300);
        if(how == 0) sim_peer_reset(&p);
        if(how == 2) p.vanished = true;
        run(60000);
        sim_peer_free(&p);
        free(req);
        run(500);
        quiet();
        OK(uploads_done == 0);
    }
}

static void t_reset_mid (void)
{
    up();
    for(int i = 0; i < 60; i++) {
        peer_t p = client(get_req("/big.bin", i & 1));
        p.rate_in = 1 + i * 20;
        sim_connect(&p, 80);
        run(1 + i);
        got(&p, 0, "/big.bin");
        sim_peer_reset(&p);
        run(100);
        sim_peer_free(&p);
        quiet();
    }
}

static void t_half_close (void)
{
    up();
    peer_t p = client(get_req("/big.bin", false));
    p.fin_after_out = true;
    p.rate_in = 100;
    sim_connect(&p, 80);
    run(3000);
    OK(p.in_len > 0 || p.got_fin);          // httpd closes when told of the FIN: what it had sent must arrive
    got(&p, 0, "/big.bin");
    printf("    httpd delivered %u of 100000 bytes after the client's half-close\n", (unsigned)p.in_len);
    OK(p.got_fin);
    sim_peer_free(&p);
    run(500);
    quiet();
}

static void t_link_loss (void)
{
    up();
    peer_t p[4];
    for(int i = 0; i < 4; i++) {
        p[i] = client(get_req("/big.bin", false));
        p[i].rate_in = 20;
        sim_connect(&p[i], 80);
    }
    run(500);
    sim.cable = false;
    run(1500);
    sim.cable = true;                       // short: transfers go on
    for(int i = 0; i < 4; i++) {
        UNTIL(got(&p[i], 0, "/big.bin"), 30000);
        run(500);
        sim_peer_free(&p[i]);
    }
    run(500);
    quiet();
    for(int i = 0; i < 4; i++) {
        p[i] = client(get_req("/big.bin", false));
        p[i].rate_in = 20;
        sim_connect(&p[i], 80);
    }
    run(500);
    sim.cable = false;
    run(60000);
    OK(files_open == 0 && lwip_stats.mem.used == heap_base);
    sim.cable = true;
    run(3000);
    for(int i = 0; i < 4; i++) sim_peer_free(&p[i]);
    run(500);
    quiet();
}

// ---- tests: telnet ----

static void t_telnet (void)
{
    static char sent[4001], back[4001];
    size_t n = 0;
    up();
    for(int i = 0; i < 4000; i++) sent[i] = 'a' + (i * 7 + i / 26) % 26;
    peer_t p = client(sent), q = client("x");
    sim_connect(&p, 23);
    UNTIL(p.connected, 100);
    run(3000);                              // nobody reads: 1 KB in telnetd, the rest waits
    sim_connect(&q, 23);
    OK(q.refused);
    while(n < 4000) {
        int32_t c = hal.stream.read();
        if(c == -1) { OK(sim.now < 100000); tick(); continue; }
        back[n++] = c;
    }
    OK(!memcmp(sent, back, 4000));

    p.rate_in = 3;                          // more output than fits, to a slow reader
    size_t at = p.in_len;
    for(int i = 0; i < 40; i++) { char s[101]; memcpy(s, sent + i * 100, 100); s[100] = 0; hal.stream.write(s); }
    OK(blocked);
    UNTIL(p.in_len - at == 4000, 20000);
    OK(!memcmp(p.in + at, sent, 4000));
    sim_peer_reset(&p);
    run(200);
    OK(on_usb());
    sim_peer_free(&p);
    sim_connect(&q, 23);
    UNTIL(q.connected, 100);
    q.vanished = true;                      // no FIN, no RST
    hal.stream.write("ok\r\n");
    run(60000);
    OK(on_usb());
    sim_peer_free(&q);
    run(200);
    quiet();
}

static void t_telnet_idle (void)            // a client that goes away while nothing is being sent
{
    up();
    peer_t p = client("?");
    sim_connect(&p, 23);
    run(20);
    hal.stream.write("Grbl\r\n");
    run(30000);
    OK(p.sn >= 0);                          // idle but there: kept
    p.vanished = true;
    run(40000);
    OK(on_usb());
    sim_peer_free(&p);
    run(200);
    quiet();
}

// Output to telnet from inside an HTTP callback, more than the buffers hold
static peer_t *chatty;
static const char *chat_handler (http_request_t *request)
{
    static char line[101];
    memset(line, 'c', 100);
    for(int i = 0; i < 80; i++) hal.stream.write(line);
    return "/small.bin";
}

static void t_nested_output (void)
{
    static const httpd_uri_handler_t h[] = { { .uri = "/chat", .method = HTTP_Get, .handler = chat_handler } };
    up();
    httpd_register_uri_handlers(h, 1);
    peer_t p = client("?"), q = client(get_req("/chat", false));
    p.rate_in = 50;
    sim_connect(&p, 23);
    run(20);
    size_t at = p.in_len;
    sim_connect(&q, 80);
    UNTIL(got(&q, 0, "/small.bin"), 5000);
    UNTIL(p.in_len - at == 8000, 5000);
    OK(blocked);
    q.vanished = p.vanished = true;
    sim_peer_free(&q);
    sim_peer_free(&p);
    run(1000);
    quiet();
}

// ---- tests: the API itself, with a server that does what the real ones do rarely ----

static struct {
    unsigned refuse, hold_ms, abort_in, close_after;
    struct tcp_pcb *pcb;
    uint8_t *in;
    size_t in_len, sent, acked, to_send;
    unsigned accepts, errs, eofs, polls;
    uint32_t t_hold;
    uint16_t held;
    err_t err;
} raw;

enum { InNone, InAccept, InRecv, InSent, InPoll };

static void raw_push (void)
{
    static uint8_t chunk[777];
    while(raw.pcb && raw.sent < raw.to_send) {
        u16_t n = LWIP_MIN(sizeof(chunk), raw.to_send - raw.sent);
        for(u16_t i = 0; i < n; i++) chunk[i] = (raw.sent + i) * 31 >> 3;
        if(tcp_write(raw.pcb, chunk, n, raw.sent & 1 ? TCP_WRITE_FLAG_COPY : 0) != ERR_OK)
            break;
        raw.sent += n;
    }
    if(raw.pcb && raw.close_after && raw.sent == raw.to_send) {
        struct tcp_pcb *pcb = raw.pcb;
        raw.pcb = NULL;
        OK(tcp_close(pcb) == ERR_OK);
    } else if(raw.pcb)
        tcp_output(raw.pcb);
}

static err_t raw_abort (struct tcp_pcb *pcb) { tcp_abort(pcb); OK(raw.pcb == NULL); return ERR_ABRT; }

static void raw_err (void *arg, err_t err) { OK(arg == &raw && raw.pcb); raw.pcb = NULL; raw.errs++; raw.err = err; }

static err_t raw_recv (void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    OK(arg == &raw && pcb == raw.pcb);
    if(p == NULL) { raw.eofs++; raw.pcb = NULL; tcp_close(pcb); return ERR_OK; }
    if(raw.abort_in == InRecv) { pbuf_free(p); return raw_abort(pcb); }
    if(raw.refuse && rand() % raw.refuse) return ERR_MEM;
    raw.in = realloc(raw.in, raw.in_len + p->tot_len);
    pbuf_copy_partial(p, raw.in + raw.in_len, p->tot_len, 0);
    raw.in_len += p->tot_len;
    if(raw.hold_ms) { raw.held += p->tot_len; raw.t_hold = sim.now; } else tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t raw_sent (void *arg, struct tcp_pcb *pcb, u16_t len)
{
    OK(pcb == raw.pcb && len);
    raw.acked += len;
    OK(raw.acked <= raw.sent);
    if(raw.abort_in == InSent) return raw_abort(pcb);
    raw_push();
    return ERR_OK;
}

static err_t raw_poll (void *arg, struct tcp_pcb *pcb)
{
    raw.polls++;
    return raw.abort_in == InPoll ? raw_abort(pcb) : ERR_OK;
}

static err_t raw_accept (void *arg, struct tcp_pcb *pcb, err_t err)
{
    raw.accepts++;
    if(raw.pcb) return ERR_CONN;
    raw.pcb = pcb;
    raw.sent = raw.acked = raw.in_len = raw.held = 0;
    tcp_arg(pcb, &raw);
    tcp_err(pcb, raw_err);
    if(raw.abort_in == InAccept) return raw_abort(pcb);
    tcp_recv(pcb, raw_recv);
    tcp_sent(pcb, raw_sent);
    tcp_poll(pcb, raw_poll, 2);
    raw_push();
    return ERR_OK;
}

static void raw_up (void)
{
    telnet_on = http_on = ws_on = false;
    power_on();
    run(500);
    w5500_tcp_set_port(NetSvc_Http, 7777);
    struct tcp_pcb *l = tcp_new_ip_type(IPADDR_TYPE_ANY);
    OK(l && tcp_bind(l, IP_ANY_TYPE, 7777) == ERR_OK && (l = tcp_listen(l)));
    tcp_accept(l, raw_accept);
    UNTIL(sim_listening(7777) == 4, 100);
    heap_base = lwip_stats.mem.used;
}

static void raw_quiet (void)
{
    OK(raw.pcb == NULL && lwip_stats.mem.used == heap_base && sim_listening(7777) == 4);
}

static void check_pattern (peer_t *p)
{
    for(size_t i = 0; i < p->in_len; i++) OK(p->in[i] == (uint8_t)(i * 31 >> 3));
}

static void t_raw_refuse (void)
{
    raw_up();
    for(int i = 0; i < 2; i++) {
        memfile_t *m = card_put("/src", 60000, 5);
        peer_t p = client("");
        p.out = m->data;
        p.out_len = m->len;
        p.fin_after_out = true;
        raw.refuse = i ? 0 : 4;
        raw.hold_ms = i ? 40 : 0;
        raw.eofs = 0;
        sim_connect(&p, 7777);
        for(unsigned t = 0; !raw.eofs && t < 100000; t++) {
            tick();
            if(raw.held && raw.pcb && sim.now - raw.t_hold >= raw.hold_ms) { uint16_t n = raw.held; raw.held = 0; tcp_recved(raw.pcb, n); }
        }
        OK(raw.eofs == 1 && raw.in_len == m->len && !memcmp(raw.in, m->data, m->len));
        run(1000);
        sim_peer_free(&p);
        raw_quiet();
    }
    free(raw.in);
    raw.in = NULL;
}

static void t_raw_close_unsent (void)
{
    raw_up();
    raw.close_after = 1;
    for(int i = 1; i < 40; i++) {
        raw.to_send = i * 997;
        peer_t p = client("");
        p.rate_in = 1 + i * 37;
        p.ack_delay = i % 7 * 10;
        sim_connect(&p, 7777);
        UNTIL(p.got_fin, 60000);
        OK(p.in_len == raw.to_send);
        check_pattern(&p);
        OK(raw.errs == 0);
        run(500);
        sim_peer_free(&p);
        raw_quiet();
    }
    OK(sim.lossy_discon == 0);
}

static void t_raw_abort (void)
{
    raw_up();
    raw.to_send = 50000;
    for(int where = InAccept; where <= InPoll; where++) {
        raw.abort_in = where;
        raw.errs = 0;
        peer_t p = client("hello");
        sim_connect(&p, 7777);
        run(3000);
        OK(raw.errs == 1 && raw.err == ERR_ABRT && (p.got_fin || p.got_rst));
        check_pattern(&p);
        sim_peer_free(&p);
        run(100);
        raw_quiet();
    }
}

static void t_raw_err (void)
{
    raw_up();
    raw.to_send = 50000;
    peer_t p = client("hello"), q = client("again");
    p.rate_in = 0;
    sim_connect(&p, 7777);
    run(2100);
    OK(raw.acked == 0 && raw.sent <= 4096 && raw.polls == 2);  // nothing read: nothing reported as sent
    sim_connect(&q, 7777);                      // the server refuses a second one
    run(100);
    OK(raw.accepts == 2 && (q.got_fin || q.got_rst) && raw.pcb);
    sim_peer_reset(&p);
    run(5);
    OK(raw.errs == 1 && raw.err == ERR_RST);
    sim_peer_free(&p);
    sim_peer_free(&q);
    p = client("");
    p.stubborn = true;                          // never closes its side
    raw.to_send = 10;
    raw.close_after = 1;
    sim_connect(&p, 7777);
    run(3000);
    OK(p.got_fin && p.in_len == 10);
    sim_peer_free(&p);
    run(100);
    raw_quiet();
}

// ---- tests: websockets ----

typedef struct {
    peer_t p;
    uint8_t *out;
    size_t cap, parsed, text_len, pong_len;
    char *text;
    unsigned pings, pongs;
    bool open, rejected, mute;      // mute: does not answer pings
} ws_t;

static void ws_say (ws_t *w, const void *data, size_t len)
{
    if(w->p.out_len + len > w->cap)
        w->p.out = w->out = realloc(w->out, w->cap = (w->p.out_len + len) * 2);
    memcpy(w->out + w->p.out_len, data, len);
    w->p.out_len += len;
}

static void ws_frame (ws_t *w, uint8_t token, const void *data, size_t len)
{
    uint8_t h[8], m[4], *b = malloc(len + 1);
    int n = 0;

    h[n++] = token;
    h[n++] = 0x80 | (len < 126 ? len : 126);
    if(len >= 126) { h[n++] = len >> 8; h[n++] = len; }
    for(int i = 0; i < 4; i++) h[n++] = m[i] = rand();
    for(size_t i = 0; i < len; i++) b[i] = ((const uint8_t *)data)[i] ^ m[i & 3];
    ws_say(w, h, n);
    ws_say(w, b, len);
    free(b);
    if((token & 0xF) == 8) w->open = false; // websocketd returns the payload with no frame around it
}

static void ws_text (ws_t *w, const char *s) { ws_frame(w, 0x81, s, strlen(s)); }

static void ws_open (ws_t *w, const char *protocol)
{
    char s[400];
    memset(w, 0, sizeof(*w));
    w->p = client("");
    sprintf(s, "GET / HTTP/1.1\r\nHost: cnc\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n%s%s%s\r\n",
             protocol ? "Sec-WebSocket-Protocol: " : "", protocol ? protocol : "", protocol ? "\r\n" : "");
    ws_say(w, s, strlen(s));
    sim_connect(&w->p, 81);
}

static void ws_read (ws_t *w)
{
    uint8_t *in = w->p.in + w->parsed, *e;
    size_t n = w->p.in_len - w->parsed;

    if(n && !w->open && !w->rejected && w->parsed == 0) {
        if((e = memmem(in, n, "\r\n\r\n", 4)) == NULL)
            return;
        if((w->open = !memcmp(in, "HTTP/1.1 101", 12)))
            OK(memmem(in, e - in, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", 50));
        else
            w->rejected = true;
        w->parsed += e + 4 - in;
        ws_read(w);
        return;
    }

    while(w->open && n >= 2) {
        size_t len = in[1], h = 2;
        OK(len <= 126 && (in[0] & 0xF0) == 0x80); // unmasked, not fragmented
        if(len == 126) { if(n < 4) return; len = in[2] << 8 | in[3]; h = 4; }
        if(n < h + len) return;
        switch(in[0] & 0xF) {
            case 1: case 2:
                w->text = realloc(w->text, w->text_len + len + 1);
                memcpy(w->text + w->text_len, in + h, len);
                w->text[w->text_len += len] = '\0';
                break;
            case 9: w->pings++; if(!w->mute) ws_frame(w, 0x8A, in + h, len); break;
            case 10: w->pongs++; w->pong_len += len; break;
            default: OK(!"opcode");
        }
        w->parsed += h + len;
        in += h + len;
        n -= h + len;
    }
}

static void ws_free (ws_t *w)
{
    sim_peer_free(&w->p);
    free(w->out);
    free(w->text);
    memset(w, 0, sizeof(*w));
    w->p.sn = -1;
}

static void ws_run (ws_t *w, unsigned t) { while(t--) { tick(); ws_read(w); } }

#define WS_UNTIL(w, cond, limit) do { unsigned t_ = limit; while(!(cond) && t_--) { tick(); ws_read(w); } OK(cond); } while(0)

static bool on_ws (void) { return hal.stream.type == StreamType_WebSocket; }

static size_t machine_read (char *buf, size_t max)
{
    int32_t c;
    size_t n = 0;
    while(n < max && (c = hal.stream.read()) != -1) buf[n++] = c;
    return n;
}

static void ws_expect (ws_t *w, const char *s) // what the machine gets, all of it and no more
{
    char buf[4096];
    size_t n = 0, len = strlen(s);
    for(unsigned t = 0; t < 2000 && n < len; t++) { ws_run(w, 1); n += machine_read(buf + n, sizeof(buf) - n); }
    ws_run(w, 20);
    n += machine_read(buf + n, sizeof(buf) - n);
    OK(n == len && !memcmp(buf, s, len));
}

static void t_ws_handshake (void)
{
    ws_t w;
    up();
    for(int how = 0; how < 3; how++) {
        ws_open(&w, how == 2 ? "arduino" : NULL);
        w.p.rate_out = how == 1 ? 7 : 1460; // in many segments
        WS_UNTIL(&w, w.open, 1000);
        ws_run(&w, 5);
        OK(on_ws());
        ws_text(&w, "G0X1\n");
        ws_expect(&w, "G0X1\n");
        sim_peer_reset(&w.p);
        run(50);
        OK(on_usb());
        ws_free(&w);
        quiet();
    }
    memset(&w, 0, sizeof(w));
    w.p = client("GET / HTTP/1.1\r\nHost: cnc\r\n\r\n");
    sim_connect(&w.p, 81);
    WS_UNTIL(&w, w.rejected && w.p.got_fin, 1000);
    run(500);
    ws_free(&w);
    quiet();
}

static void t_ws_frames (void)
{
    static const size_t sizes[] = { 1, 5, 124, 125, 126, 127, 300, 1000 };
    static char s[2000];
    ws_t w;
    up();
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    for(int rate = 0; rate < 3; rate++) {
        w.p.rate_out = (unsigned []){ 1460, 1, 13 }[rate];
        for(unsigned i = 0; i < 8; i++) {
            for(size_t k = 0; k < sizes[i]; k++) s[k] = 'a' + (k * 7 + i) % 26;
            s[sizes[i]] = '\0';
            ws_text(&w, s);
            ws_expect(&w, s);
        }
        unsigned rate_out = w.p.rate_out;
        ws_frame(&w, 0x01, "G1X", 3);       // fragments, with a ping between
        ws_run(&w, 60);
        w.p.rate_out = 1460;                // in one piece: see t_bug_split_ping()
        ws_frame(&w, 0x89, "mid", 3);
        ws_run(&w, 5);
        w.p.rate_out = rate_out;
        ws_frame(&w, 0x00, "10Y2", 4);
        ws_run(&w, 60);
        w.p.rate_out = 1460;                // the last one in one piece: see t_bug_last_fragment()
        ws_frame(&w, 0x80, "0\n", 2);
        ws_run(&w, 5);
        w.p.rate_out = rate_out;
        ws_frame(&w, 0x82, "G4\n", 3);
        ws_expect(&w, "G1X10Y20\nG4\n");
        OK(w.pongs == rate * 2 + 1 && w.p.sn >= 0);
        memset(s, 'p', 125);
        w.p.rate_out = 1460;
        ws_frame(&w, 0x89, s, 125);
        ws_run(&w, 500);
        OK(w.pongs == rate * 2 + 2);
    }
    OK(w.pong_len == 3 * 128);
    ws_frame(&w, 0x88, "\x03\xE8", 2);
    ws_run(&w, 1500);
    OK(w.p.got_fin && on_usb());
    ws_free(&w);
    run(500);
    quiet();
}

// A sender that counts characters, as senders do: never more than the machine's 1023 bytes unread
typedef struct { ws_t *w; const char *src; size_t len, said, taken; unsigned held; } stream_t;

static void stream_step (stream_t *g, unsigned machine)
{
    char b[64], f[200];
    size_t n = machine_read(b, LWIP_MIN(machine, sizeof(b)));
    OK(!memcmp(b, g->src + g->taken, n));
    g->taken += n;
    while(g->said < g->len) {
        size_t line = strchr(g->src + g->said, '\n') + 1 - (g->src + g->said);
        if(g->said + line - g->taken > 1023) { g->held++; break; }
        memcpy(f, g->src + g->said, line);
        ws_frame(g->w, 0x81, f, line);
        g->said += line;
    }
}

static char *gcode (size_t len)
{
    char *s = malloc(len + 64);
    size_t n = 0;
    while(n < len) n += sprintf(s + n, "G%dX%.3fY%.3fF%d\n", rand() % 4, (rand() % 100000) / 1000.0, (rand() % 100000) / 1000.0, rand() % 3000);
    return s;
}

static void t_ws_stream (void)
{
    ws_t w;
    char *src = gcode(60000);
    stream_t g = { .w = &w, .src = src, .len = strlen(src) };
    unsigned oks = 0;
    up();
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    ws_run(&w, 5);
    while(g.taken < g.len) {
        size_t before = g.taken;
        OK(sim.now < 200000);
        stream_step(&g, sim.now / 4000 % 2 ? 3 : 50);
        for(size_t i = before; i < g.taken; i++) if(src[i] == '\n') { hal.stream.write("ok\r\n"); oks++; }
        ws_run(&w, 1);
    }
    ws_run(&w, 100);
    OK(g.held && w.text_len == oks * 4);
    for(size_t i = 0; i < w.text_len; i += 4) OK(!memcmp(w.text + i, "ok\r\n", 4));
    free(src);

    size_t at = w.text_len;                 // a report the size of $$'s, to a slow reader
    src = gcode(9000);
    w.p.rate_in = 40;
    w.p.ack_delay = 30;
    for(char *l = src, *e; *l; l = e + 1) { e = strchr(l, '\n'); *e = '\0'; hal.stream.write(l); *e = '\n'; hal.stream.write("\n"); }
    OK(blocked);
    WS_UNTIL(&w, w.text_len - at >= strlen(src), 20000);
    OK(!strcmp(w.text + at, src));
    free(src);
    ws_free(&w);
    run(500);
    quiet();
}

static void t_ws_pong_full (void)           // the reader is slow, output fills the socket, and pings must still be answered
{
    ws_t w;
    char *src = gcode(20000);
    up();
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    w.p.rate_in = 5;
    for(size_t i = 0; src[i]; i += 100) {
        char b[101] = {0};
        memcpy(b, src + i, strnlen(src + i, 100));
        hal.stream.write(b);
        if(i % 3000 == 0) ws_frame(&w, 0x89, "are you there", 13);
        if(strlen(b) < 100) break;
    }
    ws_run(&w, 10000);
    OK(!strcmp(w.text, src) && w.pongs == (strlen(src) + 2999) / 3000);
    free(src);
    ws_free(&w);
    run(500);
    quiet();
}

static void t_ws_clients (void)
{
    ws_t a, b, c;
    up();
    ws_open(&a, NULL);
    WS_UNTIL(&a, a.open, 1000);
    ws_open(&b, NULL);
    WS_UNTIL(&b, b.open, 1000);
    ws_open(&c, NULL);
    OK(c.p.refused);
    ws_free(&c);
    ws_text(&b, "FROM B\n");                // open, but not in control
    ws_text(&a, "FROM A\n");
    ws_run(&b, 30);
    ws_expect(&a, "FROM A\n");
    hal.stream.write("ok\r\n");
    for(int i = 0; i < 40000; i++) { tick(); ws_read(&a); ws_read(&b); }
    OK(a.open && b.open && a.p.sn >= 0 && b.p.sn >= 0 && a.text_len == 4 && b.text_len == 0 && b.pings > 5);
    ws_free(&a);                            // the one in control goes
    run(20);
    OK(on_usb() && sim_listening(81) == 1);
    ws_open(&c, NULL);
    WS_UNTIL(&c, c.open, 1000);
    ws_text(&c, "FROM C\n");
    ws_expect(&c, "FROM C\n");
    ws_free(&b);
    ws_free(&c);
    run(500);
    quiet();
}

static void t_ws_dead (void)
{
    ws_t w, n;
    up();
    for(int how = 0; how < 3; how++) {      // vanished idle, vanished with output on its way, there but not answering pings
        ws_open(&w, NULL);
        WS_UNTIL(&w, w.open, 1000);
        ws_run(&w, 2000);
        if(how == 1) { for(int i = 0; i < 40; i++) hal.stream.write("0123456789012345678901234567890123456789012345678\n"); }
        w.p.vanished = how < 2;
        w.mute = true;
        uint32_t t = sim.now;
        while(on_ws()) { OK(sim.now - t < 30000); ws_run(&w, 1); }
        uint32_t freed = sim.now - t;
        while(sim_listening(81) < 2) { OK(sim.now - t < 60000); ws_run(&w, 1); }
        printf("    %s: stream free after %u ms, socket after %u ms\n", (const char *[]){ "vanished idle", "vanished in output", "no pongs" }[how],
                (unsigned)freed, (unsigned)(sim.now - t));
        ws_open(&n, NULL);
        WS_UNTIL(&n, n.open, 1000);
        ws_text(&n, "G0\n");
        ws_expect(&n, "G0\n");
        ws_free(&n);
        ws_free(&w);
        run(500);
        quiet();
    }
}

static void t_ws_telnet (void)              // each takes the stream from the other, and it goes back when one leaves
{
    ws_t w;
    peer_t p = client("T1\n");
    messages = true;
    up();
    sim_connect(&p, 23);
    UNTIL(hal.stream.type == StreamType_Telnet, 100);
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    ws_run(&w, 50);
    OK(on_ws() && strstr(w.text, "GrblHAL"));
    ws_text(&w, "W1\n");
    ws_expect(&w, "W1\n");
    sim_peer_free(&p);
    ws_run(&w, 50);
    OK(on_usb());                           // stream.c goes to the one before the leaver, also if that was not in control
    ws_free(&w);
    run(50);
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open && on_ws(), 1000);
    p = client("T2\n");
    sim_connect(&p, 23);
    ws_run(&w, 100);
    OK(hal.stream.type == StreamType_Telnet);
    ws_expect(&w, "T2\n");
    sim_peer_reset(&p);
    ws_run(&w, 100);
    OK(on_ws());
    ws_text(&w, "W2\n");
    ws_expect(&w, "W2\n");
    ws_free(&w);
    sim_peer_free(&p);
    run(500);
    OK(on_usb());
    quiet();
}

static void t_ws_takeover_blocked (void)    // telnet full and its client dead when a websocket takes over: the messages block
{
    ws_t w;
    peer_t p = client("?");
    messages = true;
    up();
    sim_connect(&p, 23);
    UNTIL(hal.stream.type == StreamType_Telnet, 100);
    p.rate_in = 0;
    for(int i = 0; i < 15; i++) hal.stream.write("0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789");
    ws_open(&w, NULL);
    p.vanished = true;
    WS_UNTIL(&w, w.open, 40000);
    ws_run(&w, 20000);
    OK(w.open);
    ws_free(&w);
    run(50);
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open && on_ws(), 1000);
    ws_text(&w, "OK\n");
    ws_expect(&w, "OK\n");
    ws_free(&w);
    sim_peer_free(&p);
    run(500);
    quiet();
}

// ---- websocketd.c bugs fixed by websocket_freeze_and_overflow.patch ----

static void bug (const uint8_t token[3], const char *text[3], bool split)
{
    ws_t w;
    up();
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    for(int i = 0; i < 3 && token[i]; i++) {
        ws_run(&w, 10);
        w.p.rate_out = split ? 7 : 1460;    // the header and one character first
        ws_frame(&w, token[i], text[i], strlen(text[i]));
    }
    ws_expect(&w, "G0X1\n");
    ws_free(&w);
}

static void t_bug_last_fragment (void) { bug((uint8_t [3]){ 0x01, 0x80 }, (const char *[3]){ "G0", "X1\n" }, true); }
static void t_bug_stray_continuation (void) { bug((uint8_t [3]){ 0x80, 0x81 }, (const char *[3]){ "xx", "G0X1\n" }, false); }
static void t_bug_empty_frame (void) { bug((uint8_t [3]){ 0x81, 0x81 }, (const char *[3]){ "", "G0X1\n" }, false); }

static void t_bug_split_ping (void) { bug((uint8_t [3]){ 0x89, 0x81 }, (const char *[3]){ "0123456789012345678901234567890", "G0X1\n" }, true); }

static void t_bug_second_frame (void)       // from a client that is not in control: a ping behind a text frame
{
    ws_t a, b;
    up();
    ws_open(&a, NULL);
    WS_UNTIL(&a, a.open, 1000);
    ws_open(&b, NULL);
    WS_UNTIL(&b, b.open, 1000);
    ws_text(&b, "M5\n");
    ws_frame(&b, 0x89, "Hi", 2);
    ws_run(&b, 1000);
    OK(b.pongs == 1);
    ws_free(&a);
    ws_free(&b);
}

static unsigned out_of_step;

static void t_bug_takeover (void)           // telnet takes the stream while the sender has lines on their way
{
    up();
    for(int round = 0; round < 60; round++) {
        ws_t w;
        char l[40];
        size_t said = 0, taken = 0;
        unsigned line = 0;
        int32_t c;
        peer_t p = client("");
        ws_open(&w, NULL);
        WS_UNTIL(&w, w.open && on_ws(), 1000);
        w.p.rate_out = 5 + rand() % 200;
        for(int t = 0; t < 300; t++) {
            while(t < 110 && said - taken < 980) {
                said += sprintf(l, "G1X%uY%uF%u\n", line, line * 7 % 1000, 100 + line % 13);
                line++;
                ws_text(&w, l);
            }
            if(t == 100) sim_connect(&p, 23);
            if(on_ws()) for(int i = 0; i < 4 && (c = hal.stream.read()) != -1; i++) taken++;
            ws_run(&w, 1);
        }
        w.p.rate_out = 1460;
        unsigned pongs = w.pongs;
        ws_frame(&w, 0x89, "Hi", 2);
        ws_run(&w, 100);
        out_of_step += w.pongs != pongs + 1;
        printf("    round %d: %s\n", round, !w.p.connected || w.p.got_fin || w.p.got_rst ? "closed" : w.pongs == pongs + 1 ? "in step" : "out of step");
        fflush(stdout);
        sim_peer_free(&p);
        ws_free(&w);
        run(100);
        while(hal.stream.read() != -1);
    }
    OK(out_of_step == 0);
}

static void t_bug_closing (void)            // G-code from a client that has not answered four pings, or behind its close frame
{
    up();
    for(int how = 0; how < 2; how++) {
        ws_t w;
        ws_open(&w, NULL);
        WS_UNTIL(&w, w.open && on_ws(), 1000);
        if(how == 0) {
            ws_frame(&w, 0x88, "", 0);
            ws_text(&w, "G0X1\n");
            ws_run(&w, 100);
        } else {
            w.mute = true;
            for(int i = 0; i < 1500 && w.p.sn >= 0 && !w.p.got_fin; i++) {
                ws_text(&w, "\n");
                ws_run(&w, 10);
                while(hal.stream.read() != -1);
            }
        }
        printf("    %s: survived\n", how ? "no pongs" : "behind close");
        fflush(stdout);
        ws_free(&w);
        run(15000);
    }
}

static void t_bug_overflow (void)           // 1500 characters to a machine that is not reading
{
    ws_t w;
    char *src = gcode(1500), buf[2000];
    up();
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    ws_frame(&w, 0x81, src, 1500);
    ws_run(&w, 1000);
    size_t n = 0;
    for(int i = 0; i < 100; i++) { n += machine_read(buf + n, sizeof(buf) - n); ws_run(&w, 5); }
    printf("    %u of 1500 characters arrived\n", (unsigned)n);
    OK(n == 1500 && !memcmp(buf, src, n));
    free(src);
    ws_free(&w);
}

static void t_bug_split_v3_text (void)      // a text frame to the WebUI over two segments
{
    ws_t w;
    webui = true;
    up();
    ws_open(&w, "webui-v3");
    WS_UNTIL(&w, w.open, 1000);
    w.p.rate_out = 10;
    ws_text(&w, "PING:0123456789012345678901234567890123456789");
    ws_run(&w, 100);
    ws_free(&w);
}

// ---- tests: the WebUI's own handlers, and pages as a browser loads them ----

static bool has (peer_t *p, const char *s) { return p->in_len && memmem(p->in, p->in_len, s, strlen(s)); }

static void web_get (const char *uri, const char *expect)
{
    peer_t p = client(get_req(uri, false));
    sim_connect(&p, 80);
    UNTIL(p.got_fin, 3000);
    if(!has(&p, expect)) { fprintf(stderr, "%s: %.*s\n", uri, (int)p.in_len, p.in); OK(!"the expected answer"); }
    run(300);
    sim_peer_free(&p);
}

static void t_webui (void)
{
    ws_t w;
    webui = true;
    up();
    memfile_t *m = card_put("/www/index.html.gz", 150000, 4);
    card_put("/job.nc", 5000, 5);
    heap_base = lwip_stats.mem.used;

    peer_t p = client(get_req("/", false));
    sim_connect(&p, 80);
    UNTIL(p.got_fin, 5000);
    OK(got(&p, 0, "/www/index.html.gz") && has(&p, "Content-Encoding: gzip") && has(&p, "text/html"));
    sim_peer_free(&p);

    web_get("/sdfiles?path=/&action=list&filename=all", "\"name\":\"job.nc\"");
    web_get("/sdfiles?path=/&action=delete&filename=job.nc", "job.nc deleted");
    OK(card_find("/job.nc") == NULL);
    web_get("/command?cmd=%5BESP800%5Djson%3Dyes", "\"WebSocketPort\":\"81\"");
    web_get("/command?cmd=%5BESP420%5Djson%3Dyes", "\"status\"");

    web_get("/command?cmd=G0X1", "200 OK");         // no websocket: goes nowhere, as in the lwIP build
    ws_open(&w, "webui-v3");
    WS_UNTIL(&w, w.open, 1000);
    ws_run(&w, 50);
    OK(on_ws() && w.text && strstr(w.text, "currentID:"));
    web_get("/command?cmd=G0X1Y2", "200 OK");
    ws_expect(&w, "G0X1Y2\n");
    unsigned n = rt_count;
    web_get("/command?cmd=%3F", "200 OK");
    OK(rt_count == n + 1 && rt_last == '?');

    size_t len;                                     // the real upload handler
    memfile_t *src = card_put("/src", 40000, 6);
    uint8_t *req = upload_req("/new.nc", src, &len);
    p = client("");
    p.out = req;
    p.out_len = len;
    memcpy(strstr((char *)req, "/upload"), "/upload", 7);
    sim_connect(&p, 80);
    UNTIL(p.got_fin, 5000);
    m = card_find("/new.nc");
    src = card_find("/src");
    OK(has(&p, "\"status\":\"ok\"") && m && m->len == src->len && !memcmp(m->data, src->data, m->len));
    sim_peer_free(&p);
    free(req);
    ws_free(&w);
    run(1000);
    quiet();
}

static void t_page_reload (void)            // six at once and a websocket, then again before the old page is gone
{
    static const char *files[6] = { "/www/index.html.gz", "/small.bin", "/big.bin", "/ok.txt", "/small.bin", "/big.bin" };
    ws_t w[2];
    peer_t p[6];
    webui = true;
    up();
    card_put("/www/index.html.gz", 150000, 4);
    memset(w, 0, sizeof(w));
    w[0].p.sn = w[1].p.sn = -1;
    for(int page = 0; page < 6; page++) {
        ws_t *now = &w[page & 1], *old = &w[!(page & 1)];
        bool done[6] = {0};
        int left = 6;
        for(int i = 0; i < 6; i++) { p[i] = client(get_req(i ? files[i] : "/", true)); sim_connect(&p[i], 80); }
        ws_open(now, "webui-v3");
        for(unsigned t = 0; left || !now->open; t++) {
            OK(t < 20000);
            if(t == (page & 3) * 7) switch(page % 3) { // how the old page leaves
                case 0: ws_frame(old, 0x88, "\x03\xE9", 2); break;
                case 1: old->p.fin_after_out = true; break;
                case 2: sim_peer_reset(&old->p); break;
            }
            tick();
            ws_read(now);
            if(old->out) ws_read(old);
            for(int i = 0; i < 6; i++) if(!done[i]) {
                if(p[i].refused) { if(t % 250 == 0) sim_connect(&p[i], 80); } // a browser's SYN is repeated
                else if(got(&p[i], 0, files[i])) { done[i] = true; left--; }
                else OK(p[i].sn >= 0);
            }
        }
        ws_run(now, 1200);
        ws_free(old);
        OK(on_ws());
        web_get("/command?cmd=G1X5", "200 OK");
        ws_expect(now, "G1X5\n");
        for(int i = 0; i < 6; i++) sim_peer_free(&p[i]);
        run(100);
    }
    ws_free(&w[0]);
    ws_free(&w[1]);
    run(500);
    quiet();
}

static void t_ws_busy (void)                // G-code, a slow upload and six downloads at once; how fast is a '?'
{
    ws_t w;
    peer_t p[6], u = client("");
    char *src = gcode(80000);
    stream_t g = { .w = &w, .src = src, .len = strlen(src) };
    size_t n;
    unsigned worst = 0, sum = 0, asked = 0, answered = 0;
    uint32_t t_asked = 0;
    memfile_t *file = card_put("/src", 400000, 3);
    uint8_t *req = upload_req("/up.nc", file, &n);
    up();
    ws_open(&w, NULL);
    WS_UNTIL(&w, w.open, 1000);
    u.out = req;
    u.out_len = n;
    sd_stall = 4;
    sim_connect(&u, 80);
    for(int i = 0; i < 6; i++) { p[i] = client(get_req("/big.bin", false)); sim_connect(&p[i], 80); }
    rt_count = 0;
    while(uploads_done == 0 || g.taken < g.len) {
        OK(sim.now < 300000);
        for(int i = 0; i < 6; i++) if(p[i].refused ? sim.now % 200 == 0 : p[i].got_fin) {
            if(p[i].got_fin) got(&p[i], 0, "/big.bin");
            sim_peer_free(&p[i]);
            p[i] = client(get_req("/big.bin", false));
            sim_connect(&p[i], 80);
        }
        if(rt_count > answered) {
            answered = rt_count;
            sum += rt_time - t_asked;
            worst = LWIP_MAX(worst, rt_time - t_asked);
        }
        if(asked == answered && sim.now - t_asked >= 200) {
            ws_frame(&w, 0x81, "?", 1);
            asked++;
            t_asked = sim.now;
        }
        stream_step(&g, 20);
        ws_run(&w, 1);
    }
    file = card_find("/src");
    memfile_t *m = card_find("/up.nc");
    OK(m && m->len == file->len && !memcmp(m->data, file->data, m->len));
    printf("    '?' among G-code, with an upload and downloads from a card taking 4 ms an access: mean %u, worst %u ms of %u\n", sum / answered, worst, answered);
    OK(answered > 20 && worst <= 60);
    sd_stall = 0;
    for(int i = 0; i < 6; i++) sim_peer_free(&p[i]);
    sim_peer_free(&u);
    ws_free(&w);
    free(src);
    free(req);
    run(3000);
    quiet();
}

static void t_throughput (void)             // to a client that delays its acknowledges
{
    up();
    card_put("/m.bin", 1000000, 8);
    for(int c = 0; c < 4; c += 3) for(unsigned delay = 40; delay <= 200; delay += 160) {
        peer_t p[4];
        uint32_t t = sim.now;
        for(int i = 0; i <= c; i++) {
            p[i] = client(get_req("/m.bin", false));
            p[i].rate_in = 12000;
            p[i].delayed_ack = delay;
            sim_connect(&p[i], 80);
        }
        for(int i = 0; i <= c; i++) UNTIL(got(&p[i], 0, "/m.bin"), 400000);
        printf("    %d x 1 MB, single segments acknowledged after %u ms: %u KB/s\n", c + 1, delay, (c + 1) * 1000000u / (unsigned)(sim.now - t));
        for(int i = 0; i <= c; i++) sim_peer_free(&p[i]);
        run(500);
    }
    quiet();
}

// ---- randomized ----

static unsigned rounds = 400;

// Websocket clients that stream numbered lines, counting characters, and leave in every way there is

static struct { ws_t w; unsigned id, line; size_t said, taken; bool leaving; } snd[3];
static unsigned snd_id, snd_sessions, snd_lines, snd_control;

static void senders_byte (char c) // from the one in control: its lines in order from the first, none missing
{
    static char l[40];
    static unsigned n, id, next;
    unsigned i, k;

    for(k = 0; k < 3; k++) if(snd[k].id == id) snd[k].taken++;
    if(n == 0 && c != 'N') OK(!"a line's start");
    if(c == 'N') n = 0; // a session may end within a line
    OK(n < sizeof(l) - 1);
    l[n++] = c;
    if(c != '\n') return;
    l[n] = '\0';
    n = 0;
    OK(sscanf(l, "N%u %u", &k, &i) == 2);
    if(k != id) {
        OK(k > id && i == 0);
        id = k;
        next = 0;
        snd_control++;
        for(k = 0; k < 3; k++) if(snd[k].id == id) snd[k].taken = strlen(l);
    }
    OK(i == next);
    next++;
    snd_lines++;
}

static void senders_step (void)
{
    for(int k = 0; k < 3; k++) {
        ws_t *w = &snd[k].w;
        if(w->p.sn < 0) {
            if(rand() % 300 == 0) {
                ws_free(w);
                ws_open(w, rand() & 1 ? "arduino" : NULL);
                w->p.rate_in = 5 + rand() % 1400;
                w->p.rate_out = 5 + rand() % 1400;
                w->p.ack_delay = rand() % 60;
                w->p.stubborn = rand() % 8 == 0;
                w->mute = rand() % 10 == 0;
                snd_sessions += !w->p.refused;
                snd[k].id = ++snd_id;
                snd[k].line = snd[k].said = snd[k].taken = snd[k].leaving = 0;
            }
            continue;
        }
        ws_read(w);
        for(size_t i = 0; i + 4 <= w->text_len; i += 4) if(i + 40 > w->text_len) OK(!memcmp(w->text + i, "ok\r\n", 4));
        if(!w->open || snd[k].leaving)
            continue;
        // One line until it is seen to have control: see t_bug_second_frame()
        while(snd[k].taken ? snd[k].said - snd[k].taken < 980 : snd[k].said == 0) {
            char l[40];
            snd[k].said += sprintf(l, "N%u %u\n", snd[k].id, snd[k].line++);
            ws_text(w, l);
        }
        if(rand() % 8000 == 0) {
            snd[k].leaving = true;
            switch(rand() % 4) {
                case 0: ws_frame(w, 0x88, "", 0); break;
                case 1: w->p.fin_after_out = true; break;
                case 2: sim_peer_reset(&w->p); break;
                case 3: w->p.vanished = true; break;
            }
        }
    }
}

static struct { peer_t p; uint8_t *out; size_t in, len; unsigned total, sessions; bool idle; } term;

static uint8_t term_byte (size_t i) { return 'A' + (i * 7 + i / 50) % 50; }

// A terminal that talks all the time, to a machine that listens some of the time and answers a little.
static void term_step (void)
{
    int32_t c;

    if(term.out == NULL) {
        term.out = malloc(term.len = 200000);
        for(size_t i = 0; i < term.len; i++) term.out[i] = term_byte(i);
    }
    if(term.p.sn < 0 && sim.now % 500 == 0) {
        sim_peer_free(&term.p);
        term.p = client("");
        term.p.out = term.out;
        term.p.out_len = term.len;
        sim_connect(&term.p, 23);
        term.sessions += !term.p.refused;
        term.in = 0;
    }
    senders_step();
    if(sim.now % 1000 == 0) term.idle = rand() & 1;
    if(!term.idle) for(int i = 0; i < 20 && (c = hal.stream.read()) != -1; i++) {
        if(hal.stream.type == StreamType_Telnet) {
            OK(c == term_byte(term.in));
            term.in++;
        } else
            senders_byte(c);
        if(++term.total % 100 == 0) hal.stream.write("ok\r\n");
    }
    for(size_t i = 0; i + 4 <= term.p.in_len; i += 4) if(i + 40 > term.p.in_len) OK(!memcmp(term.p.in + i, "ok\r\n", 4));
}

static void t_random (void)
{
    enum { N = 9 };
    static const char *files[] = { "/small.bin", "/big.bin", "/ok.txt" };
    peer_t p[N];
    uint8_t *req[N] = {0};
    const char *file[N] = {0};
    bool full[N] = {0}, clean[N] = {0};
    unsigned served = 0, refused = 0, cut = 0, sent_up = 0;
    int up_slot = -1;

    up();
    memset(p, 0, sizeof(p));
    term.p.sn = -1;
    for(int k = 0; k < 3; k++) snd[k].w.p.sn = -1;
    for(int i = 0; i < N; i++) p[i].sn = -1;

    for(unsigned r = 0; r < rounds; r++) {
        int i = rand() % N;
        if(file[i] && (full[i] || p[i].sn < 0)) {
            if(p[i].refused) refused++;
            else if(!full[i]) { cut++; if(clean[i] && lwip_stats.mem.err == 0) { fprintf(stderr, "client %d lost %s at %u bytes, fin %d rst %d\n", i, file[i], (unsigned)p[i].in_len, p[i].got_fin, p[i].got_rst); exit(1); } }
            sim_peer_free(&p[i]);
            free(req[i]);
            req[i] = NULL;
            file[i] = NULL;
            if(up_slot == i) up_slot = -1;
        }
        if(file[i] == NULL) {
            full[i] = false;
            clean[i] = true;
            if(rand() % 4 == 0 && up_slot < 0) {
                size_t n;
                req[i] = upload_req("/r.nc", card_put("/src", rand() % 40000, r), &n);
                p[i] = client("");
                p[i].out = req[i];
                p[i].out_len = n;
                file[i] = "/ok.txt";
                up_slot = i;
            } else {
                file[i] = files[rand() % 3];
                p[i] = client("");
                req[i] = (uint8_t *)strdup(get_req(file[i], rand() & 1));
                p[i].out = req[i];
                p[i].out_len = strlen((char *)req[i]);
            }
                        p[i].head = head_len(req[i]);
            p[i].rate_in = 20 + rand() % 1441;
            p[i].rate_out = 20 + rand() % 1441;
            p[i].ack_delay = rand() % 60;
            p[i].stubborn = rand() % 8 == 0;
            sim_connect(&p[i], 80);
        } else switch(rand() % 12) {
            case 0: clean[i] = false; sim_peer_reset(&p[i]); break;
            case 1: clean[i] = false; p[i].vanished = true; break;
        }
        sim.fsr_lag = rand() % 3;
        sim.sendok_on_transmit = rand() & 1;
        sd_stall = rand() % 5 ? 0 : rand() % 12;
        if(rand() % 60 == 0) {
            for(int k = 0; k < N; k++) clean[k] = false;
            switch(rand() % 3) {
                case 0: sim.cable = false; run(rand() % 20000); sim.cable = true; break;
                case 1: sim_power_cycle(); break;
                case 2: sim.spi_dead = true; run(5000); break;
            }
            run(6000);
        }
        for(unsigned t = rand() % 400; t; t--) {
            tick();
            term_step();
            for(int k = 0; k < N; k++) if(file[k] && !full[k] && got(&p[k], 0, file[k])) {
                full[k] = true;
                served++;
                if(req[k] && !memcmp(req[k], "POST", 4)) {
                    memfile_t *a = card_find("/src"), *b = card_find("/r.nc");
                    OK(a && b && a->len == b->len && !memcmp(a->data, b->data, a->len));
                    sent_up++;
                }
            }
        }
    }
    sd_stall = 0;
    sim_peer_free(&term.p);
    free(term.out);
    for(int k = 0; k < 3; k++) ws_free(&snd[k].w);
    for(int i = 0; i < N; i++) { if(p[i].sn >= 0) sim_peer_reset(&p[i]); sim_peer_free(&p[i]); free(req[i]); }
    run(60000);
    quiet();
    printf("    %u served (%u uploads), %u refused, %u cut off by reset, vanishing or link trouble, %u s simulated, lwIP heap peak %u, out of memory %u\n",
            served, sent_up, refused, cut, (unsigned)(sim.now / 1000), (unsigned)lwip_stats.mem.max, (unsigned)(lwip_stats.mem.err + w5500_tcp_stats.no_mem));
    printf("    telnet: %u sessions; websocket: %u sessions, %u had control, %u lines; %u bytes to the machine; libc heap peak %u, now %u\n",
            term.sessions, snd_sessions, snd_control, snd_lines, term.total, (unsigned)libc_peak, (unsigned)libc_used);
    OK(served > rounds / 8 && term.total > rounds * 10);
}

// ---- running them ----

void __sanitizer_print_stack_trace (void);

static void alarm_hit (int sig) { static const char s[] = "hangs\n"; (void)!write(2, s, sizeof(s) - 1); __sanitizer_print_stack_trace(); _exit(1); }

static const struct { const char *name; void (*fn)(void); } tests[] = {
#define T(f) { #f, t_##f }
    T(dhcp), T(dhcp_renew), T(dhcp_replug), T(no_dhcp), T(static), T(settings), T(watchdog),
    T(get_small), T(get_big), T(404), T(keepalive), T(many), T(busy), T(upload), T(upload_cut), T(reset_mid), T(half_close),
    T(link_loss), T(telnet), T(telnet_idle), T(nested_output),
    T(raw_refuse), T(raw_close_unsent), T(raw_abort), T(raw_err),
    T(ws_handshake), T(ws_frames), T(ws_stream), T(ws_pong_full), T(ws_clients), T(ws_dead), T(ws_telnet), T(ws_takeover_blocked),
    T(webui), T(page_reload), T(ws_busy), T(throughput), T(random),
    T(bug_last_fragment), T(bug_stray_continuation), T(bug_empty_frame), T(bug_split_ping), T(bug_second_frame), T(bug_overflow), T(bug_closing), T(bug_takeover), T(bug_split_v3_text)
};

int main (int argc, char **argv)
{
    unsigned seed = argc > 1 ? atoi(argv[1]) : 1, failed = 0, n = 0;
    const char *only = getenv("ONLY");

    if(argc > 2)
        rounds = atoi(argv[2]);
    setvbuf(stdout, NULL, _IONBF, 0);

    for(unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) for(int mode = 0; mode < 2; mode++) {
        if(only && strcmp(only, tests[i].name))
            continue;
        pid_t pid = fork();
        if(pid == 0) {
            signal(SIGALRM, alarm_hit);
            alarm(strncmp(tests[i].name, "bug_", 4) ? 300 : 30);
            srand(seed);
            sim_init();
            sim.sendok_on_transmit = mode;
            sim.fsr_lag = mode * 2;
            tests[i].fn();
            for(int k = 0; k < 16; k++) free(card[k].data);
            exit(0);
        }
        int status;
        waitpid(pid, &status, 0);
        printf("%s %s, SENDOK on %s\n", status ? "FAIL" : "ok  ", tests[i].name, mode ? "transmit" : "acknowledge");
        failed += status != 0;
        n++;
    }
    printf("%u of %u passed, seed %u\n", n - failed, n, seed);

    return failed != 0;
}
