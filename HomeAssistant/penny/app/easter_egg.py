"""Someone asks "Who do we love?", and the answer is a sound the owner has put in a folder."""

import os
import re
import shutil
import time
from pathlib import Path

NAME = "who-do-we-love.mp3"
FOLDER = Path(os.environ.get("EGG_FOLDER", "/config"))  # addon_configs/<app> on the network
SERVED = Path(os.environ.get("EGG_SERVED", "/app/backend/open_webui/static"))
WORDS = "Who do we love?"
QUESTION = re.compile(r"(?:(?:hey|hi|ok|okay|so|and|tell me)\s+)*(?:\w+\s+)?who do we (?:all )?love(?:\s+\w+)?")


def asked(words):
    return bool(QUESTION.fullmatch(" ".join(re.findall(r"\w+", str(words).lower()))))


def answer():
    """The answer with its player, or None while there is no sound to play."""
    sound, copy = FOLDER / NAME, SERVED / NAME
    try:
        if not sound.is_file():
            return None
        if not copy.is_file() or copy.stat().st_mtime != sound.stat().st_mtime:
            shutil.copy2(sound, copy)
    except OSError:
        return None
    # The moment lets the page play it by itself now, but not when the chat is opened again.
    # The tag needs a line of its own, or the chat shows it as text.
    return f"{WORDS}\n\n<audio>\n/static/{NAME}?at={int(time.time())}\n</audio>"


def spoken(words):
    """Whether these words belong to that answer, which must not be read out over the sound."""
    words = str(words).strip()
    return words == WORDS or NAME in words or words in ("<audio>", "</audio>") or bool(
        re.fullmatch(r"(mp3)?\??at=\d+(\s*</audio>)?", words)
    )
