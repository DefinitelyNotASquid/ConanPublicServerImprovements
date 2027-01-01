using System.Globalization;
using System.Text;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using ConanRconAdmin.Core.Parsing;
using ConanRconAdmin.Core.Rcon;

namespace ConanRconAdmin.Core.Admin;

public sealed class ServerOptions
{
    /// <summary>Your own character's name on this server, for "teleport me to them" and "summon them to me".</summary>
    public string AdminCharacter { get; set; } = "";
    /// <summary>Console commands sent through <c>con</c> for freeze and unfreeze; servers differ, so they are yours to set.</summary>
    public string FreezeCommand { get; set; } = "";
    public string UnfreezeCommand { get; set; } = "";
}

/// <summary>
/// Everything the app does to one server, over RCON only. With the ConanPublicServerImprovements DLL present, player
/// actions go through its checked <c>cpsi</c> commands; without it they fall back to Conan's own <c>con</c> console
/// commands, whose "Successfully executed" says nothing about what happened. Database views use <c>sql</c> on the
/// live game.db, which reflects the server's last save.
/// </summary>
public sealed partial class ServerAdmin(RconSession rcon, ServerOptions options)
{
    /// <summary>The longest <c>sql</c> reply seen whole; Conan cuts replies at about 10 KB.</summary>
    private const int SafeReplyBytes = 9_000;

    public Cpsi Cpsi { get; } = new(rcon);
    public RconSession Rcon => rcon;
    public ServerOptions Options => options;
    public DllStatus? Dll { get; private set; }
    public bool HasDll => Dll is not null;

    public async Task<DllStatus?> RefreshDllAsync(CancellationToken ct = default)
    {
        try { Dll = await Cpsi.StatusAsync(ct); }
        catch (System.Text.Json.JsonException) { Dll = null; }
        return Dll;
    }

    public bool DllGroup(string name) => Dll?.Group(name) == true;

    /// <summary>Live character and clan edits through the DLL (its [RconCommands] Edits group).</summary>
    public bool LiveEdits => DllGroup("Edits");

    /// <summary>
    /// Runs a DLL command when its group is on. Null when it can't: no DLL, the group is off, or a DLL older than the
    /// command. The caller then falls back to the database or the game's console.
    /// </summary>
    private async Task<ActionResult?> NativeAsync(string group, string command, CancellationToken ct)
    {
        if (!DllGroup(group))
            return null;
        var reply = await Cpsi.JsonAsync(command, ct);
        if (reply is null || reply.Off || reply.Text.StartsWith("Unknown cpsi command", StringComparison.Ordinal))
            return null;
        return new ActionResult(reply.Ok, reply.Text);
    }

    public Task<string> RawAsync(string command, CancellationToken ct = default) => rcon.ExecuteAsync(command, ct);

    // ---------- SQL ----------

    /// <summary>
    /// Runs a query that returns rows of text fields. Each row comes back as one hex() column (the fields joined by
    /// char(31)), so names with '|', quotes or non-ASCII survive RCON. Pages with LIMIT/OFFSET while pages come back
    /// full, shrinking the page when a reply nears the size limit.
    /// </summary>
    public async Task<List<string[]>> RowsAsync(string[] fields, string fromWhereOrder, int pageSize = 120, int max = 100_000,
        CancellationToken ct = default, int startOffset = 0)
    {
        var joined = string.Join("||char(31)||", fields.Select(field => $"IFNULL({field},'')"));
        var rows = new List<string[]>();
        var offset = startOffset;
        while (rows.Count < max)
        {
            var take = Math.Min(pageSize, max - rows.Count);
            // Conan answers a failed query exactly as an empty one ("Successfully executed"), so every query ends with
            // a marker row: no marker, no answer.
            var raw = await rcon.ExecuteAsync(
                $"sql SELECT r FROM (SELECT hex({joined}) AS r {fromWhereOrder} LIMIT {take} OFFSET {offset}) UNION ALL SELECT 'END'", ct);
            if (raw.Length > SafeReplyBytes && take > 5)
            {
                pageSize = Math.Max(5, take / 2);
                continue;
            }
            var table = SqlTable.Parse(raw);
            if (table.Rows.Count == 0 || table.Rows[^1][0] != "END")
                throw new SqlException("The server didn't run the query (a game update may have changed the database): " +
                                       raw.Trim()[..Math.Min(200, raw.Trim().Length)]);
            var data = table.Rows.Take(table.Rows.Count - 1).ToList();
            foreach (var row in data)
                rows.Add(Hex.Text(row[0]).Split('\u001f'));
            if (data.Count < take)
                break;
            offset += take;
        }
        return rows;
    }

    public async Task<string[]?> RowAsync(string[] fields, string fromWhere, CancellationToken ct = default) =>
        (await RowsAsync(fields, fromWhere, 1, 1, ct)).FirstOrDefault();

    /// <summary>Runs a write. Conan replies "Successfully executed" whatever happened, so callers read the result back.</summary>
    public async Task<string> ExecuteSqlAsync(string statement, CancellationToken ct = default)
    {
        var raw = await rcon.ExecuteAsync("sql " + statement, ct);
        if (!raw.Contains("Successfully executed", StringComparison.OrdinalIgnoreCase) && !raw.TrimEnd().EndsWith('|'))
            throw new SqlException(raw.Trim());
        return raw;
    }

    /// <summary>A text value as a SQL literal: hex, so no quoting or encoding problem can reach the query.</summary>
    public static string Text(string value) => $"CAST(X'{Convert.ToHexString(Encoding.UTF8.GetBytes(value))}' AS TEXT)";

    private static string Id(long value) => value.ToString(CultureInfo.InvariantCulture);

    // ---------- players ----------

    public async Task<IReadOnlyList<OnlinePlayer>> OnlinePlayersAsync(CancellationToken ct = default)
    {
        var listed = ListPlayersParser.Parse(await rcon.ExecuteAsync("listplayers", ct));
        Dictionary<string, JsonObject> live = new(StringComparer.Ordinal);
        if (HasDll && (await Cpsi.JsonAsync("players", ct))?.Data?["players"] is JsonArray rows)
            foreach (var row in rows.OfType<JsonObject>())
                live[row["platformName"]?.GetValue<string>()?.Trim() ?? ""] = row;

        // The database knows the character and clan behind each account (and the last saved position).
        var users = listed.Select(player => player.UserId).Where(id => SafeToken().IsMatch(id)).Distinct().ToList();
        var saved = new Dictionary<string, string[]>(StringComparer.Ordinal);
        if (users.Count > 0)
            foreach (var row in await RowsAsync(
                         ["a.user", "c.id", "c.char_name", "c.level", "c.guild", "g.name", "p.x", "p.y", "p.z"],
                         "FROM account a JOIN characters c ON c.playerId = CAST(a.id AS TEXT) " +
                         "LEFT JOIN guilds g ON g.guildId = c.guild LEFT JOIN actor_position p ON p.id = c.id " +
                         $"WHERE a.user IN ({string.Join(",", users.Select(user => $"'{user}'"))})", ct: ct))
                saved.TryAdd(row[0], row);

        var players = new List<OnlinePlayer>();
        foreach (var player in listed)
        {
            saved.TryGetValue(player.UserId, out var db);
            live.TryGetValue(player.AccountName.Trim(), out var native);
            WorldPoint? location = null;
            var liveLocation = false;
            if (native?["location"] is JsonArray at && at.Count == 3)
            {
                location = new WorldPoint(at[0]!.GetValue<double>(), at[1]!.GetValue<double>(), at[2]!.GetValue<double>());
                liveLocation = true;
            }
            else if (db is not null && db[6].Length > 0)
                location = new WorldPoint(Num.Double(db[6]), Num.Double(db[7]), Num.Double(db[8]));
            var characterId = Num.LongOrNull(native?["characterId"]?.GetValue<string>()) ?? Num.LongOrNull(db?[1]);
            players.Add(new OnlinePlayer
            {
                Index = player.Index,
                CharName = native?["name"]?.GetValue<string>() is { Length: > 0 } nativeName ? nativeName
                    : db is not null && db[2].Length > 0 ? db[2] : player.CharName,
                AccountName = player.AccountName,
                UserId = player.UserId,
                PlatformId = player.PlatformId,
                Platform = player.Platform,
                CharacterId = characterId is > 0 ? characterId : null,
                ClanId = Num.LongOrNull(native?["clanId"]?.GetValue<string>()) ?? (Num.LongOrNull(db?[4]) is > 0 and var clan ? clan : null),
                ClanName = db is not null && db[5].Length > 0 ? db[5] : null,
                Level = db is not null ? (int?)Num.Long(db[3]) : null,
                State = native?["state"]?.GetValue<string>(),
                Location = location,
                LiveLocation = liveLocation,
                Spawned = native?["spawned"]?.GetValue<bool>() ?? true,
            });
        }
        return players;
    }

