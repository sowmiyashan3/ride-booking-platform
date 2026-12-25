using Microsoft.JSInterop;

namespace UberLite.Blazor.Services;

// sessionStorage via JS interop, per tab so rider and driver can be different users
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
