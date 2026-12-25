using System.Text.Json;

namespace UberLite.Core;

public readonly record struct LatLng(double Lat, double Lng)
{
    public override string ToString() => FormattableString.Invariant($"{Lat:F6},{Lng:F6}");
}

/// <summary>A route from GET /v1/route, or a straight line when the server has no road graph.</summary>
public sealed record Route(IReadOnlyList<LatLng> Points, double Meters, double Seconds, bool StraightLine)
{
    /// <summary>Average speed along the route in m/s (free-flow road speeds from the server).</summary>
    public double AverageSpeedMps => Seconds > 0 ? Meters / Seconds : Geo.DefaultCitySpeedMps;

    public static Route Straight(LatLng from, LatLng to)
    {
        var m = Geo.DistanceMeters(from, to);
        return new Route(new[] { from, to }, m, m / Geo.DefaultCitySpeedMps, StraightLine: true);
    }

    /// <summary>Parses {seconds, meters, points:[[lat,lng],...]}. Returns null if the body has no usable line.</summary>
    public static Route? Parse(JsonElement body)
    {
        if (!body.TryGetProperty("points", out var pts) || pts.ValueKind != JsonValueKind.Array) return null;
        var list = new List<LatLng>(pts.GetArrayLength());
        foreach (var p in pts.EnumerateArray())
        {
            if (p.ValueKind == JsonValueKind.Array && p.GetArrayLength() >= 2)
                list.Add(new LatLng(p[0].GetDouble(), p[1].GetDouble()));
            else if (Json.TryLatLng(p, out var ll))
                list.Add(ll);
        }
        if (list.Count < 2) return null;
        var meters = Json.Number(body, "meters") ?? Geo.PathLength(list);
        var seconds = Json.Number(body, "seconds") ?? meters / Geo.DefaultCitySpeedMps;
        return new Route(list, meters, seconds, StraightLine: false);
    }
}

public static class Geo
{
    public const double EarthRadiusM = 6_371_008.8;

    /// <summary>~30 mph, used when there is no road graph to tell us real speeds.</summary>
    public const double DefaultCitySpeedMps = 13.4;

    /// <summary>
    /// The server rejects any ping implying more than 70 m/s as GPS spoofing.
    /// The demo car never goes faster than this, whatever speed-up is picked.
    /// </summary>
    public const double MaxDemoSpeedMps = 55.0; // same cap as web/driver.html

    /// <summary>Great-circle distance (haversine), the same formula the server uses.</summary>
    public static double DistanceMeters(LatLng a, LatLng b)
    {
        static double Rad(double d) => d * Math.PI / 180.0;
        var dLat = Rad(b.Lat - a.Lat);
        var dLng = Rad(b.Lng - a.Lng);
        var h = Math.Sin(dLat / 2) * Math.Sin(dLat / 2) +
                Math.Cos(Rad(a.Lat)) * Math.Cos(Rad(b.Lat)) * Math.Sin(dLng / 2) * Math.Sin(dLng / 2);
        return 2 * EarthRadiusM * Math.Asin(Math.Min(1.0, Math.Sqrt(h)));
    }

    public static double PathLength(IReadOnlyList<LatLng> points)
    {
        double total = 0;
        for (int i = 1; i < points.Count; i++) total += DistanceMeters(points[i - 1], points[i]);
        return total;
    }

    /// <summary>Linear interpolation; fine over the few meters between two route points.</summary>
    public static LatLng Lerp(LatLng a, LatLng b, double t) =>
        new(a.Lat + (b.Lat - a.Lat) * t, a.Lng + (b.Lng - a.Lng) * t);

    /// <summary>The speed the demo car drives at for a speed-up factor, capped below the spoofing limit.</summary>
    public static double DemoSpeed(double roadSpeedMps, double speedUp) =>
        Math.Min(Math.Max(roadSpeedMps, 1.0) * Math.Max(speedUp, 1.0), MaxDemoSpeedMps);
}
