"""Turns the app's options into settings for each program, then keeps them running."""

import json
import os
import secrets
import signal
import sqlite3
import subprocess
import sys
import threading
import time

import httpx
import tomlkit

import person
import settings
import speech

WEBUI = settings.DATA / "webui"
HA_MCP = "/opt/ha-mcp/bin/ha-mcp"
stopping = threading.Event()


def say(words):
    print(f"[start] {words}", flush=True)


def supervisor(path):
    answer = httpx.get(
        f"{settings.SUPERVISOR}{path}", timeout=10,
        headers={"Authorization": f"Bearer {os.environ.get('SUPERVISOR_TOKEN', '')}"},
    )
    answer.raise_for_status()
    return answer.json()["data"]


def write_openjarvis():
    """OpenJarvis' own settings, and the MCP servers it connects to."""
    settings.HOME.mkdir(parents=True, exist_ok=True)
    (settings.DATA / "ha-mcp").mkdir(exist_ok=True)
    config = {
        "engine": {"default": "openrouter"},
        "intelligence": {
            "default_model": settings.MODEL, "preferred_engine": "openrouter",
            "temperature": 0.2, "max_tokens": 4096,
        },
        "agent": {"default_agent": "home", "max_turns": 24, "context_from_memory": True},
        "server": {
            "host": "127.0.0.1", "port": settings.JARVIS_PORT, "agent": "home",
            "model": settings.MODEL,
        },
        "tools": {
            "enabled": ",".join(settings.all_tools()),
            "storage": {
                "default_backend": "openrouter", "context_top_k": 40, "context_min_score": 0.0,
                "context_max_tokens": 6000,
            },
            "mcp": {"enabled": True, "servers": "mcp.json"},
        },
        "security": {
            # Home Assistant's answers are full of addresses that look like personal data.
            "pii_scanner": False, "secret_scanner": True, "mode": "redact",
            "rate_limit_rpm": 600, "rate_limit_burst": 100,
        },
        "telemetry": {"enabled": False},
        "traces": {"enabled": False},
        "analytics": {"enabled": False, "choice_recorded": True},
        "learning": {"enabled": False},  # Harness² does this instead
    }
    (settings.HOME / "config.toml").write_text(tomlkit.dumps(config), encoding="utf-8")

    home = {"name": "home-assistant", "include_tools": settings.home_tools()}
    if url := settings.get("ha_mcp_url"):
        home["url"] = url
    else:
        home["command"] = HA_MCP
    servers = [home]
    if settings.tv_app():
        servers.append({
            "name": "tv", "command": sys.executable, "args": [str(settings.APP / "tv_server.py")],
        })
    if settings.silo_url():
        servers.append({
            "name": "silo", "command": sys.executable,
            "args": [str(settings.APP / "silo_server.py")],
        })
    if settings.tv_rooms() and settings.silo_url():
        servers.append({
            "name": "watch", "command": sys.executable,
            "args": [str(settings.APP / "watch_server.py")],
        })
    if settings.pc_name():
        servers.append({
            "name": "pc", "command": sys.executable, "args": [str(settings.APP / "pc_server.py")],
        })
    if settings.music_speakers():
        servers.append({
            "name": "music", "command": sys.executable,
            "args": [str(settings.APP / "music_server.py")],
        })
    if settings.music_speakers() and settings.music_url():
        servers.append({
            "name": "playlists", "command": sys.executable,
            "args": [str(settings.APP / "playlist_server.py")],
        })
    file = settings.HOME / "mcp.json"
    file.write_text(json.dumps(servers, indent=2), encoding="utf-8")
    file.chmod(0o600)


def someone_signed_up():
    """Whether the chat already has an account. Its first account becomes the owner."""
    try:
        with sqlite3.connect(f"file:{WEBUI / 'webui.db'}?mode=ro", uri=True) as db:
            return db.execute('SELECT COUNT(*) FROM "user"').fetchone()[0] > 0
    except sqlite3.Error:
        return False


