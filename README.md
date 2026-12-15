# Leonida ammo reserves

A [VISE](https://github.com/letilav0/VISE) plugin (`ammo-capacity.asi`) that raises GTA VI's
**global** max-ammo limits. It changes the limit itself, not just the ammo you're holding,
so pickups, shops and refills all fill up to the new max, and ammo above the old limit
survives reloading a save.

Made for game version **1.0.2.1**. On any other build it logs `unsupported game build` and
changes nothing.

| Ammo | Default limit in this mod |
|---|---|
| Every gun ammo type | 1000 |
| Frag grenade, flash grenade, sticky bomb, molotov | 10 |
| Grenade launchers (Deever Tech GLR40, Hillinger Boomer, Arras Bullhead) | 50 (example ini) |

## Install

1. Build `ammo-capacity.asi` (below) or use a release build.
2. Copy it into the VISE runner's `plugins/` folder.
3. Launch once: it writes `ammo-capacity.ini` next to itself. To use the grenade-launcher
   limits above, copy `ammo-capacity.example.ini` over it. Restart the game after editing.

Delete the `.asi` to go back to the stock limits. No game files are modified.

## Settings (`ammo-capacity.ini`)

- `[ammo]` `gun_capacity`, `throwable_capacity`, `include_molotov`, `dump_items`
  (1 = write every item hash and its limits to `vise.log`).
- `[weapons]` `0xWEAPON=cap`: limit for that weapon's ammo type.
- `[items]` `0xITEM=cap`, or `0xITEM@0xCONTAINER=cap` for one storage slot only.
- `[containers]` `0xCONTAINER=cap`: one storage slot for every item that uses it.

## How it works

Max ammo comes from each ammo item's definition in the game's item manager
(`*(base+0x0ABB75A0)`): a list of `{u64 capacity, u32 container}` entries that
`GET_MAX_AMMO` adds up. The plugin lists every ammo type from `CAmmoInfoManager`
(`*(base+0x0A922F80)`), finds the matching item and rewrites those capacities in memory.
Grenade and launcher ammo types are identified through
`WEAPON::_GET_DEFAULT_AMMO_TYPE_FOR_WEAPON` and remembered in `ammo-capacity.cache`.

A background thread applies the limits as soon as the game's tables exist, before a save
loads (the game caps restored ammo at the limit in force at that moment), and re-applies
within 50 ms if the game rebuilds them.

Before touching anything it checks the instructions that reference these globals.

Works with VISE runners on plugin ABI 1.1 or newer. The runner loads the game as a module,
so the plugin locates `game_scarlett_master.exe` by name.

## Build

Needs Visual Studio Build Tools (C++20) and the VISE SDK headers.

```
cmake -B build -DVISE_SDK_INCLUDE=<path to VISE>/sdk/include
cmake --build build --config Release
```

or directly:

```
cl /std:c++20 /O2 /MT /EHsc /LD /I <VISE>/sdk/include src/main.cpp /Fe:ammo-capacity.asi
```
