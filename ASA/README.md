# CosmeticsDisabler (ASA) - build 0.7.0

CosmeticsDisabler keeps applied cosmetics (structure skins and item skins, official and mod) from reaching clients,
which stops the crashes and slow base loading they cause, mostly on consoles. Skins are only ever removed from
the structure or item; the structure or item stays. Skins stay unlocked on the player's account, so they can be
applied again once the plugin is off.

Out of the box it does one thing: **console players get no skins**. `BlockStructureSkinsForConsoles`,
`BlockItemSkinsForConsoles` and `UnequipSkinItemsForConsoles` ship on. They blank skins only in the data sent to console
connections; PC players keep every skin, and nothing changes on the server's structures or items. A PC player who
crashes or lags on skins can opt in to the same treatment with `/hideskins` (off by default).

Everything that changes game data is off by default and has its own switch:

- the structure **Strip** command (`EnableStrip`; always starts as a dry run; backup first; `Restore` puts skins back),
- the per-tribe strips: admin `StripTribe` (needs `EnableStrip`) and player `/stripskins` (`EnablePlayerStrip`), both
  report first, back up, and can be undone with `Restore`,
- the item strips `StripItemsOnEntry` and `StripSavedItems` (backup first, `BackupStrippedItems`),
- the apply guard `BlockSkinApply` (refuses new skins),
- `FilterItems` (blanks the skin in item data sent to every client; the server item is untouched).

Run a new version on a test server (full live mod and plugin loadout, with a PC client and, if you can, a console client
connected) before a live map.

## What it logs

- At startup: one `Hook (...)` line per hook with `ok` or `FAILED`, then `CosmeticsDisabler 0.7.0 loaded: ...` with the
  main switches.
- One line per event, for example `blocked skin apply`, `item skin removed on load`, `held weapon: ... blanked`, or
  `skin multicast ... withheld`. At most `MaxDetailLinesPerSummary` of these lines are written
  per `SummaryInterval_Seconds`; the counters keep counting past that.
- `PC skin delay: done ...` reports the initial fill once per tracked connection.
- `CosmeticsDisabler.Status` writes the counters of the current window: what was blanked for blocked viewers
  (structures, items, mod ids, held weapons, skin change messages withheld, worn skin items unequipped), `FilterItems`,
  `BlockSkinApply`, the item strips, plus the number of known connections, `/hideskins` players and the PC skin delay
  state. The counters reset every `SummaryInterval_Seconds`.
- Strips, restores, player commands and database errors log their own lines.

Before 0.7 the plugin had investigation probes (`Probe...` switches and `LogProbeSummary`). They were used to find how
skins reach clients and are gone; those keys in an old `config.json` are ignored and named once at startup so they can
be deleted.

## Item skins: where they are removed

| Route | Switch | How |
|---|---|---|
| Transmitter, items restored by a plugin from stored data, obelisk / ARK Data, dropped or moved items | `StripItemsOnEntry` | `InitFromNetInfo`: the skin is blanked in the item data before the game builds the item |
| Items loaded from the saved map (storage, vaults, crafting stations, a player's own inventory after a restart) | `StripSavedItems` | `InventoryLoadedFromSaveGame`, then the game's own `ServerRemoveItemSkinOnly`; only when the owner's team is a player or tribe (50000 and up). A mod cosmetic is a mod id on the item with no skin class; it is cleared directly (mod id and variant set to 0) |
| A player applies a skin from the cosmetics tab | `BlockSkinApply` | `UseItemOntoItem` returns false and the player gets `BlockSkinApplyMessage` |
| Item data on its way to a client | `FilterItems` | skin blanked in the client copy only |

Things to know:

- `FilterItems` does not stop a mod cosmetic: the client still installs the mod when it receives an item that carries a mod
  cosmetic id (tested with a client that did not have the mod). Only the strip (`StripSavedItems`) clears the id.
- A weapon skin works by swapping the item's weapon class. Stripping it returns the normal weapon (a Cutlass skin on a
  sword goes back to the plain sword model). `FilterItems` cannot do that: it fixes icons and armor, but an equipped
  weapon keeps its skinned model. Use the strips for weapons.
