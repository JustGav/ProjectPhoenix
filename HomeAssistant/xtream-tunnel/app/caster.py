"""Plays one channel for any number of players.

One ffmpeg reads the channel, through this app's own server so that it can only
come over the VPN and counts towards the connection limit. It writes HLS for
browsers and TVs (sound converted to AAC, as many cannot play what most channels
use), and the stream unchanged for multicast when that is wanted.
"""

import asyncio
import itertools
import logging
import os
import re
import secrets
import shutil
import time
from pathlib import Path

from aiohttp import web

log = logging.getLogger("caster")

MEDIA = Path(os.environ.get("MEDIA_DIR", "/media"))
WORK = Path(os.environ.get("CAST_DIR", "/tmp/cast"))
RETRY_DELAY = float(os.environ.get("CAST_RETRY_DELAY", "3"))
STALL = 20  # seconds without video that count as a lost stream
STEADY = 30  # seconds of playing after which the retries start again from 0
PACKET = 188
FFMPEG = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin"]
TO_STDOUT = [
    "-c", "copy", "-f", "mpegts", "-pcr_period", "40",
    "-mpegts_flags", "initial_discontinuity", "pipe:1",
]
numbers = itertools.count(1)


class Session:
    def __init__(self, channel, server, retries):
        self.channel = channel
        self.server = server
        self.retries = retries
        self.token = secrets.token_hex(16)
        self.path = server.channel_path(channel["id"])
        self.fetch_error = None  # set by the server when a fetch fails
        self.state = "stopped"  # starting, playing, retrying or unavailable
        self.attempt = 0
        self.error = None
        self.generation = 0
        self.senders = {}  # player id: where its multicast goes
        self.connected = False  # whether it holds its connection just now
        self.source = 0  # which of the incoming streams this is
        self.recorders = {}  # player id: what records it
        self._task = None

    def status(self):
        return {
            "state": self.state, "error": self.error,
            "attempt": self.attempt, "retries": self.retries,
        }

    @property
    def folder(self):
        # A new one for every connection, so a player never mixes two streams.
        return WORK / str(self.generation)

    def parts(self):
        """How many parts of the stream are ready to play."""
        try:
            return (self.folder / "index.m3u8").read_text().count("#EXTINF")
        except OSError:
            return 0

    def file(self, name, headers=None):
        path = self.folder / name
        if not path.is_file():
            raise web.HTTPNotFound(headers=headers)
        kind = "video/mp2t" if path.suffix == ".ts" else "application/vnd.apple.mpegurl"
        return web.FileResponse(path, headers={
            "Content-Type": kind, "Cache-Control": "no-store", **(headers or {}),
        })

    def start(self):
        self.state, self.attempt, self.error = "starting", 0, None
        self.server.sessions[self.token] = self
        log.info("Playing %s", self.channel["name"])
        self._task = asyncio.create_task(self._run())

    async def stop(self):
        self.server.sessions.pop(self.token, None)
        if self._task:
            self._task.cancel()
            await asyncio.gather(self._task, return_exceptions=True)
            log.info("Stopped playing %s", self.channel["name"])
        self._task = None
        self.state = "stopped"
        shutil.rmtree(self.folder, ignore_errors=True)

    async def _run(self):
        try:
            while True:
                started = time.monotonic()
                self.error = await self._play()
                if self.state == "playing" and time.monotonic() - started > STEADY:
                    self.attempt = 0
                if self.attempt >= self.retries:
                    break
                self.attempt += 1
                self.state = "retrying"
                log.warning(
                    "%s. Retry %d of %d", self.error, self.attempt, self.retries
                )
                await asyncio.sleep(RETRY_DELAY)
            self.state = "unavailable"
            log.error("%s is unavailable: %s", self.channel["name"], self.error)
            while True:  # until someone stops it, retries or picks another channel
                if self.senders:
                    await self._pipe([
                        *FFMPEG, "-re", "-stream_loop", "-1",
                        "-i", str(MEDIA / "unavailable.ts"), "-map", "0", *TO_STDOUT,
                    ], slate=True)
                await asyncio.sleep(1)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            log.exception("Playing failed")
            self.state, self.error = "unavailable", f"Playing failed ({type(exc).__name__})"

    async def _play(self):
        """Play until the stream ends. Returns why it did."""
        shutil.rmtree(self.folder, ignore_errors=True)
        self.generation = next(numbers)
        self.folder.mkdir(parents=True)
        self.fetch_error = None

        def playing():
            self.state, self.error = "playing", None

        last = await self._pipe([
            *FFMPEG, "-fflags", "+genpts+discardcorrupt", "-rw_timeout", "20000000",
            "-i", f"http://127.0.0.1:8780/cast/{self.token}",
            "-map", "0:v:0?", "-map", "0:a?", *TO_STDOUT,
            "-map", "0:v:0?", "-map", "0:a:0?", "-c:v", "copy",
            "-c:a", "aac", "-ac", "2", "-b:a", "160k",
            "-f", "hls", "-hls_time", "2", "-hls_list_size", "10",
            "-hls_flags", "delete_segments+temp_file",
            str(self.folder / "index.m3u8"),
        ], playing)
        if last:
            log.info("ffmpeg: %s", re.sub(r"https?://\S+", "(address)", last))
        return self.fetch_error or "The channel stopped sending video"

    async def _pipe(self, command, on_data=None, slate=False):
        """Pass a command's output on. Returns its last message."""
        proc = await asyncio.create_subprocess_exec(
            *command, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        )
        messages = asyncio.create_task(self._last_line(proc.stderr))
        rest = b""
        try:
            while self.senders or not slate:
                try:
                    data = await asyncio.wait_for(proc.stdout.read(1 << 16), STALL)
                except TimeoutError:
                    break
                if not data:
                    break
                if on_data:
                    on_data()
                    on_data = None
                # Whole packets only, as multicast may join or leave at any time.
                data = rest + data
                end = len(data) - len(data) % PACKET
                rest = data[end:]
                for sender in list(self.senders.values()):
                    await sender.feed(data[:end])
                if not slate:
                    for recorder in list(self.recorders.values()):
                        await recorder.feed(data[:end])
        finally:
            if proc.returncode is None:
                try:
                    proc.kill()
                except ProcessLookupError:
                    pass
            # Shielded, so that being stopped never leaves an ffmpeg behind.
            await asyncio.shield(proc.wait())
        return await messages

    @staticmethod
    async def _last_line(stream):
        last = ""
        while chunk := await stream.read(4096):
            last = (last + chunk.decode(errors="replace"))[-2000:]
        lines = last.strip().splitlines()
        return lines[-1] if lines else ""
