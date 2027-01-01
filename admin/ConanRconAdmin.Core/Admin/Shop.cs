using System.Text.Json.Nodes;

namespace ConanRconAdmin.Core.Admin;

/// <summary>An item players buy with <c>!buy key</c>.</summary>
/// <param name="Price">Coins for one lot of <paramref name="Quantity"/> items.</param>
public sealed record ShopEntry(string Key, string Name, long TemplateId, int Quantity, long Price, bool OnSale);

/// <summary>One line of the shop's history. Coins is negative for purchases.</summary>
public sealed record EconomyEntry(string At, long CharacterId, string Kind, long Coins, string Detail);

/// <summary>The balances database: only used with Currency=account. Unsent is payments waiting for it.</summary>
public sealed record EconomyDatabase(bool Installed, bool Up, string Detail, int Unsent);

/// <summary>The DLL's shop and economy settings. <see cref="State"/> is on, off, or why the shop is closed.</summary>
public sealed record ShopState(bool Open, string State, string Currency, IReadOnlyList<ShopEntry> Items,
    IReadOnlyDictionary<string, string> Settings, EconomyDatabase? Database = null)
{
    public string Setting(string name) => Settings.GetValueOrDefault(name, "");

    public static ShopState Parse(JsonObject shop, JsonObject economy) => new(
        shop["open"]?.GetValue<bool>() == true,
        economy["state"]?.GetValue<string>() ?? "",
        shop["currency"]?.GetValue<string>() ?? "coins",
        (shop["items"] as JsonArray ?? []).OfType<JsonObject>().Select(item => new ShopEntry(
            item["key"]!.GetValue<string>(), item["name"]!.GetValue<string>(), item["templateId"]!.GetValue<long>(),
            item["quantity"]!.GetValue<int>(), item["price"]!.GetValue<long>(), item["onSale"]!.GetValue<bool>())).ToList(),
        (economy["settings"] as JsonObject ?? []).ToDictionary(pair => pair.Key, pair => pair.Value?.GetValue<string>() ?? ""),
        economy["database"] is JsonObject database // null from a DLL without account balances
            ? new EconomyDatabase(database["installed"]?.GetValue<bool>() == true, database["up"]?.GetValue<bool>() == true,
                database["detail"]?.GetValue<string>() ?? "", database["unsent"]?.GetValue<int>() ?? 0)
            : null);

    public static IReadOnlyList<EconomyEntry> ParseHistory(JsonObject data) =>
        (data["entries"] as JsonArray ?? []).OfType<JsonObject>().Select(entry => new EconomyEntry(
            entry["at"]!.GetValue<string>(), long.Parse(entry["characterId"]!.GetValue<string>()),
            entry["kind"]!.GetValue<string>(), entry["coins"]!.GetValue<long>(), entry["detail"]!.GetValue<string>())).ToList();
}
