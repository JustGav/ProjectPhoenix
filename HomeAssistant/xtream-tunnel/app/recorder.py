"""Records channels to disk, now or when a programme comes on.

A recording joins a channel the way a player does, so it shares the connection of
anyone watching that channel. While it runs it is a growing HLS stream, which can be
watched from the start. Afterwards it becomes one MP4 file.

A pass records every episode of a programme on one channel, once each. Passes are
matched with the listings each time those are refreshed.
"""

import asyncio
import json
import logging
import os
import re
import shutil
import time
from pathlib import Path

from aiohttp import web

import guide_index
from homeassistant import HomeAssistantError
from players import PlayError

log = logging.getLogger("recorder")

ROOT = Path(os.environ.get("RECORDINGS_DIR", "/ha_media/TV recordings"))
SPARE = 5 << 30  # always left free, as Home Assistant needs some
USUAL_RATE = 5_000_000 / 8  # bytes per second, until there are recordings to go by
AROUND = 60  # minutes either side of a pass's usual time
MOVED = 3 * 3600  # how far a programme may shift and still be the same showing
KEEP_FAILED = 7 * 86400
REMEMBER = 90 * 86400  # how long a deleted episode is not recorded again
OFTEN = 3  # an episode is not on more often than this in one guide
TRY_AGAIN = 5
WAITING = ("upcoming", "recording")
FFMPEG = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin"]


def is_new(title):
    return bool(re.match(r"\s*(brand )?new:", title, re.I))


def plain(title):
    """A title without what guides add to it, for comparing."""
    title = re.sub(r"^\s*(brand new|new|live)\s*:\s*", "", title, flags=re.I)
    title = re.sub(r"\s*\((19|20)\d\d\)\s*$", "", title)
    return " ".join(re.findall(r"\w+", title.casefold().replace("'", "")))


def episode(title, subtitle, about):
    """What tells one episode from another, as guides seldom number them."""
    text = re.sub(r"\[[^\]]*\]", " ", f"{subtitle} {about}")  # such as [S] [HD]
    text = " ".join(re.findall(r"\w+", text.casefold()))
    return f"{plain(title)}|{text}" if text else None


def general(shows):
    """Descriptions of a programme as a whole, which say nothing about the episode.

    They are on more often than an episode would be, or twice in a row.
    """
    times, found = {}, set()
    for start, stop, title, subtitle, about in shows:
        key = episode(title, subtitle, about)
        if key:
            times.setdefault(key, {})[start] = stop
            name, text = key.split("|")
            if text.startswith(f"{name} is a"):
                found.add(key)
    for key, when in times.items():
        if len(when) > OFTEN or any(stop in when for stop in when.values()):
            found.add(key)
    return found


def minute_of_day(moment):
    local = time.localtime(moment)
    return local.tm_hour * 60 + local.tm_min


def playlist_seconds(folder):
    try:
        text = (folder / "index.m3u8").read_text()
    except OSError:
        return 0
    return sum(float(n) for n in re.findall(r"#EXTINF:([\d.]+)", text))


