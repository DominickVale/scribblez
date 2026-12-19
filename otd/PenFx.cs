using System.Net.Sockets;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Text;
using OpenTabletDriver.Plugin;
using OpenTabletDriver.Plugin.Attributes;
using OpenTabletDriver.Plugin.Output;
using OpenTabletDriver.Plugin.Tablet;

namespace Scribblez;

// Things on the pen's way to the apps, so they work in every app (also Windows apps under Wine with a
// WinTab bridge: they read what this filter lets through):
//
// 1. Pressure randomizer: on while ~/.local/state/scribblez/random-on exists, settings in
//    ~/.config/scribblez/random.json (both followed live with inotify, no `otd load`). Edited with
//    scribblez-random (CLI + settings window); its preview runs a Python copy of Randomizer below:
//    keep both in sync.
// 2. Pen menu: a stroke that starts while Super (+ Shift, setting menu_shift) is held (key state
//    read once at the stroke start) is sent to scribblez-menu as "down" / "up" datagrams and its
//    pressure is held at 0 for the whole stroke, so the app under the pen only sees the pen hovering.
//    If scribblez-menu doesn't answer (not running), the stroke goes through untouched.
// 3. Super (no Shift) + pen = window drag (setting super_drag): compositors don't start their
//    Super + left drag from a pen tip, so the stroke is held at 0 too and scribblez-menu presses a
//    real left button through ydotoold ("drag-down" / "drag-up").
// 4. A pen button as a real right click (setting right_click_button): taken out of the report and
//    sent as "rclick-down" / "rclick-up", scribblez-menu holds a real right button meanwhile.
// General settings (menu, keyboards, threshold ...) come from ~/.config/scribblez/settings.json.
//
// Runs after the transform, so it comes after "Scribblez: pressure curve": the offsets are in the
// pressure the apps get.
[PluginName("Scribblez: pen FX (randomizer, pen menu, Super drag, right click)")]
public partial class PenFx : IPositionedPipelineElement<IDeviceReport>
{
    private uint maxPressure;
    private readonly Config config = Config.Shared;
    private readonly Randomizer rnd = new();
    private readonly SuperKey super = new();
    private readonly MenuLink menu = new();
    private bool down;          // pen pressure above the tip threshold (input side)
    private bool menuStroke;    // this stroke belongs to the menu
    private bool dragStroke;    // this stroke drags a window (Super without Shift)
    private bool randomStroke;  // this stroke gets randomized (decided at its start)
    private bool rightHeld;     // the right-click pen button is down and scribblez-menu took it

    [TabletReference]
    public TabletReference Tablet
    {
        set => maxPressure = value?.Properties?.Specifications?.Pen?.MaxPressure ?? 0;
    }

    public event Action<IDeviceReport> Emit;

    public PipelinePosition Position => PipelinePosition.PostTransform;

    public void Consume(IDeviceReport report)
    {
        if (report is ITabletReport t && maxPressure > 0)
            Process(t);
        Emit?.Invoke(report);
    }

    private void Process(ITabletReport t)
    {
        var s = config.Current;
        RightClick(t, s);
        double p = t.Pressure / (double)maxPressure;
        double thr = s.TipThreshold / 100.0;
        bool nowDown = p > thr;

        if (nowDown && !down)
        {
            var (sup, shift) = super.State(s.SuperDevices);
            menuStroke = s.Menu && sup && (shift || !s.MenuShift) && menu.Send("down");
            // Hyprland's Super + left drag (move window) doesn't start from a pen tip: scribblez-menu
            // presses a real left button through ydotoold for the length of the stroke instead
            dragStroke = !menuStroke && s.SuperDrag && sup && !shift && menu.Send("drag-down");
            randomStroke = !menuStroke && !dragStroke && s.Enabled;
            if (randomStroke)
                rnd.Begin(s, t.Position);
        }
        else if (!nowDown && down && menuStroke)
        {
            menu.Send("up");
        }
        else if (!nowDown && down && dragStroke)
        {
            menu.Send("drag-up");
        }
        down = nowDown;

        if (menuStroke || dragStroke)
        {
            if (nowDown)
                t.Pressure = 0;
            else
                menuStroke = dragStroke = false;
            return;
        }
        if (randomStroke && nowDown)
        {
            double q = rnd.Next(s, p, t.Position, thr);
            t.Pressure = (uint)Math.Clamp(Math.Round(q * maxPressure), 0, maxPressure);
        }
    }
}

