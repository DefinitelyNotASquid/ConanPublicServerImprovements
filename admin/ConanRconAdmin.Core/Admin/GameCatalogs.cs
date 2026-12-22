using System.Buffers.Binary;
using System.Text;
using System.Text.Json;

namespace ConanRconAdmin.Core.Admin;

/// <summary>An attribute perk, from the game's perk table (as the Drunkard's Blade site extracts it).</summary>
/// <param name="Id">The game's perk row, e.g. Strength_10a. 10 and 20 have an a/b choice; 5 and 15 come free.</param>
/// <param name="Attribute">The game's attribute name: Strength, Agility, Vitality, Leadership, Grit, Resourcefulness.</param>
public sealed record PerkInfo(string Id, string Name, string Description, string? Icon, string Attribute, int Threshold, bool Corrupted)
{
    public string? IconUrl => Icon is null ? null : $"perks/{Icon}";
}

/// <summary>A thrall row (ThrallInfo's row name) with its in-game name, profession and tier.</summary>
public sealed record ThrallInfo(string RowId, string Name, string? Profession, int? Tier, string? Faction);

public static class PerkCatalog
{
    private static readonly Lazy<IReadOnlyList<PerkInfo>> Perks = new(() =>
    {
        using var stream = typeof(PerkCatalog).Assembly.GetManifestResourceStream("perks.json")
                           ?? throw new InvalidOperationException("perks.json is missing.");
        return JsonSerializer.Deserialize<List<PerkInfo>>(stream, new JsonSerializerOptions(JsonSerializerDefaults.Web)) ?? [];
    });

    public static IReadOnlyList<PerkInfo> All => Perks.Value;

    /// <summary>The game's perk-table name for one of the attributes as players know it.</summary>
    public static string GameAttribute(string attribute) => attribute switch
    {
        "Authority" => "Leadership", "Expertise" => "Resourcefulness", _ => attribute
    };

    /// <summary>
    /// The perks a character has for an attribute: the site's rule. Normal perks need the points and must sit above the
    /// corrupted points (corruption replaces them); 10 and 20 only when chosen. Corrupted perks need the corrupted points.
    /// </summary>
    public static IEnumerable<PerkInfo> Held(string attribute, long points, long corrupted, IReadOnlyCollection<string> chosen)
    {
        var key = GameAttribute(attribute);
        return All.Where(perk => perk.Attribute == key && perk.Threshold <= (perk.Corrupted ? corrupted : points)
                                 && (perk.Corrupted || perk.Threshold > corrupted && (perk.Threshold is 5 or 15 || chosen.Contains(perk.Id))))
            .OrderBy(perk => perk.Threshold).ThenBy(perk => perk.Corrupted);
    }
}

public static class ThrallCatalog
{
    private static readonly Lazy<IReadOnlyDictionary<string, ThrallInfo>> Thralls = new(() =>
    {
        using var stream = typeof(ThrallCatalog).Assembly.GetManifestResourceStream("thralls.json")
                           ?? throw new InvalidOperationException("thralls.json is missing.");
        var rows = JsonSerializer.Deserialize<Dictionary<string, JsonElement>>(stream) ?? [];
        return rows.ToDictionary(pair => pair.Key, pair => new ThrallInfo(pair.Key,
            pair.Value.GetProperty("name").GetString() ?? pair.Key,
            pair.Value.TryGetProperty("profession", out var p) && p.ValueKind == JsonValueKind.String ? p.GetString() : null,
            pair.Value.TryGetProperty("tier", out var t) && t.ValueKind == JsonValueKind.Number ? t.GetInt32() : null,
            pair.Value.TryGetProperty("faction", out var f) && f.ValueKind == JsonValueKind.String ? f.GetString() : null));
    });

    public static ThrallInfo? Find(string? rowId) => rowId is null ? null : Thralls.Value.GetValueOrDefault(rowId);

    /// <summary>A readable name for a follower: the thrall table's, else the row or class name with its underscores spaced.</summary>
    public static string DisplayName(string? rowId, string kind)
    {
        if (Find(rowId) is { } thrall)
            return thrall.Tier is { } tier ? $"{thrall.Name} (T{tier} {thrall.Profession})".Replace(" )", ")") : thrall.Name;
        var raw = string.IsNullOrEmpty(rowId) || rowId == "None" ? kind : rowId;
        foreach (var prefix in new[] { "NPC_", "BP_NPC_", "Wildlife_" })
            if (raw.StartsWith(prefix, StringComparison.Ordinal))
                raw = raw[prefix.Length..];
        return raw.Replace('_', ' ').Trim();
    }
}

/// <summary>The saved list of a character's chosen 10/20 perks (properties BP_PerkSystemComponent_C.ChosenBranchedPerks).</summary>
public static class ChosenPerksDecoder
{
    public static IReadOnlyList<string> Decode(ReadOnlySpan<byte> data)
    {
        if (data.Length < 16 || BinaryPrimitives.ReadInt32LittleEndian(data) != 524
            || BinaryPrimitives.ReadInt32LittleEndian(data[4..]) is < 1017 or > 1018
            || BinaryPrimitives.ReadInt32LittleEndian(data[8..]) != 0)
            throw new FormatException("Unsupported chosen-perks archive.");
        var count = BinaryPrimitives.ReadInt32LittleEndian(data[12..]);
        if (count is < 0 or > 128) throw new FormatException("Invalid chosen-perks count.");
        var offset = 16;
        var result = new List<string>(count);
        for (var index = 0; index < count; index++)
        {
            if (offset > data.Length - 4) throw new FormatException("Truncated perk name.");
            var length = BinaryPrimitives.ReadInt32LittleEndian(data[offset..]);
            offset += 4;
            if (length is < 1 or > 256 || offset > data.Length - length || data[offset + length - 1] != 0)
                throw new FormatException("Invalid perk name.");
            var name = Encoding.UTF8.GetString(data.Slice(offset, length - 1));
            if (string.IsNullOrWhiteSpace(name) || result.Contains(name)) throw new FormatException("Invalid perk selection.");
            result.Add(name);
            offset += length;
        }
        if (offset != data.Length) throw new FormatException("Unexpected chosen-perks data.");
        return result;
    }
}
