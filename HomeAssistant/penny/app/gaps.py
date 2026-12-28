"""What the assistant could not do, kept as a to-do list in Home Assistant.

The assistant puts things on it itself. As a model can forget to, every answer that sounds like
"I can't" is also looked at afterwards. Practice then tries what is on the list again, and ticks
off what works by then. Everyone at home can open the list, so nothing personal goes on it.
"""

import hashlib
import json
import logging
import re
import threading
import time

from openjarvis.core.registry import ToolRegistry
from openjarvis.core.types import Message, Role

import clock
import homeassistant
import settings
import store
from calendar_tools import Ask, CalendarTool
from tools import _text

log = logging.getLogger("gaps")
SOUNDS_LIKE = re.compile(
    r"\b(?:sorry|apologi[sz]e|apologies|afraid|unfortunately|unable|cannot|can not|not able|no way|not possible"
    r"|can only|only have|no access|isn't (?:a|any)|there's no|there is no)\b"
    r"|\b(?:ca|could|do|does|did|wo|have|has)n't\b", re.I,
)
LISTED = re.compile(  # "I've added it to my list of things I can't do yet"
    r"\b(?:add(?:ed|ing)?|put|pop(?:ped)?|noted|it's|it is|that's|that is|now) (?!already)[^.!?\n]{0,120}?"
    r"\b(?:list of (?:the )?(?:things|stuff)?\s?(?:that )?(?:i|we) (?:can't|cannot|can not)|can't[ -]do[\w\"' -]{0,12}list"
    r"|(?:on|to|in) my (?:little |own |to-do )?list)\b", re.I,
)
AGAIN_AFTER = 7 * 86400  # seconds until something is tried again although nothing changed
TRIES = 5  # things tried again in one night
LOOK_BACK = 40  # older answers looked at in one go
_lock = threading.Lock()


def items():
    entity = settings.cannot_do_list()
    answer = homeassistant.act(
        "todo", "get_items", {"entity_id": entity, "status": ["needs_action", "completed"]}, answers=True,
    )
    return (answer or {}).get(entity, {}).get("items", [])


def waiting():
    return [i for i in items() if i["status"] != "completed"]


def _change(uid, **more):
    homeassistant.act("todo", "update_item", {"entity_id": settings.cannot_do_list(), "item": uid, **more})


def _plain(words):
    return " ".join(re.findall(r"\w+", str(words).lower()))


def _ask(engine, model, question):
    answer = engine.generate(
        [Message(role=Role.USER, content=question)], model=model, temperature=0, max_tokens=2000,
    )
    found = re.search(r"\{.*\}", answer["content"], re.S)
    found = json.loads(found[0]) if found else None
    if not isinstance(found, dict):
        raise ValueError("The model did not answer as asked")
    return found


def _same(title, every, engine, model):
    """The entry that is about the same thing, if there is one."""
    for item in every:
        if _plain(item["summary"]) == _plain(title):
            return item
    if not every:
        return None
    try:
        rows = "\n".join(f"{n}. {i['summary']}" for n, i in enumerate(every, 1))
        number = _ask(engine, model, (
            "A home assistant keeps a list of things it cannot do yet. Is the new entry the same thing as one"
            " that is on the list, in other words? The same thing in another room, or with another device, is"
            f" not the same.\n\nThe list:\n{rows}\n\nNew entry: {title}\n\n"
            'Reply with JSON only: {"same": the number, or null}'
        )).get("same")
        return every[int(number) - 1] if number and 1 <= int(number) <= len(every) else None
    except Exception as exc:  # twice on the list is better than not at all
        log.info("The list could not be compared: %s", type(exc).__name__)
        return None


def _today():
    now = clock.now()
    return f"{now.day} {now:%B %Y}"


def add(title, missing, engine, model):
    """Put something on the list, or count it again. Returns the entry's id, title and whether it is new."""
    title = " ".join(str(title).split()).rstrip(".")[:120]
    missing = " ".join(str(missing or "").split())[:300]
    if not title:
        raise Ask("Say in a few words what could not be done")
    with _lock:
        same = _same(title, items(), engine, model)
        if same:
            notes = same.get("description") or ""
            times = re.search(r"^Asked (\d+) times", notes, re.M)
            line = f"Asked {int(times[1]) + 1 if times else 2} times, last on {_today()}"
            rest = [n for n in notes.splitlines() if n and not re.match(r"Asked |Works since", n)]
            _change(same["uid"], status="needs_action", description="\n".join([*rest, line]))
            return same["uid"], same["summary"], False
        notes = ([f"Missing: {missing}"] if missing else []) + [f"Asked on {_today()}"]
        homeassistant.act("todo", "add_item", {
            "entity_id": settings.cannot_do_list(), "item": title, "description": "\n".join(notes),
        })
        made = next((i for i in reversed(items()) if i["summary"] == title), None)
        if not made:
            raise RuntimeError("Home Assistant did not keep it")
        return made["uid"], title, True


