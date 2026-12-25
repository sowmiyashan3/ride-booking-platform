using System.Net;
using System.Net.Http.Headers;
using System.Net.Http.Json;
using System.Text.Json;
using UberLite.Core;

namespace UberLite.Blazor.Services;

/// <summary>
/// Signing in and keeping the token fresh. The C# version of frontend/src/lib/auth.ts:
/// - dev login (POST /v1/auth/dev-token), tokens kept in memory + sessionStorage;
/// - refresh one minute before the 15-minute access token expires;
/// - one shared refresh: refresh tokens work ONCE (the server treats reuse as theft and revokes
///   the session), so two requests that both get a 401 must not both refresh;
/// - SendAsync retries a request once after a 401.
/// </summary>
public sealed class AuthService(HttpClient http, BrowserStorage storage) : IAsyncDisposable
{
    private const string StorageKey = "ul.blazor.auth";

    private string? _refreshToken;
    private Task<bool>? _refreshInFlight;
    private CancellationTokenSource? _timerCts;

    public string? Role { get; private set; }
    public long Id { get; private set; }
    public string? AccessToken { get; private set; }
    public DateTimeOffset ExpiresAt { get; private set; }
    public bool SignedIn => AccessToken is not null;

    /// <summary>Raised after sign-in, refresh and sign-out. Sockets reconnect with the new token.</summary>
    public event Action? Changed;

    public Uri ApiBase => http.BaseAddress!;

    /// <summary>Restores a session saved in this tab, if it is for the same role.</summary>
    public async Task<bool> RestoreAsync(string role)
    {
        if (SignedIn && Role == role) return true;
        var saved = await storage.GetAsync(StorageKey);
        if (saved is null) return false;
        try
        {
            var s = JsonSerializer.Deserialize<Saved>(saved);
            if (s is null || s.Role != role) return false;
            Apply(s.Role, s.Id, s.Access, s.Refresh, s.ExpiresAt);
            if (ExpiresAt - DateTimeOffset.UtcNow < TimeSpan.FromMinutes(1)) return await RefreshAsync();
            return true;
        }
        catch (JsonException) { return false; }
    }

    public async Task SignInAsync(string role, long id)
    {
        using var res = await http.PostAsJsonAsync("v1/auth/dev-token", new { role, id });
        if (!res.IsSuccessStatusCode)
            throw new InvalidOperationException(res.StatusCode == HttpStatusCode.NotFound || res.StatusCode == HttpStatusCode.Forbidden
                ? "Dev sign-in is turned off on this server (dev_tokens_enabled)."
                : $"Sign-in failed ({(int)res.StatusCode}).");
        var body = await res.Content.ReadFromJsonAsync<JsonElement>();
        var access = Json.String(body, "access_token", "token") ?? throw new InvalidOperationException("The server sent no token.");
        var expiresIn = Json.Number(body, "expires_in_s", "expires_in") ?? 900;
        Apply(role, id, access, Json.String(body, "refresh_token"), DateTimeOffset.UtcNow.AddSeconds(expiresIn));
        await SaveAsync();
        Changed?.Invoke();
    }

    public async Task SignOutAsync()
    {
        if (AccessToken is not null)
        {
            try
            {
                using var req = new HttpRequestMessage(HttpMethod.Post, "v1/auth/logout")
                { Content = JsonContent.Create(new { refresh_token = _refreshToken }) };
                req.Headers.Authorization = new AuthenticationHeaderValue("Bearer", AccessToken);
                using var _ = await http.SendAsync(req);
            }
            catch (HttpRequestException) { /* signing out locally is what matters */ }
        }
        await ClearAsync();
    }

    /// <summary>
    /// Sends a request with the access token. On 401 it refreshes once and sends a fresh copy
    /// (a request message can't be sent twice, hence the factory).
    /// </summary>
    public async Task<HttpResponseMessage> SendAsync(Func<HttpRequestMessage> makeRequest, CancellationToken ct = default)
    {
        var res = await SendOnce(makeRequest, ct);
        if (res.StatusCode != HttpStatusCode.Unauthorized || _refreshToken is null) return res;
        res.Dispose();
        if (!await RefreshAsync()) return new HttpResponseMessage(HttpStatusCode.Unauthorized);
        return await SendOnce(makeRequest, ct);
    }

