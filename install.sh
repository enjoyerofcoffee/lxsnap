#!/bin/sh
# Builds lxsnap, installs it to ~/.local/bin and starts it automatically on login.
# Run from the folder that contains lxsnap.c:   sh install.sh
set -e

echo "Installing build dependencies (needs sudo)..."
sudo dnf install -y gcc libX11-devel libXi-devel libXrandr-devel

gcc -O2 -s -o lxsnap lxsnap.c -lX11 -lXi -lXrandr
mkdir -p "$HOME/.local/bin" "$HOME/.config/autostart"
install -m 755 lxsnap "$HOME/.local/bin/lxsnap"

cat > "$HOME/.config/autostart/lxsnap.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=lxsnap
Comment=Snap windows to screen edges
Exec=$HOME/.local/bin/lxsnap
OnlyShowIn=LXQt;
X-LXQt-Need-Tray=false
EOF

pkill -x lxsnap 2>/dev/null || true
nohup "$HOME/.local/bin/lxsnap" >/dev/null 2>&1 &
echo "Done. lxsnap is running and will start automatically on login."