def done(uid, words):
    item = next((i for i in items() if i["uid"] == uid), None)
    if item and item["status"] != "completed":
        notes = [n for n in (item.get("description") or "").splitlines() if n]
        _change(uid, status="completed", description="\n".join([*notes, words]))


# Looking at answers afterwards


def _note(run_id, uid):
    store.change("INSERT OR REPLACE INTO gaps (run_id,uid,at,strict) VALUES (?,?,?,1)", run_id, uid, time.time())


def _steps(steps):
    return "\n".join(
        f"{s['tool']} {json.dumps(s['args'])} -> {'' if s['ok'] else 'FAILED '}{s['result'][:500]}" for s in steps
    ) or "(none)"


def _talk(run):
    before = "\n".join(f"{m['role']}: {m['content']}" for m in run["history"][-6:])
    return (f"Earlier in the chat:\n{before}\n\n" if before else "") + f"The person's request:\n{run['request']}"


def abilities():
    """What the assistant can do now, in words, as the names of its tools say too little."""
    can = [
        "read and switch the devices and sensors that are in Home Assistant, but only for what those can tell or do"
        " (lights, heaters, fans, switches, covers, TVs, speakers, scripts and scenes)",
        "remember facts about people and the home, on later days too",
    ]
    more = (
        (settings.calendar(), "add, change, look up and remove calendar entries and reminders"),
        (settings.shared_tasks(), "keep to-do lists"),
        (True, "tell somebody when a device changes or when there is movement"),
        (settings.motion_rooms(), "see when there was movement, only in: " + ", ".join(settings.motion_rooms() or [])),
        (settings.music_speakers(), "search for music and videos, also on YouTube and SoundCloud, and play their sound on the speakers in the rooms"),
        (settings.music_speakers() and settings.music_url(),
         "create, rename and delete playlists, and add and remove songs, also the one that is playing"),
        (settings.tv_app(), "put live TV channels on, and read the TV guide"),
        (settings.silo_url(), "find films and series in the home's library, say what was added last, and play them on a TV"),
        (settings.tv_rooms(), "see what a TV showed, and carry on with it on another TV"),
        (settings.pc_name(), "search YouTube, play it on the PC, and turn the PC on and off"),
        (settings.door_cameras(), "look who is at the front door, but not tell who somebody is"),
        (settings.outside_cameras(), "look and say which people, cars and things are at: "
         + ", ".join(settings.outside_cameras()) + ", but not tell who somebody is"),
        (settings.weather(), "tell the weather and the forecast at home, and send it every morning"),
        (True, "tell how much power each plug and meter that measures it uses now"),
        (True, "tell which rooms are on which floor"),
        (True, "speak first, in the Penny app on a person's phone, about something they asked to be told"),
        (settings.OPTIONS.get("phones"), "set alarm clocks that ring on a person's phone"),
        (True, "check what is still on when somebody goes out" + (", and turn the heating down while everybody is away" if settings.heating_mode() else "")),
    )
    return "\n".join(f"- {c}" for c in [*can, *(words for on, words in more if on)])


KINDS = """done: it did or answered what was asked
asked: it asked the person something, or wanted a yes first
off: a device, server or service was switched off, busy or not reachable, or an error passed
not_found: a title, song, episode, name, reminder or appointment was not found
which_device: it did not find a device by the name the person used, which may have another name
private: it belongs to somebody else, or is not allowed
unclear: the request was unfinished, not understood, chat, or about the assistant itself
missed: one of the abilities does exactly this, but it was not used, or was only added later
lacks: it says that it cannot do, see or know this, as there is no sensor, device, tool or source for it"""
EXAMPLES = """- It knows that the washing machine runs, but not how long it still takes: lacks. A sensor for that is missing.
- It cannot tell if somebody is in a room, as there is no motion sensor there: lacks.
- It cannot get the news, the traffic or make something ring: lacks, unless an ability says so.
- It cannot add a song to a playlist, while the abilities say that it can: missed."""


