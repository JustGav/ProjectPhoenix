"""The players: this browser and every TV Home Assistant can cast to.

Each player has its own channel, volume and controls. Players on the same channel
share one session, and so one connection to the provider. Each of those connections
is an IP source, numbered from 1, which can also go out as multicast. That makes a
source a player too, called "network" for the first and "network-2" for the second.

A source that is being recorded is locked. Players may join and leave it, but nothing
changes its channel or takes its connection until the recording has ended.
"""

import asyncio
import hmac
import ipaddress
import itertools
import logging
import re
import secrets
import time

from aiohttp import web

import guide_index
from caster import MEDIA, Session
from homeassistant import HomeAssistant, HomeAssistantError
from multicast import Sender

log = logging.getLogger("players")

NETWORK = re.compile(r"network(-\d+)?")
MOST_STREAMS = 8  # sources shown, however many connections there are
BROWSER = re.compile(r"browser-[0-9a-f]{16}")
BROWSER_GONE = 90  # seconds since a page last asked; hidden pages ask once a minute
POLL = 2
CORS = {"Access-Control-Allow-Origin": "*", "Access-Control-Allow-Headers": "*"}


class PlayError(Exception):
    busy = ()  # what could be stopped to make room
    full = False  # whether it is for want of a connection


def multicast_address(first, port, number):
    """Where a stream goes. The first uses the settings, and others count up from there.

    The port differs too, as some players mix up streams that share one.
    """
    group = ipaddress.IPv4Address(first)
    step = 1 if (group + MOST_STREAMS).is_multicast else -1
    return str(group + step * (number - 1)), port + (
        2 if port + 2 * MOST_STREAMS <= 65535 else -2
    ) * (number - 1)


class Play:
    """A player that is playing something."""

    def __init__(self, player_id, name, session):
        self.id = player_id
        self.name = name
        self.session = session
        self.task = None
        self.shown = None  # what a TV was last told to show
        self.gone = None  # called when it leaves; only recordings need it


