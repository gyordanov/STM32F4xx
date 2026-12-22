/*
  w5500_net.c - networking on the W5500's own TCP/IP, the counterpart of networking/wiznet/enet.c

  Part of grblHAL driver for STM32F4xx

  Copyright (c) 2023-2026 Terje Io
  Copyright (c) 2026 bisonactual

  The settings, reports and start-up are enet.c's: same setting ids, same block in the settings store.
  The DHCP client is from Src/net_w5500.c in https://github.com/bisonactual/STM32F4xx, extended with rebinding and
  with confirming a lease after a link loss.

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
#include "lwip/mem.h"
#include "lwip/memp.h"

#include "wizchip_conf.h"
#include "socket.h"
#include "w5x00_ll_driver.h"
#include "w5500_tcp.h"

#include "grbl/report.h"
#include "grbl/task.h"
#include "grbl/protocol.h"
#include "grbl/nvs_buffer.h"

#include "networking/networking.h"

#if FTP_ENABLE || MDNS_ENABLE || SSDP_ENABLE || MQTT_ENABLE || SNTP_ENABLE || (MODBUS_ENABLE & MODBUS_TCP_ENABLED)
#error "NET_W5500_SOCKETS has telnet, HTTP and websockets only"
#endif

#define W5500_VERSION       0x04
#define STALL_THRESHOLD     15      // consecutive failed checks, LINK_CHECK_INTERVAL apart, before the chip is reset
#define STREAM_POLL_MS      3       // lets output collect into larger packets

#define DHCP_SERVER_PORT    67
#define DHCP_CLIENT_PORT    68
#define DHCP_OPTIONS        240     // offset: fixed part and magic cookie
#define DHCP_MSG_MIN        300     // some servers ignore anything shorter
#define DHCP_DISCOVER       1
#define DHCP_OFFER          2
#define DHCP_REQUEST        3
#define DHCP_ACK            5
#define DHCP_NAK            6
#define DHCP_RETRY_MS       2000
#define DHCP_RETRY_MAX_MS   32000
#define DHCP_REBOOT_TRIES   2
#define DHCP_REQUEST_TRIES  4
#define DHCP_FOREVER        0xFFFFFFFF

typedef enum {
    Dhcp_Off = 0,
    Dhcp_Selecting,
    Dhcp_Requesting,
    Dhcp_Rebooting,     // confirming the address held before the link went down
    Dhcp_Bound,
    Dhcp_Renewing,
    Dhcp_Rebinding
} dhcp_state_t;

static struct {
    dhcp_state_t state;
    uint32_t xid;
    uint32_t t_send, wait_ms;       // last message sent, time to the next
    uint32_t t_second, held;        // the lease's age in seconds
    uint32_t lease, renew, rebind;
    uint_fast8_t tries;
    ip4_addr_t address, server;
} dhcp;

static uint8_t mac[6] = { 0x00, 0x08, 0xDC, 0x12, 0x34, 0x56 }; // used if none is set, as in the lwIP build
static bool dhcp_server = false, in_poll = false, in_stream_poll = false;
static char ip_address[IP4ADDR_STRLEN_MAX];
static const char if_name[] = "e0";
static struct {
    ip4_addr_t ip, mask, gateway;
} addr;                             // as set in the chip
static network_services_t services = {0}, allowed_services;
static nvs_address_t nvs_address;
static network_settings_t ethernet, network;
static on_report_options_ptr on_report_options;
static char netservices[NETWORK_SERVICES_LEN] = "";
static network_flags_t network_status = {};
static uint32_t chip_resets = 0;

// ---- reports ----

static network_info_t *get_info (const char *interface)
{
    static network_info_t info;

    if(interface != if_name)
        return NULL;

    memcpy(&info.status, &network, sizeof(network_settings_t));

    info.interface = if_name;
    info.is_ethernet = true;
    info.link_up = network_status.link_up;
    info.dhcp = dhcp_server;
    info.mbps = 100;
    info.status.services = services;
    *info.status.ip = *info.status.gateway = *info.status.mask = '\0';

    if(network_status.link_up) {
        strcpy(info.status.ip, ip_address);
        ip4addr_ntoa_r(&addr.gateway, info.status.gateway, IP4ADDR_STRLEN_MAX);
        ip4addr_ntoa_r(&addr.mask, info.status.mask, IP4ADDR_STRLEN_MAX);
    }

    strcpy(info.mac, networking_mac_to_string(mac));

    return &info;
}

static void report_count (const char *name, uint32_t value)
{
    hal.stream.write(name);
    hal.stream.write(uitoa(value));
}

static void report_options (bool newopt)
{
    if(!newopt) {
        hal.stream.write("[WIZCHIP:");
        hal.stream.write(_WIZCHIP_ID_);
        hal.stream.write("]" ASCII_EOL "[NET:W5500 hardware sockets");
        report_count(",resets=", chip_resets);
        report_count(",cmd=", w5500_tcp_stats.cmd_stuck);
        report_count(",nomem=", w5500_tcp_stats.no_mem);
        report_count(",idle=", w5500_tcp_stats.reclaimed);
        report_count(",forced=", w5500_tcp_stats.forced);
        hal.stream.write("]" ASCII_EOL);
    }

    on_report_options(newopt);
}

static void status_event_out (void *data)
{
    networking.event(if_name, (network_status_t){ .value = (uint32_t)data });
}

static void status_event_publish (network_flags_t changed)
{
    task_add_immediate(status_event_out, (void *)((network_status_t){ .changed = changed, .flags = network_status }).value);
}

// ---- address ----

static void address_set (const ip4_addr_t *ip, const ip4_addr_t *mask, const ip4_addr_t *gateway)
{
    addr.ip = *ip;
    addr.mask = *mask;
    addr.gateway = *gateway;

    setSUBR((uint8_t *)&addr.mask.addr);
    setGAR((uint8_t *)&addr.gateway.addr);
    setSIPR((uint8_t *)&addr.ip.addr);
}

static void address_lost (void)
{
    static const ip4_addr_t none = {0};

    if(addr.ip.addr)
        w5500_tcp_drop_all();

    address_set(&none, &none, &none);
    *ip_address = '\0';

    if(network_status.ip_aquired) {
        network_status.ip_aquired = Off;
        status_event_publish((network_flags_t){ .ip_aquired = On });
    }
}

static void address_ready (void)
{
    ip4addr_ntoa_r(&addr.ip, ip_address, IP4ADDR_STRLEN_MAX);

    if(network.ip_mode == IpMode_Static && !dhcp_server) {

        static dhcp_server_t dhcp_data;

        dhcp_server = dhcp_server_init(&dhcp_data, (ip_addr_t *)&network.ip, (ip_addr_t *)&network.mask);
    }

#if TELNET_ENABLE
    if(network.services.telnet && !services.telnet) {
        w5500_tcp_set_port(NetSvc_Telnet, network.telnet_port);
        services.telnet = telnetd_init(network.telnet_port);
    }
#endif

#if HTTP_ENABLE
    if(network.services.http && !services.http) {
        w5500_tcp_set_port(NetSvc_Http, network.http_port);
        services.http = httpd_init(network.http_port);
  #if WEBDAV_ENABLE
        if(network.services.webdav && !services.webdav)
            services.webdav = webdav_init();
  #endif
    }
#endif

#if WEBSOCKET_ENABLE
    if(network.services.websocket && !services.websocket) {
        w5500_tcp_set_port(NetSvc_Websocket, network.websocket_port);
        services.websocket = websocketd_init(network.websocket_port);
    }
#endif

    if(!network_status.ip_aquired) {
        network_status.ip_aquired = On;
        status_event_publish((network_flags_t){ .ip_aquired = On });
    }
}

// ---- DHCP client ----

static const uint8_t *dhcp_option (const struct pbuf *p, uint8_t code, uint8_t min_len)
{
    const uint8_t *msg = p->payload;
    uint_fast16_t i = DHCP_OPTIONS;

    while(i + 1 < p->len && msg[i] != 255) {
        if(msg[i] == 0)
            i++;
        else {
            if(msg[i] == code)
                return msg[i + 1] >= min_len && i + 2 + msg[i + 1] <= p->len ? &msg[i + 2] : NULL;
            i += 2 + msg[i + 1];
        }
    }

    return NULL;
}

static bool dhcp_option_ip (const struct pbuf *p, uint8_t code, ip4_addr_t *ip)
{
    const uint8_t *o = dhcp_option(p, code, 4);

    if(o)
        memcpy(&ip->addr, o, 4);
    else
        ip->addr = 0;

    return o != NULL;
}

static uint32_t dhcp_option_time (const struct pbuf *p, uint8_t code, uint32_t if_missing)
{
    const uint8_t *o = dhcp_option(p, code, 4);

    return o ? ((uint32_t)o[0] << 24 | (uint32_t)o[1] << 16 | (uint32_t)o[2] << 8 | o[3]) : if_missing;
}

static uint8_t *option_put (uint8_t *o, uint8_t code, const void *data, uint8_t len)
{
    *o++ = code;
    *o++ = len;
    memcpy(o, data, len);

    return o + len;
}

static void dhcp_send (void)
{
    static const uint8_t params[] = { 1, 3, 51, 54, 58, 59 };
    static const uint8_t cookie[] = { 99, 130, 83, 99 };

    bool holds_address = dhcp.state == Dhcp_Renewing || dhcp.state == Dhcp_Rebinding;
    uint8_t type = dhcp.state == Dhcp_Selecting ? DHCP_DISCOVER : DHCP_REQUEST;
    ip4_addr_t to;
    struct pbuf *p;

    dhcp.t_send = hal.get_elapsed_ticks();

    if((p = pbuf_alloc(PBUF_RAW, DHCP_OPTIONS + 128, PBUF_RAM)) == NULL)
        return;

    uint8_t *msg = p->payload, *o = &msg[DHCP_OPTIONS];

    memset(msg, 0, p->len);
    msg[0] = 1;             // request
    msg[1] = 1;             // Ethernet
    msg[2] = sizeof(mac);
    memcpy(&msg[4], &dhcp.xid, 4);
    if(holds_address)
        memcpy(&msg[12], &addr.ip.addr, 4);
    else
        msg[10] = 0x80;     // answer by broadcast: the chip has no address to be answered at
    memcpy(&msg[28], mac, sizeof(mac));
    memcpy(&msg[236], cookie, sizeof(cookie));

    o = option_put(o, 53, &type, 1);
    if(type == DHCP_REQUEST && !holds_address)
        o = option_put(o, 50, &dhcp.address.addr, 4);
    if(dhcp.state == Dhcp_Requesting)
        o = option_put(o, 54, &dhcp.server.addr, 4);
    o = option_put(o, 55, params, sizeof(params));
    if(*network.hostname)
        o = option_put(o, 12, network.hostname, strnlen(network.hostname, sizeof(hostname_t) - 1));
    *o++ = 255;

    to.addr = dhcp.state == Dhcp_Renewing ? dhcp.server.addr : IPADDR_BROADCAST;
    w5500_udp_send(&to, DHCP_SERVER_PORT, msg, LWIP_MAX(o - msg, DHCP_MSG_MIN));
    pbuf_free(p);

    dhcp.tries++;
}

static void dhcp_enter (dhcp_state_t state)
{
    dhcp.state = state;
    dhcp.tries = 0;
    dhcp.wait_ms = DHCP_RETRY_MS;

    if(state != Dhcp_Bound)
        dhcp_send();
}

static void dhcp_discover (void)
{
    address_lost();
    dhcp.xid = (hal.get_elapsed_ticks() * 2654435761UL) ^ ((uint32_t)mac[2] << 24 | mac[3] << 16 | mac[4] << 8 | mac[5]);
    dhcp_enter(Dhcp_Selecting);
}

static void dhcp_bound (const struct pbuf *p)
{
    ip4_addr_t ip, mask, gateway;

    memcpy(&ip.addr, (uint8_t *)p->payload + 16, 4);
    if(!dhcp_option_ip(p, 1, &mask))
        IP4_ADDR(&mask, 255, 255, 255, 0);
    dhcp_option_ip(p, 3, &gateway);

    if(ip.addr == 0) {
        dhcp_discover();
        return;
    }

    dhcp_option_ip(p, 54, &dhcp.server);
    dhcp.address = ip;
    dhcp.lease = dhcp_option_time(p, 51, 3600);
    dhcp.renew = dhcp_option_time(p, 58, dhcp.lease / 2);
    dhcp.rebind = dhcp_option_time(p, 59, dhcp.lease - dhcp.lease / 8);
    dhcp.held = 0;
    dhcp.t_second = hal.get_elapsed_ticks();
    dhcp_enter(Dhcp_Bound);

    if(addr.ip.addr && addr.ip.addr != ip.addr)
        address_lost();

    address_set(&ip, &mask, &gateway);
    address_ready();
}

static void dhcp_input (const struct pbuf *p)
{
    const uint8_t *msg = p->payload, *type;
    ip4_addr_t server;

    if(p->len < DHCP_OPTIONS + 3 || msg[0] != 2 || memcmp(&msg[4], &dhcp.xid, 4) || memcmp(&msg[28], mac, sizeof(mac)) ||
        (type = dhcp_option(p, 53, 1)) == NULL)
        return;

    if(dhcp.state == Dhcp_Selecting) {
        if(*type == DHCP_OFFER && dhcp_option_ip(p, 54, &server)) {
            memcpy(&dhcp.address.addr, &msg[16], 4);
            dhcp.server = server;
            dhcp_enter(Dhcp_Requesting);
        }
    } else if(dhcp.state != Dhcp_Bound) {
        if(*type == DHCP_ACK)
            dhcp_bound(p);
        else if(*type == DHCP_NAK)
            dhcp_discover();
    }
}

static void dhcp_link_up (void)
{
    w5500_udp_open(DHCP_CLIENT_PORT);

    if(dhcp.state >= Dhcp_Rebooting)
        dhcp_enter(Dhcp_Rebooting);
    else
        dhcp_discover();
}

static void dhcp_poll (void)
{
    uint32_t now = hal.get_elapsed_ticks();
    ip4_addr_t ip;
    uint16_t port;
    struct pbuf *p;

    if(dhcp.state == Dhcp_Off)
        return;

    if(w5500_udp_open(DHCP_CLIENT_PORT) && (p = w5500_udp_receive(&ip, &port))) {
        dhcp_input(p);
        pbuf_free(p);
        return;
    }

    if(dhcp.state >= Dhcp_Rebooting && dhcp.lease != DHCP_FOREVER) {

        while(now - dhcp.t_second >= 1000) {
            dhcp.t_second += 1000;
            dhcp.held++;
        }

        if(dhcp.held >= dhcp.lease) {
            dhcp_discover();
            return;
        }

        if(dhcp.state == Dhcp_Bound && dhcp.held >= dhcp.renew)
            dhcp_enter(Dhcp_Renewing);

        if(dhcp.state == Dhcp_Renewing && dhcp.held >= dhcp.rebind)
            dhcp_enter(Dhcp_Rebinding);
    }

    if(dhcp.state != Dhcp_Bound && now - dhcp.t_send >= dhcp.wait_ms) {
        dhcp.wait_ms = LWIP_MIN(dhcp.wait_ms * 2, DHCP_RETRY_MAX_MS);
        if((dhcp.state == Dhcp_Rebooting && dhcp.tries >= DHCP_REBOOT_TRIES) ||
            (dhcp.state == Dhcp_Requesting && dhcp.tries >= DHCP_REQUEST_TRIES))
            dhcp_discover();
        else
            dhcp_send();
    }
}

// ---- running ----

static void chip_setup (void)
{
    ctlwizchip(CW_INIT_WIZCHIP, (void *)w5500_socket_memory);
    setSHAR(mac);
    address_set(&addr.ip, &addr.mask, &addr.gateway);
    w5500_tcp_chip_setup();
    ctlwizchip(CW_RESET_PHY, (void *)w5500_socket_memory); // the argument is read, though not used
}

static void link_changed (bool up)
{
    network_flags_t changed = { .link_up = On };

    network_status.link_up = up;

    if(!up && network.ip_mode != IpMode_Static && network_status.ip_aquired) {
        changed.ip_aquired = On;
        network_status.ip_aquired = Off;
    }

    status_event_publish(changed);

    if(up) {
        if(network.ip_mode == IpMode_Static)
            address_ready();
        else
            dhcp_link_up();
    }
}

static void chip_restart (void)
{
    hal.stream.write("[MSG:W5500 network watchdog - resetting Ethernet]" ASCII_EOL);

    chip_resets++;
    w5500_tcp_reset();

    if(network_status.link_up)
        link_changed(false);

    wizchip_reset();
    chip_setup();
}

// The chip answers, and has not lost its registers to a reset of its own.
static bool chip_ok (void)
{
    uint8_t hw_addr[6];

    if(getVERSIONR() != W5500_VERSION)
        return false;

    getSHAR(hw_addr);

    return !memcmp(hw_addr, mac, sizeof(mac));
}

static void streams_poll (void)
{
#if TELNET_ENABLE
    if(services.telnet)
        telnetd_poll();
#endif
#if WEBSOCKET_ENABLE
    if(services.websocket && !w5500_tcp_busy(NetSvc_Websocket)) // it may close the connection the callback is about
        websocketd_poll();
#endif
}

static void net_poll (void *data)
{
    static uint32_t t_link, t_streams;
    static uint_fast8_t stalled = 0;

    uint32_t now = hal.get_elapsed_ticks();

    in_poll = true;

    if(now - t_link >= LINK_CHECK_INTERVAL) {

        t_link = now;

        if(chip_ok()) {
            stalled = 0;
            bool up = !!(getPHYCFGR() & PHYCFGR_LNK_ON);
            if(up != network_status.link_up)
                link_changed(up);
        } else if(++stalled >= STALL_THRESHOLD) {
            stalled = 0;
            chip_restart();
        }
    }

    if(!stalled) {

        w5500_tcp_poll(network_status.link_up);

        if(network_status.link_up) {
            if(dhcp_server)
                w5500_udp_poll();
            else
                dhcp_poll();
        }
    }

    if(network_status.link_up && !stalled && now - t_streams >= STREAM_POLL_MS) {
        t_streams = now;
        in_stream_poll = true;
        streams_poll();
        in_stream_poll = false;
    }

    in_poll = false;
}

// A server's callback that writes more to a network stream than its buffer holds waits for the buffer to drain, and
// net_poll() is not run again until it returns.
static void net_pump (void *data)
{
    static bool lock = false;

    if(in_poll && !in_stream_poll && !lock) {
        lock = true;
        w5500_tcp_pump(NetSvc_Telnet);
        w5500_tcp_pump(NetSvc_Websocket);
        streams_poll();
        lock = false;
    }
}

bool enet_start (void)
{
    if(nvs_address != 0) {

        *ip_address = '\0';

        memcpy(&network, &ethernet, sizeof(network_settings_t));

        if(!networking_ismemnull(network.mac, sizeof(network.mac)))
            memcpy(mac, network.mac, sizeof(network.mac));

        if(network.telnet_port == 0)
            network.telnet_port = NETWORK_TELNET_PORT;
        if(network.websocket_port == 0)
            network.websocket_port = NETWORK_WEBSOCKET_PORT;
        if(network.http_port == 0)
            network.http_port = NETWORK_HTTP_PORT;

        if(wizchip_initialize() != WizChipInit_OK) {
            strcpy(ip_address, "N/A");
            task_run_on_startup(report_warning, "Failed to start ethernet stack!");
            return false;
        }

        mem_init();
        memp_init();

        if(network.ip_mode == IpMode_Static) {
            memcpy(&addr.ip, network.ip, sizeof(ip4_addr_t));
            memcpy(&addr.mask, network.mask, sizeof(ip4_addr_t));
            memcpy(&addr.gateway, network.gateway, sizeof(ip4_addr_t));
        }

        w5500_tcp_reset();
        chip_setup();

        network_status.interface_up = On;
        status_event_publish((network_flags_t){ .interface_up = On });

        task_add_systick(net_poll, NULL);
        task_add_systick(net_pump, NULL);
    }

    return nvs_address != 0;
}

// ---- settings ----

static char *ip_field (setting_id_t setting)
{
    return setting == Setting_IpAddress ? ethernet.ip
            : (setting == Setting_Gateway ? ethernet.gateway
                : (setting == Setting_NetMask ? ethernet.mask : NULL));
}

static status_code_t ethernet_set_ip (setting_id_t setting, char *value)
{
    ip4_addr_t ip;
    char *field = ip_field(setting);

    if(ip4addr_aton(value, &ip) != 1)
        return Status_InvalidStatement;

    if(field)
        memcpy(field, &ip, sizeof(ip4_addr_t));

    return field ? Status_OK : Status_Unhandled;
}

static char *ethernet_get_ip (setting_id_t setting)
{
    static char ip[IPADDR_STRLEN_MAX];

    ip4_addr_t value;
    char *field = ip_field(setting);

    *ip = '\0';

    if(field) {
        memcpy(&value, field, sizeof(ip4_addr_t));
        ip4addr_ntoa_r(&value, ip, IPADDR_STRLEN_MAX);
    }

    return ip;
}

static status_code_t ethernet_set_services (setting_id_t setting, uint_fast16_t int_value)
{
    ethernet.services.mask = int_value & allowed_services.mask;

    return Status_OK;
}

static uint32_t ethernet_get_services (setting_id_t id)
{
    return (uint32_t)ethernet.services.mask;
}

static status_code_t ethernet_set_mac (setting_id_t setting, char *value)
{
    return networking_string_to_mac(value, ethernet.mac) ? Status_OK : Status_InvalidStatement;
}

static char *ethernet_get_mac (setting_id_t setting)
{
    return networking_mac_to_string(ethernet.mac);
}

PROGMEM static const setting_group_detail_t ethernet_groups [] = {
    { Group_Root, Group_Networking, "Networking" }
};

PROGMEM static const setting_detail_t ethernet_settings[] = {
    { Setting_NetworkServices, Group_Networking, "Network Services", NULL, Format_Bitfield, netservices, NULL, NULL, Setting_NonCoreFn, ethernet_set_services, ethernet_get_services, NULL, { .reboot_required = On } },
    { Setting_Hostname, Group_Networking, "Hostname", NULL, Format_String, "x(32)", NULL, "32", Setting_NonCore, ethernet.hostname, NULL, NULL, { .reboot_required = On } },
    { Setting_IpMode, Group_Networking, "IP Mode", NULL, Format_RadioButtons, "Static,DHCP,AutoIP", NULL, NULL, Setting_NonCore, &ethernet.ip_mode, NULL, NULL, { .reboot_required = On } },
    { Setting_IpAddress, Group_Networking, "IP Address", NULL, Format_IPv4, NULL, NULL, NULL, Setting_NonCoreFn, ethernet_set_ip, ethernet_get_ip, NULL, { .reboot_required = On } },
    { Setting_Gateway, Group_Networking, "Gateway", NULL, Format_IPv4, NULL, NULL, NULL, Setting_NonCoreFn, ethernet_set_ip, ethernet_get_ip, NULL, { .reboot_required = On } },
    { Setting_NetMask, Group_Networking, "Netmask", NULL, Format_IPv4, NULL, NULL, NULL, Setting_NonCoreFn, ethernet_set_ip, ethernet_get_ip, NULL, { .reboot_required = On } },
    { Setting_NetworkMAC, Group_Networking, "MAC Address", NULL , Format_String, "x(17)", "17", "17", Setting_NonCoreFn, ethernet_set_mac, ethernet_get_mac, NULL, { .allow_null = On, .reboot_required = On } },
    { Setting_TelnetPort, Group_Networking, "Telnet port", NULL, Format_Int16, "####0", "1", "65535", Setting_NonCore, &ethernet.telnet_port, NULL, NULL, { .reboot_required = On } },
#if HTTP_ENABLE
    { Setting_HttpPort, Group_Networking, "HTTP port", NULL, Format_Int16, "####0", "1", "65535", Setting_NonCore, &ethernet.http_port, NULL, NULL, { .reboot_required = On } },
#endif
    { Setting_WebSocketPort, Group_Networking, "Websocket port", NULL, Format_Int16, "####0", "1", "65535", Setting_NonCore, &ethernet.websocket_port, NULL, NULL, { .reboot_required = On } }
};

PROGMEM static const setting_descr_t ethernet_settings_descr[] = {
    { Setting_NetworkServices, "Network services/protocols to enable." },
    { Setting_Hostname, "Network hostname." },
    { Setting_IpMode, "IP Mode." },
    { Setting_IpAddress, "Static IP address." },
    { Setting_Gateway, "Static gateway address." },
    { Setting_NetMask, "Static netmask." },
    { Setting_NetworkMAC, "Optional MAC address. Tip: get from an unused device, e.g an old router." },
    { Setting_TelnetPort, "(Raw) Telnet port number listening for incoming connections." },
#if HTTP_ENABLE
    { Setting_HttpPort, "HTTP port number listening for incoming connections." },
#endif
    { Setting_WebSocketPort, "Websocket port number listening for incoming connections."
                             "\\nNOTE: WebUI requires this to be HTTP port number + 1."
    }
};

static void ethernet_settings_save (void)
{
    hal.nvs.memcpy_to_nvs(nvs_address, (uint8_t *)&ethernet, sizeof(network_settings_t), true);
}

static void ethernet_settings_restore (void)
{
    memset(&ethernet, 0, sizeof(network_settings_t));

    strcpy(ethernet.hostname, NETWORK_HOSTNAME);

    ip4_addr_t ip;

    ethernet.ip_mode = (ip_mode_t)NETWORK_IPMODE;

    if(ip4addr_aton(NETWORK_IP, &ip) == 1)
        memcpy(ethernet.ip, &ip, sizeof(ip4_addr_t));

    if(ip4addr_aton(NETWORK_GATEWAY, &ip) == 1)
        memcpy(ethernet.gateway, &ip, sizeof(ip4_addr_t));

#if NETWORK_IPMODE == 0
    if(ip4addr_aton(NETWORK_MASK, &ip) == 1)
#else
    if(ip4addr_aton("255.255.255.0", &ip) == 1)
#endif
        memcpy(ethernet.mask, &ip, sizeof(ip4_addr_t));

    bmac_eth_get(ethernet.mac);

    ethernet.ftp_port = NETWORK_FTP_PORT;
    ethernet.telnet_port = NETWORK_TELNET_PORT;
    ethernet.http_port = NETWORK_HTTP_PORT;
    ethernet.websocket_port = NETWORK_WEBSOCKET_PORT;
    ethernet.services.mask = allowed_services.mask;

    ethernet_settings_save();
}

static void ethernet_settings_load (void)
{
    if(hal.nvs.memcpy_from_nvs((uint8_t *)&ethernet, nvs_address, sizeof(network_settings_t), true) != NVS_TransferResult_OK)
        ethernet_settings_restore();

    ethernet.services.mask &= allowed_services.mask;
}

bool enet_init (void)
{
    static setting_details_t setting_details = {
        .groups = ethernet_groups,
        .n_groups = sizeof(ethernet_groups) / sizeof(setting_group_detail_t),
        .settings = ethernet_settings,
        .n_settings = sizeof(ethernet_settings) / sizeof(setting_detail_t),
        .descriptions = ethernet_settings_descr,
        .n_descriptions = sizeof(ethernet_settings_descr) / sizeof(setting_descr_t),
        .save = ethernet_settings_save,
        .load = ethernet_settings_load,
        .restore = ethernet_settings_restore
    };

    if((nvs_address = nvs_alloc(sizeof(network_settings_t)))) {

        networking_init();

        on_report_options = grbl.on_report_options;
        grbl.on_report_options = report_options;

        settings_register(&setting_details);

        networking.get_info = get_info;
        allowed_services.mask = networking_get_services_list((char *)netservices).mask;
    }

    return nvs_address != 0;
}

#endif // NET_W5500_SOCKETS
