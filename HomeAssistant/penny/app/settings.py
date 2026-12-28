"""The app's options, and where it keeps things."""

import json
import os
from pathlib import Path

DATA = Path(os.environ.get("JARVIS_DATA", "/data"))
HOME = DATA / "openjarvis"  # OpenJarvis' own folder
LEARNING = DATA / "learning"  # Harness²: library, practice runs and versions
DATABASE = DATA / "jarvis.db"
WEBUI_DATABASE = DATA / "webui" / "webui.db"
APP = Path(__file__).resolve().parent

JARVIS_PORT = 8701  # OpenJarvis, inside the container only
PAGE_PORT = 8099  # memory and learning page, through Home Assistant only
MODEL = "jarvis"  # its id in Open WebUI, which old chats refer to. People see its name

SUPERVISOR = os.environ.get("SUPERVISOR_URL", "http://supervisor")

# Home Assistant MCP tools the assistant gets. Others can be added in the options.
HOME_TOOLS = ("ha_search", "ha_get_state", "ha_get_history", "ha_call_service")
OWN_TOOLS = ("remember", "recall", "forget", "load_skill", "wait_for_state")
TV_TOOLS = ("tv_find_channel", "tv_guide", "tv_players", "tv_play", "tv_stop")
SILO_TOOLS = ("silo_search", "silo_browse", "silo_latest", "silo_episodes")
PLAYLIST_TOOLS = (
    "playlists_look", "playlist_create", "playlist_add", "playlist_remove_songs", "playlist_change",
    "playlist_delete",
)
MUSIC_TOOLS = ("music_search", "music_play", "pc_sound_in_room", "music_stop", "music_now")
WATCH_TOOLS = ("watched_on_tv", "line_up_on_tv")
PC_TOOLS = ("youtube_search", "pc_play_youtube", "pc_power")
ROOM_TOOLS = ("rooms_look",)
ALERT_TOOLS = ("alert_add", "alerts_look", "alert_remove")
TASK_TOOLS = ("tasks_look", "task_add", "task_change", "task_remove")
CALENDAR_TOOLS = ("calendar_look", "calendar_add", "calendar_change", "calendar_remove")
GAP_TOOLS = ("cannot_do_add", "cannot_do_look", "cannot_do_done")
DOOR_TOOLS = ("look_at_front_door",)
OUTSIDE_TOOLS = ("look_outside",)
WEATHER_TOOLS = ("weather_look", "morning_weather")
POWER_TOOLS = ("power_look",)
ALARM_TOOLS = ("alarm_set", "alarms_look", "alarm_remove")
LEAVING_TOOLS = ("leaving_home", "home_again")


def _load():
    try:
        return json.loads((DATA / "options.json").read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}


OPTIONS = _load()


def get(name, default=None):
    value = OPTIONS.get(name)
    return default if value is None or value == "" else value


def api_url():
    return str(get("openrouter_url", "https://openrouter.ai/api/v1")).rstrip("/")


def chat_key():
    return str(get("openrouter_api_key", ""))


def embedding_key():
    return str(get("embedding_api_key", "") or chat_key())


def chat_model():
    return str(get("chat_model", "anthropic/claude-haiku-5.5"))


def embedding_model():
    return str(get("embedding_model", "openai/text-embedding-3-small"))


def learning_model():
    return str(get("learning_model", "") or chat_model())


def name():
    """What the assistant is called."""
    return " ".join(str(get("assistant_name", "Penny")).split()) or "Penny"


def personality():
    return str(OPTIONS.get("personality") or "").strip()


def speech_model():
    """The model that reads answers aloud, or nothing to leave speech out."""
    return str(OPTIONS.get("speech_model", "elevenlabs/eleven-v4-turbo") or "").strip()


def speech_voice():
    return str(get("speech_voice", "jessica")).strip()


def speech_style():
    return str(OPTIONS.get("speech_style") or "").strip()


def home_tools():
    return [*HOME_TOOLS, *(t for t in get("extra_home_assistant_tools", []) if t)]


def tv_app():
    """The Xtream Tunnel app that shows channels on the TVs, or nothing to leave it out."""
    return str(OPTIONS.get("tv_app") or "").strip()


def silo_url():
    """Where Silo, the home's media library, is. Nothing leaves it out."""
    return str(OPTIONS.get("silo_url") or "").strip().rstrip("/")


def silo_key():
    return str(OPTIONS.get("silo_api_key") or "").strip()


def pc_name():
    """The main PC's name in HASS.Agent, or nothing to leave it out."""
    return str(OPTIONS.get("pc_name") or "").strip()


def pc_sensor():
    return str(OPTIONS.get("pc_sensor") or "").strip()


def calendar():
    """The calendar for appointments and reminders, or nothing to leave it out."""
    return str(OPTIONS.get("calendar") or "").strip()


def shared_tasks():
    return str(OPTIONS.get("tasks") or "").strip()


