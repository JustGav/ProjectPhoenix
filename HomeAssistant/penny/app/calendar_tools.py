"""The home's calendar: what is on, and adding, moving and removing entries.

Chat models are poor at dates, and make up a time when nobody gave one. So the model only passes on
the day as the person said it. The date is worked out here, and what the person never said is refused.
"""

import contextvars
import hashlib
import json
import logging
import re
from datetime import date, datetime, timedelta

import httpx
from openjarvis.core.registry import ToolRegistry
from websockets.sync.client import connect

import clock
import homeassistant
import household
import settings
from tools import HomeTool, _text

log = logging.getLogger("calendar")
said = contextvars.ContextVar("said", default=None)  # what the person asked, and the chat before it

DAYS = ("monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday")
MONTHS = (
    "january", "february", "march", "april", "may", "june", "july", "august", "september",
    "october", "november", "december",
)
NUMBERS = {w: n for n, w in enumerate(
    "one two three four five six seven eight nine ten eleven twelve".split(), 1)} | {"a": 1, "an": 1}
_day = "|".join(f"{d}|{d[:3]}" for d in DAYS) + "|tues|thur|thurs"
_month = "|".join(f"{m}|{m[:3]}" for m in MONTHS) + "|sept"
_count = r"\d+|" + "|".join(NUMBERS)
DAY_WORDS = re.compile(
    rf"\b(?:(?P<iso>\d{{4}}-\d\d-\d\d)|(?P<after>(?:the )?day after tomorrow)|(?P<tomorrow>tomorrow)"
    rf"|(?P<today>today|tonight|this (?:morning|afternoon|evening))"
    rf"|in (?P<n>{_count}) (?P<unit>day|week)s?(?: time)?"
    rf"|(?:the )?(?P<d1>\d{{1,2}})(?:st|nd|rd|th)?(?: of)? (?P<m1>{_month})\b(?:,? (?P<y1>\d{{4}}))?"
    rf"|(?P<m2>{_month}) (?:the )?(?P<d2>\d{{1,2}})(?:st|nd|rd|th)?\b(?:,? (?P<y2>\d{{4}}))?"
    rf"|(?P<d3>\d{{1,2}})/(?P<m3>\d{{1,2}})(?:/(?P<y3>\d{{4}}))?"
    rf"|(?P<next>next )?(?P<week>{_day})(?P<later> week| after next)?"
    rf"|the (?P<d4>\d{{1,2}})(?:st|nd|rd|th))\b", re.I,
)
TIME_WORDS = re.compile(
    r"\d|\b(?:noon|midday|midnight|morning|afternoon|evening|tonight|lunch\w*|breakfast|dinner|tea ?time|bed ?time"
    r"|o'?clock|half|quarter|hours?|minutes?|now)\b"
    rf"|\b(?:at|past|to|by|from|around|about|till|until)\s+(?:{'|'.join(w for w in NUMBERS if len(w) > 2)})\b", re.I,
)
REPEATS = {
    "daily": "FREQ=DAILY", "weekdays": "FREQ=WEEKLY;BYDAY=MO,TU,WE,TH,FR", "weekly": "FREQ=WEEKLY",
    "fortnightly": "FREQ=WEEKLY;INTERVAL=2", "monthly": "FREQ=MONTHLY", "yearly": "FREQ=YEARLY",
}
AHEAD = 400  # days that are searched for an entry


class Ask(Exception):
    """Something the person has to be asked."""


def _made(year, month, day, today):
    """A date, in the coming year when none was given."""
    try:
        found = date(int(year or today.year), month, int(day))
        return found.replace(year=found.year + 1) if not year and found < today else found
    except ValueError:
        raise Ask("There is no such date. Ask which day they mean") from None


