namespace UberLite.Core;

/// <summary>
/// Drives a car along a route: call Advance with the elapsed time and get the new position.
/// Same job as PathMover in frontend/src/lib/geo.ts.
/// </summary>
public sealed class PathMover
{
    private readonly IReadOnlyList<LatLng> _points;
    private int _segment;            // the car is between _points[_segment] and _points[_segment + 1]
    private double _intoSegmentM;    // meters already driven inside that segment

    public PathMover(IReadOnlyList<LatLng> points, double speedMps)
    {
        if (points.Count == 0) throw new ArgumentException("a route needs at least one point", nameof(points));
        _points = points;
        SpeedMps = speedMps;
        Position = points[0];
        Done = points.Count == 1;
    }

    public double SpeedMps { get; set; }
    public LatLng Position { get; private set; }
    public bool Done { get; private set; }
    public double DrivenMeters { get; private set; }

    public double RemainingMeters
    {
        get
        {
            if (Done) return 0;
            double rest = Geo.DistanceMeters(_points[_segment], _points[_segment + 1]) - _intoSegmentM;
            for (int i = _segment + 2; i < _points.Count; i++) rest += Geo.DistanceMeters(_points[i - 1], _points[i]);
            return Math.Max(0, rest);
        }
    }

    /// <summary>Moves the car forward by speed × seconds, across as many route points as needed.</summary>
    public LatLng Advance(double seconds)
    {
        if (Done || seconds <= 0) return Position;
        double budget = SpeedMps * seconds;

        while (budget > 0 && _segment < _points.Count - 1)
        {
            var a = _points[_segment];
            var b = _points[_segment + 1];
            double segLen = Geo.DistanceMeters(a, b);
            double left = segLen - _intoSegmentM;

            if (budget < left)
            {
                _intoSegmentM += budget;
                DrivenMeters += budget;
                Position = Geo.Lerp(a, b, segLen > 0 ? _intoSegmentM / segLen : 1);
                return Position;
            }

            budget -= left;
            DrivenMeters += left;
            _segment++;
            _intoSegmentM = 0;
            Position = b;
        }

        Done = true;
        Position = _points[^1];
        return Position;
    }
}
