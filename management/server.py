"""Phone management app for the FRC battery tester.

The phone is the only control in normal operation. It names the battery,
confirms where the battery is, and asks the tester to measure. The tester
has no button on this path.

NATS subjects, with no authentication in this initial run:

  battery.voltage
    {"open_circuit_mv"} about 5 times a second while the tester is idle.
    A load pulse is not open circuit, so the stream pauses during a test.

  battery.test.request
    {"test_id", "battery_id", "label", "location"}
    location is "on_charger" or "off_charger".

  battery.test.result
    {"test_id", "open_circuit_mv", "load_10_ohm_ma", "load_05_ohm_ma",
     "load_10_ohm", "load_05_ohm", "load_10_ohm_mv", "load_05_ohm_mv", "ok"}
    Each current list is {"t_ms", "uv"} and each terminal-voltage list is
    {"t_ms", "mv"} for that 0.5 s pulse. The two inputs are read one after
    the other while the load is on.
    "ok" is optional. When it is missing, an open-circuit reading of at
    least 12000 mV passes. That floor is a placeholder for a 12 V pack.
    The averages can be left out; they are computed from the samples.

Postgres is the record. A pass does not move the battery by itself. The
person taps that they moved it, and only then does the stored place change.
"""

from __future__ import annotations

import asyncio
import html
import json
import os
import socket
import threading
import time
import uuid
from datetime import datetime
from contextlib import asynccontextmanager
from pathlib import Path

import nats
import psycopg
from fastapi import FastAPI, Form, HTTPException
from fastapi.responses import HTMLResponse, RedirectResponse
from psycopg.rows import dict_row

DATABASE_URL = os.environ.get(
    "DATABASE_URL", "postgresql://battery@127.0.0.1:5432/battery"
)
NATS_URL = os.environ.get("NATS_URL", "nats://127.0.0.1:4222")
REQUEST_SUBJECT = "battery.test.request"
RESULT_SUBJECT = "battery.test.result"
VOLTAGE_SUBJECT = "battery.voltage"
VOLTAGE_STALE_MS = 1000
MIN_OPEN_CIRCUIT_MV = 12_000
TEST_TIMEOUT_S = 20

SCHEMA = (Path(__file__).parent / "schema.sql").read_text()

_nats_loop: asyncio.AbstractEventLoop | None = None
_nats_client = None
_stop = threading.Event()
_thread: threading.Thread | None = None
_voltage_lock = threading.Lock()
_voltage = {"open_circuit_mv": None, "at": None}


def connect():
    return psycopg.connect(DATABASE_URL, row_factory=dict_row)


def apply_schema() -> None:
    with connect() as conn:
        conn.execute(SCHEMA)
        conn.commit()


def lan_ip() -> str:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.connect(("192.168.1.1", 80))
        return sock.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        sock.close()


def location_text(location: str) -> str:
    if location == "on_charger":
        return "On a charger"
    return "Off a charger"


def other_location(location: str) -> str:
    if location == "on_charger":
        return "off_charger"
    return "on_charger"


def instruction_for(label: str, location: str, passed: bool, timed_out: bool) -> str:
    if timed_out:
        return f"The tester did not answer. Leave battery {label} where it is."
    if not passed:
        return f"Leave battery {label} where it is."
    if location == "on_charger":
        return f"Battery {label} can come off the charger."
    return f"Battery {label} can go on a charger."


def millivolts(value: int | None) -> str:
    if value is None:
        return "not reported"
    return f"{value / 1000:.2f} V"


def milliamps(value: int | None) -> str:
    if value is None:
        return "not reported"
    return f"{value / 1000:.2f} A"


