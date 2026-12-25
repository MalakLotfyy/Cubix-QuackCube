import getpass, math, os, signal, sys, threading, time
from collections import deque
from PIL import Image
from PyQt5.QtCore import Qt, QTimer, QPoint
from PyQt5.QtGui import QImage, QPixmap, QFont
from PyQt5.QtWidgets import QApplication, QLabel, QWidget

user = os.environ.get("DUCK_USER", getpass.getuser()).lower()
script_dir = os.path.dirname(os.path.abspath(__file__))

# Supports both project/tools/duckd.py and project/duckd.py layouts
candidate_bases = [
    os.path.join(script_dir, "..", "sprites"),
    os.path.join(script_dir, "sprites"),
]
base_dir = next((d for d in candidate_bases if os.path.isdir(d)), candidate_bases[0])
sprite_dir = os.path.join(base_dir, user)
if not os.path.isdir(sprite_dir):
    default_dir = os.path.join(base_dir, "default")
    sprite_dir = default_dir if os.path.isdir(default_dir) else base_dir

FALLBACKS = {
    "SLEEP":  ["SLEEP", "REST", "IDLE"],
    "REST":   ["REST", "SLEEP", "IDLE"],
    "IDLE":   ["IDLE", "SLEEP", "ALERT"],
    "PECK":   ["TYPING", "PECK", "TYPE", "FRENZY"],
    "TYPE":   ["TYPING", "TYPE", "STUDY", "FRENZY"],
    "TYPING": ["TYPING", "TYPE", "STUDY", "FRENZY"],
    "FRENZY": ["TYPING", "FRENZY", "TYPE", "ALERT"],
    "CLICK":  ["CLICK", "FRENZY", "CHEER", "ALERT"],
    "ALERT":  ["ALERT", "ANGRY", "CHEER", "FRENZY"],
    "ANGRY":  ["ANGRY", "ALERT", "FRENZY"],
    "CHEER":  ["CHEER", "CHILL", "ALERT"],
    "GREET":  ["CHEER", "ALERT", "IDLE"],
    "STUDY":  ["STUDY", "TYPING", "TYPE", "IDLE"],
    "CHILL":  ["CHILL", "CHEER", "IDLE"],
    "BYE":    ["BYE", "CHEER", "GREET", "IDLE"],
}

WIN_W, WIN_H = 195, 220
IMG_SIZE = 165

def remove_white_bg(pil_img, threshold=232):
    """Flood-fill from the edges to make outer white background transparent."""
    img = pil_img.convert("RGBA")
    w, h = img.size
    px = img.load()
    visited = set()
    q = deque()

    def is_bg(r, g, b):
        return r >= threshold and g >= threshold and b >= threshold

    for x in range(w):
        q.append((x, 0))
        q.append((x, h - 1))
    for y in range(h):
        q.append((0, y))
        q.append((w - 1, y))

    while q:
        x, y = q.popleft()
        if (x, y) in visited or not (0 <= x < w and 0 <= y < h):
            continue
        visited.add((x, y))
        r, g, b, a = px[x, y]
        if is_bg(r, g, b):
            px[x, y] = (r, g, b, 0)
            q.append((x + 1, y))
            q.append((x - 1, y))
            q.append((x, y + 1))
            q.append((x, y - 1))

    return img

_pixmap_cache = {}

def load_pixmap(name):
    if name in _pixmap_cache:
        return _pixmap_cache[name]
    for ext in (".png", ".jpeg", ".jpg", ""):
        path = os.path.join(sprite_dir, f"{name}{ext}")
        if os.path.isfile(path):
            try:
                pil_img = Image.open(path).convert("RGBA")
                pil_img = pil_img.resize((IMG_SIZE, IMG_SIZE), Image.LANCZOS)
                pil_img = remove_white_bg(pil_img)
                data = pil_img.tobytes("raw", "RGBA")
                qimg = QImage(data, IMG_SIZE, IMG_SIZE, QImage.Format_RGBA8888)
                pm = QPixmap.fromImage(qimg.copy())
                _pixmap_cache[name] = pm
                return pm
            except Exception as e:
                print(f"Failed loading {path}: {e}")
    return None

def read_kv_proc(path):
    """Safely read KEY=VALUE lines from team /proc files (read-only)."""
    data = {}
    if not os.path.exists(path):
        return data
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                line = line.strip()
                if "=" in line:
                    k, v = line.split("=", 1)
                    data[k.strip().upper()] = v.strip().upper()
    except OSError:
        pass
    return data

