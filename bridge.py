#!/usr/bin/env python3
# bridge.py: ESP32 cube <-> Linux kernel modules (cube_core + cube_study)
#            + Spotify playlist control + Open-Meteo/wttr.in weather + modern web UI
# run:  sudo python3 ~/cube_project/bridge.py [serial_port]
import json
import os
import pwd
import re
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import atexit
import shutil
import signal
import socket
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import serial  # apt: python3-serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
BAUD = 115200
WEB_PORT = 8080
CITY = "Cairo"
LAT = 30.0444
LON = 31.2357
HERE = os.path.dirname(os.path.abspath(__file__))

CTRL = "/dev/cube_ctrl"
STATUS = "/proc/cube_status"
STUDY = "/proc/cube_study"
SONG = "/tmp/cube_now_playing.txt"
PLAYLIST_FILE = os.path.join(HERE, "playlist_id.txt")
SETTINGS_FILE = os.path.join(HERE, "cube_settings.json")
DEFAULT_PLAYLIST_ID = "37i9dQZF1DWWQRwui0ExPn"

THEMES = ("clock", "eye", "todo", "weather")

state_lock = threading.Lock()
settings = {
    "theme": "eye",
    "tasks": [],  # list of {"id": int, "text": str, "done": bool}
}
next_task_id = 1

weather = {
    "city": CITY,
    "temp": "", "feels": "", "humid": "", "wind": "",
    "rain": "", "press": "", "vis": "", "desc": "",
    "source": "", "updated": "", "error": "",
}
song_info = {"track": "", "status": "Paused"}

ser = None
serial_lock = threading.Lock()
force_fast = threading.Event()
force_slow = threading.Event()
weather_trigger = threading.Event()


# ---------- persistence ----------
def load_settings():
    global next_task_id
    try:
        with open(SETTINGS_FILE, "r", encoding="utf-8") as f:
            raw = json.load(f)
    except (OSError, ValueError):
        return
    with state_lock:
        if raw.get("theme") in THEMES:
            settings["theme"] = raw["theme"]
        loaded = []
        max_id = 0
        for item in raw.get("tasks", []):
            if isinstance(item, str):
                text = clean_task_text(item)
                if text:
                    max_id += 1
                    loaded.append({"id": max_id, "text": text, "done": False})
            elif isinstance(item, dict):
                text = clean_task_text(item.get("text", ""))
                if text:
                    tid = int(item.get("id") or (max_id + 1))
                    max_id = max(max_id, tid)
                    loaded.append({"id": tid, "text": text, "done": bool(item.get("done", False))})
        settings["tasks"] = loaded
        next_task_id = max_id + 1


def save_settings():
    with state_lock:
        snapshot = {"theme": settings["theme"], "tasks": list(settings["tasks"])}
    tmp = SETTINGS_FILE + ".tmp"
    try:
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(snapshot, f, indent=2)
        os.chmod(tmp, 0o644)
        os.replace(tmp, SETTINGS_FILE)
    except OSError as e:
        print("cannot save settings:", e, flush=True)


def clean_task_text(text):
    return str(text or "").replace("|", " ").replace("\n", " ").strip()[:19]


def active_todo_texts():
    with state_lock:
        return [t["text"] for t in settings["tasks"] if not t["done"]][:4]


# ---------- helpers ----------
def send(text):
    with serial_lock:
        if ser is None:
            return
        try:
            ser.write((text + "\n").encode("ascii", errors="ignore"))
        except (serial.SerialException, OSError):
            pass


def read_kv(path):
    data = {}
    try:
        with open(path) as f:
            for line in f:
                if "=" in line:
                    k, v = line.strip().split("=", 1)
                    data[k] = v
    except OSError:
        pass
    return data


def read_param(name):
    try:
        with open("/sys/module/cube_study/parameters/" + name) as f:
            return f.read().strip()
    except OSError:
        return ""


def extract_playlist_id(raw):
    raw = str(raw or "").strip()
    m = re.search(
        r"(?:open\.spotify\.com/(?:intl-[a-z]{2}/)?playlist/|spotify:playlist:)([A-Za-z0-9]{15,30})",
        raw,
    )
    if m:
        return m.group(1)
    if re.fullmatch(r"[A-Za-z0-9]{22}", raw):
        return raw
    return None


def read_playlist_id():
    try:
        with open(PLAYLIST_FILE) as f:
            pid = f.read().strip()
        if pid:
            return pid
    except OSError:
        pass
    return DEFAULT_PLAYLIST_ID


def save_playlist_id(pid):
    tmp = PLAYLIST_FILE + ".tmp"
    with open(tmp, "w") as f:
        f.write(pid + "\n")
    os.chmod(tmp, 0o644)
    os.replace(tmp, PLAYLIST_FILE)


def run_playerctl(*args):
    cmd = ["playerctl", "-p", "spotify", *args]
    if os.geteuid() == 0 and os.environ.get("SUDO_USER"):
        user = os.environ["SUDO_USER"]
        uid = os.environ.get("SUDO_UID")
        if not uid:
            try:
                uid = str(pwd.getpwnam(user).pw_uid)
            except KeyError:
                uid = None
        if uid:
            cmd = [
                "sudo", "-u", user, "env",
                f"XDG_RUNTIME_DIR=/run/user/{uid}",
                f"DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/{uid}/bus",
                *cmd,
            ]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=2)
        return res.stdout.strip() if res.returncode == 0 else ""
    except (OSError, subprocess.SubprocessError):
        return ""


