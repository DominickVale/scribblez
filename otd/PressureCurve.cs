using System.Globalization;
using OpenTabletDriver.Plugin;
using OpenTabletDriver.Plugin.Attributes;
using OpenTabletDriver.Plugin.Output;
using OpenTabletDriver.Plugin.Tablet;

namespace Scribblez;

// Pen pressure through a curve drawn in scribblez-pressure (the graph app writes the points
// into this filter's "Curve" setting and loads the settings into the daemon).
// Curve = points "x,y x,y ..." in 0..1 (pen force -> output pressure), sorted by x, joined by a
// monotone cubic (Fritsch-Carlson), so the curve never overshoots or turns back between points.
// scribblez-pressure draws the curve with the same interpolation: keep both in sync.
[PluginName("Scribblez: pressure curve")]
public class PressureCurve : IPositionedPipelineElement<IDeviceReport>
{
    private double[] xs = { 0, 1 };
    private double[] ys = { 0, 1 };
    private double[] ms = { 1, 1 };
    private string curve = "0,0 1,1";
    private uint maxPressure;

    [TabletReference]
    public TabletReference Tablet
    {
        set => maxPressure = value?.Properties?.Specifications?.Pen?.MaxPressure ?? 0;
    }

    [Property("Curve"), DefaultPropertyValue("0,0 1,1"),
     ToolTip("Edit it with the graph in scribblez-pressure. Points x,y in 0..1: pen force -> pressure.")]
    public string Curve
    {
        get => curve;
        set
        {
            curve = value;
            try
            {
                Parse(value);
            }
            catch (Exception e)
            {
                Log.Write("Scribblez", $"Bad curve \"{value}\" ({e.Message}), using a straight line", LogLevel.Warning);
                xs = new double[] { 0, 1 };
                ys = new double[] { 0, 1 };
                ms = new double[] { 1, 1 };
            }
        }
    }

    public event Action<IDeviceReport> Emit;

    public PipelinePosition Position => PipelinePosition.PreTransform;

    public void Consume(IDeviceReport report)
    {
        if (report is ITabletReport tablet && maxPressure > 0)
        {
            double x = Math.Clamp(tablet.Pressure / (double)maxPressure, 0, 1);
            double y = tablet.Pressure == 0 ? 0 : Math.Clamp(Eval(x), 0, 1);
            tablet.Pressure = (uint)Math.Round(y * maxPressure);
        }
        Emit?.Invoke(report);
    }

    private void Parse(string text)
    {
        var pts = text.Split(new[] { ' ', ';', '\n' }, StringSplitOptions.RemoveEmptyEntries)
            .Select(p => p.Split(','))
            .Select(p => (x: double.Parse(p[0], CultureInfo.InvariantCulture), y: double.Parse(p[1], CultureInfo.InvariantCulture)))
            .Select(p => (x: Math.Clamp(p.x, 0, 1), y: Math.Clamp(p.y, 0, 1)))
            .OrderBy(p => p.x)
            .ToList();
        if (pts.Count == 0 || pts[0].x > 0)
            pts.Insert(0, (0, 0));
        if (pts[^1].x < 1)
            pts.Add((1, pts[^1].y));
        // drop points with the same x (keep the last), the interpolation needs increasing x
        var clean = new List<(double x, double y)>();
        foreach (var p in pts)
        {
            if (clean.Count > 0 && p.x - clean[^1].x < 1e-6)
                clean[^1] = p;
            else
                clean.Add(p);
        }
        if (clean.Count < 2)
            throw new FormatException("need at least 2 points");

        int n = clean.Count;
        var nx = clean.Select(p => p.x).ToArray();
        var ny = clean.Select(p => p.y).ToArray();
        xs = nx;
        ys = ny;
        ms = Tangents(nx, ny);
    }

    // Fritsch-Carlson tangents for a monotone cubic Hermite spline
    private static double[] Tangents(double[] x, double[] y)
    {
        int n = x.Length;
        var d = new double[n - 1];
        for (int i = 0; i < n - 1; i++)
            d[i] = (y[i + 1] - y[i]) / (x[i + 1] - x[i]);
        var m = new double[n];
        m[0] = d[0];
        m[n - 1] = d[n - 2];
        for (int i = 1; i < n - 1; i++)
            m[i] = d[i - 1] * d[i] <= 0 ? 0 : (d[i - 1] + d[i]) / 2;
        for (int i = 0; i < n - 1; i++)
        {
            if (d[i] == 0)
            {
                m[i] = 0;
                m[i + 1] = 0;
                continue;
            }
            double a = m[i] / d[i], b = m[i + 1] / d[i];
            double s = a * a + b * b;
            if (s > 9)
            {
                double t = 3 / Math.Sqrt(s);
                m[i] = t * a * d[i];
                m[i + 1] = t * b * d[i];
            }
        }
        return m;
    }

    private double Eval(double x)
    {
        int n = xs.Length;
        int i = 0;
        while (i < n - 2 && x > xs[i + 1])
            i++;
        double h = xs[i + 1] - xs[i];
        double t = (x - xs[i]) / h;
        double t2 = t * t, t3 = t2 * t;
        return (2 * t3 - 3 * t2 + 1) * ys[i] + (t3 - 2 * t2 + t) * h * ms[i]
             + (-2 * t3 + 3 * t2) * ys[i + 1] + (t3 - t2) * h * ms[i + 1];
    }
}