// ---- pen button -> real right click ---------------------------------------------------------
// Apps (and Hyprland) mostly ignore stylus button 2, so that button is taken out of the report and
// scribblez-menu holds a real right mouse button (ydotoold) while it's down: right click, right drag,
// Super + right drag (resize window), mako's right click on notifications.
// ---- settings ------------------------------------------------------------------------------

public partial class PenFx
{
    private void RightClick(ITabletReport t, Settings s)
    {
        int i = s.RightClickButton - 1;
        if (i < 0 || t.PenButtons == null || i >= t.PenButtons.Length)
            return;
        bool pressed = t.PenButtons[i];
        if (pressed && !rightHeld)
            rightHeld = menu.Send("rclick-down");
        else if (!pressed && rightHeld)
        {
            menu.Send("rclick-up");
            rightHeld = false;
        }
        if (rightHeld)
            t.PenButtons[i] = false;
    }
}

public sealed class Settings
{
    public bool Enabled;
    public double Offset = 15;        // ± % of full pressure (or of the current pressure when Relative)
    public bool Fractal;              // style: false = smooth wander, true = fractal (wander + finer octaves)
    public double Roughness = 50;     // fractal only: 0 = like smooth, 100 = strong fine detail
    public double Grain = 30;         // % of the movement that is new every sample (0 = all wander)
    public double Wavelength = 120;   // px (or ms with Along = time) between wander turns
    public bool AlongTime;            // wander driven by time instead of stroke length
    public double Bias;               // -100..100: moves the middle of the range (negative = lighter)
    public double PerStroke;          // ± %: one random offset per stroke on top
    public double Pulse;              // ± %: regular wave along the stroke
    public double PulseLength = 60;   // px per pulse wave
    public double TaperIn;            // px: pressure fades in over the stroke start
    public bool Relative;             // offsets scale with the pressure (light strokes stay light)
    public double Min = 0;            // % floor of the result
    public double Max = 100;          // % ceiling of the result
    public bool Menu = true;          // Super (+ Shift) + pen opens scribblez-menu
    public bool MenuShift = true;     // also needs Shift held
    public bool SuperDrag = true;     // Super (no Shift) + pen drags windows like Super + left mouse
    public int RightClickButton = 2;  // pen button (1-based) that becomes a real right click, 0 = none
    public double TipThreshold = 1.0; // % = OTD's TipActivationThreshold: results never cross it
    public string[] SuperDevices = Array.Empty<string>();   // keyboards to read; empty = all
}

public sealed class Config
{
    private static readonly string Home = Environment.GetEnvironmentVariable("HOME") ?? "/tmp";
    private static string Xdg(string name, string fallback)
    {
        string v = Environment.GetEnvironmentVariable(name);
        return string.IsNullOrEmpty(v) ? Path.Combine(Home, fallback) : v;
    }
    public static readonly string ConfigDir = Path.Combine(Xdg("XDG_CONFIG_HOME", ".config"), "scribblez");
    public static readonly string SettingsFile = Path.Combine(ConfigDir, "settings.json");
    public static readonly string RandomFile = Path.Combine(ConfigDir, "random.json");
    public static readonly string StateDir = Path.Combine(Xdg("XDG_STATE_HOME", ".local/state"), "scribblez");
    public static readonly string OnFile = Path.Combine(StateDir, "random-on");
    // after the paths: static fields initialize in order
    public static readonly Config Shared = new();

    private volatile Settings current = new();
    private readonly List<FileSystemWatcher> watchers = new();
    private Timer debounce;

    public Settings Current => current;

    private Config()
    {
        try
        {
            Directory.CreateDirectory(ConfigDir);
            Directory.CreateDirectory(StateDir);
            Watch(ConfigDir, "settings.json");
            Watch(ConfigDir, "random.json");
            Watch(StateDir, "random-on");
        }
        catch (Exception e)
        {
            Log.Write("Scribblez", $"Can't watch the settings: {e.Message}", LogLevel.Warning);
        }
        debounce = new Timer(_ => Load(), null, Timeout.Infinite, Timeout.Infinite);
        Load();
    }

