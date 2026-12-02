# sdlvnc

A small VNC viewer that stays pixel-sharp on Wayland with fractional scaling.

GTK-based viewers (Remmina, remote-viewer, gvncviewer) can't draw at fractional scales like 1.5 or 1.75. They render at 2x and the compositor shrinks the result, so the remote screen never lands on real pixels and text comes out blurry. sdlvnc uses SDL3 to put its window 1:1 on physical pixels, and does all the scaling itself:

- One remote pixel is one screen pixel at 1x, whatever your desktop scale is.
- Resize or fullscreen the window and the remote screen scales to fit. A 1920x1080 remote fullscreen on a 3840x2160 monitor is an exact 2x.
- Pick the upscaling filter: `nearest`, `sharp` (sharp bilinear: crisp blocks like `nearest`, but even pixel widths at fractional scales), `bilinear`, `bicubic`, `lanczos3`, or `ewa_lanczos` (mpv's `ewa_lanczossharp` with anti-ringing).
- The window title and the log show the actual scale, e.g. `2x exact` or `1.177x`, so you can tell whether you're getting clean pixels.

## Requirements

- Wayland compositor. Tested on Sway.
- SDL3. The window asks for a buffer at physical pixels (`SDL_WINDOW_HIGH_PIXEL_DENSITY`, via Wayland fractional scaling).
- libvncclient (from [libvncserver](https://github.com/LibVNC/libvncserver)).
- OpenGL ES 3.

Built for QEMU's VNC server (`-vnc`). Keys are sent as raw scancodes using QEMU's extended key events, so the keyboard layout is decided by the guest.

## Usage

```sh
sdlvnc                        # 127.0.0.1, port 5901
sdlvnc somehost 5902
sdlvnc somehost:5902
sdlvnc -f sharp               # start with the sharp bilinear filter
```

The port is always a TCP port, not a VNC display number.

| Option | |
| --- | --- |
| `-f`, `--filter` | `nearest` (default), `sharp`, `bilinear`, `bicubic`, `lanczos3`, `ewa_lanczos` |
| `-v`, `--verbose` | Once a second: screen updates from the server, frames drawn, pointer events sent, the longest gap between updates, and the time from a pointer event to the next update |

| Key | |
| --- | --- |
| Ctrl+Alt+F | Next filter |
| Ctrl+Alt+1 | Back to 1x: leave fullscreen, size the window so one remote pixel is one screen pixel |
| Ctrl+Alt+G | Grab the keyboard, so compositor shortcuts (Super+...) go to the remote side |

The host cursor is hidden over the window; the remote side draws its own.

### Sway

Open it floating with a title bar:

```
for_window [app_id="sdlvnc"] floating enable, border normal
```

## How to build

```sh
make
```

On Arch: `pacman -S sdl3 libvncserver`.

## Current restrictions

- No clipboard, no password authentication. Meant for a VM on localhost or over an SSH tunnel.
- With servers other than QEMU only printable characters get through (no extended key events).
- The remote screen size can't be changed from the viewer.

## License

GPL-2.0-or-later.
