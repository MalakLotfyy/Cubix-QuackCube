# Smart Orientation Box (`cube`) — Complete Command Reference

Once you run `./setup.sh` and `source ~/.bashrc`, you can type `cube <command>` from **any folder** in Ubuntu.
*(If you prefer not to use the alias, run `./cube.sh <command>` from inside `~/cube_project`.)*

---

## 1. Quick Cheat Sheet

| Command | Mode | What It Does |
| :--- | :--- | :--- |
| `cube start` | Mode 1 | Starts **Study Mode** with default timer (**60s WORK / 20s REST**). |
| `cube start W R` | Mode 1 | Starts **Study Mode** with custom **`W`s WORK** and **`R`s REST** (e.g. `cube start 10 20`). |
| `cube chill` | Mode 2 | Starts **Chill Mode** (Dark Mode + Spotify Shuffle). |
| `cube rest` | Mode 2 | Alias for `cube chill` (does the exact same thing). |
| `cube normal` | Mode 0 | Switches to **Normal Mode** (stops Pomodoro, pauses Spotify, keeps modules loaded). |
| `cube play` | Spotify | Resumes Spotify playback. |
| `cube pause` | Spotify | Pauses Spotify playback. |
| `cube toggle` | Spotify | Toggles Spotify between Play and Pause. |
| `cube next` | Spotify | Skips to the next song and prints the new track name. |
| `cube prev` | Spotify | Goes back to the previous song and prints the track name. |
| `cube song` | Spotify | Displays the currently playing `Song - Artist` and playback state. |
| `cube status` | All | Prints a one-time snapshot of the current mode, timer/blocked count, or Spotify track. |
| `cube watch` | All | Live dashboard refreshing every 1 second (open in a 2nd terminal). |
| `cube log` | Kernel | Shows the last 20 kernel log lines (`BLOCKED` websites & timer transitions). |
| `cube stop` | Off | Pauses Spotify, restores theme, stops watcher, and unloads all kernel modules cleanly. |

---

## 2. Mode Switching Commands (Detailed)

### `cube start [work_sec] [rest_sec]`
Switches the box to **Mode 1 (Study Mode)**.
* **What happens under the hood:**
  1. Unloads any old `cube_study` / `cube_core` modules and clears `dmesg`.
  2. Loads `cube_core.ko` first, then `cube_study.ko` with your work/rest durations.
  3. Starts the background `cube_chill.py` watcher if not already running.
  4. Writes `1` to `/dev/cube_ctrl` (simulating tilting the box right), which triggers Zeina's Pomodoro timer and turns Kenzy's Netfilter website blocker **ON** during `WORK` and **OFF** during `REST`.
* **Examples:**
  * `cube start` → **60s** WORK (blocking ON) / **20s** REST (blocking OFF).
  * `cube start 10 20` → **10s** WORK (blocking ON) / **20s** REST (blocking OFF).
  * `cube start 20 10` → **20s** WORK / **10s** REST (great for quick live demos).
  * `cube start 1200 300` → Real Pomodoro (**20 minutes** WORK / **5 minutes** REST).

### `cube chill` *(or `cube rest`)*
Switches the box to **Mode 2 (Chill / Spotify Mode)**.
* **What happens under the hood:**
  1. Automatically loads `cube_core.ko` and `cube_study.ko` if they aren't loaded yet.
  2. Starts `cube_chill.py` in the background if not already running.
  3. Writes `2` to `/dev/cube_ctrl` (simulating tilting the box left).
  4. Stops Study Mode blocking, switches Ubuntu to **Dark Mode**, launches/resumes Spotify with **Shuffle ON**, and writes the live song title to `/tmp/cube_now_playing.txt`.

### `cube normal`
Switches the box to **Mode 0 (Upright / Normal Mode)** without unloading the kernel modules.
* **What happens under the hood:**
  * Writes `0` to `/dev/cube_ctrl`.
  * Stops the Pomodoro timer, turns website blocking **OFF**, pauses Spotify, and restores Ubuntu's normal light/default theme.
  * Modules remain loaded so you can instantly switch back to `cube chill` or `echo 1 | sudo tee /dev/cube_ctrl`.

