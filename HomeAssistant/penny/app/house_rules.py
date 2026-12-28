"""What the assistant may never do. Checked in code, so nothing it learns can change it."""

import re
from fnmatch import fnmatchcase

import household
import settings

ALWAYS = ("hassio.*", "backup.*", "recorder.purge*", "homeassistant.stop", "homeassistant.restart")
DEFAULT = ("lock.unlock", "lock.open", "alarm_control_panel.alarm_disarm")
NAME = re.compile(r"[a-z0-9_]+")


def refusal(tool, args):
    """Why a call is not allowed, or None when it is."""
    if tool.startswith("ha_") and household.of_somebody_else(args):
        return "that calendar or list is private to somebody else in the home. Say so"
    if tool != "ha_call_service":
        return None
    if args.get("ws_command"):
        return "raw WebSocket commands are switched off in this app"
    domain, service = str(args.get("domain") or ""), str(args.get("service") or "")
    if not domain or not service:
        return (
            "nothing is blocked, but the call was incomplete. Make the same call again with both"
            " domain and service, such as light and turn_on"
        )
    if domain == "calendar" and settings.calendar():
        return "nothing is blocked, but the calendar has tools of its own. Use calendar_look or calendar_add"
    if domain == "todo" and settings.shared_tasks() and (
        not household.names_an_entity(args) or household.is_a_task_list(args)
    ):
        return "nothing is blocked, but tasks have tools of their own. Use tasks_look, task_add or task_change"
    if not NAME.fullmatch(domain) or not NAME.fullmatch(service):
        return "domain and service must be two plain names, such as light and turn_on"
    wanted = f"{domain}.{service}"
    blocked = settings.OPTIONS.get("blocked_services")
    for pattern in (*ALWAYS, *(DEFAULT if blocked is None else blocked)):
        if fnmatchcase(wanted, str(pattern).strip().lower()):
            return f"the owner has blocked {wanted} in this app's options"
    return None
