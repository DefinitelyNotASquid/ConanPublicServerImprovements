using System.Buffers.Binary;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;

namespace ConanRconAdmin.Core.Rcon;

internal sealed record RconPacket(int RequestId, int Type, string Body)
{
    public static byte[] Encode(int requestId, int type, string body)
    {
        var bodyBytes = Encoding.UTF8.GetBytes(body);
        var packet = new byte[bodyBytes.Length + 14];
        BinaryPrimitives.WriteInt32LittleEndian(packet.AsSpan(0, 4), bodyBytes.Length + 10);
        BinaryPrimitives.WriteInt32LittleEndian(packet.AsSpan(4, 4), requestId);
        BinaryPrimitives.WriteInt32LittleEndian(packet.AsSpan(8, 4), type);
        bodyBytes.CopyTo(packet.AsSpan(12));
        return packet;
    }

    public static bool TryDecode(ReadOnlySpan<byte> buffer, out RconPacket? packet, out int consumed)
    {
        packet = null;
        consumed = 0;
        if (buffer.Length < 4)
            return false;
        var length = BinaryPrimitives.ReadInt32LittleEndian(buffer[..4]);
        if (length < 10 || length > 16 * 1024 * 1024)
            throw new InvalidDataException($"Invalid RCON packet length: {length}.");
        if (buffer.Length < length + 4)
            return false;
        var requestId = BinaryPrimitives.ReadInt32LittleEndian(buffer.Slice(4, 4));
        var type = BinaryPrimitives.ReadInt32LittleEndian(buffer.Slice(8, 4));
        var bodyLength = length - 10;
        var body = bodyLength == 0 ? string.Empty : Encoding.UTF8.GetString(buffer.Slice(12, bodyLength));
        packet = new RconPacket(requestId, type, body);
        consumed = length + 4;
        return true;
    }
}

/// <param name="MaxKarma">The server's RconMaxKarma; 60 when Game.ini doesn't set it (see <see cref="RconKarma"/>).</param>
public sealed record RconEndpoint(string Host, int Port, string Password, int TimeoutMs = 15000, int IdleMs = 250,
    int MaxKarma = RconKarma.DefaultMaxKarma);

/// <summary>
/// Source RCON over TCP, with Conan's quirks: "Authenticated." comes back with an unrelated ID, and a command's reply is
/// tagged with the previous request's ID. Commands are serialized; a reply may come in several packets, which are read
/// until the line goes quiet.
/// </summary>
public sealed class RconClient(RconEndpoint endpoint) : IAsyncDisposable
{
    private const int ExecCommand = 2, Auth = 3;
    private readonly SemaphoreSlim _lock = new(1, 1);
    private readonly List<byte> _buffer = [];
    private TcpClient? _client;
    private NetworkStream? _stream;
    private int _requestId;
    private bool _conanReplies;

    public bool IsAuthenticated { get; private set; }

    public async Task ConnectAsync(CancellationToken ct = default)
    {
        if (IsAuthenticated)
            return;
        Close();
        _client = new TcpClient();
        using (var connect = Timeout(ct, endpoint.TimeoutMs))
            await _client.ConnectAsync(endpoint.Host, endpoint.Port, connect.Token);
        _stream = _client.GetStream();
        var authId = await WriteAsync(Auth, endpoint.Password, ct);
        var reply = await ReadMatchingAsync(authId, 2, endpoint.TimeoutMs, ct, authenticating: true)
                    ?? throw new TimeoutException($"RCON login to {endpoint.Host}:{endpoint.Port} timed out.");
        _conanReplies = IsConanAuthentication(reply);
        IsAuthenticated = true;
    }

    public async Task<string> ExecuteAsync(string command, CancellationToken ct = default)
    {
        if (string.IsNullOrWhiteSpace(command))
            throw new ArgumentException("The command is empty.", nameof(command));
        await _lock.WaitAsync(ct);
        try
        {
            if (!IsAuthenticated)
                throw new InvalidOperationException("Not connected.");
            var id = await WriteAsync(ExecCommand, command, ct);
            var replyId = _conanReplies ? id - 1 : id;
            var replyType = _conanReplies ? 2 : 0;
            var first = await ReadMatchingAsync(replyId, replyType, endpoint.TimeoutMs, ct)
                        ?? throw new TimeoutException($"No reply to: {command}");
            var chunks = new StringBuilder(first.Body);
            while (await ReadMatchingAsync(replyId, replyType, endpoint.IdleMs, ct) is { } next)
                chunks.Append(next.Body);
            return chunks.ToString();
        }
        catch
        {
            // Any failure leaves the stream in an unknown place: the next command reconnects.
            Close();
            throw;
        }
        finally
        {
            _lock.Release();
        }
    }

    public void Close()
    {
        IsAuthenticated = false;
        _conanReplies = false;
        _buffer.Clear();
        try { _stream?.Dispose(); } catch { /* closing */ }
        try { _client?.Dispose(); } catch { /* closing */ }
        _stream = null;
        _client = null;
    }

