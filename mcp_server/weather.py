"""Today's forecast in one spoken Spanish sentence (Open-Meteo, free, no key).

STACKCHAN_WEATHER_PLACE: a town ("Lugo", "Lugo, España") or "latitude,longitude".
"""

from __future__ import annotations

import re

import requests

WEATHER_TIMEOUT = 6.0
GEOCODE_URL = "https://geocoding-api.open-meteo.com/v1/search"
FORECAST_URL = "https://api.open-meteo.com/v1/forecast"

# WMO weather codes -> (what the day will be like, does it already say it rains)
SKY = {
    0: ("cielo despejado", False), 1: ("casi despejado", False), 2: ("nubes y claros", False),
    3: ("cielo cubierto", False), 5: ("calima", False), 45: ("niebla", False), 48: ("niebla helada", False),
    51: ("algo de llovizna", True), 53: ("llovizna", True), 55: ("bastante llovizna", True),
    56: ("llovizna helada", True), 57: ("llovizna helada", True),
    61: ("lluvia suave", True), 63: ("lluvia", True), 65: ("lluvia fuerte", True),
    68: ("aguanieve", True), 89: ("granizo", True),
    66: ("lluvia helada", True), 67: ("lluvia helada fuerte", True),
    71: ("algo de nieve", True), 73: ("nieve", True), 75: ("mucha nieve", True), 77: ("algo de nieve", True),
    80: ("chubascos", True), 81: ("chubascos", True), 82: ("chubascos fuertes", True),
    85: ("chubascos de nieve", True), 86: ("chubascos de nieve fuertes", True),
    95: ("tormenta", True), 96: ("tormenta con granizo", True), 97: ("tormenta fuerte", True),
    99: ("tormenta con granizo", True),
}

_places: dict[str, tuple[float, float]] = {}


def locate(place: str, timeout: float = WEATHER_TIMEOUT) -> tuple[float, float]:
    """(latitude, longitude) of a town name or a "lat,lon" pair."""
    place = place.strip()
    m = re.fullmatch(r"(-?\d+(?:\.\d+)?)\s*,\s*(-?\d+(?:\.\d+)?)", place)
    if m:
        return float(m.group(1)), float(m.group(2))
    if place not in _places:
        resp = requests.get(GEOCODE_URL, params={"name": place, "count": 1, "language": "es"}, timeout=timeout)
        resp.raise_for_status()
        results = resp.json().get("results") or []
        if not results:
            raise ValueError(f"no encuentro «{place}»")
        _places[place] = (float(results[0]["latitude"]), float(results[0]["longitude"]))
    return _places[place]


def degrees(value: float) -> str:
    n = round(value)
    return f"menos {-n}" if n < 0 else str(n)


def describe(daily: dict) -> str:
    """Sentence from the first day of an Open-Meteo "daily" block."""
    def first(key: str) -> float | None:
        values = daily.get(key) or [None]
        return values[0]

    code, high, low = first("weather_code"), first("temperature_2m_max"), first("temperature_2m_min")
    rain, gusts = first("precipitation_probability_max"), first("wind_gusts_10m_max")
    if high is None or low is None:
        raise ValueError("previsión incompleta")
    sky, wet = SKY.get(int(code) if code is not None else -1, ("", False))
    text = f"Hoy tendremos {sky}, " if sky else "Hoy tendremos "
    text += f"con {degrees(high)} grados de máxima y {degrees(low)} de mínima."
    if wet or (rain is not None and rain >= 50):
        text += " Llévate el paraguas."
    if gusts is not None and gusts >= 60:
        text += " Y ojo, que sopla mucho viento."
    return text


def today(place: str, timeout: float = WEATHER_TIMEOUT) -> str:
    lat, lon = locate(place, timeout)
    resp = requests.get(FORECAST_URL, timeout=timeout, params={
        "latitude": lat, "longitude": lon, "timezone": "auto", "forecast_days": 1,
        "daily": "weather_code,temperature_2m_max,temperature_2m_min,"
                 "precipitation_probability_max,wind_gusts_10m_max"})
    resp.raise_for_status()
    return describe(resp.json().get("daily") or {})


# ---- MeteoGalicia (1-ene): hour by hour for each Galician municipality, no key --
# https://meteo-estaticos.xunta.gal/datosred/infoweb/meteo/docs/rss/JSON_Pred_Horaria_Concello_es.pdf

METEOGALICIA_URL = "https://servizos.meteogalicia.gal/mgrss/predicion"
# Its sky codes without the hundreds (1xx by day, 2xx by night) -> WMO code.
METEOGALICIA_SKY = {
    1: 0, 2: 1, 3: 2, 4: 2, 5: 3, 6: 45, 7: 81, 8: 81, 9: 85, 10: 53, 11: 63, 12: 73, 13: 95,
    14: 45, 15: 45, 16: 3, 17: 61, 18: 80, 19: 95, 20: 68, 21: 89, 22: 80, 23: 85, 24: 5, 25: 3,
}


def _known(value: float | None) -> float | None:
    return None if value is None or value == -9999 else value


def meteogalicia_wind(code: int | None) -> int | None:
    """km/h that stand for a wind code: light, moderate, strong (mean over 40) or
    very strong (over 70), eight directions each from 301; 299-300 is calm."""
    if _known(code) is None:
        return None
    return 0 if code <= 300 else (15, 30, 60, 80)[min(3, (code - 301) // 8)]


def _part_of_day(hour: int) -> str:
    return "manha" if hour < 14 else "tarde" if hour < 21 else "noite"


def meteogalicia_hourly(concello: str, timeout: float = WEATHER_TIMEOUT) -> dict:
    """Forecast of a municipality (its INE code) as an Open-Meteo "hourly" block.
    The chance of rain comes from the daily forecast, by morning, afternoon and
    night; if that one fails, it is left unknown."""
    resp = requests.get(f"{METEOGALICIA_URL}/jsonPredHorariaConcellos.action",
                        params={"idConc": concello}, timeout=timeout)
    resp.raise_for_status()
    hours = [h for day in resp.json()["predHoraria"]["listaPredDiaHoraria"] for h in day["listaPredHora"]]
    rain: dict[str, dict] = {}
    try:
        daily = requests.get(f"{METEOGALICIA_URL}/jsonPredConcellos.action",
                             params={"idConc": concello}, timeout=timeout)
        daily.raise_for_status()
        rain = {d["dataPredicion"][:10]: d.get("pchoiva") or {}
                for d in daily.json()["predConcello"]["listaPredDiaConcello"]}
    except (requests.RequestException, ValueError, KeyError, TypeError):
        pass
    sky = [_known(h.get("icoCeo")) for h in hours]
    return {
        "time": [h["dataPredicion"] for h in hours],
        "weather_code": [None if c is None else METEOGALICIA_SKY.get(c % 100) for c in sky],
        "temperature_2m": [_known(h.get("tMedia")) for h in hours],
        "precipitation_probability": [
            _known(rain.get(h["dataPredicion"][:10], {}).get(_part_of_day(int(h["dataPredicion"][11:13]))))
            for h in hours],
        "wind_gusts_10m": [meteogalicia_wind(h.get("icoVento")) for h in hours],
        "is_day": [int(c is None or c < 200) for c in sky],
    }
