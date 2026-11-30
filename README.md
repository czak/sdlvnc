# sdlvnc

A small VNC viewer that stays pixel-sharp on Wayland with fractional scaling.

GTK-based viewers (Remmina, remote-viewer, gvncviewer) can't draw at fractional scales like 1.5 or 1.75. They render at 2x and the compositor shrinks the result, so the remote screen never lands on real pixels and text comes out blurry. sdlvnc uses SDL3 to put its window 1:1 on physical pixels, and does all the scaling itself:

- One remote pixel is one screen pixel at 1x, whatever your desktop scale is.
- Resize or fullscreen the window and the remote screen scales to fit. A 1920x1080 remote fullscreen on a 3840x2160 monitor is an exact 2x.
- Pick the upscaling filter: `nearest`, `bilinear`, `bicubic`, `lanczos3`, or `fsr` (AMD FidelityFX Super Resolution 1: edge-aware upscale plus sharpening).
- The window title and the log show the actual scale, e.g. `2x exact` or `1.177x`, so you can tell whether you're getting clean pixels.

## Requirements

- Wayland compositor. Tested on Sway.
- SDL3 with [sdl2-compat](https://github.com/libsdl-org/sdl2-compat). The code uses the SDL2 API; the 1:1 pixel mapping comes from SDL3's `SDL_VIDEO_WAYLAND_SCALE_TO_DISPLAY`.
- libvncclient (from [libvncserver](https://github.com/LibVNC/libvncserver)).
- OpenGL ES 3.

Built for QEMU's VNC server (`-vnc`). Keys are sent as raw scancodes using QEMU's extended key events, so the keyboard layout is decided by the guest.

## Usage

```sh
sdlvnc                        # 127.0.0.1, port 5901
sdlvnc somehost 5902
sdlvnc somehost:5902
sdlvnc -f fsr -s 0.5          # start with FSR, sharpening 0.5
```

The port is always a TCP port, not a VNC display number.

| Option | |
| --- | --- |
| `-f`, `--filter` | `nearest` (default), `bilinear`, `bicubic`, `lanczos3`, `fsr` |
| `-s`, `--sharpen` | FSR sharpening in stops, `0` (strongest) to `2`. Default `0.25`. |

| Key | |
| --- | --- |
| Ctrl+Alt+F | Next filter |
| Ctrl+Alt+S | Next FSR sharpening level |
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

On Arch: `pacman -S sdl2-compat libvncserver`.

## Current restrictions

- No clipboard, no password authentication. Meant for a VM on localhost or over an SSH tunnel.
- With servers other than QEMU only printable characters get through (no extended key events).
- The remote screen size can't be changed from the viewer.

## License

GPL-2.0-or-later. The FSR shader code is MIT, © AMD, ported from [agyild's mpv shader](https://gist.github.com/agyild/82219c545228d70c5604f865ce0b0ce5).