def _of(match, today, looking=False):
    """The date that one mention of a day stands for."""
    g = match.groupdict()
    month = lambda word: next(n for n, m in enumerate(MONTHS, 1) if m.startswith(word.lower()[:3]))
    if g["iso"]:
        return date.fromisoformat(g["iso"])
    if g["after"]:
        return today + timedelta(days=2)
    if g["tomorrow"]:
        return today + timedelta(days=1)
    if g["today"]:
        return today
    if g["n"]:
        count = NUMBERS.get(g["n"].lower()) or int(g["n"])
        return today + timedelta(days=min(count, 4000) * (7 if g["unit"].lower() == "week" else 1))
    if g["d1"]:
        return _made(g["y1"], month(g["m1"]), g["d1"], today)
    if g["m2"]:
        return _made(g["y2"], month(g["m2"]), g["d2"], today)
    if g["d3"]:
        return _made(g["y3"], int(g["m3"]), g["d3"], today)
    if g["d4"]:
        this = today.replace(day=1)
        for _ in range(12):
            try:
                if (found := this.replace(day=int(g["d4"]))) >= today:
                    return found
            except ValueError:
                pass
            this = (this + timedelta(days=32)).replace(day=1)
        raise Ask("There is no such date. Ask which day they mean")
    wanted = next(n for n, d in enumerate(DAYS) if d.startswith(g["week"].lower()[:3]))
    if g["next"]:  # the one in next week
        return today + timedelta(days=7 - today.weekday() + wanted)
    ahead = (wanted - today.weekday()) % 7
    if not ahead and not looking:
        ahead = 7
    return today + timedelta(days=ahead + (7 if g["later"] else 0))


def _mentions(words, today, looking=False):
    found = set()
    for match in DAY_WORDS.finditer(words):
        try:
            found.add(_of(match, today, looking))
        except (Ask, ValueError):
            pass
    return found


def the_day(words, today, looking=False):
    """The date for a day as someone would say it."""
    match = DAY_WORDS.search(str(words))
    if not match:
        raise Ask(
            f"{json.dumps(str(words))} is not a day. Pass it in the person's own words, such as"
            " tomorrow, wednesday, next friday or 3 january. If they gave no day, ask them"
        )
    try:
        return _of(match, today, looking)
    except ValueError:
        raise Ask("There is no such date. Ask which day they mean") from None


def _spoken():
    """What was asked now, and everything said lately, or nothing when that is not known."""
    kept = said.get()
    return (kept["now"], kept["before"], kept) if kept else ("", "", None)


def checked_day(words, today):
    """The day to use. One that differs from what the person said is sent back once."""
    day = the_day(words, today)
    now, _, kept = _spoken()
    meant = _mentions(now, today) | _mentions(now, today, True)
    if meant and day not in meant and kept and ("day", day) not in kept["warned"]:
        kept["warned"].add(("day", day))
        raise Ask(
            f"{json.dumps(str(words))} is {spelled(day, today)}, but the person said "
            f"{' or '.join(spelled(d, today) for d in sorted(meant))}. Call again with the day in"
            " their own words. Only if they really mean this other day, make the same call again"
        )
    return day


def day_said(today):
    """The one day the person mentioned, for when the model leaves it out."""
    now, before, _ = _spoken()
    for words in (now, before if "?" in before else ""):  # before, only when this answers a question
        if found := _mentions(words, today):
            return found.pop().isoformat() if len(found) == 1 else ""
    return ""


def _time_given():
    """Whether the person said any time at all."""
    now, before, kept = _spoken()
    return kept is None or bool(TIME_WORDS.search(DAY_WORDS.sub(
        lambda m: m.group() if re.search("night|morning|afternoon|evening", m.group(), re.I) else " ",
        f"{before}\n{now}",
    )))


def the_time(words):
    match = re.fullmatch(r"\s*(\d{1,2})[:.](\d\d)(?::\d\d)?\s*([ap]m)?\s*|\s*(\d{1,2})\s*([ap]m)\s*", str(words), re.I)
    if not match:
        raise Ask("Give the time as 24 hours, such as 14:30")
    hour, minute = int(match[1] or match[4]), int(match[2] or 0)
    if half := (match[3] or match[5] or "").lower():
        hour = hour % 12 + (12 if half == "pm" else 0)
    if hour > 23 or minute > 59:
        raise Ask("There is no such time. Ask what time they mean")
    return hour, minute


def spelled(day, today):
    away = (day - today).days
    near = {0: " (today)", 1: " (tomorrow)", -1: " (yesterday)"}.get(away, "")
    return f"{day:%A} {day.day} {day:%B}" + (f" {day.year}" if day.year != today.year else "") + near


