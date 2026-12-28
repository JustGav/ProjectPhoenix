"""What people want to be told about. When it happens, the assistant starts a chat with them."""

import json
import re
import time

from openjarvis.core.registry import ToolRegistry

import homeassistant
import household
import rooms
import settings
import store
from calendar_tools import Ask, CalendarTool, _spoken
from person import asking
from tools import _text

MOST = 30  # for one person
ALWAYS = re.compile(
    r"\b(?:every ?time|each time|whenever|always|any ?time|every (?:day|night|morning|evening)"
    r"|from now on|keep (?:telling|letting|on)|all the time|not just once)\b", re.I,
)
CLOCK = re.compile(r"([01]?\d|2[0-3]):([0-5]\d)")


def _clock(words):
    if not words:
        return ""
    if not (found := CLOCK.fullmatch(str(words).strip())):
        raise Ask("Give from_time and until_time as 24 hour times, such as 22:00")
    return f"{int(found[1]):02}:{found[2]}"


def mine():
    owner = asking.get().id
    return store.query("SELECT * FROM alerts WHERE owner=? ORDER BY id", owner) if owner else []


def told(alert):
    """An alert in words."""
    want = json.loads(alert["want"])
    held = f" for {want['minutes']} minutes" if want.get("minutes") else ""
    if alert["room"]:
        what = f"movement in {alert['room']}" if want["movement"] == "starts" else f"no movement in {alert['room']}{held}"
    else:
        what = f"{alert['entity']} " + " and ".join(
            f"{'is' if k == 'state' else 'goes ' + k} {want[k]}" for k in ("state", "above", "below") if k in want
        ) + held
    row = {"when": what, "says": alert["words"], "how_often": "every time" if alert["every"] else "once"}
    if alert["start"] or alert["stop"]:
        row["only_between"] = f"{alert['start'] or '00:00'} and {alert['stop'] or '24:00'}"
    return row


@ToolRegistry.register("alert_add")
class AlertAdd(CalendarTool):
    tool_id = name = "alert_add"
    about = (
        "Watch for something at home, and start a chat with this person when it happens, which"
        " their phone announces too. For tell me when, let me know if, message me when. Give a room"
        " for movement, or an entity_id with the state it has to reach, after looking up which"
        " states it has. It only tells them: it cannot switch anything. For a set time, use"
        " calendar_add."
    )
    properties = {
        "say": _text("What to say to them when it happens, in one sentence, such as There is somebody in the garage"),
        "room": _text("The room with the motion sensor, for movement"),
        "movement": {"type": "string", "enum": ["starts", "stops"], "description": "starts: somebody comes in. stops: the room has been quiet for `minutes`."},
        "entity_id": _text("For anything else than movement: the entity to watch"),
        "state": _text("The exact state it has to reach, such as on, off, open or idle"),
        "above": {"type": "number", "description": "For a number: when it goes above this"},
        "below": {"type": "number", "description": "For a number: when it goes below this"},
        "minutes": {"type": "integer", "description": "How long it has to stay like that first. Leave it out for at once."},
        "from_time": _text("Only from this time of day, as 22:00, if they said so"),
        "until_time": _text("Only until this time of day, as 07:00, if they said so"),
        "every_time": {"type": "boolean", "description": "true when they say every time, whenever or always. Otherwise they are told once."},
    }
    required = ("say",)

    def plan(self, now, say, room="", movement="", entity_id="", state="", above=None, below=None,
             minutes=0, from_time="", until_time="", every_time=False):
        owner = asking.get().id
        if not owner:
            raise Ask("Only somebody with a chat account can be told. Say so")
        say = " ".join(str(say).split())[:300]
        if not say:
            raise Ask("Give the sentence to say when it happens")
        if bool(room) == bool(entity_id):
            raise Ask("Give either a room, for movement, or an entity_id")
        minutes = max(0, min(int(minutes or 0), 1440))
        if room:
            room = rooms.named(room)
            want = {"movement": "stops" if movement == "stops" else "starts"}
            if want["movement"] == "stops":
                want["minutes"] = minutes or rooms.IN_USE
            is_now = next((r["movement"] for r in rooms.now() or [] if r["room"] == room), "unknown")
            is_now = f"last movement: {is_now}"
        else:
            if household.of_somebody_else({"entity_id": entity_id}):
                raise Ask("That is private to somebody else in the home. Say so")
            found = homeassistant.state(entity_id) if re.fullmatch(r"[a-z_]+\.[a-z0-9_]+", entity_id) else None
            if not found:
                raise Ask("There is no such entity. Look it up with ha_search first")
            is_now, want = found["state"], {}
            if above is not None or below is not None:
                try:
                    float(is_now)
                    want.update({k: float(v) for k, v in (("above", above), ("below", below)) if v is not None})
                except ValueError:
                    raise Ask(f"{entity_id} is not a number. It is {is_now}") from None
            elif state:
                want["state"] = str(state).strip().lower()
                if entity_id.startswith("binary_sensor.") and want["state"] not in ("on", "off"):
                    raise Ask("A binary_sensor is only ever on or off. Say which, looking at its device_class")
            else:
                raise Ask("Give the state it has to reach, or above or below")
            if minutes:
                want["minutes"] = minutes
        alert = {
            "owner": owner, "room": room, "entity": entity_id, "want": json.dumps(want, sort_keys=True),
            "words": say, "start": _clock(from_time), "stop": _clock(until_time),
            "every": int(bool(every_time) and bool(ALWAYS.search(_spoken()[0]))),
        }
        have = mine()
        if any(all(h[k] == alert[k] for k in ("room", "entity", "want", "start", "stop", "every")) for h in have):
            raise Ask("They will already be told about exactly this. Say so")
        if len(have) >= MOST:
            raise Ask(f"There are already {MOST} of these. Ask which can go")
        return alert, {"will_tell_them": told(alert), "it_is_now": is_now}

    def work(self, now, **params):
        alert, words = self.plan(now, **params)
        store.change(
            f"INSERT INTO alerts ({','.join(alert)},created) VALUES ({','.join('?' * len(alert))},?)",
            *alert.values(), time.time(),
        )
        return words


@ToolRegistry.register("alerts_look")
class AlertsLook(CalendarTool):
    tool_id = name = "alerts_look"
    about = "What this person has asked to be told about when it happens, with the id of each."
    properties = {}

    def work(self, now, **_):
        return {"tells_them_about": [{"id": a["id"], **told(a)} for a in mine()] or "Nothing"}


@ToolRegistry.register("alert_remove")
class AlertRemove(CalendarTool):
    tool_id = name = "alert_remove"
    about = "Stop telling this person about something. Use alerts_look first for its id."
    properties = {"id": {"type": "integer", "description": "The id from alerts_look"}}
    required = ("id",)

    def plan(self, now, id):
        found = next((a for a in mine() if str(a["id"]) == str(id).strip()), None)
        if not found:
            raise Ask("There is nothing with that id. Use alerts_look first")
        return found["id"], {"no_longer_told_about": told(found)}

    def work(self, now, **params):
        number, words = self.plan(now, **params)
        store.change("DELETE FROM alerts WHERE id=? AND owner=?", number, asking.get().id)
        return words
