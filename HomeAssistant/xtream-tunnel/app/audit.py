"""Shows which way the app's traffic is really going, from the kernel's own records."""

import asyncio
import ipaddress
import json
import os
import struct
from pathlib import Path

import aiohttp

import tunnel as vpn
from multicast import RELAY

# Home Assistant itself, on its internal network.
HOME_ASSISTANT = os.environ.get("INGRESS_PEER", "172.30.32.2")
SERVED = {8780, 8099}  # ports that players and Home Assistant connect to


def _address(text):
    """An address and port as written in /proc/net/tcp and tcp6."""
    host, port = text.split(":")
    raw = b"".join(struct.pack("=I", int(host[i:i + 8], 16)) for i in range(0, len(host), 8))
    ip = ipaddress.ip_address(raw)
    return getattr(ip, "ipv4_mapped", None) or ip, int(port, 16)


def connections():
    """Every connection open or being opened, as (local, remote) pairs."""
    found = []
    for name in ("tcp", "tcp6"):
        path = Path("/proc/net", name)
        if path.exists():
            for line in path.read_text().splitlines()[1:]:
                _, local, remote, state = line.split()[:4]
                if state in ("01", "02"):  # established, connecting
                    found.append((_address(local), _address(remote)))
    return found


def _received(interface):
    try:
        return int(Path("/sys/class/net", interface, "statistics/rx_bytes").read_text())
    except OSError:
        return 0


async def check(tunnel, seconds=5):
    links = json.loads(await vpn.run("ip", "-j", "-4", "addr", "show", vpn.IFACE, check=False) or "[]")
    inside = {a["local"] for link in links for a in link.get("addr_info", [])}
    relay = int(RELAY.rsplit(":", 1)[1])
    through, outside = set(), set()
    before = _received(vpn.IFACE)
    for _ in range(seconds * 4):  # often, so that short connections show up too
        for local, remote in connections():
            if remote[0].is_loopback or local[1] in SERVED or remote[1] == relay \
                    or str(remote[0]) == HOME_ASSISTANT:
                continue
            if str(local[0]) in inside:
                through.add((local, remote))
            else:
                outside.add(f"{remote[0]}:{remote[1]}")
        await asyncio.sleep(0.25)
    received = _received(vpn.IFACE) - before

    exit_ip = None
    if tunnel.session:
        try:
            async with tunnel.session.get(
                vpn.EXIT_IP_URL, timeout=aiohttp.ClientTimeout(total=10)
            ) as resp:
                exit_ip = (await resp.json(content_type=None)).get("ip")
        except (aiohttp.ClientError, TimeoutError, OSError, ValueError):
            pass
    route = json.loads(await vpn.run("ip", "-j", "route", "get", "1.1.1.1", check=False) or "[]")
    return {
        "exit_ip": exit_ip,
        "connections_through_vpn": len(through),
        "connections_outside_vpn": sorted(outside),
        "vpn_megabits_per_second": round(received * 8 / 1e6 / seconds, 2),
        "default_route": route[0].get("dev") if route else "blocked",
    }
