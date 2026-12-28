"""Going out and coming home: what is still on, and whether the heating should go down.

The heating itself is a mode in Home Assistant, whose own automations know every radiator. This
only chooses the mode, and puts it back in time for somebody to come home to a warm house.
"""

import time
from datetime import timedelta

from openjarvis.core.registry import ToolRegistry

import homeassistant
import must_look
import routines
import settings
import store
from calendar_tools import Ask, CalendarTool, _spoken
from person import asking
from tools import _text

AWAY, HOME = "Away", "Home"
WORTH = 3  # hours out that are worth letting the house cool down for
WARM_UP = 60  # minutes before they are back
OFF = ("off", "idle", "standby", "closed", "inactive", "ready", "not_home", "paused", "unavailable", "unknown", "")


def set_mode(mode):
    """Choose the heating's mode, and make sure that it took."""
    entity = settings.heating_mode()
    homeassistant.act("input_select", "select_option", {"entity_id": entity, "option": mode})
    for _ in range(10):
        if (homeassistant.state(entity) or {}).get("state") == mode:
            return
        time.sleep(0.5)
    raise RuntimeError(f"The heating did not change to {mode}")


def still_on():
    """Lights that are on, and whatever else this home wants to have checked."""
    states = {s["entity_id"]: s for s in homeassistant.states()}
    lights = [
        str((s.get("attributes") or {}).get("friendly_name") or e)
        for e, s in states.items() if e.startswith("light.") and s["state"] == "on"
    ]
    rest = [
        {"what": name, "is": "open" if entity.startswith("binary_sensor.") and "door" in name.lower() else states[entity]["state"], "entity_id": entity}
        for name, entity in settings.check_when_leaving()
        if entity in states and states[entity]["state"].lower() not in OFF
    ]
    return {"lights": lights[:20] or "None are on", "other": rest or "Nothing"}


def others():
    """Where everybody else is, by name: home, out, or unknown."""
    me = asking.get().name.strip().lower()
    found = {}
    for name, entity in settings.people():
        if me and (name.lower() == me or name.lower() == me.split(" ")[0]):
            continue
        state = (homeassistant.state(entity) or {}).get("state")
        found[name] = "unknown" if state in (None, "unknown", "unavailable") else "home" if state == "home" else "out"
    return found


@ToolRegistry.register("leaving_home")
class LeavingHome(CalendarTool):
    tool_id = name = "leaving_home"
    about = (
        "Use this whenever somebody says that they are going out, leaving or going away. It lists"
        " what is still on at home, and turns the heating down when nobody is left and they are"
        " away long enough for it to be worth it. Leave hours and back_at out when they did not say."
    )
    properties = {
        "hours": {"type": "number", "description": "How many hours they will be away. 48 for two days."},
        "back_at": _text("Or when they are back, as a 24 hour time such as 18:00, within a day"),
        "nobody_left": {"type": "boolean", "description": "true only when the person said that nobody else stays at home"},
    }

    def plan(self, now, hours=None, back_at="", nobody_left=False):
        now_said, before, known = _spoken()
        if known is not None:  # a length or an empty house that the person never mentioned is a guess
            spoken = f"{now_said}\n{before}"
            if not must_look.LONG.search(spoken):
                hours, back_at = None, ""
            nobody_left = nobody_left and bool(must_look.EMPTY.search(now_said))
        if back_at:
            back = routines.next_time(routines.at(back_at), [], now)
        elif hours:
            back = now + timedelta(hours=max(0.0, min(float(hours), 24 * 60)))
        else:
            return None, {
                "still_on": still_on(),
                "heating": "Not decided yet. Ask for how long they will be out, and call this again with the answer",
            }
        long, answer = (back - now).total_seconds() / 3600, {"back": f"{back:%A %d %B %H:%M}"}
        answer["still_on"] = still_on()
        warm = None
        if settings.heating_mode():
            where = others()
            home = [n for n, w in where.items() if w == "home"]
            unsure = [n for n, w in where.items() if w == "unknown"]
            if home:
                answer["heating"] = f"Left as it is, as {' and '.join(home)} is at home"
            elif long < WORTH:
                answer["heating"] = f"Left as it is, as under {WORTH} hours is not worth letting the house cool down for"
            elif unsure and not nobody_left:
                answer["heating"] = (
                    f"Not changed yet. It is not known whether {' and '.join(unsure)} stays at home. Ask that, and if"
                    " nobody does, call this again with nobody_left true"
                )
            else:
                warm = back - timedelta(minutes=WARM_UP)
                answer["heating"] = f"Turned down now, and back to normal at {warm:%A %H:%M}, so that it is warm when they are back"
        return warm, answer

    def work(self, now, **params):
        warm, answer = self.plan(now, **params)
        if warm:
            set_mode(AWAY)
            store.change("DELETE FROM routines WHERE kind='heating'")
            routines.add(asking.get().id, "heating", f"{warm:%H:%M}", [], "", warm.timestamp())
        return answer


@ToolRegistry.register("home_again")
class HomeAgain(CalendarTool):
    tool_id = name = "home_again"
    about = "Put the heating back to normal, for when somebody is back or changed their mind about going out."

    def plan(self, now, **_):
        if not settings.heating_mode():
            raise Ask("The heating is not set up for this")
        return None, {"heating": "Back to its normal plan"}

    def work(self, now, **_):
        _, answer = self.plan(now)
        set_mode(HOME)
        store.change("DELETE FROM routines WHERE kind='heating'")
        return answer