def format_time(val):
    if val is None or val == "":
        return ""
    if ":" in val:
        return val
    try:
        sec = max(0, int(val))
        return f"{sec // 60:02d}:{sec % 60:02d}"
    except ValueError:
        return val

state = {
    "duck_mood": "IDLE",
    "duck_changed_at": time.time(),
    "cube_mode": 0,
    "study_state": "IDLE",
    "time_left": "",
    "last_blocked": 0,
    "angry_until": 0.0,
    "bye_until": 0.0,
    "status_seen": False,
    "study_seen": False,
    "quit_at": 0.0,
    "test_mood": None,
    "test_until": 0.0,
}
lock = threading.Lock()
stop_event = threading.Event()

def duck_reader():
    """Reads all original fast input-driven moods from /dev/duck."""
    if not os.path.exists("/dev/duck"):
        return
    try:
        fd = os.open("/dev/duck", os.O_RDONLY)
        buf = ""
        while not stop_event.is_set():
            chunk = os.read(fd, 128)
            if not chunk:
                break
            buf += chunk.decode("utf-8", errors="ignore")
            while "\n" in buf:
                line, buf = buf.split("\n", 1)
                parts = line.strip().split()
                if len(parts) == 2 and parts[0] == "MOOD":
                    with lock:
                        if state["duck_mood"] != parts[1]:
                            state["duck_mood"] = parts[1]
                            state["duck_changed_at"] = time.time()
        os.close(fd)
    except Exception as e:
        print("Error reading /dev/duck:", e)

def cube_poller():
    """Polls team /proc files (read-only), detects cube stop -> BYE, + /tmp/duck_test."""
    while not stop_event.is_set():
        status_exists = os.path.exists("/proc/cube_status")
        study_exists = os.path.exists("/proc/cube_study")
        status = read_kv_proc("/proc/cube_status") if status_exists else {}
        study = read_kv_proc("/proc/cube_study") if study_exists else {}

        with lock:
            if status_exists:
                state["status_seen"] = True
            if study_exists:
                state["study_seen"] = True

            # Trigger BYE when either cube_study or cube_status disappears (cube stop)
            stopped = (state["study_seen"] and not study_exists) or (
                state["status_seen"] and not status_exists
            )
            if stopped:
                state["status_seen"] = status_exists
                state["study_seen"] = study_exists
                state["cube_mode"] = 0
                state["study_state"] = "IDLE"
                state["time_left"] = ""
                state["bye_until"] = time.time() + 3.5

            if "MODE" in status:
                try:
                    state["cube_mode"] = int(status["MODE"])
                except ValueError:
                    pass

            if "STATE" in study:
                state["study_state"] = study["STATE"]
            elif not status_exists:
                state["study_state"] = "IDLE"

            found_time = False
            for tkey in ("REMAINING_SEC", "TIME_LEFT", "REMAINING", "TIME", "SECONDS", "TIMER"):
                if tkey in study:
                    state["time_left"] = format_time(study[tkey])
                    found_time = True
                    break
            if not found_time and not study_exists:
                state["time_left"] = ""

            if "BLOCKED_COUNT" in study:
                try:
                    cnt = int(study["BLOCKED_COUNT"])
                    if cnt > state["last_blocked"]:
                        state["angry_until"] = time.time() + 3.5
                    state["last_blocked"] = cnt
                except ValueError:
                    pass

        if os.path.exists("/tmp/duck_test"):
            try:
                with open("/tmp/duck_test", "r", encoding="utf-8") as f:
                    tm = f.read().strip().upper()
                os.remove("/tmp/duck_test")
                if tm:
                    with lock:
                        state["test_mood"] = tm
                        state["test_until"] = time.time() + 3.5
            except OSError:
                pass

        time.sleep(0.25)

