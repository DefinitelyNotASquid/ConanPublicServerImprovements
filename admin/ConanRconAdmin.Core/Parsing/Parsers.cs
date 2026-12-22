using System.Globalization;
using System.Text;
using System.Text.RegularExpressions;

namespace ConanRconAdmin.Core.Parsing;

/// <summary>
/// The table the RCON <c>sql</c> command prints: a header line of right-aligned column names ending in " |", then one
/// line per row, "#n value | value |". Text that may hold '|', quotes or anything beyond ASCII is selected through
/// hex() and decoded with <see cref="Hex.Text"/>: RCON replaces non-ASCII characters with '?'.
/// </summary>
public sealed class SqlTable
{
    public required IReadOnlyList<string> Columns { get; init; }
    public required IReadOnlyList<string[]> Rows { get; init; }

    /// <summary>The raw reply, kept for errors.</summary>
    public required string Raw { get; init; }

    private static readonly Regex RowPrefix = new(@"^#(\d+)\s?", RegexOptions.Compiled);

    public static SqlTable Parse(string raw)
    {
        var lines = raw.Replace("\r", "").Split('\n', StringSplitOptions.RemoveEmptyEntries);
        // A query with no rows (and any write) answers "Successfully executed: sql ...".
        if (lines.Length == 0 || lines[0].StartsWith("Successfully executed", StringComparison.OrdinalIgnoreCase))
            return new SqlTable { Columns = [], Rows = [], Raw = raw };
        if (!lines[0].TrimEnd().EndsWith('|'))
            throw new SqlException(raw.Trim());
        var columns = Split(lines[0]);
        var rows = new List<string[]>();
        foreach (var line in lines.Skip(1))
        {
            var match = RowPrefix.Match(line);
            if (!match.Success)
                continue;
            var values = Split(line[match.Length..]);
            if (values.Length == columns.Length)
                rows.Add(values);
        }
        return new SqlTable { Columns = columns, Rows = rows, Raw = raw };
    }

    private static string[] Split(string line)
    {
        var parts = line.TrimEnd().TrimEnd('|').Split('|');
        return parts.Select(part => part.Trim()).ToArray();
    }
}

public sealed class SqlException(string message) : Exception(message);

public static class Hex
{
    /// <summary>Decodes a hex() column back to UTF-8 text; empty or "NULL" gives "".</summary>
    public static string Text(string? hex)
    {
        if (string.IsNullOrEmpty(hex) || hex.Length % 2 != 0)
            return string.Empty;
        try { return Encoding.UTF8.GetString(Convert.FromHexString(hex)); }
        catch (FormatException) { return string.Empty; }
    }
}

public static class Num
{
    public static long Long(string? text) =>
        long.TryParse(text, NumberStyles.Integer, CultureInfo.InvariantCulture, out var value) ? value : 0;

    public static long? LongOrNull(string? text) =>
        long.TryParse(text, NumberStyles.Integer, CultureInfo.InvariantCulture, out var value) ? value : null;

    public static double Double(string? text) =>
        double.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out var value) ? value : 0;

    public static string Text(long value) => value.ToString(CultureInfo.InvariantCulture);

    public static string Text(double value) => value.ToString("0", CultureInfo.InvariantCulture);
}

public sealed record ListedPlayer(int Index, string CharName, string AccountName, string UserId, string PlatformId, string Platform);

/// <summary>Conan's built-in listplayers: "Idx | Char name | Player name | User ID | Platform ID | Platform Name".</summary>
public static class ListPlayersParser
{
    public static IReadOnlyList<ListedPlayer> Parse(string raw)
    {
        var players = new List<ListedPlayer>();
        var recognized = false;
        foreach (var line in raw.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
        {
            if (line.StartsWith("No players", StringComparison.OrdinalIgnoreCase))
            {
                recognized = true;
                continue;
            }
            if (line.All(c => c is '-' or '+' or '|' or ' ' or '='))
                continue;
            var columns = line.Split('|', StringSplitOptions.TrimEntries).ToList();
            if (columns.Count > 0 && columns[0].Length == 0)
                columns.RemoveAt(0);
            if (columns.Count > 0 && columns[^1].Length == 0)
                columns.RemoveAt(columns.Count - 1);
            if (columns.Count >= 4 && columns[1].Equals("Char name", StringComparison.OrdinalIgnoreCase))
            {
                recognized = true;
                continue;
            }
            if (columns.Count < 5 || !int.TryParse(columns[0], NumberStyles.None, CultureInfo.InvariantCulture, out var index))
                throw new FormatException("The listplayers reply was not recognized: " + line);
            players.Add(new ListedPlayer(index, columns[1], columns[2], columns[3], columns[4], columns.Count > 5 ? columns[5] : ""));
            recognized = true;
        }
        if (!recognized)
            throw new FormatException("The listplayers reply was not recognized.");
        return players;
    }
}

/// <summary>Ban list lines: the platform IDs (Steam IDs and the like) the server holds.</summary>
public static class BanListParser
{
    private static readonly Regex Id = new(@"\b\d{6,}\b", RegexOptions.Compiled);

    public static IReadOnlyList<string> Parse(string raw) =>
        raw.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)
            .Select(line => Id.Match(line))
            .Where(match => match.Success)
            .Select(match => match.Value)
            .Distinct()
            .ToList();
}