# Home Assistant


def books():
    """The calendars this person may see, and what each is called in answers."""
    own = household.my_calendar()
    return ([(own, "only you")] if own else []) + [(settings.calendar(), "shared")]


def _command(kind, calendar, **data):
    _commands([(kind, calendar, data)])


def _commands(wanted):
    """The calendar commands that only its WebSocket has."""
    address = settings.SUPERVISOR.replace("http", "ws", 1) + "/core/websocket"
    with connect(address, open_timeout=10, close_timeout=2) as line:
        line.recv(timeout=10)
        line.send(json.dumps({"type": "auth", "access_token": homeassistant.token()}))
        if json.loads(line.recv(timeout=10)).get("type") != "auth_ok":
            raise RuntimeError("Home Assistant did not let the app in")
        for number, (kind, calendar, data) in enumerate(wanted, 1):
            line.send(json.dumps({
                "id": number, "type": f"calendar/event/{kind}", "entity_id": calendar, **data,
            }))
            answer = json.loads(line.recv(timeout=20))
            if not answer.get("success"):
                raise RuntimeError(f"Home Assistant refused: {(answer.get('error') or {}).get('message')}")


def _copy_shared():
    """Shared events also go in everybody's own calendar. The app's page tries again every minute."""
    import calendar_sync

    try:
        calendar_sync.sync()
    except Exception as exc:
        log.warning("Shared events could not be copied yet: %s", type(exc).__name__)


def _moment(value, zone):
    """A start or end from Home Assistant, as a date or a local time."""
    if value.get("date"):
        return date.fromisoformat(value["date"])
    return datetime.fromisoformat(value["dateTime"]).astimezone(zone)


def everything(start, end):
    """What this person may see between two local times. Copies of shared events are left out."""
    import calendar_sync

    found = []
    for calendar, whose in books():
        for entry in entries(start, end, calendar):
            if whose == "shared" or not calendar_sync.MARK.search(entry.get("description") or ""):
                found.append({**entry, "calendar": calendar, "whose": whose})
    return sorted(found, key=_order)


def _order(entry):
    first = entry["first"]
    return f"{first:%Y-%m-%d}", isinstance(first, datetime), str(first)


def entries(start, end, calendar):
    """What is in one calendar between two local times."""
    answer = httpx.get(
        f"{settings.SUPERVISOR}/core/api/calendars/{calendar}",
        params={"start": start.isoformat(), "end": end.isoformat()},
        headers={"Authorization": f"Bearer {homeassistant.token()}"}, timeout=15,
    )
    if answer.status_code >= 400:
        raise RuntimeError(f"The calendar {calendar} could not be read ({answer.status_code})")
    found = []
    for row in answer.json():
        first, last = _moment(row["start"], start.tzinfo), _moment(row["end"], start.tzinfo)
        name = f"{calendar}|{row.get('uid')}|{row.get('recurrence_id') or ''}"
        found.append({**row, "first": first, "last": last, "id": hashlib.sha256(name.encode()).hexdigest()[:6]})
    return sorted(found, key=_order)


def shown(entry, today):
    """An entry in words, so that nobody has to work out a weekday."""
    first, last = entry["first"], entry["last"]
    if isinstance(first, datetime):
        when = f"{spelled(first.date(), today)}, {first:%H:%M}"
        length = last - first
        if length > timedelta(minutes=5):
            when += f" to {last:%H:%M}" if first.date() == last.date() else f" to {spelled(last.date(), today)}, {last:%H:%M}"
    else:
        when = f"{spelled(first, today)}, all day"
        if last - first > timedelta(days=1):
            when += f", to {spelled(last - timedelta(days=1), today)}"
    more = {"place": entry.get("location"), "notes": entry.get("description")}
    row = {"id": entry["id"], "title": entry.get("summary"), "when": when, "whose": entry["whose"], **{k: v for k, v in more.items() if v}}
    if entry.get("rrule"):
        row["repeats"] = next(
            (k for k, v in REPEATS.items() if re.sub(r";BYDAY=\w\w$", "", entry["rrule"]) == v), entry["rrule"],
        )
    return row


def _midnight(day, now):
    return datetime(day.year, day.month, day.day, tzinfo=now.tzinfo)


