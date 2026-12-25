using System.Text.Json;
using UberLite.Core;
using Xunit;

namespace UberLite.Core.Tests;

public class JsonTests
{
    private static JsonElement J(string s) => JsonSerializer.Deserialize<JsonElement>(s);

    [Fact]
    public void Trip_id_is_read_as_trip_id_or_id()
    {
        // The JS app once read "id" while the API sent "trip_id"; both must work here.
        Assert.Equal(42, TripInfo.Parse(J("""{"trip_id":42,"state":"MATCHED"}"""))!.Id);
        Assert.Equal(43, TripInfo.Parse(J("""{"id":43}"""))!.Id);
        Assert.Equal(44, TripInfo.Parse(J("""{"trip":{"trip_id":44}}"""))!.Id);
        Assert.Null(TripInfo.Parse(J("""{"state":"MATCHED"}""")));
    }

    [Fact]
    public void Points_can_be_nested_flat_or_arrays()
    {
        var nested = TripInfo.Parse(J("""{"trip_id":1,"pickup":{"lat":1.5,"lng":2.5},"dropoff":[3.5,4.5]}"""))!;
        Assert.Equal(new LatLng(1.5, 2.5), nested.Pickup);
        Assert.Equal(new LatLng(3.5, 4.5), nested.Dropoff);

        var flat = TripInfo.Parse(J("""{"trip_id":1,"pickup_lat":5,"pickup_lng":6}"""))!;
        Assert.Equal(new LatLng(5, 6), flat.Pickup);
        Assert.Null(flat.Dropoff);
    }

    [Fact]
    public void Driver_location_message_reads_its_own_lat_lng()
    {
        Assert.Equal(new LatLng(32.8, -96.8), Json.Point(J("""{"type":"driver_loc","lat":32.8,"lng":-96.8}"""), ""));
    }

    [Fact]
    public void Quote_reads_id_fare_and_surge()
    {
        var q = Quote.Parse(J("""{"quote_id":"q-1","fare_cents":1840,"surge_x100":150,"expires_in_s":120}"""))!;
        Assert.Equal("q-1", q.Id);
        Assert.Equal(1840, q.FareCents);
        Assert.Equal(1.5, q.SurgeMultiplier);
        Assert.NotNull(q.ExpiresAt);
        // A numeric quote id comes back as text.
        Assert.Equal("77", Quote.Parse(J("""{"id":77,"price_cents":900}"""))!.Id);
    }

    [Fact]
    public void State_is_upper_cased()
    {
        Assert.Equal("IN_PROGRESS", TripInfo.Parse(J("""{"trip_id":1,"state":"in_progress"}"""))!.State);
    }

    [Theory]
    [InlineData(1840, "$18.40")]
    [InlineData(5, "$0.05")]
    [InlineData(100000, "$1000.00")]
    public void Money_is_formatted_from_integer_cents(long cents, string expected)
    {
        Assert.Equal(expected, Format.Money(cents));
    }

    [Fact]
    public void Rider_cannot_cancel_once_the_ride_started()
    {
        Assert.True(TripState.RiderCanCancel(TripState.DriverArrived));
        Assert.False(TripState.RiderCanCancel(TripState.InProgress));
        Assert.True(TripState.IsFinal(TripState.Expired));
    }
}
