namespace ConanRconAdmin.Core.Admin;

public sealed record WorldPoint(double X, double Y, double Z)
{
    public bool IsSiptah => X > 800_000 || Y > 800_000;
    public override string ToString() => $"{X:0} {Y:0} {Z:0}";

    /// <summary>The in-game admin console command that takes you here: what every coordinate copy in the app puts on the clipboard.</summary>
    public string TeleportCommand => $"TeleportPlayer {X:0} {Y:0} {Z:0}";
}

/// <summary>One online player: listplayers joined with the DLL's live data (when present) and the database.</summary>
public sealed record OnlinePlayer
{
    public int Index { get; init; }
    public string CharName { get; init; } = "";
    /// <summary>The account token, name#1234: the only name <c>con</c> resolves reliably.</summary>
    public string AccountName { get; init; } = "";
    public string UserId { get; init; } = "";
    public string PlatformId { get; init; } = "";
    public string Platform { get; init; } = "";
    public long? CharacterId { get; init; }
    public long? ClanId { get; init; }
    public string? ClanName { get; init; }
    public int? Level { get; init; }
    public string? State { get; init; }
    public WorldPoint? Location { get; init; }
    /// <summary>True when the location is live from the DLL, false when it is the last saved one.</summary>
    public bool LiveLocation { get; init; }
    public bool Spawned { get; init; } = true;

    public string Label => CharacterId is { } id ? $"{CharName} ({id})" : CharName;
}

public sealed record CharacterSummary
{
    public long Id { get; init; }
    public string Name { get; init; } = "";
    public int? Level { get; init; }
    public bool? Alive { get; init; }
    public long? ClanId { get; init; }
    public string? ClanName { get; init; }
    public int? Rank { get; init; }
    public long? LastOnline { get; init; }
    public string? UserId { get; init; }
    public string? PlatformId { get; init; }
    public WorldPoint? Position { get; init; }
    public bool Online { get; set; }

    public DateTimeOffset? LastOnlineAt => LastOnline is > 0 ? DateTimeOffset.FromUnixTimeSeconds(LastOnline.Value) : null;
}

public sealed record InventoryItem(int Slot, long TemplateId, string Name, int Count, int? Durability, int? MaxDurability, long? Appearance, double? Armor = null);

public sealed record InventoryView(string Container, string Source, int? FreeSlots, IReadOnlyList<InventoryItem> Items);

public sealed record QuestTask(string Quest, string Task, int Count, bool CanAdvance);

public sealed record JourneyEntry(string Journey, string Status, int Step, int Steps, bool Unlocked, string? CurrentStep);

public sealed record OwnerInfo(long Id, string Name, string Kind, long? LastOnline);

public sealed record BuildingOwner
{
    public long OwnerId { get; init; }
    public string Name { get; init; } = "";
    public string Kind { get; init; } = "";
    public int Pieces { get; init; }
    public int Objects { get; init; }
    public int? Members { get; init; }
    public long? LastOnline { get; init; }
    public int? IdleDays { get; init; }
}

public sealed record HeatCell(double X, double Y, int Count);

public sealed record Bed(long ObjectId, string Class, WorldPoint Position, string Owner, bool Clan);

public sealed record RaidEvent
{
    public long WorldTime { get; init; }
    public int? Type { get; init; }
    public string Object { get; init; } = "";
    public double X { get; init; }
    public double Y { get; init; }
    public double Z { get; init; }
    public string Causer { get; init; } = "";
    public string CauserClan { get; init; } = "";
    public string Owner { get; init; } = "";
    public string OwnerClan { get; init; } = "";

    public DateTimeOffset? At => WorldTime > 1_000_000_000 ? DateTimeOffset.FromUnixTimeSeconds(WorldTime) : null;
}

public sealed record Clan(long Id, string Name, long OwnerId, string OwnerName, int Members, int Pieces);

public sealed record BanEntry(string PlatformId, string? CharacterName);

public sealed record Dashboard
{
    public int Online { get; init; }
    public int Characters { get; init; }
    public int Alive { get; init; }
    public int Clans { get; init; }
    public int BuildingPieces { get; init; }
    public int Builders { get; init; }
    public int Active7 { get; init; }
    public int Active30 { get; init; }
    public int Bans { get; init; }
}

public sealed record FeatureState(string Name, string State, string? Detail, IReadOnlyDictionary<string, long> Counters);

public sealed record DllStatus
{
    public string Version { get; init; } = "";
    public long UptimeSeconds { get; init; }
    public bool RuntimeEnabled { get; init; }
    public IReadOnlyDictionary<string, bool> Groups { get; init; } = new Dictionary<string, bool>();
    public IReadOnlyList<FeatureState> Features { get; init; } = [];
    public string Text { get; init; } = "";
    /// <summary>The DLL is installed but its RCON commands are switched off ([RconCommands] Enabled=false).</summary>
    public bool CommandsOff { get; init; }