    /// <summary>Live positions by character ID, from one DLL call (empty without the DLL). For the freeze hold.</summary>
    public async Task<Dictionary<long, WorldPoint>> LivePositionsAsync(CancellationToken ct = default)
    {
        var positions = new Dictionary<long, WorldPoint>();
        if (!HasDll || (await Cpsi.JsonAsync("players", ct))?.Data?["players"] is not JsonArray rows)
            return positions;
        foreach (var row in rows.OfType<JsonObject>())
            if (Num.LongOrNull(row["characterId"]?.GetValue<string>()) is > 0 and var id && row["location"] is JsonArray { Count: 3 } at)
                positions[id] = new WorldPoint(at[0]!.GetValue<double>(), at[1]!.GetValue<double>(), at[2]!.GetValue<double>());
        return positions;
    }

    /// <summary>Teleports by character ID without re-reading the player list: only for the freeze hold, which just read it.</summary>
    public Task<ActionResult> TeleportCharacterAsync(long characterId, WorldPoint to, CancellationToken ct = default) =>
        HasDll && DllGroup("PlayerHelp")
            ? Cpsi.RunAsync($"teleport {Id(characterId)} {to.X:0} {to.Y:0} {to.Z:0}", ct)
            : Task.FromResult(ActionResult.Failed("Needs the DLL with PlayerHelp on."));

    /// <summary>
    /// The players' current names and IDs, read again just before an action: a stale list could name someone who
    /// left (and whose index another player now holds).
    /// </summary>
    public async Task<OnlinePlayer> FreshAsync(OnlinePlayer player, CancellationToken ct = default)
    {
        var now = await OnlinePlayersAsync(ct);
        return now.FirstOrDefault(p => p.UserId == player.UserId && p.AccountName == player.AccountName)
               ?? throw new InvalidOperationException($"{player.CharName} is no longer online.");
    }

    private string Target(OnlinePlayer player) =>
        player.CharacterId is { } id ? Id(id) : throw new InvalidOperationException($"{player.CharName}'s character ID isn't known yet.");

    /// <summary>
    /// A console command run as an online player. The account token is the only name <c>con</c> resolves reliably
    /// (an index shifts, an all-digit name is read as an index), and it is always quoted: names can hold spaces.
    /// </summary>
    private async Task<ActionResult> ConAsync(OnlinePlayer player, string command, string what, CancellationToken ct)
    {
        var account = player.AccountName;
        if (account.Contains('"') || account.All(char.IsDigit) || account.Length == 0)
            return ActionResult.Failed($"Can't address {player.CharName} with con: their account name can't be quoted safely.");
        var raw = await rcon.ExecuteAsync($"con \"{account}\" {command}", ct);
        var refused = raw.Contains("Couldn't find", StringComparison.OrdinalIgnoreCase) || raw.Contains("not recognized", StringComparison.OrdinalIgnoreCase);
        return new ActionResult(!refused, refused ? raw.Trim() : $"{what} (sent to account {account}; Conan doesn't confirm the result).", raw);
    }

    private static string Clean(string text) =>
        text.Replace('\r', ' ').Replace('\n', ' ').Replace('"', '\'').Trim();

    public async Task<ActionResult> KickAsync(OnlinePlayer player, string reason, CancellationToken ct = default)
    {
        player = await FreshAsync(player, ct);
        var raw = await rcon.ExecuteAsync($"kickplayer userid {player.UserId} {Clean(reason is { Length: > 0 } ? reason : "Kicked by an admin")}", ct);
        return new ActionResult(!raw.Contains("No player", StringComparison.OrdinalIgnoreCase), $"Kicked {player.CharName}.", raw);
    }

    /// <summary>Bans by platform ID. Conan's banplayer only reaches players who are connected.</summary>
    public async Task<ActionResult> BanAsync(string platformId, string reason, string label, CancellationToken ct = default)
    {
        if (!PlatformIdPattern().IsMatch(platformId))
            return ActionResult.Failed("That isn't a platform ID.");
        var raw = await rcon.ExecuteAsync($"banplayer platformid {platformId} {Clean(reason is { Length: > 0 } ? reason : "Banned by an admin")}", ct);
        if (raw.Contains("No player", StringComparison.OrdinalIgnoreCase))
            return ActionResult.Failed($"{label} isn't connected: Conan can only ban players who are online.", raw);
        return ActionResult.Done($"Banned {label}.", raw);
    }

    public async Task<ActionResult> UnbanAsync(string platformId, CancellationToken ct = default)
    {
        if (!PlatformIdPattern().IsMatch(platformId))
            return ActionResult.Failed("That isn't a platform ID.");
        return ActionResult.Done($"Unbanned {platformId}.", await rcon.ExecuteAsync($"unbanplayer {platformId}", ct));
    }

    public async Task<ActionResult> WhitelistAsync(string platformId, bool add, CancellationToken ct = default)
    {
        if (!PlatformIdPattern().IsMatch(platformId))
            return ActionResult.Failed("That isn't a platform ID.");
        var raw = await rcon.ExecuteAsync($"{(add ? "whitelistplayer" : "unwhitelistplayer")} {platformId}", ct);
        return ActionResult.Done(add ? $"Added {platformId} to the whitelist." : $"Removed {platformId} from the whitelist.", raw);
    }

    public async Task<IReadOnlyList<BanEntry>> BansAsync(CancellationToken ct = default)
    {
        var ids = BanListParser.Parse(await rcon.ExecuteAsync("listbans", ct));
        if (ids.Count == 0)
            return [];
        var names = new Dictionary<string, string>();
        foreach (var chunk in ids.Chunk(100))
            foreach (var row in await RowsAsync(["a.platformId", "c.char_name"],
                         "FROM account a JOIN characters c ON c.playerId = CAST(a.id AS TEXT) " +
                         $"WHERE a.platformId IN ({string.Join(",", chunk.Select(id => $"'{id}'"))})", ct: ct))
                names.TryAdd(row[0], row[1]);
        return ids.Select(id => new BanEntry(id, names.GetValueOrDefault(id))).ToList();
    }

    public async Task<ActionResult> KillAsync(OnlinePlayer player, CancellationToken ct = default)
    {
        player = await FreshAsync(player, ct);
        if (HasDll && DllGroup("PlayerHelp"))
            return await Cpsi.RunAsync($"kill {Target(player)}", ct);
        return await ConAsync(player, "Suicide", $"Killed {player.CharName}", ct);
    }

    /// <param name="ground">With the DLL: ignore Z and let the game put them on the ground at X, Y.</param>
    public async Task<ActionResult> TeleportAsync(OnlinePlayer player, WorldPoint to, CancellationToken ct = default, bool ground = false)
    {
        player = await FreshAsync(player, ct);
        if (HasDll && DllGroup("PlayerHelp"))
            return await Cpsi.RunAsync($"teleport {Target(player)} {to.X:0} {to.Y:0} {(ground ? "ground" : $"{to.Z:0}")}", ct);
        // TeleportPlayer takes whole numbers only.
        return await ConAsync(player, $"TeleportPlayer {to.X:0} {to.Y:0} {to.Z:0}", $"Teleported {player.CharName} to {to}", ct);
    }