- NPC gear keeps its skins. Patrol Thralls, pirates and other NPC items belong to NPC teams (below 50000), and
  `StripSavedItems` skips them. In tests with `StripItemsOnEntry` on, patrol Thralls spawned with their normal gear.
- Items that already carry a skin when you turn the strips on stay skinned until they are reloaded from the save or
  moved (a logout and login does not reload them). A server restart strips them.
- With backups enabled, item records go to `backups/items-<time>-entry.jsonl` or `backups/items-<time>-load.jsonl`. Saved-item
  strips wait for the file worker and recheck the item on the server thread. If the queue fills, affected items keep their skins
  and the server logs the count. On-entry strips write and flush during construction because the game chooses the item template
  in that call. The files record item IDs, item and skin classes, full skin class path, mod ID, variant, owner class and team.
  Item recovery is manual. Backup files capture the pre-change state of queued candidates. The game thread skips any target
  whose identity, owner or skin changed while the write was pending.

## Commands (console as admin, and RCON)

| Command | What it does |
|---|---|
| `CosmeticsDisabler.Scan` | counts structures with an official or custom skin (class names, skin ids); done a slice per second, the result goes to the log |
| `CosmeticsDisabler.Strip` | **dry run**: reports what would be stripped, changes nothing |
| `CosmeticsDisabler.Strip confirm` | strips structure skins. Needs `EnableStrip: true` and a finished dry run since the server started. Each batch is written by the file worker before the game thread applies it. Backups are in `ArkApi/Plugins/CosmeticsDisabler/backups/strip-<time>.jsonl`. The structures themselves stay |
| `CosmeticsDisabler.Restore [file]` | puts the skins from a backup file back (any `strip-*.jsonl`, including player and tribe strips); without a file it lists backups. Needs `EnableStrip: true`. Structures that have a skin again, or no longer exist, are skipped |
| `CosmeticsDisabler.StripTribe <tribe id> [confirm]` | without `confirm`: **report** of how many of that tribe's structures on this map have a skin (changes nothing). With `confirm` (within 10 minutes of a report that found skins; needs `EnableStrip`): removes every skin from that tribe's structures, the structures stay. Backup `backups/strip-tribe<id>-<time>.jsonl`, undo with `Restore`. No cooldown. From the console the result is also sent to the admin in chat; from RCON it goes to the log |
| `CosmeticsDisabler.ResetPlayer <EOS ID>` | forgets that player's `/hideskins` and `/showskins` choice, so the server's settings apply again from their next login |
| `CosmeticsDisabler.Status` | writes the current counters to the log and replies with a one-line summary |
| `CosmeticsDisabler.Reload` | re-reads `config.json` and logs the applied platform and PC skin delay settings on success |

A command refused because `EnableStrip` is false says so in the reply and writes a warning to the plugin log.

## Config (`ArkApi/Plugins/CosmeticsDisabler/config.json`)

