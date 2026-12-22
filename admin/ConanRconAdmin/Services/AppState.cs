using ConanRconAdmin.Core.Admin;
using ConanRconAdmin.Core.Rcon;

namespace ConanRconAdmin.Services;

public sealed record LogEntry(DateTimeOffset At, string Title, string Message, bool Ok, string? Raw = null);

public sealed record ConsoleLine(DateTimeOffset At, string Command, string? Reply, string? Error);

/// <summary>
/// The server being managed and what is known about it: the connection, whether the DLL is there, and the players
/// online (refreshed on a timer while the app is open). Pages read from here and call <see cref="Admin"/>.
/// </summary>
public sealed class AppState(ServerStore store) : IAsyncDisposable
{
    private RconSession? _session;
    private CancellationTokenSource? _loop, _holdLoop;
    private readonly Dictionary<long, (string Name, WorldPoint At)> _held = [];

    public ServerStore Store => store;
    public ServerProfile? Server { get; private set; }
    public ServerAdmin? Admin { get; private set; }
    public IReadOnlyList<OnlinePlayer> Players { get; private set; } = [];
    public DateTimeOffset? PlayersAt { get; private set; }
    public bool Connected { get; private set; }
    public bool Connecting { get; private set; }
    public string? Error { get; private set; }
    /// <summary>When set, commands are waiting for the server's RCON karma to drain (see RconKarma), until then.</summary>
    public DateTimeOffset? PacedUntil { get; private set; }
    public List<LogEntry> Log { get; } = [];
    public List<ConsoleLine> Traffic { get; } = [];

    public event Action? Changed;

    public async Task SelectAsync(ServerProfile? server)
    {
        _loop?.Cancel();
        _holdLoop?.Cancel();
        lock (_held)
            _held.Clear();
        if (_session is not null)
        {
            _session.Karma.Waiting -= OnPaced;
            await _session.DisposeAsync();
        }
        _session = null;
        Admin = null;
        Players = [];
        PlayersAt = null;
        Connected = false;
        Error = null;
        Server = server;
        if (server is not null)
        {
            store.Settings.LastServer = server.Id;
            store.SaveSettings();
            _session = new RconSession(new RconEndpoint(server.Host, server.Port, ServerStore.Unprotect(server.ProtectedPassword), MaxKarma: server.MaxKarma));
            _session.CommandCompleted += OnTraffic;
            _session.Karma.Waiting += OnPaced;
            Admin = new ServerAdmin(_session, new ServerOptions
            {
                AdminCharacter = server.AdminCharacter,
                FreezeCommand = server.FreezeCommand,
                UnfreezeCommand = server.UnfreezeCommand,
            });
            Notify();
            await ConnectAsync();
            _loop = new CancellationTokenSource();
            _ = RefreshLoopAsync(_loop.Token);
        }
        Notify();
    }

    public async Task ConnectAsync()
    {
        if (Admin is null)
            return;
        Connecting = true;
        Notify();
        try
        {
            await Admin.Rcon.TestAsync();
            Connected = true;
            Error = null;
            await Admin.RefreshDllAsync();
            await RefreshPlayersAsync();
        }
        catch (Exception ex)
        {
            Connected = false;
            Error = ex.Message;
        }
        finally
        {
            Connecting = false;
            Notify();
        }
    }

    public async Task RefreshPlayersAsync()
    {
        if (Admin is null)
            return;
        try
        {
            Players = await Admin.OnlinePlayersAsync();
            PlayersAt = DateTimeOffset.Now;
            Connected = true;
            Error = null;
        }
        catch (Exception ex)
        {
            Connected = false;
            Error = ex.Message;
        }
        Notify();
    }

