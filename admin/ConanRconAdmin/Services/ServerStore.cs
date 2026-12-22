using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace ConanRconAdmin.Services;

public sealed class ServerProfile
{
    public Guid Id { get; set; } = Guid.NewGuid();
    public string Name { get; set; } = "";
    public string Host { get; set; } = "";
    public int Port { get; set; } = 25575;
    /// <summary>The RCON password, encrypted for this Windows user (DPAPI); never stored in clear.</summary>
    public string ProtectedPassword { get; set; } = "";
    public string AdminCharacter { get; set; } = "";
    public string FreezeCommand { get; set; } = "";
    public string UnfreezeCommand { get; set; } = "";
    /// <summary>The server's RconMaxKarma. Hosting panels often strip it from Game.ini, which leaves Conan's 60.</summary>
    public int MaxKarma { get; set; } = ConanRconAdmin.Core.Rcon.RconKarma.DefaultMaxKarma;

    public ServerProfile Copy() => (ServerProfile)MemberwiseClone();
}

public sealed class AppSettings
{
    public bool CheckForUpdates { get; set; } = true;
    public string? LastSeenVersion { get; set; }
    public Guid? LastServer { get; set; }
    public int PlayerRefreshSeconds { get; set; } = 30;
    public List<string> BroadcastPresets { get; set; } = [];
}

/// <summary>
/// Servers and settings in the user's app-data folder. RCON passwords are encrypted with Windows' DPAPI for the current
/// user, so the file is useless on another account or machine; nothing is sent anywhere but the servers themselves.
/// </summary>
public sealed class ServerStore
{
    private static readonly byte[] Entropy = Encoding.UTF8.GetBytes("ConanRconAdmin.v1");
    private static readonly JsonSerializerOptions Json = new() { WriteIndented = true };
    private readonly string _folder;
    private readonly object _gate = new();

    public ServerStore(string folder)
    {
        _folder = folder;
        Directory.CreateDirectory(folder);
        Servers = Load<List<ServerProfile>>("servers.json") ?? [];
        Settings = Load<AppSettings>("settings.json") ?? new AppSettings();
    }

    public List<ServerProfile> Servers { get; }
    public AppSettings Settings { get; }

    public static string Protect(string password) =>
        Convert.ToBase64String(ProtectedData.Protect(Encoding.UTF8.GetBytes(password), Entropy, DataProtectionScope.CurrentUser));

    public static string Unprotect(string protectedPassword)
    {
        if (string.IsNullOrEmpty(protectedPassword))
            return "";
        return Encoding.UTF8.GetString(ProtectedData.Unprotect(Convert.FromBase64String(protectedPassword), Entropy, DataProtectionScope.CurrentUser));
    }

    public void Save(ServerProfile profile)
    {
        lock (_gate)
        {
            var index = Servers.FindIndex(server => server.Id == profile.Id);
            if (index >= 0)
                Servers[index] = profile;
            else
                Servers.Add(profile);
            Write("servers.json", Servers);
        }
    }

    public void Delete(Guid id)
    {
        lock (_gate)
        {
            Servers.RemoveAll(server => server.Id == id);
            Write("servers.json", Servers);
        }
    }

    public void SaveSettings()
    {
        lock (_gate)
            Write("settings.json", Settings);
    }

    private T? Load<T>(string name)
    {
        var path = Path.Combine(_folder, name);
        try { return File.Exists(path) ? JsonSerializer.Deserialize<T>(File.ReadAllText(path)) : default; }
        catch (JsonException) { return default; }
    }

    private void Write<T>(string name, T value)
    {
        var path = Path.Combine(_folder, name);
        var temp = path + ".tmp";
        File.WriteAllText(temp, JsonSerializer.Serialize(value, Json));
        File.Move(temp, path, true);
    }
}