def _find(wanted, now):
    start = _midnight(now.date() - timedelta(days=1), now)
    for entry in everything(start, start + timedelta(days=AHEAD)):
        if entry["id"] == str(wanted).strip():
            return entry
    raise Ask("There is no entry with that id. Use calendar_look first, and the id it gives")


def _event(title, first, last, place="", notes=""):
    """An entry as Home Assistant takes it. A time without a zone is the home's own."""
    plain = lambda t: t.strftime("%Y-%m-%dT%H:%M:00") if isinstance(t, datetime) else t.isoformat()
    event = {"summary": title, "dtstart": plain(first), "dtend": plain(last)}
    return event | {k: v for k, v in (("location", place), ("description", notes)) if v}


class CalendarTool(HomeTool):
    timeout = 45

    def run(self, **params):
        try:
            words = self.work(clock.now(), **params)
        except Ask as question:
            return False, f"Nothing was changed. {question}"
        return True, json.dumps(words, ensure_ascii=False)


@ToolRegistry.register("calendar_look")
class CalendarLook(CalendarTool):
    tool_id = name = "calendar_look"
    about = (
        "What is in the calendar: this person's own appointments, events and reminders, the shared"
        " ones, and the tasks that are due. Use it every time"
        " someone asks what is happening, what they have on, or when something is. Also gives the"
        " id that is needed to change or remove an entry."
    )
    properties = {
        "when": _text(
            "The day or days, in the person's own words: today, tomorrow, friday, 3 january, this"
            " week, next week, this weekend, this month, next month. Leave it out for the coming 30 days, or to look for a title."
        ),
        "title": _text("A word of the title, to find one entry within the next year"),
    }

    def work(self, now, when="", title=""):
        today = now.date()
        words = str(when or "").lower().strip()
        monday = today - timedelta(days=today.weekday())
        first_of_next = (today.replace(day=1) + timedelta(days=32)).replace(day=1)
        if not words:
            first, days = today, AHEAD if title else 30
        elif "weekend" in words:
            first = monday + timedelta(days=12 if "next" in words else 5)
            days = 2
        elif re.search(r"\bnext week\b", words):
            first, days = monday + timedelta(days=7), 7
        elif re.search(r"\b(?:this|the) week\b|^week$", words):
            first, days = today, (monday + timedelta(days=7) - today).days
        elif "next month" in words:
            first = first_of_next
            days = ((first + timedelta(days=32)).replace(day=1) - first).days
        elif "month" in words:
            first, days = today, (first_of_next - today).days
        else:
            first, days = the_day(words, today, looking=True), 1
        start = _midnight(first, now)
        found = everything(start, _midnight(first + timedelta(days=days), now))
        if title:
            looked = [w for w in re.findall(r"\w+", str(title).lower()) if len(w) > 2] or [str(title).lower()]
            found = [e for e in found if any(w in str(e.get("summary")).lower() for w in looked)]
        last = first + timedelta(days=days - 1)
        tasks = []
        if settings.shared_tasks() and not title:
            import task_tools

            tasks = task_tools.due_by(last, today)
        return {
            **({"tasks_due": tasks} if tasks else {}),
            "looked_at": spelled(first, today) + (f" to {spelled(last, today)}" if days > 1 else ""),
            "entries": [shown(e, today) for e in found[:40]] or "Nothing",
            **({"not_shown": len(found) - 40} if len(found) > 40 else {}),
        }


