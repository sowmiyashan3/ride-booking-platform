using Microsoft.JSInterop;

namespace UberLite.Blazor.Services;

/// <summary>
/// sessionStorage through JS interop. Per tab, so one tab can be a rider and another a driver,
/// and a reload keeps you signed in (same choice as the JS and React apps).
/// </summary>
public sealed class BrowserStorage(IJSRuntime js)
{
    public async ValueTask<string?> GetAsync(string key)
    {
        try { return await js.InvokeAsync<string?>("ulStore.get", key); }
        catch (JSException) { return null; }
    }

    public async ValueTask SetAsync(string key, string value)
    {
        try { await js.InvokeVoidAsync("ulStore.set", key, value); }
        catch (JSException) { /* storage can be disabled; the app still works for this page load */ }
    }

    public async ValueTask RemoveAsync(string key)
    {
        try { await js.InvokeVoidAsync("ulStore.remove", key); }
        catch (JSException) { }
    }
}
