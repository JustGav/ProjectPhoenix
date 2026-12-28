"""Passes datagrams from the Xtream Tunnel app on to a multicast group.

A client sends one line of JSON saying where to send, gets one line back, and
then sends datagrams, each after its length as two bytes. The client does the
timing, so everything is sent on at once.
"""

import asyncio
import ipaddress
import json
import logging
import os
import socket
import struct

# Home Assistant's internal network, which is not reachable from outside.
BIND = os.environ.get("RELAY_BIND", "172.30.32.1")
PEERS = ipaddress.ip_network(os.environ.get("RELAY_PEERS", "172.30.32.0/23"))
PORT = 8781
RESERVED = ipaddress.ip_network("224.0.0.0/24")  # used by routers themselves
log = logging.getLogger("relay")


def default_interface():
    """The interface that leads to the router."""
    best = None
    with open("/proc/net/route") as table:
        for line in list(table)[1:]:
            name, target, _, flags, _, _, metric, mask = line.split()[:8]
            if target == mask == "00000000" and int(flags, 16) & 1:
                best = min(best or (1 << 32, ""), (int(metric), name))
    if not best:
        raise ValueError("no network connection")
    return best[1]


def open_socket(hello):
    group = ipaddress.IPv4Address(str(hello["group"]))
    port, ttl = int(hello["port"]), int(hello["ttl"])
    if not group.is_multicast or group in RESERVED:
        raise ValueError(f"{group} is not a usable multicast address")
    if not 1024 <= port <= 65535 or not 1 <= ttl <= 32:
        raise ValueError("port or TTL out of range")
    name = str(hello.get("interface") or "") or default_interface()
    try:
        index = socket.if_nametoindex(name)
    except OSError:
        raise ValueError(f"there is no network interface called {name}") from None
    out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    out.setblocking(False)
    out.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
    out.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, ttl)
    out.setsockopt(
        socket.IPPROTO_IP, socket.IP_MULTICAST_IF, struct.pack("=4s4si", b"", b"", index)
    )
    out.connect((str(group), port))
    return out, f"{group}:{port} on {name}"


async def serve(reader, writer):
    out = None
    try:
        if ipaddress.ip_address(writer.get_extra_info("peername")[0]) not in PEERS:
            return
        try:
            hello = json.loads(await asyncio.wait_for(reader.readline(), 10))
            out, where = open_socket(hello)
        except (ValueError, KeyError, TypeError, OSError) as exc:
            writer.write(json.dumps({"error": str(exc)}).encode() + b"\n")
            await writer.drain()
            return
        writer.write(json.dumps({"ok": where}).encode() + b"\n")
        log.info("Sending to %s", where)
        failing = False
        while True:
            size, = struct.unpack(">H", await reader.readexactly(2))
            data = await reader.readexactly(size)
            try:
                out.send(data)
                failing = False
            except OSError as exc:
                if not failing:
                    log.warning("Could not send: %s", exc.strerror)
                failing = True
    except (asyncio.IncompleteReadError, ConnectionError, TimeoutError):
        pass
    finally:
        if out:
            out.close()
            log.info("Stopped")
        writer.close()


async def main():
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    server = await asyncio.start_server(serve, BIND, PORT)
    log.info("Ready for Xtream Tunnel")
    async with server:
        await server.serve_forever()


asyncio.run(main())
