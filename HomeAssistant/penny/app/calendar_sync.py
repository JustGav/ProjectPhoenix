"""Copies of shared events in everybody's own calendar.

Home Assistant has no calendar that shows another one, so each shared event is copied, and the
copies follow it when it changes or goes. Every copy carries a mark, made from the event itself.
Nothing without that mark is ever touched.
"""

import asyncio
import fcntl
import hashlib
import logging
import re
from collections import Counter
from datetime import timedelta

import calendar_tools
import clock
import settings

log = logging.getLogger("calendar")
MARK = re.compile(r"\s*\(shared ([0-9a-f]{8})\)\s*$")
MOST_OF_ONE = 30  # copies of something that repeats, enough for the coming months
EVERY = 60


def _wanted(rows):
    """The copy for each shared event, by its mark."""
    found, times = {}, Counter()
    for row in rows:
        times[row["uid"]] += 1
        if times[row["uid"]] > MOST_OF_ONE:
            continue
        notes = row.get("description") or ""
        event = calendar_tools._event(row.get("summary"), row["first"], row["last"], row.get("location") or "", notes)
        mark = hashlib.sha256(repr([row["uid"], *sorted(event.items())]).encode()).hexdigest()[:8]
        event["description"] = f"{notes}\n\n(shared {mark})".strip()
        found[mark] = event
    return found


def sync():
    """Bring the copies up to date. Returns how many were added and removed."""
    shared, own = settings.calendar(), [entry[1] for entry in settings.household()]
    if not shared or not own:
        return 0, 0
    with open(settings.DATA / "calendar.lock", "w") as lock:  # the chat and this page both do this
        fcntl.flock(lock, fcntl.LOCK_EX)
        now = clock.now()
        start = calendar_tools._midnight(now.date() - timedelta(days=1), now)
        end = start + timedelta(days=calendar_tools.AHEAD)
        wanted, todo = _wanted(calendar_tools.entries(start, end, shared)), []
        for calendar in own:
            there = set()
            for row in calendar_tools.entries(start, end, calendar):
                mark = MARK.search(row.get("description") or "")
                if not mark:
                    continue
                if mark[1] in wanted and mark[1] not in there:
                    there.add(mark[1])
                else:
                    todo.append(("delete", calendar, {"uid": row["uid"]}))
            todo += [("create", calendar, {"event": e}) for m, e in wanted.items() if m not in there]
        if todo:
            calendar_tools._commands(todo)
        added = sum(kind == "create" for kind, *_ in todo)
        return added, len(todo) - added


async def every_minute(_):
    async def loop():
        failed = False
        while True:
            try:
                added, removed = await asyncio.to_thread(sync)
                if added or removed:
                    log.info("Shared events: %s copies added, %s removed", added, removed)
                failed = False
            except Exception as exc:
                if not failed:  # once, not every minute while Home Assistant restarts
                    log.warning("Shared events could not be copied: %s: %s", type(exc).__name__, exc)
                failed = True
            await asyncio.sleep(EVERY)

    task = asyncio.create_task(loop()) if settings.calendar() and settings.household() else None
    yield
    if task:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
