"""The time at home."""

import os
from datetime import datetime
from zoneinfo import ZoneInfo


def now():
    try:
        zone = ZoneInfo(os.environ.get("TZ") or "UTC")
    except Exception:
        zone = ZoneInfo("UTC")
    return datetime.now(zone)