def page(title: str, body: str, refresh: bool = False) -> HTMLResponse:
    refresh_tag = '<meta http-equiv="refresh" content="1">' if refresh else ""
    document = f"""<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  {refresh_tag}
  <title>{html.escape(title)}</title>
  <style>
    body {{
      margin: 0;
      font: 18px/1.4 sans-serif;
      background: #f4f1ea;
      color: #1c1915;
    }}
    main {{
      max-width: 32rem;
      margin: 0 auto;
      padding: 1.25rem 1rem 3rem;
    }}
    a {{ color: inherit; }}
    h1 {{ font-size: 1.6rem; margin: 0 0 1rem; }}
    p {{ margin: 0.4rem 0; }}
    .card {{
      display: block;
      background: white;
      border: 1px solid #d9d2c5;
      border-radius: 12px;
      padding: 1rem;
      margin: 0 0 0.75rem;
      text-decoration: none;
    }}
    .where {{ color: #5c564c; }}
    form {{ margin: 0.75rem 0; }}
    input, button {{
      font: inherit;
      width: 100%;
      box-sizing: border-box;
    }}
    input {{
      padding: 0.8rem;
      border: 1px solid #b7b0a4;
      border-radius: 10px;
    }}
    button {{
      margin-top: 0.6rem;
      padding: 0.9rem;
      border: 0;
      border-radius: 12px;
      background: #1f4b3a;
      color: white;
    }}
    button.secondary {{ background: #3f3a33; }}
    .instruction {{
      background: white;
      border-left: 6px solid #1f4b3a;
      padding: 0.9rem 1rem;
      margin: 1rem 0;
    }}
    .bad {{ border-left-color: #8a3b2a; }}
    .live {{
      position: sticky;
      top: 0;
      background: #1f4b3a;
      color: white;
      margin: -1.25rem -1rem 1rem;
      padding: 0.7rem 1rem;
    }}
    .live.stale {{ background: #5c564c; }}
    .foot {{ margin-top: 2rem; color: #5c564c; font-size: 0.9rem; }}
    svg.chart {{
      width: 100%;
      height: auto;
      background: white;
      border: 1px solid #d9d2c5;
      border-radius: 12px;
    }}
    h2 {{ font-size: 1.1rem; margin: 1.2rem 0 0.4rem; }}
  </style>
</head>
<body>
  <main>
    <p id="live-voltage" class="live">Open circuit …</p>
    {body}
  </main>
  <script>
    async function refreshVoltage() {{
      const el = document.getElementById("live-voltage");
      try {{
        const response = await fetch("/voltage");
        const reading = await response.json();
        if (reading.open_circuit_mv == null) {{
          el.textContent = "Open circuit —";
          el.className = "live stale";
          return;
        }}
        const volts = (reading.open_circuit_mv / 1000).toFixed(2);
        if (reading.age_ms > {VOLTAGE_STALE_MS}) {{
          el.textContent = "Open circuit " + volts + " V, not live";
          el.className = "live stale";
        }} else {{
          el.textContent = "Open circuit " + volts + " V";
          el.className = "live";
        }}
      }} catch (error) {{
        el.textContent = "Open circuit —";
        el.className = "live stale";
      }}
    }}
    refreshVoltage();
    setInterval(refreshVoltage, 200);
  </script>
</body>
</html>
"""
    return HTMLResponse(document)


def home_page() -> HTMLResponse:
    with connect() as conn:
        batteries = conn.execute(
            "select id, label, location from batteries order by lower(label)"
        ).fetchall()
    items = []
    for battery in batteries:
        items.append(
            f'<a class="card" href="/batteries/{battery["id"]}">'
            f"<strong>{html.escape(battery['label'])}</strong>"
            f'<p class="where">{location_text(battery["location"])}</p>'
            f"</a>"
        )
    listing = "\n".join(items) or "<p>No batteries yet.</p>"
    body = f"""
    <h1>Batteries</h1>
    {listing}
    <form method="post" action="/batteries">
      <label for="label">Add a battery</label>
      <input id="label" name="label" maxlength="32" required autocomplete="off">
      <button type="submit">Add battery</button>
    </form>
    <p class="foot">On a phone, open http://{html.escape(lan_ip())}:8080</p>
    """
    return page("Batteries", body)


def ohms_text(milliohm: int | None) -> str:
    if milliohm is None:
        return "not estimated"
    if milliohm >= 1000:
        return f"{milliohm / 1000:.2f} Ω"
    return f"{milliohm} mΩ"


def move_text(location: str) -> str:
    if location == "on_charger":
        return "Take off"
    return "Put on"


def short_when(value: datetime | None) -> str:
    if value is None:
        return ""
    if value.tzinfo is not None:
        value = value.astimezone()
    return value.strftime("%b %-d, %-I:%M %p")


def signed_change(newer: int | None, older: int | None, show) -> str | None:
    if newer is None or older is None:
        return None
    delta = newer - older
    if delta == 0:
        return "unchanged"
    direction = "up" if delta > 0 else "down"
    return f"{direction} {show(abs(delta))}"


