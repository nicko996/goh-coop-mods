# Changelog

Every mod has its own version since 2026-11-01. Release tags are `<mod>-v<version>` (and `loader-v<version>` for
`version.dll`). Before that, the whole repository used a single version (`v1.0.0`, `v1.0.1`).

Current versions: Coop Game Speed 1.0.2, Coop Save&Load 2.0.1 (formerly Coop Checkpoint), Loot Highlight 1.0.3,
Inspect Preview 1.0.4, Historical Doctrine 1.0.0, loader 1.0.1, GOHSE bridge 1.0.0.

## Coop Save&Load 2.0.1 (2026-12-03)

- **New name: Coop Save&Load** (it was Coop Checkpoint). Same mod and same files: the DLL is still
  `binaries\x64\goh_mods\coop_checkpoint.dll`, so updating overwrites the old one.
- **First release of version 2**: it also contains everything of 2.0.0 (saves, loads and restarts in the host's
  Esc menu, like single player) and 1.0.5 below, which were not released on their own. **Every player needs the
  DLL; the data mod is gone**: disable and delete `mods\coop_checkpoint` when you update from 1.x.
- **Reinforcements after loading a skirmish save**: only the signaller was left in the reinforcement panel. The
  host's server lost every mission script variable while it loaded a save (the skirmish doctrine and its menus,
  captured zones, counters of the campaign missions...), because the game reads them only in its own "load game"
  path. They are now read back like in single player.
- **Wrong debris after a load**: destroying a small wall or fence of a building in a loaded match could drop the
  debris of a whole house. The pieces of map buildings got other ids on the server than on the players' PCs, so the
  server's orders reached the wrong piece. The server now gives every building piece back the id of the save.
- The lobby step of a load is shorter: the host leaves the match half a second after the load command and starts
  as soon as the lobby is ready.

## Coop Checkpoint 2.0.0 (not released on its own, see 2.0.1)

Saving in coop now works like single player. **Every player still needs the DLL; the data mod is gone**: disable
and delete `mods\coop_checkpoint` when you update.

- **Save, Load and Restart in the host's Esc menu**, with the game's own dialogs: any name, as many saves as you
  like, each with its screenshot. The coop load dialog lists only coop saves, single player only its own.