class TimerOverlay(QWidget):
    """Draggable pill: shows mode name for the first 1.2s, then the live timer."""
    def __init__(self, default_x, default_y):
        super().__init__()
        self.setWindowFlags(
            Qt.FramelessWindowHint
            | Qt.WindowStaysOnTopHint
            | Qt.Tool
        )
        self.setAttribute(Qt.WA_TranslucentBackground, True)
        self.setCursor(Qt.OpenHandCursor)

        self.default_pos = QPoint(default_x, default_y)
        self.drag_offset = None
        self.move(self.default_pos)

        self.last_label_key = None
        self.label_changed_at = time.time()

        self.pill = QLabel("IDLE", self)
        self.pill.setAlignment(Qt.AlignCenter)
        self.pill.setFont(QFont("Sans", 10, QFont.Bold))
        self.pill.setFixedSize(130, 32)
        self.setFixedSize(130, 32)
        self._apply_style("rgba(43, 45, 66, 215)", "#ffffff")

        QTimer.singleShot(350, self.pin_window)

    def pin_window(self):
        wid = str(int(self.winId()))
        os.system(f"wmctrl -i -r {wid} -b add,above,sticky 2>/dev/null")

    def _apply_style(self, bg, fg):
        self.pill.setStyleSheet(
            f"background-color: {bg}; color: {fg}; "
            "border-radius: 14px; border: 2px solid rgba(255,255,255,140);"
            "padding: 2px 8px;"
        )

    def update_display(self, mood, mode, study_state, time_left, now):
        if mood == "BYE":
            key, bg, fg = "BYE! 👋", "rgba(114, 9, 183, 225)", "#ffffff"
        elif mood == "ANGRY":
            key, bg, fg = "BLOCKED!", "rgba(214, 40, 40, 230)", "#ffffff"
        elif mode == 2 or mood == "CHILL":
            key, bg, fg = "CHILL ♪", "rgba(42, 157, 143, 230)", "#ffffff"
        elif mode == 1 or mood in ("STUDY", "REST"):
            if study_state == "REST" or mood == "REST":
                key, bg, fg = "REST", "rgba(69, 123, 157, 230)", "#ffffff"
            else:
                key, bg, fg = "STUDY", "rgba(233, 196, 106, 235)", "#1d3557"
        else:
            if not time_left:
                self.last_label_key = None
                self.hide()
                return
            key, bg, fg = mood, "rgba(43, 45, 66, 210)", "#ffffff"

        if key != self.last_label_key:
            self.last_label_key = key
            self.label_changed_at = now

        # Always show banner for BYE / BLOCKED!, otherwise banner for 1.2s then timer
        show_banner = mood in ("BYE", "ANGRY") or (now - self.label_changed_at) < 1.2
        if show_banner or not time_left:
            self.pill.setText(key)
        else:
            self.pill.setText(time_left)

        self._apply_style(bg, fg)
        self.show()

    def mousePressEvent(self, event):
        if event.button() == Qt.LeftButton:
            self.drag_offset = event.globalPos() - self.frameGeometry().topLeft()
            self.setCursor(Qt.ClosedHandCursor)
            event.accept()

    def mouseMoveEvent(self, event):
        if self.drag_offset is not None and event.buttons() & Qt.LeftButton:
            self.move(event.globalPos() - self.drag_offset)
            event.accept()

    def mouseReleaseEvent(self, event):
        self.drag_offset = None
        self.setCursor(Qt.OpenHandCursor)

    def mouseDoubleClickEvent(self, event):
        self.move(self.default_pos)

