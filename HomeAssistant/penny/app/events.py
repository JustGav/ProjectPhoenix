"""Follows Home Assistant as things happen: movement in rooms, and what people want to be told.

Movement never switches anything. This keeps the last movement of each room, starts a chat with
somebody who asked for one, and does what was set for a time: alarms, the weather in the morning,
and the heating going back to normal before somebody comes home.
"""

import asyncio
import json
import logging
import time
from collections import defaultdict, deque
from datetime import datetime, timedelta, timezone

from websockets.asyncio.client import connect

import chats
import clock
import homeassistant
import rooms
import routines
import settings
import store

log = logging.getLogger("events")
TICK = 5  # seconds between looks at the clock and at what people asked for
MOST_AN_HOUR = 10  # chats started with one person
PRESSED = "mobile_app_notification_action"  # a button on a phone's notification
GONE = ("unavailable", "unknown", None)


def within(start, stop, now):
    """Whether it is the time of day for an alert. It may go past midnight."""
    if not start and not stop:
        return True
    start, stop, time_ = start or "00:00", stop or "24:00", f"{now:%H:%M}"
    return start <= time_ < stop if start < stop else time_ >= start or time_ < stop


class Follower:
    def __init__(self):
        self.states = {}  # the state of each entity, and since when
        self.true_since = {}  # for numbers, by alert
        self.sent = defaultdict(deque)
        self.telling = set()
        self.sensors = {s for each in settings.motion_rooms().values() for s in each}

    # Movement

    def look_back(self):
        """Learn the last movement of each sensor, as a restart hides it."""
        store.change("UPDATE movement SET moving=0 WHERE entity<>?", rooms.LINK)
        if not self.sensors:
            return
        now = time.time()
        past = homeassistant.history(sorted(self.sensors), datetime.now(timezone.utc) - timedelta(days=3))
        for sensor, rows in past.items():
            if spells := rooms.periods(rows, now):
                self.moved(sensor, False, spells[-1][1])

    def moved(self, sensor, moving, at, working=True):
        store.change(
            "INSERT INTO movement VALUES (?,?,?,?) ON CONFLICT(entity) DO UPDATE SET"
            " moving=excluded.moving, working=excluded.working,"
            " at=CASE WHEN excluded.at IS NULL THEN at WHEN at IS NULL THEN excluded.at"
            " ELSE MAX(at,excluded.at) END", sensor, int(moving), at, int(working),
        )

    def note(self, entity, state, since):
        """Take in the state of an entity."""
        was = self.states.get(entity, (None, 0))[0]
        self.states[entity] = (state, since)
        if entity in self.sensors:
            if state == "on":
                self.moved(entity, True, time.time())
            else:  # only the end of movement counts, as a restart also makes a sensor go off
                self.moved(entity, False, since if was == "on" else None, state not in GONE)

    def take(self, message):
        """Take in a message from Home Assistant."""
        if message.get("type") == "result" and not message.get("success", True):
            log.warning("Home Assistant refused to be followed: %s", (message.get("error") or {}).get("message"))
        news = message.get("event") or {}
        if news.get("event_type") == PRESSED:
            routines.pressed((news.get("data") or {}).get("action"), time.time())
            return
        for entity, found in (news.get("a") or {}).items():
            self.note(entity, found.get("s"), found.get("lc") or time.time())
        for entity, found in (news.get("c") or {}).items():
            more = found.get("+") or {}
            if "s" in more:
                self.note(entity, more["s"], more.get("lc") or time.time())
        for entity in news.get("r") or []:
            self.note(entity, "unavailable", time.time())

    # What people want to be told

    def holds(self, alert, want, now):
        """Whether what somebody is waiting for is so. None when that cannot be known."""
        held = want.get("minutes", 0) * 60
        if alert["room"]:
            sensors = settings.motion_rooms().get(alert["room"], [])
            known = [self.states[s] for s in sensors if self.states.get(s, (None,))[0] not in GONE]
            if not known:
                return None
            moving = any(state == "on" for state, _ in known)
            if want["movement"] == "starts":
                return moving
            return not moving and self.quiet(alert["room"], now) >= held
        state, since = self.states.get(alert["entity"], (None, 0))
        if state in GONE:
            return None
        if "state" in want:
            return state.lower() == want["state"] and now - since >= held
        try:
            number = float(state)
        except ValueError:
            return None
        if number > want.get("above", float("-inf")) and number < want.get("below", float("inf")):
            return now - self.true_since.setdefault(alert["id"], now) >= held
        self.true_since.pop(alert["id"], None)
        return False

    @staticmethod
    def quiet(room, now):
        """Seconds since the last movement in a room."""
        sensors = settings.motion_rooms().get(room, [])
        marks = ",".join("?" * len(sensors))
        last = store.query(f"SELECT MAX(at) AS at FROM movement WHERE entity IN ({marks})", *sensors)[0]["at"]
        return now - (last or 0)

    def due(self):
        """The alerts to send now. Each has to stop being so before it can be sent again."""
        now, found = time.time(), []
        for alert in store.query("SELECT * FROM alerts"):
            want = json.loads(alert["want"])
            true = self.holds(alert, want, now)
            if true is None:
                continue
            armed, starts = alert["armed"], want.get("movement") == "starts"
            if armed is None:
                armed = int(not true)  # what is so already is not news
            elif not true and not armed:
                # Somebody who walks in and out of a room is one visit
                armed = int(not (starts and alert["sent"] and self.quiet(alert["room"], now) < rooms.IN_USE * 60))
            if true and armed:
                if within(alert["start"], alert["stop"], clock.now()):
                    armed = 0
                    found.append(alert)
                elif starts:
                    armed = 0  # somebody who came in before the hours began is not news either
            if armed != alert["armed"] or alert in found:
                sent = now if alert in found else alert["sent"]
                store.change("UPDATE alerts SET armed=?, sent=? WHERE id=?", armed, sent, alert["id"])
        return found

    async def tell(self, alert):
        lately = self.sent[alert["owner"]]
        while lately and time.time() - lately[0] > 3600:
            lately.popleft()
        if len(lately) >= MOST_AN_HOUR:
            log.warning("No more chats are started with this person for now, after %s in an hour", len(lately))
            return
        lately.append(time.time())
        words = f"{alert['words'].rstrip('.')}. It is {clock.now():%H:%M}, and you asked me to tell you."
        if alert["every"]:
            words += " Tell me to stop if you have had enough of these."
        title = alert["words"].rstrip(".")[:60]
        for wait in (0, 20, 60):  # the chat may still be starting
            await asyncio.sleep(wait)
            if await asyncio.to_thread(chats.tell, alert["owner"], title, words):
                log.info("Started a chat about something that happened")
                break
        else:
            log.error("Somebody could not be told about something they asked for")
        if not alert["every"]:
            await asyncio.to_thread(store.change, "DELETE FROM alerts WHERE id=?", alert["id"])

    def check(self):
        self.moved(rooms.LINK, False, time.time())
        return self.due()

    async def act(self):
        for alert in await asyncio.to_thread(self.check):
            job = asyncio.create_task(self.tell(alert))
            self.telling.add(job)
            job.add_done_callback(self.telling.discard)
        for owner, title, words in await asyncio.to_thread(self.on_time):
            job = asyncio.create_task(asyncio.to_thread(chats.tell, owner, title, words))
            self.telling.add(job)
            job.add_done_callback(self.telling.discard)

    @staticmethod
    def on_time():
        """Do what was set for now. Returns the chats to start."""
        now, found = time.time(), []
        for row in routines.due(now):
            try:
                if chat := routines.act(row, now):
                    found.append(chat)
            except Exception as exc:
                log.warning("What was set for %s did not work (%s): %s", row["clock"], row["kind"], exc)
                if row["kind"] == "heating":  # a cold house matters, so keep trying
                    routines.add(row["owner"], "heating", row["clock"], [], "", now + 60)
        try:
            routines.ring(now)
        except Exception as exc:
            log.warning("The phone could not ring: %s", type(exc).__name__)
        return found

    # The connection

    async def follow(self):
        self.states.clear()
        try:
            await asyncio.to_thread(self.look_back)
        except Exception as exc:
            log.warning("Earlier movement could not be read: %s", type(exc).__name__)
        address = settings.SUPERVISOR.replace("http", "ws", 1) + "/core/websocket"
        async with connect(address, open_timeout=10, close_timeout=2, max_size=None) as line:
            await asyncio.wait_for(line.recv(), 10)
            await line.send(json.dumps({"type": "auth", "access_token": homeassistant.token()}))
            if json.loads(await asyncio.wait_for(line.recv(), 10)).get("type") != "auth_ok":
                raise RuntimeError("Home Assistant did not let the app in")
            log.info("Following %s motion sensors", len(self.sensors))
            followed, number, looked = set(), 1, 0
            await line.send(json.dumps({"id": number, "type": "subscribe_events", "event_type": PRESSED}))
            while True:
                if time.monotonic() - looked >= TICK:
                    looked = time.monotonic()
                    asked = await asyncio.to_thread(store.query, "SELECT DISTINCT entity FROM alerts WHERE entity<>''")
                    new = (self.sensors | {a["entity"] for a in asked}) - followed
                    if new:
                        number += 1
                        followed |= new
                        await line.send(json.dumps({
                            "id": number, "type": "subscribe_entities", "entity_ids": sorted(new),
                        }))
                    await self.act()
                try:
                    message = json.loads(await asyncio.wait_for(line.recv(), TICK))
                except TimeoutError:
                    continue
                await asyncio.to_thread(self.take, message)
                if message.get("event"):
                    await self.act()


async def followed(_):
    async def loop():
        follower, failed = Follower(), False
        while True:
            began = time.monotonic()
            try:
                await follower.follow()
            except Exception as exc:
                if not failed or time.monotonic() - began > 60:  # once while Home Assistant restarts
                    log.warning("Home Assistant cannot be followed for now: %s", type(exc).__name__)
                failed = True
            await asyncio.sleep(10)

    task = asyncio.create_task(loop())
    yield
    task.cancel()
    await asyncio.gather(task, return_exceptions=True)
