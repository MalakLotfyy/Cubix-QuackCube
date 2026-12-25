#!/usr/bin/env python3
import os
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PLAYLIST_FILE = os.path.join(HERE, "playlist_id.txt")
DEFAULT_PLAYLIST_ID = "37i9dQZF1DWWQRwui0ExPn"

PROC_STATUS = "/proc/cube_status"
NOW_PLAYING_FILE = "/tmp/cube_now_playing.txt"


def read_playlist_id():
    """Read the playlist ID saved from the website, or fall back to default."""
    try:
        with open(PLAYLIST_FILE, "r") as f:
            pid = f.read().strip()
        if pid:
            return pid
    except OSError:
        pass
    return DEFAULT_PLAYLIST_ID


def read_mode():
    try:
        with open(PROC_STATUS, "r") as f:
            for line in f:
                if line.startswith("MODE="):
                    return int(line.strip().split("=")[1])
    except (FileNotFoundError, ValueError):
        return -1
    return -1


def is_spotify_running():
    return subprocess.run(["pgrep", "-x", "spotify"], stdout=subprocess.DEVNULL).returncode == 0


def get_spotify_status():
    res = subprocess.run(
        ["playerctl", "-p", "spotify", "status"],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else ""


def ensure_spotify_ready():
    fresh_launch = False
    if not is_spotify_running():
        fresh_launch = True
        print("[CHILL] Launching Spotify...", flush=True)
        subprocess.Popen(
            ["spotify", "--disable-gpu", "--no-sandbox"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    for _ in range(40):
        if get_spotify_status() != "":
            if fresh_launch:
                time.sleep(3.5)
            return True
        time.sleep(0.5)
    print("[CHILL] Warning: Spotify did not respond in time.", flush=True)
    return False


def enable_shuffle_and_play():
    subprocess.run(["playerctl", "-p", "spotify", "shuffle", "On"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["playerctl", "-p", "spotify", "play"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def start_chill_mode(playlist_id, force_open=False):
    print(f"[CHILL] Mode 2 ON -> Dark Mode + Spotify ({playlist_id})", flush=True)

    subprocess.run(
        ["gsettings", "set", "org.gnome.desktop.interface", "color-scheme", "prefer-dark"],
        stderr=subprocess.DEVNULL,
    )

    if not ensure_spotify_ready():
        return

    status = get_spotify_status()
    if not force_open:
        if status == "Playing":
            subprocess.run(["playerctl", "-p", "spotify", "shuffle", "On"],
                           stderr=subprocess.DEVNULL)
            return
        if status == "Paused":
            print("[CHILL] Resuming queued playlist on Shuffle...", flush=True)
            enable_shuffle_and_play()
            time.sleep(0.8)
            if get_spotify_status() == "Playing":
                return

    print(f"[CHILL] Opening spotify:playlist:{playlist_id}...", flush=True)
    subprocess.run(
        [
            "dbus-send", "--print-reply",
            "--dest=org.mpris.MediaPlayer2.spotify",
            "/org/mpris/MediaPlayer2",
            "org.mpris.MediaPlayer2.Player.OpenUri",
            f"string:spotify:playlist:{playlist_id}",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(2.5)

    for _ in range(5):
        enable_shuffle_and_play()
        time.sleep(1.0)
        if get_spotify_status() == "Playing":
            print("[CHILL] Playlist is now Playing on Shuffle!", flush=True)
            return


def stop_chill_mode():
    print("[CHILL] Mode 2 OFF -> Pausing Spotify + Normal Theme", flush=True)
    subprocess.run(["playerctl", "-p", "spotify", "pause"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(
        ["gsettings", "set", "org.gnome.desktop.interface", "color-scheme", "default"],
        stderr=subprocess.DEVNULL,
    )
    try:
        with open(NOW_PLAYING_FILE, "w") as f:
            f.write("")
    except OSError:
        pass


def get_now_playing():
    res = subprocess.run(
        ["playerctl", "-p", "spotify", "metadata", "--format", "{{ title }} - {{ artist }}"],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else ""


def cleanup(signum, frame):
    stop_chill_mode()
    sys.exit(0)


def main():
    signal.signal(signal.SIGINT, cleanup)
    signal.signal(signal.SIGTERM, cleanup)

    last_mode = None
    last_track = ""
    active_playlist_id = None  # Force opening the saved playlist on first Mode 2 entry

    while True:
        mode = read_mode()
        desired_playlist_id = read_playlist_id()

        if mode != last_mode:
            if mode == 2:
                changed = (desired_playlist_id != active_playlist_id)
                start_chill_mode(desired_playlist_id, force_open=changed)
                active_playlist_id = desired_playlist_id
            elif last_mode == 2:
                stop_chill_mode()
                last_track = ""
            last_mode = mode
        elif mode == 2 and desired_playlist_id != active_playlist_id:
            start_chill_mode(desired_playlist_id, force_open=True)
            active_playlist_id = desired_playlist_id

        if mode == 2:
            track = get_now_playing()
            if track and track != last_track:
                last_track = track
                print(f"[CHILL] Now Playing: {track}", flush=True)
                try:
                    with open(NOW_PLAYING_FILE, "w") as f:
                        f.write(track + "\n")
                except OSError:
                    pass

        time.sleep(0.5)


if __name__ == "__main__":
    main()