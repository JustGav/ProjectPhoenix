"""The weather where the home is, from Home Assistant's own forecast, and how much power things use."""

import json
from datetime import datetime

from openjarvis.core.registry import ToolRegistry

import clock
import homeassistant
import settings
from calendar_tools import Ask, CalendarTool
from tools import _text

SKY = {
    "partlycloudy": "partly cloudy", "clear-night": "clear", "lightning-rainy": "thunder and rain",
    "snowy-rainy": "sleet", "windy-variant": "windy and cloudy", "exceptional": "unusual weather",
    "pouring": "heavy rain", "rainy": "rain", "snowy": "snow", "lightning": "thunder",
}
WET = 0.2  # mm in an hour that counts as rain


def _sky(word):
    return SKY.get(word, str(word))


def forecast(kind):
    """What is coming, by day or by hour, with local times."""
    entity = settings.weather()
    answer = homeassistant.act("weather", "get_forecasts", {"entity_id": entity, "type": kind}, timeout=20, answers=True)
    rows = ((answer or {}).get(entity) or {}).get("forecast") or []
    zone = clock.now().tzinfo
    return [{**r, "at": datetime.fromisoformat(r["datetime"].replace("Z", "+00:00")).astimezone(zone)} for r in rows]


def _place():
    now = homeassistant.state(settings.weather()) or {}
    more = now.get("attributes") or {}
    return now, more, str(more.get("friendly_name") or "home")


def _units(more):
    return more.get("temperature_unit") or "°C", more.get("precipitation_unit") or "mm", more.get("wind_speed_unit") or "km/h"


def _day(row, units):
    warm, rain, wind = units
    found = {"day": f"{row['at']:%A %d %B}", "sky": _sky(row.get("condition"))}
    if row.get("templow") is not None:
        found["lowest"] = f"{row['templow']} {warm}"
    if row.get("temperature") is not None:
        found["highest"] = f"{row['temperature']} {warm}"
    if row.get("precipitation") is not None:
        found["rain"] = f"{row['precipitation']} {rain}"
    if row.get("precipitation_probability") is not None:
        found["chance_of_rain"] = f"{row['precipitation_probability']}%"
    if row.get("wind_speed") is not None:
        found["wind"] = f"{row['wind_speed']} {wind}"
    return found


def morning():
    """Today's weather in a sentence or two, for a message."""
    _, more, place = _place()
    warm, rain, wind = _units(more)
    now = clock.now()
    today = next((d for d in forecast("daily") if d["at"].date() == now.date()), None)
    if not today:
        raise RuntimeError("There is no forecast for today")
    words = f"{place} today: {_sky(today.get('condition'))}"
    if today.get("temperature") is not None:
        low = f"{round(today['templow'])} to " if today.get("templow") is not None else "up to "
        words += f", {low}{round(today['temperature'])} {warm}"
    if today.get("wind_speed") is not None:
        words += f", wind up to {round(today['wind_speed'])} {wind}"
    wet = []
    try:
        wet = [h["at"] for h in forecast("hourly") if h["at"].date() == now.date() and (h.get("precipitation") or 0) >= WET]
    except Exception:  # the day alone is still worth sending
        pass
    if wet:
        words += f". Rain from about {wet[0]:%H:%M}" + (f", on and off until {wet[-1]:%H}:59" if len(wet) > 1 else "")
    elif (today.get("precipitation") or 0) >= WET:
        words += f". {today['precipitation']} {rain} of rain"
    else:
        words += ". No rain to speak of"
    return words + "."


@ToolRegistry.register("weather_look")
class WeatherLook(CalendarTool):
    tool_id = name = "weather_look"
    about = (
        "The weather at home: how it is now, the coming days, and today and tomorrow by the hour."
        " Use it for every question about the weather, rain, wind, or what to wear."
    )
    properties = {"by_hour": {"type": "boolean", "description": "true for the coming 24 hours, hour by hour. Otherwise the coming days."}}

    def work(self, now, by_hour=False):
        state, more, place = _place()
        if not state or state["state"] in ("unavailable", "unknown"):
            raise Ask("The weather service does not answer right now. Say so")
        units = _units(more)
        answer = {"place": place, "now": {"sky": _sky(state["state"]), "temperature": f"{more.get('temperature')} {units[0]}"}}
        if by_hour:
            answer["hours"] = [
                {"at": f"{h['at']:%A %H:%M}", "sky": _sky(h.get("condition")), "temperature": h.get("temperature"),
                 "rain": f"{h.get('precipitation') or 0} {units[1]}"}
                for h in forecast("hourly") if h["at"] >= now
            ][:24]
        else:
            answer["days"] = [_day(d, units) for d in forecast("daily") if d["at"].date() >= now.date()][:7]
        return answer


@ToolRegistry.register("power_look")
class PowerLook(CalendarTool):
    tool_id = name = "power_look"
    about = (
        "How much electricity things use right now, in watts, highest first, from every plug and"
        " meter at home that measures it. For how much is the PC using, or what is using the most."
    )
    properties = {"of": _text("Words from the name of one thing or room, such as PC or dishwasher. Leave it out for everything.")}

    def work(self, now, of=""):
        words = [w for w in "".join(c if c.isalnum() else " " for c in str(of).lower().replace("'", "")).split() if w != "the"]
        rows, whole = [], []
        for state in homeassistant.states():
            more = state.get("attributes") or {}
            if more.get("device_class") != "power":
                continue
            try:
                watts = float(state["state"]) * {"kW": 1000, "MW": 1e6, "mW": 0.001}.get(more.get("unit_of_measurement"), 1)
            except ValueError:
                continue
            name = str(more.get("friendly_name") or state["entity_id"])
            known = f"{name} {state['entity_id']}".lower().replace("'", "").replace("’", "")
            if "gas" in known.replace("_", " ").replace(".", " ").split():
                continue
            if all(w in known for w in words):
                (whole if "smart meter" in known or "smart_meter" in known else rows).append({"name": name, "watts": round(watts, 1), "entity_id": state["entity_id"]})
        if not rows and not whole:
            raise Ask("Nothing by that name measures its power. Try fewer words, or leave `of` out to see what does")
        rows.sort(key=lambda r: -r["watts"])
        return {
            "uses_now": rows[:25], **({"the_whole_home": whole} if whole else {}),
            "note": "A room's total or a power strip includes the things listed beside it, so do not add them up. Things without a meter are not listed.",
        }
