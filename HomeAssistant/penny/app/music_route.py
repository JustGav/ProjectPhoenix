"""Send music requests made straight to Home Assistant through the music tools.

Only those tools wait until a speaker really plays, or really stops, before they say so. A model
can still go straight to Home Assistant, because of an old memory or a habit.
"""

import settings

KINDS = ("track", "album", "artist", "playlist", "radio")


def _listed(value):
    return [str(v).strip() for v in (value if isinstance(value, list) else str(value or "").split(","))]


def rerouted(tool, args):
    """The music tool and arguments that do the same as this call, or the call as it was."""
    same = (tool, args)
    if tool != "ha_call_service" or not isinstance(args, dict) or not settings.music_speakers():
        return same
    data = args.get("data") or {}
    if not isinstance(data, dict):
        return same
    domain, service = str(args.get("domain") or ""), str(args.get("service") or "")
    entities = _listed(args.get("entity_id") or data.get("entity_id"))
    if domain == "script" and service == "turn_on" and len(entities) == 1:
        # The other way to run a script
        service = entities[0].removeprefix("script.")
        data = data.get("variables") or data
        if not isinstance(data, dict):
            return same

    rooms = {speaker: room for room, speaker in settings.music_speakers().items()}
    if domain == "script":
        for speaker, script in settings.music_scripts().items():
            if service == script and data.get("media_id"):
                return "music_play", {"rooms": [rooms[speaker]], "uri": str(data["media_id"])}
        if (
            service == "audio_matrix" and data.get("player") in rooms and settings.pc_sound()
            and data.get("source") == settings.pc_sound()
        ):
            on = str(data.get("power")).lower() in ("on", "true")
            return "pc_sound_in_room", {"room": rooms[data["player"]], "on": on}
        return same
    if domain == "music_assistant" and service == "search" and data.get("name"):
        kinds = [k for k in _listed(data.get("media_type")) if k in KINDS]
        kind = "track" if "track" in kinds or not kinds else kinds[0]
        return "music_search", {"query": str(data["name"]), "kind": kind}

    if not entities or any(e not in rooms for e in entities):
        return same
    named = [rooms[e] for e in entities]
    if service == "play_media" and domain in ("music_assistant", "media_player"):
        uri = data.get("media_id") or data.get("media_content_id")
        uri = uri[0] if isinstance(uri, list) and len(uri) == 1 else uri
        # Anything else, such as a spoken message, is not for the music tools.
        if isinstance(uri, str) and "://" in uri and not uri.startswith(("http", "media-source")):
            return "music_play", {"rooms": named, "uri": uri}
    if service == "media_stop" and domain == "media_player":
        return "music_stop", {"rooms": named}
    return same