    private void Watch(string dir, string name)
    {
        var w = new FileSystemWatcher(dir, name)
        {
            NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite | NotifyFilters.Size,
        };
        FileSystemEventHandler h = (_, _) => debounce?.Change(30, Timeout.Infinite);
        w.Changed += h;
        w.Created += h;
        w.Deleted += h;
        w.Renamed += (_, _) => debounce?.Change(30, Timeout.Infinite);
        w.EnableRaisingEvents = true;
        watchers.Add(w);
    }

    public void Load()
    {
        var s = new Settings();
        Parse(SafeRead(SettingsFile), SettingsFile, r => General(r, s));
        Parse(SafeRead(RandomFile), RandomFile, r => Random(r, s));
        s.Enabled = File.Exists(OnFile);
        current = s;
    }

    private static string SafeRead(string path)
    {
        try { return File.Exists(path) ? File.ReadAllText(path) : null; }
        catch { return null; }
    }

    private static void Parse(string json, string path, Action<System.Text.Json.JsonElement> read)
    {
        if (string.IsNullOrWhiteSpace(json))
            return;
        try
        {
            using var doc = System.Text.Json.JsonDocument.Parse(json, new System.Text.Json.JsonDocumentOptions
            {
                AllowTrailingCommas = true,
                CommentHandling = System.Text.Json.JsonCommentHandling.Skip,
            });
            read(doc.RootElement);
        }
        catch (Exception e)
        {
            Log.Write("Scribblez", $"Bad {path} ({e.Message}), using defaults", LogLevel.Warning);
        }
    }

    private static double N(System.Text.Json.JsonElement r, string k, double d, double lo, double hi) =>
        r.TryGetProperty(k, out var v) && v.TryGetDouble(out var x) ? Math.Clamp(x, lo, hi) : d;

    private static bool B(System.Text.Json.JsonElement r, string k, bool d) =>
        r.TryGetProperty(k, out var v) && (v.ValueKind == System.Text.Json.JsonValueKind.True ||
                                            v.ValueKind == System.Text.Json.JsonValueKind.False)
            ? v.GetBoolean() : d;

    private static void General(System.Text.Json.JsonElement r, Settings s)
    {
        s.Menu = B(r, "menu", s.Menu);
        s.MenuShift = B(r, "menu_shift", s.MenuShift);
        s.SuperDrag = B(r, "super_drag", s.SuperDrag);
        s.RightClickButton = (int)N(r, "right_click_button", s.RightClickButton, 0, 8);
        s.TipThreshold = N(r, "tip_threshold", s.TipThreshold, 0, 100);
        if (r.TryGetProperty("keyboards", out var d) && d.ValueKind == System.Text.Json.JsonValueKind.Array)
            s.SuperDevices = d.EnumerateArray().Where(e => e.ValueKind == System.Text.Json.JsonValueKind.String)
                .Select(e => e.GetString()).ToArray();
    }

    private static void Random(System.Text.Json.JsonElement r, Settings s)
    {
        s.Offset = N(r, "offset", s.Offset, 0, 100);
        s.Fractal = r.TryGetProperty("style", out var st) && st.ValueKind == System.Text.Json.JsonValueKind.String
                    && st.GetString() == "fractal";
        s.Grain = r.TryGetProperty("grain", out _) ? N(r, "grain", s.Grain, 0, 100)
                : 100 - N(r, "smoothness", 100 - s.Grain, 0, 100);
        s.AlongTime = r.TryGetProperty("along", out var al) && al.ValueKind == System.Text.Json.JsonValueKind.String
                      && al.GetString() == "time";
        s.Roughness = N(r, "roughness", s.Roughness, 0, 100);
        s.Wavelength = N(r, "wavelength", s.Wavelength, 1, 5000);
        s.Bias = N(r, "bias", s.Bias, -100, 100);
        s.PerStroke = N(r, "per_stroke", s.PerStroke, 0, 100);
        s.Pulse = N(r, "pulse", s.Pulse, 0, 100);
        s.PulseLength = N(r, "pulse_length", s.PulseLength, 1, 5000);
        s.TaperIn = N(r, "taper_in", s.TaperIn, 0, 2000);
        s.Relative = B(r, "relative", s.Relative);
        s.Min = N(r, "min", s.Min, 0, 100);
        s.Max = N(r, "max", s.Max, 0, 100);
    }
}

