"""Tasks: a private to-do list for each person, and a shared one."""

import hashlib
import json
import re
from datetime import date, datetime

from openjarvis.core.registry import ToolRegistry

import homeassistant
import household
import settings
from calendar_tools import Ask, CalendarTool, _spoken, checked_day, day_said, spelled
from tools import _text


def lists():
    """The lists this person may see, and what each is called in answers."""
    own = household.my_tasks()
    return ([(own, "only you")] if own else []) + [(settings.shared_tasks(), "shared")]


def tasks():
    found = []
    for entity, whose in lists():
        answer = homeassistant.act(
            "todo", "get_items", {"entity_id": entity, "status": ["needs_action", "completed"]}, answers=True,
        )
        for item in (answer or {}).get(entity, {}).get("items", []):
            name = hashlib.sha256(f"{entity}|{item.get('uid')}".encode()).hexdigest()[:6]
            found.append({**item, "entity": entity, "whose": whose, "id": name})
    return found


def due(task, today):
    """The day a task is due, or None."""
    value = task.get("due")
    if not value:
        return None
    return datetime.fromisoformat(value).date() if "T" in value or " " in value else date.fromisoformat(value)


def shown(task, today):
    row = {"id": task["id"], "task": task["summary"], "whose": task["whose"]}
    if when := due(task, today):
        row["due"] = spelled(when, today) + (" - overdue" if when < today and task["status"] != "completed" else "")
    if task.get("description"):
        row["notes"] = task["description"]
    if task["status"] == "completed":
        row["done"] = True
    return row


def due_by(last, today):
    """The open tasks that are due by a day, to go along with what is in the calendar."""
    return [shown(t, today) for t in tasks() if t["status"] != "completed" and (d := due(t, today)) and d <= last]


def _find(wanted):
    """A task by its id, or by its title when only one can be meant."""
    every, words = tasks(), str(wanted).strip().lower()
    for task in every:
        if task["id"] == words:
            return task
    same = [t for t in every if str(t["summary"]).lower() == words]
    still = [t for t in same if t["status"] != "completed"] or same
    if len(still) == 1:
        return still[0]
    raise Ask("There is no single task with that id. Use tasks_look first, and the id it gives")


def _do(steps):
    for service, data in steps:
        homeassistant.act("todo", service, data)


class TaskTool(CalendarTool):
    def work(self, now, **params):
        steps, words = self.plan(now, **params)
        _do(steps)
        return words


@ToolRegistry.register("tasks_look")
class TasksLook(CalendarTool):
    tool_id = name = "tasks_look"
    about = (
        "The to-do lists: this person's own tasks and the shared ones. Use it every time someone"
        " asks what they have to do, and name the tasks of both. Also before a task is ticked off, changed or removed."
    )
    properties = {
        "done": {"type": "boolean", "description": "true to see the tasks that are ticked off instead"},
    }

    def work(self, now, done=False, **_):
        # Always both lists: a model that asked for one said that there was nothing at all to do
        rows = [t for t in tasks() if (t["status"] == "completed") == bool(done)]
        return {"done" if done else "to_do": [shown(t, now.date()) for t in rows[:60]] or "Nothing"}


@ToolRegistry.register("task_add")
class TaskAdd(TaskTool):
    tool_id = name = "task_add"
    about = (
        "Put a task on a to-do list: something to get done, without a set time. For something that"
        " happens at a time, or that they want to be reminded of, use calendar_add instead."
    )
    properties = {
        "title": _text("What has to be done, such as Fix the tap"),
        "whose": household.WHOSE,
        "day": _text("The day it has to be done by, in the person's own words. Leave it out if they gave none."),
        "notes": _text("Anything else they want kept with it"),
    }
    required = ("title",)

    def plan(self, now, title, whose="", day="", notes=""):
        title, today = " ".join(str(title).split()), now.date()
        if not title:
            raise Ask("Ask what has to be done")
        said_now, before, _ = _spoken()
        own = household.my_tasks()
        shared = household.is_shared(whose, said_now, before, bool(own))
        entity = settings.shared_tasks() if shared else own
        if any(t["entity"] == entity and t["status"] != "completed" and t["summary"].lower() == title.lower() for t in tasks()):
            raise Ask("This is already on that list. Say so")
        data = {"entity_id": entity, "item": title}
        day = day or day_said(today)
        if day:
            data["due_date"] = checked_day(day, today).isoformat()
        if notes:
            data["description"] = notes
        row = shown({
            "id": "", "summary": title, "whose": "shared" if shared else "only you", "status": "needs_action",
            "due": data.get("due_date"), "description": notes,
        }, today)
        row.pop("id")
        return [("add_item", data)], {"added": row}


@ToolRegistry.register("task_change")
class TaskChange(TaskTool):
    tool_id = name = "task_change"
    about = (
        "Tick a task off when it is done, or open it again, or change its title, day or list."
        " Use tasks_look first for its id."
    )
    properties = {
        "id": _text("The task's id from tasks_look"),
        "done": {"type": "boolean", "description": "true when it is done, false to open it again"},
        "title": _text("The new title"),
        "day": _text("The new day it has to be done by, in the person's own words"),
        "whose": {"type": "string", "enum": ["mine", "shared"], "description": "Only to move it to the other list"},
    }
    required = ("id",)

    def plan(self, now, id, done=None, title="", day="", whose=""):
        today, task = now.date(), _find(id)
        change = {}
        if done is not None:
            change["status"] = "completed" if done else "needs_action"
        if title and title != task["summary"]:
            change["rename"] = title
        if day:
            change["due_date"] = checked_day(day, today).isoformat()
        after = {
            **task, "status": change.get("status", task["status"]), "summary": change.get("rename", task["summary"]),
            "due": change.get("due_date", task.get("due")),
        }
        own, shared = household.my_tasks(), settings.shared_tasks()
        place = {"mine": own, "shared": shared}.get(whose) or task["entity"]
        if place != task["entity"]:
            data = {"entity_id": place, "item": after["summary"]}
            if when := due(after, today):
                data["due_date"] = when.isoformat()
            if task.get("description"):
                data["description"] = task["description"]
            steps = [("add_item", data)]
            if after["status"] == "completed":
                steps.append(("update_item", {"entity_id": place, "item": after["summary"], "status": "completed"}))
            steps.append(("remove_item", {"entity_id": task["entity"], "item": [task["uid"]]}))
            after["whose"] = "shared" if place == shared else "only you"
        elif change:
            steps = [("update_item", {"entity_id": task["entity"], "item": task["uid"], **change})]
        else:
            raise Ask("Say what should change: done, title, day or whose")
        row = shown(after, today)
        row.pop("id")
        return steps, {"now": row}


@ToolRegistry.register("task_remove")
class TaskRemove(TaskTool):
    tool_id = name = "task_remove"
    about = (
        "Take a task off a list without it being done, only when the person asks for that. It"
        " cannot be undone. When it is done, tick it off with task_change instead."
    )
    properties = {"id": _text("The task's id from tasks_look")}
    required = ("id",)

    def plan(self, now, id):
        task = _find(id)
        row = shown(task, now.date())
        return [("remove_item", {"entity_id": task["entity"], "item": [task["uid"]]})], {"removed": row}
