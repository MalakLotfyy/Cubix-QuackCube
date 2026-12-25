# Cubix — Hardware-Driven Linux Workspace & Focus OS

![Linux Kernel](https://img.shields.io/badge/Linux-Kernel%20Modules%20(C)-FCC624?style=flat&logo=linux&logoColor=black)
![ESP32-C3](https://img.shields.io/badge/Hardware-ESP32--C3%20%2B%20OLED-E7352C?style=flat&logo=espressif&logoColor=white)
![Python](https://img.shields.io/badge/Daemons%20%26%20UI-Python%20%7C%20PyQt5-3776AB?style=flat&logo=python&logoColor=white)
![Ubuntu](https://img.shields.io/badge/Tested%20On-Ubuntu%2026.04%20(Wayland%2FXWayland)-E95420?style=flat&logo=ubuntu&logoColor=white)

**Cubix** turns a physical **ESP32-C3 orientation cube** into a tactile controller for the **Linux kernel** and desktop environment. Flipping the cube on your desk switches your entire computer between an ambient widget display, a kernel-enforced distraction-free study environment, and an automated Spotify chill mode—complete with a live web dashboard and an always-on reactive desktop duck companion.

---

## Modes & Capabilities

| Orientation | Mode | What Happens Across Hardware, Kernel & Desktop |
| :--- | :--- | :--- |
| **Upright** | **Mode 0 — Idle** | Displays customizable OLED widgets (**Clock**, **Animated Eyes**, **Top 4 To-Do Tasks**, or **Live Cairo Weather**). All network restrictions stay off. |
| **Tilt Right** | **Mode 1 — Study** | Starts a **kernel `hrtimer` Pomodoro cycle** (work/rest in minutes, plus a `20s / 10s` demo preset) and activates a **Netfilter kernel firewall** blocking distracting/social/gaming domains over DNS, TLS-SNI, cached IPs, and QUIC (UDP 443) while allowlisting essential OS/browser services. |
| **Tilt Left** | **Mode 2 — Chill** | Automatically switches GNOME to **Dark Mode**, launches and plays your saved **Spotify playlist** via MPRIS/`playerctl`, and streams live track title and progress bars to the cube's OLED display. |
| **Always On** | **Desktop Duck (`duckd.py`)** | Runs independently of the cube under XWayland (`QT_QPA_PLATFORM=xcb`) with a draggable mode/countdown pill, multi-user sprite packs, input reactions via `/dev/duck`, `ANGRY` alerts on blocked sites, and a `BYE!` wave when the cube unloads. |

---

## System Architecture

```text
  [ ESP32-C3 Cube + MPU Sensor + 0.96" OLED ]
                      │  USB Serial (/dev/ttyACM0 @ 115200 baud)
                      ▼
               ┌─────────────┐        ┌──────────────────────────┐
               │  bridge.py  │◄──────►│ Local Web Dashboard      │
               │ (Python 3)  │        │ http://localhost:8080    │
               └──────┬──────┘        └──────────────────────────┘
                      │ writes MODE (0/1/2)
                      ▼
            /dev/cube_ctrl  &  /proc/cube_status
              ┌───────────────────────────────┐
              │         cube_core.ko          │  (Linux Kernel Space)
              └───────┬───────────────┬───────┘
                      │               │
         ┌────────────▼──────┐   ┌────▼──────────────────┐
         │   cube_study.ko   │   │  User-Space Daemons   │
         │ • hrtimer Pomodoro│   │ • cube_chill.py       │
         │ • Netfilter Hook  │   │   (Spotify + Dark UI) │
         │ • /proc/cube_study│   │ • duckd.py (PyQt5)    │
         └───────────────────┘   └──────────▲────────────┘
                                            │ /dev/duck (optional)
                                   ┌────────┴────────┐
                                   │  cube_duck.ko   │
                                   └─────────────────┘
```

---

## Key Technical Highlights

### Linux Kernel Modules
* **`cube_core.ko`** (`cube_core.c`, `cube_core.h`): Registers the `/dev/cube_ctrl` character device and `/proc/cube_status`, acting as the central mode bus (`0`, `1`, `2`) with notifier hooks for dependent modules.
* **`cube_study.ko`** (`study_main.c`, `study_pomodoro.c`, `study_netfilter.c`, `study_internal.h`):
  * High-resolution kernel timer (`hrtimer`) managing Work/Rest cycles exposed via `/proc/cube_study` (`STATE`, `REMAINING_SEC`, `BLOCKED_COUNT`).
  * IPv4/IPv6 Netfilter hook inspecting DNS queries, TLS ClientHello SNI hostnames, and cached IPs, plus a silent UDP 443 (QUIC) drop during `WORK` so browsers fall back to inspectable TCP TLS, paired with an allowlist for Mozilla, Ubuntu, Spotify, and Open-Meteo background traffic.
* **`cube_duck.ko`** (`cube_duck.c`): Streams real-time keyboard/mouse activity moods (`IDLE`, `TYPING`, `CLICK`, `FRENZY`, etc.) through `/dev/duck`.

### Web Dashboard & Automation
* **Local Dashboard (`http://localhost:8080`)**: Dark-themed control panel built into `bridge.py` with live mode/timer/block KPIs, Idle OLED theme switcher, persistent checkable To-Do list (top 4 unchecked tasks sync to the OLED), live Cairo weather (Open-Meteo primary with `wttr.in` fallback), custom Spotify playlist link saver, and minutes-based Pomodoro controls with a `Demo 20s / 10s` preset.
* **Single-Command Controller (`cube.sh`)**: Verifies and installs missing `apt`/Python dependencies, auto-rebuilds `.ko` modules if your Linux kernel updates, manages `cube_core.ko` / `cube_study.ko` / `cube_duck.ko`, starts `bridge.py` + `cube_chill.py` + `duckd.py`, and opens the dashboard automatically.

---

## Repository Structure

```text
.
├── cube_core.c / cube_core.h      # Core kernel mode controller (/dev/cube_ctrl, /proc/cube_status)
├── study_main.c                   # Study module entry point & /proc/cube_study interface
├── study_pomodoro.c               # Kernel hrtimer Pomodoro state machine (WORK / REST)
├── study_netfilter.c              # Netfilter DNS/TLS-SNI/IP blocker + QUIC guard + allowlist
├── study_internal.h               # Shared internal definitions for cube_study
├── cube_duck.c                    # Input-reactive kernel module (/dev/duck)
├── Makefile                       # Out-of-tree Linux kernel module build script
├── bridge.py                      # ESP32 serial bridge, weather fetcher, and localhost:8080 web UI
├── cube_chill.py                  # Mode 2 daemon: GNOME Dark Mode + Spotify MPRIS playback
├── duckd.py                       # Always-on PyQt5 desktop duck companion + draggable timer pill
├── cube.sh                        # Unified CLI controller (dependency check, build, launch, stop)
├── setup.sh                       # Environment bootstrap script
├── firmware/
│   └── ESP32_CODE.ino             # ESP32-C3 Arduino firmware (MPU orientation + OLED UI + buzzer)
├── sprites/                       # Per-user duck sprite packs (maluk, shaden, zeina, kenzy, default)
├── COMMANDS.md                    # Extended command reference
└── INSTRUCTIONS.txt               # Detailed module & setup notes
```

---

## Quick Start (Ubuntu)

### 1. Hardware Setup
1. Flash `firmware/ESP32_CODE.ino` onto your **ESP32-C3** board using Arduino IDE or PlatformIO.
2. Connect the cube over USB so it enumerates as `/dev/ttyACM0` *(in VirtualBox, enable the Espressif device under **Devices → USB** or add a permanent USB filter)*.

### 2. Clone & Add the `cube` Shortcut
```bash
git clone [https://github.com/MalakLotfyy/](https://github.com/MalakLotfyy/)<YOUR_NEW_REPO_NAME>.git ~/cube_project
cd ~/cube_project
chmod +x cube.sh bridge.py cube_chill.py duckd.py
echo "alias cube='~/cube_project/cube.sh'" >> ~/.bashrc
source ~/.bashrc
```

### 3. Launch Everything
Run **without `sudo`** (the script prompts for `sudo` only for kernel module operations so Spotify, Firefox, and the PyQt5 duck run in your desktop session):

```bash
cube start             # Default: 25m work / 5m rest + duck + auto-opens http://localhost:8080
cube start 50 10       # Custom minutes: 50m work / 10m rest
cube start demo        # Quick demo mode: 20s work / 10s rest
```

### Useful CLI Commands

| Command | Action |
| :--- | :--- |
| `cube status` / `cube watch` | View live mode, timer, blocked count, duck, and bridge status |
| `cube study` / `cube chill` / `cube normal` | Manually override the cube mode from the terminal |
| `cube duck` / `cube duck-stop` | Launch or close the reactive desktop duck independently |
| `cube play` / `pause` / `next` / `prev` / `song` | Control Spotify playback from the terminal |
| `cube log` | Inspect recent kernel `STUDY_NF` and `cube_` `dmesg` logs |
| `cube stop` | Stop the cube stack cleanly (duck waves `BYE!` and stays alive) |
| `cube stop-all` | Stop the cube stack **and** close the desktop duck |

> **Selecting your duck sprite pack:** `duckd.py` automatically loads `sprites/<your_linux_username>/` (or falls back to `sprites/default/`). You can override it anytime with `DUCK_USER=<name>`.

---

## Contributors

Built as an Operating Systems final project by **Malak Lotfy**, **Kenzy Tarek**, **Shaden**, and **Zeina**.
