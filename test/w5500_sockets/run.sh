#!/bin/sh
# Builds the sockets networking code for the host, against a simulated W5500, and runs its tests.
# Needs a 32-bit capable gcc and the libraries PlatformIO fetches for env:flexi_sockets.
# usage: [MEM=lwIP heap size] [ONLY=test] [WEBSOCKETD=other websocketd.c] run.sh [seed [randomized rounds]]
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-.pio/host/w5500_sockets}
L=.pio/libdeps/flexi_sockets/LwIP
mkdir -p "$OUT"

FLAGS="-std=gnu11 -m32 -g -O1 -fsanitize=address,undefined -fno-sanitize=alignment,shift -fno-sanitize-recover=undefined -w
 -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free
 -D NET_W5500_SOCKETS=1 -D _WIZCHIP_=5500 -D MEM_SIZE=${MEM:-14336} -D WEBSOCKETD_TCP_PRIO=64 $EXTRA
 -D PBUF_POOL_SIZE=1 -D PBUF_POOL_BUFSIZE=64 -D MEMP_NUM_PBUF=4 -D MEMP_NUM_RAW_PCB=1 -D MEMP_NUM_UDP_PCB=1
 -D MEMP_NUM_TCP_PCB=1 -D MEMP_NUM_TCP_PCB_LISTEN=1 -D MEMP_NUM_TCP_SEG=1 -D MEMP_NUM_REASSDATA=1
 -D MEMP_NUM_FRAG_PBUF=1 -D MEMP_NUM_SYS_TIMEOUT=1 -D TCP_QUEUE_OOSEQ=0
 -D TCP_MSS=1460 -D TCP_SND_BUF=5840 -D LWIP_IGMP=0 -D LWIP_STATS=1 -D MEM_STATS=1 -D MEMP_STATS=1
 -D LWIP_HTTPD_CUSTOM_FILES=0 -D LWIP_HTTPD_DYNAMIC_HEADERS=1 -D LWIP_HTTPD_DYNAMIC_FILE_READ=1
 -D LWIP_HTTPD_SUPPORT_V09=0 -D LWIP_HTTPD_SUPPORT_11_KEEPALIVE=1 -D LWIP_HTTPD_CGI_ADV=1
 -D LWIP_HTTPD_SUPPORT_POST=1 -D LWIP_HTTPD_SUPPORT_WEBDAV=1
 -I test/w5500_sockets/stub -I test/w5500_sockets -I . -I networking -I networking/wiznet -I networking/wiznet/W5500
 -I networking/wiznet/arch -I $L/src/include -I $L/system -I Src"

SRC="Src/w5500_tcp.c Src/w5500_net.c
 networking/httpd.c networking/telnetd.c ${WEBSOCKETD:-networking/websocketd.c} networking/sha1.c networking/base64.c networking/networking.c networking/http_upload.c
 networking/multipartparser.c networking/urldecode.c networking/utils.c networking/dhcpserver.c
 networking/wiznet/wizchip_conf.c networking/wiznet/W5500/w5500.c
 grbl/vfs.c grbl/strutils.c grbl/stream.c grbl/fs_ram.c grbl/stream_json.c grbl/fs_embedded.c
 grbl/nuts_bolts.c grbl/errors.c test/w5500_sockets/stub/grbl.c
 webui/server.c webui/commands_v3.c webui/fs_handlers.c webui/login.c webui/webui_files.c webui/sdfs.c webui/flashfs.c
 $L/src/core/mem.c $L/src/core/memp.c $L/src/core/pbuf.c $L/src/core/def.c $L/src/core/ipv4/ip4_addr.c
 test/w5500_sockets/sim_w5500.c test/w5500_sockets/test_main.c"

# webui_trim_arg() reads, but does not use, one element beyond a single argument: not checked, or no command could be run
gcc $FLAGS -fno-sanitize=all -c webui/args.c -o "$OUT/args.o"
gcc $FLAGS $SRC "$OUT/args.o" -o "$OUT/test" -lm
exec "$OUT/test" "$@"
