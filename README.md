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
sdlvnc -n                     # watch only, send no input
sdlvnc -r somehost 5900       # resizing the window resizes the remote screen
```

The port is always a TCP port, not a VNC display number.

| Option | |
| --- | --- |
| `-f`, `--filter` | `nearest` (default), `sharp`, `bilinear`, `bicubic`, `lanczos3`, `ewa_lanczos` |
| `-e`, `--encodings` | VNC encodings to ask for, a libvncclient list such as `raw` or `"tight zrle raw"`. Default: `raw` for `127.0.0.1`, `localhost` and `::1` (compression only costs on loopback: a 4K guest dragging a window went from ~16 to ~29 updates/s), libvncclient's own list (tight first) for other hosts |
| `-r`, `--remote-resize` | Resizing the window asks the server for a remote screen of the window's size in physical pixels (ExtendedDesktopSize), so it stays at 1x instead of being scaled. Sent once the window has settled for 200 ms; until the server answers, the old screen is scaled. A server that can't resize, or refuses, is just scaled. Works with wayvnc on a headless output, see below |
| `-n`, `--view-only` | Show the screen, send nothing: no keys, no mouse. For watching something else drive the VM. The title says `[view only]`, Ctrl+Alt+F and Ctrl+Alt+1 still work, the keyboard is never grabbed |
| `-v`, `--verbose` | Once a second: screen updates from the server, frames drawn, pointer events sent, the longest gap between updates, and the time from a pointer event to the next update |

| Key | |
| --- | --- |
| Ctrl+Alt+F | Next filter |
| Ctrl+Alt+1 | Back to 1x: leave fullscreen, size the window so one remote pixel is one screen pixel |
| Click in the window | Grab the keyboard, so compositor shortcuts (Super+...) go to the remote side. The click goes to the remote side too. Focus alone doesn't grab: with focus-follows-mouse, or to move the window with Super+drag, nothing is taken from the compositor until you click |
| Ctrl+Alt+Super | Release the keyboard grab. Compositor shortcuts go to the compositor again until the next click; losing focus releases it as well |

The host cursor is hidden over the window. What you see instead depends on the guest:

- With a hardware cursor (e.g. a Linux guest on `-device virtio-vga`), QEMU sends the cursor shape separately, with alpha. sdlvnc draws it at the mouse position, scaled like the screen, at your monitor's refresh rate and with no round trip to the guest.
- In view-only mode the host cursor stays visible, and a cursor shape from the server is drawn only where the server says the remote cursor is. QEMU never says, so a hardware cursor isn't shown at all in view-only mode. A cursor the guest draws into its screen is.
- Without one (e.g. macOS on `-device vmware-svga`, which has no macOS driver), the guest draws the cursor into its screen, so it moves only as often as the guest updates the screen. A macOS guest does that about 30 times a second. QEMU's VNC server also polls the screen only every 30 ms.

### Sway

Open it floating with a title bar:

```
for_window [app_id="sdlvnc"] floating enable, border normal
```

sdlvnc always connects as a shared client. With QEMU's default (`-vnc ...,share=allow-exclusive`) other clients stay connected, unless one of them asks for exclusive access, which disconnects the rest.

### wayvnc on a headless output

To get a second screen that follows the window's size, e.g. on Hyprland:

```sh
hyprctl output create headless          # named HEADLESS-1, HEADLESS-2, ...
wayvnc --output=HEADLESS-1 0.0.0.0      # then: sdlvnc -r thathost 5900
```

wayvnc only resizes outputs named `HEADLESS-*`, and (released versions) moves the output to 0,0 when it does, on top of any other output there ([wayvnc#453](https://github.com/any1/wayvnc/issues/453); fixed on czak/wayvnc's `keep-output-position` branch). Give the output scale 1: at other scales Hyprland only takes sizes that divide by the scale. Hyprland applies the new size at the output's next frame, so an idle screen can lag one request behind.

## How to build

```sh
git submodule update --init
make
```

libvncclient is built static from the `libvncserver` submodule, a fork of LibVNC/libvncserver on a branch with an ExtendedDesktopSize fix. The released 0.9.15 drops the connection when wayvnc resizes (it ignores a screen with id 0) and takes a refused resize as done. Needs CMake, zlib and libjpeg-turbo.

On Arch: `pacman -S sdl3 cmake zlib libjpeg-turbo`.

## Current restrictions

- No clipboard, no password authentication. Meant for a VM on localhost or over an SSH tunnel.
- With servers other than QEMU only printable characters get through (no extended key events).
- The remote screen size can only be changed with `-r`, and only on servers that support it (tested: wayvnc on a headless output).

## License

GPL-2.0-or-later.