def judge(run, engine, why=None):
    """Whether an answer shows something that is missing. Returns its title and what is missing, or None."""
    why = [] if why is None else why  # the reasons, for whoever wants to see them
    model = settings.chat_model()  # a free model for learning can be too busy to answer
    found = _ask(engine, model, (
        "Below are a request to a home assistant and its answer. Say which kind of answer it is.\n\n"
        f"What the assistant can do now:\n{abilities()}\n\nThe kinds:\n{KINDS}\n\nExamples:\n{EXAMPLES}\n\n{_talk(run)}\n\n"
        f"Steps:\n{_steps(run['steps'])}\n\nAnswer:\n{run['reply']}\n\n"
        'Reply with JSON only: {"why": "one short sentence", "kind": "one of the kinds", "title": "only for'
        " lacks: what it should be able to do, in at most ten words that make sense on their own, starting with"
        ' a verb, such as Tell how long the washing machine has left", "missing": "only for lacks: what would'
        ' have to be added, in one short sentence"}. Name no person, and nothing private such as an appointment.'
    ))
    title = " ".join(str(found.get("title") or "").split())
    why.append(f"{found.get('kind')}: {found.get('why')}")
    if found.get("kind") != "lacks" or not title:
        return None
    again = _ask(engine, model, (
        f"What a home assistant can do now:\n{abilities()}\n\nThis is about to go on a list of what somebody"
        f" could add to it: \u201c{title}\u201d. What would be missing: {found.get('missing')}\n\nDoes it belong"
        " there? Say false only when an ability above already does exactly this, when it would show what is"
        ' private to somebody else, when it is about finding or naming devices, or when nobody could tell what to build. Otherwise say true.\nReply with JSON only: {"why": "one short sentence",'
        ' "wish": true or false}'
    ))
    why.append(f"{again.get('wish')}: {again.get('why')}")
    return (title, str(found.get("missing") or "")) if again.get("wish") is True else None


def look_at(run, engine):
    """Put what a request lacked on the list. It is only noted as looked at when that worked."""
    told = next((s for s in run["steps"] if s["tool"] == "cannot_do_add" and s["ok"]), None)
    if told:
        title = json.loads(told["result"]).get("on_the_list")
        uid = next((i["uid"] for i in items() if i["summary"] == title), "")
    else:
        lacks = judge(run, engine)
        uid = add(*lacks, engine, settings.chat_model())[0] if lacks else ""
    _note(run["id"], uid)
    return bool(uid)


def suspect(run):
    if run["steps"] and all(c["tool"] in ("cannot_do_look", "cannot_do_done") for c in run["steps"]):
        return False  # it only read out the list
    words = run["reply"].replace("\u2019", "'")
    return bool(SOUNDS_LIKE.search(words) or LISTED.search(words)) or any(
        s["tool"] == "cannot_do_add" and s["ok"] for s in run["steps"]
    )


def _engine():
    """The chat model costs next to nothing here, and must not use up the day's requests for learning."""
    from openrouter import OpenRouterEngine

    return OpenRouterEngine(kind="chat")


def afterwards(run):
    """Look at an answer that was just given, without keeping anyone waiting."""
    if not settings.cannot_do_list() or not suspect(run):
        return

    def work():
        try:
            look_at(run, _engine())
        except Exception as exc:  # practice looks at it again tonight
            log.warning("Request %s could not be looked at: %s", run["id"], type(exc).__name__)

    threading.Thread(target=work, daemon=True).start()


def unseen():
    """Answers that sound like "I can't" and were not looked at, oldest first."""
    if not settings.cannot_do_list():
        return []
    known = {r["run_id"] for r in store.query("SELECT run_id FROM gaps")}
    return [r for r in reversed(store.runs(500)) if r["id"] not in known and suspect(r)]


def catch_up(engine):
    """Look at the answers that were missed. Returns how many were looked at, and found lacking."""
    looked = found = 0
    for run in unseen()[-LOOK_BACK:]:
        try:
            found += look_at(run, engine)
            looked += 1
        except Exception as exc:
            if getattr(engine, "stopped", None):
                break
            log.warning("Request %s could not be looked at: %s", run["id"], type(exc).__name__)
    return looked, found


# Trying again


def ability(version):
    """Changes when the assistant gets other tools or instructions."""
    return hashlib.sha256(json.dumps([settings.all_tools(), version]).encode()).hexdigest()[:12]


