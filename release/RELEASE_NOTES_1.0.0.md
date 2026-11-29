# Tomb Raider: Legend VR — 1.0.0

The first full release, after five previews. These notes cover everything since Preview 5. Bug reports with logs are still very welcome (see **Reporting problems** below).

**Download:** `TRLVRmod-1.0.0.zip`. Unzip it, copy everything inside `Main - Copy these into the base game folder` into the folder containing `trl.exe`, and follow `READ ME FIRST.txt`.

An existing `trlvr.ini` keeps your settings. New settings are added with their defaults.

---

## What's new

### Body
- **Soft body in third person too.** With immersive controls and `body_soft = 1`, Lara's chest moves with her and gives under your hands in third person, as it already did in first person.
- **Your whole hand meets her body:** palm, both sides of the hand and the fingers, not just the fingertip.

### Mod support
- **Player model mods work.** The Lara Remastered Player Model Mod, and other replacement models with many more bones, no longer leave Lara invisible in first person.
- **TR7-Menu-Hook's menu in VR.** The mod loader those mods need has its own menu, which drew tiny in one eye. It now sits on a panel over your off hand:
  - point your main hand at it (a laser shows where) and pull the main trigger to click;
  - while you point at the panel, the game does not see that trigger, so you won't fire by accident;
  - `imgui_panel = 0` (`[vr]`) turns the panel off.
- **`function_keys = 0`** (`[developer]`) makes F1–F9 do nothing, for mods that use those keys.

---

## Known limitations
- **Next Generation Content** is not supported (black scene). Keep it off in the Setup dialog.
- **Water looks flatter than on a monitor:** the game's water reflection and full-screen water effect are skipped.
- **Graphics options can only be changed in the Setup dialog** or in `trlvr.ini`.
- **Cinematics play in third person.** Theatre mode shows them on a screen in the room instead.
- **In first person without immersive controls, a mouse does not turn the view** (a gamepad does).
- **Windows Smart App Control** blocks unsigned mods like this one. See the README.

---

## Reporting problems
Describe what happened and roughly when, and attach these files from the game folder (whichever exist):

- `trlvr.log` and `trlvr.log.prev`
- `trlvr_crash.dmp` (written if the game crashes)
- `trl_vr_d3d9.log`

A screenshot from the SteamVR mirror helps with anything visual.

## Package
| File | SHA-256 |
|---|---|
| `TRLVRmod-1.0.0.zip` | `FD36EC16CC1764D1D233C84D5506120D918D5DF3B56BD713721383ACE31F0A18` |
| `d3d9.dll` | `FE17A0C083D7ECBABCFDCEC8527DAD81E5F2AEB75A0F73CDF5AF67C8EECE5E82` |

---

*This mod was made with heavy AI (Claude) assistance. It is unofficial and not affiliated with Crystal Dynamics or the Tomb Raider rights holders. A legitimate copy of the game is required.*