// ---- the randomizer ------------------------------------------------------------------------
// Python copy in bin/scribblez-random (preview): keep both in sync.

public sealed class Randomizer
{
    private ulong state = 0x9E3779B97F4A7C15UL;
    private uint seed;
    private double strokeOffset;
    private double dist;
    private Vector2 last;
    private long startTicks;
    private double grain;

    private double Rand01()
    {
        // xorshift64*
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return ((state * 0x2545F4914F6CDD1DUL) >> 11) * (1.0 / 9007199254740992.0);
    }

    private double RandSigned() => Rand01() * 2 - 1;

    // lattice value in -1..1 for wander noise, from the stroke seed
    private double Lattice(long i)
    {
        uint h = seed ^ (uint)(i * 0x27D4EB2D);
        h ^= h >> 15; h *= 0x85EBCA6B;
        h ^= h >> 13; h *= 0xC2B2AE35;
        h ^= h >> 16;
        return h / (double)uint.MaxValue * 2 - 1;
    }

    private double Wander(double x)
    {
        long i = (long)Math.Floor(x);
        double f = x - i;
        double u = f * f * f * (f * (f * 6 - 15) + 10); // quintic fade
        return Lattice(i) + (Lattice(i + 1) - Lattice(i)) * u;
    }

    public void Seed(ulong s) => state = s == 0 ? 1 : s;

    public void Begin(Settings s, Vector2 pos)
    {
        state ^= (ulong)Environment.TickCount64 * 0x9E3779B97F4A7C15UL;
        Rand01();
        seed = (uint)(Rand01() * uint.MaxValue);
        strokeOffset = RandSigned();
        grain = RandSigned();
        dist = 0;
        last = pos;
        startTicks = Environment.TickCount64;
    }

    // p, thr: 0..1. Returns the new pressure 0..1, kept above the tip threshold.
    public double Next(Settings s, double p, Vector2 pos, double thr, double? timeMs = null)
    {
        dist += Vector2.Distance(pos, last);
        last = pos;
        double t = s.AlongTime ? (timeMs ?? Environment.TickCount64 - startTicks) : dist;
        return Shape(s, p, t, dist, thr);
    }

    // fractal: octaves at 2x frequency, each weighted by gain = roughness (0..0.85)
    private double Fbm(double x, double roughness)
    {
        double gain = roughness / 100 * 0.85, amp = 1, sum = 0, norm = 0;
        for (int o = 0; o < 5; o++)
        {
            sum += amp * Wander(x + o * 31.7);
            norm += amp * amp;
            amp *= gain;
            x *= 2;
        }
        return sum / Math.Sqrt(norm);
    }

    public double Shape(Settings s, double p, double t, double d, double thr)
    {
        double g = s.Grain / 100;
        grain = RandSigned();
        double x = t / s.Wavelength;
        double baseN = s.Fractal ? Fbm(x, s.Roughness) : Wander(x);
        double n = (1 - g) * baseN + g * grain;
        double norm = Math.Sqrt(g * g + (1 - g) * (1 - g)); // keep the full ± range when mixing
        n = Math.Clamp(n / norm, -1, 1);
        n = Math.Clamp(n + s.Bias / 100, -1, 1);

        double delta = s.Offset / 100 * n
                     + s.PerStroke / 100 * strokeOffset
                     + s.Pulse / 100 * Math.Sin(2 * Math.PI * d / s.PulseLength);

        if (s.TaperIn > 0 && d < s.TaperIn)
        {
            double r = d / s.TaperIn;
            p *= r * r * (3 - 2 * r);
        }
        double q = s.Relative ? p * (1 + delta) : p + delta;
        double lo = Math.Max(s.Min / 100, thr + 0.002);
        double hi = Math.Max(lo, s.Max / 100);
        return Math.Clamp(q, lo, Math.Min(hi, 1));
    }
}

// ---- Super / Shift state: EVIOCGKEY on the keyboards (setting "keyboards", empty = all) ----

