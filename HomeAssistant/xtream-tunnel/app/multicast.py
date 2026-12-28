"""Buffers an MPEG-TS stream and sends it out at an even pace.

Providers deliver in bursts, which a multicast receiver cannot ask to slow
down. So packets wait here, and leave at the pace set by the clock (PCR) that
the stream itself carries. The buffer covers gaps shorter than its length.
"""

import asyncio
import json
import os
import struct
import time
from collections import deque

RELAY = os.environ.get("MULTICAST_RELAY", "172.30.32.1:8781")
PACKET = 188
PER_DATAGRAM = 7  # as many as fit an Ethernet frame
CLOCK = 90000
CLOCK_WRAP = 1 << 33


def pcr(packet):
    """The clock value a packet carries, if any, in 90 kHz ticks."""
    if packet[3] & 0x20 and packet[4] >= 7 and packet[5] & 0x10:
        return int.from_bytes(packet[6:10], "big") << 1 | packet[10] >> 7
    return None


class Pacer:
    """Gives every datagram the moment, in seconds of stream, when it is due."""

    def __init__(self):
        self.queue = deque()  # (seconds, datagram)
        self.position = 0.0
        self._clock = None
        self._rest = b""
        self._section = []
        self._parts = []
        self._due = 0.0

    @property
    def span(self):
        return self.queue[-1][0] - self.queue[0][0] if self.queue else 0.0

    def feed(self, data):
        data = self._rest + data
        end = len(data) - len(data) % PACKET
        self._rest = data[end:]
        for at in range(0, end, PACKET):
            packet = data[at:at + PACKET]
            clock = pcr(packet)
            if clock is not None:
                self._spread(clock)
            self._section.append(packet)

    def _spread(self, clock):
        """Share the time since the last clock value among the packets between."""
        step = 0.0
        if self._clock is not None:
            step = ((clock - self._clock) % CLOCK_WRAP) / CLOCK
            if step > 1:  # a new stream or a jump, not time passing
                step = 0.0
        self._clock = clock
        count = len(self._section)
        for number, packet in enumerate(self._section):
            if not self._parts:
                self._due = self.position + step * number / count
            self._parts.append(packet)
            if len(self._parts) == PER_DATAGRAM:
                self.queue.append((self._due, b"".join(self._parts)))
                self._parts = []
        self._section = []
        self.position += step


class Sender:
    """Sends to the Xtream Multicast app, which puts it on the home network."""

    def __init__(self, group, port, ttl, interface, buffer):
        self.hello = {"group": group, "port": port, "ttl": ttl, "interface": interface}
        self.buffer = buffer
        self.pacer = Pacer()
        self.error = None
        self.sending = False
        self._writer = None
        self._next_try = 0.0
        self._fed = asyncio.Event()

    async def feed(self, data):
        self.pacer.feed(data)
        self._fed.set()
        # Far enough ahead: let the source wait instead of using ever more memory.
        while self.pacer.span > max(30, self.buffer * 2):
            await asyncio.sleep(0.05)

    async def run(self):
        queue = self.pacer.queue
        try:
            while True:
                while not queue:
                    self._fed.clear()
                    await self._fed.wait()
                # Fill the buffer, at the start and again if it ever runs dry.
                filling = time.monotonic()
                while (
                    self.pacer.span < self.buffer
                    and time.monotonic() - filling < self.buffer
                ):
                    await asyncio.sleep(0.02)
                offset = time.monotonic() - queue[0][0]
                while queue:
                    now = time.monotonic() - offset
                    if queue[0][0] > now:
                        await asyncio.sleep(max(queue[0][0] - now, 0.002))
                        continue
                    batch = bytearray()
                    while queue and queue[0][0] <= now and len(batch) < 1 << 16:
                        data = queue.popleft()[1]
                        batch += struct.pack(">H", len(data)) + data
                    await self._send(batch)
        finally:
            self._disconnect()

    async def _send(self, batch):
        if not self._writer and not await self._connect():
            return
        try:
            self._writer.write(batch)
            await asyncio.wait_for(self._writer.drain(), 5)
        except (OSError, TimeoutError):
            self._disconnect()
            self.error = "Xtream Multicast stopped. Start it to send to the network"

    async def _connect(self):
        if time.monotonic() < self._next_try:
            return False
        self._next_try = time.monotonic() + 5
        host, port = RELAY.rsplit(":", 1)
        writer = None
        try:
            async with asyncio.timeout(3):
                reader, writer = await asyncio.open_connection(host, int(port))
                writer.write(json.dumps(self.hello).encode() + b"\n")
                answer = json.loads(await reader.readline())
        except (OSError, TimeoutError, ValueError):
            answer = {"error": None}
        if "ok" in answer:
            self._writer, self.error, self.sending = writer, None, True
            return True
        if writer:
            writer.close()
        reason = answer.get("error")
        self.error = (
            f"Not sent to the network: {reason}" if reason
            else "Not sent to the network. Install and start the Xtream Multicast app"
        )
        return False

    def _disconnect(self):
        if self._writer:
            self._writer.close()
        self._writer = None
        self.sending = False
