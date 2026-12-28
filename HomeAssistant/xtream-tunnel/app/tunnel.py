"""PIA WireGuard tunnel.

Routing, all inside this container's own network namespace:

* The main table's default route is wg0. Behind it sits a blackhole default,
  so with the tunnel down traffic is dropped instead of leaving via eth0.
* Table 100 keeps the original default route. Only two things use it: packets
  sent from the eth0 address (replies to the player, and the calls to PIA needed
  to bring the tunnel up) and WireGuard's own encrypted packets.
* Every provider connection is also bound to wg0 with SO_BINDTODEVICE.
"""

import asyncio
import json
import logging
import os
import random
import socket
import ssl
import time
from pathlib import Path

import aiohttp
from aiohttp.abc import AbstractResolver
from aiohttp.resolver import AsyncResolver

log = logging.getLogger("tunnel")

IFACE = "wg0"
TABLE = "100"
MARK = "51820"
# Overridable so the tests can stand in for PIA.
TOKEN_URL = os.environ.get(
    "PIA_TOKEN_URL", "https://www.privateinternetaccess.com/api/client/v2/token"
)
SERVERS_URL = os.environ.get(
    "PIA_SERVERS_URL", "https://serverlist.piaservers.net/vpninfo/servers/v6"
)
EXIT_IP_URL = os.environ.get(
    "PIA_EXIT_IP_URL",
    "https://www.privateinternetaccess.com/site-api/get-location-info",
)
CA_FILE = os.environ.get("PIA_CA_FILE", str(Path(__file__).with_name("pia_ca.crt")))

TOKEN_LIFETIME = 20 * 3600  # PIA tokens last 24 hours
HANDSHAKE_TIMEOUT = 15
# WireGuard rekeys every 2 minutes and gives up on a session after 3.
HANDSHAKE_STALE = 200
# Some providers only answer some PIA servers. How many to try in a row, and how
# long to leave one alone after it failed.
MAX_SWITCHES = 6
AVOID_FOR = 1800


class TunnelError(Exception):
    """A failure with a message that is safe and useful to show."""

    def __init__(self, message, retry=None):
        super().__init__(message)
        self.retry = retry


class SignInError(TunnelError):
    """Nothing to do with the chosen server."""


async def run(*args, stdin=None, check=True):
    proc = await asyncio.create_subprocess_exec(
        *args,
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    out, err = await proc.communicate(stdin.encode() if stdin else None)
    if check and proc.returncode:
        raise TunnelError(f"{' '.join(args[:3])} failed: {err.decode().strip()}")
    return out.decode().strip()


class PinnedResolver(AbstractResolver):
    """Resolve a PIA server's certificate name to its address."""

    def __init__(self, ip):
        self.ip = ip

    async def resolve(self, host, port=0, family=socket.AF_INET):
        return [
            {
                "hostname": host,
                "host": self.ip,
                "port": port,
                "family": socket.AF_INET,
                "proto": 0,
                "flags": 0,
            }
        ]

    async def close(self):
        pass


def bound_socket(addr_info):
    family, kind, proto, _, _ = addr_info
    sock = socket.socket(family, kind, proto)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, IFACE.encode())
    except OSError:
        sock.close()
        raise
    sock.setblocking(False)
    return sock