public sealed class SuperKey
{
    private const int O_RDONLY = 0, O_NONBLOCK = 0x800, O_CLOEXEC = 0x80000;
    private const int KeyBytes = 96;                     // KEY_MAX 0x2ff -> 768 bits
    private static readonly ulong EVIOCGKEY = (2UL << 30) | ((ulong)KeyBytes << 16) | ((ulong)'E' << 8) | 0x18;
    private const int KEY_LEFTMETA = 125, KEY_RIGHTMETA = 126, KEY_LEFTSHIFT = 42, KEY_RIGHTSHIFT = 54;

    [DllImport("libc", SetLastError = true)] private static extern int open(string path, int flags);
    [DllImport("libc", SetLastError = true)] private static extern int close(int fd);
    [DllImport("libc", SetLastError = true)] private static extern unsafe int ioctl(int fd, ulong req, byte* buf);

    private readonly List<int> fds = new();
    private string[] names;
    private long lastScan = -100000;

    // (Super held, Shift held) on the configured keyboards
    public unsafe (bool, bool) State(string[] deviceNames)
    {
        if (fds.Count == 0 || !ReferenceEquals(names, deviceNames))
            Scan(deviceNames, force: !ReferenceEquals(names, deviceNames));
        byte* buf = stackalloc byte[KeyBytes];
        bool sup = false, shift = false;
        foreach (int fd in fds.ToArray())
        {
            if (ioctl(fd, EVIOCGKEY, buf) < 0)
            {
                close(fd);
                fds.Remove(fd);
                continue;
            }
            bool Down(int k) => (buf[k / 8] & (1 << (k % 8))) != 0;
            sup |= Down(KEY_LEFTMETA) || Down(KEY_RIGHTMETA);
            shift |= Down(KEY_LEFTSHIFT) || Down(KEY_RIGHTSHIFT);
        }
        if (fds.Count == 0)
            Scan(deviceNames, force: false);
        return (sup, shift);
    }

    // capabilities/key: hex words of 64 bits, the highest first
    private static bool HasKey(string dir, int key)
    {
        try
        {
            var words = File.ReadAllText(Path.Combine(dir, "device/capabilities/key")).Trim().Split(' ');
            int w = words.Length - 1 - key / 64;
            return w >= 0 && (Convert.ToUInt64(words[w], 16) >> (key % 64) & 1) != 0;
        }
        catch { return false; }
    }

    private void Scan(string[] deviceNames, bool force)
    {
        long now = Environment.TickCount64;
        if (!force && now - lastScan < 2000)
            return;
        lastScan = now;
        names = deviceNames;
        foreach (int fd in fds)
            close(fd);
        fds.Clear();
        try
        {
            foreach (var dir in Directory.GetDirectories("/sys/class/input", "event*"))
            {
                string name;
                try { name = File.ReadAllText(Path.Combine(dir, "device/name")).Trim(); }
                catch { continue; }
                if (deviceNames.Length > 0 ? !deviceNames.Contains(name) : !HasKey(dir, KEY_LEFTMETA))
                    continue;
                int fd = open("/dev/input/" + Path.GetFileName(dir), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd >= 0)
                    fds.Add(fd);
            }
        }
        catch (Exception e)
        {
            Log.Write("Scribblez", $"Keyboard scan failed: {e.Message}", LogLevel.Warning);
        }
    }
}

// ---- datagrams to scribblez-menu ---------------------------------------------------------------

public sealed class MenuLink
{
    [DllImport("libc")] private static extern uint getuid();

    private Socket sock;
    private readonly UnixDomainSocketEndPoint ep;

    public MenuLink()
    {
        string run = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        if (string.IsNullOrEmpty(run))
            run = $"/run/user/{getuid()}";
        ep = new UnixDomainSocketEndPoint(Path.Combine(run, "scribblez-menu.sock"));
    }

    // true when scribblez-menu took it
    public bool Send(string msg)
    {
        try
        {
            sock ??= new Socket(AddressFamily.Unix, SocketType.Dgram, ProtocolType.Unspecified) { Blocking = false };
            sock.SendTo(Encoding.ASCII.GetBytes(msg), ep);
            return true;
        }
        catch (SocketException)
        {
            return false;
        }
        catch (ObjectDisposedException)
        {
            sock = null;
            return false;
        }
    }
}
