/*
  w5500_tcp.h - lwIP's raw TCP (and the little UDP grblHAL needs) on the W5500's own sockets

  Part of grblHAL driver for STM32F4xx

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

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"

typedef enum {
    NetSvc_Unused = 0,
    NetSvc_Dhcp,
    NetSvc_Telnet,
    NetSvc_Http,
    NetSvc_Websocket,
    NetSvc_N
} net_service_t;

// The chip's eight sockets: X(socket, service, KB of send buffer, KB of receive buffer).
// Sizes are 0, 1, 2, 4, 8 or 16 and each column adds up to at most 16. Telnet needs 1 KB of send buffer or more.
#define W5500_SOCKET_PLAN(X) \
    X(0, NetSvc_Telnet,    1, 1) \
    X(1, NetSvc_Dhcp,      1, 1) \
    X(2, NetSvc_Http,      4, 4) \
    X(3, NetSvc_Http,      2, 2) \
    X(4, NetSvc_Http,      2, 2) \
    X(5, NetSvc_Http,      2, 2) \
    X(6, NetSvc_Websocket, 2, 2) \
    X(7, NetSvc_Websocket, 2, 2)

typedef struct {
    uint32_t cmd_stuck; // commands the chip did not take in time
    uint32_t no_mem;    // received data left in the chip for want of heap
    uint32_t reclaimed; // idle keep-alive connections closed to have a socket listening
    uint32_t forced;    // sockets closed without the other side's cooperation
} w5500_tcp_stats_t;

extern w5500_tcp_stats_t w5500_tcp_stats;

extern const uint8_t w5500_socket_memory[2][8]; // as CW_INIT_WIZCHIP wants it

// Forgets every connection, telling its server; the chip is not touched. For start-up and after a chip reset.
void w5500_tcp_reset (void);

// The chip's per-chip TCP settings. Call once the chip has its buffer sizes.
void w5500_tcp_chip_setup (void);

// Which port a service's sockets are to listen on, set before its server calls tcp_listen().
void w5500_tcp_set_port (net_service_t service, uint16_t port);

// Runs the connections and calls the servers' callbacks. Foreground only, not reentrant.
void w5500_tcp_poll (bool link_up);

// Keeps one service going while w5500_tcp_poll() is stuck in a callback that waits for output to drain.
void w5500_tcp_pump (net_service_t service);

// Is one of the service's connections in a callback?
bool w5500_tcp_busy (net_service_t service);

// Aborts all connections: the address they were made to is gone.
void w5500_tcp_drop_all (void);

// The UDP socket (NetSvc_Dhcp)
bool w5500_udp_open (uint16_t port); // true if already open on it
bool w5500_udp_send (const ip4_addr_t *ip, uint16_t port, const void *data, uint16_t len);
struct pbuf *w5500_udp_receive (ip4_addr_t *ip, uint16_t *port); // one contiguous pbuf, or NULL
void w5500_udp_poll (void); // for a server using lwIP's udp_...()