def history_svg(values: list[float], label) -> str:
    """One point per test. Zero stays at the bottom so one odd point stays small."""
    if not values:
        return ""
    width = 640
    height = 180
    pad_x = 58
    pad_y = 28
    peak = max(values)
    floor = min(0.0, min(values))
    top = max(peak * 1.15, floor + 1.0)

    def x_of(index: int) -> float:
        if len(values) == 1:
            return pad_x + (width - pad_x - 16) / 2
        return pad_x + index / (len(values) - 1) * (width - pad_x - 16)

    def y_of(value: float) -> float:
        return height - pad_y - (value - floor) / (top - floor) * (height - pad_y - 16)

    poly = " ".join(f"{x_of(i):.1f},{y_of(value):.1f}" for i, value in enumerate(values))
    dots = "\n".join(
        f'<circle cx="{x_of(i):.1f}" cy="{y_of(value):.1f}" r="4" fill="#1f4b3a"/>'
        for i, value in enumerate(values)
    )
    return f"""
    <svg class="chart" viewBox="0 0 {width} {height}" role="img">
      <line x1="{pad_x}" y1="12" x2="{pad_x}" y2="{height - pad_y}" stroke="#b7b0a4"/>
      <line x1="{pad_x}" y1="{height - pad_y}" x2="{width - 8}" y2="{height - pad_y}" stroke="#b7b0a4"/>
      <polyline fill="none" stroke="#1f4b3a" stroke-width="2" points="{poly}"/>
      {dots}
      <text x="4" y="24" font-size="14" fill="#5c564c">{html.escape(label(top))}</text>
      <text x="4" y="{height - pad_y}" font-size="14" fill="#5c564c">{html.escape(label(floor))}</text>
      <text x="{pad_x}" y="{height - 6}" font-size="14" fill="#5c564c">older</text>
      <text x="{width - 70}" y="{height - 6}" font-size="14" fill="#5c564c">newer</text>
    </svg>
    """


def battery_history(battery_id: uuid.UUID) -> list[dict]:
    with connect() as conn:
        return conn.execute(
            """
            select id, open_circuit_mv, internal_resistance_milliohm,
                   resistance_load, location_at_request, requested_at
            from tests
            where battery_id = %s and status in ('passed', 'failed')
            order by requested_at desc
            limit 12
            """,
            (battery_id,),
        ).fetchall()


def history_html(tests: list[dict]) -> str:
    if not tests:
        return "<p class=\"where\">No finished tests yet.</p>"
    latest = tests[0]
    previous = tests[1] if len(tests) > 1 else None
    voltage_change = None
    resistance_change = None
    if previous is not None:
        voltage_change = signed_change(
            latest["open_circuit_mv"], previous["open_circuit_mv"], millivolts
        )
        resistance_change = signed_change(
            latest["internal_resistance_milliohm"],
            previous["internal_resistance_milliohm"],
            ohms_text,
        )
    change_bits = []
    if voltage_change:
        change_bits.append(f"Open circuit {voltage_change}.")
    if resistance_change:
        change_bits.append(f"Resistance {resistance_change}.")
    change = f"<p>{html.escape(' '.join(change_bits))}</p>" if change_bits else ""
    summary = (
        f"<p><a href=\"/tests/{latest['id']}\">"
        f"{html.escape(millivolts(latest['open_circuit_mv']))} open circuit. "
        f"{html.escape(resistance_text(latest['internal_resistance_milliohm'], latest['resistance_load']))}"
        f"</a></p>{change}"
    )

    chronological = list(reversed(tests))
    volts = [
        row["open_circuit_mv"] / 1000
        for row in chronological
        if row["open_circuit_mv"] is not None
    ]
    ohms = [
        float(row["internal_resistance_milliohm"])
        for row in chronological
        if row["internal_resistance_milliohm"] is not None
    ]
    charts = ""
    if volts:
        charts += "<h2>Open circuit</h2>" + history_svg(
            volts, lambda value: f"{value:.2f} V"
        )
    if ohms:
        charts += "<h2>Internal resistance</h2>" + history_svg(
            ohms, lambda value: ohms_text(int(round(value)))
        )

    rows = []
    for row in tests:
        rows.append(
            f'<a class="card" href="/tests/{row["id"]}">'
            f"<strong>{html.escape(short_when(row['requested_at']))}</strong>"
            f"<p>{move_text(row['location_at_request'])}</p>"
            f"<p class=\"where\">{html.escape(millivolts(row['open_circuit_mv']))}, "
            f"{html.escape(ohms_text(row['internal_resistance_milliohm']))}</p>"
            f"</a>"
        )
    return summary + charts + "<h2>Recent tests</h2>" + "\n".join(rows)