@ToolRegistry.register("calendar_add")
class CalendarAdd(CalendarTool):
    tool_id = name = "calendar_add"
    about = (
        "Put something in the person's own calendar, or in the shared one: an appointment, an event, a birthday or a reminder."
        " A reminder is sent to the phone when it is due. Pass the day as the person said it, and"
        " never make up a day or a time: leave out what they did not say, and this tool tells you"
        " what to ask."
    )
    properties = {
        "kind": {
            "type": "string", "enum": ["reminder", "appointment", "whole_day"],
            "description": (
                "reminder: they want to be reminded of something. appointment: something at a"
                " time, such as the dentist or a meeting. whole_day: a birthday, holiday or"
                " anything without a time."
            ),
        },
        "title": _text("What it is, such as Dentist or Take the bins out. No date or time in it."),
        "day": _text(
            "The day in the person's own words, such as today, tomorrow, wednesday, next friday or"
            " 3 january. Do not work out a date. Leave it out if they gave none."
        ),
        "time": _text("The time they said, in 24 hours, such as 14:30. Leave it out if they gave none."),
        "in_minutes": {"type": "integer", "description": "For a reminder such as in ten minutes (10) or in 2 hours (120), instead of a day and time"},
        "minutes_long": {"type": "integer", "description": "How long it lasts, only if they said so"},
        "repeat": {"type": "string", "enum": list(REPEATS), "description": "Only for something that repeats"},
        "whose": household.WHOSE,
        "place": _text("Where it is, if they said so"),
        "notes": _text("Anything else they want kept with it"),
    }
    required = ("kind", "title")

    def plan(self, now, kind, title, day="", time="", in_minutes=None, minutes_long=None, repeat="", place="", notes="", whose=""):
        today, title = now.date(), " ".join(str(title).split())
        if not title:
            raise Ask("Ask what it is for")
        if repeat and repeat not in REPEATS:
            raise Ask(f"repeat has to be one of {', '.join(REPEATS)}")
        timed = in_minutes or (time and kind != "whole_day")
        day = day or ("" if in_minutes else day_said(today))
        if timed and not _time_given():
            if kind == "appointment":
                raise Ask("The person gave no time. Do not make one up: ask them what time it is")
            timed, time = False, ""  # a reminder for that day
        if in_minutes:
            first = (now + timedelta(minutes=max(1, int(in_minutes)))).replace(second=0, microsecond=0)
        elif timed:
            hour, minute = the_time(time)
            if day:
                chosen = checked_day(day, today)
            elif kind == "appointment" and not repeat:
                raise Ask("The person gave no day. Ask them which day it is")
            else:
                chosen = today
            first = _midnight(chosen, now).replace(hour=hour, minute=minute)
            if first <= now and not day:
                first = _midnight(chosen + timedelta(days=1), now).replace(hour=hour, minute=minute)
            if first <= now:
                raise Ask(f"{first:%H:%M} on {spelled(chosen, today)} has already passed. Ask which day or time they mean")
        else:
            if kind == "appointment":
                raise Ask("An appointment needs a time. Ask them what time it is")
            if not day:
                raise Ask("The person gave no day or time. Ask them when")
            first = checked_day(day, today)
            if first < today:
                raise Ask(f"{spelled(first, today)} has already passed. Ask which day they mean")
            if kind == "reminder" and first == today and now.hour >= 8:
                raise Ask("Ask them what time today they want to be reminded")
        if isinstance(first, datetime):
            last = first + timedelta(minutes=max(1, int(minutes_long or (5 if kind == "reminder" else 60))))
        else:
            last = first + timedelta(days=1)
        event = _event(title, first, last, place, notes)
        if repeat:
            rule = REPEATS[repeat]
            if repeat == "weekdays" and first.weekday() > 4:
                raise Ask("That first day is in a weekend. Ask from which weekday it should start")
            if repeat in ("weekly", "fortnightly"):
                rule += f";BYDAY={DAYS[first.weekday()][:2].upper()}"
            event["rrule"] = rule
        said_now, before, _ = _spoken()
        own = household.my_calendar()
        shared = household.is_shared(whose, said_now, before, bool(own))
        entry = {"id": "", "whose": "shared" if shared else "only you", "summary": title, "first": first, "last": last, "location": place, "description": notes, "rrule": event.get("rrule")}
        row = shown(entry, today)
        row.pop("id")
        row["phone"] = "A notification comes " + (
            "when it starts" if isinstance(first, datetime) else "at 08:00 that day")
        return (settings.calendar() if shared else own), event, {"added": row}

    def work(self, now, **params):
        calendar, event, words = self.plan(now, **params)
        _command("create", calendar, event=event)
        if calendar == settings.calendar():
            _copy_shared()
        return words


