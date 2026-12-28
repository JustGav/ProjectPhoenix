"""The assistant's own tools: memory, skills, and waiting for a device."""

import json
import time

from openjarvis.core.registry import ToolRegistry
from openjarvis.core.types import ToolResult
from openjarvis.tools._stubs import BaseTool, ToolSpec

import harness
import homeassistant
import pictures
import settings
from memory_backend import HomeMemory
from person import asking

LONGEST_WAIT = 60


def _text(description):
    return {"type": "string", "description": description}


class HomeTool(BaseTool):
    is_local = True
    name = about = ""
    properties = {}
    required = ()
    timeout = 30

    @property
    def spec(self):
        return ToolSpec(
            name=self.name, description=self.about, category="home", timeout_seconds=self.timeout,
            parameters={
                "type": "object", "properties": self.properties, "required": list(self.required),
            },
        )

    def execute(self, **params):
        try:
            done, words = self.run(**params)
        except Exception as exc:
            done, words = False, f"{type(exc).__name__}: {exc}"
        return ToolResult(tool_name=self.name, content=words, success=done)


@ToolRegistry.register("remember")
class Remember(HomeTool):
    tool_id = name = "remember"
    about = (
        "Keep one lasting fact for future conversations: how the home is wired, what a name"
        " refers to, what someone prefers, or a correction. Write a full sentence that makes"
        " sense on its own, with entity ids or channel names. Never keep passwords, codes or"
        " passing states."
    )
    properties = {
        "fact": _text("The fact, as one full sentence. Name the person if it is about one."),
        "who": {
            "type": "string", "enum": ["me", "everyone"],
            "description": (
                "me: only for the person asking, such as who they are, which room is theirs, or"
                " what they like. everyone: true for the whole home, such as how a device is"
                " connected, or when they ask to share it. If unsure, use me."
            ),
        },
    }
    required = ("fact", "who")

    def run(self, fact, who="me"):
        person = asking.get()
        owner = "" if who == "everyone" else person.id
        same = HomeMemory().known(fact, owner) if owner or who == "everyone" else None
        if same:
            return False, (
                f"Nothing was saved: this is already kept, as number {same}. If the person just"
                " told you something else, call remember again with that, in a sentence of its own"
            )
        if who == "everyone":
            return True, f"Remembered for everyone, as number {HomeMemory().store(fact, source='chat')}"
        if not person.id:
            return False, "It is not known who is asking, so this can only be kept for everyone"
        number = HomeMemory().store(fact, source="chat", owner=person.id)
        return True, f"Remembered for {person.name} only, as number {number}"


@ToolRegistry.register("recall")
class Recall(HomeTool):
    tool_id = name = "recall"
    about = "Search long-term memory for what is known about the home and the person asking."
    properties = {"query": _text("What to look for")}
    required = ("query",)

    def run(self, query):
        found = HomeMemory().retrieve(query, top_k=8)
        rows = [
            {
                "number": r.metadata["id"], "fact": r.content,
                "for": "me" if r.metadata["personal"] else "everyone",
            }
            for r in found
        ]
        return True, json.dumps(rows) if rows else "Nothing is remembered yet"


@ToolRegistry.register("forget")
class Forget(HomeTool):
    tool_id = name = "forget"
    about = (
        "Remove a remembered fact that is wrong or no longer wanted. Use its number from recall."
    )
    properties = {"number": {"type": "integer", "description": "The fact's number"}}
    required = ("number",)

    def run(self, number):
        done = HomeMemory().forget(number)
        return done, "Forgotten" if done else "There is no fact with that number"


@ToolRegistry.register("load_skill")
class LoadSkill(HomeTool):
    tool_id = name = "load_skill"
    about = "Read the full steps of one of the skills listed in your instructions."
    properties = {"name": _text("The skill's name")}
    required = ("name",)

    def __init__(self, place=None):
        self.place = place

    def run(self, name):
        words = harness.skill(self.place or harness.current()[1], name)
        return words is not None, words or "There is no skill with that name"


def matches(state, wanted):
    """Whether a state is the wanted one. Without one, any state but off will do."""
    if wanted:
        return state in [w.strip() for w in str(wanted).split(",")]
    return state not in (None, "off", "unavailable", "unknown", "standby")


@ToolRegistry.register("wait_for_state")
class WaitForState(HomeTool):
    tool_id = name = "wait_for_state"
    about = (
        "Wait until a device is ready, instead of checking it again and again. Use it after"
        " turning on something that takes time to start, such as a TV."
    )
    properties = {
        "entity_id": _text("The entity to watch"),
        "state": _text(
            "The state to wait for, or several with commas. Leave it out to wait until the"
            " device is on and available."
        ),
        "seconds": {"type": "integer", "description": f"How long to wait, up to {LONGEST_WAIT}"},
    }
    required = ("entity_id",)
    timeout = LONGEST_WAIT + 15

    def run(self, entity_id, state="", seconds=30):
        end = time.monotonic() + max(1, min(int(seconds), LONGEST_WAIT))
        while True:
            now = homeassistant.state(entity_id)
            if now is None:
                return False, f"There is no entity called {entity_id}"
            if matches(now["state"], state):
                return True, json.dumps({"entity_id": entity_id, "state": now["state"]})
            if time.monotonic() >= end:
                return False, f"{entity_id} is still {now['state']}"
            time.sleep(1)


@ToolRegistry.register("look_at_front_door")
class LookAtFrontDoor(HomeTool):
    tool_id = name = "look_at_front_door"
    about = (
        "Look through the front door cameras now. Use it whenever someone asks who or what is at"
        " the door or outside the front, or wants to see it. Returns what can be seen. The"
        " pictures are added below your answer by themselves, so never write a link to one."
    )
    properties = {"question": _text("What the person wants to know, in their words")}
    timeout = 100

    def run(self, question=""):
        return True, json.dumps(pictures.front_door(question), ensure_ascii=False)


@ToolRegistry.register("look_outside")
class LookOutside(HomeTool):
    tool_id = name = "look_outside"
    timeout = 100

    @property
    def about(self):
        return (
            "Look through the cameras outside now, at one of these places: "
            f"{', '.join(settings.outside_cameras())}. For who or what is there, whether a car is home, or"
            " to see it. It describes people, and cannot tell who they are. The pictures are added below"
            " your answer by themselves, so never write a link to one."
        )

    properties = {"place": _text("The place"), "question": _text("What the person wants to know, in their words")}
    required = ("place",)

    def run(self, place, question=""):
        every = settings.outside_cameras()
        found = next((n for n in every if n.lower() in str(place).lower() or str(place).lower().strip() in n.lower()), None)
        if not found:
            return False, f"There is no camera for that place. There are for {', '.join(every)}"
        return True, json.dumps(pictures.look(every[found], question, f"the {found.lower()}"), ensure_ascii=False)
