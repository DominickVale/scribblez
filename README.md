# Scribblez

Small, native drawing tools for pen displays and tablets on Linux with
[Hyprland](https://hypr.land) and [OpenTabletDriver](https://opentabletdriver.net).
They work in every app, including Windows painting apps under Wine (through a WinTab bridge such as
XWinTab), because they act on the pen itself, before any app sees it.

| Tool | What it does |
| --- | --- |
| **Pen randomizer** (`scribblez-random`) | Randomizes pen pressure: smooth or fractal swells, grain, per-stroke changes, pulses, taper, floor / ceiling. Presets with thumbnails, a 1:1 test pad you can draw on with the pen, a CLI. |
| **Pen pressure** (`scribblez-pressure`) | The pressure curve as a graph: drag points, applied live. Shows where your pen is on the curve. |
| **Pen menu** (`scribblez-menu`) | A radial menu under the pen on Super + Shift + pen press. Drag out through a slice to run it: toggles, shortcuts sent to the app, commands. Per-app menus. A ~3 MB C daemon that never takes focus from the app. |
| **Super + pen drag** | Super + pen drag moves windows, like Super + mouse drag (compositors don't start that drag from a pen tip). |
| **Pen right click** | A pen button becomes a real right mouse button: right click, right drag, Super + right drag to resize. |
| **Quick sketch** (`scribblez-sketch`) | Timed gesture drawing references (figures, faces, hands, animals, your own folders) as an always-on-top overlay you can put anywhere, also over fullscreen painting apps. Images are streamed and kept in memory only. |
| **Settings** (`scribblez`) | The general settings above, colors (dark, light, or your own token file followed live), setup status. |

Everything is lightweight: no Electron, no web views, no polling while idle.

## Requirements

- Hyprland (the menu and sketch overlay use the wlr layer shell and Hyprland's IPC)
- OpenTabletDriver 0.6.x running as the user daemon (`otd` on the PATH)
- Python 3 with PyGObject, GTK 3 and gtk-layer-shell (`python-gobject`, `gtk3`, `gtk-layer-shell`)
- To build: a C compiler, `wayland`, `wayland-protocols`, `cairo`, `freetype2`, the .NET SDK matching
  your OpenTabletDriver (10 for 0.6.8)
- Optional: `ydotool` with `ydotoold` running (Super + pen drag, pen right click)
- Optional: a Nerd Font for the menu icons (Symbols Nerd Font)
- Reading Super / Shift for the pen gestures needs read access to `/dev/input/event*` for the
  OpenTabletDriver daemon (usually the `input` group)

On Arch:

```bash
sudo pacman -S --needed python-gobject gtk3 gtk-layer-shell wayland wayland-protocols cairo freetype2 dotnet-sdk ydotool ttf-nerd-fonts-symbols
```

## Install

```bash
make
make install PREFIX=~/.local     # or: sudo make install (to /usr/local)
make install-otd                  # the OpenTabletDriver plugin, always per user
systemctl --user restart opentabletdriver.service
scribblez setup                   # adds the two filters to OpenTabletDriver, copies the example menu
```

Then start the menu daemon with your session, and add a shortcut for the sketch overlay. In
`hyprland.lua`:

```lua
hl.on("hyprland.start", function() hl.exec_cmd("scribblez-menu") end)
hl.bind("SUPER + CTRL + G", hl.dsp.exec_cmd("scribblez-sketch toggle"), { description = "Quick sketch" })
hl.window_rule({ name = "scribblez", match = { class = "^(scribblez.*)$" }, float = true, center = true })
```

or in `hyprland.conf`:

```
exec-once = scribblez-menu
bind = SUPER CTRL, G, exec, scribblez-sketch toggle
windowrule = match:class ^(scribblez.*)$, float on
```

`scribblez status` tells you what is missing.

## Use

- **Super + Shift + pen**: radial menu. Drag out through a slice (or lift over it, `commit = release`).
- **Super + pen**: drag the window under the pen.
- **Pen button 2**: right click (choose the button or turn it off in `scribblez`).
- `scribblez-random on|off|toggle|preset NAME|next|prev|save NAME|set KEY VALUE`, or the window.
- `scribblez-sketch next|prev|pause|quit`.

## Files

| Path | What |
| --- | --- |
| `~/.config/scribblez/settings.json` | general settings (pen menu, Shift, Super drag, right click, keyboards, tip threshold, colors) |
| `~/.config/scribblez/random.json` | randomizer settings |
| `~/.config/scribblez/presets.json`, `thumbs/` | randomizer presets and their thumbnails |
| `~/.config/scribblez/menu.conf` | the radial menu (documented in [`examples/menu.conf`](examples/menu.conf)) |
| `~/.config/scribblez/sketch.json` | quick sketch settings |
| `~/.local/state/scribblez/random-on` | exists while the randomizer is on |

The OpenTabletDriver plugin follows `settings.json`, `random.json` and `random-on` live; nothing needs
reloading. The pressure curve is stored in OpenTabletDriver's own settings (filter setting `Curve`).

**Colors**: `"colors": "dark"`, `"light"`, or the path of a file with lines like `accent: #daa520ff;`
(a rofi theme works). Token names: `bg`, `bg-opaque`, `bg-field`, `field-border`, `fg`, `muted`,
`accent`, `border-color`, `selected-bg`, `selected-fg`. If that file is a symlink you flip for
day / night, every window follows.

## How it works

- `otd/` is one OpenTabletDriver plugin with two filters. *Scribblez: pressure curve* (before the
  transform) maps pen force through a monotone cubic curve. *Scribblez: pen FX* (after the transform,
  so it works on the pressure apps get) randomizes pressure and handles the pen gestures. It reads
  Super / Shift once at the start of a stroke (EVIOCGKEY), holds menu and drag strokes at pressure 0
  so the app only sees hovering, and sends datagrams to `scribblez-menu`. It never pushes a pressed
  pen below the tip threshold or a lifted one above it, so strokes never break or start by themselves.
- `menu/scribblez-menu.c` shows the menu on an overlay layer surface with an empty input region and
  no keyboard focus, follows the cursor only while open, and presses real mouse buttons through
  ydotoold's socket for the drag and right click.
- The randomizer's test strokes run a Python copy of the filter's `Randomizer`; the pressure editor
  uses the same curve math as the filter. Keep the copies in sync when changing them.

## Notes for Wine painting apps

Rebelle and similar apps read pen pressure through WinTab. With a WinTab-to-XInput bridge (for
example [XWinTab](https://github.com/Graham--M/XWinTab)) they get the filtered pressure, so the
randomizer and curve work there too. Their own pressure settings may do nothing under Wine; use the
curve here instead.

## License

MIT, see [LICENSE](LICENSE). You may use, change and redistribute Scribblez; keep the copyright
notice (credit) in copies.