@ToolRegistry.register("calendar_change")
class CalendarChange(CalendarTool):
    tool_id = name = "calendar_change"
    about = (
        "Move an entry of the calendar, or change its title, length, place or notes. Use"
        " calendar_look first for its id. Pass only what changes. Of something that repeats, it"
        " changes that one time only."
    )
    properties = {
        "id": _text("The entry's id from calendar_look"),
        "day": _text("The new day, in the person's own words. Leave it out to keep the day."),
        "time": _text("The new time in 24 hours, such as 16:00. Leave it out to keep the time."),
        "minutes_long": {"type": "integer", "description": "The new length"},
        "title": _text("The new title"), "place": _text("The new place"), "notes": _text("The new notes"),
        "whose": {"type": "string", "enum": ["mine", "shared"], "description": "Only to move it to the other calendar"},
    }
    required = ("id",)

    def plan(self, now, id, day="", time="", minutes_long=None, title="", place="", notes="", whose=""):
        today, entry = now.date(), _find(id, now)
        first, length = entry["first"], entry["last"] - entry["first"]
        if day:
            chosen = checked_day(day, today)
            first = first.replace(year=chosen.year, month=chosen.month, day=chosen.day)
        if time:
            if not _time_given():
                raise Ask("The person gave no time. Do not make one up: ask them, or leave the time as it is")
            hour, minute = the_time(time)
            if not isinstance(first, datetime):
                first, length = _midnight(first, now), timedelta(hours=1)
            first = first.replace(hour=hour, minute=minute)
        if minutes_long and isinstance(first, datetime):
            length = timedelta(minutes=max(1, int(minutes_long)))
        if (day or time) and (first <= now if isinstance(first, datetime) else first < today):
            raise Ask("That has already passed. Ask which day or time they mean")
        new = {
            **entry, "first": first, "last": first + length, "summary": title or entry.get("summary"),
            "location": place or entry.get("location"), "description": notes or entry.get("description"),
        }
        event = _event(new["summary"], first, first + length, new["location"], new["description"])
        which = {"uid": entry["uid"]}
        if entry.get("recurrence_id"):
            which["recurrence_id"] = entry["recurrence_id"]
        place = {"mine": household.my_calendar(), "shared": settings.calendar()}.get(whose) or entry["calendar"]
        if place == entry["calendar"]:
            steps = [("update", place, {**which, "event": event})]
        elif entry.get("rrule") or entry.get("recurrence_id"):
            raise Ask("This repeats, so it cannot be moved to another calendar. Offer to remove it and add it there")
        else:
            steps = [("create", place, {"event": event}), ("delete", entry["calendar"], which)]
            new["whose"] = "shared" if place == settings.calendar() else "only you"
        before, after = shown(entry, today), shown(new, today)
        after.pop("id")
        return steps, {"was": before["when"], "now": after}

    def work(self, now, **params):
        steps, words = self.plan(now, **params)
        _commands(steps)
        if any(calendar == settings.calendar() for _, calendar, _ in steps):
            _copy_shared()
        return words


@ToolRegistry.register("calendar_remove")
class CalendarRemove(CalendarTool):
    tool_id = name = "calendar_remove"
    about = (
        "Remove one entry from the calendar, only when the person asks for that. It cannot be"
        " undone. Use calendar_look first for its id. If several entries could be meant, ask which."
    )
    properties = {
        "id": _text("The entry's id from calendar_look"),
        "every_time": {
            "type": "boolean",
            "description": "For something that repeats: true removes every time, false only this one. If they did not say, leave it out.",
        },
    }
    required = ("id",)

    def plan(self, now, id, every_time=None):
        entry = _find(id, now)
        which = {"uid": entry["uid"]}
        row = shown(entry, now.date())
        if entry.get("rrule") or entry.get("recurrence_id"):
            if every_time is None:
                raise Ask("This repeats. Ask whether to remove only that one, or every time")
            if not every_time:
                which["recurrence_id"] = entry["recurrence_id"]
            row["removed"] = "every time" if every_time else "only this one"
        return entry["calendar"], which, {"removed": row}

    def work(self, now, **params):
        calendar, which, words = self.plan(now, **params)
        _command("delete", calendar, **which)
        if calendar == settings.calendar():
            _copy_shared()
        return words


TOOLS = ("calendar_look", "calendar_add", "calendar_change", "calendar_remove")
