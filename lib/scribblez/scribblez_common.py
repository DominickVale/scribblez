"""Shared bits of the Scribblez tools: paths, general settings, colors, Hyprland IPC."""
import json
import os
import re
import socket

HOME = os.path.expanduser("~")
CONFIG_DIR = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config"), "scribblez")
STATE_DIR = os.path.join(os.environ.get("XDG_STATE_HOME") or os.path.join(HOME, ".local/state"), "scribblez")
SETTINGS = os.path.join(CONFIG_DIR, "settings.json")
OTD_SETTINGS = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config"),
                            "OpenTabletDriver/settings.json")
OTD_CURVE = "Scribblez.PressureCurve"     # the two filters of the Scribblez OpenTabletDriver plugin
OTD_PENFX = "Scribblez.PenFx"

# General settings (settings.json), read by the OpenTabletDriver plugin and scribblez-menu.
GENERAL = {
    "menu": True,                # Super (+ Shift) + pen stroke opens the radial menu
    "menu_shift": True,          # ... only with Shift held too
    "super_drag": True,          # Super (no Shift) + pen drag moves windows (needs ydotoold)
    "right_click_button": 2,     # pen button (1-based) that becomes a real right click, 0 = off
    "keyboards": [],             # evdev names to read Super / Shift from; empty = every keyboard
    "tip_threshold": 1.0,        # OpenTabletDriver's tip activation threshold, % of max pressure
    "colors": "dark",            # dark | light | path to a file of "name: #rrggbb[aa];" tokens
}

# Color tokens (the names a token file may set).
DARK = {"bg": "#141414f7", "bg-opaque": "#141414ff", "bg-field": "#1f1f1fff", "field-border": "#ffffff14",
        "fg": "#e8e8e8ff", "muted": "#8c8c8cff", "accent": "#daa520ff", "border-color": "#daa520aa",
        "selected-bg": "#daa52033", "selected-fg": "#f5f5f5ff"}
LIGHT = {"bg": "#f6f6f6f7", "bg-opaque": "#f6f6f6ff", "bg-field": "#ffffffff", "field-border": "#0000001a",
         "fg": "#1c1c1cff", "muted": "#6e6e6eff", "accent": "#a8790bff", "border-color": "#daa520ff",
         "selected-bg": "#daa52033", "selected-fg": "#1c1c1cff"}


def write_json(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(data, f, indent=2)
        f.write("\n")
    os.replace(tmp, path)


def load_settings():
    s = json.loads(json.dumps(GENERAL))
    try:
        disk = json.load(open(SETTINGS))
        if isinstance(disk, dict):
            s.update({k: v for k, v in disk.items() if k in GENERAL})
    except (OSError, ValueError):
        pass
    return s


def save_settings(s):
    write_json(SETTINGS, {k: s.get(k, v) for k, v in GENERAL.items()})


def colors_file(settings=None):
    """The token file the colors come from, or None for the built-in dark / light set."""
    c = str((settings or load_settings()).get("colors") or "dark")
    return None if c in ("dark", "light") else os.path.expanduser(c)


def tokens(settings=None):
    settings = settings or load_settings()
    base = LIGHT if settings.get("colors") == "light" else DARK
    path = colors_file(settings)
    t = {}
    if path:
        try:
            t = dict(re.findall(r"^\s*([a-z-]+):\s*(#[0-9a-fA-F]{6,8})\s*;", open(path).read(), re.M))
        except OSError:
            pass
    return {**base, **t}


def watched_paths(settings=None):
    """Files whose change means new colors: settings.json and the token file (realpath: day/night
    setups often flip a symlink)."""
    paths = [SETTINGS]
    path = colors_file(settings)
    if path:
        paths += [path, os.path.realpath(path)]
    return paths


def theme_stamp(settings=None):
    """Changes when the colors may have changed (cheap enough for a 2 s poll)."""
    out = []
    for p in watched_paths(settings):
        try:
            st = os.stat(p)
            out.append((p, os.path.realpath(p), st.st_mtime_ns))
        except OSError:
            out.append((p, None, 0))
    return tuple(out)


def rgba(hexval, alpha=None):
    h = hexval.lstrip("#")
    r, g, b = (int(h[i:i + 2], 16) / 255 for i in (0, 2, 4))
    a = int(h[6:8], 16) / 255 if len(h) == 8 else 1.0
    return r, g, b, a if alpha is None else alpha


def cssc(hexval):
    """#rrggbbaa -> rgba() (GTK3 CSS has no 8-digit hex)."""
    r, g, b, a = rgba(hexval)
    return f"rgba({round(r * 255)},{round(g * 255)},{round(b * 255)},{a:.3f})"


def hypr_request(cmd):
    """One Hyprland IPC request ("j/cursorpos" ...); parsed JSON for j/ requests, None on failure."""
    sig = os.environ.get("HYPRLAND_INSTANCE_SIGNATURE")
    run = os.environ.get("XDG_RUNTIME_DIR", "/tmp")
    if not sig:
        return None
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.settimeout(0.5)
        s.connect(os.path.join(run, "hypr", sig, ".socket.sock"))
        s.sendall(cmd.encode())
        data = b""
        while chunk := s.recv(65536):
            data += chunk
        return json.loads(data) if cmd.startswith("j/") else data.decode()
    except (OSError, ValueError):
        return None
    finally:
        s.close()


def ensure_otd_filters(load_now=True):
    """Add the two Scribblez filters to every OpenTabletDriver profile if missing (they run at their
    own pipeline positions, so their order in the list doesn't matter). False if the settings can't
    be read."""
    import subprocess
    try:
        s = json.load(open(OTD_SETTINGS))
    except (OSError, ValueError):
        return False
    changed = False
    for prof in s.get("Profiles", []):
        filters = prof.setdefault("Filters", [])
        for path in (OTD_CURVE, OTD_PENFX):
            if not any(f.get("Path") == path for f in filters):
                filters.append({"Path": path, "Settings": [], "Enable": True})
                changed = True
    if changed:
        tmp = OTD_SETTINGS + ".scribblez.tmp"
        with open(tmp, "w") as f:
            json.dump(s, f, indent=2)
        os.replace(tmp, OTD_SETTINGS)
        if load_now:
            subprocess.run(["otd", "load", OTD_SETTINGS], capture_output=True)
    return True