def set_mode(value):
    value = value.strip()
    if value not in ("0", "1", "2"):
        return
    try:
        fd = os.open(CTRL, os.O_WRONLY)
        try:
            os.write(fd, (value + "\n").encode("ascii"))
        finally:
            os.close(fd)
        print("mode ->", value, flush=True)
        force_fast.set()
        force_slow.set()
    except OSError as e:
        print("cannot write", CTRL, e, flush=True)


def set_pomodoro(work, rest):
    if os.geteuid() != 0:
        return False, "Run bridge.py with sudo to reload cube_study.ko."
    try:
        work, rest = int(work), int(rest)
    except (TypeError, ValueError):
        return False, "Enter whole numbers for Work and Rest."
    if not (5 <= work <= 7200 and 5 <= rest <= 3600):
        return False, "Work must be 5-7200 s and Rest 5-3600 s."
    subprocess.run(["rmmod", "cube_study"], stderr=subprocess.DEVNULL)
    result = subprocess.run([
        "insmod", os.path.join(HERE, "cube_study.ko"),
        f"work_sec={work}", f"rest_sec={rest}",
    ])
    force_fast.set()
    if result.returncode == 0:
        return True, f"Applied: {work}s work / {rest}s rest."
    return False, "insmod failed — check cube_study.ko exists in ~/cube_project."


# ---------- weather providers (Open-Meteo primary, wttr.in fallback) ----------
def wmo_to_label(code):
    try:
        c = int(code)
    except (TypeError, ValueError):
        return "CLEAR"
    if c == 0:
        return "CLEAR"
    if c == 1:
        return "SUNNY"
    if c == 2:
        return "PT CLOUDY"
    if c == 3:
        return "OVERCAST"
    if c in (45, 48):
        return "MIST"
    if c in (51, 53, 55, 56, 57):
        return "DRIZZLE"
    if c in (61, 63, 65, 66, 67, 80, 81, 82):
        return "RAIN"
    if c in (71, 73, 75, 77, 85, 86):
        return "SNOW"
    if c in (95, 96, 99):
        return "STORM"
    return "CLOUDY"


def fetch_open_meteo():
    url = (
        f"https://api.open-meteo.com/v1/forecast"
        f"?latitude={LAT}&longitude={LON}"
        f"&current=temperature_2m,relative_humidity_2m,apparent_temperature,"
        f"weather_code,pressure_msl,wind_speed_10m"
        f"&hourly=precipitation_probability,visibility"
        f"&forecast_days=1&timezone=Africa%2FCairo"
    )
    req = urllib.request.Request(url, headers={"User-Agent": "SmartCube/1.0"})
    with urllib.request.urlopen(req, timeout=12) as r:
        data = json.loads(r.read().decode("utf-8", errors="ignore"))

    cur = data["current"]
    hourly = data.get("hourly", {})
    times = hourly.get("time", [])
    cur_prefix = str(cur.get("time", ""))[:13]
    idx = 0
    for i, t in enumerate(times):
        if str(t)[:13] == cur_prefix:
            idx = i
            break
    else:
        if times:
            idx = min(int(time.strftime("%H")), len(times) - 1)

    rain_list = hourly.get("precipitation_probability", [])
    vis_list = hourly.get("visibility", [])

    rain_val = rain_list[idx] if idx < len(rain_list) else None
    vis_val = vis_list[idx] if idx < len(vis_list) else None

    return {
        "temp": str(int(round(float(cur["temperature_2m"])))),
        "feels": str(int(round(float(cur.get("apparent_temperature", cur["temperature_2m"]))))),
        "humid": f"{int(round(float(cur.get('relative_humidity_2m', 0))))}%",
        "wind": f"{int(round(float(cur.get('wind_speed_10m', 0))))}km",
        "rain": f"{int(round(float(rain_val)))}%" if rain_val is not None else "0%",
        "press": f"{int(round(float(cur.get('pressure_msl', 1013))))}hPa",
        "vis": f"{max(0, int(round(float(vis_val) / 1000.0)))}km" if vis_val is not None else "--km",
        "desc": wmo_to_label(cur.get("weather_code", 0)),
        "source": "Open-Meteo",
    }