class DuckOverlay(QWidget):
    def __init__(self):
        super().__init__()
        self.setWindowFlags(
            Qt.FramelessWindowHint
            | Qt.WindowStaysOnTopHint
            | Qt.WindowTransparentForInput
            | Qt.WindowDoesNotAcceptFocus
        )
        self.setAttribute(Qt.WA_TranslucentBackground, True)
        self.setFixedSize(WIN_W, WIN_H)

        geo = QApplication.primaryScreen().availableGeometry()
        self.fixed_x = geo.right() - WIN_W - 10
        self.fixed_y = geo.bottom() - WIN_H + 6
        self.move(self.fixed_x, self.fixed_y)

        timer_x = self.fixed_x + (WIN_W - 130) // 2
        timer_y = max(10, self.fixed_y - 34)
        self.timer_pill = TimerOverlay(timer_x, timer_y)

        self.label = QLabel(self)
        self.label.setAttribute(Qt.WA_TranslucentBackground, True)
        self.label.resize(IMG_SIZE, IMG_SIZE)

        self.sprites = {}
        for mood, candidates in FALLBACKS.items():
            for c in candidates:
                pm = load_pixmap(c)
                if pm:
                    self.sprites[mood] = pm
                    break

        print(f"Loaded {len(self.sprites)} moods from: {sprite_dir}")

        self.last_mood = None
        self.y_low = WIN_H - IMG_SIZE + 44
        self.y_high = WIN_H - IMG_SIZE - 8
        self.cur_y = float(self.y_low)

        self.timer = QTimer(self)
        self.timer.timeout.connect(self.tick)
        self.timer.start(16)  # ~60 FPS

        QTimer.singleShot(300, self.pin_window)

    def pin_window(self):
        self.move(self.fixed_x, self.fixed_y)
        wid = str(int(self.winId()))
        os.system(f"wmctrl -i -r {wid} -b add,above,sticky 2>/dev/null")

    def resolve_mood(self, now):
        with lock:
            mode = state["cube_mode"]
            st = state["study_state"]
            duck_mood = state["duck_mood"]
            time_left = state["time_left"]
            age = now - state["duck_changed_at"]
            angry_active = now < state["angry_until"]
            bye_active = now < state["bye_until"]
            test_mood = state["test_mood"] if now < state["test_until"] else None

        if test_mood:
            return test_mood, age, mode, st, time_left
        if bye_active:
            return "BYE", age, mode, st, time_left
        if angry_active:
            return "ANGRY", age, mode, st, time_left

        # Typing, Clicking, Greet, Cheer, Peck, Frenzy, Alert work in ALL modes
        active_reaction = (
            duck_mood in ("PECK", "TYPE", "TYPING", "FRENZY", "CLICK", "ALERT", "CHEER", "GREET")
            and age < 1.2
        )
        if active_reaction:
            return duck_mood, age, mode, st, time_left

        if mode == 2:
            return "CHILL", age, mode, st, time_left
        if mode == 1:
            if st == "REST":
                return "REST", age, mode, st, time_left
            return "STUDY", age, mode, st, time_left

        return duck_mood, age, mode, st, time_left

    def tick(self):
        now = time.time()

        # If SIGTERM requested a delayed exit, quit after showing BYE
        with lock:
            quit_at = state["quit_at"]
        if quit_at > 0 and now >= quit_at:
            QApplication.quit()
            return

        mood, age, mode, st, time_left = self.resolve_mood(now)

        if mood != self.last_mood:
            self.last_mood = mood
            pm = self.sprites.get(mood)
            if pm:
                self.label.setPixmap(pm)

        self.timer_pill.update_display(mood, mode, st, time_left, now)

        target_y = self.y_low if mood in ("SLEEP", "REST", "IDLE") else self.y_high
        self.cur_y += (target_y - self.cur_y) * 0.18

        x_off, y_off = 0, 0
        if mood == "BYE":
            x_off = int(math.sin(now * 6.0) * 6)
            y_off = -int(abs(math.sin(now * 6.0)) * 5)
        elif mood == "CHILL":
            x_off = int(math.sin(now * 5.0) * 10)
            y_off = -int(abs(math.sin(now * 10.0)) * 9)
        elif mood == "ANGRY":
            x_off = int(math.sin(now * 42.0) * 5)
            y_off = -int(abs(math.sin(now * 16.0)) * 6)
        elif mood == "STUDY":
            y_off = int(math.sin(now * 3.0) * 3)
        elif mood in ("CLICK", "ALERT", "CHEER", "GREET") and age < 0.35:
            y_off = -int(abs(math.sin(age * math.pi * 6)) * 16)
        elif mood == "FRENZY":
            x_off = int(math.sin(now * 45) * 4)
            y_off = int(math.cos(now * 35) * 3)
        elif mood in ("TYPE", "TYPING", "PECK"):
            y_off = int(math.sin(now * 14) * 3)
        elif mood in ("SLEEP", "REST", "IDLE"):
            y_off = int(math.sin(now * 2) * 2)

        base_x = (WIN_W - IMG_SIZE) // 2
        self.label.move(base_x + x_off, int(self.cur_y) + y_off)

if __name__ == "__main__":
    def trigger_bye(signum, frame):
        now = time.time()
        with lock:
            state["bye_until"] = now + 3.5
            state["quit_at"] = now + 3.5

    signal.signal(signal.SIGTERM, trigger_bye)
    signal.signal(signal.SIGINT, signal.SIG_DFL)
    app = QApplication(sys.argv)
    threading.Thread(target=duck_reader, daemon=True).start()
    threading.Thread(target=cube_poller, daemon=True).start()
    w = DuckOverlay()
    w.show()
    sys.exit(app.exec_())