    public bool Group(string name) => Groups.TryGetValue(name, out var on) && on;
}

/// <summary>The outcome of an action, shown to the admin as is.</summary>
public sealed record ActionResult(bool Ok, string Message, string? Raw = null)
{
    public static ActionResult Done(string message, string? raw = null) => new(true, message, raw);
    public static ActionResult Failed(string message, string? raw = null) => new(false, message, raw);
}

/// <summary>One item type summed over every container of an owner.</summary>
public sealed record ContainerTotal(long TemplateId, string Name, long Count, int Stacks);
public sealed record ContainerItem(long TemplateId, string Name, int Count, string Compartment);
/// <summary>One placeable (chest, vault, crafting station...) and what is in it, read live.</summary>
public sealed record ContainerContents(string Kind, long TemplateId, WorldPoint? Location, IReadOnlyList<ContainerItem> Items)
{
    public string Name => TemplateId > 0 && ItemCatalog.Find(TemplateId) is { } item ? item.Name : Kind.Replace('_', ' ');
    public long Count => Items.Sum(i => (long)i.Count);
}
/// <summary>A <c>cpsi containers</c> job: still scanning, counting, or done with totals and each container.</summary>
/// <param name="Job">The DLL's job, to ask for the per-container list (<see cref="ServerAdmin.ContainerListAsync"/>).</param>
public sealed record ContainerReport(long OwnerId, bool Done, bool Scanning, double Scanned, int Containers, int Read, long Stacks,
    int Gone, IReadOnlyList<ContainerTotal> Totals, IReadOnlyList<ContainerContents> List, string? Error, int Job = 0,
    IReadOnlyList<ClanFollower>? Followers = null, string? FollowerError = null);

/// <summary>
/// A character's whole inventory: backpack, equipment (the slot is the game's equip location, 3 head .. 7 feet) and
/// hotbar. Live from the DLL in one command when they're online, else as last saved (no counts, armor or durability).
/// </summary>
public sealed record LoadoutView(string Source, IReadOnlyList<InventoryItem> Backpack, IReadOnlyList<InventoryItem> Equipment,
    IReadOnlyList<InventoryItem> Hotbar, int? BackpackFree, int? HotbarSize)
{
    public bool Live => Source == "live";
}

/// <summary>
/// A character's live sheet from the DLL (<c>cpsi character</c>): every int and float stat by the game's own enum name,
/// and the game's combat numbers (GetArmor, GetBonusDamageMelee, ...). The attribute names map as the game's
/// BP_AttributeSystem lists them: Might = Strength, Athleticism = Agility, Health = Vitality, Leadership = Authority,
/// Stamina = Grit, Encumbrance = Expertise; Summoning, Abberation and Scourge are the corrupted Authority, Vitality and
/// Strength points (stats 28, 29, 30).
/// </summary>
/// <param name="Live">False for a sheet read from the database (the character is offline): only the saved stats, no combat numbers.</param>
/// <param name="ChosenPerks">The 10/20 perks chosen (saved rows such as Strength_10a); null when they couldn't be read.</param>
public sealed record CharacterSheet(IReadOnlyDictionary<string, long> Ints, IReadOnlyDictionary<string, double> Floats,
    IReadOnlyDictionary<string, double> Combat, bool Live = true, IReadOnlyList<string>? ChosenPerks = null)
{
    public bool Has(string name) => Ints.ContainsKey(name) || Floats.ContainsKey(name);

    public long Int(string name) => Ints.GetValueOrDefault(name);
    public double Float(string name) => Floats.GetValueOrDefault(name);
    public double? CombatValue(string name) => Combat.TryGetValue(name, out var value) ? value : null;

    public static readonly (string Name, string Stat, string? Corrupted)[] Attributes =
    [
        ("Strength", "AttributeMight", "AttributeScourge"), ("Agility", "AttributeAthleticism", null),
        ("Vitality", "AttributeHealth", "AttributeAbberation"), ("Authority", "AttributeLeadership", "AttributeSummoning"),
        ("Grit", "AttributeStamina", null), ("Expertise", "AttributeEncumbrance", null)
    ];

    /// <summary>Permanent corruption from corrupted attribute points: 2.5% a point, at most 50% (the site's estimate).</summary>
    public double CorruptionPercent => Math.Min(50, (Int("AttributeScourge") + Int("AttributeAbberation") + Int("AttributeSummoning")) * 2.5);
}

/// <summary>A clan's (or character's) thrall, pet or mount, found live by the DLL with its containers.</summary>
/// <param name="Type">The thrall row (ThrallInfo), when the follower has one.</param>
/// <param name="Category">Thrall, Pet or Mount.</param>
public sealed record ClanFollower(string Category, string Kind, string Type, string Name, WorldPoint? Location);