    /// <summary>The WebSocket URL for a path: http→ws, https→wss, token as ?token= (no headers on a WS handshake).</summary>
    public Uri WebSocketUri(string path, Uri? otherNode = null)
    {
        var b = new UriBuilder(new Uri(otherNode ?? ApiBase, path));
        b.Scheme = b.Scheme == Uri.UriSchemeHttps || b.Scheme == "wss" ? "wss" : "ws";
        if (b.Port == 80 && b.Scheme == "ws" || b.Port == 443 && b.Scheme == "wss") b.Port = -1;
        b.Query = "token=" + Uri.EscapeDataString(AccessToken ?? "");
        return b.Uri;
    }

    /// <summary>Refreshes the token. Concurrent callers share one call.</summary>
    public Task<bool> RefreshAsync()
    {
        // Blazor WebAssembly runs on one thread, so this check-then-set can't race.
        return _refreshInFlight ??= DoRefresh();

        async Task<bool> DoRefresh()
        {
            try
            {
                if (_refreshToken is null) { await ClearAsync(); return false; }
                using var res = await http.PostAsJsonAsync("v1/auth/refresh", new { refresh_token = _refreshToken });
                if (!res.IsSuccessStatusCode)
                {
                    // 401 refresh_token_reused (or expired/revoked): this session is over.
                    await ClearAsync();
                    return false;
                }
                var body = await res.Content.ReadFromJsonAsync<JsonElement>();
                var access = Json.String(body, "access_token", "token");
                if (access is null) { await ClearAsync(); return false; }
                Apply(Role!, Id, access, Json.String(body, "refresh_token") ?? _refreshToken,
                      DateTimeOffset.UtcNow.AddSeconds(Json.Number(body, "expires_in_s", "expires_in") ?? 900));
                await SaveAsync();
                Changed?.Invoke();
                return true;
            }
            catch (HttpRequestException)
            {
                return false; // network blip: keep the session, the timer tries again
            }
            finally
            {
                _refreshInFlight = null;
            }
        }
    }

    private async Task<HttpResponseMessage> SendOnce(Func<HttpRequestMessage> makeRequest, CancellationToken ct)
    {
        var req = makeRequest();
        if (AccessToken is not null) req.Headers.Authorization = new AuthenticationHeaderValue("Bearer", AccessToken);
        try { return await http.SendAsync(req, ct); }
        finally { req.Dispose(); }
    }

    private void Apply(string role, long id, string access, string? refresh, DateTimeOffset expiresAt)
    {
        Role = role;
        Id = id;
        AccessToken = access;
        _refreshToken = refresh;
        ExpiresAt = expiresAt;
        ScheduleRefresh();
    }

    /// <summary>Refresh a minute before expiry (at least 5 s from now); retry every 15 s on network errors.</summary>
    private void ScheduleRefresh()
    {
        _timerCts?.Cancel();
        if (_refreshToken is null) return;
        var cts = _timerCts = new CancellationTokenSource();
        var due = ExpiresAt - DateTimeOffset.UtcNow - TimeSpan.FromMinutes(1);
        if (due < TimeSpan.FromSeconds(5)) due = TimeSpan.FromSeconds(5);
        _ = Task.Run(async () =>
        {
            try
            {
                await Task.Delay(due, cts.Token);
                while (!cts.IsCancellationRequested && SignedIn && !await RefreshAsync() && SignedIn)
                    await Task.Delay(TimeSpan.FromSeconds(15), cts.Token);
            }
            catch (OperationCanceledException) { }
        });
    }

    private Task SaveAsync() =>
        storage.SetAsync(StorageKey, JsonSerializer.Serialize(new Saved(Role!, Id, AccessToken!, _refreshToken, ExpiresAt))).AsTask();

    private async Task ClearAsync()
    {
        _timerCts?.Cancel();
        var was = SignedIn;
        Role = null; Id = 0; AccessToken = null; _refreshToken = null;
        await storage.RemoveAsync(StorageKey);
        if (was) Changed?.Invoke();
    }

    public ValueTask DisposeAsync()
    {
        _timerCts?.Cancel();
        return ValueTask.CompletedTask;
    }

    private sealed record Saved(string Role, long Id, string Access, string? Refresh, DateTimeOffset ExpiresAt);
}
