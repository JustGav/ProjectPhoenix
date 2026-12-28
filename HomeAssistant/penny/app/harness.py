"""The assistant's instructions and skills, in the layout Harness² edits.

Version 0 comes with the app. Each time practice finds something better, the whole set is
kept as a new version, and any of them can be put back.
"""

import json
import re
import shutil
import time

import settings

BASE = settings.APP / "base_harness"
VERSIONS = settings.LEARNING / "versions"
CURRENT = VERSIONS / "current"
ALWAYS_ON = (
    "systemprompt.md", "guardrails.md", "LongTermMEMORY.md", "tool_descriptions/tool_guidance.md",
)


def folder(number):
    return VERSIONS / str(number) if number else BASE


def current():
    """The number of the version in use, and its folder."""
    try:
        number = int(CURRENT.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        number = 0
    return (number, folder(number)) if folder(number).is_dir() else (0, BASE)


def use(number):
    if not folder(number).is_dir():
        raise ValueError("There is no such version")
    VERSIONS.mkdir(parents=True, exist_ok=True)
    part = CURRENT.with_suffix(".part")
    part.write_text(str(number), encoding="utf-8")
    part.replace(CURRENT)


def adopt(source, **about):
    """Keep a copy of a harness as the next version, and start using it."""
    number = max((v["number"] for v in versions()), default=0) + 1
    VERSIONS.mkdir(parents=True, exist_ok=True)
    part = VERSIONS / f"{number}.part"
    shutil.rmtree(part, ignore_errors=True)
    shutil.copytree(source, part)
    (part / "about.json").write_text(
        json.dumps({"at": time.time(), **about}), encoding="utf-8"
    )
    part.rename(folder(number))
    use(number)
    return number


def versions():
    found = [{"number": 0, "at": None, "request": "", "lesson": "The app's own instructions"}]
    for place in VERSIONS.glob("*/about.json"):
        if place.parent.name.isdigit():
            about = json.loads(place.read_text(encoding="utf-8"))
            found.append({"number": int(place.parent.name), **about})
    return sorted(found, key=lambda v: -v["number"])


def skills(place):
    """Each skill's name and what it is for."""
    found = {}
    for file in sorted(place.glob("skills/*/SKILL.md")):
        about = re.search(r"^description:\s*(.+)$", file.read_text(encoding="utf-8")[:600], re.M)
        found[file.parent.name] = about.group(1).strip() if about else ""
    return found


def skill(place, name):
    if name not in skills(place):
        return None
    return (place / "skills" / name / "SKILL.md").read_text(encoding="utf-8")


def usable(words):
    """The words without the points about tools that are not set up in this home.

    The first tool that a point names is the one it is about.
    """
    known = {t for name in dir(settings) if name.endswith("_TOOLS") for t in getattr(settings, name)}
    ready = set(settings.all_tools())

    def fits(line):
        about = next((t for t in re.findall(r"`(\w+)`", line) if t in known), None)
        return not line.startswith("- ") or about is None or about in ready

    return "\n".join(line for line in words.splitlines() if fits(line))


def text(place):
    parts = []
    for name in ALWAYS_ON:
        file = place / name
        if file.is_file() and (words := file.read_text(encoding="utf-8").strip()):
            parts.append(usable(words))
    if known := skills(place):
        parts.append("# Skills\n\nLoad one with `load_skill` when it fits the request.\n\n" + "\n".join(
            f"- `{name}`: {about}" for name, about in known.items()
        ))
    return "\n\n".join(parts)
