"""Practice without touching the home: reads are real, and every action is only pretended.

The home is set back to how it was when the request was first made, as far as that run saw
it, so that practising "turn on the TV" at night starts with a TV that is off.
"""

import json

from openjarvis.core.types import ToolResult

import clock
import tools
from tools import HomeTool

READS = {
    "ha_search", "ha_get_state", "ha_get_history", "recall", "load_skill", "tv_find_channel",
    "tv_guide",
    "tv_players", "silo_search", "silo_browse", "silo_latest", "silo_episodes",
    "youtube_search", "watched_on_tv", "music_search", "music_now", "playlists_look",
    "calendar_look", "tasks_look", "rooms_look", "alerts_look", "weather_look", "power_look", "alarms_look", "cannot_do_look",
}
HOME_ACTIONS = {"ha_call_service", "tv_play", "tv_stop", "pc_play_youtube", "music_play",
                "music_stop", "pc_sound_in_room", "line_up_on_tv", "pc_power",
                "calendar_add", "calendar_change", "calendar_remove",
                "task_add", "task_change", "task_remove",
                "alert_add", "alert_remove", "alarm_set", "alarm_remove", "morning_weather",
                "leaving_home", "home_again",
                "playlist_create", "playlist_add", "playlist_remove_songs", "playlist_change",
                "playlist_delete"}
ACTIONS = HOME_ACTIONS | {
    "remember", "forget", "look_at_front_door", "look_outside", "cannot_do_add", "cannot_do_done",
}
AFTER = {
    "turn_on": "on", "turn_off": "off", "open_cover": "open", "close_cover": "closed",
    "lock": "locked", "unlock": "unlocked", "media_play": "playing", "play_media": "playing",
    "media_pause": "paused", "media_stop": "idle", "start": "cleaning", "return_to_base": "docked",
}


def entities(args):
    """The entity ids that a service call is for."""
    data = args.get("data") if isinstance(args.get("data"), dict) else {}
    found = args.get("entity_id") or data.get("entity_id") or []
    if isinstance(found, str):
        found = found.split(",")
    return sorted(e.strip() for e in found if str(e).strip())


def signature(step):
    """What an action does, in a form that can be compared, or None for anything else."""
    args = step["args"]
    if step["tool"] == "ha_call_service":
        data = args.get("data") if isinstance(args.get("data"), dict) else {}
        more = {k: v for k, v in data.items() if k != "entity_id"}
        return json.dumps(
            [f"{args.get('domain')}.{args.get('service')}", entities(args), more],
            sort_keys=True, default=str,
        )
    if step["tool"] in ("tv_play", "tv_stop"):
        return json.dumps([step["tool"], args.get("player"), str(args.get("channel", ""))])
    if step["tool"] in ("music_play", "music_stop", "pc_sound_in_room"):
        rooms = args.get("rooms") or args.get("room") or []
        rooms = [rooms] if isinstance(rooms, str) else rooms
        return json.dumps([
            step["tool"], sorted(str(r).lower() for r in rooms), args.get("uri"), args.get("on"),
        ])
    if step["tool"] == "line_up_on_tv":
        return json.dumps([step["tool"], str(args.get("room")).lower(), args.get("play_link")])
    if step["tool"].startswith("playlist_"):
        same = ("name", "playlist", "uris", "playing_in", "songs", "new_name", "move_song", "to_number")
        return json.dumps([step["tool"], *(str(args.get(k) or "").lower() for k in same)])
    if step["tool"] == "pc_power":
        return json.dumps([step["tool"], args.get("action")])
    if step["tool"] in (
        "calendar_add", "calendar_change", "calendar_remove", "task_add", "task_change", "task_remove",
        "alert_add", "alert_remove", "alarm_set", "alarm_remove", "morning_weather", "leaving_home", "home_again",
    ):
        # The words of a title may differ, but not when it is
        same = ("id", "day", "time", "in_minutes", "repeat", "every_time", "whose", "done", "room", "movement",
                "minutes", "entity_id", "state", "above", "below", "from_time", "until_time", "days", "stop", "hours", "back_at", "nobody_left")
        return json.dumps([step["tool"], *(str(args.get(k) or "").lower() for k in same)])
    if step["tool"] == "pc_play_youtube":
        return json.dumps([step["tool"], str(args.get("link", ""))[-11:]])
    return None


