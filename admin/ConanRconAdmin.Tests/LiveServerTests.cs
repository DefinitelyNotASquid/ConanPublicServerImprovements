using System.Text.RegularExpressions;
using ConanRconAdmin.Core.Admin;
using ConanRconAdmin.Core.Rcon;

namespace ConanRconAdmin.Tests;

/// <summary>
/// Read-only checks against a real server. Set CONAN_RCON_TEST_GAMEINI to the test server's Game.ini (RCON on
/// 127.0.0.1:25575); without it these pass without doing anything. Never point this at a live server.
/// </summary>
public sealed class LiveServerTests
{
    private static ServerAdmin? Admin()
    {
        var ini = Environment.GetEnvironmentVariable("CONAN_RCON_TEST_GAMEINI");
        if (string.IsNullOrEmpty(ini) || !File.Exists(ini))
            return null;
        var password = Regex.Match(File.ReadAllText(ini), @"^RconPassword=(.*)$", RegexOptions.Multiline).Groups[1].Value.Trim();
        var port = Regex.Match(File.ReadAllText(ini), @"^RconPort=(\d+)", RegexOptions.Multiline) is { Success: true } m ? int.Parse(m.Groups[1].Value) : 25575;
        return new ServerAdmin(new RconSession(new RconEndpoint("127.0.0.1", port, password)), new ServerOptions());
    }

    [Fact]
    public async Task Dll_status_players_dashboard_and_reports()
    {
        if (Admin() is not { } admin)
            return;
        var dll = await admin.RefreshDllAsync();
        Assert.NotNull(dll);
        Assert.NotEmpty(dll!.Features);
        var players = await admin.OnlinePlayersAsync();
        Assert.NotNull(players);
        var dashboard = await admin.DashboardAsync();
        Assert.True(dashboard.Characters >= 0);
        var owners = await admin.BuildingOwnersAsync();
        Assert.NotNull(owners);
        Assert.NotNull(await admin.ClansAsync());
        Assert.NotNull(await admin.RaidLogAsync(null, false, 0, 50));
        Assert.NotNull(await admin.HeatmapAsync(false));
        Assert.NotNull(await admin.BansAsync());
        var found = await admin.FindCharactersAsync("a");
        Assert.NotNull(found);
        var (active, cooldown) = await admin.WorldEventsAsync();
        Assert.NotNull(active);
        Assert.NotNull(cooldown);
    }

    [Fact]
    public async Task Finder_matches_name_id_platform_id_and_user_id()
    {
        if (Admin() is not { } admin)
            return;
        // Any character with an account row will do; the test server keeps at least one.
        var row = await admin.RowAsync(["c.id", "c.char_name", "a.platformId", "a.user"],
            "FROM characters c JOIN account a ON CAST(a.id AS TEXT) = c.playerId WHERE a.platformId <> ''");
        if (row is null)
            return;
        var id = long.Parse(row[0]);
        foreach (var query in new[] { row[1], row[0], row[2], row[3] })
            Assert.Contains(await admin.FindCharactersAsync(query), c => c.Id == id);
        // Platform and user IDs match whole, not as part of a longer number.
        Assert.DoesNotContain(await admin.FindCharactersAsync(row[2][..^1]), c => c.Id == id && c.Name != row[2][..^1]);
    }

    [Fact]
    public async Task Long_rows_page_instead_of_being_cut()
    {
        if (Admin() is not { } admin)
            return;
        // 60 rows of 400 hex characters each are far past one reply: they must arrive in pages, whole.
        var rows = await admin.RowsAsync(["hex(zeroblob(100))", "value"],
            "FROM (WITH RECURSIVE n(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM n WHERE value < 60) SELECT value FROM n) ORDER BY value");
        Assert.Equal(60, rows.Count);
        Assert.All(rows, row => Assert.Equal(200, row[0].Length));
        Assert.Equal("60", rows[^1][1]);
    }

    [Fact]
    public async Task A_broken_query_is_an_error_not_an_empty_result()
    {
        if (Admin() is not { } admin)
            return;
        await Assert.ThrowsAsync<ConanRconAdmin.Core.Parsing.SqlException>(() => admin.RowsAsync(["nosuchcolumn"], "FROM characters"));
        Assert.Empty(await admin.RowsAsync(["id"], "FROM characters WHERE 0"));
    }
}
