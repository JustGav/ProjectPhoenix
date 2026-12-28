"""Things that happen at a set time: alarms, the weather in the morning, and warming the home up again."""

import re
import time
from datetime import datetime, timedelta

from openjarvis.core.registry import ToolRegistry

import clock
import homeassistant
import settings
import store
from calendar_tools import Ask, CalendarTool
from person import asking
from tools import _text

DAYS = ("monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday")
CLOCK = re.compile(r"([01]?\d|2[0-3]):([0-5]\d)")
AGAIN = 30  # seconds between rings
RINGS = 20  # and how many before it gives up
SNOOZE = 9  # minutes
LATE = {"alarm": 900, "weather": 3 * 3600}  # seconds after which it is no use any more
TAG = "assistant-alarm"
MOST = 20


def at(words):
    if not (found := CLOCK.fullmatch(str(words or "").strip())):
        raise Ask("Give the time as a 24 hour time, such as 07:00. Ask if they did not say one")
    return f"{int(found[1]):02}:{found[2]}"


def next_time(at_, days, now):
    """The next moment of a time of day, on some days of the week or on any."""
    hour, minute = map(int, at_.split(":"))
    for ahead in range(9):
        day = (now + timedelta(days=ahead)).date()
        moment = datetime(day.year, day.month, day.day, hour, minute, tzinfo=now.tzinfo)
        if moment > now and (not days or day.weekday() in days):
            return moment
    raise Ask("Give at least one day")


def _days(words):
    found = set()
    for word in [words] if isinstance(words, str) else words or []:
        word = str(word).strip().lower()
        if word in ("every day", "daily", "everyday"):
            found |= set(range(7))
        elif word.startswith("weekday"):
            found |= set(range(5))
        elif word.startswith("weekend"):
            found |= {5, 6}
        else:
            same = [n for n, d in enumerate(DAYS) if len(word) > 2 and d.startswith(word.rstrip("s"))]
            if not same:
                raise Ask(f"{word} is not a day of the week")
            found |= set(same)
    return sorted(found)


def mine(kind):
    owner = asking.get().id
    return store.query("SELECT * FROM routines WHERE owner=? AND kind=? ORDER BY due", owner, kind) if owner else []


def told(row):
    moment = datetime.fromtimestamp(row["due"], clock.now().tzinfo)
    days = [int(d) for d in row["days"].split(",") if d]
    every = "every day" if len(days) == 7 else ", ".join(DAYS[d].capitalize() for d in days)
    return {"at": row["clock"], "repeats": every or "once", "next": f"{moment:%A %d %B %H:%M}", **({"says": row["words"]} if row["words"] else {})}


def add(owner, kind, at_, days, words, due):
    store.change(
        "INSERT INTO routines (owner,kind,clock,days,words,due) VALUES (?,?,?,?,?,?)",
        owner, kind, at_, ",".join(map(str, days)), words, due,
    )


def _me():
    person = asking.get()
    if not person.id:
        raise Ask("Only somebody with a chat account can have this. Say so")
    if not settings.phone(person.name):
        raise Ask("Their phone is not set up in this app's options, so there is nothing that can ring. Say so")
    return person.id


REPEAT = {"type": "array", "items": {"type": "string"}, "description": "The days it repeats on, such as monday, or weekdays, weekends or every day. Leave it out for once."}


@ToolRegistry.register("alarm_set")
class AlarmSet(CalendarTool):
    tool_id = name = "alarm_set"
    about = (
        "Set an alarm clock that rings on this person's phone, also when it is on silent, and goes"
        " on until they stop it. For wake me up, set an alarm. Work out the time yourself for in 20"
        " minutes. For a reminder that need not ring, use calendar_add."
    )
    properties = {"time": _text("When, as a 24 hour time such as 07:00"), "days": REPEAT, "say": _text("What to say when it rings, if they want something special")}
    required = ("time",)

    def plan(self, now, time, days=None, say=""):
        owner, at_, days = _me(), at(time), _days(days)
        moment = next_time(at_, days, now)
        if len(have := mine("alarm")) >= MOST:
            raise Ask(f"There are already {MOST} alarms. Ask which can go")
        row = {"clock": at_, "days": ",".join(map(str, days)), "words": " ".join(str(say or "").split())[:200], "due": moment.timestamp()}
        if any(h["clock"] == at_ and h["days"] == row["days"] and h["due"] == row["due"] for h in have):
            raise Ask("They already have exactly this alarm. Say so")
        return (owner, "alarm", at_, days, row["words"], row["due"]), {"alarm_is_set": told(row)}

    def work(self, now, **params):
        row, words = self.plan(now, **params)
        add(*row)
        return words


@ToolRegistry.register("alarms_look")
class AlarmsLook(CalendarTool):
    tool_id = name = "alarms_look"
    about = "This person's alarms, with the id of each, and whether one is ringing now."

    def work(self, now, **_):
        rings = store.query("SELECT id FROM ringing WHERE owner=?", asking.get().id)
        return {"alarms": [{"id": a["id"], **told(a)} for a in mine("alarm")] or "None", "ringing_now": bool(rings)}


