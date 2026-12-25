using System.Globalization;
using System.Net;
using System.Net.Http.Json;
using System.Text.Json;
using UberLite.Core;

namespace UberLite.Blazor.Services;

/// <summary>Typed calls for the REST endpoints the two apps use (README §9).</summary>
public sealed class UberLiteApi(AuthService auth, HttpClient http)
{
    public sealed record Result<T>(T? Value, int Status, string? Error)
    {
        public bool Ok => Value is not null && Error is null;
    }

    public sealed record AppConfig(LatLng Center, int Zoom, bool HasRoadGraph);

    /// <summary>GET /v1/app/config (public): map centre and features. Falls back to downtown Dallas.</summary>
    public async Task<AppConfig> GetAppConfigAsync()
    {
        var fallback = new AppConfig(new LatLng(32.7767, -96.7970), 13, HasRoadGraph: true);
        try
        {
            using var res = await http.GetAsync("v1/app/config");
            if (!res.IsSuccessStatusCode) return fallback;
            var j = await res.Content.ReadFromJsonAsync<JsonElement>();
            var center = Json.Point(j, "center") ?? Json.Point(j, "centre") ?? fallback.Center;
            var zoom = (int)(Json.Number(j, "zoom") ?? fallback.Zoom);
            var roads = Json.Bool(j, "road_routes", "road_graph", "has_road_graph");
            if (roads is null && j.TryGetProperty("features", out var f)) roads = Json.Bool(f, "road_graph", "roads", "routes");
            return new AppConfig(center, zoom, roads ?? true);
        }
        catch (Exception e) when (e is HttpRequestException or JsonException) { return fallback; }
    }

    /// <summary>GET /v1/route: the road route, or a straight line if the server has no road graph.</summary>
    public async Task<Route> GetRouteAsync(LatLng from, LatLng to, CancellationToken ct = default)
    {
        try
        {
            // /v1/route needs a token like every other /v1 call; 404 no_road_graph means "draw a straight line".
            using var res = await auth.SendAsync(() => new HttpRequestMessage(HttpMethod.Get, $"v1/route?from={from}&to={to}"), ct);
            if (res.IsSuccessStatusCode && Route.Parse(await res.Content.ReadFromJsonAsync<JsonElement>(ct)) is { } r)
                return r;
        }
        catch (Exception e) when (e is HttpRequestException or JsonException) { }
        return Route.Straight(from, to);
    }

    /// <summary>POST /v1/quotes. 422 outside_service_area becomes a friendly error.</summary>
    public async Task<Result<Quote>> QuoteAsync(LatLng pickup, LatLng dropoff)
    {
        using var res = await auth.SendAsync(() => new HttpRequestMessage(HttpMethod.Post, "v1/quotes")
        {
            Content = JsonContent.Create(new
            {
                pickup = new { lat = pickup.Lat, lng = pickup.Lng },
                dropoff = new { lat = dropoff.Lat, lng = dropoff.Lng },
            }),
        });
        var body = await ReadJson(res);
        if (res.IsSuccessStatusCode && Quote.Parse(body) is { } q) return new(q, (int)res.StatusCode, null);
        var code = Json.String(body, "error", "code");
        return new(null, (int)res.StatusCode, code == "outside_service_area"
            ? "That pickup is outside the service area."
            : Describe(res.StatusCode, code));
    }

    /// <summary>
    /// POST /v1/trips with an Idempotency-Key. Reuse the same key when retrying the same booking:
    /// the server then returns the same trip (200 replay) instead of booking twice.
    /// </summary>
    public async Task<Result<TripInfo>> BookAsync(string quoteId, string idempotencyKey)
    {
        using var res = await auth.SendAsync(() =>
        {
            var req = new HttpRequestMessage(HttpMethod.Post, "v1/trips") { Content = JsonContent.Create(new { quote_id = quoteId }) };
            req.Headers.Add("Idempotency-Key", idempotencyKey);
            return req;
        });
        var body = await ReadJson(res);
        if (res.IsSuccessStatusCode && TripInfo.Parse(body) is { } t)
            return new(t with { State = t.State ?? TripState.Requested }, (int)res.StatusCode, null);
        return new(null, (int)res.StatusCode, res.StatusCode switch
        {
            HttpStatusCode.Conflict => "You already have an active trip.",
            HttpStatusCode.UnprocessableEntity => "That quote has expired. Get a new price.",
            _ => Describe(res.StatusCode, Json.String(body, "error", "code")),
        });
    }

    public async Task<Result<TripInfo>> GetTripAsync(long id, CancellationToken ct = default)
    {
        using var res = await auth.SendAsync(() => new HttpRequestMessage(HttpMethod.Get, $"v1/trips/{id.ToString(CultureInfo.InvariantCulture)}"), ct);
        var body = await ReadJson(res);
        return res.IsSuccessStatusCode && TripInfo.Parse(body) is { } t
            ? new(t, (int)res.StatusCode, null)
            : new(null, (int)res.StatusCode, Describe(res.StatusCode, Json.String(body, "error")));
    }

    public async Task<Result<bool>> CancelAsync(long id)
    {
        using var res = await auth.SendAsync(() => new HttpRequestMessage(HttpMethod.Post, $"v1/trips/{id.ToString(CultureInfo.InvariantCulture)}/cancel"));
        return res.IsSuccessStatusCode
            ? new(true, (int)res.StatusCode, null)
            : new(false, (int)res.StatusCode, res.StatusCode == HttpStatusCode.Conflict ? "Too late to cancel: the ride has started." : Describe(res.StatusCode, null));
    }

    private static async Task<JsonElement> ReadJson(HttpResponseMessage res)
    {
        try { return await res.Content.ReadFromJsonAsync<JsonElement>(); }
        catch (Exception e) when (e is JsonException or NotSupportedException or InvalidOperationException) { return default; }
    }

    private static string Describe(HttpStatusCode status, string? code) => status switch
    {
        HttpStatusCode.Unauthorized => "Your session ended. Sign in again.",
        HttpStatusCode.Forbidden => "Not allowed for this account.",
        HttpStatusCode.NotFound => "Not found.",
        HttpStatusCode.ServiceUnavailable => "The server is starting up. Try again in a moment.",
        _ => code is null ? $"Request failed ({(int)status})." : $"Request failed: {code}",
    };
}