def battery_page(battery_id: uuid.UUID) -> HTMLResponse:
    with connect() as conn:
        battery = conn.execute(
            "select id, label, location from batteries where id = %s",
            (battery_id,),
        ).fetchone()
    if battery is None:
        raise HTTPException(404, "No such battery")
    other = other_location(battery["location"])
    body = f"""
    <p><a href="/">All batteries</a></p>
    <h1>Battery {html.escape(battery["label"])}</h1>
    <p class="where">{location_text(battery["location"])}</p>
    <form method="post" action="/batteries/{battery["id"]}/test">
      <button type="submit">Test this battery</button>
    </form>
    {history_html(battery_history(battery_id))}
    <form method="post" action="/batteries/{battery["id"]}/location">
      <input type="hidden" name="location" value="{other}">
      <button class="secondary" type="submit">It is actually {location_text(other).lower()}</button>
    </form>
    """
    return page(battery["label"], body)


# NOYITO 30 A / 75 mV shunt: 2.5 mΩ, so microvolts * 0.4 is milliamps.
UV_TO_MA = 0.4


def stored_payload(test: dict) -> dict:
    raw = test.get("raw")
    if isinstance(raw, str):
        try:
            raw = json.loads(raw)
        except json.JSONDecodeError:
            return {}
    return raw if isinstance(raw, dict) else {}


def sample_points(samples) -> list[tuple[int, float]]:
    if not isinstance(samples, list):
        return []
    points = []
    for sample in samples:
        if not isinstance(sample, dict):
            continue
        try:
            points.append((int(sample["t_ms"]), int(sample["uv"]) * UV_TO_MA))
        except (KeyError, TypeError, ValueError):
            continue
    return points


def mean_ma(points: list[tuple[int, float]]) -> int | None:
    if not points:
        return None
    return int(round(sum(value for _, value in points) / len(points)))


def mean_mv(samples) -> int | None:
    if not isinstance(samples, list):
        return None
    values = []
    for sample in samples:
        if not isinstance(sample, dict):
            continue
        try:
            values.append(int(sample["mv"]))
        except (KeyError, TypeError, ValueError):
            continue
    if not values:
        return None
    return int(round(sum(values) / len(values)))


def milliohm_from_drop(delta_mv: int, delta_ma: int) -> int | None:
    if delta_mv <= 0 or delta_ma <= 0:
        return None
    return int(round(delta_mv * 1000 / delta_ma))


def voltage_points(samples) -> list[tuple[int, int]]:
    if not isinstance(samples, list):
        return []
    points = []
    for sample in samples:
        if not isinstance(sample, dict):
            continue
        try:
            points.append((int(sample["t_ms"]), int(sample["mv"])))
        except (KeyError, TypeError, ValueError):
            continue
    return points


