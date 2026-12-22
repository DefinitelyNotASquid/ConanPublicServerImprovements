using System.Globalization;
using System.Security.Cryptography;
using System.Text;

namespace ConanRconAdmin.Core.Rcon;

/// <summary>
/// Keeps the app under Conan's RCON karma limit. The server keeps one karma total per client IP address (read from
/// the game's RCON code and checked on a server): each connection adds 5, each command adds 1, and it drains by 1 a
/// second. Once a command takes it to <c>RconMaxKarma</c>, every command gets "Too many commands, try again later."
/// until it drains; connecting while over the limit adds 300 more (about five minutes locked out). Hosting panels often
/// remove RconMaxKarma from Game.ini, which leaves the default of 60. The server answers about two commands a second
/// per connection, so one busy client goes over in about a minute, and several connections in seconds.
/// <para>
/// The broker mirrors that count for each server and makes every connection and command wait its turn, so the app
/// never reaches the limit. With <see cref="StateDirectory"/> set, the count lives in a small file per server, shared by
/// every copy of the app and its tests, and kept across restarts: a copy started just after a busy one knows the
/// server's count is still high. Other RCON tools on the same IP address add to the server's count without the app
/// knowing, which is what <see cref="Reserve"/> is for.
/// </para>
/// </summary>
public sealed class RconKarma
{
    public const int DefaultMaxKarma = 60;
    public const double CommandCost = 1, ConnectCost = 5;
    /// <summary>Karma kept free: for timing differences and for other tools on the same address.</summary>
    public const double Reserve = 10;

    private static readonly Dictionary<string, RconKarma> Brokers = new(StringComparer.OrdinalIgnoreCase);
    private readonly SemaphoreSlim _turn = new(1, 1);
    private readonly string _key;
    private double _karma; // the in-memory count, when there's no state file or it can't be read
    private DateTimeOffset _at = DateTimeOffset.UtcNow;

    private RconKarma(string key, int maxKarma)
    {
        _key = key;
        MaxKarma = maxKarma;
    }

    /// <summary>
    /// Where the shared counts are kept (one small file per server, the count and when it was taken), under the
    /// user's local app data so every copy of the app and its tests share them. Null keeps them in memory only.
    /// </summary>
    public static string? StateDirectory { get; set; } = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "ConanPublicServerImprovements", "rcon-karma");

    public int MaxKarma { get; private set; }

    /// <summary>The most the app lets the count reach.</summary>
    public double Budget => Math.Max(ConnectCost + CommandCost, MaxKarma - Reserve);

    /// <summary>The estimated karma now.</summary>
    public double Current => Update(_ => null);

    /// <summary>Fired with the wait in seconds when a command has to wait for karma to drain.</summary>
    public event Action<double>? Waiting;

    /// <summary>The broker for one server address, shared by every connection the app makes to it.</summary>
    public static RconKarma For(string host, int port, int maxKarma = DefaultMaxKarma)
    {
        maxKarma = maxKarma is >= 20 and <= 100_000 ? maxKarma : DefaultMaxKarma;
        lock (Brokers)
        {
            var key = $"{host.Trim().ToLowerInvariant()}:{port}";
            if (!Brokers.TryGetValue(key, out var broker))
                Brokers[key] = broker = new RconKarma(key, maxKarma);
            broker.MaxKarma = maxKarma; // the server's settings were changed: the latest wins
            return broker;
        }
    }

    /// <summary>Waits until <paramref name="cost"/> fits under the budget, then counts it.</summary>
    public async Task SpendAsync(double cost, CancellationToken ct)
    {
        await _turn.WaitAsync(ct); // one at a time in this copy, so waits come out in order
        try
        {
            while (true)
            {
                double wait = 0;
                Update(now =>
                {
                    if (now + cost <= Budget)
                        return now + cost;
                    wait = now + cost - Budget;
                    return null;
                });
                if (wait <= 0)
                    return;
                Waiting?.Invoke(wait);
                await Task.Delay(TimeSpan.FromSeconds(Math.Max(0.05, wait)), ct);
            }
        }
        finally
        {
            _turn.Release();
        }
    }

    /// <summary>
    /// The server refused or closed the connection. If that was the karma limit (its reply said so, or the count was
    /// near the limit and another tool may have pushed it over), count the address as full, so the next connection
    /// waits until the server's count has drained instead of earning the 300 penalty.
    /// </summary>
    public void Dropped(bool karmaReply) =>
        Update(now => karmaReply || now >= MaxKarma - 2 * Reserve ? Math.Max(now, MaxKarma) : null);

    /// <summary>
    /// Reads the drained count, lets <paramref name="change"/> return a new one (or null to keep it), and stores it.
    /// With a state file, the read and write happen under an exclusive lock on the file, so copies of the app take
    /// turns.
    /// </summary>
    private double Update(Func<double, double?> change)
    {
        lock (this)
        {
            if (StateDirectory is { } directory && TryUpdateFile(directory, change, out var stored))
                return stored;
            var drained = Drain(_karma, _at);
            _at = DateTimeOffset.UtcNow;
            _karma = change(drained) ?? drained;
            return _karma;
        }
    }

    private bool TryUpdateFile(string directory, Func<double, double?> change, out double stored)
    {
        stored = 0;
        var path = StatePath(directory);
        for (var attempt = 0; attempt < 50; attempt++)
        {
            try
            {
                Directory.CreateDirectory(directory);
                using var file = new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
                var text = new StreamReader(file, Encoding.UTF8, leaveOpen: true).ReadToEnd().Split(' ');
                double karma = 0;
                var at = DateTimeOffset.UtcNow;
                if (text.Length == 2 && double.TryParse(text[0], NumberStyles.Float, CultureInfo.InvariantCulture, out var k)
                    && long.TryParse(text[1], out var ms))
                {
                    karma = k;
                    at = DateTimeOffset.FromUnixTimeMilliseconds(ms);
                }
                // Our own in-memory count is a floor: if the file was lost, we still know what we spent.
                var drained = Math.Max(Drain(karma, at), Drain(_karma, _at));
                var now = DateTimeOffset.UtcNow;
                stored = change(drained) ?? drained;
                _karma = stored;
                _at = now;
                file.SetLength(0);
                var bytes = Encoding.UTF8.GetBytes($"{stored.ToString("R", CultureInfo.InvariantCulture)} {now.ToUnixTimeMilliseconds()}");
                file.Write(bytes);
                return true;
            }
            catch (IOException)
            {
                Thread.Sleep(10); // another copy holds the lock
            }
            catch (UnauthorizedAccessException)
            {
                return false;
            }
        }
        return false;
    }

    private string StatePath(string directory) =>
        Path.Combine(directory, $"rcon-karma-{Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(_key)))[..16]}.txt");

    /// <summary>Drops this server's count and its file (for tests, or a server that was removed).</summary>
    public void Forget()
    {
        lock (Brokers)
            Brokers.Remove(_key);
        lock (this)
        {
            _karma = 0;
            if (StateDirectory is { } directory)
                try { File.Delete(StatePath(directory)); } catch (IOException) { } catch (UnauthorizedAccessException) { }
        }
    }

    private static double Drain(double karma, DateTimeOffset at) =>
        Math.Max(0, karma - Math.Max(0, (DateTimeOffset.UtcNow - at).TotalSeconds));
}
