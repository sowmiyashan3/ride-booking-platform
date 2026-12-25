using System.Net.WebSockets;
using System.Text;

namespace UberLite.Blazor.Services;

/// <summary>
/// A WebSocket that stays connected: reconnects with backoff (the server refuses drivers while it
/// recovers from a crash, and closes sockets whose token was revoked or expired), and builds a
/// fresh URL each time, so a refreshed token is picked up automatically.
/// ClientWebSocket runs on the browser's own WebSocket in Blazor WebAssembly.
/// </summary>
public sealed class SocketConnection : IAsyncDisposable
{
    private readonly Func<Uri> _makeUri;
    private readonly SemaphoreSlim _sendLock = new(1, 1); // ClientWebSocket allows one send at a time
    private CancellationTokenSource? _runCts;
    private ClientWebSocket? _ws;
    private Uri? _redirect;
    private string? _closeReason; // set when WE close, so the loop knows to reconnect at once

    public SocketConnection(Func<Uri> makeUri) => _makeUri = makeUri;

    public bool IsOpen => _ws?.State == WebSocketState.Open;

    public event Func<Task>? Opened;
    public event Func<string, Task>? TextReceived;
    public event Func<string?, Task>? Closed;

    public bool Running => _runCts is { IsCancellationRequested: false };

    public void Start()
    {
        if (Running) return;
        var cts = _runCts = new CancellationTokenSource();
        _ = RunAsync(cts.Token);
    }

    public async Task StopAsync()
    {
        _runCts?.Cancel();
        _runCts = null;
        await CloseCurrent("client stopping");
    }

    /// <summary>Drops the current connection; the loop reconnects at once (e.g. with a new token).</summary>
    public Task ReconnectAsync() => CloseCurrent("reconnecting");

    /// <summary>For a cluster handoff: reconnect to another node.</summary>
    public Task RedirectAsync(Uri node)
    {
        _redirect = node;
        return CloseCurrent("handoff");
    }

    public Uri? CurrentNode => _redirect;

    public async Task<bool> SendTextAsync(string text) =>
        await Send(Encoding.UTF8.GetBytes(text), WebSocketMessageType.Text);

    public async Task<bool> SendBinaryAsync(byte[] data) =>
        await Send(data, WebSocketMessageType.Binary);

    private async Task<bool> Send(byte[] data, WebSocketMessageType type)
    {
        var ws = _ws;
        if (ws is null || ws.State != WebSocketState.Open) return false;
        await _sendLock.WaitAsync();
        try
        {
            await ws.SendAsync(data, type, endOfMessage: true, CancellationToken.None);
            return true;
        }
        catch (Exception e) when (e is WebSocketException or ObjectDisposedException or InvalidOperationException)
        {
            return false;
        }
        finally
        {
            _sendLock.Release();
        }
    }

    private async Task RunAsync(CancellationToken ct)
    {
        var backoff = TimeSpan.FromSeconds(1);
        while (!ct.IsCancellationRequested)
        {
            string? reason = null;
            var ws = new ClientWebSocket();
            _ws = ws;
            try
            {
                var uri = _makeUri();
                if (_redirect is not null) uri = new UriBuilder(uri) { Scheme = uri.Scheme, Host = _redirect.Host, Port = _redirect.Port }.Uri;
                await ws.ConnectAsync(uri, ct);
                backoff = TimeSpan.FromSeconds(1);
                if (Opened is { } opened) await opened();
                reason = await ReceiveLoop(ws, ct);
            }
            catch (OperationCanceledException) when (ct.IsCancellationRequested) { break; }
            catch (Exception e) when (e is WebSocketException or InvalidOperationException)
            {
                reason = "could not connect";
            }
            finally
            {
                if (ReferenceEquals(_ws, ws)) _ws = null;
                ws.Dispose();
            }

            if (ct.IsCancellationRequested) break;
            if (_closeReason is not null) { reason = _closeReason; _closeReason = null; }
            if (Closed is { } closed) await closed(reason);
            try { await Task.Delay(reason is "reconnecting" or "handoff" ? TimeSpan.Zero : backoff, ct); }
            catch (OperationCanceledException) { break; }
            backoff = TimeSpan.FromSeconds(Math.Min(backoff.TotalSeconds * 2, 8));
        }
    }

    private async Task<string?> ReceiveLoop(ClientWebSocket ws, CancellationToken ct)
    {
        var buffer = new byte[16 * 1024];
        var message = new MemoryStream();
        while (ws.State == WebSocketState.Open && !ct.IsCancellationRequested)
        {
            WebSocketReceiveResult r;
            try { r = await ws.ReceiveAsync(buffer, ct); }
            catch (WebSocketException) { return "connection lost"; }

            if (r.MessageType == WebSocketMessageType.Close)
                return ws.CloseStatusDescription is { Length: > 0 } d ? d : "closed by server";

            message.Write(buffer, 0, r.Count);
            if (!r.EndOfMessage) continue;

            if (r.MessageType == WebSocketMessageType.Text && TextReceived is { } handler)
            {
                var text = Encoding.UTF8.GetString(message.GetBuffer(), 0, (int)message.Length);
                try { await handler(text); }
                catch (Exception e) { Console.Error.WriteLine($"[ws] handler failed: {e}"); }
            }
            message.SetLength(0);
        }
        return ws.CloseStatusDescription;
    }

    private async Task CloseCurrent(string why)
    {
        var ws = _ws;
        if (ws is null) return;
        _closeReason = why;
        try
        {
            if (ws.State == WebSocketState.Open)
                await ws.CloseOutputAsync(WebSocketCloseStatus.NormalClosure, why, CancellationToken.None);
            else
                ws.Abort();
        }
        catch (Exception e) when (e is WebSocketException or ObjectDisposedException or InvalidOperationException)
        {
            ws.Abort();
        }
    }

    public async ValueTask DisposeAsync()
    {
        await StopAsync();
        _sendLock.Dispose();
    }
}
