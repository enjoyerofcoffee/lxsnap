# lxsnap
A tiny window-snapping helper for LXQt (and other X11 desktops using Openbox or similar). It uses no CPU while idle and a few MB of RAM at most.

## What it does
 
Drag a window by its title bar and release it at edges, it will resize just like in windows or on mac, using a tool like [rectangle](https://rectangleapp.com/)

https://github.com/user-attachments/assets/721e3053-557d-4014-8d88-66f86d6fc18f

Dragging a snapped window away gives it back its original size.
Panels are respected, and on multi-monitor setups it snaps to the monitor under the pointer.
 
## Install
Put `lxsnap.c` and `install.sh` in the same folder, then run:
 
```sh
sh install.sh
```
 
This installs the build dependencies, compiles lxsnap to `~/.local/bin/lxsnap`,
adds it to autostart, and starts it.
 
Manual build:
 
```sh
sudo dnf install gcc libX11-devel libXi-devel libXrandr-devel
gcc -O2 -s -o lxsnap lxsnap.c -lX11 -lXi -lXrandr
```
 
## Uninstall
 
```sh
pkill lxsnap
rm ~/.local/bin/lxsnap ~/.config/autostart/lxsnap.desktop
```
 
## Notes
 
- **X11 only.** It won't work in a Wayland session.
- Edges *between* two monitors don't snap, because the pointer moves across to the other screen.
- Openbox doesn't let you drag maximized windows, so unmaximize first.
