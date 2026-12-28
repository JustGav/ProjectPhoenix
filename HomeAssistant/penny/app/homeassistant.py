"""The few things asked of Home Assistant directly, beside the MCP connection."""

import os
from datetime import datetime, timezone

import httpx

import settings


def token():
    return os.environ.get("SUPERVISOR_TOKEN", "")


def state(entity_id):
    """An entity's state and attributes, or None when there is no such entity."""
    answer = httpx.get(
        f"{settings.SUPERVISOR}/core/api/states/{entity_id}",
        headers={"Authorization": f"Bearer {token()}"}, timeout=10,
    )
    if answer.status_code == 404:
        return None
    answer.raise_for_status()
    return answer.json()


def states():
    """Every entity with its state."""
    answer = httpx.get(f"{settings.SUPERVISOR}/core/api/states", headers={"Authorization": f"Bearer {token()}"}, timeout=20)
    answer.raise_for_status()
    return answer.json()


def render(template):
    """What Home Assistant makes of a template."""
    answer = httpx.post(
        f"{settings.SUPERVISOR}/core/api/template", json={"template": template},
        headers={"Authorization": f"Bearer {token()}"}, timeout=10,
    )
    answer.raise_for_status()
    return answer.text


def act(domain, service, data, timeout=10, answers=False):
    """Call a service. With `answers`, give back what it says."""
    answer = httpx.post(
        f"{settings.SUPERVISOR}/core/api/services/{domain}/{service}",
        params={"return_response": ""} if answers else None, json=data,
        headers={"Authorization": f"Bearer {token()}"}, timeout=timeout,
    )
    if answer.status_code >= 400:
        raise RuntimeError(f"Home Assistant refused {domain}.{service} ({answer.status_code})")
    return answer.json().get("service_response") if answers else None


def history(entities, since):
    """Every change of some entities since a moment, by entity, oldest first."""
    until = datetime.now(timezone.utc)  # without an end, only the first day comes back
    answer = httpx.get(
        f"{settings.SUPERVISOR}/core/api/history/period/{since.strftime('%Y-%m-%dT%H:%M:%SZ')}",
        params={
            "filter_entity_id": ",".join(entities), "significant_changes_only": "0",
            "end_time": until.strftime("%Y-%m-%dT%H:%M:%SZ"),
        },
        headers={"Authorization": f"Bearer {token()}"}, timeout=30,
    )
    if answer.status_code >= 400:
        raise RuntimeError(f"Home Assistant could not look back ({answer.status_code})")
    return {rows[0]["entity_id"]: rows for rows in answer.json() if rows}
