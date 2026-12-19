# Scribblez: notes for working on it

Native drawing tools for pen tablets on Hyprland + OpenTabletDriver (OTD). User-facing docs are in
README.md; this file holds the reasons behind the design and how to test.

## Layout

- `bin/`: Python tools (GTK 3, PyGObject). They import `lib/scribblez/scribblez_common.py` through
  `bin/../lib/scribblez`, so they run from the checkout and from an install prefix alike.
  `scribblez` (general settings window, `setup`, `status`, `get` / `set`), `scribblez-random`,
  `scribblez-pressure`, `scribblez-sketch`.
- `menu/scribblez-menu.c`: the menu daemon (C, wayland-client, cairo, FreeType).
- `otd/`: one OTD plugin (`Scribblez.dll`, .NET 10 against NuGet `OpenTabletDriver.Plugin` 0.6.8,
  referenced without copying it) with two filters: `Scribblez.PressureCurve` (PreTransform) and
  `Scribblez.PenFx` (PostTransform).
- `make`, `make install PREFIX=...`, `make install-otd` (per user, `~/.config/OpenTabletDriver/Plugins/Scribblez/`),
  then restart `opentabletdriver.service` and run `scribblez setup`.

## Keep in sync

- The randomizer exists twice: `Randomizer` in `otd/PenFx.cs` and its Python copy in
  `bin/scribblez-random` (test strokes, thumbnails). Checked identical to 9 decimals: xorshift64*,
  hashed lattice value noise, quintic fade, 5-octave fBm with gain = roughness / 100 x 0.85, octave
  offset `o * 31.7`.
- The pressure curve (monotone cubic, Fritsch-Carlson) exists in `otd/PressureCurve.cs` and
  `bin/scribblez-pressure`.
- General setting names: `GENERAL` in `scribblez_common.py`, `Config.General` in `PenFx.cs`,
  `colors_setting` in the menu daemon.

## Pen FX filter

- PostTransform, so it works on the pressure apps get (after the curve) and in every app, also Wine
  apps through a WinTab bridge (XWinTab reads the XWayland stylus, which gets what the filter lets
  through).
- Follows `settings.json`, `random.json` and `~/.local/state/scribblez/random-on` with
  FileSystemWatcher (inotify), debounced 30 ms: no `otd load`. `Config.Shared` is declared after the
  path fields on purpose (static fields initialize in order; the paths were null before).
- Never pushes a pressed pen below `tip_threshold` (= OTD's TipActivationThreshold, 1 %) or a lifted
  one above it, so strokes never break or start by themselves.
- Super / Shift: EVIOCGKEY once at the stroke start, on the keyboards named in `keyboards` (empty =
  every device with KEY_LEFTMETA). With a key remapper (keyd) name its virtual keyboard: only that
  one knows remapped keys.
- Menu stroke (Super + Shift, or Super alone with `menu_shift` off): pressure held at 0 for the whole
  stroke, "down" / "up" datagrams to `$XDG_RUNTIME_DIR/scribblez-menu.sock`; if the send fails
  (daemon not running) the stroke goes through untouched.
- Super (no Shift) + pen = window drag: Hyprland's Super + mouse:272 bind does not start from a pen
  tip (logged: tip down with Super held reached the virtual tablet at full pressure, no drag). The
  stroke is held at 0 and the daemon presses BTN_LEFT through ydotoold for its length.
- Pen button (`right_click_button`, 1-based, 0 = off) = real right click: removed from the report
  (OTD would send BTN_STYLUS2, which apps and Hyprland ignore) and the daemon holds BTN_RIGHT.

## Menu daemon

- wlr layer surface on the overlay layer, empty input region, keyboard interactivity none: it never
  takes focus or pen input from the painting app. Follows the cursor with Hyprland's `j/cursorpos`
  once per frame only while open; idle = one poll() on two fds. Measured ~2.7 MB private / 12 MB RSS,
  flat over 60 opens.
- Fonts via FreeType faces loaded from files found by one `fc-match` child: Pango / fontconfig in the
  process cost ~11 MB of heap. Text is drawn at a fixed transform: the scaling open animation made
  cairo keep a glyph cache per frame (memory grew per open). `malloc_trim` on close.
- Shortcuts (`key`, `switch`) are sent by a forked child once no modifier is held on any keyboard
  (max 3 s): a slice runs while Super + Shift are still down, and Wine apps then saw Shift+E /
  Ctrl+Shift+Z.
- ydotoold: input_event datagrams to `$YDOTOOL_SOCKET` or `$XDG_RUNTIME_DIR/.ydotool_socket`.
- `scribblez-menu show [N] [S]` opens it at the cursor (screenshots); `down|up|drag-down|...` fake
  the filter's messages. Testing a real stroke needs a pen.

## Randomizer window

- Preset list with thumbnails: light / medium / firm example strokes of 420 px, alpha-mask PNGs at 2x
  in `~/.config/scribblez/thumbs/` (name slug + sha1), written on save / rename, made on demand when
  missing, drawn in the theme's text color.
- Pen strokes on the test pad are read from OTD's virtual tablet evdev (pressure = what apps get);
  position = Hyprland's `j/cursorpos` minus the window's `at`: GTK 3 did not get the pen in this
  window. The mouse still draws through GTK.
- Built-in presets: `BUILTIN`; the three `JL ...` ones were tuned by rendering 1:1 strokes offline and
  comparing with real brush strokes.

## Sketch overlay

- Layer OVERLAY so it stays over fullscreen painting apps; keyboard mode NONE (never takes focus);
  one instance via `Gtk.Application`; closing ends the process.
- Images are fetched live and kept in memory only (current, one prefetched, ~25 images / 25 MB of
  history); nothing is written to disk on purpose. Sources are undocumented APIs read from the sites'
  JS (2026-12): Line of Action `POST https://line-of-action.com/api/request-images` (`tool_id` 1
  figure, 2 animals, 3 faces, 4 hands/feet, 5 environments, 6 still life; `category1`
  nude/clothed/hands/feet, `category2` gender or `alive`; 100 random per call, pooled per filter) and
  SketchDaily `POST https://api-test.sketchdaily.net/ReferenceSite/<Type>/Next?filters` with the ids
  already shown as body (files at `https://files.sketchdaily.net/references` + `file`), weighted 4:1.
  Nude images from Line of Action only when tagged adult / elder (its figure tool also has minors).
  Quickposes left out (345 px images, same stock as SketchDaily).
- Images decoded at the shown size (PixbufLoader `size-prepared`); the countdown is the only timer.
  Measured ~0.25 % of one core counting down, 0 paused, ~43 MB private.

## Testing without the user's hands

- Never send synthetic pointer / key input (ydotool, uinput) on someone's live desktop without asking.
- Screenshot a window: find it by pid in `hyprctl -j clients`, `grim -g`. Don't kill windows you did
  not start.
- Python tools: `python3 -c "import ast; ast.parse(open(f).read())"` for syntax; the filter builds
  with `dotnet build -c Release -o out` in `otd/`.