def chart_svg(
    points: list[tuple[int, float]],
    voltage: list[tuple[int, int]] | None = None,
    open_mv: int | None = None,
) -> str:
    """Current from zero, and terminal voltage on its own scale.

    Current keeps zero at the bottom and the full 500 ms pulse, so a
    short trace stays in proportion. Voltage is scaled around the sag
    from open circuit, with at least a 0.5 V window so a flat trace
    does not fill the chart.
    """
    if not points and not voltage:
        return ""
    width = 640
    height = 240
    pad_left = 58
    pad_right = 64 if voltage else 16
    pad_y = 28
    times = [point[0] for point in points]
    if voltage:
        times.extend(point[0] for point in voltage)
    t1 = max(500, max(times))
    plot_h = height - pad_y - 16

    def x_of(t_ms: int) -> float:
        return pad_left + t_ms / t1 * (width - pad_left - pad_right)

    current_markup = ""
    current_labels = ""
    if points:
        peak = max(point[1] for point in points)
        floor = min(0.0, min(point[1] for point in points))
        y_top = max(peak * 1.15, 1.0)
        span_y = y_top - floor

        def y_current(milliamps: float) -> float:
            return height - pad_y - (milliamps - floor) / span_y * plot_h

        poly = " ".join(f"{x_of(t_ms):.1f},{y_current(value):.1f}" for t_ms, value in points)
        dots = "\n".join(
            f'<circle cx="{x_of(t_ms):.1f}" cy="{y_current(value):.1f}" r="3.5" fill="#1f4b3a"/>'
            for t_ms, value in points
        )
        use_amps = y_top >= 1000

        def current_label(milliamps: float) -> str:
            if use_amps:
                return f"{milliamps / 1000:.2f} A"
            return f"{milliamps:.0f} mA"

        current_markup = f"""
      <polyline fill="none" stroke="#1f4b3a" stroke-width="2" points="{poly}"/>
      {dots}"""
        current_labels = f"""
      <text x="4" y="24" font-size="14" fill="#1f4b3a">{html.escape(current_label(y_top))}</text>
      <text x="4" y="{height - pad_y}" font-size="14" fill="#1f4b3a">{html.escape(current_label(floor))}</text>"""

    voltage_markup = ""
    voltage_labels = ""
    if voltage:
        levels = [point[1] for point in voltage]
        if open_mv is not None:
            levels.append(open_mv)
        low = min(levels)
        high = max(levels)
        span = max(high - low, 500)
        mid = (high + low) / 2
        v_floor = mid - span / 2 - span * 0.15
        v_top = mid + span / 2 + span * 0.15
        v_span = v_top - v_floor

        def y_voltage(millivolts_value: float) -> float:
            return height - pad_y - (millivolts_value - v_floor) / v_span * plot_h

        vpoly = " ".join(f"{x_of(t_ms):.1f},{y_voltage(value):.1f}" for t_ms, value in voltage)
        vdots = "\n".join(
            f'<circle cx="{x_of(t_ms):.1f}" cy="{y_voltage(value):.1f}" r="3.5" fill="#8a4b08"/>'
            for t_ms, value in voltage
        )
        open_line = ""
        if open_mv is not None:
            y_open = y_voltage(open_mv)
            open_line = (
                f'<line x1="{pad_left}" y1="{y_open:.1f}" x2="{width - pad_right}" '
                f'y2="{y_open:.1f}" stroke="#8a4b08" stroke-dasharray="4 4"/>'
            )
        voltage_markup = f"""
      {open_line}
      <polyline fill="none" stroke="#8a4b08" stroke-width="2" points="{vpoly}"/>
      {vdots}"""
        voltage_labels = f"""
      <text x="{width - pad_right + 6}" y="24" font-size="14" fill="#8a4b08">{v_top / 1000:.2f} V</text>
      <text x="{width - pad_right + 6}" y="{height - pad_y}" font-size="14" fill="#8a4b08">{v_floor / 1000:.2f} V</text>"""

    counts = f"{len(points)} current samples"
    if voltage:
        counts = f"{counts}, {len(voltage)} voltage samples"
    return f"""
    <svg class="chart" viewBox="0 0 {width} {height}" role="img">
      <line x1="{pad_left}" y1="12" x2="{pad_left}" y2="{height - pad_y}" stroke="#b7b0a4"/>
      <line x1="{pad_left}" y1="{height - pad_y}" x2="{width - pad_right}" y2="{height - pad_y}" stroke="#b7b0a4"/>
      {current_markup}
      {voltage_markup}
      {current_labels}
      {voltage_labels}
      <text x="{pad_left}" y="{height - 6}" font-size="14" fill="#5c564c">0 ms</text>
      <text x="{width - pad_right - 52}" y="{height - 6}" font-size="14" fill="#5c564c">{t1} ms</text>
    </svg>
    <p class="where">{counts}</p>
    """


# The heavy-load part is marked 0.5 ohm. Measured 11.14 V at 19.8 A.
HEAVY_LOAD_OHMS = 0.563


def estimate_resistance(
    open_circuit_mv: int | None,
    payload: dict,
    ma_10: int | None,
    ma_05: int | None,
) -> tuple[int | None, str | None]:
    """Ohms inside the battery from the terminal voltage while each load is on.

    With both loads, divide the voltage difference by the current difference.
    One loaded voltage uses the drop from the open-circuit reading. Older
    results have no loaded voltage, so those still subtract the load resistance.
    """
    if open_circuit_mv is None or open_circuit_mv <= 0:
        return None, None
    v10 = mean_mv(payload.get("load_10_ohm_mv"))
    v05 = mean_mv(payload.get("load_05_ohm_mv"))
    if (
        v10 is not None
        and v05 is not None
        and ma_10 is not None
        and ma_05 is not None
        and ma_10 >= 20
        and ma_05 >= 100
    ):
        both = milliohm_from_drop(v10 - v05, ma_05 - ma_10)
        if both is not None:
            return both, "both loads"
    if v05 is not None and ma_05 is not None and ma_05 >= 100:
        heavy = milliohm_from_drop(open_circuit_mv - v05, ma_05)
        if heavy is not None:
            return heavy, "0.5 ohm"
    if v10 is not None and ma_10 is not None and ma_10 >= 20:
        light = milliohm_from_drop(open_circuit_mv - v10, ma_10)
        if light is not None:
            return light, "10 ohm"
    voc = open_circuit_mv / 1000
    choices = (
        (HEAVY_LOAD_OHMS, "load_05_ohm", ma_05, 100, "0.5 ohm"),
        (10.0, "load_10_ohm", ma_10, 20, "10 ohm"),
    )
    for ohms, key, reported_ma, minimum_ma, name in choices:
        points = sample_points(payload.get(key))
        current_ma = reported_ma if reported_ma is not None else mean_ma(points)
        if current_ma is None or current_ma < minimum_ma:
            continue
        amps = current_ma / 1000
        sag = voc - amps * ohms
        if sag <= 0:
            continue
        return int(round(sag / amps * 1000)), name
    return None, None


