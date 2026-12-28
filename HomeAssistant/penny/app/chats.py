"""Chats that the assistant starts."""

import json
import logging
import os
import re
import subprocess

import homeassistant
import phones
import settings
import store

log = logging.getLogger("chats")
PYTHON = "/usr/local/bin/python3"  # Open WebUI's


def begin(owner, title, words):
    """Start a chat with somebody. Returns its id."""
    from start import webui_environment

    environment = {k: os.environ[k] for k in ("PATH", "HOME", "LANG", "TZ") if k in os.environ}
    done = subprocess.run(
        [PYTHON, str(settings.APP / "open_chat.py")], capture_output=True, text=True, timeout=60,
        env={**environment, **webui_environment()}, cwd="/app/backend",
        input=json.dumps({
            "owner": owner, "title": title, "words": words, "model": settings.MODEL, "name": settings.name(),
        }),
    )
    found = re.search(r"^CHAT ([0-9a-f-]{36})$", done.stdout, re.M)
    if not found:
        raise RuntimeError(f"The chat could not be started: {done.stderr.strip()[-300:]}")
    return found[1]


def announce(owner, words, chat):
    """Tell their phone. The Penny app talks about it by voice. Without that app, Home Assistant's
    opens the chat. Returns whether there was a phone to tell."""
    if phones.call(owner, words):
        return True
    action = settings.phone(store.people().get(owner, ""))
    if not action:
        return False
    more = {"channel": settings.name(), "importance": "high", "ttl": 0, "priority": "high"}
    if chat and settings.chat_address():
        more["clickAction"] = f"{settings.chat_address()}/c/{chat}"
    homeassistant.act("notify", action.partition(".")[2], {"title": settings.name(), "message": words, "data": more})
    return True


def tell(owner, title, words):
    """Start a chat and announce it. Returns whether either worked."""
    chat, told = None, False
    try:
        chat = begin(owner, title, words)
    except Exception as exc:
        log.warning("%s", exc if isinstance(exc, RuntimeError) else type(exc).__name__)
    try:
        told = announce(owner, words, chat)
    except Exception as exc:
        log.warning("The phone could not be told: %s", type(exc).__name__)
    return bool(chat or told)