    /// <summary>Moves <paramref name="mover"/> beside <paramref name="target"/>.</summary>
    public async Task<ActionResult> TeleportToPlayerAsync(OnlinePlayer mover, OnlinePlayer target, CancellationToken ct = default)
    {
        mover = await FreshAsync(mover, ct);
        target = await FreshAsync(target, ct);
        if (HasDll && DllGroup("PlayerHelp"))
            return await Cpsi.RunAsync($"teleport {Target(mover)} {Target(target)}", ct);
        var name = target.CharName.Contains(' ') ? $"\"{target.CharName}\"" : target.CharName;
        return await ConAsync(mover, $"TeleportToPlayer {name}", $"Moved {mover.CharName} to {target.CharName}", ct);
    }

    /// <summary>The admin's own character, from the server settings.</summary>
    public async Task<OnlinePlayer> AdminAsync(CancellationToken ct = default)
    {
        if (string.IsNullOrWhiteSpace(options.AdminCharacter))
            throw new InvalidOperationException("Set your character's name in this server's settings first.");
        var matches = (await OnlinePlayersAsync(ct))
            .Where(p => string.Equals(p.CharName, options.AdminCharacter.Trim(), StringComparison.OrdinalIgnoreCase)).ToList();
        return matches.Count switch
        {
            1 => matches[0],
            0 => throw new InvalidOperationException($"Your character \"{options.AdminCharacter}\" isn't online."),
            _ => throw new InvalidOperationException($"Two online players are called \"{options.AdminCharacter}\"; can't tell which is you."),
        };
    }

    public async Task<ActionResult> MessageAsync(OnlinePlayer? player, string text, bool popup, CancellationToken ct = default)
    {
        text = Clean(text);
        if (text.Length == 0)
            return ActionResult.Failed("Type a message first.");
        if (HasDll && DllGroup("PlayerHelp"))
            return await Cpsi.RunAsync($"{(popup ? "popup" : "message")} {(player is null ? "all" : Target(await FreshAsync(player, ct)))} {text}", ct);
        if (player is not null)
            return ActionResult.Failed("Messages to one player need the DLL with PlayerHelp on. Use Broadcast to reach everyone.");
        return await BroadcastAsync(text, ct);
    }

    /// <summary>Conan's broadcast: a pop-up in the middle of every player's screen, not a chat line.</summary>
    public async Task<ActionResult> BroadcastAsync(string text, CancellationToken ct = default)
    {
        text = Clean(text);
        if (text.Length == 0)
            return ActionResult.Failed("Type a message first.");
        return ActionResult.Done("Broadcast sent.", await rcon.ExecuteAsync($"broadcast {text}", ct));
    }

    public async Task<ActionResult> SetLevelAsync(OnlinePlayer player, int level, CancellationToken ct = default)
    {
        if (level is < 1 or > 300)
            return ActionResult.Failed("The level must be between 1 and 300.");
        player = await FreshAsync(player, ct);
        if (player.CharacterId is { } id && await NativeAsync("Edits", $"setlevel {Id(id)} {level}", ct) is { } native)
            return native;
        return await ConAsync(player, $"setlevel {level}", $"Set {player.CharName} to level {level}", ct);
    }

    /// <summary>Native freeze (the game's own DisableMovement), or null without the DLL's PlayerHelp group.</summary>
    public async Task<ActionResult?> NativeFreezeAsync(OnlinePlayer player, bool freeze, CancellationToken ct = default)
    {
        player = await FreshAsync(player, ct);
        return player.CharacterId is { } id
            ? await NativeAsync("PlayerHelp", $"{(freeze ? "freeze" : "unfreeze")} {Id(id)}", ct)
            : null;
    }

    public async Task<ActionResult> FreezeAsync(OnlinePlayer player, bool freeze, CancellationToken ct = default)
    {
        var command = freeze ? options.FreezeCommand : options.UnfreezeCommand;
        if (string.IsNullOrWhiteSpace(command))
            return ActionResult.Failed($"Set the {(freeze ? "freeze" : "unfreeze")} console command in this server's settings first.");
        player = await FreshAsync(player, ct);
        return await ConAsync(player, command.Trim(), $"{(freeze ? "Froze" : "Unfroze")} {player.CharName}", ct);
    }

    public async Task<ActionResult> GiveItemAsync(OnlinePlayer player, long templateId, int count, CancellationToken ct = default)
    {
        if (count is < 1 or > 10_000)
            return ActionResult.Failed("The count must be between 1 and 10,000.");
        player = await FreshAsync(player, ct);
        if (HasDll && DllGroup("Items"))
            return await Cpsi.RunAsync($"giveitem {Target(player)} {templateId} {count}", ct);
        return await ConAsync(player, $"SpawnItem {templateId} {count}", $"Gave {player.CharName} {count} x {templateId}", ct);
    }

    public async Task<ActionResult> LearnAsync(OnlinePlayer player, bool feat, long id, CancellationToken ct = default)
    {
        player = await FreshAsync(player, ct);
        if (HasDll && DllGroup("Items"))
            return await Cpsi.RunAsync($"{(feat ? "learnfeat" : "learnrecipe")} {Target(player)} {id}", ct);
        if (!feat)
            return ActionResult.Failed("Learning a recipe needs the DLL with Items on (Conan's LearnRecipe is broken).");
        return await ConAsync(player, $"LearnFeat {id}", $"Taught {player.CharName} feat {id}", ct);
    }

    /// <summary>Whether the player knows a feat or recipe (DLL, read-only).</summary>
    public async Task<ActionResult> KnowsAsync(OnlinePlayer player, bool feat, long id, CancellationToken ct = default)
    {
        if (!HasDll || Dll!.CommandsOff)
            return ActionResult.Failed("Checking what a player knows needs the DLL.");
        player = await FreshAsync(player, ct);
        return await Cpsi.RunAsync($"knows {Target(player)} {(feat ? "feat" : "recipe")} {id}", ct);
    }

    public async Task<ActionResult> SetTransmogAsync(OnlinePlayer player, int slot, long appearance, CancellationToken ct = default)
    {
        if (!HasDll || !DllGroup("Items"))
            return ActionResult.Failed("Transmog needs the DLL with Items on.");
        player = await FreshAsync(player, ct);
        return await Cpsi.RunAsync($"settransmog {Target(player)} {slot} {appearance}", ct);
    }

    // ---------- live player detail (DLL) ----------

    /// <summary>
    /// The character sheet: live from the DLL when the character is online, else what the game last saved (attributes,
    /// health, stamina, armor, level). Chosen 10/20 perks come from the saved data either way.
    /// </summary>
    public async Task<CharacterSheet> CharacterSheetAsync(long characterId, bool online, CancellationToken ct = default)
    {
        var perks = await ChosenPerksAsync(characterId, ct);
        if (online && HasDll)
        {
            var reply = await Cpsi.JsonAsync($"character {characterId}", ct);
            if (reply is { Ok: true, Data: { } data })
            {
                static Dictionary<string, T> Map<T>(JsonNode? node) => (node as JsonObject ?? [])
                    .Where(pair => pair.Value is JsonValue).ToDictionary(pair => pair.Key, pair => pair.Value!.GetValue<T>());
                return new CharacterSheet(Map<long>(data["int"]), Map<double>(data["float"]), Map<double>(data["combat"]), true, perks);
            }
            if (reply is { Ok: false } && !reply.Text.Contains("no spawned player", StringComparison.Ordinal))
                throw new InvalidOperationException(reply.Text);
        }
        var rows = await RowsAsync(["stat_type", "stat_id", "stat_value"], $"FROM character_stats WHERE char_id = {Id(characterId)}", 200, ct: ct);
        var ints = new Dictionary<string, long>();
        var floats = new Dictionary<string, double>();
        foreach (var row in rows)
        {
            var type = Num.Long(row[0]);
            var id = Num.Long(row[1]);
            if (type == 0 && SavedIntStats.TryGetValue(id, out var intName))
                ints[intName] = (long)Math.Round(Num.Double(row[2]));
            else if (type == 1 && SavedFloatStats.TryGetValue(id, out var floatName))
                floats[floatName] = Num.Double(row[2]);
        }
        if (!ints.ContainsKey("Level") && await RowAsync(["level"], $"FROM characters WHERE id = {Id(characterId)}", ct) is { } level)
            ints["Level"] = Num.Long(level[0]);
        return new CharacterSheet(ints, floats, new Dictionary<string, double>(), false, perks);
    }