def fetch_wttrin():
    url = "https://wttr.in/%s?format=j1" % urllib.parse.quote(CITY)
    req = urllib.request.Request(url, headers={"User-Agent": "curl/8.0"})
    with urllib.request.urlopen(req, timeout=12) as r:
        data = json.loads(r.read().decode("utf-8", errors="ignore"))

    cur = data["current_condition"][0]
    desc_list = cur.get("weatherDesc", [{}])
    desc = desc_list[0].get("value", "Clear") if desc_list else "Clear"
    desc = desc.encode("ascii", "ignore").decode().strip().upper()[:16]

    rain = "0%"
    hourly = data.get("weather", [{}])[0].get("hourly", [])
    if hourly:
        idx = min(int(time.strftime("%H")) // 3, len(hourly) - 1)
        rain = str(hourly[idx].get("chanceofrain", "0")) + "%"

    return {
        "temp": str(int(round(float(cur.get("temp_C", 0))))),
        "feels": str(int(round(float(cur.get("FeelsLikeC", cur.get("temp_C", 0)))))),
        "humid": f"{cur.get('humidity', '--')}%",
        "wind": f"{cur.get('windspeedKmph', '--')}km",
        "rain": rain,
        "press": f"{cur.get('pressure', '----')}hPa",
        "vis": f"{cur.get('visibility', '--')}km",
        "desc": desc,
        "source": "wttr.in",
    }


def weather_thread():
    while True:
        weather_trigger.clear()
        errors = []
        result = None
        for fn, name in ((fetch_open_meteo, "Open-Meteo"), (fetch_wttrin, "wttr.in")):
            try:
                result = fn()
                break
            except Exception as e:
                errors.append(f"{name}: {e}")

        if result:
            with state_lock:
                weather.update(result)
                weather["updated"] = time.strftime("%H:%M")
                weather["error"] = ""
            print(f"weather updated ({result['source']}): {result['temp']}C {result['desc']}", flush=True)
            force_slow.set()
            wait = 600
        else:
            msg = " | ".join(errors)[:140]
            with state_lock:
                weather["error"] = msg
            print("weather failed:", msg, flush=True)
            wait = 30

        weather_trigger.wait(wait)


# ---------- push to cube ----------
def push_fast():
    study = read_kv(STUDY)
    try:
        rem = max(int(study.get("REMAINING_SEC", "0")), 0)
    except ValueError:
        rem = 0
    send("TIME:%02d:%02d" % (rem // 60, rem % 60))
    send("STATE:" + study.get("STATE", "IDLE"))
    send("BLOCKED:" + study.get("BLOCKED_COUNT", "0"))

    if read_kv(STATUS).get("MODE") == "2":
        song_text = ""
        try:
            with open(SONG) as f:
                song_text = f.read().strip()
        except OSError:
            pass
        send("SONG:" + song_text[:80])

        spot_status = run_playerctl("status")
        with state_lock:
            song_info["track"] = song_text
            song_info["status"] = spot_status or "Stopped"

        if spot_status in ("Playing", "Paused"):
            pos_raw = run_playerctl("position")
            len_raw = run_playerctl("metadata", "mpris:length")
            try:
                elapsed = max(0, int(float(pos_raw)))
            except ValueError:
                elapsed = 0
            try:
                duration = max(0, int(len_raw) // 1_000_000)
            except ValueError:
                duration = 0
            send("SONGPOS:%d|%d|%s" % (elapsed, duration, spot_status))
        else:
            send("SONGPOS:0|0|Paused")
    else:
        with state_lock:
            song_info["status"] = "Standby"


def push_slow():
    with state_lock:
        theme = settings["theme"]
        w = dict(weather)
    todos = active_todo_texts()

    send("CLOCK:" + time.strftime("%H:%M"))
    send("THEME:" + theme)
    send("TODO:" + "|".join(todos))
    if w["temp"]:
        send("WEATHER:%s|%s|%s|%s|%s|%s|%s|%s" % (
            w["temp"], w["feels"], w["humid"], w["wind"],
            w["rain"], w["press"], w["vis"], w["desc"],
        ))


# ---------- modern web dashboard ----------
PAGE = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Smart Orientation Cube</title>
<style>
  :root {
    --bg: #080f1e;
    --card: #111b30;
    --card-soft: #0d1628;
    --border: #203052;
    --border-hover: #3b588f;
    --text: #e6eefc;
    --muted: #8ea1c2;
    --blue: #3b82f6;
    --sky: #38bdf8;
    --blue-bg: rgba(59, 130, 246, 0.16);
    --green: #10b981;
    --green-bg: rgba(16, 185, 129, 0.15);
    --amber: #f59e0b;
    --amber-bg: rgba(245, 158, 11, 0.15);
    --red: #f87171;
    --red-bg: rgba(248, 113, 113, 0.14);
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    font-family: ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
    background:
      radial-gradient(900px 420px at 15% -10%, rgba(56, 189, 248, 0.14), transparent 60%),
      radial-gradient(700px 380px at 90% -5%, rgba(59, 130, 246, 0.16), transparent 60%),
      var(--bg);
    color: var(--text);
    min-height: 100vh;
    padding: 22px 18px 40px;
  }
  .wrap { max-width: 980px; margin: 0 auto; }

  /* Header */
  header {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: space-between;
    gap: 14px;
    margin-bottom: 18px;
  }
  .brand { display: flex; align-items: center; gap: 12px; }
  .logo {
    width: 42px; height: 42px; border-radius: 12px;
    background: linear-gradient(135deg, #2563eb, #38bdf8);
    display: grid; place-items: center;
    box-shadow: 0 8px 24px rgba(37, 99, 235, 0.35);
  }
  h1 { margin: 0; font-size: 20px; font-weight: 700; letter-spacing: -0.02em; }
  .sub { font-size: 12.5px; color: var(--muted); margin-top: 2px; }
  .pills { display: flex; gap: 8px; flex-wrap: wrap; }
  .pill {
    display: inline-flex; align-items: center; gap: 7px;
    padding: 6px 12px; border-radius: 999px;
    font-size: 12px; font-weight: 600; letter-spacing: 0.02em;
    border: 1px solid var(--border); background: var(--card);
  }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: var(--muted); }
  .pill.ok { background: var(--green-bg); border-color: rgba(16, 185, 129, 0.35); color: #6ee7b7; }
  .pill.ok .dot { background: var(--green); box-shadow: 0 0 8px var(--green); }
  .pill.bad { background: var(--red-bg); border-color: rgba(248, 113, 113, 0.35); color: #fca5a5; }
  .pill.bad .dot { background: var(--red); }
  .pill.mode-study { background: var(--amber-bg); border-color: rgba(245, 158, 11, 0.4); color: #fcd34d; }
  .pill.mode-chill { background: var(--blue-bg); border-color: rgba(56, 189, 248, 0.45); color: #7dd3fc; }

  /* KPI Strip */
  .kpis {
    display: grid;
    grid-template-columns: repeat(4, 1fr);
    gap: 12px;
    margin-bottom: 16px;
  }
  .kpi {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 14px;
    padding: 14px 16px;
  }
  .kpi-label {
    font-size: 11px; text-transform: uppercase; letter-spacing: 0.08em;
    color: var(--muted); font-weight: 600;
  }
  .kpi-val {
    font-size: 24px; font-weight: 700; margin-top: 6px;
    font-variant-numeric: tabular-nums;
    letter-spacing: -0.02em;
  }
  .kpi-sub { font-size: 12px; color: var(--muted); margin-top: 4px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }

  /* Main grid */
  .grid {
    display: grid;
    grid-template-columns: 1.02fr 1.08fr;
    gap: 14px;
    align-items: start;
  }
  .col { display: flex; flex-direction: column; gap: 14px; }
  .card {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 16px;
    padding: 18px;
    box-shadow: 0 10px 30px rgba(0, 0, 0, 0.22);
  }
  .card-head {
    display: flex; align-items: center; justify-content: space-between;
    gap: 10px; margin-bottom: 14px;
  }
  .card-title {
    font-size: 13px; font-weight: 700; text-transform: uppercase;
    letter-spacing: 0.07em; color: #9ec5fe;
    display: flex; align-items: center; gap: 8px;
  }
  .badge {
    font-size: 11px; font-weight: 600; padding: 3px 8px;
    border-radius: 999px; background: var(--card-soft);
    border: 1px solid var(--border); color: var(--muted);
  }

  /* Buttons & inputs */
  button {
    font-family: inherit; font-size: 13px; font-weight: 600;
    border-radius: 10px; border: 1px solid var(--border);
    background: var(--card-soft); color: var(--text);
    padding: 9px 14px; cursor: pointer;
    transition: all 0.14s ease;
  }
  button:hover { border-color: var(--border-hover); background: #16233d; }
  button.primary {
    background: linear-gradient(135deg, #2563eb, #0284c7);
    border-color: #38bdf8; color: #fff;
  }
  button.primary:hover { filter: brightness(1.08); }
  button.ghost { padding: 5px 10px; font-size: 12px; color: var(--muted); }
  button.ghost:hover { color: var(--text); }
  input[type="text"], input[type="number"] {
    width: 100%; font-family: inherit; font-size: 13.5px;
    background: var(--card-soft); color: var(--text);
    border: 1px solid var(--border); border-radius: 10px;
    padding: 10px 12px; outline: none;
    transition: border-color 0.14s ease;
  }
  input:focus { border-color: var(--sky); }

  /* Theme selector */
  .themes {
    display: grid;
    grid-template-columns: repeat(2, 1fr);
    gap: 10px;
  }
  .theme-btn {
    display: flex; align-items: center; gap: 11px;
    padding: 12px 13px; text-align: left;
    border-radius: 12px;
  }
  .theme-btn .t-ico {
    width: 34px; height: 34px; border-radius: 9px;
    display: grid; place-items: center;
    background: #172542; color: #9ec5fe; flex-shrink: 0;
  }
  .theme-btn .t-name { font-size: 13.5px; font-weight: 600; display: block; }
  .theme-btn .t-desc { font-size: 11.5px; color: var(--muted); font-weight: 400; }
  .theme-btn.on {
    background: linear-gradient(135deg, rgba(37, 99, 235, 0.28), rgba(56, 189, 248, 0.18));
    border-color: var(--sky);
    box-shadow: 0 0 0 1px rgba(56, 189, 248, 0.28) inset;
  }
  .theme-btn.on .t-ico { background: #38bdf8; color: #08101f; }

  /* Weather */
  .w-grid {
    display: grid;
    grid-template-columns: repeat(3, 1fr);
    gap: 8px;
  }
  .w-stat {
    background: var(--card-soft);
    border: 1px solid #1b2946;
    border-radius: 10px;
    padding: 9px 10px;
  }
  .w-k { font-size: 11px; color: var(--muted); }
  .w-v { font-size: 15px; font-weight: 700; margin-top: 2px; font-variant-numeric: tabular-nums; }
  .w-err {
    margin-top: 10px; padding: 9px 11px; border-radius: 10px;
    background: var(--red-bg); border: 1px solid rgba(248, 113, 113, 0.3);
    color: #fecaca; font-size: 12px; word-break: break-word;
    display: none;
  }

  /* To-do Checklist */
  .add-row { display: flex; gap: 8px; margin-bottom: 12px; }
  .task-list { display: flex; flex-direction: column; gap: 8px; }
  .task {
    display: flex; align-items: center; gap: 10px;
    background: var(--card-soft);
    border: 1px solid #1d2c4b;
    border-radius: 11px;
    padding: 9px 11px;
    transition: border-color 0.14s ease, opacity 0.14s ease;
  }
  .task:hover { border-color: var(--border-hover); }
  .task.done { opacity: 0.62; }
  .chk {
    width: 20px; height: 20px; border-radius: 6px;
    border: 2px solid #486497; background: transparent;
    display: grid; place-items: center; cursor: pointer;
    flex-shrink: 0; padding: 0;
  }
  .task.done .chk {
    background: var(--sky); border-color: var(--sky); color: #06101f;
  }
  .t-txt { flex: 1; font-size: 13.5px; cursor: pointer; word-break: break-word; }
  .task.done .t-txt { text-decoration: line-through; color: var(--muted); }
  .oled-tag {
    font-size: 10px; font-weight: 700; letter-spacing: 0.05em;
    padding: 2px 6px; border-radius: 6px;
    background: var(--blue-bg); color: #7dd3fc; flex-shrink: 0;
  }
  .del-btn {
    width: 26px; height: 26px; padding: 0;
    border-radius: 7px; border-color: transparent; background: transparent;
    color: var(--muted); font-size: 16px; line-height: 1;
  }
  .del-btn:hover { background: var(--red-bg); color: var(--red); border-color: transparent; }
  .empty {
    text-align: center; padding: 18px 10px;
    color: var(--muted); font-size: 13px;
    border: 1px dashed var(--border); border-radius: 11px;
  }
  .task-foot {
    display: flex; justify-content: space-between; align-items: center;
    margin-top: 10px; font-size: 12px; color: var(--muted);
  }

  /* Spotify & Pomodoro */
  .row { display: flex; gap: 8px; align-items: center; }
  .now-box {
    background: var(--card-soft); border: 1px solid #1d2c4b;
    border-radius: 10px; padding: 10px 12px; margin-bottom: 10px;
    font-size: 13px; color: var(--muted);
    display: flex; justify-content: space-between; align-items: center; gap: 10px;
  }
  .now-box strong { color: var(--text); font-weight: 600; }
  .pomo-inputs { display: grid; grid-template-columns: 1fr 1fr auto; gap: 10px; align-items: end; }
  .field label { display: block; font-size: 11.5px; color: var(--muted); margin-bottom: 5px; font-weight: 600; }
  .presets { display: flex; gap: 6px; flex-wrap: wrap; margin-top: 10px; }
  .hint { font-size: 12px; color: var(--muted); margin-top: 8px; min-height: 16px; }
  .hint.err { color: #fca5a5; }
  .hint.ok { color: #6ee7b7; }

  /* Toast */
  #toast {
    position: fixed; bottom: 20px; right: 20px;
    background: #172542; border: 1px solid var(--sky);
    color: var(--text); padding: 10px 15px; border-radius: 10px;
    font-size: 13px; font-weight: 500;
    box-shadow: 0 10px 28px rgba(0,0,0,0.45);
    opacity: 0; transform: translateY(10px);
    transition: all 0.2s ease; pointer-events: none;
  }
  #toast.show { opacity: 1; transform: translateY(0); }

  @media (max-width: 820px) {
    .kpis { grid-template-columns: repeat(2, 1fr); }
    .grid { grid-template-columns: 1fr; }
  }
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="brand">
      <div class="logo">
        <svg width="22" height="22" viewBox="0 0 24 24" fill="none" stroke="white" stroke-width="2" stroke-linejoin="round">
          <path d="M12 2L3 7v10l9 5 9-5V7l-9-5z"/>
          <path d="M3 7l9 5 9-5M12 22V12"/>
        </svg>
      </div>
      <div>
        <h1>Smart Orientation Cube</h1>
        <div class="sub">ESP32-C3 &middot; cube_core.ko &middot; cube_study.ko &middot; Local Control Panel</div>
      </div>
    </div>
    <div class="pills">
      <span id="conn-pill" class="pill bad"><span class="dot"></span><span id="conn-txt">Cube Disconnected</span></span>
      <span id="mode-pill" class="pill"><span id="mode-txt">IDLE</span></span>
    </div>
  </header>

  <section class="kpis">
    <div class="kpi">
      <div class="kpi-label">Active Mode</div>
      <div id="kpi-mode" class="kpi-val">—</div>
      <div id="kpi-mode-sub" class="kpi-sub">Waiting for kernel</div>
    </div>
    <div class="kpi">
      <div class="kpi-label">Study Timer</div>
      <div id="kpi-timer" class="kpi-val">--:--</div>
      <div id="kpi-state" class="kpi-sub">State: IDLE</div>
    </div>
    <div class="kpi">
      <div class="kpi-label">Sites Blocked</div>
      <div id="kpi-blocked" class="kpi-val">0</div>
      <div class="kpi-sub">Netfilter study guard</div>
    </div>
    <div class="kpi">
      <div class="kpi-label">Cairo Weather</div>
      <div id="kpi-temp" class="kpi-val">--&deg;</div>
      <div id="kpi-desc" class="kpi-sub">Fetching...</div>
    </div>
  </section>

  <div class="grid">
    <div class="col">
      <!-- Idle Screen Theme -->
      <section class="card">
        <div class="card-head">
          <div class="card-title">Idle Screen Theme</div>
          <span class="badge">Mode 0</span>
        </div>
        <div class="themes">
          <button id="t-clock" class="theme-btn" onclick="setTheme('clock')">
            <span class="t-ico">
              <svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="9"/><path d="M12 7v5l3 2"/></svg>
            </span>
            <span><span class="t-name">Clock</span><span class="t-desc">12-hour AM/PM</span></span>
          </button>
          <button id="t-eye" class="theme-btn" onclick="setTheme('eye')">
            <span class="t-ico">
              <svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M2 12s4-7 10-7 10 7 10 7-4 7-10 7-10-7-10-7z"/><circle cx="12" cy="12" r="3"/></svg>
            </span>
            <span><span class="t-name">Eyes</span><span class="t-desc">Animated blink</span></span>
          </button>
          <button id="t-todo" class="theme-btn" onclick="setTheme('todo')">
            <span class="t-ico">
              <svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="4" y="4" width="16" height="16" rx="3"/><path d="M8 12l3 3 5-6"/></svg>
            </span>
            <span><span class="t-name">To-Do</span><span class="t-desc">Top 4 open tasks</span></span>
          </button>
          <button id="t-weather" class="theme-btn" onclick="setTheme('weather')">
            <span class="t-ico">
              <svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M18 10h-1.26A8 8 0 1 0 9 20h9a5 5 0 0 0 0-10z"/></svg>
            </span>
            <span><span class="t-name">Weather</span><span class="t-desc">Live Cairo stats</span></span>
          </button>
        </div>
      </section>

      <!-- Weather Details -->
      <section class="card">
        <div class="card-head">
          <div class="card-title">Cairo Weather</div>
          <div class="row">
            <span id="w-src" class="badge">Syncing</span>
            <button class="ghost" onclick="refreshWeather()">&#8635; Refresh</button>
          </div>
        </div>
        <div class="w-grid">
          <div class="w-stat"><div class="w-k">Feels Like</div><div id="w-feels" class="w-v">--</div></div>
          <div class="w-stat"><div class="w-k">Humidity</div><div id="w-humid" class="w-v">--</div></div>
          <div class="w-stat"><div class="w-k">Wind</div><div id="w-wind" class="w-v">--</div></div>
          <div class="w-stat"><div class="w-k">Rain Chance</div><div id="w-rain" class="w-v">--</div></div>
          <div class="w-stat"><div class="w-k">Pressure</div><div id="w-press" class="w-v">--</div></div>
          <div class="w-stat"><div class="w-k">Visibility</div><div id="w-vis" class="w-v">--</div></div>
        </div>
        <div id="w-err" class="w-err"></div>
      </section>

      <!-- Pomodoro -->
      <section class="card">
        <div class="card-head">
          <div class="card-title">Pomodoro Timer</div>
          <span class="badge">Mode 1</span>
        </div>
        <div class="pomo-inputs">
          <div class="field">
            <label for="work">Work (seconds)</label>
            <input id="work" type="number" min="5" max="7200">
          </div>
          <div class="field">
            <label for="rest">Rest (seconds)</label>
            <input id="rest" type="number" min="5" max="3600">
          </div>
          <button class="primary" onclick="savePomo()">Apply</button>
        </div>
        <div class="presets">
          <button class="ghost" onclick="setPomoPreset(20, 10)">Demo 20s / 10s</button>
          <button class="ghost" onclick="setPomoPreset(1500, 300)">25m / 5m</button>
          <button class="ghost" onclick="setPomoPreset(3000, 600)">50m / 10m</button>
        </div>
        <div id="pomo-msg" class="hint">Reloads cube_study.ko with new work/rest durations.</div>
      </section>
    </div>

    <div class="col">
      <!-- Interactive Checkable To-Do List -->
      <section class="card">
        <div class="card-head">
          <div class="card-title">To-Do Checklist</div>
          <span id="todo-badge" class="badge">0 active</span>
        </div>
        <div class="add-row">
          <input id="new-task" type="text" maxlength="19" placeholder="Add task (max 19 chars for OLED)..."
                 onkeydown="if(event.key==='Enter')addTask()">
          <button class="primary" onclick="addTask()">Add</button>
        </div>
        <div id="task-list" class="task-list"></div>
        <div class="task-foot">
          <span id="todo-foot-txt">Top 4 unchecked tasks sync to your cube.</span>
          <button class="ghost" onclick="clearDone()">Clear done</button>
        </div>
      </section>

      <!-- Spotify Chill Playlist -->
      <section class="card">
        <div class="card-head">
          <div class="card-title">Spotify Chill Playlist</div>
          <span class="badge">Mode 2</span>
        </div>
        <div class="now-box">
          <span id="song-txt">Tilt cube left to launch Chill Mode</span>
          <strong id="song-stat">Standby</strong>
        </div>
        <div class="add-row">
          <input id="playlist" type="text" placeholder="Paste Spotify playlist link or ID...">
          <button class="primary" onclick="savePlaylist()">Save</button>
        </div>
        <div id="pl-msg" class="hint">Plays automatically whenever you enter Chill Mode.</div>
      </section>
    </div>
  </div>
</div>

<div id="toast"></div>

<script>
let filled = false;
let lastTasksKey = "";
let toastTimer = null;

function toast(msg) {
  const el = document.getElementById("toast");
  el.textContent = msg;
  el.classList.add("show");
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove("show"), 2200);
}

async function post(url, data) {
  const r = await fetch(url, {
    method: "POST",
    headers: {"Content-Type": "application/json"},
    body: JSON.stringify(data || {})
  });
  const j = await r.json();
  refresh();
  return j;
}

function setTheme(t) {
  post("/api/theme", {theme: t}).then(j => {
    if (j.ok) toast("Idle theme -> " + t.toUpperCase());
  });
}

async function addTask() {
  const inp = document.getElementById("new-task");
  const text = inp.value.trim();
  if (!text) return;
  const j = await post("/api/todo/add", {text});
  if (j.ok) {
    inp.value = "";
    toast("Task added & synced");
  }
}

function toggleTask(id) { post("/api/todo/toggle", {id}); }
function deleteTask(id) { post("/api/todo/delete", {id}); }
async function clearDone() {
  const j = await post("/api/todo/clear_done", {});
  if (j.ok) toast("Cleared finished tasks");
}

async function savePlaylist() {
  const j = await post("/api/playlist", {url: document.getElementById("playlist").value});
  const msg = document.getElementById("pl-msg");
  if (j.ok) {
    msg.textContent = "Saved playlist ID: " + j.playlist_id;
    msg.className = "hint ok";
    toast("Spotify playlist saved");
  } else {
    msg.textContent = j.error || "Invalid link.";
    msg.className = "hint err";
  }
}

async function refreshWeather() {
  toast("Refreshing Cairo weather...");
  await post("/api/weather/refresh", {});
}

function setPomoPreset(w, r) {
  document.getElementById("work").value = w;
  document.getElementById("rest").value = r;
  savePomo();
}

async function savePomo() {
  const msg = document.getElementById("pomo-msg");
  const j = await post("/api/pomodoro", {
    work: document.getElementById("work").value,
    rest: document.getElementById("rest").value
  });
  msg.textContent = j.message || (j.ok ? "Updated!" : "Update failed.");
  msg.className = "hint " + (j.ok ? "ok" : "err");
  if (j.ok) toast("Pomodoro updated");
}

function fmtSec(sec) {
  const n = Math.max(0, parseInt(sec || "0", 10) || 0);
  const m = String(Math.floor(n / 60)).padStart(2, "0");
  const s = String(n % 60).padStart(2, "0");
  return m + ":" + s;
}

function renderTasks(tasks) {
  const key = JSON.stringify(tasks);
  if (key === lastTasksKey) return;
  lastTasksKey = key;

  const box = document.getElementById("task-list");
  box.textContent = "";

  const openCount = tasks.filter(t => !t.done).length;
  const doneCount = tasks.length - openCount;
  document.getElementById("todo-badge").textContent =
    openCount + " active" + (doneCount ? " · " + doneCount + " done" : "");

  if (tasks.length === 0) {
    const empty = document.createElement("div");
    empty.className = "empty";
    empty.textContent = "No tasks yet — add one above to show it on your cube.";
    box.appendChild(empty);
    return;
  }

  let shownOnCube = 0;
  for (const t of tasks) {
    const row = document.createElement("div");
    row.className = "task" + (t.done ? " done" : "");

    const chk = document.createElement("button");
    chk.className = "chk";
    chk.title = t.done ? "Mark incomplete" : "Mark done";
    chk.onclick = () => toggleTask(t.id);
    if (t.done) chk.textContent = "\u2713";

    const txt = document.createElement("span");
    txt.className = "t-txt";
    txt.textContent = t.text;
    txt.onclick = () => toggleTask(t.id);

    row.appendChild(chk);
    row.appendChild(txt);

    if (!t.done && shownOnCube < 4) {
      shownOnCube++;
      const tag = document.createElement("span");
      tag.className = "oled-tag";
      tag.textContent = "ON CUBE";
      row.appendChild(tag);
    }

    const del = document.createElement("button");
    del.className = "del-btn";
    del.title = "Delete task";
    del.textContent = "\u00d7";
    del.onclick = () => deleteTask(t.id);
    row.appendChild(del);

    box.appendChild(row);
  }
}

async function refresh() {
  let s;
  try {
    s = await (await fetch("/api/state")).json();
  } catch (e) {
    return;
  }

  // Connection & mode pills
  const connPill = document.getElementById("conn-pill");
  connPill.className = "pill " + (s.cube ? "ok" : "bad");
  document.getElementById("conn-txt").textContent = s.cube ? "Cube Connected" : "Cube Disconnected";

  const modePill = document.getElementById("mode-pill");
  modePill.className = "pill" + (s.mode === "STUDY" ? " mode-study" : (s.mode === "CHILL" ? " mode-chill" : ""));
  document.getElementById("mode-txt").textContent = s.mode;

  // KPIs
  document.getElementById("kpi-mode").textContent = s.mode;
  document.getElementById("kpi-mode-sub").textContent =
    s.mode === "IDLE" ? "Theme: " + s.theme :
    s.mode === "STUDY" ? "Focus blocker active" :
    s.mode === "CHILL" ? "Spotify + Dark Mode" : "Load kernel modules";
  document.getElementById("kpi-timer").textContent = s.remaining !== "" ? fmtSec(s.remaining) : "--:--";
  document.getElementById("kpi-state").textContent = "State: " + (s.study_state || "IDLE");
  document.getElementById("kpi-blocked").textContent = s.blocked || "0";

  // Theme highlight
  for (const t of ["clock", "eye", "todo", "weather"]) {
    document.getElementById("t-" + t).className = "theme-btn" + (s.theme === t ? " on" : "");
  }

  // Weather
  const w = s.weather || {};
  if (w.temp) {
    document.getElementById("kpi-temp").innerHTML = w.temp + "&deg;C";
    document.getElementById("kpi-desc").textContent = w.desc || "Clear";
    document.getElementById("w-feels").innerHTML = w.feels + "&deg;C";
    document.getElementById("w-humid").textContent = w.humid;
    document.getElementById("w-wind").textContent = w.wind;
    document.getElementById("w-rain").textContent = w.rain;
    document.getElementById("w-press").textContent = w.press;
    document.getElementById("w-vis").textContent = w.vis;
    document.getElementById("w-src").textContent = w.source + " · " + w.updated;
  } else {
    document.getElementById("kpi-temp").textContent = "--°";
    document.getElementById("kpi-desc").textContent = w.error ? "Offline / error" : "Fetching...";
    document.getElementById("w-src").textContent = w.error ? "Error" : "Syncing";
  }
  const wErr = document.getElementById("w-err");
  if (w.error) {
    wErr.textContent = "Weather fetch error: " + w.error;
    wErr.style.display = "block";
  } else {
    wErr.style.display = "none";
  }

  // Spotify
  document.getElementById("song-txt").textContent =
    s.mode === "CHILL" && s.song.track ? s.song.track : "Tilt cube left to launch Chill Mode";
  document.getElementById("song-stat").textContent =
    s.mode === "CHILL" ? s.song.status : "Standby";

  // Tasks
  renderTasks(s.tasks || []);

  // Fill inputs once so polling never fights typing
  if (!filled) {
    document.getElementById("work").value = s.work;
    document.getElementById("rest").value = s.rest;
    document.getElementById("playlist").value = "https://open.spotify.com/playlist/" + s.playlist_id;
    filled = true;
  }
}

setInterval(refresh, 1000);
refresh();
</script>
</body>
</html>
"""


def get_state():
    status = read_kv(STATUS)
    study = read_kv(STUDY)
    with state_lock:
        theme = settings["theme"]
        tasks = list(settings["tasks"])
        w = dict(weather)
        s_info = dict(song_info)
    return {
        "mode": {"0": "IDLE", "1": "STUDY", "2": "CHILL"}.get(
            status.get("MODE"), "OFFLINE"),
        "study_state": study.get("STATE", ""),
        "remaining": study.get("REMAINING_SEC", ""),
        "blocked": study.get("BLOCKED_COUNT", ""),
        "cube": ser is not None,
        "theme": theme,
        "tasks": tasks,
        "playlist_id": read_playlist_id(),
        "work": read_param("work_sec"),
        "rest": read_param("rest_sec"),
        "weather": w,
        "song": s_info,
    }


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, code, body, ctype="application/json"):
        data = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path == "/":
            self.reply(200, PAGE, "text/html; charset=utf-8")
        elif path == "/api/state":
            self.reply(200, json.dumps(get_state()))
        else:
            self.reply(404, "{}")

    def do_POST(self):
        global next_task_id
        path = urllib.parse.urlsplit(self.path).path
        try:
            size = int(self.headers.get("Content-Length", 0))
            body = json.loads(self.rfile.read(size) or b"{}")
        except (ValueError, TypeError):
            self.reply(400, '{"ok": false}')
            return

        resp = {"ok": True}
        if path == "/api/theme":
            if body.get("theme") in THEMES:
                with state_lock:
                    settings["theme"] = body["theme"]
                save_settings()
                force_slow.set()
            else:
                resp = {"ok": False}

        elif path == "/api/todo/add":
            text = clean_task_text(body.get("text", ""))
            if text:
                with state_lock:
                    settings["tasks"].append({"id": next_task_id, "text": text, "done": False})
                    next_task_id += 1
                save_settings()
                force_slow.set()
            else:
                resp = {"ok": False}

        elif path == "/api/todo/toggle":
            tid = body.get("id")
            with state_lock:
                for t in settings["tasks"]:
                    if t["id"] == tid:
                        t["done"] = not t["done"]
                        break
            save_settings()
            force_slow.set()

        elif path == "/api/todo/delete":
            tid = body.get("id")
            with state_lock:
                settings["tasks"] = [t for t in settings["tasks"] if t["id"] != tid]
            save_settings()
            force_slow.set()

        elif path == "/api/todo/clear_done":
            with state_lock:
                settings["tasks"] = [t for t in settings["tasks"] if not t["done"]]
            save_settings()
            force_slow.set()

        elif path == "/api/weather/refresh":
            weather_trigger.set()

        elif path == "/api/playlist":
            pid = extract_playlist_id(body.get("url", ""))
            if pid:
                try:
                    save_playlist_id(pid)
                    resp = {"ok": True, "playlist_id": pid}
                except OSError as e:
                    resp = {"ok": False, "error": f"Could not save file: {e}"}
            else:
                resp = {"ok": False, "error": "Paste a valid Spotify playlist link, URI, or 22-char ID."}

        elif path == "/api/pomodoro":
            ok, msg = set_pomodoro(body.get("work"), body.get("rest"))
            resp = {"ok": ok, "message": msg}

        else:
            resp = {"ok": False}

        self.reply(200, json.dumps(resp))


class ReusableServer(ThreadingHTTPServer):
    allow_reuse_address = True


def start_web():
    try:
        server = ReusableServer(("127.0.0.1", WEB_PORT), Handler)
    except OSError as e:
        print("web server failed:", e, flush=True)
        return
    threading.Thread(target=server.serve_forever, daemon=True).start()
    print("web page: http://localhost:%d" % WEB_PORT, flush=True)


# ---------- main ----------
def main():
    global ser
    load_settings()
    if os.geteuid() != 0:
        print("warning: run with sudo so Pomodoro Apply can reload cube_study.ko", flush=True)
    threading.Thread(target=weather_thread, daemon=True).start()
    start_web()

    while True:
        try:
            port = serial.Serial(PORT, BAUD, timeout=0.2, dsrdtr=False, rtscts=False)
        except serial.SerialException:
            print("waiting for", PORT, flush=True)
            time.sleep(2)
            continue
        with serial_lock:
            ser = port
        print("connected", PORT, flush=True)

        time.sleep(0.3)
        send("SYNC")
        push_fast()
        push_slow()

        last_fast = last_slow = time.time()
        try:
            while True:
                line = port.readline().decode(errors="ignore").strip()
                if line.startswith("MODE:"):
                    set_mode(line[5:])
                now = time.time()
                if force_fast.is_set() or (now - last_fast >= 1.0):
                    force_fast.clear()
                    push_fast()
                    last_fast = now
                if force_slow.is_set() or (now - last_slow >= 5.0):
                    force_slow.clear()
                    push_slow()
                    last_slow = now
        except (serial.SerialException, OSError):
            print("cube disconnected", flush=True)
        finally:
            with serial_lock:
                ser = None
            port.close()


if __name__ == "__main__":
    main()