def webui_environment():
    WEBUI.mkdir(parents=True, exist_ok=True)
    key = WEBUI / ".secret_key"
    if not key.is_file():
        key.touch(0o600)
        key.write_text(secrets.token_urlsafe(48), encoding="utf-8")
    task_model = str(settings.get("task_model", "") or settings.chat_model())
    return {
        "DATA_DIR": str(WEBUI), "PORT": "3210",
        "WEBUI_SECRET_KEY": key.read_text(encoding="utf-8").strip(),
        "WEBUI_NAME": settings.name(), "ENV": "prod",
        # The options in Home Assistant are what counts, each time the app starts.
        "ENABLE_PERSISTENT_CONFIG": "false",
        "ENABLE_SIGNUP": "false" if someone_signed_up() else "true",
        "DEFAULT_USER_ROLE": "pending",
        "BYPASS_MODEL_ACCESS_CONTROL": "true",
        "ENABLE_OLLAMA_API": "false",
        "ENABLE_OPENAI_API": "true",
        "OPENAI_API_BASE_URLS": f"http://127.0.0.1:{settings.JARVIS_PORT}/v1;{settings.api_url()}",
        "OPENAI_API_KEYS": f"local;{settings.chat_key()}",
        # OpenRouter itself only writes chat titles and tags, which must not reach the agent.
        "OPENAI_API_CONFIGS": json.dumps({
            "0": {
                "enable": True,  # and no list of models, so that it asks for the name too
                # Only this connection, inside the app, is told who is asking.
                "headers": {person.ID_HEADER: "{{USER_ID}}", person.NAME_HEADER: "{{USER_NAME}}"},
            },
            "1": {"enable": bool(settings.chat_key()), "model_ids": [task_model]},
        }),
        "DEFAULT_MODELS": settings.MODEL,
        "TASK_MODEL_EXTERNAL": task_model,
        "VECTOR_DB": "chroma",
        "RAG_EMBEDDING_ENGINE": "openai",
        "RAG_EMBEDDING_MODEL": settings.embedding_model(),
        "RAG_OPENAI_API_BASE_URL": settings.api_url(),
        "RAG_OPENAI_API_KEY": settings.embedding_key(),
        # The app itself passes speech on to OpenRouter. Without a model, browsers use their own.
        "AUDIO_TTS_ENGINE": "openai" if settings.speech_model() and settings.chat_key() else "",
        "AUDIO_TTS_OPENAI_API_BASE_URL": f"http://127.0.0.1:{settings.JARVIS_PORT}/v1",
        "AUDIO_TTS_OPENAI_API_KEY": "local",
        # Browsers listen by themselves. The model for it is not in this image, and without this
        # the audio settings could not be saved.
        "AUDIO_STT_ENGINE": "web",
        "AUDIO_TTS_MODEL": settings.speech_model(),
        "AUDIO_TTS_VOICE": settings.speech_voice(),
        # The assistant keeps its own memory, and has no use for these.
        "ENABLE_MEMORIES": "false",
        # Pictures in an answer become files that only a signed-in person can open.
        "ENABLE_CHAT_RESPONSE_BASE64_IMAGE_URL_CONVERSION": "true",
        "ENABLE_CODE_INTERPRETER": "false",
        "ENABLE_CODE_EXECUTION": "false",
        "ENABLE_COMMUNITY_SHARING": "false",
        "ENABLE_VERSION_UPDATE_CHECK": "false",
        "ENABLE_EVALUATION_ARENA_MODELS": "false",
        "ENABLE_FOLLOW_UP_GENERATION": "false",
        "AIOHTTP_CLIENT_TIMEOUT": "600",
        "ANONYMIZED_TELEMETRY": "false", "DO_NOT_TRACK": "true",
    }


def keep_running(name, command, environment, folder):
    """Start a program, and start it again if it ends."""
    wait = 5
    while not stopping.is_set():
        began = time.monotonic()
        process = subprocess.Popen(command, env=environment, cwd=folder)
        while process.poll() is None:
            if stopping.wait(0.5):
                process.terminate()
                try:
                    process.wait(8)
                except subprocess.TimeoutExpired:
                    process.kill()
                return
        wait = 5 if time.monotonic() - began > 60 else min(wait * 2, 120)
        say(f"{name} ended with code {process.returncode}. Starting it again in {wait} seconds")
        stopping.wait(wait)


def main():
    for number in (signal.SIGTERM, signal.SIGINT):
        signal.signal(number, lambda *_: stopping.set())

    # Programs get only what they need. The key is read from the options by those that use it.
    shared = {
        k: v for k, v in os.environ.items()
        if k in ("PATH", "HOME", "LANG", "TZ", "PYTHONUNBUFFERED", "JARVIS_DATA",
                 "SUPERVISOR_URL", "INGRESS_PEER")
    }
    shared["PYTHONUNBUFFERED"] = "1"
    try:
        shared["TZ"] = supervisor("/info").get("timezone") or shared.get("TZ", "UTC")
        port = (supervisor("/addons/self/info").get("network") or {}).get("3210/tcp")
        shared["CHAT_PORT"] = str(port or "")
    except Exception as exc:
        say(f"Home Assistant's details could not be read: {type(exc).__name__}")

    # Open WebUI's image carries settings of its own, but it has no use for these tokens.
    image = {k: v for k, v in os.environ.items() if "TOKEN" not in k}

    write_openjarvis()
    speech.let_options_win(settings.WEBUI_DATABASE)
    home = {
        **shared,
        "OPENJARVIS_HOME": str(settings.HOME),
        "SUPERVISOR_TOKEN": os.environ.get("SUPERVISOR_TOKEN", ""),
        "HOMEASSISTANT_URL": f"{settings.SUPERVISOR}/core",
        "HOMEASSISTANT_TOKEN": os.environ.get("SUPERVISOR_TOKEN", ""),
        "HA_MCP_DISABLE_SETTINGS_UI": "true",
        # The home may have ha-mcp's component in any version, or none, so do without what it lacks.
        "LEGACY_COMPONENT_FALLBACK": "true",
        "HA_MCP_CONFIG_DIR": str(settings.DATA / "ha-mcp"),
        "PYTHONPATH": str(settings.APP),
        "HARNESS2_RUNS_DIR": str(settings.LEARNING / "work"),
    }
    programs = [("The page", [sys.executable, "companion.py"], home, settings.APP)]
    if settings.chat_key():
        programs.append(("OpenJarvis", [sys.executable, "jarvis_server.py"], home, settings.APP))
    else:
        say("Add your OpenRouter API key on the Configuration tab, then restart the app")
    programs.append((
        "Open WebUI", ["bash", "start.sh"],
        {**image, **shared, **webui_environment()}, "/app/backend",
    ))
    threads = [threading.Thread(target=keep_running, args=p) for p in programs]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()


if __name__ == "__main__":
    main()
