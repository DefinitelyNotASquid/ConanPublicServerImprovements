using System.Text.Json;

namespace ConanRconAdmin.Core.Admin;

/// <param name="Icon">The icon's file name in the app's wwwroot/items (without ".webp"), or null.</param>
public sealed record ItemInfo(long Id, string Name, string Type, string? Icon = null)
{
    /// <summary>The icon as a URL inside the app, or the placeholder for items without one (mods).</summary>
    public string IconUrl => ItemCatalog.IconUrlFor(Icon);
}

/// <summary>Item names by template ID, from the game's item table (bundled; mods add items it won't know).</summary>
public static class ItemCatalog
{
    private static readonly Lazy<IReadOnlyDictionary<long, ItemInfo>> Items = new(Load);

    public static IReadOnlyCollection<ItemInfo> All => (IReadOnlyCollection<ItemInfo>)Items.Value.Values;

    public static string Name(long id) => Items.Value.TryGetValue(id, out var item) ? item.Name : $"Item {id}";

    public static ItemInfo? Find(long id) => Items.Value.GetValueOrDefault(id);

    /// <summary>The item's icon URL, or the placeholder for an item the catalogue doesn't know.</summary>
    public static string IconUrl(long id) => IconUrlFor(Find(id)?.Icon);

    public const string PlaceholderIcon = "items/_unknown.svg";

    internal static string IconUrlFor(string? icon) => icon is null ? PlaceholderIcon : $"items/{icon}.webp";

    public static IEnumerable<ItemInfo> Search(string text, int limit = 50)
    {
        text = text.Trim();
        if (text.Length == 0)
            return [];
        if (long.TryParse(text, out var id))
            return Find(id) is { } exact ? [exact] : [];
        return Items.Value.Values
            .Where(item => item.Name.Contains(text, StringComparison.OrdinalIgnoreCase))
            .OrderBy(item => item.Name.StartsWith(text, StringComparison.OrdinalIgnoreCase) ? 0 : 1)
            .ThenBy(item => item.Name.Length)
            .Take(limit);
    }

    private static IReadOnlyDictionary<long, ItemInfo> Load()
    {
        using var stream = typeof(ItemCatalog).Assembly.GetManifestResourceStream("items.json")
                           ?? throw new InvalidOperationException("items.json is missing.");
        var rows = JsonSerializer.Deserialize<JsonElement[]>(stream) ?? [];
        var items = new Dictionary<long, ItemInfo>();
        foreach (var row in rows)
        {
            var id = row[0].GetInt64();
            var icon = row.GetArrayLength() > 3 ? row[3].GetString() : null;
            items.TryAdd(id, new ItemInfo(id, row[1].GetString() ?? "", row[2].GetString() ?? "", icon));
        }
        return items;
    }
}
