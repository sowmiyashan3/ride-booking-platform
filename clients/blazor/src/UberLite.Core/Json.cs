using System.Globalization;
using System.Text.Json;

namespace UberLite.Core;

/// <summary>
/// Tolerant readers for the server's JSON. Each takes several candidate names, so a field
/// called trip_id or id, fare_cents or price_cents, pickup:{lat,lng} or pickup_lat/pickup_lng
/// all work. (The JS app once read trip "id" while the API sent "trip_id"; this avoids that class of bug.)
/// </summary>
public static class Json
{
    public static string? String(JsonElement obj, params string[] names)
    {
        foreach (var n in names)
            if (obj.ValueKind == JsonValueKind.Object && obj.TryGetProperty(n, out var v))
                return v.ValueKind switch
                {
                    JsonValueKind.String => v.GetString(),
                    JsonValueKind.Number => v.GetRawText(),
                    JsonValueKind.True => "true",
                    JsonValueKind.False => "false",
                    _ => null,
                };
        return null;
    }

    public static double? Number(JsonElement obj, params string[] names)
    {
        foreach (var n in names)
            if (obj.ValueKind == JsonValueKind.Object && obj.TryGetProperty(n, out var v))
            {
                if (v.ValueKind == JsonValueKind.Number) return v.GetDouble();
                if (v.ValueKind == JsonValueKind.String &&
                    double.TryParse(v.GetString(), NumberStyles.Float, CultureInfo.InvariantCulture, out var d)) return d;
            }
        return null;
    }

    public static long? Long(JsonElement obj, params string[] names)
    {
        var d = Number(obj, names);
        return d is null ? null : (long)Math.Round(d.Value);
    }

    public static bool? Bool(JsonElement obj, params string[] names)
    {
        foreach (var n in names)
            if (obj.ValueKind == JsonValueKind.Object && obj.TryGetProperty(n, out var v))
                if (v.ValueKind is JsonValueKind.True or JsonValueKind.False) return v.GetBoolean();
        return null;
    }

    /// <summary>Reads {lat,lng} / {latitude,longitude} / [lat,lng].</summary>
    public static bool TryLatLng(JsonElement v, out LatLng ll)
    {
        ll = default;
        if (v.ValueKind == JsonValueKind.Array && v.GetArrayLength() >= 2 &&
            v[0].ValueKind == JsonValueKind.Number && v[1].ValueKind == JsonValueKind.Number)
        {
            ll = new LatLng(v[0].GetDouble(), v[1].GetDouble());
            return true;
        }
        var lat = Number(v, "lat", "latitude");
        var lng = Number(v, "lng", "lon", "longitude");
        if (lat is null || lng is null) return false;
        ll = new LatLng(lat.Value, lng.Value);
        return true;
    }

    /// <summary>
    /// Reads a point called <paramref name="name"/>: either a nested object ("pickup":{...})
    /// or flat fields ("pickup_lat","pickup_lng"). With name "" it reads lat/lng on the object itself.
    /// </summary>
    public static LatLng? Point(JsonElement obj, string name)
    {
        if (obj.ValueKind != JsonValueKind.Object) return null;
        if (name.Length == 0) return TryLatLng(obj, out var self) ? self : null;
        if (obj.TryGetProperty(name, out var nested) && TryLatLng(nested, out var ll)) return ll;
        var lat = Number(obj, name + "_lat");
        var lng = Number(obj, name + "_lng", name + "_lon");
        return lat is null || lng is null ? null : new LatLng(lat.Value, lng.Value);
    }

    /// <summary>The message type of a WebSocket JSON message ("type", or "event"/"t").</summary>
    public static string Type(JsonElement msg) => String(msg, "type", "event", "t") ?? "";

    /// <summary>Unwraps {"trip":{...}} if the server nests the trip.</summary>
    public static JsonElement Unwrap(JsonElement obj, string name) =>
        obj.ValueKind == JsonValueKind.Object && obj.TryGetProperty(name, out var inner) &&
        inner.ValueKind == JsonValueKind.Object ? inner : obj;
}