def open_runs():
    """The newest request behind each thing that is still on the list."""
    if not settings.cannot_do_list():
        return []
    still = {i["uid"] for i in waiting()}
    rows = [r for r in store.query("SELECT * FROM gaps WHERE uid<>'' ORDER BY run_id DESC") if r["uid"] in still]
    newest = {}
    for row in rows:
        newest.setdefault(row["uid"], row)
    by_id = {r["id"]: r for r in store.runs(store.KEEP_RUNS)}
    return [{**by_id[r["run_id"]], "gap": r} for r in newest.values() if r["run_id"] in by_id]


def works(practice, run, place):
    """Rehearse something from the list, and see whether the person would now get it."""
    tried = practice.rehearse(run, place)
    if not tried["ended"] or any(s["tool"] == "cannot_do_add" for s in tried["steps"]):
        return False
    return _ask(practice.engine, settings.chat_model(), (
        "A home assistant could not do the request below before. It was tried again: its actions were only"
        " pretended, but what it read is real. Decide whether the person now really gets what they asked for."
        " Saying that it cannot, giving something else instead, or an answer that the steps do not show, is"
        f" false. If you are unsure, say false.\n\n{_talk(run)}\n\nSteps:\n{_steps(tried['steps'])}\n\n"
        f"Answer:\n{tried['reply']}\n\n"
        'Reply with JSON only: {"gets_it": true or false}'
    )).get("gets_it") is True


def try_again(practice, version, place, only=None):
    """Tick off what works by now. Things are tried again when something changed, or after a week."""
    now, able = time.time(), ability(version)
    due = [
        r for r in open_runs()
        if (r["id"] == only if only else r["gap"]["able"] != able or now - (r["gap"]["tried"] or 0) > AGAIN_AFTER)
    ]
    due.sort(key=lambda r: r["gap"]["tried"] or 0)
    ticked = []
    for run in due[:TRIES]:
        if works(practice, run, place):
            done(run["gap"]["uid"], f"Works since {_today()}")
            ticked.append(run["id"])
        store.change("UPDATE gaps SET tried=?, able=? WHERE run_id=?", now, able, run["id"])
    return ticked


# The tools


@ToolRegistry.register("cannot_do_add")
class CannotDoAdd(CalendarTool):
    tool_id = name = "cannot_do_add"
    about = (
        "Put something on the list of things you cannot do yet, so that it can be added. Call it before you"
        " tell the person that you cannot do or find out something because there is no tool, sensor or device"
        " for it, once you have looked. Also when they ask you to put something on that list. Not when a"
        " device is off, a title was not found, or they have to choose or agree first."
    )
    properties = {
        "what": _text(
            "What you should be able to do, in at most ten words that make sense on their own, such as Tell"
            " how long the washing machine has left. No names of people, and nothing private."
        ),
        "missing": _text("What would have to be added, as far as you could see, such as a sensor for the time left"),
    }
    required = ("what", "missing")

    def work(self, now, what, missing=""):
        from openrouter import OpenRouterEngine

        _, title, new = add(what, missing, OpenRouterEngine(), settings.chat_model())
        return {"on_the_list": title, "was_already_on_it": not new}


@ToolRegistry.register("cannot_do_look")
class CannotDoLook(CalendarTool):
    tool_id = name = "cannot_do_look"
    about = "The list of things you cannot do yet, and what you have learnt to do since. Only for questions about that list: it may be out of date, so never answer another question from it."
    properties = {}

    def work(self, now, **_):
        every = items()
        return {
            "cannot_do_yet": [
                {"what": i["summary"], "notes": i.get("description") or ""} for i in every if i["status"] != "completed"
            ][:60] or "Nothing",
            "can_do_since": [i["summary"] for i in every if i["status"] == "completed"][-20:],
        }


@ToolRegistry.register("cannot_do_done")
class CannotDoDone(CalendarTool):
    tool_id = name = "cannot_do_done"
    about = "Tick something off the list of things you cannot do yet, when the person says it works now or is not needed."
    properties = {"what": _text("Its exact title, from cannot_do_look")}
    required = ("what",)

    def work(self, now, what):
        same = [i for i in waiting() if _plain(i["summary"]) == _plain(what)]
        if len(same) != 1:
            raise Ask("There is no such title on the list. Use cannot_do_look first")
        done(same[0]["uid"], f"Ticked off on {_today()}")
        return {"ticked_off": same[0]["summary"]}
