"""Whose calendar and to-do list is whose. What is personal is only ever shown to that person."""

import json
import re

import settings
from person import asking

# Words that show that something is meant for more than the person asking
TOGETHER = r"we|we're|we've|we'll|us|our|ours|both|shared?|sharing|everyone|everybody|family|together"


def _entry():
    name = asking.get().name.strip().lower()
    first = name.split(" ")[0]
    return next((e for e in settings.household() if name and (name in e[0] or first in e[0])), None)


def my_calendar():
    found = _entry()
    return found[1] if found else ""


def my_tasks():
    found = _entry()
    return found[2] if found else ""


def of_somebody_else(args):
    """Whether a call names a personal calendar or list of another person."""
    mine = _entry()
    words = json.dumps(args, default=str)
    return any(
        re.search(rf"\b{re.escape(entity)}\b", words)
        for entry in settings.household() if entry is not mine and entry != mine for entity in entry[1:]
    )


def names_an_entity(args):
    data = args.get("data") if isinstance(args.get("data"), dict) else {}
    return bool(args.get("entity_id") or data.get("entity_id"))


def is_a_task_list(args):
    words = json.dumps(args, default=str)
    return any(e in words for e in [settings.shared_tasks(), *(h[2] for h in settings.household())])


def is_shared(whose, now, before, has_own):
    """Whether something new is for everybody. Private unless the person's own words say otherwise."""
    if not has_own:
        return True
    names = "|".join(re.escape(n) for entry in settings.household() for n in entry[0])
    said = f"{now}\n{before if '?' in before else ''}"
    if whose == "mine":
        return False
    if whose == "shared":
        return bool(re.search(rf"\b(?:{TOGETHER}|house|home|household|{names})\b", said, re.I))
    return bool(re.search(rf"\b(?:{TOGETHER})\b", now, re.I))


WHOSE = {
    "type": "string", "enum": ["mine", "shared"],
    "description": (
        "mine: private to the person asking. shared: for everybody at home, when they say we, us,"
        " our, both or shared, or name the other person. If unsure, use mine."
    ),
}
