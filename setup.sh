#!/bin/bash
# One-command setup script for Smart Orientation Box (Ubuntu VM)
set -e

DIR="$(dirname "$(readlink -f "$0")")"
cd "$DIR"

echo "============================================================"
echo "  Smart Orientation Box - Automatic Ubuntu Setup"
echo "============================================================"

echo ""
echo "[1/5] Installing build tools, kernel headers, dnsutils, and playerctl..."
sudo apt update
sudo apt install -y build-essential "linux-headers-$(uname -r)" dnsutils unzip playerctl dbus python3

echo ""
echo "[2/5] Checking Spotify Desktop..."
if ! command -v spotify >/dev/null 2>&1; then
  echo "Installing Spotify via Snap (this may take 1-2 minutes)..."
  sudo snap install spotify
else
  echo "Spotify is already installed."
fi

echo ""
echo "[3/5] Setting script permissions..."
chmod +x "$DIR/cube.sh" "$DIR/cube_chill.py" "$DIR/setup.sh"

echo ""
echo "[4/5] Unloading any old modules and compiling cube_core.ko + cube_study.ko..."
sudo rmmod kenzy_test 2>/dev/null || true
sudo rmmod cube_study 2>/dev/null || true
sudo rmmod cube_core  2>/dev/null || true
make clean
make

echo ""
echo "[5/5] Adding 'cube' shortcut alias to ~/.bashrc..."
if ! grep -q "alias cube=" ~/.bashrc; then
  echo "alias cube='$DIR/cube.sh'" >> ~/.bashrc
  echo "Added: alias cube='$DIR/cube.sh'"
else
  echo "Alias 'cube' already exists in ~/.bashrc."
fi

echo ""
echo "============================================================"
echo "  SETUP COMPLETE!"
echo "============================================================"
echo "Built kernel modules:"
ls -lh "$DIR"/*.ko
echo ""
echo "NEXT STEPS:"
echo "  1. Activate the 'cube' command right now:"
echo "       source ~/.bashrc"
echo "  2. Sign in to Spotify once (for Mode 2):"
echo "       spotify --disable-gpu --no-sandbox &"
echo "  3. (Optional) Put your own Spotify Playlist ID in cube_chill.py:"
echo "       nano ~/cube_project/cube_chill.py"
echo "  4. Start testing! See COMMANDS.md for every command."
echo "       cube start 20 10"
echo "       cube chill"
echo "============================================================"