| Key | Default | Meaning |
|---|---|---|
| `BlockItemSkinsForConsoles` | `true` | blank item skins and mod cosmetic ids in the item data sent to console viewers only: a console player's own items, single items they receive, the gear they see on other characters, and weapons other players hold; PC viewers keep skins; the server item keeps its skin. Hooks `ServerRequestItems`, `ClientAddActorItem` and `ReplicateActor`; needs `ReadConnectionPlatform`. See *Console viewers* below |
| `BlockStructureSkinsForConsoles` | `true` | blank structure skins (official and mod) on console connections only, and withhold skin-change messages from them; PC viewers keep skins and can still apply them. Hooks `ReplicateActor` and the structure skin multicast. See *Console viewers* below |
| `BlockSkinsForPlatforms` | `[3, 4, 5]` | connection platform values that get no skins (structures, items, skin-change messages). Measured on real consoles: `1` PC (GeForce Now too), `3` Xbox Series X, `4` Xbox Series S, `5` PS5. Example, Series S only: `[4]`. Listing `1` would hide skins from PC players. Needs `ReadConnectionPlatform` |
| `BlockSkinsForUnknownPlatforms` | `true` | what happens to a platform value that is not 1, 3, 4 or 5 and is not listed above (2, 6, unset, a new one, or unreadable): `true` = no skins, `false` = skins shown |
| `AllowSkinsForPlayers` | `[]` | players who keep seeing skins although their platform is blocked. Each entry is an EOS ID, alone for all skins, or followed by `items` (armor, weapon and outfit skins) or `structures`, e.g. `["0123456789abcdef0123456789abcdef items"]`. Applies to that player's view only. `/hideskins` and `TreatAsConsolePlayers` win over it; `FilterItems` and the strips ignore it. An entry that is not a 32-character EOS ID with an optional group is a config error |
| `UnequipSkinItemsForConsoles` | `true` | skin items worn on a character (outfit pieces from the cosmetics tab, e.g. the Dapper set) are left out of the equipped list while a console viewer's request is built, then put back at once; PC viewers untouched; same `ServerRequestItems` hook; needs `ReadConnectionPlatform` |
| `PCStructureSkinsDelay_Seconds` | `0` | PC skin delay, 0 = off (0 - 600). Shortens logins at heavily skinned bases: PC players see skinned structures plain for this many seconds after the first skinned structure reaches them, then the skins fill in gradually; structures coming into range later fill in the same way; consoles unaffected. Set it a little above your usual login time. Called `DeferStructureSkins_Seconds` before 0.7 (the old name still works) |
| `PCStructureSkinsPerSecond` | `50` | structure skins filled in per second per PC player once the delay has passed (1 - 5000). Tracks up to 128 connections and 8,192 unique structures per connection. Overflow uses normal replication. Called `ReleaseStructureSkinsPerSecond` before 0.7 (the old name still works) |
| `TreatAsConsolePlayers` | `[]` | testing only: EOS IDs whose connection is handled as a console whatever platform it reports, so the console path can be tested from a PC; leave empty on live |
| `ReadConnectionPlatform` | `true` | read `UNetConnection::ConnectionPlatform` for each viewer's connection; the platform blocking needs it. Turn off only if it ever misbehaves (every connection then counts as unknown) |
| `SummaryInterval_Seconds` | `30` | seconds between resets of the `Status` counters and of the per-event log limit (5 - 3600) |
| `MaxDetailLinesPerSummary` | `50` | cap on per-event log lines per `SummaryInterval_Seconds` (0 - 1000); 0 = counters only |
| `ScanActorsPerTick` | `20000` | actors Scan / Strip check per second (100 - 1000000) |
| `EnableStrip` | `false` | master switch for `Strip confirm`, `StripTribe confirm`, `Restore` and `StripOnMapLoad`; not needed for `/stripskins` |
| `StripMode` | `All` | `All` strips custom and official structure skins; `CustomOnly` strips custom cosmetics only |
| `AllowSkinClasses` | `[]` | skin class names never stripped (case-insensitive; names as printed by Scan) |
| `StripPerTick` | `50` | structures changed per second (1 - 1000) |
| `FilterItems` | `false` | blank item skins in the item data sent to clients; the item on the server keeps its skin |
| `FilterItemCustomData` | `false` | **experimental**: also clear the custom item data on the client copy of filtered items |
| `BackupStrippedItems` | `true` | back up eligible item skins in `backups/items-<time>-entry.jsonl` or `backups/items-<time>-load.jsonl` before removing them |
| `StripSavedItems` | `false` | remove the skin (the game's own removal call) from player- and tribe-owned items (team 50000 and up; NPC gear is skipped) as they are rebuilt from the save at map load; the item stays and a weapon returns to its normal model; changes saved data, test first |
| `StripItemsOnEntry` | `false` | blank the skin in item data before the game builds an item from saved or transferred data (plugin restores, inventory moves, drops); items already in the world are unchanged until moved |
| `BlockSkinApply` | `false` | refuse new structure skins and new item skins (applied from the cosmetics tab) that `StripMode` would strip; removing a skin is always allowed |
| `BlockSkinApplyMessage` | `""` | message sent when `BlockSkinApply` refuses a skin: to the player who tried to apply an item skin; for a structure skin to the player standing nearest the structure (within 30 m, at most once per 5 s each), because the server cannot tell who clicked; empty = silent |
| `StripOnMapLoad` | `false` | run the structure strip automatically after the map has loaded (needs `EnableStrip`) |
| `StripOnMapLoadDelay_Seconds` | `120` | wait after startup before that automatic strip (10 - 3600) |
| `StripRepeat_Minutes` | `0` | repeat the automatic strip every N minutes (0 = once); catches cells that stream in later |
| `EnablePlayerHideCommands` | `false` | players can type `/hideskins` to be handled like a console player and `/showskins` to go back (relog each time); kept by EOS ID in a file or a database (`PlayerPreferenceStorage`); only does something while `BlockItemSkinsForConsoles` or `BlockStructureSkinsForConsoles` is on. Needs a restart to switch on |
| `PlayersMayUnblock` | `None` | what players on a blocked platform may turn back on for themselves with `/showskins`: `None`, `Items` (armor, weapon and outfit skins), `Structures` or `All`. Needs `EnablePlayerHideCommands`. See *Player commands* |
| `AutoReblock_Seconds` | `180` | for players who turned structure skins on: two sessions in a row shorter than this block them again (0 = off, up to 900). See *Player commands* |
| `HideSkinsCommand`, `ShowSkinsCommand` | `/hideskins`, `/showskins` | chat command names, followed in chat by nothing (all skins), `structures` or `items` (a slash and up to 30 letters, digits or underscores) |
| `EnablePlayerStrip` | `false` | any tribe member can report (`/stripskins`) and then strip (`/stripskins confirm`) the skins on their own tribe's structures on this map. Does not need `EnableStrip`. Needs a restart to switch on |
| `StripSkinsCommand` | `/stripskins` | chat command name |
| `PlayerStripCooldown_Minutes` | `30` | wait per tribe after a confirmed player strip (0 - 1440) |
| `PlayerPreferenceStorage` | `File` | where `/hideskins` choices are kept: `File` (`hidden_skins_players.json`, this server only) or `Database` (a MariaDB / MySQL table shared by the cluster) |
| `DatabaseRefresh_Seconds` | `30` | with `Database`: how often each server reads the table again (5 - 3600) |
| `Database` | see config | `Host`, `Port`, `User`, `Password`, `Name` (the schema, must exist), `Table` (created if missing; letters, digits, underscores), `Ssl` (`false` = plain connection, the usual LAN setup) |

`FilterItems`, `BlockSkinApply` and the strip all follow `StripMode` and `AllowSkinClasses`. Item mod cosmetic ids
cannot be blanked in the client copy (the net info has no field for them); with `FilterItemCustomData` on, the custom
item data is cleared instead, which may carry them. Test that on a test server first.

`BlockSkinApply` hooks `SetStructureSkin` (structures) and `UseItemOntoItem` (items). If you see "blocked skin apply" lines
at startup, the game applies saved structure skins through the same call, and the guard is covering those too.

Strip needs the structure skin class fields (`ReplicatedStructureMySkinClass`, `StructureSkinClass`), which are
not in the AsaApi headers and are read by name. On a first run, check that Scan's official/custom counts look
right (and that its sanity line `HasAppliedCustomCosmetic check` shows 0 mismatches) before any `Strip confirm`.

`config.commented.json` holds the same values with comments. A key left out of `config.json` takes the default shown
above. Keys from before 0.7 that were renamed still work and get a warning at startup; removed probe keys are
ignored. A bad config never stops the plugin from loading: at startup it runs on safe fallback settings (see
Troubleshooting), and a failed `Reload` keeps the settings it already had. Updating keeps your existing `config.json`,
so compare it with the new one: a key you already have keeps your value.

## Player commands

All three are off by default and registered at server start (switching one on or renaming it needs a restart). They are
chat commands; the player's EOS ID and tribe come from the game.

**`/hideskins` and `/showskins`** (`EnablePlayerHideCommands`). The player opts in or out of being handled like a console
player, for people who crash or lag with skins on PC. The choice is stored by EOS ID and takes effect at the next login:
connection details are cached with their engine object identity. A reused address is read again. It does nothing while both
`BlockItemSkinsForConsoles` and
`BlockStructureSkinsForConsoles` are off, and the command says so.

| Command | Result |
|---|---|
| `/hideskins` | hides all skins |
| `/hideskins structures` | hides structure skins only |
| `/hideskins items` | hides armor, weapon and outfit skins only |
| `/showskins` | shows everything again |
| `/showskins structures`, `/showskins items` | shows that group again and leaves the other as it is |

`/hideskins` replaces what was hidden before, so `/hideskins items` after `/hideskins` leaves only item skins hidden. A group
can only be hidden while its switch is on (`BlockStructureSkinsForConsoles` or `BlockItemSkinsForConsoles`).

**Players on a blocked platform** can turn skins back on for themselves with `/showskins` as far as `PlayersMayUnblock`
allows. It is `None` by default. `Items` is the sensible choice for most servers: armor, weapon and outfit skins come back
while structure skins, which crash consoles at big bases, stay blocked. `/hideskins` blocks them again.

A player who turned structure skins on could get stuck crashing at a skinned base before they can type anything. When two
sessions in a row end within `AutoReblock_Seconds` of joining, each followed by a new login within 15 minutes, the plugin
blocks structure skins for that player again before the base is sent, and tells them why once they are in. The time counts
until the server last heard from the client, not until the connection times out. The server cannot tell a crash from
quitting, so a player who quits quickly twice can be reset too and has to turn skins on again. Each server counts on its own,
and a server restart clears the count. An admin can do the same with `CosmeticsDisabler.ResetPlayer <EOS ID>`.

- `PlayerPreferenceStorage: "File"` keeps the list in `ArkApi/Plugins/CosmeticsDisabler/hidden_skins_players.json`
  (written to a temp file and renamed). If the file is there but can't be opened, it is never written over: the commands
  ask the player to try again, and the plugin tries to read it every `DatabaseRefresh_Seconds`. One server only. `CosmeticsDisabler.Reload` re-reads it.
- `PlayerPreferenceStorage: "Database"` keeps it in a MariaDB / MySQL table that every server of the cluster points at, so
  the choice follows the player to every map. The table (`eos_id`, `changed_at`, `changed_on` = the map it was set on, `choice`
  = for example `hide` or `show items`) is created on first start, and a table from an older version gets the `choice` column
  added. The schema in `Database.Name` must exist and the user needs CREATE and ALTER once, then SELECT, INSERT,
  UPDATE and DELETE. Each server reads the whole table (only opted-in players are in it) at startup and every
  `DatabaseRefresh_Seconds`; a choice made on another map is picked up by the next read, so a player who switches maps
  within that time may need one more relog. All queries run on a background thread, so the game never waits for the
  database.
  - The player is told "Saving your choice..." and then, once the database has it, to relog. If the save fails the
    change is undone and the player is told it could not be saved.
  - If the database is down, the server keeps the last list it read, logs the error (retrying every
    `DatabaseRefresh_Seconds`) and logs `working again` once it recovers. If the table was never read since startup,
    the commands ask the player to try again in a minute. Once it is read, the choices also count for players who are
    already online, for everything sent to them from then on; a relog applies them to what they had received before.
  - If the `choice` column cannot be added (no ALTER right), hiding all skins keeps working, everything else is refused, and
    the log gives the SQL line to run. The plugin picks the column up at the next read.
  - Update every server that shares the table. A server with an older version still reads it, but treats every choice as
    "hide all skins".

**`/stripskins`** (`EnablePlayerStrip`). Any tribe member (or an untribed player, for their own structures) types
`/stripskins` for a report: how many of their tribe's structures on this map have a skin, custom and official. It changes
nothing. Within 10 minutes, `/stripskins confirm` removes them. Players see the skins disappear as it runs; no relog is
needed.

- Every change is first written to `backups/strip-tribe<id>-<time>.jsonl`, and an admin can put the skins back with
  `CosmeticsDisabler.Restore <file>` (that needs `EnableStrip`). Players cannot undo it themselves.
- The structures stay. Only structures whose team equals the caller's team are looked at, `StripMode` is ignored (every
  skin kind goes, official and custom) and `AllowSkinClasses` still protects its classes.
