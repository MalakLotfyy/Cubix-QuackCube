#!/bin/bash
# Unified controller for Smart Orientation Cube + Always-On Duck (maluk) + Spotify + Dashboard
DIR="$(dirname "$(readlink -f "$0")")"
cd "$DIR" || exit 1

REQUIRED_APT=(
  build-essential
  "linux-headers-$(uname -r)"
  bind9-dnsutils
  unzip
  playerctl
  dbus
  python3
  python3-serial
  python3-pyqt5
  python3-pil
  wmctrl
  xdg-utils
)

require_non_root() {
  if [ "$EUID" -eq 0 ]; then
    echo "Run WITHOUT sudo so Spotify, Duck GUI, and Firefox work properly."
    exit 1
  fi
}

ensure_dependencies() {
  local missing=()
  local pkg
  for pkg in "${REQUIRED_APT[@]}"; do
    if ! dpkg -s "$pkg" >/dev/null 2>&1; then
      missing+=("$pkg")
    fi
  done

  if [ "${#missing[@]}" -gt 0 ]; then
    echo "[SETUP] Installing missing packages: ${missing[*]}"
    sudo apt update && sudo apt install -y "${missing[@]}" || exit 1
  fi

  if ! command -v spotify >/dev/null 2>&1 && command -v snap >/dev/null 2>&1; then
    echo "[SETUP] Installing Spotify via Snap..."
    sudo snap install spotify || true
  fi

  python3 -c "import serial, PIL, PyQt5" >/dev/null 2>&1 || {
    echo "[SETUP] Installing missing Python libraries..."
    sudo apt install -y python3-serial python3-pil python3-pyqt5 || exit 1
  }
}

ensure_modules_built() {
  local need_build=0
  local cur_kern
  cur_kern="$(uname -r)"

  if [ ! -f "$DIR/cube_core.ko" ] || [ ! -f "$DIR/cube_study.ko" ]; then
    need_build=1
  else
    local vm_core vm_study
    vm_core="$(modinfo -F vermagic "$DIR/cube_core.ko" 2>/dev/null || true)"
    vm_study="$(modinfo -F vermagic "$DIR/cube_study.ko" 2>/dev/null || true)"
    if [[ "$vm_core" != "$cur_kern "* ]] || [[ "$vm_study" != "$cur_kern "* ]]; then
      need_build=1
    fi
  fi

  if [ -f "$DIR/cube_duck.c" ] && grep -q "cube_duck.o" "$DIR/Makefile" 2>/dev/null; then
    if [ ! -f "$DIR/cube_duck.ko" ]; then
      need_build=1
    else
      local vm_duck
      vm_duck="$(modinfo -F vermagic "$DIR/cube_duck.ko" 2>/dev/null || true)"
      [[ "$vm_duck" != "$cur_kern "* ]] && need_build=1
    fi
  fi

  if [ "$need_build" -eq 1 ]; then
    echo "[BUILD] Compiling kernel modules for $cur_kern..."
    make clean && make || exit 1
  fi
}

ensure_maluk_sprites() {
  if [ -d "$DIR/sprites/malak" ] && [ ! -d "$DIR/sprites/maluk" ]; then
    mv "$DIR/sprites/malak" "$DIR/sprites/maluk"
  fi
}

unload_study_safe() {
  for _ in $(seq 1 5); do
    lsmod | grep -q "^cube_study " || return 0
    sudo rmmod cube_study 2>/dev/null && return 0
    sleep 0.2
  done
  return 1
}

ensure_core_loaded() {
  if [ -e /dev/cube_ctrl ] && [ ! -c /dev/cube_ctrl ]; then
    sudo rm -f /dev/cube_ctrl
  fi
  if ! lsmod | grep -q "^cube_core "; then
    sudo insmod "$DIR/cube_core.ko" || exit 1
  fi
}