class Players:
    def __init__(self, options, server, store, provider):
        self.address = (options.get("multicast_address") or "239.255.80.1").strip()
        self.multicast = (
            self.address, options.get("multicast_port", 5004),
            options.get("multicast_ttl", 1), (options.get("multicast_interface") or "").strip(),
            options.get("buffer_seconds", 3),
        )
        self.retries = options.get("retry_attempts", 5)
        self.server = server
        self.store = store
        self.provider = provider
        self.home = HomeAssistant()
        self.port = 8780
        self.sessions = {}  # channel id: Session
        self.playing = {}  # player id: Play
        self.errors = {}  # player id: why it stopped by itself
        self.pages = {}  # browser player id: when its page last asked
        self._programmes = {}
        self._lock = asyncio.Lock()
        self.recorder = None  # set once there is one
        server.free_source = self._free_source
        server.slots.reserved = lambda: sum(
            not s.connected for s in self.sessions.values() if s.recorders
        )
        # The cast receivers chosen as players. All of them until someone chooses.
        self.receivers = store.get("receivers")
        self.key = store.get("tv_key")
        if not self.key:
            self.key = secrets.token_hex(16)
            store.set("tv_key", self.key)

    # Which cast receivers are players

    def _allowed(self, player_id):
        return self.receivers is None or player_id in self.receivers

    async def all_receivers(self):
        return [
            {**{k: tv[k] for k in ("id", "name", "area", "ready")}, "on": self._allowed(tv["id"])}
            for tv in sorted(await self.home.players(), key=lambda t: t["name"].casefold())
        ]

    async def set_receiver(self, player_id, on):
        known = {tv["id"] for tv in await self.home.players()}
        if player_id not in known:
            raise PlayError("That player was not found")
        chosen = known if self.receivers is None else set(self.receivers)
        chosen = chosen | {player_id} if on else chosen - {player_id}
        self.receivers = sorted(chosen)
        self.store.set("receivers", self.receivers)
        if not on:
            await self.stop(player_id)

    # The incoming streams, each of which can go out as multicast

    def _taken(self):
        return {s.source for s in self.sessions.values()} | {
            s["source"] for s in self.server.outside().values()
        }

    def _free_source(self):
        taken = self._taken()
        return next(n for n in itertools.count(1) if n not in taken)

    def networks(self):
        """One source for each connection there may be."""
        count = max(min(self.server.limit() or 2, MOST_STREAMS), *self._taken(), 1)
        return [
            {"id": player_id, "kind": "network", "name": f"IP Source {n}", "source": n,
             "address": "udp://@{}:{}".format(*self.target(player_id))}
            for n in range(1, count + 1)
            for player_id in ["network" if n == 1 else f"network-{n}"]
        ]

    @staticmethod
    def _locked(session):
        return bool(session and session.recorders)

    def _check_lock(self, session):
        if self._locked(session):
            raise PlayError(
                f"IP Source {session.source} is recording {session.channel['name']}, so it"
                " cannot be changed or stopped. Stop the recording first"
            )

    def _on_session(self, session):
        """Who is connected to a session, for people to read."""
        return [
            {"id": p.id, "name": p.name, "recording": bool(p.gone)}
            for p in self.playing.values()
            if p.session is session and not NETWORK.fullmatch(p.id)
        ]

    def _outside_channel(self, stream):
        return self.store.channels.get(stream["channel"])

    def _holders(self, unavailable=False):
        """Everything that could be stopped to make room. Recordings cannot."""
        return [
            {
                "id": cid, "source": s.source, "name": s.channel["name"],
                "players": self._on_session(s), "sending": bool(s.senders),
            }
            for cid, s in self.sessions.items()
            if not self._locked(s) and (unavailable or s.state != "unavailable")
        ] + [
            {
                "id": key, "source": s["source"], "sending": False,
                "name": (self._outside_channel(s) or {"name": "a film or programme"})["name"],
                "players": [{"id": key, "name": s["name"], "recording": False}],
            }
            for key, s in self.server.outside().items()
        ]

    async def _source(self, player):
        """What comes in on a source, and who is connected to it."""
        now = {"state": "stopped", "channel": None, "note": self.errors.get(player["id"]),
               "clients": [], "sending": False, "key": None}
        for key, stream in self.server.outside().items():
            if stream["source"] == player["source"]:
                channel = self._outside_channel(stream)
                now.update(
                    state="playing", error=None, key=key, note=None,
                    clients=[{"id": key, "name": stream["name"], "recording": False}],
                    channel=self._facts(channel) if channel
                    else {"id": None, "name": "A film or programme", "logo": False},
                    programme=await self._programme(channel) if channel else None,
                )
        for cid, session in list(self.sessions.items()):
            if session.source == player["source"]:
                sender = session.senders.get(player["id"])
                now.update(
                    session.status(), key=cid, note=None, channel=self._facts(session.channel),
                    clients=self._on_session(session), multicast=bool(sender),
                    locked=self._locked(session),
                    programme=await self._programme(session.channel),
                    sending=bool(sender and sender.sending),
                    network_error=sender.error if sender else None,
                )
        return now

    @staticmethod
    def _facts(channel):
        return {
            "id": channel["id"], "name": channel["name"],
            "logo": bool(channel["raw"].get("stream_icon")),
        }

    async def disconnect(self, key):
        """Stop an incoming stream, for everyone connected to it."""
        self._check_lock(self.sessions.get(key))
        self.server.disconnect(key)
        await asyncio.gather(*(
            self.stop(p.id) for p in list(self.playing.values())
            if p.session.channel["id"] == key
        ))

    @staticmethod
    def _number(player_id):
        return int(player_id.partition("-")[2] or 1)

    def target(self, player_id):
        return multicast_address(*self.multicast[:2], self._number(player_id))

    # What the page shows

    async def status(self, browser=None):
        if browser and BROWSER.fullmatch(browser):
            self.pages[browser] = time.monotonic()
        else:
            browser = None
        problem = None
        try:
            tvs = await self.home.players()
        except HomeAssistantError as exc:
            tvs, problem = self.home._players, str(exc)
        tvs = [tv for tv in tvs if self._allowed(tv["id"])]
        everything = [
            *([{"id": browser, "kind": "browser", "name": "This browser"}] if browser else []),
            *({**tv, "kind": "tv"} for tv in sorted(tvs, key=lambda t: t["name"].casefold())),
            *self.networks(),
        ]
        return {
            "limit": self.server.limit(), "in_use": self.server.slots.active,
            "problem": problem,
            "players": [
                {**{k: v for k, v in p.items() if k not in ("content", "title")},
                 **await self._now(p)}
                for p in everything
            ],
        }

    async def _now(self, player):
        if player["kind"] == "network":
            return await self._source(player)
        play = self.playing.get(player["id"])
        error = self.errors.get(player["id"])
        if not play:
            now = {"state": "stopped", "channel": None, "note": error}
            if self._is_recording(player):
                now.update(note=None, watching=player["title"] or "A recording",
                           paused=player["state"] == "paused")
            return now
        session = play.session
        now = {
            **session.status(), "note": error, "source": session.source,
            "channel": self._facts(session.channel),
            "programme": await self._programme(session.channel),
        }
        if player["kind"] == "browser" and session.state == "playing" and session.parts():
            now["hls"] = f"api/players/hls/{session.generation}/index.m3u8"
        if player["kind"] == "tv" and session.state == "playing" and not play.shown:
            now["state"] = "starting"
        return now

    def _is_recording(self, player):
        """Whether a TV is showing one of this app's recordings."""
        return (
            f"/tv/{self.key}/recording/" in str(player.get("content"))
            and player.get("state") in ("playing", "paused", "buffering")
        )

    async def _programme(self, channel):
        """What is on now, looked up at most once a minute."""
        known, until = self._programmes.get(channel["id"], (None, 0))
        if time.time() < until:
            return known
        now, guide_id = int(time.time()), self.store.guide_id(channel).lower()
        shows = []
        if guide_id and self.provider.listings.exists():
            try:
                found = await asyncio.to_thread(
                    guide_index.listings, self.provider.listings, [guide_id], now, now + 1
                )
                shows = found[guide_id]
            except Exception:
                pass  # the guide is being replaced; asked again in a minute
        known = {"title": shows[-1][2], "start": shows[-1][0], "stop": shows[-1][1]} if shows else None
        if len(self._programmes) > 100:
            self._programmes.clear()
        until = min(now + 60, known["stop"]) if known else now + 60
        self._programmes[channel["id"]] = known, until
        return known

    # Controls

    async def _named(self, player_id):
        """The player's name, once sure that it can be used."""
        if NETWORK.fullmatch(player_id):
            network = next((p for p in self.networks() if p["id"] == player_id), None)
            if not network:
                raise PlayError("There are not enough connections for that many streams")
            return network["name"]
        if BROWSER.fullmatch(player_id):
            self.pages[player_id] = time.monotonic()
            return "a browser"
        tv = next((p for p in await self.home.players() if p["id"] == player_id), None)
        if not tv:
            raise PlayError("That player was not found")
        if not self._allowed(player_id):
            raise PlayError(f"{tv['name']} is not chosen as a player on the channel page")
        if not tv["ready"]:
            raise PlayError(f"Home Assistant cannot reach {tv['name']}")
        if not self.port:
            raise PlayError("Port 8780 is switched off on the Configuration tab")
        return tv["name"]

    def _check_room(self, player_id, channel):
        """Refuse a channel that has no connection left, before stopping anything."""
        running = {
            cid for cid, s in self.sessions.items()
            if s.state != "unavailable" or self._locked(s)
        }
        limit = self.server.limit()
        if not limit or channel["id"] in running:
            return
        used = max(self.server.slots.active, len(running))
        mine = self.playing.get(player_id)
        if mine and mine.session.channel["id"] in running and self._users(mine.session) == 1:
            used -= 1
        if used >= limit:
            recording = [s for s in self.sessions.values() if self._locked(s)]
            error = PlayError(
                f"Every IP Source is recording. Until one finishes, only"
                f" {' and '.join(s.channel['name'] for s in recording)} can be played"
                if len(recording) >= limit else
                ("The provider's only connection is" if limit == 1
                 else f"All {limit} provider connections are")
                + " in use. Stop another player, or pick a channel that is already playing"
            )
            error.busy = self._holders()
            error.full = True
            raise error

    def _check_source(self, player_id, channel):
        """A source carries one channel. Others may be watching what is on it now."""
        number = self._number(player_id)
        session = self.sessions.get(channel["id"])
        if session and session.source != number:
            raise PlayError(f"{channel['name']} is already on IP Source {session.source}")
        for other in self.sessions.values():
            if other.source == number and other is not session:
                self._check_lock(other)
        for held in self._holders(unavailable=True):
            if held["source"] == number and held["id"] != channel["id"] and held["players"]:
                error = PlayError(f"IP Source {number} is in use")
                error.busy = [held]
                raise error

    def _users(self, session):
        return sum(play.session is session for play in self.playing.values())

    async def _make_room(self, channel_id, keep):
        """Stop a channel everywhere, except on the player about to change."""
        self._check_lock(self.sessions.get(channel_id))
        self.server.disconnect(channel_id)  # if it is a stream some other player opened
        await asyncio.gather(*(
            self.stop(p.id) for p in list(self.playing.values())
            if p.session.channel["id"] == channel_id and p.id != keep
        ))
        # Its connection takes a moment to close.
        for _ in range(30):
            limit = self.server.limit()
            if not limit or self.server.slots.active < limit:
                return
            await asyncio.sleep(0.1)

    async def play(self, player_id, channel, instead=None):
        """Play a channel. `instead` is one to stop first, to make room."""
        name = await self._named(player_id)
        if instead and instead != channel["id"]:
            await self._make_room(instead, player_id)
        async with self._lock:
            session = self.sessions.get(channel["id"])
            old = self.playing.get(player_id)
            failed = session and session.state == "unavailable"
            if old and old.session is session and not failed:
                return
            source = None
            if NETWORK.fullmatch(player_id):
                self._check_source(player_id, channel)
                source = self._number(player_id)
            self._check_room(player_id, channel)
            self.errors.pop(player_id, None)
            if failed:  # try again, for everyone who has this channel
                await session.stop()
                session.start()
                if old and old.session is session:
                    return
            await self._leave(player_id)
            session = self._open(channel, source)
            play = self.playing[player_id] = Play(player_id, name, session)
            if NETWORK.fullmatch(player_id):
                sender = Sender(*self.target(player_id), *self.multicast[2:])
                session.senders[player_id] = sender
                play.task = asyncio.create_task(sender.run())
            elif not BROWSER.fullmatch(player_id):
                play.task = asyncio.create_task(self._drive_tv(play))

    def _open(self, channel, source=None):
        session = self.sessions.get(channel["id"])
        if not session:
            session = Session(channel, self.server, self.retries)
            session.source = source or self._free_source()
            self.sessions[channel["id"]] = session
            session.start()
        return session

    async def record(self, player_id, name, channel, writer, gone, instead=None):
        """Join a channel to record it. `gone` is called when that ends, whatever ends it."""
        if instead and instead != channel["id"]:
            await self._make_room(instead, player_id)
        async with self._lock:
            self._check_room(player_id, channel)
            session = self._open(channel)
            if session.state == "unavailable":
                await session.stop()
                session.start()
            play = self.playing[player_id] = Play(player_id, name, session)
            play.gone = gone
            session.recorders[player_id] = writer

    async def retry(self, session):
        """Try an unavailable channel again, if there is a connection for it."""
        async with self._lock:
            if session.state != "unavailable" or session not in self.sessions.values():
                return
            limit = self.server.limit()
            if not limit or self.server.slots.active < limit:
                await session.stop()
                session.start()

    async def show(self, player_id, title, path, whole, seconds):
        """Play a recording on a TV, which then looks after itself."""
        if not player_id.startswith("media_player."):
            raise PlayError("Recordings can be sent to TVs only")
        await self._named(player_id)
        async with self._lock:
            self.errors.pop(player_id, None)
            await self._leave(player_id)
        base = f"http://{await self.home.address()}:{self.port}/tv/{self.key}"
        await self.home.call(
            "play_media", player_id, media_content_id=f"{base}/{path}",
            media_content_type="video/mp4" if whole else "application/x-mpegurl",
            extra={
                "title": title, "stream_type": "BUFFERED", "current_time": seconds,
                **({} if whole else {
                    "media_info": {"hlsSegmentFormat": "ts", "hlsVideoSegmentFormat": "mpeg2_ts"},
                }),
            },
        )

    async def pause(self, player_id):
        """Pause or carry on with a recording on a TV."""
        await self._named(player_id)
        if player_id.startswith("media_player.") and player_id not in self.playing:
            await self.home.call("media_play_pause", player_id)

    async def _leave(self, player_id):
        """Take a player off its channel. The last one to leave ends the session."""
        play = self.playing.pop(player_id, None)
        if not play:
            return None
        play.session.senders.pop(player_id, None)
        play.session.recorders.pop(player_id, None)
        if play.task and play.task is not asyncio.current_task():
            play.task.cancel()
            await asyncio.gather(play.task, return_exceptions=True)
        if not self._users(play.session):
            del self.sessions[play.session.channel["id"]]
            await play.session.stop()
        if play.gone:
            play.gone()
        return play

    async def stop(self, player_id):
        self.errors.pop(player_id, None)
        async with self._lock:
            play = await self._leave(player_id)
        if play.shown if play else player_id.startswith("media_player."):
            try:
                if self._ours(await self.home.state(player_id)):
                    await self.home.call("turn_off", player_id)
            except HomeAssistantError as exc:
                log.warning("Could not stop %s: %s", player_id, exc)

    async def stop_all(self):
        await asyncio.gather(*(self.stop(player_id) for player_id in list(self.playing)))

    async def move(self, player_id, target):
        """Carry on with a player's channel on another player."""
        play = self.playing.get(player_id)
        if not play:
            raise PlayError("Nothing is playing there now")
        if target != player_id:
            await self.play(target, play.session.channel)
            await self.stop(player_id)

    async def step(self, player_id, by, instead=None):
        """The next or previous channel in the same group."""
        play = self.playing.get(player_id)
        if not play:
            raise PlayError("Nothing is playing there now")
        current = play.session.channel
        group = [c for c in self.store.lineup() if c["group_id"] == current["group_id"]]
        ids = [c["id"] for c in group]
        if current["id"] in ids:
            at = ids.index(current["id"]) + by
        else:  # hidden since: carry on from where it was
            at = sum(c["position"] < current["position"] for c in group) - (by < 0)
        if not group:
            raise PlayError("There are no other channels in this group")
        await self.play(player_id, group[at % len(group)], instead)

    async def volume(self, player_id, level=None, muted=None):
        await self._named(player_id)
        if not player_id.startswith("media_player."):
            raise PlayError("That player has no volume control here")
        if level is not None:
            await self.home.call(
                "volume_set", player_id, volume_level=min(max(float(level), 0), 1)
            )
        if muted is not None:
            await self.home.call("volume_mute", player_id, is_volume_muted=bool(muted))

    async def run(self):
        """Take away browsers whose page has gone, as they hold a connection."""
        while True:
            await asyncio.sleep(5)
            for player_id, asked in list(self.pages.items()):
                if time.monotonic() - asked > BROWSER_GONE:
                    del self.pages[player_id]
                    self.errors.pop(player_id, None)
                    async with self._lock:
                        await self._leave(player_id)

    # TVs

    def _ours(self, state):
        """Whether the TV still has this app's video, not something chosen since."""
        return self.key in str(state["attributes"].get("media_content_id"))

    def _wanted(self, session):
        if session.state == "unavailable":
            return "unavailable.png"
        # A few parts first, so that the TV does not start with a pause.
        if session.state == "playing" and session.parts() >= 3:
            return f"{session.generation}/index.m3u8"
        return None

    async def _drive_tv(self, play):
        try:
            error = await self._watch_tv(play)
        except HomeAssistantError as exc:
            error = str(exc)
        except asyncio.CancelledError:
            raise
        except Exception:
            log.exception("Playing on %s failed", play.name)
            error = "Playing failed"
        async with self._lock:
            if self.playing.get(play.id) is play:
                if error:
                    self.errors[play.id] = error
                await self._leave(play.id)

    async def _watch_tv(self, play):
        """Show the channel until the TV moves on to something else."""
        seen, misses, checked = False, 0, 0
        while True:
            await asyncio.sleep(0.5)
            wanted = self._wanted(play.session)
            if wanted and wanted != play.shown:
                if play.shown and seen and not self._ours(await self.home.state(play.id)):
                    log.info("%s is showing something else now", play.name)
                    return None
                await self._show(play, wanted)
                seen, misses, checked = False, 0, time.monotonic()
                continue
            if not play.shown or not wanted or time.monotonic() - checked < POLL:
                continue
            checked = time.monotonic()
            try:
                state = await self.home.state(play.id)
            except HomeAssistantError:
                continue  # Home Assistant may be restarting; the TV plays on
            resting = state["state"] in ("idle", "off", "standby") and not wanted.endswith(".png")
            if self._ours(state) and not resting:
                seen, misses = True, 0
                continue
            misses += 1
            lost = state["state"] in ("unavailable", "unknown")
            # Wi-Fi may drop for a moment, and a TV takes a while to open a stream.
            if misses * POLL < (60 if lost else 8 if seen else 30):
                continue
            log.info("%s is no longer showing %s", play.name, play.session.channel["name"])
            return (f"Home Assistant lost contact with {play.name}" if lost
                    else None if seen else f"{play.name} did not start playing")

    async def _show(self, play, wanted):
        picture = wanted.endswith(".png")
        name = play.session.channel["name"]
        base = f"http://{await self.home.address()}:{self.port}/tv/{self.key}"
        await self.home.call(
            "play_media", play.id,
            media_content_id=f"{base}/{wanted}",
            media_content_type="image/png" if picture else "application/x-mpegurl",
            extra={
                "title": name,
                **({} if picture else {
                    "stream_type": "LIVE",
                    "media_info": {"hlsSegmentFormat": "ts", "hlsVideoSegmentFormat": "mpeg2_ts"},
                }),
            },
        )
        play.shown = wanted
        log.info("Showing %s on %s", "Unavailable" if picture else name, play.name)

    # The files that players fetch

    def file(self, request, headers=None):
        info = request.match_info
        for session in self.sessions.values():
            if info["generation"] == str(session.generation):
                return session.file(info["name"], headers)
        raise web.HTTPNotFound(headers=headers)

    def routes(self, app):
        app.router.add_get("/tv/{key}/unavailable.png", self._tv_picture)
        app.router.add_get(
            r"/tv/{key}/{generation:\d+}/{name:index\d*\.(m3u8|ts)}", self._tv_file
        )
        app.router.add_get(
            r"/tv/{key}/recording/{id:\d+}/{name:index\.m3u8|seg\d+\.ts|video\.mp4}",
            self._tv_recording,
        )
        app.router.add_route("OPTIONS", "/tv/{key}/{rest:.+}", self._tv_options)

    def _check_key(self, request):
        # The address is a secret, as a TV cannot sign in.
        if not hmac.compare_digest(request.match_info["key"].encode(), self.key.encode()):
            raise web.HTTPForbidden

    async def _tv_options(self, request):
        self._check_key(request)
        return web.Response(headers=CORS)

    async def _tv_picture(self, request):
        self._check_key(request)
        return web.FileResponse(MEDIA / "unavailable.png", headers=CORS)

    async def _tv_recording(self, request):
        self._check_key(request)
        return self.recorder.file(request, CORS)

    async def _tv_file(self, request):
        self._check_key(request)
        return self.file(request, CORS)
