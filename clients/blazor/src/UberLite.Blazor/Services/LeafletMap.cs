using Microsoft.JSInterop;
using UberLite.Core;

namespace UberLite.Blazor.Services;

/// <summary>
/// The street map. Leaflet owns its own DOM and moves markers fast, so C# doesn't render it:
/// this class sends small commands to wwwroot/js/ulmap.js (set this marker, draw this line),
/// and map clicks come back through [JSInvokable] OnMapClick.
/// Same idea as the React app's Map.tsx components that "render nothing".
/// </summary>
public sealed class LeafletMap : IAsyncDisposable
{
    private readonly IJSRuntime _js;
    private readonly string _elementId;
    private DotNetObjectReference<LeafletMap>? _self;
    private bool _created;

    public LeafletMap(IJSRuntime js, string elementId)
    {
        _js = js;
        _elementId = elementId;
    }

    /// <summary>Called when the user taps the map.</summary>
    public Func<LatLng, Task>? Clicked { get; set; }

    public async Task CreateAsync(LatLng center, int zoom)
    {
        _self = DotNetObjectReference.Create(this);
        await _js.InvokeVoidAsync("ulMap.create", _elementId, _self, center.Lat, center.Lng, zoom);
        _created = true;
    }

    /// <summary>kind: "car", "pickup", "dropoff", "me". glide = animate from the old position.</summary>
    public ValueTask SetMarkerAsync(string key, LatLng at, string kind, bool glide = false) =>
        _created ? _js.InvokeVoidAsync("ulMap.setMarker", _elementId, key, at.Lat, at.Lng, kind, glide) : ValueTask.CompletedTask;

    public ValueTask RemoveMarkerAsync(string key) =>
        _created ? _js.InvokeVoidAsync("ulMap.remove", _elementId, key) : ValueTask.CompletedTask;

    /// <summary>Draws a route; dashed = straight line because the server has no road graph.</summary>
    public ValueTask SetRouteAsync(string key, IReadOnlyList<LatLng> points, bool dashed, string color = "#1f6feb") =>
        _created
            ? _js.InvokeVoidAsync("ulMap.setLine", _elementId, key, points.Select(p => new[] { p.Lat, p.Lng }).ToArray(), dashed, color)
            : ValueTask.CompletedTask;

    public ValueTask RemoveRouteAsync(string key) => RemoveMarkerAsync(key);

    public ValueTask FitAsync(params LatLng[] points) =>
        _created && points.Length > 0
            ? _js.InvokeVoidAsync("ulMap.fit", _elementId, points.Select(p => new[] { p.Lat, p.Lng }).ToArray())
            : ValueTask.CompletedTask;

    [JSInvokable]
    public Task OnMapClick(double lat, double lng) =>
        Clicked?.Invoke(new LatLng(lat, lng)) ?? Task.CompletedTask;

    public async ValueTask DisposeAsync()
    {
        if (_created)
        {
            try { await _js.InvokeVoidAsync("ulMap.destroy", _elementId); }
            catch (JSDisconnectedException) { }
        }
        _self?.Dispose();
    }
}