ensure_chill_daemon() {
  if command -v spotify >/dev/null 2>&1 && ! pgrep -x spotify >/dev/null 2>&1; then
    nohup spotify --disable-gpu --no-sandbox >/dev/null 2>&1 </dev/null &
    disown 2>/dev/null || true
  fi
  if ! pgrep -f "[c]ube_chill.py" >/dev/null 2>&1; then
    nohup python3 -u "$DIR/cube_chill.py" >/tmp/cube_chill.log 2>&1 </dev/null &
    disown 2>/dev/null || true
    sleep 0.4
  fi
}

ensure_duck() {
  ensure_maluk_sprites
  local loaded_new=0

  if [ -f "$DIR/cube_duck.ko" ] && ! lsmod | grep -q "^cube_duck "; then
    sudo insmod "$DIR/cube_duck.ko" || echo "[DUCK] Warning: cube_duck.ko failed to load (cube modes still work)."
    sleep 0.2
    loaded_new=1
  fi

  if [ -c /dev/duck ] && [ ! -r /dev/duck ]; then
    sudo chmod 666 /dev/duck
  fi

  if [ "$loaded_new" -eq 1 ] && pgrep -f "[d]uckd.py" >/dev/null 2>&1; then
    pkill -KILL -f "[d]uckd.py" 2>/dev/null
    sleep 0.2
  fi

  if [ -f "$DIR/duckd.py" ] && ! pgrep -f "[d]uckd.py" >/dev/null 2>&1; then
    QT_QPA_PLATFORM=xcb DUCK_USER=maluk nohup python3 -u "$DIR/duckd.py" >/tmp/cube_duck.log 2>&1 </dev/null &
    disown 2>/dev/null || true
  fi
}

stop_duck_clean() {
  pkill -TERM -f "[d]uckd.py" 2>/dev/null
  for _ in $(seq 1 45); do
    pgrep -f "[d]uckd.py" >/dev/null 2>&1 || break
    sleep 0.1
  done
  sudo rmmod cube_duck 2>/dev/null
}

ensure_bridge_and_open_web() {
  local open_browser="${1:-1}"
  sudo pkill -TERM -f "[b]ridge.py" 2>/dev/null
  sleep 0.4
  sudo -b nohup python3 -u "$DIR/bridge.py" >/tmp/cube_bridge.log 2>&1 </dev/null

  if [ "$open_browser" -eq 1 ]; then
    for _ in $(seq 1 30); do
      if python3 -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/api/state', timeout=1)" >/dev/null 2>&1; then
        nohup xdg-open "http://localhost:8080" >/dev/null 2>&1 </dev/null &
        disown 2>/dev/null || true
        break
      fi
      sleep 0.5
    done
  fi
}

print_status() {
  local duck_stat="STOPPED"
  local bridge_stat="STOPPED"
  local chill_stat="STOPPED"
  pgrep -f "[d]uckd.py" >/dev/null 2>&1 && duck_stat="RUNNING (maluk)"
  pgrep -f "[b]ridge.py" >/dev/null 2>&1 && bridge_stat="RUNNING (http://localhost:8080)"
  pgrep -f "[c]ube_chill.py" >/dev/null 2>&1 && chill_stat="RUNNING"

  if [ ! -r /proc/cube_status ]; then
    echo "CURRENT_MODE=STOPPED (MODULES UNLOADED)"
    echo "DUCK=$duck_stat"
    echo "CHILL_DAEMON=$chill_stat"
    echo "BRIDGE=$bridge_stat"
    return
  fi

  MODE=$(grep "^MODE=" /proc/cube_status | cut -d= -f2)
  STUDY_STATE=$( [ -r /proc/cube_study ] && grep "^STATE=" /proc/cube_study | cut -d= -f2 )
  REM_SEC=$( [ -r /proc/cube_study ] && grep "^REMAINING_SEC=" /proc/cube_study | cut -d= -f2 )
  BLOCKED=$( [ -r /proc/cube_study ] && grep "^BLOCKED_COUNT=" /proc/cube_study | cut -d= -f2 )

  case "$MODE" in
    0)
      echo "CURRENT_MODE=NORMAL MODE"
      echo "MODE=0"
      ;;
    1)
      if [ "$STUDY_STATE" = "REST" ]; then
        echo "CURRENT_MODE=REST MODE"
      else
        echo "CURRENT_MODE=STUDY MODE"
      fi
      echo "MODE=1"
      echo "STATE=${STUDY_STATE:-NOT_LOADED}"
      echo "REMAINING_SEC=${REM_SEC:-0}"
      echo "BLOCKED_COUNT=${BLOCKED:-0}"
      ;;
    2)
      echo "CURRENT_MODE=CHILL MODE"
      echo "MODE=2"
      SPOT_STATE=$(playerctl -p spotify status 2>/dev/null)
      TRACK=$(playerctl -p spotify metadata --format "{{ title }} - {{ artist }}" 2>/dev/null)
      echo "SPOTIFY=${SPOT_STATE:-Loading...}"
      [ -n "$TRACK" ] && echo "NOW_PLAYING=$TRACK"
      ;;
    *)
      echo "CURRENT_MODE=UNKNOWN (MODE=$MODE)"
      ;;
  esac
  echo "DUCK=$duck_stat"
  echo "CHILL_DAEMON=$chill_stat"
  echo "BRIDGE=$bridge_stat"
}

