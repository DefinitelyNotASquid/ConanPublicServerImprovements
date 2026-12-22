# Server tuning notes

What we changed on our own Conan Exiles server to keep it running smoothly, and what each change did. These notes are separate from the DLL: they're plain config, and you can use them
with or without it.

We say plainly what was **measured** and what was **not measured**. Most server-tuning advice online doesn't, and a
lot of it is guesswork. Servers differ in hardware and player count, so test each change on your own.

## Before you edit anything

**Edit the ini files only while the server is stopped.** The game rewrites `Engine.ini`, `Game.ini` and
`ServerSettings.ini` when it shuts down, so changes made while it runs are lost at the next restart. We had a log
setting vanish this way.

If your host's panel has its own settings page for these files, changes there may overwrite your hand edits. Check
after each restart that your sections are still there.

## Running two servers behind one router

A second server behind the same public IP (a test server, say) needs **its own game port, raw UDP port and query
port**. If it uses the same query port as the live one, both announce the same address to Steam, and the live server
can disappear from the in-game server list. We hit this ourselves: our test server had the default ports, and our live
server dropped out of the list until the test server was stopped.

For example, live uses `-Port=7777 -QueryPort=27015` (raw UDP is the game port + 1, so 7778). The test server uses
`-Port=7787 -QueryPort=27025` (raw UDP 7788). Forward each server's own ports to its own machine.

## Log trimming (measured: about 75% less log)

The game logs a huge amount at Error level that nobody reads. On one busy evening it wrote 33 MB (219,000 lines) in
about 3 hours, and 71% of the lines were `ItemInventory`. In `ConanSandbox\Saved\Config\WindowsServer\Engine.ini`:

```ini
[Core.Log]
ItemInventory=Fatal
LogCharacterMovement=Fatal
LogNetPlayerMovement=Error
LogIrisReferences=Error
LogIrisRpc=Fatal
LogScript=Error
LogSerialization=Error
LogNavigationDirtyArea=Error
LogAnimation=Error
LogDataTable=Error
Streaming=Warning
GUI=Warning
LogBlueprintUserMessages=Warning
LogConfig=Warning
```

- **Result (measured):** about 1.6 MB/h down to 0.4 MB/h. Our daily logs are now about 2 to 3.5 MB. We measured no
  change in server FPS or lag; this is about disk use and making the log readable.
- `Fatal` hides real errors in those categories too. If you're chasing an inventory bug, take it out for a while.
- Don't set categories to `none`: it isn't a valid level. Don't add a `global=` line either.
- Leave `ChatWindow` alone if any tool of yours reads chat from the log.

## Windows event log size (not measured)

The game also writes to the Windows Application event log, about 18,400 events an hour on ours, which overwrote the
log's whole history in about 2 hours. We raised its maximum size to 1 GB (circular), which we estimate holds about
100 hours. In an Administrator prompt:

```
wevtutil sl Application /ms:1073741824
```

You can only do this on a machine you control, not on most rented hosts.

## Per-player bandwidth (measured: fixed our saturation)

On busy nights our log showed hundreds of `Network saturated` warnings a day, in bursts of about 30 seconds.
`Dropped packets due to congestion in the voicechannel` came in the same bursts, so busy voice chat was our
main suspect, and players reported lag and rubber-banding at those times. We raised the per-player limit in
`Engine.ini`:

```ini
[/Script/OnlineSubsystemUtils.IpNetDriver]
MaxClientRate=600000
MaxInternetClientRate=600000
```

- **Result (measured):** the saturation warnings and the voice-channel packet drops stopped, along with the lag and
  rubber-banding they came with.
- Unreal treats these as bytes per second, so 600000 is a ceiling of about 4.8 Mbit/s per player. Make sure your
  upload can cover your player count at peak.
- Turning voice chat off (`serverVoiceChat=0`) is the other option. We didn't use it.

## Restarts and shutdown

- **Daily restart** at a quiet hour, with warnings at 10, 5, 3 and 1 minutes and an update check. We have no
  before/after numbers for this; it's general practice.
- **Give shutdown time to finish (measured on several nights).** Saving and cleaning up the world can take over 100
  seconds on a big map. Our restart script used to force-stop the game after 120 seconds, which happened on several
  nights; we raised it to 240 seconds. A forced stop risks losing the last changes.

## Logs and backups the game already keeps

- **Log rotation:** the game keeps its own old logs (we believe 10 files or 5 days by default). A
  `[LogFiles] MaxLogFilesOnDisk` setting we tried was lost at restart because it was added while the server ran.
- **Database backups:** the game backs up `game_0.db` about every 5 minutes, in 38 slots, so about 3 hours of history.
  That's not enough on its own: keep copies somewhere else as well.

## What we didn't change

These are often recommended, but we left them at their defaults and saw no need to change them: `NetServerMaxTickRate`
(the server runs at its own 30 ticks), `ConfiguredInternetSpeed`, `MaxAllowedPing`, `BuildingPreloadRadius` and the
NPC spawn multiplier. We use no special launch arguments besides the ports, and no Windows network, power-plan or
process-priority tweaks.
