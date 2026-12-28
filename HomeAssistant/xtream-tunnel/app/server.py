"""The Xtream server that the TV player connects to."""

import asyncio
import gzip
import hmac
import itertools
import json
import logging
import re
import time
from urllib.parse import quote, urljoin, urlsplit

import aiohttp
from aiohttp import web
from yarl import URL

from provider import SyncError, Unavailable
from signing import is_http, sign, verify
from slots import OWN, Full, Slots

log = logging.getLogger("server")

ART_KEYS = {
    "stream_icon", "cover", "cover_big", "movie_image", "backdrop_path", "category_icon",
}
PASS_HEADERS = (
    "Content-Type", "Content-Length", "Content-Range", "Accept-Ranges", "Last-Modified",
)
TURNED_AWAY = 60  # seconds a stopped player may not reopen the same channel
MAX_PLAYLIST = 4 << 20
MAX_IMAGE = 10 << 20
NETWORK_ERRORS = (aiohttp.ClientError, TimeoutError, OSError)


class Server:
    def __init__(self, options, provider, store):
        self.provider = provider
        self.store = store
        # The player signs in with the same login as the provider.
        self.username = provider.username
        self.password = provider.password
        self.include_vod = options.get("include_vod", True)
        self.connections = options.get("max_connections", 0)
        self.slots = Slots(self.limit)
        self.sessions = {}  # what this app's own ffmpegs may fetch, by token
        self._outside = {}  # streams that other players opened by themselves
        self._keys = itertools.count(1)
        self._stopped = {}  # (device, channel): until when it is turned away
        self.free_source = lambda: 1  # which source a new stream is; set by Players

    def limit(self):
        """Streams allowed at once: the setting, or else the provider's own limit."""
        if self.connections:
            return self.connections
        info = (self.provider.account or {}).get("user_info") or {}
        try:
            return max(int(info.get("max_connections") or 0), 0)
        except (TypeError, ValueError):
            return 0

    # Streams opened by other players, such as an Xtream app on a TV

    def outside(self):
        """Those streams, by key."""
        self.slots.active  # forgets HLS devices that have gone quiet
        for key, stream in list(self._outside.items()):
            if stream["hls"] and stream["device"] not in self.slots.hls:
                del self._outside[key]
        return self._outside

    def _note(self, request, channel_id, hls):
        """Remember who is watching what. Returns the stream's key."""
        device = request.remote
        if hls:  # many requests, one stream
            for key, stream in self.outside().items():
                if stream["hls"] and stream["device"] == device:
                    stream["channel"] = channel_id or stream["channel"]
                    return key
        agent = re.match(r"[\w .-]{2,24}", request.headers.get("User-Agent", ""))
        key = f"outside-{next(self._keys)}"
        source = self.free_source()
        self._outside[key] = {
            "source": source, "device": device, "hls": hls, "channel": channel_id,
            "name": f"{agent[0].strip() if agent else 'A player'} at {device}",
            "transport": None if hls else request.transport,
        }
        return key

    def disconnect(self, key):
        """End a stream that another player opened, and do not let it straight back in."""
        stream = self._outside.pop(key, None)
        if not stream:
            return
        until = time.monotonic() + TURNED_AWAY
        self._stopped[stream["device"], stream["channel"]] = until
        if stream["hls"]:
            self._stopped[stream["device"], "hls"] = until
            self.slots.hls.pop(stream["device"], None)
        elif stream["transport"]:
            stream["transport"].abort()

    def _turned_away(self, device, what):
        until = self._stopped.get((device, what), 0)
        if until and until < time.monotonic():
            del self._stopped[device, what]
            return False
        return bool(until)

    def app(self, players):
        app = web.Application(middlewares=[self._errors])
        players.routes(app)
        app.router.add_get("/healthz", self.health)
        for method in ("GET", "POST"):
            app.router.add_route(method, "/player_api.php", self.player_api)
        app.router.add_get("/cast/{token}", self.cast)
        app.router.add_get("/xmltv.php", self.xmltv)
        app.router.add_get("/get.php", self.playlist)
        app.router.add_get("/img/{sig}/{url}/{name}", self.image)
        app.router.add_get("/hls/{sig}/{url}/{name}", self.hls)
        app.router.add_get("/streaming/timeshift.php", self.timeshift_query)
        app.router.add_get(
            "/{kind:live|movie|series|timeshift}/{user}/{password}/{rest:.+}", self.stream
        )
        app.router.add_get("/{user}/{password}/{rest:[^/]+}", self.stream)
        return app

    @web.middleware
    async def _errors(self, request, handler):
        try:
            return await handler(request)
        except Unavailable:
            return web.Response(status=503, text="The VPN tunnel is down")
        except Full:
            log.warning("Stream refused: all %d connections are in use", self.limit())
            return web.Response(status=429, text="All connections are in use")
        except SyncError as exc:
            return web.Response(status=502, text=str(exc))
        except NETWORK_ERRORS as exc:
            log.warning("Provider request failed: %s", type(exc).__name__)
            return web.Response(status=502, text="The provider could not be reached")

    def _allowed(self, username, password):
        # Without this, an empty login would match before setup is finished.
        return self.provider.configured and hmac.compare_digest(
            f"{username}\n{password}".encode(), f"{self.username}\n{self.password}".encode()
        )

    def _require(self, username, password):
        if not self._allowed(username, password):
            raise web.HTTPForbidden(text="Wrong username or password")

    def _base(self, request):
        return f"{request.scheme}://{request.host}"

    def _remember_base(self, request):
        base = self._base(request)
        if self.store.get("client_base") != base:
            self.store.set("client_base", base)
        return base

    async def health(self, request):
        return web.Response(text="ok")

    # Lists

    async def player_api(self, request):
        params = dict(request.query)
        if request.method == "POST":
            params.update({k: v for k, v in (await request.post()).items() if isinstance(v, str)})
        if not self._allowed(params.pop("username", ""), params.pop("password", "")):
            return web.json_response({"user_info": {"auth": 0}})
        base = self._base(request)
        agent = request.headers.get("User-Agent")
        action = params.get("action", "")

        if action in ("", "get_account_info"):
            return web.json_response(await self._account(request, agent))
        if action == "get_live_categories":
            return web.json_response([
                {"category_id": g["id"], "category_name": g["name"], "parent_id": 0}
                for g in self.store.lineup_groups()
            ])
        if action == "get_live_streams":
            group = params.get("category_id")
            data = [
                {**c["raw"], "epg_channel_id": self.store.guide_id(c) or None}
                for c in self.store.lineup()
                if not group or group == "*" or c["group_id"] == group
            ]
        elif not self.include_vod and re.match(r"get_(vod|series)", action):
            return web.json_response([])
        else:
            data = await self.provider.api(params, agent)
        body = await asyncio.to_thread(lambda: json.dumps(self._clean(data, base)))
        return web.Response(text=body, content_type="application/json")

    def _clean(self, value, base):
        """Copy a reply, pointing artwork at the proxy and dropping direct links."""
        if isinstance(value, list):
            return [self._clean(v, base) for v in value]
        if not isinstance(value, dict):
            return value
        out = {}
        for key, item in value.items():
            if key == "direct_source":
                item = ""
            elif key in ART_KEYS and self.provider.proxy_logos:
                item = (
                    [self._art(v, base) for v in item] if isinstance(item, list)
                    else self._art(item, base)
                )
            else:
                item = self._clean(item, base)
            out[key] = item
        return out

    def _art(self, url, base):
        if not is_http(url):
            return url
        return base + sign(self.provider.secret, "img", url)

    async def _account(self, request, agent):
        try:
            account = await self.provider.load_account(agent)
        except (Unavailable, SyncError, *NETWORK_ERRORS):
            # Keep the player signed in through a short outage.
            account = self.provider.account
            if not account:
                raise
        url = URL(self._base(request))
        user = {
            **account["user_info"], "username": self.username, "password": self.password,
            "active_cons": str(self.slots.active),
        }
        if self.limit():
            user["max_connections"] = str(self.limit())
        server = {
            **(account.get("server_info") or {}), "url": url.host, "port": str(url.port),
            "https_port": "", "rtmp_port": "", "server_protocol": "http",
        }
        return {"user_info": user, "server_info": server}

    async def playlist(self, request):
        query = request.query
        self._require(query.get("username", ""), query.get("password", ""))
        base = self._remember_base(request)
        extension = "m3u8" if query.get("output") in ("m3u8", "hls") else "ts"
        names = {g["id"]: g["name"] for g in self.store.groups.values()}

        def attr(value):
            return re.sub(r'["\r\n]', "", str(value or ""))

        login = f"{base}/live/{quote(self.username, safe='')}/{quote(self.password, safe='')}"
        lines = ["#EXTM3U"]
        for c in self.store.lineup():
            raw = c["raw"]
            icon = raw.get("stream_icon")
            if self.provider.proxy_logos:
                icon = self._art(icon, base)
            name = attr(c["name"])
            lines.append(
                f'#EXTINF:-1 tvg-id="{attr(self.store.guide_id(c))}" tvg-name="{name}"'
                f' tvg-logo="{attr(icon)}" group-title="{attr(names.get(c["group_id"]))}",{name}'
            )
            lines.append(
                f"{login}/{quote(c['id'], safe='')}.{extension}"
            )
        return web.Response(text="\n".join(lines) + "\n", content_type="audio/x-mpegurl")

    async def xmltv(self, request):
        self._require(request.query.get("username", ""), request.query.get("password", ""))
        path = await self.provider.guide(self._remember_base(request))
        if not path:
            return web.Response(status=503, text="The guide has not been downloaded yet")
        compressed = "gzip" in request.headers.get("Accept-Encoding", "").lower()
        resp = web.StreamResponse(headers={"Content-Type": "application/xml; charset=utf-8"})
        with (open if compressed else gzip.open)(path, "rb") as guide:
            if compressed:
                resp.headers["Content-Encoding"] = "gzip"
                resp.content_length = path.stat().st_size
            await resp.prepare(request)
            while chunk := await asyncio.to_thread(guide.read, 1 << 18):
                await resp.write(chunk)
        return resp

    # Video

    async def stream(self, request):
        info = request.match_info
        self._require(info["user"], info["password"])
        parts = [info["kind"]] if "kind" in info else []
        parts += [self.provider.username, self.provider.password, *info["rest"].split("/")]
        if ".." in parts:
            raise web.HTTPNotFound
        live = info.get("kind", "live") == "live"
        channel_id = info["rest"].split("/")[-1].partition(".")[0] if live else None
        if self._turned_away(request.remote, channel_id):
            raise web.HTTPForbidden(text="Stopped from Home Assistant")
        self._stopped.pop((request.remote, "hls"), None)
        return await self._relay(request, self.provider.path(*parts), channel_id=channel_id)

    def channel_path(self, channel_id):
        return self.provider.path(
            "live", self.provider.username, self.provider.password, f"{channel_id}.ts"
        )

    async def cast(self, request):
        """A channel some player has chosen, for this app's own ffmpeg."""
        session = self.sessions.get(request.match_info["token"])
        if request.remote != OWN or not session:
            raise web.HTTPForbidden
        try:
            resp = await self._relay(request, session.path, session=session)
        except Full:
            session.fetch_error = "All connections are in use"
            raise
        except Unavailable:
            session.fetch_error = "The VPN is down"
            raise
        except NETWORK_ERRORS:
            session.fetch_error = "The provider could not be reached"
            raise
        if resp.status >= 400:
            session.fetch_error = f"The provider refused the channel (status {resp.status})"
        return resp

    async def timeshift_query(self, request):
        query = dict(request.query)
        self._require(query.pop("username", ""), query.pop("password", ""))
        url = URL(self.provider.base + "/streaming/timeshift.php").with_query(
            username=self.provider.username, password=self.provider.password, **query
        )
        return await self._relay(request, str(url))

    async def hls(self, request):
        info = request.match_info
        url = verify(self.provider.secret, "hls", info["sig"], info["url"])
        if not url or self._turned_away(request.remote, "hls"):
            raise web.HTTPForbidden
        return await self._relay(request, url, hls=True)

    def _rewrite_hls(self, text, final_url):
        def link(target):
            absolute = urljoin(final_url, target)
            if not is_http(absolute):
                return target
            return sign(self.provider.secret, "hls", absolute)

        lines = []
        for line in text.splitlines():
            line = line.strip()
            if line.startswith("#"):
                line = re.sub(r'URI="([^"]+)"', lambda m: f'URI="{link(m[1])}"', line)
            elif line:
                line = link(line)
            lines.append(line)
        return "\n".join(lines) + "\n"

    async def _relay(self, request, url, hls=False, channel_id=None, session=None):
        hls = hls or urlsplit(url).path.endswith(".m3u8")
        async with self.slots.hold(request.remote, hls):
            if session:
                session.connected = True
                try:
                    return await self._pass_on(request, url)
                finally:
                    session.connected = False
            key = self._note(request, channel_id, hls)
            try:
                return await self._pass_on(request, url)
            finally:
                if not hls:
                    self._outside.pop(key, None)

    async def _pass_on(self, request, url):
        headers = self.provider.headers(request.headers.get("User-Agent"))
        headers["Accept-Encoding"] = "identity"
        if "Range" in request.headers:
            headers["Range"] = request.headers["Range"]
        async with self.provider.session.request(
            request.method, URL(url, encoded=True), headers=headers,
            allow_redirects=True,
            timeout=aiohttp.ClientTimeout(total=None, sock_connect=15, sock_read=30),
        ) as upstream:
            kind = upstream.headers.get("Content-Type", "").lower()
            is_playlist = "mpegurl" in kind or upstream.url.path.endswith(".m3u8")
            if is_playlist and upstream.status == 200 and request.method == "GET":
                body = bytearray()
                async for chunk in upstream.content.iter_chunked(1 << 16):
                    body += chunk
                    if len(body) > MAX_PLAYLIST:
                        return web.Response(status=502, text="Playlist too large")
                return web.Response(
                    text=self._rewrite_hls(body.decode("utf-8", "replace"), str(upstream.url)),
                    content_type="application/vnd.apple.mpegurl",
                    headers={"Cache-Control": "no-cache"},
                )

            resp = web.StreamResponse(status=upstream.status)
            for name in PASS_HEADERS:
                if name in upstream.headers:
                    resp.headers[name] = upstream.headers[name]
            await resp.prepare(request)
            if request.method == "HEAD":
                return resp
            try:
                async for chunk in upstream.content.iter_any():
                    await resp.write(chunk)
                await resp.write_eof()
            except NETWORK_ERRORS as exc:
                # Either side hung up. Drop the connection so that the player
                # sees a broken stream and reconnects.
                log.info("Stream ended: %s", type(exc).__name__)
                if request.transport:
                    request.transport.abort()
            return resp

    # Artwork

    async def image(self, request):
        info = request.match_info
        url = verify(self.provider.secret, "img", info["sig"], info["url"])
        if not url:
            raise web.HTTPForbidden
        return await self.fetch_image(url)

    async def fetch_image(self, url):
        async with self.provider.session.get(
            url, headers=self.provider.headers(), timeout=aiohttp.ClientTimeout(total=20),
        ) as upstream:
            kind = upstream.headers.get("Content-Type", "").split(";")[0].strip().lower()
            if upstream.status != 200:
                return web.Response(status=404)
            if kind in ("", "application/octet-stream", "binary/octet-stream"):
                kind = "image/png"  # mislabelled logos; decoders look at the content
            if not kind.startswith("image/"):
                return web.Response(status=404)
            body = bytearray()
            async for chunk in upstream.content.iter_chunked(1 << 16):
                body += chunk
                if len(body) > MAX_IMAGE:
                    return web.Response(status=404)
        return web.Response(
            body=bytes(body),
            headers={
                "Content-Type": kind,
                "Cache-Control": "public, max-age=604800",
                "Content-Security-Policy": "default-src 'none'; sandbox",
                "X-Content-Type-Options": "nosniff",
            },
        )
