# Coop Save&Load (formerly Coop Checkpoint)

Saving and loading in coop, the way single player does it. Vanilla coop has no saving at all: if the mission goes
wrong you start over.

- **Save** in the host's **Esc menu** opens the game's own save dialog: any name, as many saves as you like, each
  with its screenshot.
- **Load** in the Esc menu opens the game's own load dialog with the coop saves (single-player saves stay in
  single player and the other way round). It works after a defeat too, days later, after restarting the game,
  and for a save of **another mission**: the host's game switches the lobby to that mission by itself.
- **Restart** starts the current mission again.
- The missions' own **autosaves** work in coop: they rotate in `coop_autosave1` … `coop_autosave5` (with the
  game's *Autosave* option, like single player).

Only the **host** saves and loads; the other players don't see the commands.

**Every player in the match needs the DLL.** Nothing to enable in *Options › Mods*: there is no data mod.

## Install

1. Extract `goh-coop-checkpoint-v*.zip` into the game folder (see the [main README](../../README.md)). Files:
   `binaries\x64\version.dll`, `binaries\x64\goh_mods\coop_checkpoint.dll`, `gohse\mods\goh_dll_mods\`.
2. Upgrading from 1.x: disable and delete `mods\coop_checkpoint` (the old data mod with the panel buttons).

With [GOHSE](https://github.com/nature2468/gohse) installed, keep GOHSE's `version.dll` (don't overwrite it):
the script in `gohse\mods\goh_dll_mods` loads the mod. See
[Together with GOHSE](../../README.md#together-with-gohse-gates-of-hell-script-extender).

Works in every mission, including missions of other mods: nothing in the missions is changed.

## Use

In a **multiplayer** (coop) campaign or skirmish mission the host presses **Esc**:

- **Save** → the save dialog → **Save**. Every PC writes the game state at the same simulation step.
- **Load** → pick a save → **Load** → **Yes**. The host's game leaves the match, sets the lobby to the save's
  mission if needed and starts it; every PC loads the save instead of the mission start.
- **Restart** → **Yes**: the same mission from the beginning.

The files are in `Documents\My Games\gates of hell\profiles\<id>\save\`:

| File | What |
|---|---|
| `<name>.sav` | the host's save (shown in the load dialog) |
| `coopsrv_<id>.sav` | the same save of the host's local server |
| `coopcli_<id>.sav` | the same save on the other players' PCs |
| `<save>.coopmeta` | mission, players' ids and lobby map of a save (every PC, for its own file) |
| `coop_saves.txt` | the host's list of coop saves (what the coop load dialog shows) |
| `coop_missions.txt` | players' ids of every mission started on this PC |

## How it works

Found by reverse engineering, game v1.069 (also 1.067). Every peer of the lockstep simulation (each player's game
and the host's local dedicated server) runs the DLL.

**Menu.** The game menu builds Save, Load and Restart only when `is_network_session` is false: the DLL redirects
that check (and the Save button's second disable test) for the host. The save dialog's manual save, the load
dialog's Load (event 10 and the confirmed load) and the Restart confirmation are hooked: in a coop match they send
the request to the host's local dedicated server through shared memory (`Local\goh_coop_checkpoint_<game pid>`).
The save list filter (the sort call inside `Save::ScanSaves`) shows only the coop saves in a network game and
hides them in single player.

**Save.** The server saves inside its quant (`Save::CreateSave`, on the simulation thread) and sends
`{"achievement" {nation "cs:S<id>"}}` (made by the game's script-command factory, replicated as
`eSceneActionCommand` 0x67) to every client, which saves at the same point of its command stream. The mission
command `{"autosave"}`, a no-op in network games, does the same on the server. On the server, trigger actions are
written only with the "current script thread" global cleared, so the DLL clears it during the save; the thread
running the autosave itself gets its statement back so the rest of its trigger is saved too. The host's
screenshot is written on the main thread while the simulation waits (the scene render can't run on the
simulation thread); the other copies have none.

**Load.** `cs:L<id>` arms the load on every peer (marker `%TEMP%\coop_checkpoint_reload_<client|server>.txt`).
The host's game leaves the match (*close game* / *abandon campaign*), and in the lobby, if the save is of another
mission, applies the lobby settings with the save's map the way the lobby's MAPS dialog does (new session object,
`apply`, update message 0x51 to the server), then presses start. When that mission starts the scene loader builds
the load paths from the save exactly like *Load game*. Fixes a loaded match needs:
- **Quant clock:** every peer sets its clock to the server's save time and the server's master quant scheduler
  starts there, otherwise clients drop the server's commands as "late".
- **Player ids:** the humans get the ids after the highest unit owner, so each load would move them up. The DLL
  starts them where they started at a normal start of that mission (from the save's metadata), so every player
  owns their units again.
- **Entity map:** while a save loads, the client gives some of its client-only decoration pieces a provisional id
  that is the saved id of another piece; the game's id -> entity map then loses keys (the game erases a key without
  checking whose it is), and leaving the match erased the map's head node (heap corruption `c0000374`). The DLL
  makes both erase sites remove only the entity's own key. The entities the server knows have the same ids on every
  PC (checked in the save files).
- **Running scripts:** running script threads (delays, loops, countdowns) are restored; the thread that ran the
  autosave is recognised and doesn't save again.

## Known limitations

- Every player needs the same DLL version.
- A player who joins must have their own copy of the save (saved in the same match).
- Loading goes through the lobby (automatically): it takes about as long as starting the mission.
- Diagnostics in the log: a watchdog logs the stacks if a save or load takes more than 4 s (loading a big mission
  can legitimately take 10–15 s), and a fatal-exception logger records heap corruption.

## Files

- `coop_checkpoint.c`: the DLL.
- Logs: `%TEMP%\goh_coop_checkpoint_call_to_arms.exe.log`, `%TEMP%\goh_coop_checkpoint_call_to_arms_server.exe.log`.