class Tunnel:
    def __init__(self, options, store):
        self.store = store
        self.username = options.get("pia_username", "").strip()
        self.password = options.get("pia_password", "")
        self.region = options.get("pia_region", "uk").strip().lower()
        self.verify_ssl = options.get("verify_ssl", True)
        self.on_connected = None
        self.probe = None  # returns None if the provider answers, else the reason
        self.server = None
        self._avoid = {}
        self.state = "connecting"
        self.error = None
        self.region_name = self.region
        self.regions = []
        self.exit_ip = None
        self.exit_country = None
        self.connected_at = None
        self.session = None
        self._eth = None
        self._token = None
        self._token_at = 0
        self._reconnect = asyncio.Event()

    # Lifecycle

    async def run(self):
        await self._setup_routing()
        failures = switches = 0
        while True:
            self._reconnect.clear()
            self.state = "connecting"
            try:
                await self._connect()
                failures = 0
                problem = await self.probe() if self.probe else None
                if problem:
                    self._avoid[self.server["ip"]] = time.time() + AVOID_FOR
                    switches += 1
                    log.warning(
                        "The provider does not answer PIA server %s (%s)",
                        self.server["ip"], problem,
                    )
                    if switches < MAX_SWITCHES:
                        self.error = "The provider did not answer. Trying another PIA server"
                        await self._teardown()
                        continue
                elif self.probe:
                    self.store.set("good_server", {**self.server, "region": self.region})
                switches = 0
                self.state, self.error = "connected", None
                self.connected_at = time.time()
                log.info(
                    "Connected to %s, exit address %s",
                    self.region_name,
                    self.exit_ip or "unknown",
                )
                if self.on_connected:
                    self.on_connected()
                self.error = await self._watch()
                log.warning("Reconnecting: %s", self.error)
                await self._teardown()
            except asyncio.CancelledError:
                await self._teardown()
                raise
            except Exception as exc:
                await self._teardown()
                failures += 1
                # A single failure may be a blip, so give the same server a second go.
                if failures > 1 and self.server and not isinstance(exc, SignInError):
                    self._avoid[self.server["ip"]] = time.time() + AVOID_FOR
                delay = getattr(exc, "retry", None) or min(5 * 2 ** (failures - 1), 60)
                self.state = "error"
                self.error = (
                    str(exc)
                    if isinstance(exc, TunnelError)
                    else f"Could not reach PIA ({type(exc).__name__})"
                )
                log.error("%s. Trying again in %s seconds", self.error, delay)
                try:
                    await asyncio.wait_for(self._reconnect.wait(), delay)
                except TimeoutError:
                    pass

    def reconnect(self):
        self._reconnect.set()

    async def _watch(self):
        while True:
            try:
                await asyncio.wait_for(self._reconnect.wait(), 5)
                return "reconnect requested"
            except TimeoutError:
                pass
            if time.time() - await self._handshake() > HANDSHAKE_STALE:
                return "the PIA server stopped responding"

    async def _teardown(self):
        session, self.session = self.session, None
        self.connected_at = self.exit_ip = self.exit_country = None
        await run("ip", "link", "del", IFACE, check=False)
        if session:
            await session.close()

    # Routing

    async def _setup_routing(self):
        await run("ip", "link", "del", IFACE, check=False)
        routes = []
        for table in ("main", TABLE):
            out = await run(
                "ip", "-j", "-4", "route", "show", "default", "table", table,
                check=False,
            )
            routes += [r for r in json.loads(out or "[]") if r.get("gateway")]
        if not routes:
            raise RuntimeError("The container has no default route")
        dev, gateway = routes[0]["dev"], routes[0]["gateway"]
        addrs = json.loads(await run("ip", "-j", "-4", "addr", "show", "dev", dev))
        self._eth = next(
            a["local"] for a in addrs[0]["addr_info"] if a["family"] == "inet"
        )
        await run(
            "ip", "route", "replace", "default", "via", gateway, "dev", dev,
            "table", TABLE,
        )
        for rule in (["from", self._eth], ["fwmark", MARK]):
            await run("ip", "rule", "del", *rule, "table", TABLE, check=False)
            await run("ip", "rule", "add", *rule, "table", TABLE)
        await run(
            "ip", "route", "replace", "blackhole", "default", "metric", "4000"
        )
        await run("ip", "route", "del", "default", "via", gateway, check=False)

    # PIA

    def _direct_session(self, **kwargs):
        """A session outside the tunnel, used only to talk to PIA itself."""
        return aiohttp.ClientSession(
            connector=aiohttp.TCPConnector(
                family=socket.AF_INET, local_addr=(self._eth, 0), **kwargs
            ),
            timeout=aiohttp.ClientTimeout(total=20),
        )

    async def _get_token(self, session):
        if self._token and time.time() - self._token_at < TOKEN_LIFETIME:
            return self._token
        form = aiohttp.FormData(default_to_multipart=True)
        form.add_field("username", self.username)
        form.add_field("password", self.password)
        async with session.post(TOKEN_URL, data=form) as resp:
            if resp.status in (401, 403):
                raise SignInError("PIA rejected the username or password", retry=300)
            if resp.status == 429:
                raise SignInError("PIA is limiting sign-in attempts", retry=600)
            if resp.status != 200:
                raise TunnelError(f"PIA sign-in returned status {resp.status}")
            self._token = (await resp.json(content_type=None)).get("token")
        if not self._token:
            raise TunnelError("PIA did not return a sign-in token")
        self._token_at = time.time()
        return self._token

    def _avoided(self, server):
        return self._avoid.get(server["ip"], 0) > time.time()

    async def _pick_server(self, session):
        async with session.get(SERVERS_URL) as resp:
            if resp.status != 200:
                raise TunnelError(f"PIA server list returned status {resp.status}")
            # The JSON is on the first line, followed by a signature.
            data = json.loads((await resp.text()).split("\n", 1)[0])
        usable = [
            r for r in data["regions"]
            if not r.get("offline") and r["servers"].get("wg")
        ]
        self.regions = sorted(
            ({"id": r["id"], "name": r["name"]} for r in usable),
            key=lambda r: r["name"],
        )
        for region in usable:
            if self.region in (region["id"].lower(), region["name"].lower()):
                self.region_name = region["name"]
                good = self.store.get("good_server")
                if good and good["region"] == self.region and not self._avoided(good):
                    return {"ip": good["ip"], "cn": good["cn"]}
                servers = region["servers"]["wg"]
                fresh = [s for s in servers if not self._avoided(s)]
                return random.choice(fresh or servers)
        raise TunnelError(
            f'PIA has no available region called "{self.region}"', retry=300
        )

    async def _connect(self):
        if not self.username or not self.password:
            raise TunnelError(
                "Add your PIA username and password in the app's Configuration tab",
                retry=300,
            )
        async with self._direct_session() as session:
            server = await self._pick_server(session)
            if self._avoided(server):
                # The list holds a few of a region's servers, and varies.
                await asyncio.sleep(1)
                server = await self._pick_server(session)
            self.server = server
            token = await self._get_token(session)

        private = await run("wg", "genkey")
        public = await run("wg", "pubkey", stdin=private)
        context = ssl.create_default_context(cafile=CA_FILE)
        # PIA's CA predates the stricter RFC 5280 checks that Python 3.13 turned
        # on. The chain and the server name are still verified.
        context.verify_flags &= ~ssl.VERIFY_X509_STRICT
        async with self._direct_session(
            ssl=context, resolver=PinnedResolver(server["ip"])
        ) as session:
            async with session.get(
                f"https://{server['cn']}:1337/addKey",
                params={"pt": token, "pubkey": public},
            ) as resp:
                if resp.status == 401:
                    self._token = None
                    raise TunnelError("PIA rejected the sign-in token")
                peer = await resp.json(content_type=None)
        if peer.get("status") != "OK":
            raise TunnelError("The PIA server refused the connection")

        config = (
            f"[Interface]\nPrivateKey = {private}\nFwMark = {MARK}\n"
            f"[Peer]\nPublicKey = {peer['server_key']}\nAllowedIPs = 0.0.0.0/0\n"
            f"Endpoint = {server['ip']}:{peer['server_port']}\n"
            "PersistentKeepalive = 25\n"
        )
        await run("ip", "link", "del", IFACE, check=False)
        await run("ip", "link", "add", IFACE, "type", "wireguard")
        await run("wg", "setconf", IFACE, "/dev/stdin", stdin=config)
        address = peer["peer_ip"].split("/")[0]
        await run("ip", "-4", "addr", "add", f"{address}/32", "dev", IFACE)
        await run("ip", "link", "set", IFACE, "mtu", "1420", "up")
        await run("ip", "route", "replace", "default", "dev", IFACE)

        deadline = time.time() + HANDSHAKE_TIMEOUT
        while not await self._handshake():
            if time.time() > deadline:
                raise TunnelError("The PIA server did not answer")
            await asyncio.sleep(0.25)

        self.session = aiohttp.ClientSession(
            connector=aiohttp.TCPConnector(
                limit=0,
                family=socket.AF_INET,
                # PIA's own DNS, so lookups stay inside the tunnel as well.
                resolver=AsyncResolver(nameservers=peer["dns_servers"]),
                ttl_dns_cache=300,
                socket_factory=bound_socket,
                ssl=True if self.verify_ssl else False,
            ),
            cookie_jar=aiohttp.DummyCookieJar(),
            timeout=aiohttp.ClientTimeout(total=None, sock_connect=15, sock_read=60),
        )
        try:
            async with self.session.get(
                EXIT_IP_URL, timeout=aiohttp.ClientTimeout(total=10)
            ) as resp:
                info = await resp.json(content_type=None)
            self.exit_ip = info.get("ip")
            self.exit_country = info.get("cn")
        except Exception as exc:
            log.warning("Could not check the exit address: %s", type(exc).__name__)

    async def _handshake(self):
        out = await run("wg", "show", IFACE, "latest-handshakes", check=False)
        try:
            return int(out.split()[-1])
        except (IndexError, ValueError):
            return 0
