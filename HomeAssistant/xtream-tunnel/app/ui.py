"""The channel page, shown inside Home Assistant."""

import asyncio
import logging
import os
import re
import time
from pathlib import Path

from aiohttp import web

import audit
import duplicates
import guide_index
from caster import MEDIA
from homeassistant import HomeAssistantError
from players import PlayError

INGRESS = os.environ.get("INGRESS_PEER", "172.30.32.2")
log = logging.getLogger("ui")
STATIC = Path(__file__).with_name("static")
SHARED = {
    "player.js": STATIC / "player.js",
    "record.js": STATIC / "record.js",
    "hls.js": MEDIA / "hls.js",
    "unavailable.png": MEDIA / "unavailable.png",
}
PAGE = 200
GUIDE_PAGE = 50
GUIDE_HOURS = 6
ON_CHANNELS = 20  # channels and programmes in one answer to the assistant
ON_SHOWS = 60
# All that the assistant app may do here, and only with TVs.
ASSISTANT_MAY = {
    ("GET", "/api/channels"), ("GET", "/api/players"), ("GET", "/api/whats-on"),
    ("POST", "/api/players/play"), ("POST", "/api/players/stop"),
}


def plain(name):
    """A channel's name as people may say it: "BBC One" and "bbc 1" are the same."""
    return "".join(_words(name))


def _words(name):
    words = {"one": "1", "two": "2", "three": "3", "four": "4", "five": "5"}
    return [words.get(w, w) for w in re.findall(r"[^\W_]+|\+", name.casefold())]


def named(channels, wanted):
    """The channels meant by a name: "ITV" is ITV1 in any region, "BBC" is all of the BBC's."""
    key = duplicates.describe(wanted)[0]
    if same := [c for c in channels if duplicates.describe(c["name"])[0] == key]:
        return same
    name, parts = plain(wanted), [p for p in map(plain, wanted.split()) if p]

    def starts(channel):
        words = _words(channel["name"])
        return any("".join(words[n:]).startswith(name) for n in range(len(words)))

    return [c for c in channels if starts(c)] or [
        c for c in channels if all(p in plain(c["name"]) for p in parts)
    ]