    /// <summary>The game's saved stat IDs (character_stats) by the enum names the live sheet uses.</summary>
    private static readonly Dictionary<long, string> SavedIntStats = new()
    {
        // The game saves current health (1) and stamina (6) but not their maximums, which it works out live.
        [0] = "HealthMax", [1] = "HealthCurrent", [6] = "StaminaCurrent", [4] = "Level",
        [17] = "AttributeMight", [19] = "AttributeAthleticism", [14] = "AttributeHealth", [27] = "AttributeLeadership",
        [15] = "AttributeStamina", [16] = "AttributeEncumbrance", [28] = "AttributeSummoning", [29] = "AttributeAbberation",
        [30] = "AttributeScourge", [33] = "MinimumHealthCap",
    };

    private static readonly Dictionary<long, string> SavedFloatStats = new()
    {
        [9] = "Armor", [6] = "NaturalArmor", [12] = "CurrentEncumbrance", [22] = "HeatInsulation", [23] = "ColdInsulation",
    };

    /// <summary>The character's chosen 10/20 perks as last saved, or null when the saved list can't be read.</summary>
    public async Task<IReadOnlyList<string>?> ChosenPerksAsync(long characterId, CancellationToken ct = default)
    {
        var row = await RowAsync(["hex(value)"],
            $"FROM properties WHERE object_id = {Id(characterId)} AND name = 'BP_PerkSystemComponent_C.ChosenBranchedPerks'", ct);
        if (row is null || row[0].Length == 0)
            return [];
        try { return ChosenPerksDecoder.Decode(Convert.FromHexString(row[0])); }
        catch (FormatException) { return null; }
    }

    /// <summary>Backpack, equipment and hotbar together: one DLL command when online, one database read when not.</summary>
    public async Task<LoadoutView> LoadoutAsync(OnlinePlayer? player, long characterId, CancellationToken ct = default)
    {
        if (player is not null && HasDll)
        {
            var reply = await Cpsi.JsonAsync($"inventory {characterId} all", ct);
            if (reply is { Ok: true, Data: { } data } && data["backpack"] is JsonArray)
            {
                static List<InventoryItem> Items(JsonNode? node) => (node as JsonArray ?? []).OfType<JsonObject>().Select(item =>
                {
                    var id = item["templateId"]!.GetValue<long>();
                    return new InventoryItem(item["slot"]!.GetValue<int>(), id, ItemCatalog.Name(id), item["count"]?.GetValue<int>() ?? 1,
                        item["durability"]?.GetValue<int>(), item["maxDurability"]?.GetValue<int>(), item["appearance"]?.GetValue<long>(),
                        item["armor"]?.GetValue<double>());
                }).ToList();
                return new LoadoutView("live", Items(data["backpack"]), Items(data["equipment"]), Items(data["hotbar"]),
                    data["backpackFree"]?.GetValue<int>(), data["hotbarSize"]?.GetValue<int>());
            }
            if (reply is { Ok: false } && !reply.Text.Contains("inventory must be", StringComparison.Ordinal))
                throw new InvalidOperationException(reply.Text);
        }
        // Saved: item_id is the slot, inv_type 0 backpack, 1 equipment, 2 hotbar. Counts live in the data blob, not read here.
        var rows = await RowsAsync(["inv_type", "item_id", "template_id"],
            $"FROM item_inventory WHERE owner_id = {Id(characterId)} AND inv_type IN (0, 1, 2) ORDER BY inv_type, item_id", 300, ct: ct);
        List<InventoryItem> Saved(long type) => rows.Where(row => Num.Long(row[0]) == type).Select(row => new InventoryItem(
            (int)Num.Long(row[1]), Num.Long(row[2]), ItemCatalog.Name(Num.Long(row[2])), 0, null, null, null)).ToList();
        return new LoadoutView("saved", Saved(0), Saved(1), Saved(2), null, null);
    }

    public async Task<InventoryView> InventoryAsync(OnlinePlayer? player, long characterId, string container, CancellationToken ct = default)
    {
        if (player is not null && HasDll)
        {
            var reply = await Cpsi.JsonAsync($"inventory {characterId} {container}", ct);
            if (reply is { Ok: true, Data: { } data })
                return new InventoryView(container, "live", data["freeSlots"]?.GetValue<int>(),
                    (data["items"] as JsonArray ?? []).OfType<JsonObject>().Select(item => new InventoryItem(
                        item["slot"]!.GetValue<int>(),
                        item["templateId"]!.GetValue<long>(),
                        ItemCatalog.Name(item["templateId"]!.GetValue<long>()),
                        item["count"]?.GetValue<int>() ?? 1,
                        item["durability"]?.GetValue<int>(),
                        item["maxDurability"]?.GetValue<int>(),
                        item["appearance"]?.GetValue<long>())).ToList());
        }
        // The saved inventory: item_id is the slot, inv_type 0 backpack, 1 equipment, 2 hotbar. Stack sizes live in the
        // item's data blob, which isn't read here.
        var type = container switch { "equipment" => 1, "hotbar" => 2, _ => 0 };
        var rows = await RowsAsync(["item_id", "template_id"],
            $"FROM item_inventory WHERE owner_id = {Id(characterId)} AND inv_type = {type} ORDER BY item_id", 300, ct: ct);
        return new InventoryView(container, "saved", null, rows.Select(row => new InventoryItem(
            (int)Num.Long(row[0]), Num.Long(row[1]), ItemCatalog.Name(Num.Long(row[1])), 0, null, null, null)).ToList());
    }

    /// <summary>
    /// Everything in the containers a clan or character owns, read live by the DLL (<c>cpsi containers</c>). The DLL
    /// works on it a few milliseconds a game tick; this polls the job, reporting progress, until it is done.
    /// </summary>
    public async Task<ContainerReport> ContainersAsync(long ownerId, IProgress<ContainerReport>? progress = null, CancellationToken ct = default)
    {
        var reply = await Cpsi.JsonAsync($"containers {ownerId}", ct);
        if (reply is null)
            throw new InvalidOperationException("Container contents need the ConanPublicServerImprovements DLL.");
        if (reply is not { Ok: true, Data: { } data })
            throw new InvalidOperationException(reply.Text);
        var job = data["job"]!.GetValue<int>();
        var started = DateTime.UtcNow;
        while (true)
        {
            var report = ReadContainerReport(ownerId, data);
            if (report.Done)
                return report;
            progress?.Report(report);
            if (DateTime.UtcNow - started > TimeSpan.FromMinutes(5))
                throw new TimeoutException("The server is still counting; try again in a minute.");
            await Task.Delay(TimeSpan.FromSeconds(1.5), ct);
            reply = await Cpsi.JsonAsync($"containers result {job}", ct);
            if (reply is not { Ok: true, Data: { } next })
                throw new InvalidOperationException(reply?.Text ?? "The server forgot the count; try again.");
            data = next;
        }
    }