- One run at a time on the server (a player asking during an admin run or another player's run is told to try again), and
  each tribe waits `PlayerStripCooldown_Minutes` after a confirmed strip.
- Each map is its own server process, so a tribe with bases on several maps runs it on each. Progress and results are
  sent to the player in chat and written to the log.

Admins can do the same for any tribe with `CosmeticsDisabler.StripTribe <tribe id>` (see Commands); it has no cooldown.

## Build

Shared API checkout (optional): the project finds AsaApi through the `AsaApiDir` MSBuild property (for example
set by a `Directory.Build.props` above the repo, as on the dev machine) and falls back to the
`extern\AsaApi` submodule.

1. Use the modern AsaApi SDK with `Logger/SharedLog.h` and its matching `AsaApi.lib`. Build `AsaApi.sln` for
   Release x64 to populate `out_lib\AsaApi.lib`, or set the `AsaApiImportLibrary` MSBuild property to the matching
   staged import library.
2. Open `CosmeticsDisabler.sln`, select **Release | x64**, build.
3. Output: `out\CosmeticsDisabler.dll` (plus `.dll.arkapi` for hot reload) and the ready-to-copy folder
   `out\CosmeticsDisabler\`.

vcpkg (bundled with Visual Studio) restores `fmt` and `libmariadb` automatically in manifest mode. The first build
downloads and builds `libmariadb`, so it takes a few minutes longer.

## Install

Copy the `out\CosmeticsDisabler\` folder to `ShooterGame\Binaries\Win64\ArkApi\Plugins\` on the server. It needs
no other plugin. The server needs the Visual C++ runtime that AsaApi itself requires (see the ASABinaries repo). The
MariaDB client library is linked into the DLL, so a database needs no extra files on the server.

Install the modernized AsaApi DLL with the `AsaApiLogMessage` export before loading this build. The startup line
`CosmeticsDisabler 1.4 loaded: ...` confirms initialization. When updating, compare your `config.json`
with the new one (see Config).

## What to look for

On a first install:

1. The startup log shows `CosmeticsDisabler 0.7.0 loaded` and `Hooks: ... ok` for every hook (see Troubleshooting if one
   says `FAILED`).
2. A console player near skinned structures sees them plain, and a PC player sees the skins. To see it in the log,
   run `CosmeticsDisabler.Status` while a console player is near skinned structures: `blanked for blocked viewers:
   structures` is above 0.
3. Before any strip, run `CosmeticsDisabler.Scan` and check the official/custom counts look right and the
   `HasAppliedCustomCosmetic check` line shows 0 mismatches.
4. Watch the usual server performance numbers for a day. The console blocking hooks run for every replicated actor on
   every connection; on a live map (Astraeos) the 0.6.0 build showed no hitches of its own.

To test the console path from a PC, add your EOS ID to `TreatAsConsolePlayers` on a test server and relog: skinned
structures, worn outfits, applied item skins and held mod-skinned weapons show plain, and `Status` counts them.

## Tests

`tests\logic_tests.cpp` tests the game-free logic in `src\CosmeticsLogic.h` (config parsing, counters, formatting).
It needs no game and no Windows:

```
cl /std:c++20 /EHsc /I extern\AsaApi\AsaApi\Core\Public /I src tests\logic_tests.cpp
logic_tests.exe configs\config.json --shipped
logic_tests.exe configs\config.commented.json --shipped
```

`--shipped` also checks the shipped defaults: console blocking on, PC skin delay, strips and player commands off, no
database credentials, an empty `TreatAsConsolePlayers`, and no renamed or removed keys. Point `/I` at your shared AsaApi checkout if you use one.

## Console viewers (`BlockStructureSkinsForConsoles`, `BlockItemSkinsForConsoles`, `UnequipSkinItemsForConsoles`)

Mode for "allow PC players, block consoles": PC players keep every cosmetic; console players get plain items. Nothing is
removed from the server items, so a console player who moves to PC still has their skins.

| What the console player would get | Route | What the plugin does |
|---|---|---|
| Skinned structures in range | `ReplicateActor` | skin class, id and variant blanked for console connections only, restored right after |
| A skin applied or changed while they are near | `MultiRefreshStructureSkin` / `MultiHandleSkinNetMessage` | the multicast is not sent to console connections |
| Their own inventory, and the worn gear of characters they see | `ServerRequestItems` | skin class, mod cosmetic id and variant blanked in the copy sent to them; custom data cleared with `FilterItemCustomData` |
| Outfit skins from the cosmetics tab worn on a character | `ServerRequestItems` (equipped list) | with `UnequipSkinItemsForConsoles`, skin items are left out of the equipped list for that request only |
| A single item (skin applied, picked up, moved, crafted) | `ClientAddActorItem` | same blanking as above |
| A weapon another player holds | `ReplicateActor` (`AShooterWeapon.AssociatedItemNetInfo`) | skin and mod id blanked for console connections only, restored right after |

Things to know:

- Structures: verified with real connections. PC and GeForce Now keep skins; Xbox Series X, Series S and PS5 see none,
  including skins applied while they were in range.
- Items: verified with PC players handled as consoles (`TreatAsConsolePlayers`): worn outfits, applied skins, mod shirt
  and mod sword hidden, and the test client started no mod download. A sword with a mod skin held by a PC player was not
  visible to a player handled as a console. Not yet verified with a real console.
- Hair, eyebrow and facial hair mod cosmetics are not blanked.
- A connection whose platform cannot be read is handled as a console.
- `AllowSkinsForPlayers` lets single players on a blocked platform see skins, for example a console player who asks for
  it. They download and display those skins again, with the crash risk the blocking is there to avoid. `"<EOS ID> items"`
  gives them armor, weapon and outfit skins while structure skins, the heavy part, stay hidden. After `Reload`, have the
  player relog. The log shows `AllowSkinsForPlayers: <EOS ID> ... keeps ...` once per connection. If
  `PCStructureSkinsDelay_Seconds` is on, their structure skins fill in after the delay, as on PC.
- A console player who applies a skin sees the item plain. That is intended, not a bug.
- Official skins that swap the weapon class (for example the Cutlass on a sword) stay visible: there is one weapon actor
  for everyone, so its class cannot differ per viewer. These models ship with the game; nothing is downloaded.
- The held-weapon blanking runs on every replication of a held skinned weapon (about 15 to 28 times a second per weapon
  and console viewer). It is logged once per weapon and viewer; `Status` counts every pass as `held weapons N`.
- The mod cosmetic id fields (`FItemNetInfo.CustomCosmeticModSkinReplacementID`, `...VariantID`) are read through the
  offsets cache; AsaApi's headers do not list them. They must be in the server's cache.
- Empty `TreatAsConsolePlayers` on live servers; it is for testing only.

## Troubleshooting

- **`CONFIG NOT LOADED` in the log at startup**: `config.json` could not be read (bad JSON or a bad value, the message
  names it; keys are case-sensitive, so `database` instead of `Database` counts). The plugin then runs on fallback
  settings: the console blocking switches on, everything else off (strips, player commands, PC skin delay), so a typo
  never lets skins through to consoles. Trailing commas are not allowed in the JSON. The
  error is repeated in the log every minute until `config.json` is fixed and `CosmeticsDisabler.Reload` succeeds. A failed
  Reload on a running server keeps the settings it already had.

- **Log says `Hooks: ... FAILED`:** AsaApi could not resolve that function in its offsets cache (for example after a
  game update). The other hooks still run. Update the cache as usual.
- **No counters move in `Status`:** check the startup log for `ok` on every `Hook` line, and that the matching switch is on.
- **`refused, EnableStrip is false in config.json`:** `Strip confirm`, `StripTribe confirm` and `Restore` need
  `EnableStrip: true`; set it, run `CosmeticsDisabler.Reload`, and switch it off again afterwards if you like.
- **A player still sees skins after `/hideskins`:** they need to relog. With database storage and a map change, one more
  relog after `DatabaseRefresh_Seconds` may be needed.
- **`Player preferences database: ... failed`:** check the `Database` block, that the schema exists and the user's
  rights. Choices already read keep working; the plugin retries on its own.

## Files

- `src\Main.cpp` - hooks, commands, scan, player commands, plugin entry points
- `src\CosmeticsLogic.h` - config parsing, counters, formatting, preference list, SQL text (no game types)
- `src\Database.h` - MariaDB Connector/C wrapper and background worker (only used with `PlayerPreferenceStorage: "Database"`)
- `configs\` - `config.json`, `config.commented.json`, `PluginInfo.json`
- `tests\logic_tests.cpp` - stand-alone tests
- `ArkApi/Plugins/CosmeticsDisabler/hidden_skins_players.json` - created at run time by `/hideskins` (file storage)
- `ArkApi/Plugins/CosmeticsDisabler/backups/` - created at run time: `strip-*.jsonl` (structures) and `items-*.jsonl`
- `vcpkg.json` - `fmt`, `libmariadb` (statically linked; `LICENSE-LGPL-2.1.txt` ships with the plugin)