class UI:
    def __init__(self, tunnel, provider, store, server, players, recorder, assistant=""):
        self.assistant = assistant if re.fullmatch(r"[a-z0-9_]+", assistant or "") else ""
        self._assistant_at = (None, 0)  # its address, and when that was asked
        self.recorder = recorder
        self.players = players
        self.tunnel = tunnel
        self.provider = provider
        self.store = store
        self.server = server
        self.port = 8780

    def app(self):
        app = web.Application(middlewares=[self._guard], client_max_size=4 << 20)
        app.router.add_get("/", self.index)
        app.router.add_get("/guide", self.guide_page)
        app.router.add_get("/recordings", self.recordings_page)
        app.router.add_get("/api/recordings", self.recordings)
        app.router.add_post("/api/recordings/{action:[a-z]+}", self.recordings_do)
        app.router.add_get(
            r"/api/recordings/{id:\d+}/{name:index\.m3u8|seg\d+\.ts|video\.mp4}", self.recording_file
        )
        app.router.add_get("/api/guide", self.guide)
        app.router.add_get("/api/whats-on", self.whats_on)
        app.router.add_post("/api/favourites", self.set_favourite)
        app.router.add_get("/api/duplicates", self.duplicates)
        app.router.add_get("/api/status", self.status)
        app.router.add_get("/api/vpn-check", self.vpn_check)
        app.router.add_get("/api/groups", self.groups)
        app.router.add_post("/api/groups", self.set_groups)
        app.router.add_get("/api/channels", self.channels)
        app.router.add_post("/api/channels", self.set_channels)
        app.router.add_post("/api/phrases", self.set_phrases)
        app.router.add_post("/api/undo", self.undo)
        app.router.add_post("/api/refresh", self.refresh)
        app.router.add_post("/api/reconnect", self.reconnect)
        app.router.add_get("/api/logo/{id}", self.logo)
        app.router.add_get("/static/{name}", self.static)
        app.router.add_get("/api/players", self.players_status)
        app.router.add_post(
            "/api/players/{action:play|stop|move|step|volume|pause|disconnect}", self.players_do
        )
        app.router.add_get("/api/receivers", self.receivers)
        app.router.add_post("/api/receivers", self.set_receiver)
        app.router.add_get("/api/players/multicast.m3u", self.multicast_file)
        app.router.add_get(
            r"/api/players/hls/{generation:\d+}/{name:index\d*\.(m3u8|ts)}", self.hls
        )
        return app

    @web.middleware
    async def _guard(self, request, handler):
        # Home Assistant signs users in, then forwards from this address. Anything
        # else on the internal network is turned away.
        request["assistant"] = False
        if request.remote != INGRESS:
            if (request.method, request.path) not in ASSISTANT_MAY \
                    or not await self._is_assistant(request.remote):
                raise web.HTTPForbidden
            request["assistant"] = True
        if request.method == "POST" and request.content_type != "application/json":
            raise web.HTTPUnsupportedMediaType
        return await handler(request)

    async def _is_assistant(self, address):
        """Whether a request comes from the app chosen in the options, by asking Home Assistant."""
        if not self.assistant:
            return False
        known, asked = self._assistant_at
        if not asked or time.monotonic() - asked > 5:
            try:
                known = await self.players.home.app_address(self.assistant)
            except (HomeAssistantError, KeyError, AttributeError):
                known = None
            self._assistant_at = (known, time.monotonic())
        return bool(known) and address == known

    async def find_port(self):
        """The host port may have been changed on the Configuration tab."""
        try:
            self.port = self.players.port = await self.players.home.port()
        except (HomeAssistantError, KeyError):
            pass  # the default is right unless someone changed it

    async def index(self, request):
        return web.FileResponse(
            STATIC / "index.html", headers={"Cache-Control": "no-cache"}
        )

    async def guide_page(self, request):
        return web.FileResponse(
            STATIC / "guide.html", headers={"Cache-Control": "no-cache"}
        )

    async def guide(self, request):
        """Listings for the visible channels, a page at a time."""
        query = request.query
        try:
            start = int(query.get("start", time.time()))
            offset = max(int(query.get("offset", 0)), 0)
        except ValueError:
            raise web.HTTPBadRequest from None
        stop = start + GUIDE_HOURS * 3600
        path = self.provider.listings
        ready = path.exists()
        words = query.get("q", "").split()
        favourites = self.store.favourites(self._user(request))
        only = query.get("favourites") == "1"

        def guide_id(channel):
            return self.store.guide_id(channel).lower()

        def load():
            # A search matches channel names, or programmes in this period.
            groups = self.store.groups
            found = self.store.search(show="visible")
            copies = {}
            if only:  # every one of them, whatever else is switched on
                found = [c for c in found if c["id"] in favourites]
            elif query.get("copies") != "1":
                names = {gid: g["name"] for gid, g in groups.items()}
                unique = duplicates.remove(found, names)
                copies = {c["id"]: others for c, others in unique}
                found = [c for c, _ in unique]
            if query.get("group"):
                found = [c for c in found if c["group_id"] == query["group"]]
            if words:
                titles = guide_index.on_air(path, start, stop, words) if ready else set()
                found = [
                    c for c in found if guide_id(c) in titles
                    or all(w.casefold() in c["name"].casefold() for w in words)
                ]
            if ready and query.get("listed") == "1" and not only:
                listed = guide_index.on_air(path, start, stop)
                found = [c for c in found if guide_id(c) in listed]
            found.sort(key=lambda c: groups[c["group_id"]]["position"])
            sizes = {}
            for c in found:
                sizes[c["group_id"]] = sizes.get(c["group_id"], 0) + 1
            page = found[offset:offset + GUIDE_PAGE]
            ids = {guide_id(c) for c in page} - {""}
            shows = guide_index.listings(path, ids, start, stop) if ready else {}
            return {
                "ready": ready, "favourites": len(favourites),
                "total": len(found), "start": start, "stop": stop,
                "channels": [
                    {
                        "id": c["id"], "name": c["name"],
                        "logo": bool(c["raw"].get("stream_icon")),
                        "group": groups[c["group_id"]]["name"],
                        "group_size": sizes[c["group_id"]],
                        "copies": copies.get(c["id"], []),
                        "favourite": c["id"] in favourites,
                        "programmes": shows.get(guide_id(c), []),
                    }
                    for c in page
                ],
            }

        answer = await asyncio.to_thread(load)
        planned = self.recorder.planned({c["id"] for c in answer["channels"]})
        for c in answer["channels"]:
            c["recordings"] = planned.get(c["id"], [])
        return web.json_response(answer)

    async def whats_on(self, request):
        """Programmes on the channels with this name, or with this title, for the assistant."""
        query = request.query
        try:
            start = int(query.get("start") or time.time())
            hours = min(max(float(query.get("hours") or 3), 0), 96)
            stop = start + max(int(hours * 3600), 1)
        except (ValueError, OverflowError):
            raise web.HTTPBadRequest from None
        if not 0 < start < 1 << 40:
            raise web.HTTPBadRequest
        wanted, words = query.get("channel", ""), query.get("title", "").split()
        path = self.provider.listings

        def load():
            if not path.exists():
                return {"ready": False, "channels": [], "programmes": []}
            groups = self.store.groups
            found = self.store.search(show="visible")
            if name := plain(wanted):
                found = named(found, wanted) or named(self.store.search(show="all"), wanted)
            found.sort(key=lambda c: groups[c["group_id"]]["position"])
            found = [c for c, _ in duplicates.remove(found, {g: v["name"] for g, v in groups.items()})]
            by_guide = {}
            for c in found:
                by_guide.setdefault(self.store.guide_id(c).lower(), c)
            by_guide.pop("", None)
            if words:
                rows = guide_index.titled(path, words, by_guide.keys(), start, stop, ON_SHOWS + 1)
            else:
                listed = guide_index.on_air(path, start, stop)
                ids = [g for g in by_guide if g in listed][:ON_CHANNELS]
                shows = guide_index.listings(path, ids, start, stop)
                rows = [(g, *show) for g in ids for show in shows[g]]
            return {
                "ready": True, "more": len(rows) > ON_SHOWS,
                "matching": len(found) if name or not words else None,
                "channels": [c["name"] for c in found[:ON_CHANNELS]] if name else [],
                "programmes": [
                    {
                        "channel_id": by_guide[g]["id"], "channel": by_guide[g]["name"],
                        "start": a, "stop": b, "title": title, "subtitle": subtitle, "about": about,
                    }
                    for g, a, b, title, subtitle, about in rows[:ON_SHOWS]
                ],
            }

        return web.json_response(await asyncio.to_thread(load))

    # Recordings

    async def recordings_page(self, request):
        return web.FileResponse(
            STATIC / "recordings.html", headers={"Cache-Control": "no-cache"}
        )

    async def recordings(self, request):
        return web.json_response(
            await self.recorder.list(), headers={"Cache-Control": "no-store"}
        )

    async def recordings_do(self, request):
        body = await request.json()
        doing = asyncio.create_task(self._do_recording(request.match_info["action"], body))
        doing.add_done_callback(lambda task: task.cancelled() or task.exception())
        try:
            await asyncio.shield(doing)
        except (PlayError, HomeAssistantError) as exc:
            return web.json_response(
                {"error": str(exc), "busy": list(getattr(exc, "busy", ()))}, status=409
            )
        except (TypeError, ValueError, KeyError):
            raise web.HTTPBadRequest from None
        return await self.recordings(request)

    async def _do_recording(self, action, body):
        recorder = self.recorder
        instead = str(body["instead"]) if body.get("instead") else None
        repeat = body.get("repeat")
        if repeat is not None and not isinstance(repeat, dict):
            raise ValueError
        if action == "record":
            minutes = min(max(int(body.get("minutes") or 0), 0), 720)
            await recorder.record(
                str(body["channel"]), int(body.get("start") or 0), minutes, repeat, instead
            )
        elif action == "pass":
            await recorder.change_rule(int(body["id"]), repeat or {})
        elif action == "unpass":
            await recorder.delete_rule(int(body["id"]))
        elif action == "start":
            await recorder.start_now(int(body["id"]), instead)
        elif action == "watched":
            recorder.watched(int(body["id"]), float(body["seconds"]))
        elif action == "show":
            await recorder.show(
                int(body["id"]), str(body["player"]), max(float(body.get("seconds") or 0), 0)
            )
        elif action in ("cancel", "stop", "delete"):
            await getattr(recorder, action)(int(body["id"]))
        else:
            raise ValueError

    async def recording_file(self, request):
        return self.recorder.file(request)

    @staticmethod
    def _user(request):
        """Who is signed in to Home Assistant, which adds this to every request."""
        return request.headers.get("X-Remote-User-Id", "")

    async def set_favourite(self, request):
        body = await request.json()
        channel, on = str(body.get("id")), body.get("on") is True
        if on and channel not in self.store.channels:
            raise web.HTTPNotFound
        self.store.set_favourite(self._user(request), channel, on)
        return web.json_response({"id": channel, "on": on})

    async def duplicates(self, request):
        """Every channel that stands in for others, for checking the rules."""
        names = {gid: g["name"] for gid, g in self.store.groups.items()}
        return web.json_response([
            {"group": names[c["group_id"]], "name": c["name"], "copies": copies}
            for c, copies in duplicates.remove(self.store.visible(), names) if copies
        ])

    async def status(self, request):
        info = (self.provider.account or {}).get("user_info", {})
        return web.json_response({
            "tunnel": {
                "state": self.tunnel.state, "error": self.tunnel.error,
                "region": self.tunnel.region_name, "exit_ip": self.tunnel.exit_ip,
                "exit_country": self.tunnel.exit_country, "regions": self.tunnel.regions,
            },
            "playlist": {
                "syncing": self.provider.syncing, "error": self.provider.error,
                "last_sync": self.store.get("last_sync"),
                "total": len(self.store.present), "visible": len(self.store.visible()),
                "sent": len(self.store.lineup()),
            },
            "guide": {
                "error": self.provider.guide_error, "counts": self.provider.guide_counts,
                "extra": len(self.store.extra_ids),
            },
            "account": {
                "expires": info.get("exp_date"), "status": info.get("status"),
                "max_connections": info.get("max_connections"),
            },
            "player": {"port": self.port},
            "streams": self.server.slots.active, "max_streams": self.server.limit(),
            "phrases": self.store.phrases,
        })

    async def vpn_check(self, request):
        return web.json_response(await audit.check(self.tunnel))

    async def groups(self, request):
        return web.json_response(self.store.group_summary())

    async def channels(self, request):
        query = request.query
        found = self.store.search(
            query.get("group"), query.get("q", ""), query.get("show", "all")
        )
        try:
            offset = max(int(query.get("offset", 0)), 0)
        except ValueError:
            raise web.HTTPBadRequest from None
        return web.json_response({
            "total": len(found),
            "channels": [
                {
                    "id": c["id"], "name": c["name"], "visible": c["visible"],
                    "new": c["new"], "logo": bool(c["raw"].get("stream_icon")),
                    "group": self.store.groups[c["group_id"]]["name"],
                }
                for c in found[offset:offset + PAGE]
            ],
        })

    async def set_groups(self, request):
        data = await request.json()
        ids = data.get("ids") or [g["id"] for g in self.store.group_summary()]
        self.store.set_groups(ids, bool(data["enabled"]))
        return self._changed()

    async def set_channels(self, request):
        """Change the listed channels, or everything matching a search."""
        data = await request.json()
        ids = data.get("ids")
        if ids is None:
            match = data["match"]
            ids = [
                c["id"] for c in self.store.search(
                    match.get("group"), match.get("q", ""), match.get("show", "all")
                )
            ]
        self.store.set_channels(ids, bool(data["enabled"]))
        return self._changed()

    async def set_phrases(self, request):
        self.store.set_phrases([str(p) for p in (await request.json())["phrases"]])
        return self._changed()

    async def undo(self, request):
        self.store.undo()
        return self._changed()

    def _changed(self):
        self.provider.prebuild()
        return web.json_response({"visible": len(self.store.visible())})

    async def refresh(self, request):
        self.provider.wake()
        return web.json_response({})

    async def reconnect(self, request):
        self.tunnel.reconnect()
        return web.json_response({})

    # The player

    async def static(self, request):
        path = SHARED.get(request.match_info["name"])
        if not path:
            raise web.HTTPNotFound
        return web.FileResponse(path, headers={"Cache-Control": "no-cache"})

    async def players_status(self, request):
        return await self._players(request.query.get("me"))

    async def _players(self, browser):
        status = await self.players.status(browser)
        status["recordings"] = self.recorder.current()
        return web.json_response(status, headers={"Cache-Control": "no-store"})

    async def players_do(self, request):
        """Play, stop, move, step or set the volume, then say how things stand."""
        body = await request.json()
        if request["assistant"]:
            player = str(body.get("player"))
            if not player.startswith("media_player."):
                raise web.HTTPForbidden
            log.info("The assistant asked to %s on %s", request.match_info["action"], player)
        # Carried through even if the page closes meanwhile, so that no player is
        # left half changed.
        doing = asyncio.create_task(self._do(request.match_info["action"], body))
        doing.add_done_callback(lambda task: task.cancelled() or task.exception())
        try:
            await asyncio.shield(doing)
        except (PlayError, HomeAssistantError) as exc:
            return web.json_response(
                {"error": str(exc), "busy": list(getattr(exc, "busy", ()))}, status=409
            )
        except (TypeError, ValueError):
            raise web.HTTPBadRequest from None
        return await self._players(body.get("me"))

    async def _do(self, action, body):
        player = str(body.get("player"))
        instead = str(body["instead"]) if body.get("instead") else None
        if player.startswith("recording"):
            raise PlayError("Recordings are stopped with their own button")
        if action == "play":
            channel = self.store.channels.get(str(body.get("channel")))
            if not channel or not channel["present"]:
                raise PlayError("That channel is no longer in the list")
            await self.players.play(player, channel, instead)
        elif action == "stop":
            await self.players.stop(player)
        elif action == "disconnect":
            await self.players.disconnect(str(body.get("source")))
        elif action == "pause":
            await self.players.pause(player)
        elif action == "move":
            await self.players.move(player, str(body.get("to")))
        elif action == "step":
            await self.players.step(player, -1 if body.get("by") == -1 else 1, instead)
        else:
            await self.players.volume(player, body.get("level"), body.get("muted"))

    async def receivers(self, request):
        """Every cast receiver with a screen, and whether it is a player."""
        try:
            return web.json_response(await self.players.all_receivers())
        except HomeAssistantError as exc:
            return web.json_response({"error": str(exc)}, status=409)

    async def set_receiver(self, request):
        body = await request.json()
        try:
            await self.players.set_receiver(str(body.get("id")), body.get("on") is True)
        except (PlayError, HomeAssistantError) as exc:
            return web.json_response({"error": str(exc)}, status=409)
        return await self.receivers(request)

    async def multicast_file(self, request):
        """A small playlist that opens the multicast in VLC and the like."""
        player = request.query.get("player", "network")
        if player not in {p["id"] for p in self.players.networks()}:
            raise web.HTTPNotFound
        play = self.players.playing.get(player)
        name = f"IP Source {self.players._number(player)}"
        if play:
            name += f": {play.session.channel['name']}"
        name = name.replace("\r", " ").replace("\n", " ")
        group, port = self.players.target(player)
        return web.Response(
            text=f"#EXTM3U\n#EXTINF:-1,{name}\nudp://@{group}:{port}\n",
            content_type="audio/x-mpegurl",
            headers={"Content-Disposition": 'attachment; filename="multicast.m3u"'},
        )

    async def hls(self, request):
        return self.players.file(request)

    async def logo(self, request):
        channel = self.store.channels.get(request.match_info["id"])
        url = channel and channel["raw"].get("stream_icon")
        if not url:
            raise web.HTTPNotFound
        try:
            return await self.server.fetch_image(url)
        except Exception:
            return web.Response(status=404)