class Writer:
    """Turns the stream of a session into files."""

    def __init__(self, folder):
        self.folder = folder
        self.error = None
        self.closed = False
        self._proc = None
        self._messages = None
        self._next_try = 0

    async def _start(self):
        # Carries on with the same playlist after a restart.
        self._proc = await asyncio.create_subprocess_exec(
            *FFMPEG, "-fflags", "+genpts+discardcorrupt", "-f", "mpegts", "-i", "pipe:0",
            "-map", "0:v:0?", "-map", "0:a:0?", "-c:v", "copy",
            "-c:a", "aac", "-ac", "2", "-b:a", "160k",
            "-f", "hls", "-hls_time", "6", "-hls_list_size", "0",
            "-hls_playlist_type", "event", "-hls_flags", "append_list+temp_file",
            "-hls_segment_filename", str(self.folder / "seg%05d.ts"),
            str(self.folder / "index.m3u8"),
            stdin=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        self._messages = asyncio.create_task(self._proc.stderr.read())

    async def feed(self, data):
        if self.closed or (not self._proc and time.monotonic() < self._next_try):
            return
        try:
            if not self._proc:
                await self._start()
            self._proc.stdin.write(data)
            await asyncio.wait_for(self._proc.stdin.drain(), 10)
            self.error = None
        except (OSError, TimeoutError):
            if self.closed:
                return
            self.error = "The recording could not be written"
            self._next_try = time.monotonic() + 3
            await self._end(1)

    async def close(self):
        self.closed = True
        await self._end(8)

    async def _end(self, patience):
        proc, self._proc = self._proc, None
        if not proc:
            return
        proc.stdin.close()
        try:
            await asyncio.wait_for(proc.wait(), patience)
        except TimeoutError:
            proc.kill()
            await proc.wait()
        last = (await self._messages).decode(errors="replace").strip().splitlines()[-1:]
        if last:
            log.info("ffmpeg: %s", last[0])


class Recorder:
    def __init__(self, options, store, provider, server, players):
        self.early = options.get("record_early", 1) * 60
        self.late = options.get("record_late", 2) * 60
        self.store = store
        self.db = store.db
        self.provider = provider
        self.server = server
        self.players = players
        self.active = {}  # recording id: Writer
        self.closing = False
        self._lock = asyncio.Lock()
        self._matching = asyncio.Lock()
        self._one = asyncio.Lock()  # one file is finished at a time
        self._jobs = set()
        self._last_try = {}
        self._lost = {}  # recording id: when its channel became unavailable
        self._told = set()
        self._full = False

    # Storage

    def _rows(self, sql="", values=()):
        return [dict(r) for r in self.db.execute(f"SELECT * FROM recordings {sql}", values)]

    def get(self, rec_id):
        found = self._rows("WHERE id=?", (rec_id,))
        if not found:
            raise PlayError("That recording is no longer there")
        return found[0]

    def _set(self, rec_id, **values):
        names = ", ".join(f"{name}=?" for name in values)
        with self.db:
            self.db.execute(
                f"UPDATE recordings SET {names} WHERE id=?", (*values.values(), rec_id)
            )

    def _remove(self, rec_id):
        with self.db:
            self.db.execute("DELETE FROM recordings WHERE id=?", (rec_id,))

    def _add(self, channel, show, rule=None):
        """Put a showing on the list, unless it is there already."""
        start, stop, title, subtitle, about = show
        known = self._rows(
            "WHERE channel=? AND start=? AND state IN ('upcoming','recording','skipped')",
            (channel["id"], start),
        )
        if known:
            return known[0]["id"]
        with self.db:
            return self.db.execute(
                "INSERT INTO recordings (channel, channel_name, title, subtitle, about,"
                " start, stop, state, rule) VALUES (?,?,?,?,?,?,?,'upcoming',?)",
                (channel["id"], channel["name"], title, subtitle, about, start, stop, rule),
            ).lastrowid

    def rules(self):
        return [dict(r) for r in self.db.execute("SELECT * FROM rules ORDER BY title")]

    # Listings

    def _channel(self, channel_id):
        channel = self.store.channels.get(channel_id)
        return channel if channel and channel["present"] else None

    async def _showings(self, channel_ids, after):
        """Listings by channel id, for the channels that have any."""
        guide = {}
        for cid in channel_ids:
            channel = self._channel(cid)
            if channel and (gid := self.store.guide_id(channel).lower()):
                guide[cid] = gid
        if not guide or not self.provider.listings.exists():
            return {}
        found = await asyncio.to_thread(
            guide_index.listings, self.provider.listings, set(guide.values()),
            after, after + 30 * 86400,
        )
        return {cid: found[gid] for cid, gid in guide.items() if found[gid]}

    @staticmethod
    def _wanted(rule, show):
        if plain(show[2]) != plain(rule["title"]) or (rule["only_new"] and not is_new(show[2])):
            return False
        if rule["around"] is None:
            return True
        apart = abs(minute_of_day(show[0]) - rule["around"])
        return min(apart, 1440 - apart) <= AROUND

    async def match(self):
        """Bring the list up to date with the listings."""
        try:
            async with self._matching:
                await self._match()
        except Exception:
            log.exception("Matching recordings with the guide failed")

    async def _match(self):
        now = time.time()
        rules = self.rules()
        waiting = self._rows("WHERE state IN ('upcoming','recording')")
        shows = await self._showings(
            {r["channel"] for r in rules} | {r["channel"] for r in waiting}, int(now) - 6 * 3600
        )
        for rec in waiting:
            listed = shows.get(rec["channel"])
            if not listed or rec["rule"] and rec["start"] > now:
                continue  # passes are dealt with below
            same = [s for s in listed if plain(s[2]) == plain(rec["title"])]
            exact = next((s for s in same if s[0] == rec["start"]), None)
            if exact:
                self._set(rec["id"], stop=exact[1], subtitle=exact[3], about=exact[4])
            elif rec["state"] == "upcoming" and rec["start"] > now:
                taken = {r["start"] for r in waiting if r["channel"] == rec["channel"]}
                near = [
                    s for s in same
                    if abs(s[0] - rec["start"]) <= MOVED and s[0] > now and s[0] not in taken
                ]
                if near:
                    new = min(near, key=lambda s: abs(s[0] - rec["start"]))
                    log.info("%s has moved in the guide", rec["title"])
                    self._set(
                        rec["id"], start=new[0], stop=new[1], subtitle=new[3], about=new[4]
                    )
        added = 0
        vague = set(self.store.get("general_descriptions", []))
        names = {plain(r["title"]) for r in rules}
        for listed in shows.values():
            vague |= general([s for s in listed if plain(s[2]) in names])
        if len(vague) != len(self.store.get("general_descriptions", [])):
            self.store.set("general_descriptions", sorted(vague))
        # Episodes that need no recording: those there are, and those that were deleted
        # or turned down. One that is not complete may be recorded again.
        have = {
            episode(r["title"], r["subtitle"], r["about"]) for r in self._rows(
                "WHERE state IN ('recording','skipped','deleted')"
                " OR (state='done' AND note IS NULL)"
                " OR (state='upcoming' AND (rule IS NULL OR start<=?))", (now,),
            )
        } - vague
        for rule in rules:
            listed = shows.get(rule["channel"])
            if not listed:
                continue  # no listings at the moment; keep what is planned
            wanted = {}
            for show in listed:
                if show[0] <= now or show[0] in wanted or not self._wanted(rule, show):
                    continue
                key = episode(*show[2:])
                if key and key not in vague:
                    if key in have:
                        continue
                    have.add(key)
                wanted[show[0]] = show
            end = max(s[0] for s in listed)
            for rec in self._rows("WHERE rule=? AND state='upcoming' AND start>?", (rule["id"], now)):
                if rec["start"] in wanted:
                    show = wanted[rec["start"]]
                    self._set(rec["id"], stop=show[1], subtitle=show[3], about=show[4])
                elif rec["start"] <= end:
                    self._remove(rec["id"])
            before = self.db.total_changes
            for show in wanted.values():
                self._add(self._channel(rule["channel"]), show, rule["id"])
            added += self.db.total_changes - before
        with self.db:
            self.db.execute(
                "DELETE FROM recordings WHERE (state IN ('skipped','deleted') AND stop<?)"
                " OR (state='failed' AND stop<?)", (now - REMEMBER, now - KEEP_FAILED),
            )
        if added:
            log.info("Added %d showings to the recording list", added)

    # What the pages ask for

    async def record(self, channel_id, start=None, minutes=None, repeat=None, instead=None):
        """Record a programme: the one on now, or the one that starts at `start`."""
        channel = self._channel(channel_id)
        if not channel:
            raise PlayError("That channel is no longer in the list")
        now = int(time.time())
        listed = (await self._showings([channel_id], (start or now) - 1)).get(channel_id, [])
        if start:
            show = next((s for s in listed if s[0] == start), None)
            if not show:
                raise PlayError("That programme is no longer in the guide")
            if show[1] <= now:
                raise PlayError("That programme has finished")
        else:
            show = next((s for s in reversed(listed) if s[0] <= now < s[1]), None)
            if not show:
                if not minutes:
                    raise PlayError("The guide does not say what is on. Choose how long to record")
                show = [now, now + minutes * 60, channel["name"], "", ""]
                repeat = None
        before = self.db.total_changes
        rec_id = self._add(channel, show)
        fresh = self.db.total_changes != before
        if self.get(rec_id)["state"] == "skipped":
            self._set(rec_id, state="upcoming")
        if show[0] <= now and rec_id not in self.active:
            try:
                await self._begin(rec_id, instead)
            except Exception:
                if fresh:
                    self._remove(rec_id)
                raise
        if repeat is not None:
            rule = self._add_rule(channel, show, repeat)
            if self._wanted(next(r for r in self.rules() if r["id"] == rule), show):
                self._set(rec_id, rule=rule)
            await self.match()
        return rec_id

    def _add_rule(self, channel, show, repeat):
        values = self._rule_values(repeat, show[0])
        known = next(
            (r for r in self.rules()
             if r["channel"] == channel["id"] and plain(r["title"]) == plain(show[2])), None,
        )
        if known:
            self._set_rule(known["id"], values)
            return known["id"]
        title = re.sub(r"^\s*(brand new|new|live)\s*:\s*", "", show[2], flags=re.I)
        with self.db:
            return self.db.execute(
                "INSERT INTO rules (channel, channel_name, title, around, only_new, keep, usual)"
                " VALUES (?,?,?,?,?,?,?)",
                (channel["id"], channel["name"], title, *values, minute_of_day(show[0])),
            ).lastrowid

    @staticmethod
    def _rule_values(repeat, start=None, usual=None):
        usual = minute_of_day(start) if start else usual
        keep = int(repeat.get("keep") or 0)
        return (
            usual if repeat.get("same_time") is True else None,
            int(repeat.get("only_new") is True), min(max(keep, 0), 100),
        )

    def _set_rule(self, rule_id, values):
        with self.db:
            self.db.execute(
                "UPDATE rules SET around=?, only_new=?, keep=? WHERE id=?", (*values, rule_id)
            )

    async def change_rule(self, rule_id, repeat):
        rule = next((r for r in self.rules() if r["id"] == rule_id), None)
        if not rule:
            raise PlayError("That pass is no longer there")
        self._set_rule(rule_id, self._rule_values(repeat, usual=rule["usual"]))
        await self.match()

    async def delete_rule(self, rule_id):
        """Stop looking for a programme. What has been recorded stays."""
        async with self._matching:  # so that a match under way does not add more
            with self.db:
                self.db.execute(
                    "DELETE FROM recordings WHERE rule=? AND state IN ('upcoming','skipped')"
                    " AND start>?", (rule_id, time.time()),
                )
                self.db.execute("UPDATE recordings SET rule=NULL WHERE rule=?", (rule_id,))
                self.db.execute("DELETE FROM rules WHERE id=?", (rule_id,))

    async def start_now(self, rec_id, instead=None):
        """For one that is waiting for a connection."""
        rec = self.get(rec_id)
        if rec["state"] == "upcoming" and rec["start"] - self.early <= time.time() < rec["stop"]:
            await self._begin(rec_id, instead)

    async def cancel(self, rec_id):
        """Take a showing off the list. Its pass, if any, carries on with the others."""
        rec = self.get(rec_id)
        if rec["state"] == "upcoming":
            await self._quiet(rec_id)
            if rec["rule"]:
                self._set(rec_id, state="skipped")
            else:
                self._remove(rec_id)
        elif rec["state"] == "failed":
            self._remove(rec_id)

    async def stop(self, rec_id):
        await self.players.stop(f"recording-{rec_id}")

    async def delete(self, rec_id):
        rec = self.get(rec_id)
        if rec_id in self.active:
            await self.stop(rec_id)
        if rec["state"] == "done" and not rec["note"]:
            self._set(rec_id, state="deleted", file=None)  # so a pass does not repeat it
        else:
            self._remove(rec_id)
        await asyncio.to_thread(self._erase, rec)

    @staticmethod
    def _erase(rec):
        shutil.rmtree(ROOT / f".{rec['id']}", ignore_errors=True)
        if rec["file"] and rec["file"].endswith(".mp4"):
            (ROOT / rec["file"]).unlink(missing_ok=True)

    def watched(self, rec_id, seconds):
        self._set(rec_id, watched=max(int(seconds), 0))

    def current(self):
        """What is being recorded, for the player cards."""
        return [
            {k: r[k] for k in ("id", "channel", "title", "stop")}
            for r in self._rows("WHERE state='recording'") if r["id"] in self.active
        ]

    def planned(self, channel_ids):
        """Start times on the list, by channel, for marking them in the guide."""
        found = {}
        for r in self._rows("WHERE state IN ('upcoming','recording')"):
            if r["channel"] in channel_ids:
                found.setdefault(r["channel"], []).append([r["start"], r["id"], r["state"]])
        return found

    async def list(self):
        rows = self._rows("WHERE state NOT IN ('skipped','deleted') ORDER BY start")
        self._find_clashes(rows)

        def look():
            for r in rows:
                if r["state"] == "recording":
                    r["seconds"] = playlist_seconds(ROOT / f".{r['id']}")
                r["missing"] = r["state"] == "done" and not (ROOT / (r["file"] or "?")).exists()
            return self._free()

        free = await asyncio.to_thread(look)
        size = sum(r["size"] or 0 for r in rows)
        seconds = sum(r["seconds"] or 0 for r in rows if r["size"])
        rate = size / seconds if size and seconds > 600 else USUAL_RATE
        return {
            "now": time.time(), "limit": self.server.limit(), "rules": self.rules(),
            "hours_left": int(max(free - SPARE, 0) / rate / 3600),
            "recordings": [
                {**r, "file": self._name(r), "waiting": r["id"] in self._told} for r in rows
            ],
        }

    @staticmethod
    def _name(rec):
        if rec["state"] == "recording":
            return "index.m3u8"
        if rec["state"] != "done" or not rec["file"]:
            return None
        return "video.mp4" if rec["file"].endswith(".mp4") else "index.m3u8"

    def _find_clashes(self, rows):
        """Mark what will not fit in the number of connections there are."""
        limit, fits = self.server.limit(), []
        for r in rows:
            r["clash"] = None
            if r["state"] not in WAITING:
                continue
            others = {}
            for o in fits:
                if o["stop"] > r["start"] and o["channel"] != r["channel"]:
                    others[o["channel"]] = o["title"]
            if limit and len(others) >= limit and r["state"] == "upcoming":
                r["clash"] = list(others.values())
            else:
                fits.append(r)

    # Doing it

    @staticmethod
    def _free():
        folder = ROOT
        while not folder.exists():
            folder = folder.parent
        return shutil.disk_usage(folder).free

    async def _begin(self, rec_id, instead=None):
        async with self._lock:
            rec = self.get(rec_id)
            if rec_id in self.active or rec["state"] not in WAITING:
                return
            channel = self._channel(rec["channel"])
            if not channel:
                raise PlayError("That channel is no longer in the list")
            if await asyncio.to_thread(self._free) < SPARE:
                raise PlayError("Home Assistant is nearly out of space")
            folder = ROOT / f".{rec_id}"
            try:
                folder.mkdir(parents=True, exist_ok=True)
            except OSError:
                raise PlayError("The recordings folder cannot be written to") from None
            writer = Writer(folder)
            try:
                await self.players.record(
                    f"recording-{rec_id}", rec["title"], channel, writer,
                    lambda: self._ended(rec_id, writer), instead,
                )
            except PlayError:
                if not any(folder.iterdir()):  # nothing from before a restart
                    folder.rmdir()
                raise
            self.active[rec_id] = writer
            self._set(rec_id, state="recording", note=None, began=rec["began"] or int(time.time()))
            log.info("Recording %s on %s", rec["title"], channel["name"])
        await self._quiet(rec_id)

    def _job(self, work):
        task = asyncio.create_task(work)
        self._jobs.add(task)
        task.add_done_callback(self._jobs.discard)
        return task

    def _ended(self, rec_id, writer):
        """Called when a recording leaves its channel, whoever ended it."""
        self.active.pop(rec_id, None)
        self._lost.pop(rec_id, None)
        if not self.closing:
            self._set(rec_id, state="done", file=f".{rec_id}/index.m3u8")
        self._job(self._close(rec_id, writer))

    async def _close(self, rec_id, writer=None):
        if writer:
            await writer.close()
        if self.closing:
            return  # carries on when the app is back
        found = self._rows("WHERE id=? AND state != 'deleted'", (rec_id,))
        if not found:  # deleted meanwhile
            await asyncio.to_thread(shutil.rmtree, ROOT / f".{rec_id}", True)
            return
        rec, folder = found[0], ROOT / f".{rec_id}"
        seconds = playlist_seconds(folder)
        if not seconds:
            self._set(rec_id, state="failed", file=None, note="The channel sent no video")
            await asyncio.to_thread(shutil.rmtree, folder, True)
            await self._tell(rec, "was not recorded, as the channel sent no video.")
            await self.match()  # there may be a repeat
            return
        size = sum(f.stat().st_size for f in folder.iterdir())
        note = rec["note"]
        if not note and time.time() < rec["stop"] - 30:
            note = "Stopped early"
        elif not note and rec["began"] and rec["began"] > rec["start"] + 120:
            note = "Started late"
        self._set(rec_id, seconds=int(seconds), size=size, note=note)
        log.info("Recorded %s, %d minutes", rec["title"], seconds / 60)
        await self._keep_some(rec["rule"])
        if note and rec["rule"]:
            await self.match()  # there may be a repeat
        await self._make_file(rec_id)

    async def _keep_some(self, rule_id):
        """A pass may keep only the latest few."""
        rule = next((r for r in self.rules() if r["id"] == rule_id), None)
        if rule and rule["keep"]:
            done = self._rows("WHERE rule=? AND state='done' ORDER BY start DESC", (rule_id,))
            for old in done[rule["keep"]:]:
                log.info("Deleting the oldest %s, to keep %d", old["title"], rule["keep"])
                await self.delete(old["id"])

    async def _run_tool(self, *command):
        proc = await asyncio.create_subprocess_exec(
            "nice", "-n", "10", *command, stdin=asyncio.subprocess.DEVNULL,
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        try:
            out, err = await proc.communicate()
        finally:
            if proc.returncode is None:
                proc.kill()
                await asyncio.shield(proc.wait())
        if proc.returncode:
            raise ValueError((err.decode(errors="replace").strip().splitlines() or ["failed"])[-1])
        return out

    async def _make_file(self, rec_id):
        """Turn the finished stream into one file that plays anywhere."""
        async with self._one:
            found = self._rows("WHERE id=? AND state='done'", (rec_id,))
            if not found or found[0]["file"].endswith(".mp4"):
                return
            rec, folder = found[0], ROOT / f".{rec_id}"
            playlist, partial = folder / "index.m3u8", folder / "whole.mp4"
            try:
                text = playlist.read_text()
                if "#EXT-X-ENDLIST" not in text:  # it was cut off
                    playlist.write_text(text + "#EXT-X-ENDLIST\n")
                if await asyncio.to_thread(self._free) < SPARE + (rec["size"] or 0):
                    raise ValueError("not enough space")

                async def probe(path):
                    return json.loads(await self._run_tool(
                        "ffprobe", "-v", "error", "-of", "json",
                        "-show_entries", "stream=codec_name:format=duration", str(path),
                    ))

                codecs = [s.get("codec_name") for s in (await probe(playlist))["streams"]]
                await self._run_tool(
                    *FFMPEG, "-y", "-i", str(playlist), "-map", "0:v?", "-map", "0:a?",
                    "-c", "copy", *(["-tag:v", "hvc1"] if "hevc" in codecs else []),
                    "-movflags", "+faststart", str(partial),
                )
                length = float((await probe(partial))["format"]["duration"])
                if length < playlist_seconds(folder) * 0.95 - 5:
                    raise ValueError("part of it was missing")
            except (ValueError, KeyError, OSError) as exc:
                partial.unlink(missing_ok=True)
                log.warning("%s stays as a stream: %s", rec["title"], exc)
                return
            when = time.strftime("%Y-%m-%d %H.%M", time.localtime(rec["start"]))
            title = re.sub(r'[\\/:*?"<>|\x00-\x1f]+', " ", rec["title"]).strip(" .")[:80]
            name = f"{title or 'Recording'} {when} ({rec_id}).mp4"
            if not self._rows("WHERE id=? AND state='done'", (rec_id,)):
                return  # deleted meanwhile, with its folder
            size = partial.stat().st_size
            partial.rename(ROOT / name)
            self._set(rec_id, file=name, size=size, seconds=int(length))
            await asyncio.to_thread(shutil.rmtree, folder, True)
            log.info("Saved %s", name)

    async def _tell(self, rec, text):
        """A notification in Home Assistant."""
        try:
            await self.players.home.notify(
                f"xtream_recording_{rec['id']}", "TV recording",
                f"{rec['title']} on {rec['channel_name']} {text}",
            )
        except HomeAssistantError:
            pass

    async def _quiet(self, rec_id):
        """It is no longer waiting, so take the notification away."""
        self._last_try.pop(rec_id, None)
        if rec_id in self._told:
            self._told.discard(rec_id)
            try:
                await self.players.home.unnotify(f"xtream_recording_{rec_id}")
            except HomeAssistantError:
                pass

    async def run(self):
        for rec in self._rows("WHERE state='done' AND file LIKE '%.m3u8'"):
            self._job(self._make_file(rec["id"]))
        while True:
            try:
                await self._tick()
            except Exception:
                log.exception("Recording failed")
            await asyncio.sleep(1)

    async def _tick(self):
        if self.closing:
            return
        now = time.time()
        for rec in self._rows("WHERE state='recording'"):
            if rec["id"] in self.active:
                if now >= rec["stop"] + self.late:
                    await self.stop(rec["id"])
                else:
                    await self._look_after(rec, now)
            elif now >= rec["stop"]:  # the app was off when it ended
                self._set(rec["id"], state="done", file=f".{rec['id']}/index.m3u8")
                self._job(self._close(rec["id"]))
        due = self._rows(
            "WHERE state IN ('upcoming','recording') AND start<=? ORDER BY start, id",
            (now + self.early,),
        )
        for rec in due:
            if rec["id"] in self.active:
                continue
            if now >= rec["stop"]:
                if rec["state"] == "upcoming":
                    await self._quiet(rec["id"])
                    note = rec["note"] or "The app was not running"
                    self._set(rec["id"], state="failed", note=note)
                    await self._tell(rec, f"was not recorded. {note}.")
                    self._job(self.match())  # there may be a repeat
            elif now - self._last_try.get(rec["id"], 0) >= TRY_AGAIN:
                self._last_try[rec["id"]] = now
                await self._try(rec, now)

    async def _try(self, rec, now):
        try:
            await self._begin(rec["id"])
        except PlayError as exc:
            if now < rec["start"]:
                return  # it was only going to start early
            over = next((
                r for r in self._rows("WHERE state='recording'")
                if r["id"] in self.active and r["stop"] <= now
            ), None)
            if exc.full and over:  # one that is only running late gives way
                self._last_try.pop(rec["id"], None)
                await self.stop(over["id"])
                return
            note = "Every connection was in use" if exc.full else str(exc)
            self._set(rec["id"], note=note)
            if rec["id"] not in self._told:
                self._told.add(rec["id"])
                log.warning("%s cannot be recorded yet: %s", rec["title"], exc)
                await self._tell(rec, (
                    "should be recording, but every connection is in use. It starts as soon"
                    " as one is free." if exc.full else f"cannot be recorded. {exc}."
                ))

    async def _look_after(self, rec, now):
        """A recording never gives up on a channel before the programme ends."""
        play = self.players.playing.get(f"recording-{rec['id']}")
        if play and play.session.state == "unavailable":
            if now - self._lost.setdefault(rec["id"], now) > 15:
                self._lost.pop(rec["id"])
                await self.players.retry(play.session)
        else:
            self._lost.pop(rec["id"], None)
        if int(now) % 30 == 0 and await asyncio.to_thread(self._free) < SPARE:
            self._set(rec["id"], note="Stopped, as Home Assistant is nearly out of space")
            await self.stop(rec["id"])
            await self._tell(rec, "stopped recording, as Home Assistant is nearly out of space.")

    async def close(self):
        """The app is stopping. Recordings carry on when it is back."""
        self.closing = True
        for task in self._jobs:  # joining files starts again later
            task.cancel()
        await self.players.stop_all()
        # What is still being written needs a moment.
        await asyncio.gather(*self._jobs, return_exceptions=True)

    # Watching

    async def show(self, rec_id, player_id, seconds=0):
        """Play a recording on a TV."""
        rec = self.get(rec_id)
        name = self._name(rec)
        if not name:
            raise PlayError("There is nothing to play yet")
        await self.players.show(
            player_id, rec["title"], f"recording/{rec_id}/{name}", name.endswith(".mp4"), seconds
        )

    def file(self, request, headers=None):
        info = request.match_info
        rec = next(iter(self._rows("WHERE id=?", (int(info["id"]),))), None)
        if not rec:
            raise web.HTTPNotFound(headers=headers)
        name = info["name"]
        path = ROOT / f".{rec['id']}" / name
        if name == "video.mp4":
            path = ROOT / (rec["file"] if (rec["file"] or "").endswith(".mp4") else "?")
        if not path.is_file():
            raise web.HTTPNotFound(headers=headers)
        kind = {".mp4": "video/mp4", ".ts": "video/mp2t"}.get(
            path.suffix, "application/vnd.apple.mpegurl"
        )
        return web.FileResponse(path, headers={
            "Content-Type": kind, "Cache-Control": "no-store", **(headers or {}),
        })
