# Conan Public Server Improvements

Fixes and optional server rules for Conan Exiles dedicated servers, in a single drop-in file (`winmm.dll`)
with a settings file. There's no installer, service or website, and it makes no network connections unless you
connect your own database for account balances.

**Supported game build:** Steam build **27518758** (December 2026). On any other build, the file does nothing
and the server runs as normal. A new release is needed after each game update.

## What it does

| Feature | Default | What it does |
|---|---|---|
| Corrupting Curse fix | On | Liu Fei's curse multiplies damage by 0.9 when it starts but by 1.1 when it clears, so every curse leaves a permanent -1% until death. It also refreshes itself forever. The clear now undoes exactly what the start did, and the self-refresh is blocked. |
| BattlEye kick guard | On | Any BattlEye kick crashes the current server build (an access violation in `UGameInstance::GetWorld`). The guard gives the game the instance it's missing, so the kick goes through safely. The player also sees why they were kicked and how to repair BattlEye. |
| Account rescue | On | After the December 2026 account conversion, a player who joined before Funcom's identity check finished is left on a new empty account and sent to character creation. Their real characters stay hidden in the database. The fix moves them back to their old account. |
| Startup building check | On | Each building runs a full stability check the first time a player comes near it after a restart, in a single frame. On a big base that freezes the whole server for 20 seconds or more. Thirty seconds after start, the DLL runs the game's own `validateallbuildings` command once, which takes 1 to 3 seconds while nobody is near. It only runs the check early and doesn't remove buildings. |
| RCON commands | On | Adds `cpsi` to the server's RCON: `cpsi status` shows what each fix has done, `cpsi players`, `cpsi inventory`, `cpsi quests`, `cpsi journeys`, `cpsi events` (sorcerer world events running and cooling down), `cpsi knows` (does a player know a feat or recipe), `cpsi character` (a player's attributes, armor and damage, live) and `cpsi containers` (everything a clan or character owns: its containers' items and its thralls, pets and mounts) look things up. Four groups that change things can each be turned off in the ini: player help (teleport, including to the ground at a map spot, message, message box, kill, freeze), quest fixes (advance a stuck quest task, finish a stuck journey step), items (give items, teach feats and recipes, change an item's look) and edits (rename a character or clan, set a level, make an online member clan leader, all in the running game; a renamed player gets a message box and is kicked 8 seconds later, after the game has saved the new name, because their own game shows it everywhere only after they rejoin). Every change is written to the log. `cpsi help` lists them all, and `cpsi json <command>` gives any of them as JSON for admin tools. |
| Chat commands | On | Players type `!transmog` (copies the transmog and dyes of the armor they wear onto untouched spares in their backpack, or one slot with `!transmog-helm` and so on), `!opencaches` (opens their Ophidian Magi's Caches, as many as fit) or `!help`. Each command can be turned off on its own, and the typed command can be hidden from chat. |
| Claim body rule | On | Player bodies in someone else's land claim last `BodySeconds`, and only each player's newest body stays. This stops raiders blocking rebuilding with their bodies. Bodies in your own or your clan's claim aren't affected. |
| Siege support rule | On | Nothing can be placed on a trebuchet, ballista or siege foundation, which stops vaults being stacked on siege engines inside bases. Siege parts and explosive jars are still allowed. |
| Battering ram fix | On | Stops an exploit that lets battering rams hit without wearing out. The ram wears normally again; nobody is kicked, and rams that already wear normally are untouched. |
| Magi cache limit | On | Mek-Kamoses sells Ophidian Magi's Caches past the backpack's slot limit, and huge stacks break inventories. Once a backpack holds `Limit` caches, the purchase is refused before anything is paid. |
| Siptah world events | On | The sorcerer world events (Grave Matters, Witch Hunt, ...) never run on the Isle of Siptah because of three data errors. This fixes them in memory and can raise how many events run at once. |
| Shop and economy | Off | Players earn money for kills and time online and spend it in a shop you fill. Money is a real item, or a balance kept in a database. See [Shop and economy](#shop-and-economy). |

Every setting is in [`ConanPublicServerImprovements.ini`](ConanPublicServerImprovements.ini), which also
describes each one.

## Install

1. Stop the server.
2. Put `winmm.dll` in `ConanSandbox\Binaries\Win64`, beside `ConanSandboxServer-Win64-Shipping.exe`.
3. Put `ConanPublicServerImprovements.ini` in `ConanSandbox\Saved\Config\WindowsServer`, beside `ServerSettings.ini`.
   Hosts usually let you edit files there, so you can change settings later without asking them. Beside the DLL
   works too, but a copy in `Saved\Config\WindowsServer` wins.
4. Edit the ini as you like, then start the server. Changes to it apply within 5 seconds, without a restart.

Only one `winmm.dll` can be installed. This replaces the standalone ConanBattlEyeFix and
ConanAccountRescueFix files, which do a subset of the same thing. Remove those first.

**Windows servers only.** It hasn't been tested under Wine.

## Shop and economy

Off until you turn it on. Players earn coins and spend them in a shop you fill. The coins are a real item, Bronze
Coins by default, so they can be traded, stored and looted.

- **Two kinds of money**, one at a time: coins (below), or a balance kept in a database (see Account balances).
- **Players type** `!shop` to see what's for sale, `!buy <key> [number]` to buy it and `!balance` to count their coins.
- **Rewards:** coins per NPC kill, per boss kill (only the killer is paid) and for time online. All start at 0. Each can
  have a chance of paying (`NpcChance`, `BossChance`, `TimeChance`, in percent), so farming isn't a sure thing.
- **Set it up** on the Shop page of Conan RCON Admin, over RCON, or in the `[Economy]` section of the ini:

```
cpsi shop add stone 10001 100 10 Stone Pile     100 stone (item 10001) for 10 coins, bought with !buy stone
cpsi shop set stone price 15                    also name, item, quantity, onsale
cpsi shop remove stone
cpsi economy                                    every setting and its value
cpsi economy set npckill 2
cpsi economy set enabled true                   opens the shop; you can fill it before this
cpsi economy give <player> <amount>
cpsi economy history [player]
cpsi economy wipe confirm                       after a full wipe: deletes balances and history
```

The history keeps 30 days (`HistoryDays`). If a purchase can't be delivered in full, the coins go back. Coins that
don't fit in a backpack wait until there's room. The shop and its history are kept in `ConanSandbox\Saved\ConanPublicServerImprovements.db`, apart from the game's own database.

### Account balances

With `Currency=account`, money is a balance on each character instead of an item, so it can't be looted, and players
can give each other some with `!pay <player> <amount>`. Put `ConanEconomyDatabase.dll` (a separate download) next to
`winmm.dll` and fill in `[Database]` in the ini. It works with SQLite, SQL Server, MySQL, MariaDB and Postgres, and
needs no drivers.

If the database can't be reached the shop pauses; rewards are kept and arrive when it's back. Purchases that were paid
for but not delivered are given back.

**After a full wipe**, run `cpsi economy wipe confirm`. The game hands out the same character IDs again, so new players
would otherwise get the old balances. It deletes this server's balances (or coins still waiting) and history; items
for sale stay.

## Check that it's working

Everything is logged to `ConanSandbox\Binaries\Win64\ConanPublicServerImprovements.log`. About 30 seconds after
start you should see:

```
ConanPublicServerImprovements 1.1.0 starting
Server build: Steam build 27518758 (CL 2203659)
Engine found and validated
Settings: Corrupting Curse fix on, BattlEye kick guard on (message on), account rescue on, ...
Corrupting Curse fix ready
Runtime active: game-thread scheduler running, original ProcessEvent preserved
Claim body rule ready (applies only while Enabled=true)
BattlEye kick guard ready
Account rescue ready: database ...
```

A new `Settings:` line is written whenever the ini changes, and a `Last hour:` line sums up what the fixes
did. If a fix's game code doesn't match what it expects, it logs `... unavailable: <reason>` and leaves that
part of the game alone. The other fixes keep working.

## Turn it off

- **Everything:** create an empty file named `ConanPublicServerImprovements.disabled` beside the DLL or in
  `Saved\Config\WindowsServer`. This takes effect live, or at the next start.
- **One fix:** set its `Enabled=false` in the ini.
- **Remove it:** stop the server and delete `winmm.dll`.

## Admin app

[Conan RCON Admin](admin/README.md) is a Windows app for running a Conan Exiles server over RCON: players online and what to do with them, a map, a player finder, the building and land-claim report, clans, the raid log, bans, broadcasts and a console. It works on any server; on one with this DLL it can do more and check that each action worked. Download `ConanRconAdmin-<version>-win-x64.zip` from the [releases](https://github.com/DefinitelyNotASquid/ConanPublicServerImprovements/releases), unzip it anywhere and run `ConanRconAdmin.exe`. Nothing needs installing.

## Server tuning

[Server tuning notes](docs/SERVER-TUNING.md): the config changes we made on our own server (log trimming, bandwidth, ports for a second server, restarts), each marked with whether we measured its effect.

## How it works

Windows loads `winmm.dll` from the game's folder before its own copy. Every winmm call the server makes is
passed on unchanged to the real `System32\winmm.dll`. The file has every function the real one has, so other
software loaded into the server, such as a host's monitoring tools, keeps working too. Then:

1. It hashes the server executable. On an unsupported build it stops here.
2. It waits 30 seconds, then finds the engine's object table and its central function dispatcher
   (`ProcessEvent`) by structure, with no fixed addresses. It checks each against several independent
   signatures. If anything is ambiguous, it hooks nothing.
3. It hooks `ProcessEvent`, plus three game functions found and checked the same way: corpse registration,
   the BattlEye kick callback, and the account conversion decision. Hooks use
   [MinHook](https://github.com/TsudaKageyu/minhook).
4. Game changes run on the game thread through the game's own functions, for example `SetLifeSpan` and
   `K2_DestroyActor` for bodies, or the game's chat and message box for notices. Account rescue deletes only
   the empty account the race created. It uses Windows' own `winsqlite3.dll` and checks that the account has no
   characters before deleting it.

It writes its log and, if you use the shop, the shop's own database and the settings you change over RCON. The
account rescue is the only part that edits the game database, as described above.

## Verify a release

Releases are built by GitHub Actions ([`.github/workflows/build.yml`](.github/workflows/build.yml)) with a
pinned compiler, and the build is reproducible. To check a DLL, build the release's tag yourself:

```powershell
.\build.ps1 -Toolchain C:\path\to\llvm-mingw-20261006-ucrt-x86_64
```

The hash it prints must match `SHA256SUMS.txt` in the release. The compiler is the
[llvm-mingw 20261006 UCRT x86_64 release](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261006).

## Licence

MIT, see [LICENSE](LICENSE). Not affiliated with or endorsed by Funcom or BattlEye.
