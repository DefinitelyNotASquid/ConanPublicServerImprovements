using System.Data.Common;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace ConanEconomyDatabase;

/// <summary>
/// What winmm.dll calls: one function that takes a JSON request and returns a JSON reply, both UTF-8. Calls wait for
/// the database, so they belong on a worker thread. A failure is {"ok":false,"code","error"}; code "down" means the
/// database couldn't be used and the same request can be sent again.
/// </summary>
public static unsafe class Exports
{
    private const int ApiVersion = 1;
    private static volatile Bank? _bank;

    [UnmanagedCallersOnly(EntryPoint = "ConanEconomyApiVersion", CallConvs = [typeof(CallConvCdecl)])]
    public static int GetApiVersion() => ApiVersion;

    [UnmanagedCallersOnly(EntryPoint = "ConanEconomyCall", CallConvs = [typeof(CallConvCdecl)])]
    public static byte* Call(byte* request, int length)
    {
        string reply;
        try { reply = Handle(Encoding.UTF8.GetString(request, length)); }
        catch (Exception) { reply = """{"ok":false,"code":"bad","error":"unexpected error"}"""; } // nothing may escape into the game
        return (byte*)Marshal.StringToCoTaskMemUTF8(reply);
    }

    [UnmanagedCallersOnly(EntryPoint = "ConanEconomyFree", CallConvs = [typeof(CallConvCdecl)])]
    public static void Free(byte* reply) => Marshal.FreeCoTaskMem((nint)reply);

    public static string Handle(string request)
    {
        var bank = _bank;
        try
        {
            var json = JsonNode.Parse(request)!.AsObject();
            string text(string name) => json[name]?.GetValue<string>() ?? "";
            long number(string name) => json[name]!.GetValue<long>();
            if (text("do") == "open")
            {
                _bank = null;
                bank = new Bank(new BankSettings(
                    text("type").ToLowerInvariant() switch
                    {
                        "sqlite" => DatabaseType.Sqlite,
                        "sqlserver" => DatabaseType.SqlServer,
                        "mysql" or "mariadb" => DatabaseType.MySql,
                        "postgres" or "postgresql" => DatabaseType.Postgres,
                        _ => throw new BankException("bad", "the database type must be sqlite, sqlserver, mysql or postgres"),
                    },
                    text("server"), text("name"), text("host"), (int)(json["port"]?.GetValue<long>() ?? 0), text("user"), text("password"), text("options")));
                var version = bank.Open();
                _bank = bank;
                return Ok(new JsonObject { ["version"] = version });
            }
            if (bank is null)
                throw new BankException("closed", "the database isn't open");
            switch (text("do"))
            {
                case "balance":
                    return Ok(new JsonObject { ["balance"] = bank.Balance(number("character")) });
                case "credit":
                    var balances = new JsonObject();
                    foreach (var (id, balance) in bank.Pay(json["items"]!.AsArray().Select(item => new Credit(
                                 item!["op"]!.GetValue<string>(), item["character"]!.GetValue<long>(), item["amount"]!.GetValue<long>(),
                                 item["kind"]!.GetValue<string>(), item["detail"]!.GetValue<string>())).ToList()))
                        balances[id.ToString()] = balance;
                    return Ok(new JsonObject { ["balances"] = balances });
                case "transfer":
                    return Ok(new JsonObject { ["balance"] = bank.Transfer(text("op"), number("from"), number("to"), number("amount"), text("fromDetail"), text("toDetail")) });
                case "buy":
                    return Ok(new JsonObject { ["balance"] = bank.Buy(text("op"), number("character"), number("amount"), text("detail")) });
                case "finish":
                    bank.Finish(text("op"), number("character"));
                    return Ok(new JsonObject());
                case "refund":
                    return Ok(new JsonObject { ["refunded"] = bank.Refund(text("op"), number("character"), text("detail")) });
                case "cancel":
                    return Ok(new JsonObject { ["happened"] = bank.Cancel(text("op"), number("character"), text("detail")) });
                case "wipe":
                    bank.Wipe();
                    return Ok(new JsonObject());
                case "unfinished":
                    return Ok(new JsonObject { ["items"] = new JsonArray(bank.Unfinished().Select(item => (JsonNode)new JsonObject
                        { ["op"] = item.Op, ["character"] = item.Character, ["amount"] = item.Amount, ["detail"] = item.Detail }).ToArray()) });
                case "history":
                    return Ok(new JsonObject { ["entries"] = new JsonArray(bank.History(number("character")).Select(entry => (JsonNode)new JsonObject
                    {
                        ["at"] = DateTimeOffset.FromUnixTimeMilliseconds(entry.AtMs).ToString("yyyy-MM-dd HH:mm:ss"),
                        ["character"] = entry.Character, ["kind"] = entry.Kind, ["amount"] = entry.Amount, ["detail"] = entry.Detail,
                    }).ToArray()) });
                case "trim":
                    return Ok(new JsonObject { ["deleted"] = bank.Trim((int)Math.Clamp(number("days"), 1, 3650)) });
                default:
                    return Failed("bad", "unknown request");
            }
        }
        catch (BankException e) { return Failed(e.Code, e.Message); }
        catch (Exception e) when (e is JsonException or NullReferenceException or FormatException or ArgumentException or KeyNotFoundException)
        {
            return Failed("bad", bank?.Describe(e) ?? "the request or the database settings aren't valid");
        }
        catch (Exception e) { return Failed("down", bank?.Describe(e) ?? e.GetType().Name); }
    }

    private static string Ok(JsonObject reply)
    {
        reply["ok"] = true;
        return reply.ToJsonString();
    }

    private static string Failed(string code, string error) =>
        new JsonObject { ["ok"] = false, ["code"] = code, ["error"] = error }.ToJsonString();
}