    private async Task RefreshLoopAsync(CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested)
            {
                await Task.Delay(TimeSpan.FromSeconds(Math.Max(10, store.Settings.PlayerRefreshSeconds)), ct);
                await RefreshPlayersAsync();
            }
        }
        catch (OperationCanceledException) { }
    }

    /// <summary>Runs an action, records its outcome in the activity log and returns it.</summary>
    public async Task<ActionResult> RunAsync(string title, Func<ServerAdmin, Task<ActionResult>> action)
    {
        ActionResult result;
        if (Admin is null)
            result = ActionResult.Failed("Choose a server first.");
        else
            try { result = await action(Admin); }
            catch (Exception ex) { result = ActionResult.Failed(ex.Message); }
        Log.Add(new LogEntry(DateTimeOffset.Now, title, result.Message, result.Ok, result.Raw));
        if (Log.Count > 500)
            Log.RemoveRange(0, Log.Count - 500);
        Notify();
        return result;
    }

    // ---------- freeze ----------

    public bool IsHeld(long characterId)
    {
        lock (_held)
            return _held.ContainsKey(characterId);
    }

    /// <summary>
    /// Freezes with the DLL's native freeze (the game's own DisableMovement) when it has one. Otherwise with the
    /// server's configured console command when there is one. Otherwise, with an older DLL, the app holds
    /// the player: it reads live positions every second and teleports them back if they've moved more than a couple
    /// of metres. The hold lasts while the app is open on this server.
    /// </summary>
    public async Task<ActionResult> FreezeAsync(OnlinePlayer player, bool freeze)
    {
        if (Admin is null)
            return ActionResult.Failed("Choose a server first.");
        // A player held by an older DLL is released from the hold; everyone else goes to the native freeze first.
        var held = player.CharacterId is { } heldId && IsHeld(heldId);
        if (!held)
        {
            var nativeUsed = false;
            var result = await RunAsync($"{(freeze ? "Freeze" : "Unfreeze")} · {player.CharName}", async admin =>
            {
                var native = await admin.NativeFreezeAsync(player, freeze);
                nativeUsed = native is not null;
                return native ?? ActionResult.Done("The DLL has no native freeze; trying the next way.");
            });
            if (nativeUsed)
                return result;
        }
        if (!string.IsNullOrWhiteSpace(freeze ? Server?.FreezeCommand : Server?.UnfreezeCommand))
            return await RunAsync($"{(freeze ? "Freeze" : "Unfreeze")} · {player.CharName}", admin => admin.FreezeAsync(player, freeze));
        return await RunAsync($"{(freeze ? "Hold" : "Release")} · {player.CharName}", async admin =>
        {
            if (!admin.HasDll || !admin.DllGroup("PlayerHelp"))
                return ActionResult.Failed("Freezing needs either a freeze console command in this server's settings, or the DLL with PlayerHelp on.");
            if (player.CharacterId is not { } id)
                return ActionResult.Failed($"{player.CharName}'s character isn't known yet.");
            if (!freeze)
            {
                lock (_held)
                    return _held.Remove(id) ? ActionResult.Done($"Released {player.CharName}.") : ActionResult.Failed($"{player.CharName} wasn't held.");
            }
            var positions = await admin.LivePositionsAsync();
            if (!positions.TryGetValue(id, out var at))
                return ActionResult.Failed($"{player.CharName}'s live position isn't available.");
            lock (_held)
                _held[id] = (player.CharName, at);
            if (_holdLoop is null || _holdLoop.IsCancellationRequested)
            {
                _holdLoop = new CancellationTokenSource();
                _ = HoldLoopAsync(_holdLoop.Token);
            }
            return ActionResult.Done($"Holding {player.CharName} at {at}. They are pulled back if they move; release them from here.");
        });
    }

    private async Task HoldLoopAsync(CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested)
            {
                await Task.Delay(1000, ct);
                List<KeyValuePair<long, (string Name, WorldPoint At)>> held;
                lock (_held)
                    held = _held.ToList();
                if (held.Count == 0 || Admin is not { } admin)
                    break;
                Dictionary<long, WorldPoint> now;
                try { now = await admin.LivePositionsAsync(ct); }
                catch (Exception) when (!ct.IsCancellationRequested) { continue; }
                foreach (var (id, (name, at)) in held)
                {
                    if (!now.TryGetValue(id, out var position))
                    {
                        lock (_held)
                            _held.Remove(id);
                        Log.Add(new LogEntry(DateTimeOffset.Now, $"Release · {name}", $"{name} left the server, so the hold ended.", true));
                        Notify();
                        continue;
                    }
                    var dx = position.X - at.X;
                    var dy = position.Y - at.Y;
                    var dz = position.Z - at.Z;
                    if (dx * dx + dy * dy + dz * dz > 200 * 200)
                        try { await admin.TeleportCharacterAsync(id, at, ct); }
                        catch (Exception) when (!ct.IsCancellationRequested) { }
                }
            }
        }
        catch (OperationCanceledException) { }
    }

    private void OnPaced(double seconds)
    {
        if (seconds < 1)
            return;
        PacedUntil = DateTimeOffset.Now.AddSeconds(seconds);
        Notify();
    }

    private void OnTraffic(string command, string? reply, Exception? error)
    {
        if (PacedUntil is { } until && until <= DateTimeOffset.Now)
        {
            PacedUntil = null;
            Notify();
        }
        lock (Traffic)
        {
            Traffic.Add(new ConsoleLine(DateTimeOffset.Now, command, reply, error?.Message));
            if (Traffic.Count > 400)
                Traffic.RemoveRange(0, Traffic.Count - 400);
        }
    }

    public void Notify() => Changed?.Invoke();

    public async ValueTask DisposeAsync()
    {
        _loop?.Cancel();
        _holdLoop?.Cancel();
        if (_session is not null)
            await _session.DisposeAsync();
    }
}