### `cube stop`
Full shutdown and cleanup.
* **What happens under the hood:**
  1. Sets mode to `0` (Normal).
  2. Stops the background `cube_chill.py` watcher.
  3. Pauses Spotify and restores Ubuntu's default theme.
  4. Unloads `cube_study` FIRST, then `cube_core` SECOND (safe reverse order).

---

## 3. Spotify Playback Commands (Mode 2 Controls)

| Command | Example Output | Notes |
| :--- | :--- | :--- |
| `cube play` | `Spotify: Playing` | Resumes current Spotify track. |
| `cube pause` | `Spotify: Paused` | Pauses current Spotify track. |
| `cube toggle` | `Spotify: Paused` / `Playing` | Switches between Play and Pause. |
| `cube next` | `Next track: Song - Artist` | Skips forward in your shuffled playlist. |
| `cube prev` | `Previous track: Song - Artist` | Goes back to the previous track. |
| `cube song` | `Now Playing: Song - Artist (Playing)` | Prints the active track and state. |

---

## 4. Monitoring & Debugging Commands

### `cube status`
Prints the current mode and relevant live details once:
* **In Mode 0:** `CURRENT_MODE=NORMAL MODE` and `MODE=0`
* **In Mode 1 (Work):** `CURRENT_MODE=STUDY MODE`, `STATE=WORK`, `REMAINING_SEC`, `BLOCKED_COUNT`
* **In Mode 1 (Rest):** `CURRENT_MODE=REST MODE`, `STATE=REST`, `REMAINING_SEC`, `BLOCKED_COUNT`
* **In Mode 2:** `CURRENT_MODE=CHILL MODE`, `SPOTIFY=Playing`, `NOW_PLAYING=<Song> - <Artist>`
* **When stopped:** `CURRENT_MODE=STOPPED (MODULES UNLOADED)`

### `cube watch`
Runs `cube status` every 1 second in a live refreshing screen.
* Best used in a **second terminal window or tab** (`Ctrl + Shift + T`).
* Press **`Ctrl + C`** to close the viewer (this does **not** stop the cube or unload modules).

### `cube log`
Displays the last 20 kernel log messages filtered for `STUDY_NF` and `cube_`, including:
* `[STUDY_NF] BLOCKED: .friv.com (Total blocked: 3)`
* `cube_study: WORK finished -> REST (10 s)`
* `cube_study: REST finished -> WORK (20 s)`

*(To view the Python Chill watcher log instead, run: `cat /tmp/cube_chill.log`)*

---

## 5. Manual / Low-Level Commands (What `cube.sh` Runs Under the Hood)

Useful for understanding the OS concepts or explaining the architecture during your oral defense:

```bash
# Build modules from source
cd ~/cube_project && make

# Load modules manually (cube_core MUST be loaded first)
sudo insmod cube_core.ko
sudo insmod cube_study.ko work_sec=20 rest_sec=10

# Simulate physical box orientation changes
echo 0 | sudo tee /dev/cube_ctrl      # Upright -> Mode 0 (Normal)
echo 1 | sudo tee /dev/cube_ctrl      # Right   -> Mode 1 (Study)
echo 2 | sudo tee /dev/cube_ctrl      # Left    -> Mode 2 (Chill)

# Inspect /proc interfaces directly
cat /proc/cube_status                 # MODE=0 | 1 | 2
cat /proc/cube_study                  # STATE, REMAINING_SEC, BLOCKED_COUNT
cat /tmp/cube_now_playing.txt         # Live Spotify track in Mode 2

# Flush DNS cache and test Netfilter blocking
sudo resolvectl flush-caches
nslookup instagram.com                # Blocked during WORK
nslookup youtube.com                  # Always allowed

# Unload modules manually (cube_study MUST be unloaded first)
sudo rmmod cube_study
sudo rmmod cube_core
```