def cannot_do_list():
    """The to-do list of what the assistant could not do."""
    return str(OPTIONS.get("cannot_do_list") or "").strip()


def household():
    """Each person's names, calendar and to-do list."""
    found = []
    for line in OPTIONS.get("household") or []:
        names, _, rest = str(line).partition(":")
        entities = [e.strip() for e in rest.split(",")]
        names = [n.strip().lower() for n in names.split(" or ") if n.strip()]
        if names and len(entities) == 2:
            found.append((names, *entities))
    return found


def motion_rooms():
    """The motion sensors of each room."""
    found = {}
    for line in OPTIONS.get("motion_rooms") or []:
        room, _, rest = str(line).partition(":")
        sensors = [s.strip() for s in rest.split(",") if s.strip().startswith("binary_sensor.")]
        if room.strip() and sensors:
            found[room.strip()] = sensors
    return found


def phone(name):
    """The notify action for someone's phone, or nothing."""
    for line in OPTIONS.get("phones") or []:
        names, _, action = str(line).partition(":")
        names = [n.strip().lower() for n in names.split(" or ")]
        said = str(name).strip().lower()
        if said and (said in names or said.split(" ")[0] in names):
            return action.strip()
    return ""


def chat_address():
    return str(OPTIONS.get("chat_address") or "").strip().rstrip("/")


def door_cameras():
    """The cameras that show who is at the front door. No other camera can be looked through."""
    return [c for c in OPTIONS.get("door_cameras") or [] if str(c).startswith("camera.")]


def _named(option, start):
    """Lines of a name and entities, as pairs."""
    for line in OPTIONS.get(option) or []:
        name, _, rest = str(line).partition(":")
        entities = [e.strip() for e in rest.split(",") if e.strip().startswith(start)]
        if name.strip() and entities:
            yield name.strip(), entities


def outside_cameras():
    """The cameras that show each place outside, by its name."""
    return dict(_named("outside_cameras", "camera."))


def weather():
    return str(OPTIONS.get("weather") or "").strip()


def heating_mode():
    """The input_select with the options Home and Away, or nothing."""
    return str(OPTIONS.get("heating_mode") or "").strip()


def people():
    """Who lives here, as pairs of a name and a person entity."""
    return [(name, entities[0]) for name, entities in _named("people", "person.")]


def check_when_leaving():
    return [(name, e) for name, entities in _named("check_when_leaving", "") for e in entities]


def _music():
    for line in OPTIONS.get("music_speakers") or []:
        room, _, rest = str(line).partition(":")
        speaker, _, script = rest.partition(" via ")
        if room.strip() and speaker.strip():
            yield room.strip(), speaker.strip(), script.strip()


def music_speakers():
    """The speaker of each room."""
    return {room: speaker for room, speaker, _ in _music()}


def music_scripts():
    """Speakers that only a script can start."""
    return {speaker: script for _, speaker, script in _music() if script}


def music_entry():
    return str(OPTIONS.get("music_assistant_entry") or "").strip()


def music_url():
    """Where Music Assistant is, for its playlists. Nothing leaves them out."""
    return str(OPTIONS.get("music_assistant_url") or "").strip().rstrip("/")


def music_token():
    return str(OPTIONS.get("music_assistant_token") or "").strip()


def music_youtube():
    return str(OPTIONS.get("music_youtube") or "").strip()


def pc_sound():
    return str(OPTIONS.get("pc_sound") or "").strip()


def tv_rooms():
    """The players of each room's TV. The first one opens apps, any others are cast to."""
    found = {}
    for line in OPTIONS.get("tv_rooms") or []:
        room, _, rest = str(line).partition(":")
        players = [p.strip() for p in rest.split(",") if p.strip()]
        if room.strip() and players:
            found[room.strip()] = players
    return found


def all_tools():
    return [
        *OWN_TOOLS, *home_tools(), *(TV_TOOLS if tv_app() else ()),
        *(SILO_TOOLS if silo_url() else ()), *(PC_TOOLS if pc_name() else ()),
        *(WATCH_TOOLS if tv_rooms() and silo_url() else ()),
        *(MUSIC_TOOLS if music_speakers() else ()),
        *(PLAYLIST_TOOLS if music_speakers() and music_url() else ()),
        *(DOOR_TOOLS if door_cameras() else ()), *(CALENDAR_TOOLS if calendar() else ()),
        *(TASK_TOOLS if shared_tasks() else ()), *(GAP_TOOLS if cannot_do_list() else ()),
        *(ROOM_TOOLS if motion_rooms() else ()), *ALERT_TOOLS, *POWER_TOOLS, *LEAVING_TOOLS,
        *(OUTSIDE_TOOLS if outside_cameras() else ()), *(WEATHER_TOOLS if weather() else ()),
        *(ALARM_TOOLS if OPTIONS.get("phones") else ()),
    ]
