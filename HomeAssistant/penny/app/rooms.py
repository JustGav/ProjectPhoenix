"""Where in the home there is movement, from its motion sensors."""

import re
import time
from datetime import datetime, timedelta, timezone

from openjarvis.core.registry import ToolRegistry

import homeassistant
import settings
import store
from calendar_tools import Ask, CalendarTool
from tools import _text

IN_USE = 10  # minutes after the last movement that a room still counts as in use
OUT_OF_DATE = 90  # seconds without news from Home Assistant
LINK = "link"  # the row that says when Home Assistant was last heard
MEANING = (
    "A motion sensor cannot tell who it is, and somebody who sits still is not seen. Rooms that"
    " are not listed have no sensor."
)


def now(moment=None):
    """Each room with a sensor, or None while Home Assistant cannot be followed."""
    moment = moment or time.time()
    rows = {r["entity"]: r for r in store.query("SELECT * FROM movement")}
    if LINK not in rows or moment - rows[LINK]["at"] > OUT_OF_DATE:
        return None
    found = []
    for room, sensors in settings.motion_rooms().items():
        known = [rows[s] for s in sensors if s in rows]
        row = {"room": room}
        last = max((k["at"] for k in known if k["at"]), default=None)
        if any(k["moving"] for k in known):
            row["movement"] = "now"
        elif not any(k["working"] for k in known):
            row["movement"] = "unknown, as its sensor does not answer"
        else:
            row["movement"] = f"{ago(moment - last)} ago" if last else "none in the last days"
        row["in_use"] = bool(any(k["moving"] for k in known) or last and moment - last < IN_USE * 60)
        if "unknown" in row["movement"]:
            row.pop("in_use")
        found.append(row)
    return found


def ago(seconds):
    minutes = int(seconds // 60)
    for size, word in ((1440, "day"), (60, "hour"), (1, "minute")):
        if minutes >= size:
            number = minutes // size
            return f"{number} {word}{'s' if number > 1 else ''}"
    return "less than a minute"


def line():
    """What the assistant knows about it with every request."""
    try:
        found = now()
    except Exception:
        found = None
    if not found:
        return ""
    return "Movement at home, from the motion sensors: " + "; ".join(
        f"{r['room']}: {r['movement']}" for r in found
    ) + ". " + MEANING


FLOORS = "{% for f in floors() %}{{ floor_name(f) }}: {{ floor_areas(f) | map('area_name') | unique | join(', ') }}\n{% endfor %}"
_floors = {"words": "", "until": 0.0}


def floors():
    """Which rooms are on each floor, as set up in Home Assistant."""
    if time.monotonic() >= _floors["until"]:
        try:
            rows = [r.strip() for r in homeassistant.render(FLOORS).splitlines()]
            _floors.update(words="; ".join(r for r in rows if r and not r.endswith(":")), until=time.monotonic() + 600)
        except Exception:
            _floors["until"] = time.monotonic() + 60
    words = _floors["words"]
    return f"The floors of the home and their rooms: {words}. The ground floor is downstairs." if words else ""


def _plain(words):
    return re.findall(r"[a-z0-9]+", str(words).lower().replace("'", "").replace("\u2019", ""))


def named(words):
    """The room that somebody means."""
    said, every = _plain(words), list(settings.motion_rooms())
    same = [r for r in every if _plain(r) == said]
    some = same or [r for r in every if said and set(said) <= set(_plain(r))]
    if len(some) == 1:
        return some[0]
    raise Ask(f"There is no motion sensor for that room. The rooms with one are {', '.join(every)}")


def periods(rows, until):
    """The times of movement in a sensor's history, as pairs of moments."""
    found, began = [], None
    for row in rows:
        at = datetime.fromisoformat(row["last_changed"]).timestamp()
        if row["state"] == "on":
            began = at if began is None else began
        elif began is not None:
            found.append((began, at))
            began = None
    return found + ([(began, until)] if began is not None else [])


def joined(spells):
    """Movement with only short breaks in between is one time that the room was in use."""
    found = []
    for began, ended in sorted(spells):
        if found and began - found[-1][1] < IN_USE * 60:
            found[-1][1] = max(found[-1][1], ended)
        else:
            found.append([began, ended])
    return found


@ToolRegistry.register("rooms_look")
class RoomsLook(CalendarTool):
    tool_id = name = "rooms_look"
    about = (
        "Which rooms have movement now or had it lately, from the motion sensors, and with `hours`"
        " when each room was in use before. Use it for questions such as is anybody in the garage,"
        " or was somebody in the living room last night."
    )
    properties = {
        "room": _text("One room. Leave it out for all of them."),
        "hours": {"type": "integer", "description": "How many hours to look back, up to 168. Leave it out for how it is now."},
    }

    def work(self, now_, room="", hours=0):
        room = named(room) if room else ""
        live = now()
        if live is None:
            raise Ask("The motion sensors cannot be followed right now. Say so")
        answer = {"now": [r for r in live if room in ("", r["room"])], "note": MEANING}
        if hours:
            hours = max(1, min(int(hours), 168))
            wanted = {r: s for r, s in settings.motion_rooms().items() if room in ("", r)}
            past = homeassistant.history(
                [s for sensors in wanted.values() for s in sensors],
                datetime.now(timezone.utc) - timedelta(hours=hours),
            )
            until, answer["was_in_use"] = now_.timestamp(), {}
            for each, sensors in wanted.items():
                spells = joined(p for s in sensors for p in periods(past.get(s, []), until))
                clock = [datetime.fromtimestamp(m, now_.tzinfo) for spell in spells[-25:] for m in spell]
                answer["was_in_use"][each] = [
                    f"{a:%A %d %B %H:%M} to {b:%H:%M}" for a, b in zip(clock[::2], clock[1::2])
                ] or f"no movement in the last {hours} hours"
        return answer