def resistance_text(milliohm: int | None, load_name: str | None) -> str:
    if milliohm is None:
        return "Internal resistance was not estimated."
    if milliohm >= 1000:
        shown = f"{milliohm / 1000:.2f} Ω"
    else:
        shown = f"{milliohm} mΩ"
    if load_name == "both loads":
        return f"Internal resistance {shown}, from the two load voltages."
    if load_name:
        return f"Internal resistance {shown}, from the {load_name} load."
    return f"Internal resistance {shown}."


def readings_html(test: dict) -> str:
    payload = stored_payload(test)
    charts = []
    for title, current_key, voltage_key in (
        ("10 ohm load", "load_10_ohm", "load_10_ohm_mv"),
        ("0.5 ohm load", "load_05_ohm", "load_05_ohm_mv"),
    ):
        points = sample_points(payload.get(current_key))
        volts = voltage_points(payload.get(voltage_key))
        if not points and not volts:
            continue
        charts.append(
            f"<h2>{title}</h2>{chart_svg(points, volts, test.get('open_circuit_mv'))}"
        )
    graph = "\n".join(charts)
    terminals = []
    for title, key in (("10 ohm", "load_10_ohm_mv"), ("0.5 ohm", "load_05_ohm_mv")):
        terminal_mv = mean_mv(payload.get(key))
        if terminal_mv is None:
            continue
        terminals.append(f"<p>{title} terminal {millivolts(terminal_mv)}</p>")
    terminal_html = "\n".join(terminals)
    return (
        "<p>Open circuit "
        f"{millivolts(test['open_circuit_mv'])}</p>"
        "<p>10 ohm load "
        f"{milliamps(test['load_10_ohm_ma'])}</p>"
        "<p>0.5 ohm load "
        f"{milliamps(test['load_05_ohm_ma'])}</p>"
        f"{terminal_html}"
        f"<p>{html.escape(resistance_text(test.get('internal_resistance_milliohm'), test.get('resistance_load')))}</p>"
        f"{graph}"
    )


def test_page(test_id: uuid.UUID) -> HTMLResponse:
    with connect() as conn:
        test = conn.execute(
            """
            select t.*, b.label
            from tests t
            join batteries b on b.id = t.battery_id
            where t.id = %s
            """,
            (test_id,),
        ).fetchone()
    if test is None:
        raise HTTPException(404, "No such test")
    if test["status"] == "pending":
        body = f"""
        <h1>Testing battery {html.escape(test["label"])}</h1>
        <p>Waiting for the tester.</p>
        """
        return page("Testing", body, refresh=True)
    finished = test["finished_at"]
    if (
        test["status"] == "timed_out"
        and finished is not None
        and (datetime.now(finished.tzinfo) - finished).total_seconds() < 60
    ):
        body = f"""
        <h1>Testing battery {html.escape(test["label"])}</h1>
        <p>The tester is late. Still waiting for the measurement.</p>
        """
        return page("Testing", body, refresh=True)
    status_text = {
        "passed": "Passed",
        "failed": "Failed",
        "timed_out": "No answer",
    }[test["status"]]
    kind = "bad" if test["status"] != "passed" else ""
    moved = ""
    if test["status"] == "passed":
        destination = other_location(test["location_at_request"])
        verb = (
            "I took it off the charger"
            if destination == "off_charger"
            else "I put it on a charger"
        )
        moved = f"""
        <form method="post" action="/tests/{test["id"]}/moved">
          <button type="submit">{verb}</button>
        </form>
        """
    body = f"""
    <p><a href="/batteries/{test["battery_id"]}">Battery {html.escape(test["label"])}</a></p>
    <h1>{status_text}</h1>
    <div class="instruction {kind}"><p>{html.escape(test["instruction"] or "")}</p></div>
    {readings_html(test)}
    {moved}
    """
    return page(test["label"], body)