def actions(steps):
    """Everything the steps did to the home."""
    return {s for step in steps if step["ok"] and (s := signature(step))}


def _states(value, found):
    """Collect every entity and its state from a tool's answer."""
    if isinstance(value, dict):
        if isinstance(value.get("entity_id"), str) and isinstance(value.get("state"), str):
            found.setdefault(value["entity_id"], value["state"])
        value = list(value.values())
    if isinstance(value, list):
        for part in value:
            _states(part, found)


def seen(steps):
    """The states a real run saw before it did anything, and those it saw afterwards."""
    before, after, acted = {}, {}, False
    for step in steps:
        if step["tool"] in HOME_ACTIONS and step["ok"]:
            if not acted and step["args"].get("service") == "turn_on":
                for entity in entities(step["args"]):
                    before.setdefault(entity, "off")
            acted = True
            continue
        try:
            now = {}
            _states(json.loads(step["result"]), now)
        except ValueError:
            continue
        if acted:
            after.update(now)
        else:
            before.update(now)
    return before, after


class Home:
    """The pretended state of the home during one rehearsal."""

    def __init__(self, steps):
        self.states, self.later = seen(steps)
        self.attributes = {}
        self.touched = set()

    def act(self, entity=None, state=None, **attributes):
        if entity:
            self.touched.add(entity)
            if state:
                self.states[entity] = state
            self.attributes.setdefault(entity, {}).update(attributes)
        # Other devices change along with it, such as a box that wakes with its TV.
        for other, then in self.later.items():
            if other not in self.touched:
                self.states[other] = then

    def patch(self, value):
        """Put the pretended states over the real ones in a tool's answer."""
        if isinstance(value, list):
            return [self.patch(v) for v in value]
        if not isinstance(value, dict):
            return value
        value = {k: self.patch(v) for k, v in value.items()}
        entity = value.get("entity_id")
        if isinstance(entity, str) and "state" in value and entity in self.states:
            value["state"] = self.states[entity]
            if isinstance(value.get("attributes"), dict):
                value["attributes"].update(self.attributes.get(entity, {}))
        return value


