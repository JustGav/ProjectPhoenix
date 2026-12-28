"""Asks Home Assistant about its TVs, and tells them what to do."""

import json
import logging
import os
import time

import aiohttp

log = logging.getLogger("homeassistant")

SUPERVISOR = os.environ.get("SUPERVISOR_URL", "http://supervisor")
TOKEN = os.environ.get("SUPERVISOR_TOKEN", "")
FRESH = 2  # seconds
# Cast players that show pictures, and where each one is.
PLAYERS = """
{%- set found = namespace(all=[]) -%}
{%- for e in integration_entities('cast')
    if e.startswith('media_player.') and state_attr(e, 'device_class') != 'speaker' -%}
  {%- set found.all = found.all + [{'id': e,
      'name': device_attr(e, 'name_by_user') or state_attr(e, 'friendly_name') or e,
      'area': area_name(e), 'ready': states(e) not in ('unavailable', 'unknown'),
      'volume': state_attr(e, 'volume_level'),
      'muted': state_attr(e, 'is_volume_muted'), 'state': states(e),
      'content': state_attr(e, 'media_content_id'),
      'title': state_attr(e, 'media_title')}] -%}
{%- endfor -%}
{{ found.all | to_json }}"""


class HomeAssistantError(Exception):
    pass


class HomeAssistant:
    def __init__(self):
        self._players = []
        self._asked = 0

    async def _ask(self, method, path, body=None):
        if not TOKEN:
            raise HomeAssistantError("Home Assistant is not available")
        try:
            async with aiohttp.ClientSession(
                timeout=aiohttp.ClientTimeout(total=30)
            ) as session, session.request(
                method, SUPERVISOR + path, json=body,
                headers={"Authorization": f"Bearer {TOKEN}"},
            ) as resp:
                text = await resp.text()
                if resp.status >= 400:
                    log.warning("Home Assistant refused %s (status %d)", path, resp.status)
                    raise HomeAssistantError("Home Assistant could not do that on this TV")
        except (aiohttp.ClientError, TimeoutError, OSError):
            raise HomeAssistantError("Home Assistant did not answer") from None
        try:
            return json.loads(text)
        except ValueError:
            raise HomeAssistantError("Home Assistant sent an answer that makes no sense") from None

    async def players(self):
        if time.monotonic() - self._asked > FRESH or not self._asked:
            self._players = await self._ask(
                "POST", "/core/api/template", {"template": PLAYERS}
            )
            self._asked = time.monotonic()
        return self._players

    async def state(self, player_id):
        return await self._ask("GET", f"/core/api/states/{player_id}")

    async def call(self, service, player_id, **data):
        await self._ask(
            "POST", f"/core/api/services/media_player/{service}",
            {"entity_id": player_id, **data},
        )
        self._asked = 0

    async def notify(self, name, title, message):
        await self._ask(
            "POST", "/core/api/services/persistent_notification/create",
            {"notification_id": name, "title": title, "message": message},
        )

    async def unnotify(self, name):
        await self._ask(
            "POST", "/core/api/services/persistent_notification/dismiss",
            {"notification_id": name},
        )

    async def port(self):
        """The port players use, which may have been changed on the Configuration tab."""
        info = (await self._ask("GET", "/addons/self/info"))["data"]
        return (info["network"] or {}).get("8780/tcp")

    async def app_address(self, slug):
        """Where another app is on Home Assistant's internal network, while it runs."""
        info = (await self._ask("GET", f"/addons/{slug}/info"))["data"]
        return info.get("ip_address") if info.get("state") in ("started", "startup") else None

    async def address(self):
        info = (await self._ask("GET", "/network/info"))["data"]
        links = sorted(info["interfaces"], key=lambda i: not i.get("primary"))
        for link in links:
            for address in (link.get("ipv4") or {}).get("address") or []:
                return address.split("/")[0]
        raise HomeAssistantError("Home Assistant's network address was not found")