def judge(payload: dict) -> bool:
    if "ok" in payload and payload["ok"] is not None:
        return bool(payload["ok"])
    reading = payload.get("open_circuit_mv")
    if reading is None:
        return False
    return int(reading) >= MIN_OPEN_CIRCUIT_MV


def optional_int(payload: dict, key: str) -> int | None:
    value = payload.get(key)
    if value is None or value == "":
        return None
    return int(value)


def finish_test(test_id: uuid.UUID, payload: dict) -> None:
    passed = judge(payload)
    with connect() as conn:
        row = conn.execute(
            """
            select t.status, t.location_at_request, b.label
            from tests t
            join batteries b on b.id = t.battery_id
            where t.id = %s
            """,
            (test_id,),
        ).fetchone()
        if row is None or row["status"] not in ("pending", "timed_out"):
            conn.rollback()
            return
        text = instruction_for(row["label"], row["location_at_request"], passed, False)
        ma_10 = optional_int(payload, "load_10_ohm_ma")
        ma_05 = optional_int(payload, "load_05_ohm_ma")
        if ma_10 is None:
            ma_10 = mean_ma(sample_points(payload.get("load_10_ohm")))
        if ma_05 is None:
            ma_05 = mean_ma(sample_points(payload.get("load_05_ohm")))
        open_circuit_mv = optional_int(payload, "open_circuit_mv")
        resistance_milliohm, resistance_load = estimate_resistance(
            open_circuit_mv, payload, ma_10, ma_05
        )
        conn.execute(
            """
            update tests
            set status = %s,
                instruction = %s,
                open_circuit_mv = %s,
                load_10_ohm_ma = %s,
                load_05_ohm_ma = %s,
                raw = %s,
                internal_resistance_milliohm = %s,
                resistance_load = %s,
                finished_at = now()
            where id = %s and status in ('pending', 'timed_out')
            """,
            (
                "passed" if passed else "failed",
                text,
                open_circuit_mv,
                ma_10,
                ma_05,
                json.dumps(payload),
                resistance_milliohm,
                resistance_load,
                test_id,
            ),
        )
        conn.commit()


def handle_voltage(data: bytes) -> None:
    try:
        payload = json.loads(data.decode())
        millivolts = int(payload["open_circuit_mv"])
    except (ValueError, KeyError, UnicodeError, json.JSONDecodeError):
        return
    with _voltage_lock:
        _voltage["open_circuit_mv"] = millivolts
        _voltage["at"] = time.monotonic()


def handle_result(data: bytes) -> None:
    try:
        payload = json.loads(data.decode())
        test_id = uuid.UUID(str(payload["test_id"]))
    except (ValueError, KeyError, UnicodeError, json.JSONDecodeError):
        return
    try:
        finish_test(test_id, payload)
    except (TypeError, ValueError):
        return


def sweep_timeouts() -> None:
    with connect() as conn:
        rows = conn.execute(
            """
            select t.id, t.location_at_request, b.label
            from tests t
            join batteries b on b.id = t.battery_id
            where t.status = 'pending'
              and t.requested_at < now() - make_interval(secs => %s)
            """,
            (TEST_TIMEOUT_S,),
        ).fetchall()
        for row in rows:
            conn.execute(
                """
                update tests
                set status = 'timed_out',
                    instruction = %s,
                    finished_at = now()
                where id = %s and status = 'pending'
                """,
                (
                    instruction_for(row["label"], row["location_at_request"], False, True),
                    row["id"],
                ),
            )
        conn.commit()


async def nats_main() -> None:
    global _nats_loop, _nats_client
    _nats_loop = asyncio.get_running_loop()
    _nats_client = await nats.connect(NATS_URL)

    async def on_message(msg) -> None:
        handle_result(msg.data)

    async def on_voltage(msg) -> None:
        handle_voltage(msg.data)

    await _nats_client.subscribe(RESULT_SUBJECT, cb=on_message)
    await _nats_client.subscribe(VOLTAGE_SUBJECT, cb=on_voltage)
    while not _stop.is_set():
        sweep_timeouts()
        await asyncio.sleep(1)
    await _nats_client.drain()


def start_nats() -> None:
    global _thread

    def runner() -> None:
        asyncio.run(nats_main())

    _thread = threading.Thread(target=runner, name="nats", daemon=True)
    _thread.start()