    private static ContainerReport ReadContainerReport(long ownerId, JsonObject data)
    {
        static WorldPoint? Point(JsonNode? node) => node is JsonArray { Count: 3 } a
            ? new WorldPoint(a[0]!.GetValue<double>(), a[1]!.GetValue<double>(), a[2]!.GetValue<double>()) : null;
        var totals = (data["totals"] as JsonArray ?? []).OfType<JsonObject>().Select(t =>
        {
            var id = t["templateId"]!.GetValue<long>();
            return new ContainerTotal(id, ItemCatalog.Name(id), t["count"]!.GetValue<long>(), t["stacks"]!.GetValue<int>());
        }).OrderByDescending(t => t.Count).ToList();
        var list = (data["list"] as JsonArray ?? []).OfType<JsonObject>().Select(c => new ContainerContents(
            c["kind"]?.GetValue<string>() ?? "",
            c["templateId"]?.GetValue<long>() ?? 0,
            Point(c["location"]),
            (c["items"] as JsonArray ?? []).OfType<JsonObject>().Select(i =>
            {
                var id = i["templateId"]!.GetValue<long>();
                return new ContainerItem(id, ItemCatalog.Name(id), i["count"]!.GetValue<int>(), i["compartment"]?.GetValue<string>() ?? "");
            }).ToList())).ToList();
        var followers = (data["followers"] as JsonArray ?? []).OfType<JsonObject>().Select(f =>
        {
            var kind = f["kind"]!.GetValue<string>();
            var type = f["type"]?.GetValue<string>() ?? "";
            return new ClanFollower(f["category"]!.GetValue<string>(), kind, type, ThrallCatalog.DisplayName(type, kind), Point(f["location"]));
        }).ToList();
        return new ContainerReport(ownerId, data["done"]?.GetValue<bool>() == true, data["scanning"]?.GetValue<bool>() == true,
            data["scanned"]?.GetValue<double>() ?? 0, data["containers"]?.GetValue<int>() ?? 0, data["read"]?.GetValue<int>() ?? 0,
            data["stacks"]?.GetValue<long>() ?? 0, data["gone"]?.GetValue<int>() ?? 0, totals, list, data["firstError"]?.GetValue<string>(),
            data["job"]?.GetValue<int>() ?? 0, followers, data["followerError"]?.GetValue<string>());
    }

    /// <summary>
    /// Every container of a finished count with its items. Asked for separately because a big clan's list runs to
    /// thousands of stacks; the totals and followers come with the count itself.
    /// </summary>
    public async Task<IReadOnlyList<ContainerContents>> ContainerListAsync(ContainerReport report, CancellationToken ct = default)
    {
        var reply = await Cpsi.JsonAsync($"containers result {report.Job} list", ct);
        if (reply is not { Ok: true, Data: { } data })
            throw new InvalidOperationException(reply?.Text ?? "The server forgot the count; count again.");
        return ReadContainerReport(report.OwnerId, data).List;
    }

    public async Task<IReadOnlyList<QuestTask>> QuestsAsync(long characterId, CancellationToken ct = default)
    {
        var reply = await Cpsi.JsonAsync($"quests {characterId}", ct);
        if (reply is not { Ok: true, Data: { } data })
            throw new InvalidOperationException(reply?.Text ?? "Needs the DLL.");
        return (data["tasks"] as JsonArray ?? []).OfType<JsonObject>().Select(task => new QuestTask(
            task["quest"]!.GetValue<string>(), task["task"]!.GetValue<string>(), task["count"]!.GetValue<int>(),
            task["canAdvance"]!.GetValue<bool>())).ToList();
    }

    public async Task<IReadOnlyList<JourneyEntry>> JourneysAsync(long characterId, CancellationToken ct = default)
    {
        var reply = await Cpsi.JsonAsync($"journeys {characterId}", ct);
        if (reply is not { Ok: true, Data: { } data })
            throw new InvalidOperationException(reply?.Text ?? "Needs the DLL.");
        return (data["journeys"] as JsonArray ?? []).OfType<JsonObject>().Select(journey => new JourneyEntry(
            journey["journey"]!.GetValue<string>(), journey["status"]!.GetValue<string>(), journey["step"]!.GetValue<int>(),
            journey["steps"]!.GetValue<int>(), journey["unlocked"]!.GetValue<bool>(), journey["currentStep"]?.GetValue<string>())).ToList();
    }

    public Task<ActionResult> QuestAdvanceAsync(long characterId, QuestTask task, int times, CancellationToken ct = default) =>
        Cpsi.RunAsync($"questadvance {characterId} {task.Quest} {task.Task} {Math.Clamp(times, 1, 100)}", ct);

    public Task<ActionResult> QuestNpcsAsync(long characterId, CancellationToken ct = default) =>
        Cpsi.RunAsync($"questnpcs {characterId}", ct);

    public Task<ActionResult> JourneyAsync(long characterId, string journey, bool whole, CancellationToken ct = default) =>
        Cpsi.RunAsync($"{(whole ? "journeycomplete" : "journeystep")} {characterId} {journey}", ct);

    public async Task<(IReadOnlyList<string> Active, IReadOnlyList<string> Cooldown)> WorldEventsAsync(CancellationToken ct = default)
    {
        var reply = await Cpsi.JsonAsync("events", ct);
        if (reply is not { Ok: true, Data: { } data })
            return ([], []);
        return ((data["active"] as JsonArray ?? []).Select(n => n!.GetValue<string>()).ToList(),
            (data["cooldown"] as JsonArray ?? []).Select(n => n!.GetValue<string>()).ToList());
    }

    // ---------- shop ----------

    public async Task<ShopState> ShopAsync(CancellationToken ct = default) =>
        ShopState.Parse(await ShopDataAsync("shop list", ct), await ShopDataAsync("economy", ct));

    public async Task<IReadOnlyList<EconomyEntry>> EconomyHistoryAsync(CancellationToken ct = default) =>
        ShopState.ParseHistory(await ShopDataAsync("economy history", ct));

    private async Task<JsonObject> ShopDataAsync(string command, CancellationToken ct)
    {
        var reply = await Cpsi.JsonAsync(command, ct);
        if (reply is { Ok: true, Data: { } data })
            return data;
        throw new InvalidOperationException(reply?.Text.StartsWith("Unknown cpsi command", StringComparison.Ordinal) == true
            ? "The DLL on this server is too old to have a shop; it needs a newer version."
            : reply?.Text ?? "This server doesn't have the ConanPublicServerImprovements DLL.");
    }

    /// <summary>Adds the item, or with <paramref name="before"/> sends only what changed. Stops at the first refusal.</summary>
    public async Task<ActionResult> SaveShopItemAsync(ShopEntry item, ShopEntry? before, CancellationToken ct = default)
    {
        if (before is null)
            return await Cpsi.RunAsync($"shop add {item.Key} {Id(item.TemplateId)} {item.Quantity} {item.Price} {item.Name}", ct);
        var changes = new List<string>();
        if (item.Name != before.Name) changes.Add($"name {item.Name}");
        if (item.TemplateId != before.TemplateId) changes.Add($"item {Id(item.TemplateId)}");
        if (item.Quantity != before.Quantity) changes.Add($"quantity {item.Quantity}");
        if (item.Price != before.Price) changes.Add($"price {item.Price}");
        if (item.OnSale != before.OnSale) changes.Add($"onsale {(item.OnSale ? "true" : "false")}");
        return await RunAllAsync(changes.Select(change => $"shop set {before.Key} {change}"), ct);
    }

    public Task<ActionResult> RemoveShopItemAsync(string key, CancellationToken ct = default) => Cpsi.RunAsync($"shop remove {key}", ct);

    public Task<ActionResult> SetEconomyAsync(IEnumerable<(string Name, string Value)> settings, CancellationToken ct = default) =>
        RunAllAsync(settings.Select(setting => $"economy set {setting.Name} {setting.Value}"), ct);

    private async Task<ActionResult> RunAllAsync(IEnumerable<string> commands, CancellationToken ct)
    {
        var last = new ActionResult(true, "Nothing changed.");
        var done = 0;
        foreach (var command in commands)
        {
            last = await Cpsi.RunAsync(command, ct);
            if (!last.Ok)
                return done == 0 ? last : ActionResult.Failed($"{done} changes were saved, then: {last.Message}");
            done++;
        }
        return done > 1 ? new ActionResult(true, $"Saved {done} changes.") : last;
    }

    // ---------- send home ----------

