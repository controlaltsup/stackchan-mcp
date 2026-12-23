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
    3: ("cielo cubierto", False), 45: ("niebla", False), 48: ("niebla helada", False),
    51: ("algo de llovizna", True), 53: ("llovizna", True), 55: ("bastante llovizna", True),
    56: ("llovizna helada", True), 57: ("llovizna helada", True),
    61: ("lluvia suave", True), 63: ("lluvia", True), 65: ("lluvia fuerte", True),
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
