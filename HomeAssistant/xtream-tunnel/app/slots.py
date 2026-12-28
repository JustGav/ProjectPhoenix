"""Limits how many streams use the provider at the same time."""

import asyncio
import time
from contextlib import asynccontextmanager


OWN = "127.0.0.1"  # this app's own ffmpegs


class Full(Exception):
    """Every connection is in use."""


class Slots:
    """
    An ordinary stream is one long connection. HLS is many short ones, so a
    device playing HLS keeps its place until it has been quiet for a while.
    """

    def __init__(self, limit, wait=5, quiet=20):
        self.limit = limit  # called each time; 0 means no limit
        self.wait = wait
        self.quiet = quiet
        self.reserved = lambda: 0  # places kept for recordings that are reconnecting
        self.direct = 0
        self.hls = {}  # device: [requests running, time of the last one]

    @property
    def active(self):
        now = time.monotonic()
        for device, (running, last) in list(self.hls.items()):
            if not running and now - last > self.quiet:
                del self.hls[device]
        return self.direct + len(self.hls)

    async def _room(self, device, hls):
        # A device changing channel may ask for the new one before the old one
        # has finished closing, so wait a little before refusing.
        deadline = time.monotonic() + self.wait
        while True:
            active = self.active
            if hls and device in self.hls:
                return
            if not hls and device in self.hls and not self.hls[device][0]:
                del self.hls[device]  # it has moved on from HLS
                active -= 1
            if device != OWN:
                active += self.reserved()
            limit = self.limit()
            if not limit or active < limit:
                return
            if time.monotonic() >= deadline:
                raise Full
            await asyncio.sleep(0.1)

    @asynccontextmanager
    async def hold(self, device, hls=False):
        await self._room(device, hls)
        if not hls:
            self.direct += 1
            try:
                yield
            finally:
                self.direct -= 1
            return
        entry = self.hls.setdefault(device, [0, 0])
        entry[0] += 1
        try:
            yield
        finally:
            entry[0] -= 1
            entry[1] = time.monotonic()