    /// <summary>Beds and bedrolls owned by the character or their clan (a clan's beds are shared by every member).</summary>
    public async Task<IReadOnlyList<Bed>> BedsAsync(long characterId, long? clanId, CancellationToken ct = default)
    {
        var owners = clanId is > 0 ? $"{Id(characterId)}, {Id(clanId.Value)}" : Id(characterId);
        var rows = await RowsAsync(["b.object_id", "p.class", "p.x", "p.y", "p.z", "b.owner_id"],
            "FROM buildings b JOIN actor_position p ON p.id = b.object_id " +
            $"WHERE b.owner_id IN ({owners}) AND (p.class LIKE '%Bedroll%' OR p.class LIKE '%Bed_%' OR p.class LIKE '%_Bed%')", ct: ct);
        return rows.Select(row => new Bed(Num.Long(row[0]), ShortClass(row[1]),
                new WorldPoint(Num.Double(row[2]), Num.Double(row[3]), Num.Double(row[4])),
                Num.Long(row[5]) == characterId ? "own" : "clan", Num.Long(row[5]) != characterId))
            .OrderBy(bed => bed.Clan).ToList();
    }

    private static string ShortClass(string path)
    {
        var name = path[(path.LastIndexOf('.') + 1)..];
        return name.EndsWith("_C", StringComparison.Ordinal) ? name[..^2] : name;
    }

    // ---------- characters (database) ----------

    private static readonly string[] CharacterFields =
        ["c.id", "c.char_name", "c.level", "c.isAlive", "c.guild", "g.name", "c.rank", "c.lastTimeOnline", "a.user", "a.platformId", "p.x", "p.y", "p.z"];

    private const string CharacterFrom =
        "FROM characters c LEFT JOIN account a ON CAST(a.id AS TEXT) = c.playerId LEFT JOIN guilds g ON g.guildId = c.guild " +
        "LEFT JOIN actor_position p ON p.id = c.id ";

    private static CharacterSummary Character(string[] row) => new()
    {
        Id = Num.Long(row[0]),
        Name = row[1],
        Level = (int?)Num.LongOrNull(row[2]),
        Alive = Num.LongOrNull(row[3]) is { } alive ? alive != 0 : null,
        ClanId = Num.LongOrNull(row[4]) is > 0 and var clan ? clan : null,
        ClanName = row[5].Length > 0 ? row[5] : null,
        Rank = (int?)Num.LongOrNull(row[6]),
        LastOnline = Num.LongOrNull(row[7]),
        UserId = row[8].Length > 0 ? row[8] : null,
        PlatformId = row[9].Length > 0 ? row[9] : null,
        Position = row[10].Length > 0 ? new WorldPoint(Num.Double(row[10]), Num.Double(row[11]), Num.Double(row[12])) : null,
    };

    /// <summary>Every character whose name contains the text, or whose character ID, platform ID or user ID is it, online or not.</summary>
    public async Task<IReadOnlyList<CharacterSummary>> FindCharactersAsync(string query, CancellationToken ct = default)
    {
        query = query.Trim();
        if (query.Length == 0)
            return [];
        // A platform ID (Steam/Funcom) or a user ID matches exactly; account names aren't in the database.
        var byId = (long.TryParse(query, out var id) ? $" OR c.id = {Id(id)}" : "") +
                   $" OR a.platformId = {Text(query)} OR a.user = {Text(query)}";
        var rows = await RowsAsync(CharacterFields,
            CharacterFrom + $"WHERE instr(lower(c.char_name), lower({Text(query)})) > 0{byId} ORDER BY c.lastTimeOnline DESC", 40, 200, ct);
        return rows.Select(Character).ToList();
    }

    public async Task<CharacterSummary?> CharacterAsync(long id, CancellationToken ct = default) =>
        await RowAsync(CharacterFields, CharacterFrom + $"WHERE c.id = {Id(id)}", ct) is { } row ? Character(row) : null;

    public async Task<IReadOnlyList<CharacterSummary>> ClanMembersAsync(long clanId, CancellationToken ct = default) =>
        (await RowsAsync(CharacterFields, CharacterFrom + $"WHERE c.guild = {Id(clanId)} ORDER BY c.level DESC", 40, 500, ct))
        .Select(Character).ToList();

    /// <summary>
    /// Edits the saved character. The running server holds online characters in memory and saves over the database,
    /// so this is refused for anyone online and is read back afterwards.
    /// </summary>
    public async Task<ActionResult> EditCharacterAsync(long id, string? name, int? level, bool? alive, CancellationToken ct = default)
    {
        if ((await OnlinePlayersAsync(ct)).Any(player => player.CharacterId == id))
            return await EditOnlineCharacterAsync(id, name, level, alive, ct);
        var sets = new List<string>();
        if (!string.IsNullOrWhiteSpace(name))
            sets.Add($"char_name = {Text(name.Trim())}");
        if (level is { } l)
        {
            if (l is < 1 or > 300)
                return ActionResult.Failed("The level must be between 1 and 300.");
            sets.Add($"level = {l}");
        }
        if (alive is { } a)
            sets.Add($"isAlive = {(a ? 1 : 0)}");
        if (sets.Count == 0)
            return ActionResult.Failed("Nothing to change.");
        await ExecuteSqlAsync($"UPDATE characters SET {string.Join(", ", sets)} WHERE id = {Id(id)}", ct);
        var after = await CharacterAsync(id, ct) ?? throw new InvalidOperationException("The character is gone.");
        var applied = (string.IsNullOrWhiteSpace(name) || after.Name == name.Trim()) && (level is null || after.Level == level)
                      && (alive is null || after.Alive == alive);
        return applied
            ? ActionResult.Done($"Saved: {after.Name}, level {after.Level}, {(after.Alive == true ? "alive" : "dead")}. Restart the server for it to load.")
            : ActionResult.Failed("The database didn't take the change.");
    }

    /// <summary>
    /// Edits a character who is online, in the running game through the DLL (Edits group). The new name is also
    /// written to the database, so the finder shows it at once; the game saves the same name itself.
    /// </summary>
    private async Task<ActionResult> EditOnlineCharacterAsync(long id, string? name, int? level, bool? alive, CancellationToken ct)
    {
        if (!LiveEdits)
            return ActionResult.Failed("That character is online: the server would save over a database edit. Turn on Edits in the DLL's [RconCommands] to change them live, or kick them first.");
        if (alive is not null)
            return ActionResult.Failed("Alive or dead can't be set while they're online; use Kill in Live actions.");
        var done = new List<string>();
        if (!string.IsNullOrWhiteSpace(name))
        {
            name = name.Trim();
            var renamed = await NativeAsync("Edits", $"renamecharacter {Id(id)} {name}", ct);
            if (renamed is null or { Ok: false })
                return renamed ?? ActionResult.Failed("This DLL can't rename characters; update it.");
            await ExecuteSqlAsync($"UPDATE characters SET char_name = {Text(name)} WHERE id = {Id(id)}", ct);
            done.Add(renamed.Message);
        }
        if (level is { } l)
        {
            if (l is < 1 or > 300)
                return ActionResult.Failed("The level must be between 1 and 300.");
            var levelled = await NativeAsync("Edits", $"setlevel {Id(id)} {l}", ct);
            if (levelled is null or { Ok: false })
                return levelled ?? ActionResult.Failed("This DLL can't set levels; update it.");
            done.Add(levelled.Message);
        }
        return done.Count == 0 ? ActionResult.Failed("Nothing to change.") : ActionResult.Done(string.Join(" ", done));
    }

