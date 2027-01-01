using System.Net.Http.Headers;
using System.Text.Json;

namespace ConanRconAdmin.Services;

public sealed record UpdateInfo(string Version, string Url);

/// <summary>
/// Looks for a newer release on GitHub (tags "v1.2.3"; each release carries the app and the DLL). That request is the only one the app makes
/// to anything but your servers, and it is off when "Check for updates" is.
/// </summary>
public static class UpdateChecker
{
    public const string Repository = "DefinitelyNotASquid/ConanPublicServerImprovements";

    /// <summary>major.minor.patch (Windows adds a fourth part, the build number, which isn't shown).</summary>
    public static string CurrentVersion => AppInfo.Current.Version is { } v ? $"{v.Major}.{v.Minor}.{Math.Max(0, v.Build)}" : AppInfo.Current.VersionString;

    public static async Task<UpdateInfo?> CheckAsync(CancellationToken ct = default)
    {
        using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(10) };
        http.DefaultRequestHeaders.UserAgent.Add(new ProductInfoHeaderValue("ConanRconAdmin", CurrentVersion));
        http.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("application/vnd.github+json"));
        using var response = await http.GetAsync($"https://api.github.com/repos/{Repository}/releases?per_page=30", ct);
        if (!response.IsSuccessStatusCode)
            return null;
        using var json = JsonDocument.Parse(await response.Content.ReadAsStreamAsync(ct));
        Version? best = null;
        string? url = null;
        foreach (var release in json.RootElement.EnumerateArray())
        {
            if (release.GetProperty("draft").GetBoolean() || release.GetProperty("prerelease").GetBoolean())
                continue;
            var tag = release.GetProperty("tag_name").GetString() ?? "";
            if (!tag.StartsWith('v') || !Version.TryParse(tag[1..], out var version))
                continue;
            if (best is null || version > best)
            {
                best = version;
                url = release.GetProperty("html_url").GetString();
            }
        }
        return best is not null && Version.TryParse(CurrentVersion, out var current) && best > current && url is not null
            ? new UpdateInfo(best.ToString(), url)
            : null;
    }
}

/// <summary>What changed in each version, shown once after an update.</summary>
public static class Changelog
{
    public static readonly (string Version, string[] Notes)[] Entries =
    [
        ("1.1.1",
        [
            "The server DLL now stops a battering ram durability exploit. Update winmm.dll on your server to get it.",
        ]),
        ("1.1.0",
        [
            "First release: saved servers, live player list and actions, character finder, map with players, beds and building heatmap.",
            "Building and land-claim report, abandoned bases, raid log, clans, bans and whitelist, broadcasts with presets, RCON console.",
            "With the ConanPublicServerImprovements DLL: checked kill, teleport, messages, items, feats, recipes, transmog, inventory, quests, journeys and world events.",
            "Also with the DLL: character sheets with attributes, perks and armor, item icons in inventories, each clan's contents and followers, and live renames of characters and clans.",
            "Shop page (with the DLL): put items up for sale, choose coins or account balances, set rewards for kills and time online, and see the latest payments and purchases.",
        ]),
    ];
}