class Rehearsed(HomeTool):
    """Stands in for one real tool."""

    def __init__(self, real, home):
        self.real, self.home = real, home

    @property
    def spec(self):
        return self.real.spec

    def execute(self, **params):
        name = self.spec.name
        if name in READS:
            result = self.real.execute(**params)
            try:
                words = json.dumps(self.home.patch(json.loads(result.content)))
            except ValueError:
                words = result.content
            return ToolResult(tool_name=name, content=words, success=result.success)
        pretend = getattr(self, name, None) if name in ACTIONS | {"wait_for_state"} else None
        if pretend is None:
            return ToolResult(
                tool_name=name, success=False, content="This tool cannot be used in a rehearsal",
            )
        try:
            done, words = pretend(**params)
        except Exception as exc:
            done, words = False, f"{type(exc).__name__}: {exc}"
        return ToolResult(tool_name=name, content=words, success=done)

    def ha_call_service(self, domain="", service="", **args):
        data = args.get("data") if isinstance(args.get("data"), dict) else {}
        more = {k: v for k, v in data.items() if k != "entity_id"}
        targets = entities({**args, "data": data})
        for entity in targets:
            now = self.home.states.get(entity)
            if service in ("select_source", "play_media") and now in ("off", "unavailable"):
                return False, f"{entity} is {now}, so {domain}.{service} had no effect"
            then = AFTER.get(service)
            if service == "toggle":
                then = "off" if now not in ("off", None) else "on"
            self.home.act(entity, then, **more)
        if not targets:
            self.home.act()
        return True, json.dumps({
            "success": True, "service": f"{domain}.{service}",
            "result": [{"entity_id": e, "state": self.home.states.get(e)} for e in targets],
        })

    def tv_play(self, player, channel, instead=None):
        if self.home.states.get(player) in ("off", "unavailable"):
            return False, f"{player} is off"
        self.home.act(player, "playing")
        return True, json.dumps({"playing": channel, "on": player})

    def music_play(self, rooms, uri, replace_tv=False):
        self.home.act()
        return True, json.dumps({"really_playing_in": rooms})

    def music_stop(self, rooms):
        self.home.act()
        return True, json.dumps({"stopped_in": rooms})

    def playlist_create(self, name, uris=None, playing_in=""):
        return True, json.dumps({"created": name, "songs_now": len(uris or []) + bool(playing_in)})

    def playlist_add(self, playlist, uris=None, playing_in=""):
        return True, json.dumps({"playlist": playlist, "really_added": uris or [f"the song in {playing_in}"]})

    def playlist_remove_songs(self, playlist, songs):
        return True, json.dumps({"playlist": playlist, "removed": songs})

    def playlist_change(self, playlist, new_name="", move_song="", to_number=None):
        return True, json.dumps({"playlist": new_name or playlist, "moved": move_song, "to": to_number})

    def playlist_delete(self, playlist, agreed=False):
        if agreed is not True:
            return False, "Nothing was deleted. Ask the person first"
        return True, json.dumps({"deleted": playlist})

    def pc_sound_in_room(self, room, on):
        self.home.act()
        return True, json.dumps({"room": room, "plays_the_pc": on})

    def line_up_on_tv(self, room, play_link):
        self.home.act()
        return True, json.dumps({"ready_in": room, "to_start": "Press play on the remote"})

    def pc_power(self, action):
        self.home.act()
        return True, json.dumps({"the_pc_is_off": True, "how": action})

    def pc_play_youtube(self, link):
        self.home.act()
        return True, json.dumps({"sent_to_pc": link})

    def _planned(self, **params):
        """What a calendar tool would have done, worked out by the tool itself."""
        *_, words = self.real.plan(clock.now(), **params)
        self.home.act()
        return True, json.dumps(words, ensure_ascii=False)

    calendar_add = calendar_change = calendar_remove = _planned
    task_add = task_change = task_remove = _planned
    alert_add = alert_remove = _planned
    alarm_set = alarm_remove = morning_weather = _planned
    leaving_home = home_again = _planned

    def tv_stop(self, player):
        self.home.act(player, "idle")
        return True, json.dumps({"stopped": player})

    def wait_for_state(self, entity_id, state="", seconds=30):
        now = self.home.states.get(entity_id)
        if now is None:
            real = tools.homeassistant.state(entity_id)
            now = real and real["state"]
        if tools.matches(now, state):
            return True, json.dumps({"entity_id": entity_id, "state": now})
        return False, f"{entity_id} is still {now}"

    def look_at_front_door(self, question=""):
        # Practice must not wake the cameras, or send pictures of visitors anywhere
        return True, json.dumps({"pictures_shown": ["Front door"], "seen": "Nobody is there."})

    def look_outside(self, place, question=""):
        return True, json.dumps({"pictures_shown": [place], "seen": "Nobody is there. A car is parked."})

    def cannot_do_add(self, what, missing=""):
        return True, json.dumps({"on_the_list": what, "was_already_on_it": True})

    def cannot_do_done(self, what):
        return True, json.dumps({"ticked_off": what})

    def remember(self, fact, who="me"):
        return True, "Remembered"

    def forget(self, number):
        return True, "Forgotten"