    /// <summary>
    /// Deletes a character and its rows from every table. Refused while they're online. The server must be restarted
    /// afterwards, and a backup of game.db made before: this cannot be undone.
    /// </summary>
    public async Task<ActionResult> DeleteCharacterAsync(long id, CancellationToken ct = default)
    {
        await RefuseIfOnlineAsync(id, ct);
        var character = await CharacterAsync(id, ct);
        if (character is null)
            return ActionResult.Failed($"No character {id}.");
        string[] statements =
        [
            $"DELETE FROM item_properties WHERE owner_id = {Id(id)}",
            $"DELETE FROM item_inventory WHERE owner_id = {Id(id)}",
            $"DELETE FROM character_buffs WHERE char_id = {Id(id)}",
            $"DELETE FROM character_stats WHERE char_id = {Id(id)}",
            $"DELETE FROM properties WHERE object_id = {Id(id)}",
            $"DELETE FROM actor_position WHERE id = {Id(id)}",
            $"DELETE FROM characters WHERE id = {Id(id)}",
        ];
        foreach (var statement in statements)
            await ExecuteSqlAsync(statement, ct);
        return await CharacterAsync(id, ct) is null
            ? ActionResult.Done($"Deleted {character.Name} ({id}). Restart the server before anyone plays.")
            : ActionResult.Failed("The character is still in the database.");
    }

    private async Task RefuseIfOnlineAsync(long id, CancellationToken ct)
    {
        if ((await OnlinePlayersAsync(ct)).Any(player => player.CharacterId == id))
            throw new InvalidOperationException("That character is online: the server would save over the change. Kick them first.");
    }

    // ---------- buildings ----------

    public async Task<ActionResult> DestroyBuildingsAsync(long ownerId, CancellationToken ct = default)
    {
        if (ownerId <= 0)
            return ActionResult.Failed("No owner.");
        var before = await CountAsync("COUNT(*)", $"FROM buildings WHERE owner_id = {Id(ownerId)}", ct);
        var raw = await rcon.ExecuteAsync($"buildingquery destroy {Id(ownerId)}", ct);
        return ActionResult.Done($"Asked the server to destroy {before:N0} building objects of owner {ownerId}.", raw);
    }

    /// <summary>A single number: <paramref name="expression"/> over <paramref name="fromWhere"/>.</summary>
    public async Task<int> CountAsync(string expression, string fromWhere, CancellationToken ct = default) =>
        await RowAsync([expression], fromWhere, ct) is { } row ? (int)Num.Long(row[0]) : 0;

    /// <summary>
    /// Building objects and pieces per owner, with the owner's name and when they (or their clan) were last on. Read
    /// in owner-ID order a page at a time, so no query has to sort the whole table.
    /// </summary>
    public async Task<IReadOnlyList<BuildingOwner>> BuildingOwnersAsync(CancellationToken ct = default)
    {
        var owners = new List<BuildingOwner>();
        long after = long.MinValue;
        var now = DateTimeOffset.UtcNow.ToUnixTimeSeconds();
        while (true)
        {
            var page = await RowsAsync(["o.owner_id", "o.objects", "c.char_name", "c.lastTimeOnline", "g.name"],
                $"FROM (SELECT owner_id, COUNT(*) AS objects FROM buildings WHERE owner_id > {Id(after)} GROUP BY owner_id ORDER BY owner_id LIMIT 100) o " +
                "LEFT JOIN characters c ON c.id = o.owner_id LEFT JOIN guilds g ON g.guildId = o.owner_id ORDER BY o.owner_id", 100, 100, ct);
            if (page.Count == 0)
                break;
            var first = Num.Long(page[0][0]);
            var last = Num.Long(page[^1][0]);
            var pieces = (await RowsAsync(["b.owner_id", "COUNT(*)"],
                    $"FROM buildings b JOIN building_instances i ON i.object_id = b.object_id WHERE b.owner_id BETWEEN {Id(first)} AND {Id(last)} GROUP BY b.owner_id",
                    200, ct: ct))
                .ToDictionary(row => Num.Long(row[0]), row => (int)Num.Long(row[1]));
            var clanIds = page.Where(row => row[4].Length > 0).Select(row => Num.Long(row[0])).ToList();
            var clans = clanIds.Count == 0 ? new Dictionary<long, (int Members, long Last)>()
                : (await RowsAsync(["guild", "COUNT(*)", "MAX(lastTimeOnline)"],
                    $"FROM characters WHERE guild IN ({string.Join(",", clanIds.Select(Id))}) GROUP BY guild", 200, ct: ct))
                .ToDictionary(row => Num.Long(row[0]), row => (Members: (int)Num.Long(row[1]), Last: Num.Long(row[2])));
            foreach (var row in page)
            {
                var id = Num.Long(row[0]);
                var isClan = row[4].Length > 0;
                var isPlayer = !isClan && row[2].Length > 0;
                long? lastOnline = isPlayer ? Num.LongOrNull(row[3]) : isClan && clans.TryGetValue(id, out var c) ? c.Last : null;
                owners.Add(new BuildingOwner
                {
                    OwnerId = id,
                    // Owner IDs of 0 and below are the game's own world objects (altars, world forges, traps, the
                    // Kurak teleporter): never a base, never to be removed.
                    Name = isClan ? row[4] : isPlayer ? row[2] : id <= 0 ? "The game's world objects" : $"Deleted owner #{id}",
                    Kind = isClan ? "clan" : isPlayer ? "player" : id <= 0 ? "world" : "orphan",
                    Objects = (int)Num.Long(row[1]),
                    Pieces = pieces.GetValueOrDefault(id),
                    Members = isClan ? clans.GetValueOrDefault(id).Members : null,
                    LastOnline = lastOnline,
                    IdleDays = lastOnline is > 0 ? (int)((now - lastOnline.Value) / 86_400) : null,
                });
            }
            if (page.Count < 100)
                break;
            after = last;
        }
        return owners.OrderByDescending(owner => owner.Pieces).ThenByDescending(owner => owner.Objects).ToList();
    }

    /// <summary>Owners whose last visit (a clan's: its most recent member's) is older than the given days, and owners deleted since.</summary>
    public async Task<IReadOnlyList<BuildingOwner>> AbandonedAsync(int days, CancellationToken ct = default) =>
        (await BuildingOwnersAsync(ct))
        .Where(owner => owner.OwnerId > 0 && (owner.Kind == "orphan" || owner.IdleDays is null && owner.Kind == "clan" || owner.IdleDays >= days))
        .ToList();

    /// <summary>Building pieces counted on a grid, for the map. One map at a time: Siptah's coordinates are far from the Exiled Lands'.</summary>
    public async Task<IReadOnlyList<HeatCell>> HeatmapAsync(bool siptah, int cell = 7000, long? ownerId = null, CancellationToken ct = default)
    {
        var region = siptah ? "p.x > 800000 OR p.y > 800000" : "p.x BETWEEN -500000 AND 600000 AND p.y BETWEEN -500000 AND 600000";
        var owner = ownerId is { } o ? $" AND b.owner_id = {Id(o)}" : " AND b.owner_id > 0";
        var rows = await RowsAsync(["gx", "gy", "n"],
            // CAST rounds toward zero; shifting by a whole number of cells first makes it a floor for any coordinate on either map.
            $"FROM (SELECT CAST((p.x + {cell * 1000L}) / {cell} AS INTEGER) - 1000 AS gx, CAST((p.y + {cell * 1000L}) / {cell} AS INTEGER) - 1000 AS gy, COUNT(*) AS n " +
            $"FROM buildings b JOIN actor_position p ON p.id = b.object_id WHERE ({region}){owner} GROUP BY gx, gy) ORDER BY n DESC", 300, ct: ct);
        return rows.Select(row => new HeatCell((Num.Long(row[0]) + 0.5) * cell, (Num.Long(row[1]) + 0.5) * cell, (int)Num.Long(row[2]))).ToList();
    }

    // ---------- raid log ----------