def publish_request(payload: dict) -> None:
    if _nats_client is None or _nats_loop is None:
        raise RuntimeError("NATS is not connected")
    future = asyncio.run_coroutine_threadsafe(
        _nats_client.publish(REQUEST_SUBJECT, json.dumps(payload).encode()),
        _nats_loop,
    )
    future.result(timeout=3)


@asynccontextmanager
async def lifespan(_app: FastAPI):
    apply_schema()
    start_nats()
    yield
    _stop.set()


app = FastAPI(lifespan=lifespan)


@app.get("/", response_class=HTMLResponse)
def home():
    return home_page()


@app.get("/voltage")
def voltage():
    with _voltage_lock:
        millivolts = _voltage["open_circuit_mv"]
        seen_at = _voltage["at"]
    if seen_at is None:
        return {"open_circuit_mv": None, "age_ms": None}
    return {
        "open_circuit_mv": millivolts,
        "age_ms": int((time.monotonic() - seen_at) * 1000),
    }


@app.post("/batteries")
def add_battery(label: str = Form(...)):
    clean = " ".join(label.split())
    if not clean or len(clean) > 32:
        raise HTTPException(400, "Battery label must be 1 to 32 characters")
    battery_id = uuid.uuid4()
    try:
        with connect() as conn:
            conn.execute(
                """
                insert into batteries (id, label, location)
                values (%s, %s, 'on_charger')
                """,
                (battery_id, clean),
            )
            conn.commit()
    except psycopg.errors.UniqueViolation:
        raise HTTPException(409, "That battery label already exists") from None
    return RedirectResponse(f"/batteries/{battery_id}", status_code=303)


@app.get("/batteries/{battery_id}", response_class=HTMLResponse)
def show_battery(battery_id: uuid.UUID):
    return battery_page(battery_id)


@app.post("/batteries/{battery_id}/location")
def correct_location(battery_id: uuid.UUID, location: str = Form(...)):
    if location not in ("on_charger", "off_charger"):
        raise HTTPException(400, "Unknown place")
    with connect() as conn:
        updated = conn.execute(
            """
            update batteries
            set location = %s, updated_at = now()
            where id = %s
            """,
            (location, battery_id),
        )
        conn.commit()
        if updated.rowcount == 0:
            raise HTTPException(404, "No such battery")
    return RedirectResponse(f"/batteries/{battery_id}", status_code=303)


@app.post("/batteries/{battery_id}/test")
def start_test(battery_id: uuid.UUID):
    test_id = uuid.uuid4()
    with connect() as conn:
        battery = conn.execute(
            "select id, label, location from batteries where id = %s",
            (battery_id,),
        ).fetchone()
        if battery is None:
            raise HTTPException(404, "No such battery")
        try:
            conn.execute(
                """
                insert into tests (id, battery_id, location_at_request, status)
                values (%s, %s, %s, 'pending')
                """,
                (test_id, battery_id, battery["location"]),
            )
            conn.commit()
        except psycopg.errors.UniqueViolation:
            conn.rollback()
            raise HTTPException(409, "A test is already running") from None
    payload = {
        "test_id": str(test_id),
        "battery_id": str(battery["id"]),
        "label": battery["label"],
        "location": battery["location"],
    }
    try:
        publish_request(payload)
    except Exception:
        with connect() as conn:
            conn.execute(
                """
                update tests
                set status = 'failed',
                    instruction = %s,
                    finished_at = now()
                where id = %s
                """,
                (
                    f"Could not reach the tester. Leave battery {battery['label']} where it is.",
                    test_id,
                ),
            )
            conn.commit()
    return RedirectResponse(f"/tests/{test_id}", status_code=303)


@app.get("/tests/{test_id}", response_class=HTMLResponse)
def show_test(test_id: uuid.UUID):
    return test_page(test_id)


@app.post("/tests/{test_id}/moved")
def mark_moved(test_id: uuid.UUID):
    with connect() as conn:
        test = conn.execute(
            """
            select id, battery_id, status, location_at_request
            from tests
            where id = %s
            """,
            (test_id,),
        ).fetchone()
        if test is None:
            raise HTTPException(404, "No such test")
        if test["status"] != "passed":
            raise HTTPException(409, "This test did not allow a move")
        destination = other_location(test["location_at_request"])
        conn.execute(
            """
            update batteries
            set location = %s, updated_at = now()
            where id = %s
            """,
            (destination, test["battery_id"]),
        )
        conn.commit()
    return RedirectResponse(f"/batteries/{test['battery_id']}", status_code=303)