case "$1" in
  start)
    require_non_root
    WORK_ARG="${2:-25}"
    REST_ARG="${3:-5}"

    if [ "$WORK_ARG" = "demo" ]; then
      WORK_SEC=20
      REST_SEC=10
      LABEL="20s work / 10s rest (demo)"
    elif [[ "$WORK_ARG" =~ ^[0-9]+$ ]] && [[ "$REST_ARG" =~ ^[0-9]+$ ]] && \
         [ "$WORK_ARG" -ge 1 ] && [ "$WORK_ARG" -le 120 ] && \
         [ "$REST_ARG" -ge 1 ] && [ "$REST_ARG" -le 60 ]; then
      WORK_SEC=$((WORK_ARG * 60))
      REST_SEC=$((REST_ARG * 60))
      LABEL="${WORK_ARG}m work / ${REST_ARG}m rest"
    else
      echo "Invalid timer. Use minutes (e.g. 'cube start 25 5') or 'cube start demo'."
      exit 1
    fi

    sudo -v || exit 1
    ensure_dependencies
    ensure_modules_built

    # Stop old bridge first so nothing touches /dev/cube_ctrl while reloading study
    sudo pkill -TERM -f "[b]ridge.py" 2>/dev/null
    sleep 0.3

    ensure_core_loaded
    unload_study_safe || { echo "Error: could not unload cube_study"; exit 1; }
    sudo insmod "$DIR/cube_study.ko" work_sec="$WORK_SEC" rest_sec="$REST_SEC" || exit 1

    ensure_duck
    ensure_chill_daemon
    ensure_bridge_and_open_web 1

    echo "============================================================"
    echo "  Smart Orientation Cube started! ($LABEL)"
    echo "  Duck (maluk): running independently (/tmp/cube_duck.log)"
    echo "  Dashboard   : http://localhost:8080 (opening in browser)"
    echo "  Bridge log  : /tmp/cube_bridge.log"
    echo "  Chill log   : /tmp/cube_chill.log"
    echo "============================================================"
    ;;

  duck)
    require_non_root
    sudo -v || exit 1
    ensure_dependencies
    ensure_modules_built
    ensure_duck
    echo "Duck (maluk) is running independently. Log: /tmp/cube_duck.log"
    ;;

  duck-stop)
    sudo -v || exit 1
    stop_duck_clean
    echo "Duck closed and cube_duck unloaded."
    ;;

  study)
    require_non_root
    sudo -v || exit 1
    ensure_core_loaded
    lsmod | grep -q "^cube_study " || sudo insmod "$DIR/cube_study.ko" work_sec=1500 rest_sec=300 || exit 1
    ensure_duck
    echo 1 | sudo tee /dev/cube_ctrl >/dev/null
    echo "Mode 1 (STUDY MODE) active"
    ;;

  chill|rest)
    require_non_root
    sudo -v || exit 1
    ensure_core_loaded
    lsmod | grep -q "^cube_study " || sudo insmod "$DIR/cube_study.ko" work_sec=1500 rest_sec=300 || exit 1
    ensure_chill_daemon
    ensure_duck
    echo 2 | sudo tee /dev/cube_ctrl >/dev/null
    echo "Mode 2 (CHILL MODE) started — launching Spotify playlist..."
    ;;

  normal)
    if [ -c /dev/cube_ctrl ]; then
      echo 0 | sudo tee /dev/cube_ctrl >/dev/null
      echo "Mode 0 (NORMAL MODE) active"
    else
      echo "Modules not loaded. Run: cube start"
    fi
    ;;

  play)   playerctl -p spotify play && echo "Spotify: Playing" ;;
  pause)  playerctl -p spotify pause && echo "Spotify: Paused" ;;
  toggle) playerctl -p spotify play-pause && echo "Spotify: $(playerctl -p spotify status 2>/dev/null)" ;;
  next)   playerctl -p spotify next && sleep 0.3 && echo "Next track: $(playerctl -p spotify metadata --format '{{ title }} - {{ artist }}' 2>/dev/null)" ;;
  prev)   playerctl -p spotify previous && sleep 0.3 && echo "Previous track: $(playerctl -p spotify metadata --format '{{ title }} - {{ artist }}' 2>/dev/null)" ;;
  song)
    TRACK=$(playerctl -p spotify metadata --format "{{ title }} - {{ artist }}" 2>/dev/null)
    if [ -n "$TRACK" ]; then
      echo "Now Playing: $TRACK ($(playerctl -p spotify status 2>/dev/null))"
    else
      echo "Spotify is not playing anything right now."
    fi
    ;;
  status) print_status ;;
  watch)  watch -n1 "$DIR/cube.sh" status ;;
  log)    sudo dmesg | grep -E "STUDY_NF|cube_" | tail -20 ;;

  stop)
    [ -c /dev/cube_ctrl ] && echo 0 | sudo tee /dev/cube_ctrl >/dev/null
    sudo pkill -TERM -f "[b]ridge.py" 2>/dev/null
    pkill -TERM -f "[c]ube_chill.py" 2>/dev/null
    sleep 0.3
    playerctl -p spotify pause 2>/dev/null
    gsettings set org.gnome.desktop.interface color-scheme default 2>/dev/null
    unload_study_safe || true
    sudo rmmod cube_core 2>/dev/null || true
    echo "Cube stopped cleanly (maluk duck waved BYE and stayed running)."
    ;;

  stop-all)
    [ -c /dev/cube_ctrl ] && echo 0 | sudo tee /dev/cube_ctrl >/dev/null
    sudo pkill -TERM -f "[b]ridge.py" 2>/dev/null
    pkill -TERM -f "[c]ube_chill.py" 2>/dev/null
    sleep 0.3
    playerctl -p spotify pause 2>/dev/null
    gsettings set org.gnome.desktop.interface color-scheme default 2>/dev/null
    unload_study_safe || true
    stop_duck_clean
    sudo rmmod cube_core 2>/dev/null || true
    echo "Stopped cube and closed duck cleanly."
    ;;

  *)
    echo "Usage:"
    echo "  cube start [work_min rest_min]   # Start cube + duck + dashboard (default 25m / 5m)"
    echo "  cube start demo                  # Start in 20s / 10s demo mode"
    echo "  cube duck | cube duck-stop       # Start or close the maluk duck on its own"
    echo "  cube study | chill | normal      # Manually switch modes from terminal"
    echo "  cube play | pause | toggle       # Control Spotify playback"
    echo "  cube next | prev | song          # Skip tracks or show current song"
    echo "  cube status | watch | log        # Live status and kernel logs"
    echo "  cube stop                        # Stop cube only (duck waves BYE & stays alive)"
    echo "  cube stop-all                    # Stop cube AND close duck"
    ;;
esac
