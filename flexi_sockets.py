# For [env:flexi_sockets]: TCP/IP runs in the W5500 (Src/w5500_tcp.c, Src/w5500_net.c), so of lwIP only the buffer,
# heap and address-text code is compiled, and enet.c with its raw-frame driver is left out.
import os

Import("env")

LWIP_KEPT = {"mem.c", "memp.c", "pbuf.c", "def.c", "ip4_addr.c"}
REPLACED = {"networking/wiznet/enet.c", "networking/wiznet/port/w5x00_lwip.c"}


def skip(env, node):
    path = node.srcnode().get_abspath().replace(os.sep, "/")
    if "/LwIP/src/" in path or "/LwIP/system/" in path:
        return node if os.path.basename(path) in LWIP_KEPT else None
    return None if any(path.endswith("/" + name) for name in REPLACED) else node


env.AddBuildMiddleware(skip)
