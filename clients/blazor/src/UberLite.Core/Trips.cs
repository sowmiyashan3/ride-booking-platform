using System.Globalization;
using System.Text.Json;

namespace UberLite.Core;

/// <summary>The trip states from src/core/trips/state_machine.h.</summary>
public static class TripState
{
    public const string Requested = "REQUESTED";
    public const string Matched = "MATCHED";
    public const string DriverArrived = "DRIVER_ARRIVED";
    public const string InProgress = "IN_PROGRESS";
    public const string Completed = "COMPLETED";
    public const string Cancelled = "CANCELLED";
    public const string Expired = "EXPIRED";

    public static bool IsFinal(string? s) => s is Completed or Cancelled or Expired;
    public static bool IsActive(string? s) => s is Requested or Matched or DriverArrived or InProgress;

    /// <summary>A rider may cancel until the ride starts (IN_PROGRESS → CANCELLED is system-only).</summary>
    public static bool RiderCanCancel(string? s) => s is Requested or Matched or DriverArrived;

    public static string Describe(string? s) => s switch
    {
        Requested => "Looking for a driver…",
        Matched => "Your driver is on the way",
        DriverArrived => "Your driver has arrived",
        InProgress => "On the way to your destination",
        Completed => "You've arrived. Thanks for riding!",
        Cancelled => "Trip cancelled",
        Expired => "No driver was free. The request expired.",
        _ => s ?? "",
    };
}

/// <summary>A quote from POST /v1/quotes.</summary>
public sealed record Quote(string Id, long FareCents, double? SurgeMultiplier, DateTimeOffset? ExpiresAt)
{
    public static Quote? Parse(JsonElement body)
    {
        var q = Json.Unwrap(body, "quote");
        var id = Json.String(q, "quote_id", "id");
        if (id is null) return null;
        var cents = Json.Long(q, "fare_cents", "total_cents", "price_cents", "amount_cents") ?? 0;
        double? surge = Json.Number(q, "surge_multiplier", "surge");
        var surgeX100 = Json.Number(q, "surge_x100");
        if (surge is null && surgeX100 is not null) surge = surgeX100 / 100.0;
        DateTimeOffset? exp = null;
        if (Json.String(q, "expires_at") is { } s && DateTimeOffset.TryParse(s, CultureInfo.InvariantCulture, DateTimeStyles.AssumeUniversal, out var t)) exp = t;
        else if (Json.Number(q, "expires_at_ms") is { } ms) exp = DateTimeOffset.FromUnixTimeMilliseconds((long)ms);
        else if (Json.Number(q, "expires_in_s", "valid_for_s") is { } secs) exp = DateTimeOffset.UtcNow.AddSeconds(secs);
        return new Quote(id, cents, surge, exp);
    }
}

/// <summary>The parts of a trip the apps need, from GET /v1/trips/{id} or a WebSocket message.</summary>
public sealed record TripInfo(long Id, string? State, LatLng? Pickup, LatLng? Dropoff, long? DriverId, long? FareCents)
{
    public static TripInfo? Parse(JsonElement body)
    {
        var t = Json.Unwrap(body, "trip");
        var id = Json.Long(t, "trip_id", "id");
        if (id is null) return null;
        return new TripInfo(id.Value,
            Json.String(t, "state", "status")?.ToUpperInvariant(),
            Json.Point(t, "pickup"),
            Json.Point(t, "dropoff"),
            Json.Long(t, "driver_id"),
            Json.Long(t, "fare_cents", "total_cents", "price_cents"));
    }
}

public static class Format
{
    public static string Money(long cents) =>
        (cents < 0 ? "-" : "") + "$" + (Math.Abs(cents) / 100).ToString(CultureInfo.InvariantCulture) + "." +
        (Math.Abs(cents) % 100).ToString("00", CultureInfo.InvariantCulture);

    public static string Distance(double meters) =>
        meters < 1000 ? $"{Math.Round(meters / 10) * 10:0} m"
                      : (meters / 1609.344).ToString("0.0", CultureInfo.InvariantCulture) + " mi";

    public static string Duration(double seconds)
    {
        var min = (int)Math.Round(seconds / 60.0);
        return min < 1 ? "under a minute" : min == 1 ? "1 min" : $"{min} min";
    }
}