@ToolRegistry.register("alarm_remove")
class AlarmRemove(CalendarTool):
    tool_id = name = "alarm_remove"
    about = "Remove an alarm, with its id from alarms_look, or stop the one that is ringing now by leaving the id out."
    properties = {"id": {"type": "integer", "description": "The id from alarms_look"}}

    def plan(self, now, id=None):
        if id is None:
            if not store.query("SELECT id FROM ringing WHERE owner=?", asking.get().id):
                raise Ask("No alarm is ringing. To remove one, use alarms_look for its id")
            return None, {"stopped": "the alarm that was ringing"}
        found = next((a for a in mine("alarm") if str(a["id"]) == str(id).strip()), None)
        if not found:
            raise Ask("There is no alarm with that id. Use alarms_look first")
        return found["id"], {"removed": told(found)}

    def work(self, now, **params):
        number, words = self.plan(now, **params)
        if number is None:
            quiet(asking.get().id)
        else:
            store.change("DELETE FROM routines WHERE id=? AND owner=?", number, asking.get().id)
        return words


@ToolRegistry.register("morning_weather")
class MorningWeather(CalendarTool):
    tool_id = name = "morning_weather"
    about = (
        "Send this person the day's weather every morning at a set time, change when, or stop it."
        " Without anything it only says how it is set now."
    )
    properties = {"time": _text("When, as 07:30"), "days": REPEAT, "stop": {"type": "boolean", "description": "true to stop sending it"}}

    def plan(self, now, time="", days=None, stop=False):
        have = mine("weather")
        if stop:
            return None, {"no_longer_sent": [told(h) for h in have] or "It was not being sent"}
        if not time:
            return (), {"sent_now": [told(h) for h in have] or "Not sent. Ask at what time they want it"}
        owner, at_, days = _me(), at(time), _days(days) or list(range(7))
        moment = next_time(at_, days, now).timestamp()
        row = {"clock": at_, "days": ",".join(map(str, days)), "words": "", "due": moment}
        return (owner, "weather", at_, days, "", moment), {"weather_will_be_sent": told(row)}

    def work(self, now, **params):
        row, words = self.plan(now, **params)
        if row != ():
            store.change("DELETE FROM routines WHERE owner=? AND kind='weather'", asking.get().id)
            if row:
                add(*row)
        return words


# When it is time


def due(now):
    """What has to happen now. Each is moved on to its next time, or removed, first."""
    found = []
    for row in store.query("SELECT * FROM routines WHERE due<=?", now):
        days = [int(d) for d in row["days"].split(",") if d]
        if days:
            store.change("UPDATE routines SET due=? WHERE id=?", next_time(row["clock"], days, clock.now()).timestamp(), row["id"])
        else:
            store.change("DELETE FROM routines WHERE id=?", row["id"])
        if now - row["due"] <= LATE.get(row["kind"], float("inf")):
            found.append(row)
    return found


def start_ringing(row, now):
    store.change("DELETE FROM ringing WHERE owner=?", row["owner"])
    store.change("INSERT INTO ringing (owner,words,rung,last) VALUES (?,?,0,0)", row["owner"],
                 row["words"] or f"Wake up! It is {row['clock']}.")


def _phone(owner, message, data):
    action = settings.phone(store.people().get(owner, ""))
    if action:
        homeassistant.act("notify", action.partition(".")[2], {"title": settings.name(), "message": message, "data": data})


def ring(now):
    """Ring what should ring now, on the alarm volume of the phone."""
    for row in store.query("SELECT * FROM ringing WHERE last<=?", now - AGAIN):
        if row["rung"] >= RINGS:
            quiet(row["owner"])
            continue
        store.change("UPDATE ringing SET rung=rung+1, last=? WHERE id=?", now, row["id"])
        loud = {"ttl": 0, "priority": "high"}
        _phone(row["owner"], row["words"], {
            **loud, "channel": "alarm_stream", "importance": "high", "tag": TAG, "persistent": True, "sticky": True,
            "actions": [
                {"action": f"ASSISTANT_STOP_{row['id']}", "title": "Stop"},
                {"action": f"ASSISTANT_SNOOZE_{row['id']}", "title": f"{SNOOZE} more minutes"},
            ],
        })
        _phone(row["owner"], "TTS", {**loud, "tts_text": row["words"], "media_stream": "alarm_stream"})


def quiet(owner):
    if store.change("DELETE FROM ringing WHERE owner=?", owner)[1]:
        _phone(owner, "clear_notification", {"tag": TAG})


def pressed(action, now):
    """A button on the phone's alarm."""
    found = re.fullmatch(r"ASSISTANT_(STOP|SNOOZE)_(\d+)", str(action))
    row = found and next(iter(store.query("SELECT * FROM ringing WHERE id=?", int(found[2]))), None)
    if not row:
        return
    if found[1] == "SNOOZE":
        later = now + SNOOZE * 60
        add(row["owner"], "alarm", f"{datetime.fromtimestamp(later, clock.now().tzinfo):%H:%M}", [], row["words"], later)
    quiet(row["owner"])


def act(row, now):
    """Do one thing that is due. Returns what to start a chat with, if anything."""
    if row["kind"] == "alarm":
        start_ringing(row, now)
    elif row["kind"] == "heating":
        import leaving

        leaving.set_mode(leaving.HOME)
    elif row["kind"] == "weather":
        import weather

        return row["owner"], "Weather for today", f"Good morning! {weather.morning()}"
    return None