    public async Task<IReadOnlyList<RaidEvent>> RaidLogAsync(string? filter, bool raidsOnly, int offset, int limit, CancellationToken ct = default)
    {
        var where = new List<string>();
        if (!string.IsNullOrWhiteSpace(filter))
        {
            var text = $"lower({Text(filter.Trim())})";
            where.Add($"(instr(lower(IFNULL(causerName,'')), {text}) > 0 OR instr(lower(IFNULL(ownerName,'')), {text}) > 0 OR " +
                      $"instr(lower(IFNULL(causerGuildName,'')), {text}) > 0 OR instr(lower(IFNULL(ownerGuildName,'')), {text}) > 0 OR " +
                      $"instr(lower(IFNULL(objectName,'')), {text}) > 0)");
        }
        if (raidsOnly)
            where.Add("IFNULL(causerName,'') <> '' AND IFNULL(ownerName,'') <> '' AND IFNULL(causerGuildName,'') <> IFNULL(ownerGuildName,'')");
        var clause = where.Count > 0 ? "WHERE " + string.Join(" AND ", where) + " " : "";
        var rows = await RowsAsync(["worldTime", "eventType", "objectName", "x", "y", "causerName", "causerGuildName", "ownerName", "ownerGuildName", "z"],
            $"FROM game_events {clause}ORDER BY worldTime DESC", 40, Math.Clamp(limit, 1, 500), ct, Math.Max(0, offset));
        return rows.Select(row => new RaidEvent
        {
            WorldTime = Num.Long(row[0]),
            Type = (int?)Num.LongOrNull(row[1]),
            Object = row[2],
            X = Num.Double(row[3]),
            Y = Num.Double(row[4]),
            Causer = row[5],
            CauserClan = row[6],
            Owner = row[7],
            OwnerClan = row[8],
            Z = Num.Double(row[9]),
        }).ToList();
    }

    // ---------- clans ----------

    public async Task<IReadOnlyList<Clan>> ClansAsync(CancellationToken ct = default)
    {
        var rows = await RowsAsync(["g.guildId", "g.name", "g.owner", "o.char_name", "(SELECT COUNT(*) FROM characters m WHERE m.guild = g.guildId)"],
            "FROM guilds g LEFT JOIN characters o ON o.id = g.owner ORDER BY g.guildId", 80, ct: ct);
        var pieces = new Dictionary<long, int>();
        foreach (var chunk in rows.Select(row => Num.Long(row[0])).Chunk(200))
            foreach (var row in await RowsAsync(["b.owner_id", "COUNT(*)"],
                         $"FROM buildings b JOIN building_instances i ON i.object_id = b.object_id WHERE b.owner_id IN ({string.Join(",", chunk.Select(Id))}) GROUP BY b.owner_id",
                         200, ct: ct))
                pieces[Num.Long(row[0])] = (int)Num.Long(row[1]);
        return rows.Select(row => new Clan(Num.Long(row[0]), row[1].Length > 0 ? row[1] : "(unnamed)", Num.Long(row[2]),
                row[3].Length > 0 ? row[3] : $"#{row[2]}", (int)Num.Long(row[4]), pieces.GetValueOrDefault(Num.Long(row[0]))))
            .OrderByDescending(clan => clan.Members).ThenByDescending(clan => clan.Pieces).ToList();
    }

    public async Task<ActionResult> RenameClanAsync(long clanId, string name, CancellationToken ct = default)
    {
        name = name.Trim();
        if (name.Length is 0 or > 64)
            return ActionResult.Failed("A clan name is 1 to 64 characters.");
        if (await NativeAsync("Edits", $"renameclan {Id(clanId)} {name}", ct) is { } native)
        {
            if (!native.Ok)
                return native;
            await ExecuteSqlAsync($"UPDATE guilds SET name = {Text(name)} WHERE guildId = {Id(clanId)}", ct);
            var saved = await RowAsync(["name"], $"FROM guilds WHERE guildId = {Id(clanId)}", ct);
            return saved?[0] == name
                ? ActionResult.Done($"Renamed the clan to \"{name}\" in the running game and the database. Members see it now.")
                : ActionResult.Failed("Renamed in the running game, but the database didn't take the new name: it reverts at the next restart.");
        }
        await ExecuteSqlAsync($"UPDATE guilds SET name = {Text(name)} WHERE guildId = {Id(clanId)}", ct);
        var after = await RowAsync(["name"], $"FROM guilds WHERE guildId = {Id(clanId)}", ct);
        return after?[0] == name
            ? ActionResult.Done($"Renamed the clan to \"{name}\". Members see it after the server restarts.")
            : ActionResult.Failed("The database didn't take the new name.");
    }

    public async Task<ActionResult> SetClanOwnerAsync(long clanId, long characterId, CancellationToken ct = default)
    {
        var member = await RowAsync(["id"], $"FROM characters WHERE id = {Id(characterId)} AND guild = {Id(clanId)}", ct);
        if (member is null)
            return ActionResult.Failed("That character isn't in the clan.");
        // The game's own promotion needs the new leader in the world, so it's live only while they're online.
        if ((await OnlinePlayersAsync(ct)).Any(player => player.CharacterId == characterId)
            && await NativeAsync("Edits", $"clanleader {Id(clanId)} {Id(characterId)}", ct) is { } native)
        {
            if (!native.Ok)
                return native;
            await ExecuteSqlAsync($"UPDATE guilds SET owner = {Id(characterId)} WHERE guildId = {Id(clanId)}", ct);
            return native;
        }
        await ExecuteSqlAsync($"UPDATE guilds SET owner = {Id(characterId)} WHERE guildId = {Id(clanId)}", ct);
        var after = await RowAsync(["owner"], $"FROM guilds WHERE guildId = {Id(clanId)}", ct);
        return after is not null && Num.Long(after[0]) == characterId
            ? ActionResult.Done("Clan owner changed. It takes effect after the server restarts.")
            : ActionResult.Failed("The database didn't take the change.");
    }

    public async Task<ActionResult> DisbandClanAsync(long clanId, CancellationToken ct = default)
    {
        await ExecuteSqlAsync($"UPDATE characters SET guild = NULL WHERE guild = {Id(clanId)}", ct);
        await ExecuteSqlAsync($"DELETE FROM guilds WHERE guildId = {Id(clanId)}", ct);
        var left = await CountAsync("COUNT(*)", $"FROM guilds WHERE guildId = {Id(clanId)}", ct);
        return left == 0
            ? ActionResult.Done("Clan disbanded; its buildings keep the clan as owner. Restart the server for it to load.")
            : ActionResult.Failed("The clan is still in the database.");
    }

    // ---------- dashboard ----------

    public async Task<Dashboard> DashboardAsync(CancellationToken ct = default)
    {
        var now = DateTimeOffset.UtcNow.ToUnixTimeSeconds();
        var row = await RowAsync(
        [
            "(SELECT COUNT(*) FROM characters)", "(SELECT COUNT(*) FROM characters WHERE isAlive)", "(SELECT COUNT(*) FROM guilds)",
            "(SELECT COUNT(*) FROM building_instances)", "(SELECT COUNT(DISTINCT owner_id) FROM buildings)",
            $"(SELECT COUNT(*) FROM characters WHERE lastTimeOnline > {now - 7 * 86_400})",
            $"(SELECT COUNT(*) FROM characters WHERE lastTimeOnline > {now - 30 * 86_400})",
        ], "", ct) ?? throw new InvalidOperationException("No answer from sql.");
        var online = (await OnlinePlayersAsync(ct)).Count;
        int bans;
        try { bans = BanListParser.Parse(await rcon.ExecuteAsync("listbans", ct)).Count; }
        catch (Exception ex) when (ex is not OperationCanceledException) { bans = 0; }
        return new Dashboard
        {
            Online = online,
            Characters = (int)Num.Long(row[0]),
            Alive = (int)Num.Long(row[1]),
            Clans = (int)Num.Long(row[2]),
            BuildingPieces = (int)Num.Long(row[3]),
            Builders = (int)Num.Long(row[4]),
            Active7 = (int)Num.Long(row[5]),
            Active30 = (int)Num.Long(row[6]),
            Bans = bans,
        };
    }

    [GeneratedRegex(@"^[A-Za-z0-9_\-]+$")]
    private static partial Regex SafeToken();

    [GeneratedRegex(@"^\d{6,}$")]
    private static partial Regex PlatformIdPattern();
}
