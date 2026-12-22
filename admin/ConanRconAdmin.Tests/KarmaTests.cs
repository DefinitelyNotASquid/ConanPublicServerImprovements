using System.Diagnostics;
using System.Text.RegularExpressions;
using ConanRconAdmin.Core.Rcon;

namespace ConanRconAdmin.Tests;

public sealed class KarmaTests
{
    [Fact]
    public async Task Spends_up_to_the_budget_at_once_then_paces_at_the_drain_rate()
    {
        var karma = RconKarma.For($"karma-test-{Guid.NewGuid():N}", 1, maxKarma: 30); // budget 20
        Assert.Equal(20, karma.Budget);
        var clock = Stopwatch.StartNew();
        for (var i = 0; i < 20; i++)
            await karma.SpendAsync(RconKarma.CommandCost, CancellationToken.None);
        Assert.True(clock.Elapsed < TimeSpan.FromMilliseconds(500), $"the first 20 took {clock.Elapsed}");
        for (var i = 0; i < 2; i++)
            await karma.SpendAsync(RconKarma.CommandCost, CancellationToken.None);
        // Two more over the budget wait for two seconds of drain.
        Assert.True(clock.Elapsed >= TimeSpan.FromSeconds(1.8), $"only waited {clock.Elapsed}");
        Assert.True(karma.Current <= karma.Budget);
        karma.Forget();
    }

    [Fact]
    public async Task A_karma_drop_waits_for_the_server_count_to_drain()
    {
        var karma = RconKarma.For($"karma-test-{Guid.NewGuid():N}", 1, maxKarma: 25); // budget 15
        karma.Dropped(karmaReply: true); // the server is at 25 or more
        var clock = Stopwatch.StartNew();
        await karma.SpendAsync(RconKarma.ConnectCost, CancellationToken.None);
        // 25 + 5 must drain to the budget of 15: 15 seconds.
        Assert.True(clock.Elapsed >= TimeSpan.FromSeconds(14), $"reconnected after {clock.Elapsed}");
        karma.Forget();
    }

    /// <summary>
    /// Sends more commands than the server's limit allows in a burst. Without the broker the server answers
    /// "Too many commands" and closes the connection at 60. Needs CONAN_RCON_TEST_GAMEINI (the test server only).
    /// </summary>
    [Fact]
    public async Task Live_burst_over_the_limit_is_paced_and_never_cut_off()
    {
        var ini = Environment.GetEnvironmentVariable("CONAN_RCON_TEST_GAMEINI");
        if (string.IsNullOrEmpty(ini) || !File.Exists(ini))
            return;
        var text = File.ReadAllText(ini);
        var password = Regex.Match(text, @"^RconPassword=(.*)$", RegexOptions.Multiline).Groups[1].Value.Trim();
        var port = Regex.Match(text, @"^RconPort=(\d+)", RegexOptions.Multiline) is { Success: true } m ? int.Parse(m.Groups[1].Value) : 25575;
        // The session retries once after a cut-off, which would hide one: the server's log is the judge.
        var log = Path.Combine(Path.GetDirectoryName(ini)!, "..", "..", "Logs", "ConanSandbox.log");
        int Trips() => File.Exists(log) ? Regex.Matches(ReadShared(log), "triggered karma system").Count : 0;
        var before = Trips();
        await using var session = new RconSession(new RconEndpoint("127.0.0.1", port, password));
        var errors = 0;
        session.CommandCompleted += (_, _, error) => errors += error is null ? 0 : 1;
        for (var i = 0; i < 75; i++)
            Assert.DoesNotContain(RconSession.KarmaReply, await session.ExecuteAsync("listplayers"));
        Assert.Equal(0, errors);
        Assert.True(session.Karma.Current <= session.Karma.Budget);
        await Task.Delay(1000); // the log is written a moment later
        Assert.Equal(before, Trips());
    }

    private static string ReadShared(string path)
    {
        using var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        using var reader = new StreamReader(stream);
        return reader.ReadToEnd();
    }
}