- **Load any coop save**: after a defeat, days later, after restarting the game, and a save of **another mission**
  (the host's game switches the lobby to that mission and starts it by itself).
- **Mission autosaves** rotate in `coop_autosave1` … `coop_autosave5`, following the game's *Autosave* option.
- Only the host saves and loads.
- Players keep their own units after a load, and the game clock is exactly the saved one (no rounding).
- Nothing in the missions is changed any more: the reinforcement-panel buttons, the mission patch and the
  `[coop_ckpt]` triggers are gone, so it works in every mission, also those of other mods.
- Deleting a coop save in the load dialog also deletes the host server's copy of it.
- Conquest battles keep the game's own menu (single-player Conquest has no save or load in a battle either).
- Fixed the crash when leaving a match that was loaded from a save (the game's id map of the client lost entries
  while the save loaded).

## Coop Checkpoint 1.0.5 (not released on its own, see 2.0.1)

- **Reload works after a defeat.** Once a mission is lost the game stops every mission trigger, including the
  one behind the Reload button, so after "Mission failed" > Continue the button did nothing. The host's DLL now
  runs the reload trigger anyway.
- **A mission trigger that saves halfway through goes on after a reload.** The script thread that runs the
  autosave wasn't written in the checkpoint, so whatever came after a mission's autosave in the same trigger
  (music, waypoints, the next wave, a new objective...) was lost after a reload. It is now saved and resumes right
  after the autosave. Other running scripts (timers, countdowns, loops) were already saved and resumed.

## Coop Checkpoint 1.0.4 (2026-11-21)

- Works together with **GOHSE** (Gates of Hell Script Extender). GOHSE is a `version.dll` too, so it replaces the
  loader of this mod and the two couldn't be used together. The zip now also installs a small script in
  `gohse\mods\goh_dll_mods`: with GOHSE's `version.dll` in place, GOHSE runs it at every start and it loads the
  mod into the game and into the host's dedicated server. If you use GOHSE, **don't overwrite `version.dll`** when
  you extract the zip. Without GOHSE nothing changes.
- The automatic restart after **Reload** finds the game window whichever thread loads the DLL (GOHSE loads it
  from another thread than the loader does).

## Coop Game Speed 1.0.2 (2026-11-21)

- Works together with **GOHSE** (Gates of Hell Script Extender). GOHSE is a `version.dll` too, so it replaces the
  loader of this mod and the two couldn't be used together. The zip now also installs a small script in
  `gohse\mods\goh_dll_mods`: with GOHSE's `version.dll` in place, GOHSE runs it at every start and it loads the
  mod into the game and into the host's dedicated server. If you use GOHSE, **don't overwrite `version.dll`** when
  you extract the zip. Without GOHSE nothing changes.

## Loot Highlight 1.0.3 (2026-11-21)

- Works together with **GOHSE** (Gates of Hell Script Extender). GOHSE is a `version.dll` too, so it replaces the
  loader of this mod and the two couldn't be used together. The zip now also installs a small script in
  `gohse\mods\goh_dll_mods`: with GOHSE's `version.dll` in place, GOHSE runs it at every start and it loads the
  mod. If you use GOHSE, **don't overwrite `version.dll`** when you extract the zip. Without GOHSE nothing changes.

## Inspect Preview 1.0.4 (2026-11-21)

- Works together with **GOHSE** (Gates of Hell Script Extender). GOHSE is a `version.dll` too, so it replaces the
  loader of this mod and the two couldn't be used together. The zip now also installs a small script in
  `gohse\mods\goh_dll_mods`: with GOHSE's `version.dll` in place, GOHSE runs it at every start and it loads the
  mod. If you use GOHSE, **don't overwrite `version.dll`** when you extract the zip. Without GOHSE nothing changes.

## GOHSE bridge 1.0.0 (2026-11-21)

- New: `loader/gohse_bridge` (`mod.json` + `bootstrap.lua`), installed as
  `<game>\gohse\mods\goh_dll_mods\resource\script\gohse\` by every zip. It is a GOHSE script mod that loads every
  `binaries\x64\goh_mods\*.dll`, in the same order as the loader, and waits until each DLL has installed its
  patches (`goh_mod_wait`, exported by the DLLs from the versions above) before the game goes on.
- The DLLs take the process's first thread as the game's main thread instead of the thread that loads them, and
  signal when they are ready (`common/goh_common.h`). Loaded by the bridge they start a few seconds later than
  with the loader, right after the game has applied its mods and before it reads its files again.

## Historical Doctrine 1.0.0 (2026-12-03)

- Works together with **GOHSE** (Gates of Hell Script Extender) through the bridge script the zip installs in
  `gohse\mods\goh_dll_mods` (see GOHSE bridge 1.0.0 above). If you use GOHSE, don't overwrite `version.dll` when
  you extract the zip.
- First release: the DLL edition of the Workshop mod *Historical Doctrine for Skirmishes*. It adds the Historical
  doctrine to the 20 skirmish missions in memory while the game reads them, so it works together with other mods
  that change those missions (for example **Spawn Menu**), in any mod-list order. Don't use it together with the
  Workshop version.
- Together with Coop Checkpoint it needs **Coop Checkpoint 1.0.3** or newer (both use the shared text-reader hook).
- `tools/test_hd_patch.py` checks that the DLL's patch code gives exactly the same text as the generator's
  reference `apply()`, on the game's missions and on other mods' copies of them. `tools/test_hd_coop_order.py`
  checks that Historical Doctrine + Coop Checkpoint give the same mission whichever patches first.

## Coop Checkpoint 1.0.3 (2026-11-21)

- Works together with other DLL mods that change the missions while the game reads them (for example
  **Historical Doctrine**): the hook on the game's text reader is now shared (`common/goh_sdl_hook.h`), so the
  mods chain instead of one overwriting the other at startup.
- Works with **Gates of Hell 1.069**. On 1.069 pressing **Save** crashed the host's dedicated server: the game
  renumbered its save events (0x1011/0x1012 became 0x1013/0x1014), so the DLL no longer found the screenshot
  listener it has to switch off on the server, and the server tried to load a screenshot it never wrote. The DLL
  now reads the event ids from the game's code. The master quant scheduler start (needed by **Reload**) and the
  script-context getter also have 1.069 signatures now. 1.067 keeps working.

## Coop Checkpoint 1.0.2 (2026-11-07)

- Works together with **other mods that replace the mission files**, for example a mod that adds a skirmish
  doctrine, in any mod-list order. Before, the data mod shipped its own copy of every mission, and whichever mod
  came last in the mod list hid the other one, so the **Save** / **Reload** buttons disappeared. Now the DLL adds
  the buttons and their scripts to each mission while the game reads it, whatever mod the mission comes from.
  The data mod only holds the button icons and texts.
- **Save** / **Reload** appear only in multiplayer. Single-player missions are left as they are.
- Upgrading: **delete the old `mods\coop_checkpoint` folder** before extracting the zip. Otherwise the mission
  copies of 1.0.1 (`resource\map`) stay there and keep hiding the missions of other mods.
- `tools/test_mission_patch.py` checks that the DLL's mission patch gives exactly the same text as the
  generator's reference `patch()` on every mission.

## Inspect Preview 1.0.3 (2026-11-07)

- The camera **no longer stops** when the preview opens or closes while you move it with the keyboard (WASD) or
  rotate it with the middle mouse button. The game activated the preview window like any dialog, and activating
  or deactivating a window releases every held key and mouse button and resets the keyboard camera. The preview
  is look only and is no longer activated; every other window behaves as before.

## Loot Highlight 1.0.2 (2026-11-01)

- Vehicles and guns with a **crew on board** are no longer highlighted. Only empty ones are, for example
  abandoned vehicles, and still not your own. The test is the game's own (`eActor+0xdb4` bit 8, used by the
  examine action).
- While V is held, **examine comes before board** on empty vehicles, for the cursor and on click. Release V to
  board them as usual.
- When a real exchange opens while V is held, **V switches off** as in the game. Before, it stayed on until V
  was pressed again.

## Inspect Preview 1.0.2 (2026-11-01)

- No preview on vehicles and guns with a crew on board (same filter as Loot Highlight 1.0.2).
- When a real exchange opens while V is held, V switches off as in the game (shared fix).

## Repository (2026-11-01)

- Per-mod versions: `GOH_MOD_VERSION` in each mod's `.c` file, `GOH_LOADER_VERSION` in the loader;
  `common/goh_version.h` is gone. `tools/package.py` names each zip after its mod's version and writes
  `goh-all-mods.zip` with a `VERSION.txt` listing every version.

## v1.0.1 (2026-10-31, all mods)

- **Coop Checkpoint**: minimal buttons that show only **Save** and **Reload**, with no icon and no label.
- The other mods were unchanged.

## v1.0.0 (2026-10-31, all mods)

- First release: the loader (`version.dll`) and four independent mods split from the old single DLL
  (build 38): Coop Game Speed, Coop Checkpoint, Loot Highlight, Inspect Preview.
