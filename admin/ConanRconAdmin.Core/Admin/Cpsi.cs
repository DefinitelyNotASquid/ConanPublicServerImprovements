using System.Text;
using System.Text.Json.Nodes;
using ConanRconAdmin.Core.Rcon;

namespace ConanRconAdmin.Core.Admin;

/// <summary>A <c>cpsi json</c> reply: ok, the plain text, and structured data for list commands.</summary>
public sealed record CpsiReply(bool Ok, string Text, JsonObject? Data, bool Off = false);

/// <summary>
/// The ConanPublicServerImprovements DLL's RCON commands. <c>cpsi json ...</c> answers with one JSON object; long
/// answers come in parts ({"id","parts","chunk"}) fetched with <c>cpsi json part id n</c> and joined.
/// </summary>
public sealed class Cpsi(RconSession rcon)
{
    public async Task<CpsiReply?> JsonAsync(string command, CancellationToken ct = default)
    {
        var raw = (await rcon.ExecuteAsync("cpsi json " + command, ct)).Trim();
        if (!raw.StartsWith('{'))
            return null; // no DLL (Conan answers "Couldn't find the command")
        var node = JsonNode.Parse(raw)!.AsObject();
        if (node["parts"] is not null && node["chunk"] is not null)
        {
            var id = node["id"]!.GetValue<string>();
            var parts = node["parts"]!.GetValue<int>();
            var whole = new StringBuilder(node["chunk"]!.GetValue<string>());
            for (var part = 1; part < parts; part++)
            {
                var next = JsonNode.Parse((await rcon.ExecuteAsync($"cpsi json part {id} {part}", ct)).Trim())!.AsObject();
                if (next["chunk"] is null)
                    throw new InvalidOperationException("The server lost part of a long reply; try again.");
                whole.Append(next["chunk"]!.GetValue<string>());
            }
            node = JsonNode.Parse(whole.ToString())!.AsObject();
        }
        return new CpsiReply(
            node["ok"]?.GetValue<bool>() == true,
            node["text"]?.GetValue<string>() ?? "",
            node["data"] as JsonObject,
            node["off"]?.GetValue<bool>() == true);
    }

    /// <summary>Runs a command and returns its text, as an action result.</summary>
    public async Task<ActionResult> RunAsync(string command, CancellationToken ct = default)
    {
        var reply = await JsonAsync(command, ct);
        if (reply is null)
            return ActionResult.Failed("This server doesn't have the ConanPublicServerImprovements DLL.");
        return new ActionResult(reply.Ok, reply.Text);
    }

    public async Task<DllStatus?> StatusAsync(CancellationToken ct = default)
    {
        var reply = await JsonAsync("status", ct);
        if (reply is null)
            return null;
        if (reply.Off || reply.Data is null)
            return new DllStatus { Text = reply.Text, CommandsOff = reply.Off };
        var data = reply.Data;
        return new DllStatus
        {
            Version = data["version"]?.GetValue<string>() ?? "",
            UptimeSeconds = data["uptimeSeconds"]?.GetValue<long>() ?? 0,
            RuntimeEnabled = data["runtimeEnabled"]?.GetValue<bool>() ?? false,
            Groups = (data["groups"] as JsonObject)?.ToDictionary(pair => pair.Key, pair => pair.Value?.GetValue<bool>() == true)
                     ?? new Dictionary<string, bool>(),
            Features = (data["features"] as JsonArray ?? []).OfType<JsonObject>().Select(feature => new FeatureState(
                feature["name"]?.GetValue<string>() ?? "",
                feature["state"]?.GetValue<string>() ?? "",
                feature["detail"]?.GetValue<string>() is { Length: > 0 } detail ? detail : null,
                (feature["counters"] as JsonObject)?.ToDictionary(pair => pair.Key, pair => pair.Value?.GetValue<long>() ?? 0)
                ?? new Dictionary<string, long>())).ToList(),
            Text = reply.Text,
        };
    }
}
