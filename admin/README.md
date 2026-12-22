# Conan RCON Admin

A Windows app for running a Conan Exiles dedicated server over RCON. Give it the server's address, RCON port and RCON password. It reads the players online, the game database (through Conan's `sql` RCON command) and, on servers with the ConanPublicServerImprovements DLL, the live game.

It works on any server with RCON turned on. The DLL isn't needed, but with it the app can do more, and the server checks each action and says whether it worked.

## Features

| Area | What you can do | Needs the DLL? |
|---|---|---|
| Servers | Save as many servers as you like; switch between them with the tabs at the top. Passwords are encrypted for your Windows account (DPAPI). | No |
| Overview | Players online, characters, active players, clans, building pieces, bans. With the DLL: each fix's state and the world events running. | Partly |
| Players | Live list, refreshed every 30 s. Copy any ID or the location. | No |
| Player actions | Kick, ban, whitelist, kill, summon to you, teleport you to them, teleport to coordinates, send home to one of their (or their clan's) beds, set level, freeze, message, pop-up, give items, teach feats and recipes. | Kill, teleport, send home and set level fall back to Conan's console commands, which can't confirm they worked. Messages to one player, item looks and the native freeze need the DLL. |
| Inventory | Backpack, equipment and hotbar. Without the DLL, the saved copy (no stack sizes); with it, the live one with counts, durability and looks, and you can change an item's look. | Partly |
| Quests and journeys | A player's open quest tasks and journey steps; advance a stuck task, re-spawn quest NPCs, finish a stuck step or journey. | Yes |
| Map | Exiled Lands and Isle of Siptah, with players (live with the DLL, else their last saved spot), a building heatmap, a player's beds, zoom, and a pop-out window. Right-click for coordinates and teleports. | No |
| Player finder | Every character, online or not, by name, character ID, platform ID or user ID. Edit name, level and alive; delete a character; remove their buildings; see their clan. Online characters are renamed and levelled live with the DLL's Edits group. | Live edits only |
| Buildings | Building and land-claim report per owner, with a tab for abandoned bases (owner idle for N days, or deleted). Remove an owner's buildings. The game's own world objects are listed but can't be removed. | No |
| Clans | Members, leader, pieces. Rename, change leader, disband, remove the clan's buildings. With the DLL's Edits group, renames show in game at once and an online member is promoted live. | Live edits only |
| Raid log | The game's event log of what was destroyed, by whom, and whose it was. Filter by name, or show raids only. | No |
| Bans and whitelist | Banned platform IDs with character names; ban, unban, whitelist by platform ID. | No |
| Broadcast | Conan's pop-up broadcast, or a chat line to everyone; saved presets. | Chat line: yes |
| RCON console | Any command, with history. Asks before commands that change the server. | No |
| Activity | Everything you did in this session, with the server's replies. | No |
| Settings | Light or dark theme, update check, refresh interval, what's new. | No |

## Things to know

- **The database is live.** Edits go straight into the running server's `game.db`. Without the DLL's Edits group, the app refuses character edits while that player is online, because the game would save over them; with it, they're made in the running game. Deletes always wait until the player logs off. Clan changes made only in the database (offline leader, disband) can be overwritten if the clan changes in game before the next restart. Take a copy of `game.db` before deleting anything you might want back.
- **Conan's RCON doesn't report errors.** A failed `sql` command replies the same as one that worked. The app adds a check row to every read, so a failed read shows an error rather than empty results. After each write it reads the row back.
- **Replies are cut at about 10 KB.** The app reads big tables a page at a time.
- **Bans only reach connected players.** Conan's `banplayer` does nothing for someone offline.
- **RCON karma.** Conan counts RCON use per IP address: each connection adds 5 karma, each command 1, and it drains by 1 a second. At the server's `RconMaxKarma` (60 if Game.ini doesn't set it, which is common on hosted servers) every command is refused for a while, and reconnecting then adds 300 more. The app keeps its own count and spaces its commands so it stays 10 under the limit. The status bar says when it's waiting. The count is shared by every copy of the app on the computer and kept across restarts. Other RCON tools on the same IP address still add to the server's count. If the server sets a different limit, enter it in the server's settings.
- **Freeze.** Conan has no standard freeze command. With the DLL (PlayerHelp), the app stops the character's movement in the game itself until you unfreeze them. Without it, if you set a freeze command in the server's settings, the app sends that. With an older DLL, the app holds the player in place instead: it checks where they are every second and teleports them back if they move, for as long as the app is open on that server.
- **Teleport heights.** The map has no ground heights, so a teleport from the map uses the Z you give. That's the selected player's own height by default.
- **Names.** Characters whose account name holds a double quote can't be reached with `con`, which the fallbacks need.

## Download

Each [release](https://github.com/DefinitelyNotASquid/ConanPublicServerImprovements/releases) has `ConanRconAdmin-<version>-win-x64.zip`. Unzip it anywhere and run `ConanRconAdmin.exe`. It brings its own .NET and Windows App runtimes, so nothing needs installing. Needs Windows 10 (1809) or 11, 64-bit.

## Build

Needs Windows 10 or 11 and the .NET 10 SDK with the MAUI workload (`dotnet workload install maui-windows`).

```
dotnet build admin/ConanRconAdmin.slnx -c Release
```

The tests in `ConanRconAdmin.Tests` include read-only checks against a real server. They only run when `CONAN_RCON_TEST_GAMEINI` points at that server's `Game.ini`, which holds its RCON password. Only point it at a test server.

## Privacy

The app talks to your servers and, if "Check for updates" is on, to GitHub's API to see whether a newer release exists. Nothing else leaves your PC. Servers and settings are kept in `%LOCALAPPDATA%\ConanPublicServerImprovements\io.github.definitelynotasquid.conanrconadmin\Data`.

## Credits

- Map images and item names come from Conan Exiles, © Funcom. They're included so the map and item search work offline.
- [Leaflet](https://leafletjs.com) (BSD 2-Clause, `wwwroot/lib/leaflet/LICENSE`) and [MudBlazor](https://mudblazor.com) (MIT).
- The feature list follows [PlaT's Gaming CE Enhanced RCON Admin](https://github.com/PlaTlol/PlaTs-Gaming-CE-Enhanced-RCON-Admin). This app is written separately and shares no code with it.
