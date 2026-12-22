// Host stand-in for Inc/driver.h: the options that matter to networking, and grblHAL's own headers.
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#define close wiz_close // the WIZnet library has its own

#define ETHERNET_ENABLE   1
#define TELNET_ENABLE     1
#define HTTP_ENABLE       1
#define WEBUI_ENABLE      3
#define WEBSOCKET_ENABLE  1
#define FTP_ENABLE        0
#define MDNS_ENABLE       0
#define SSDP_ENABLE       0
#define MQTT_ENABLE       0
#define SNTP_ENABLE       0
#define DNS_ENABLE        0
#define WEBDAV_ENABLE     0
#define WIFI_ENABLE       0
#define MODBUS_ENABLE     0
#define MODBUS_TCP_ENABLED 4
#define FS_SDCARD         2
#define FS_ENABLE         (FS_SDCARD|1)
#define SDCARD_ENABLE     1
#define GRBL_VFS

#include "grbl/hal.h"
#include "grbl/plugins.h"
#include "grbl/task.h"
#include "grbl/report.h"

#ifndef NETWORK_HOSTNAME
#define NETWORK_HOSTNAME "GRBL"
#define NETWORK_IPMODE 1
#define NETWORK_IP "192.168.5.1"
#define NETWORK_GATEWAY "192.168.5.1"
#define NETWORK_MASK "255.255.255.0"
#define NETWORK_FTP_PORT 21
#define NETWORK_TELNET_PORT 23
#define NETWORK_WEBSOCKET_PORT 81
#define NETWORK_HTTP_PORT 80
#endif
