using System.Text.Json;
using UberLite.Core;
using Xunit;

namespace UberLite.Core.Tests;

public class GeoTests
{
    private static readonly LatLng Downtown = new(32.7767, -96.7970);
    private static readonly LatLng LoveField = new(32.8471, -96.8518);

    [Fact]
    public void Haversine_matches_a_known_distance()
    {
        // Downtown Dallas to Love Field is about 9.3 km in a straight line.
        var m = Geo.DistanceMeters(Downtown, LoveField);
        Assert.InRange(m, 9_200, 9_400);
        Assert.Equal(m, Geo.DistanceMeters(LoveField, Downtown), 6);
        Assert.Equal(0, Geo.DistanceMeters(Downtown, Downtown));
    }

    [Fact]
    public void One_degree_of_latitude_is_about_111_km()
    {
        Assert.InRange(Geo.DistanceMeters(new(0, 0), new(1, 0)), 111_000, 111_400);
    }

    [Fact]
    public void Demo_speed_never_trips_the_70_mps_spoof_check()
    {
        foreach (var speedUp in new[] { 1.0, 4, 10, 100 })
            Assert.True(Geo.DemoSpeed(25, speedUp) < 70);
        Assert.Equal(13.4 * 4, Geo.DemoSpeed(13.4, 4), 6);
    }

    [Fact]
    public void Route_parses_the_server_shape()
    {
        var body = JsonSerializer.Deserialize<JsonElement>(
            """{"seconds":120,"meters":1500,"points":[[32.77,-96.79],[32.78,-96.79],[32.78,-96.80]]}""");
        var r = Route.Parse(body)!;
        Assert.Equal(3, r.Points.Count);
        Assert.Equal(1500, r.Meters);
        Assert.Equal(12.5, r.AverageSpeedMps);
        Assert.False(r.StraightLine);
    }

    [Fact]
    public void Route_without_points_is_rejected_and_straight_line_is_marked()
    {
        Assert.Null(Route.Parse(JsonSerializer.Deserialize<JsonElement>("""{"seconds":1}""")));
        Assert.True(Route.Straight(Downtown, LoveField).StraightLine);
    }
}

public class PathMoverTests
{
    // Three points ~111 m apart going north, then east.
    private static readonly LatLng[] Path = { new(0, 0), new(0.001, 0), new(0.001, 0.001) };

    [Fact]
    public void Moves_at_the_given_speed_and_crosses_corners()
    {
        var leg = Geo.DistanceMeters(Path[0], Path[1]);
        var mover = new PathMover(Path, speedMps: 10);

        mover.Advance(5);                       // 50 m: still on the first leg
        Assert.Equal(50, mover.DrivenMeters, 6);
        Assert.Equal(0, mover.Position.Lng, 9);

        mover.Advance((leg + 20 - 50) / 10.0);  // past the corner by 20 m
        Assert.True(mover.Position.Lng > 0);
        Assert.Equal(leg + 20, mover.DrivenMeters, 6);
        Assert.False(mover.Done);
    }

    [Fact]
    public void Stops_exactly_at_the_end()
    {
        var mover = new PathMover(Path, speedMps: 1000);
        mover.Advance(60);
        Assert.True(mover.Done);
        Assert.Equal(Path[^1], mover.Position);
        Assert.Equal(0, mover.RemainingMeters);
        Assert.Equal(Geo.PathLength(Path), mover.DrivenMeters, 6);
    }

    [Fact]
    public void Remaining_plus_driven_is_the_route_length()
    {
        var mover = new PathMover(Path, speedMps: 7);
        for (int i = 0; i < 20; i++)
        {
            mover.Advance(0.25);
            Assert.Equal(Geo.PathLength(Path), mover.RemainingMeters + mover.DrivenMeters, 3);
        }
    }

    [Fact]
    public void A_single_point_route_is_already_done()
    {
        Assert.True(new PathMover(new[] { new LatLng(1, 2) }, 10).Done);
    }
}