    public ValueTask DisposeAsync()
    {
        Close();
        _lock.Dispose();
        return ValueTask.CompletedTask;
    }

    private async Task<int> WriteAsync(int type, string body, CancellationToken ct)
    {
        var stream = _stream ?? throw new InvalidOperationException("Not connected.");
        var id = Interlocked.Increment(ref _requestId);
        await stream.WriteAsync(RconPacket.Encode(id, type, body), ct);
        await stream.FlushAsync(ct);
        return id;
    }

    private static bool IsConanAuthentication(RconPacket packet) =>
        packet.Type == 2 && packet.Body.Trim().Equals("Authenticated.", StringComparison.Ordinal);

    private async Task<RconPacket?> ReadMatchingAsync(int id, int type, int timeoutMs, CancellationToken ct, bool authenticating = false)
    {
        using var timeout = Timeout(ct, timeoutMs);
        try
        {
            while (true)
            {
                var packet = await ReadPacketAsync(timeout.Token);
                if (packet.RequestId == -1)
                    throw new UnauthorizedAccessException("The RCON password was refused.");
                if (authenticating && IsConanAuthentication(packet))
                    return packet;
                if (packet.RequestId == id && packet.Type == type)
                    return packet;
            }
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            return null;
        }
    }

    private async Task<RconPacket> ReadPacketAsync(CancellationToken ct)
    {
        var stream = _stream ?? throw new InvalidOperationException("Not connected.");
        var chunk = new byte[8192];
        while (true)
        {
            if (RconPacket.TryDecode(CollectionsMarshal.AsSpan(_buffer), out var packet, out var consumed))
            {
                _buffer.RemoveRange(0, consumed);
                return packet!;
            }
            var read = await stream.ReadAsync(chunk, ct);
            if (read == 0)
                throw new IOException("The server closed the RCON connection.");
            _buffer.AddRange(chunk.AsSpan(0, read).ToArray());
        }
    }

    private static CancellationTokenSource Timeout(CancellationToken ct, int ms)
    {
        var source = CancellationTokenSource.CreateLinkedTokenSource(ct);
        source.CancelAfter(TimeSpan.FromMilliseconds(Math.Max(1, ms)));
        return source;
    }
}

/// <summary>
/// A server's connection: reconnects on demand and retries a command once after a dropped connection. Every connection
/// and command first waits for the server's karma budget (<see cref="RconKarma"/>), so the app never gets cut off.
/// </summary>
public sealed class RconSession(RconEndpoint endpoint) : IAsyncDisposable
{
    /// <summary>What Conan sends before it closes a connection that went over its karma limit.</summary>
    public const string KarmaReply = "Too many commands, try again later.";

    private readonly RconClient _client = new(endpoint);
    private readonly SemaphoreSlim _connect = new(1, 1);

    public RconEndpoint Endpoint => endpoint;
    public RconKarma Karma { get; } = RconKarma.For(endpoint.Host, endpoint.Port, endpoint.MaxKarma);

    /// <summary>Every command and its reply, newest last, for the console page.</summary>
    public event Action<string, string?, Exception?>? CommandCompleted;

    public async Task<string> ExecuteAsync(string command, CancellationToken ct = default)
    {
        for (var attempt = 0; ; attempt++)
        {
            try
            {
                await EnsureConnectedAsync(ct);
                await Karma.SpendAsync(RconKarma.CommandCost, ct);
                var reply = await _client.ExecuteAsync(command, ct);
                if (reply.Contains(KarmaReply, StringComparison.Ordinal))
                {
                    // Over the limit (another tool on this address, most likely): the server closes the connection.
                    _client.Close();
                    Karma.Dropped(karmaReply: true);
                    throw new IOException($"The server's RCON karma limit was reached ({KarmaReply}); waiting for it to drain.");
                }
                CommandCompleted?.Invoke(command, reply, null);
                return reply;
            }
            catch (Exception ex) when (attempt == 0 && ex is IOException or SocketException or InvalidOperationException)
            {
                // A dropped connection: reconnect (after the karma has drained, if that was the cause) and try once more.
                Karma.Dropped(karmaReply: false);
            }
            catch (Exception ex)
            {
                CommandCompleted?.Invoke(command, null, ex);
                throw;
            }
        }
    }

    public async Task TestAsync(CancellationToken ct = default)
    {
        _client.Close();
        await EnsureConnectedAsync(ct);
    }

    private async Task EnsureConnectedAsync(CancellationToken ct)
    {
        if (_client.IsAuthenticated)
            return;
        await _connect.WaitAsync(ct);
        try
        {
            if (_client.IsAuthenticated)
                return;
            await Karma.SpendAsync(RconKarma.ConnectCost, ct);
            await _client.ConnectAsync(ct);
        }
        finally { _connect.Release(); }
    }

    public async ValueTask DisposeAsync()
    {
        await _client.DisposeAsync();
        _connect.Dispose();
    }
}
