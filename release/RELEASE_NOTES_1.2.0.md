# Tomb Raider: Legend VR — 1.2.0

A big update: faster stereo, water drawn for each eye, reworked body physics, much more god mode, new camera and HUD options, control schemes, support for older SteamVR versions, and a fix for Valve Index sticks. Bug reports with logs are very welcome (see **Reporting problems** below).

**Download:** `TRLVRmod-1.2.0.zip`. Copy everything inside `Main - Copy these into the base game folder` into the folder containing `trl.exe`, replacing the old files, and follow `READ ME FIRST.txt`.

An existing `trlvr.ini` keeps your settings, with one exception: **your chest and rear physics values are reset once**, on the first start of 1.2.0, because those physics were reworked (see **Body physics** below). New settings are added with their defaults.

Many of this release's features come from **Mr Kaizer**. Thank you!

---

## What's new

### Performance
- **Both eyes of each draw are recorded in one call** in the DXVK renderer (`stereo_dxvk`).
- **The frame is ended on its own thread** (`xr_async_end`).
- Both are on by default. If you see judder, freezes or one eye looking wrong, turn them off in the settings panel (System > Performance) and restart the game.
- **Smaller savings:** repeated matrix work is cached, and some stereo state is restored only when needed.

### Water and reflections
- **Water reflections and the Water Effects distortion are drawn for each eye** and are now on by default (`water_reflection`, `water_effects`).
- **Waves stay on the water's surface** (`water_waves`).
- **Reflections on shiny surfaces follow your head**, not your gaze.

### Body physics
- **The chest and rear physics were reworked**, with new default values.
- **Reset once on upgrade:** the first time 1.2.0 starts, the old chest and rear tuning values are removed from `trlvr.ini`, so the new defaults apply. `trlvr.log` says how many were removed. Values you set afterwards are kept.
- **Presets** in the settings panel for body physics, and for god mode's reach and throw.

### God mode (board view)
- **Throw her as a ragdoll:** she flies, spins, bounces and lands.
- **Two hands at once**, and **grab her torso** with a fist.
- **Swat her over** with a fast free hand.
- **Grab zones** now scale with Lara's size.
- **Arm stretch** (`god_stretch_range`): your god hands reach further than your arms. Off by default.

### Cameras and view
- **Reset view:** F1, or the settings panel's button, recentres the view and glides there. Camera speed is a setting.
- **Camera defaults:** each view's zoom, height, side and scale in Settings > Cameras are where a recentre puts it back. A recentre also swings the shoulder and board cameras round behind Lara (`recenter_behind_lara`).
- **Board camera:**
  - it keeps its own heading;
  - it stops at geometry instead of going through it;
  - it no longer drifts when orbiting beside a wall;
  - camera collision can be switched off.
- **Gaze lock-on:** in third person, lock-on picks the target nearest where you're looking. With nothing locked, the lock-on button aims freely from your head.

### Controls
- **Three control schemes** (settings panel > Controls, or `[controls] control_scheme`):
  - **interaction**, the default: the 1.1 layout;
  - **controller**: the sticks do everything (click recentres, hold switches view, up/down zooms, click and push sets seat height or world scale);
  - **alternate**: an Underworld VR-style layout.

  Controls > Button layout shows your live layout.
- **`immersive_controls` is now two settings:** `hands_on_controllers` (Lara's hands follow yours) and `gesture_controls` (first-person gestures). Your old setting carries over.
- **Menu lasers** point along the controller's aim direction.
- **Valve Index:** the thumbsticks now walk and turn under OpenVR. The binding used the wrong name for the stick. If you picked a custom binding in SteamVR, switch back to the Tomb Raider: Legend VR default.

### HUD, menus and movies
- **Separate sizes** for menus, the gameplay HUD and the binocular viewfinder (`ui_scale`, `hud_scale`, `binocular_scale`).
- **The HUD stays put** until you look away from it (`hud_follow_degrees`). By default it also stays at one height as it turns with you, like a dashboard (`hud_lock_height`, `hud_height_degrees`).
- **Menus and loading screens are shown at 4:3**, like movies (`movie_widen_4x3`).
- **The screen-wipe fade** is drawn properly.
- **Settings panel:**
  - reorganised pages;
  - a "Show advanced settings" switch that hides the tuning pages;
  - debug sliders;
  - an outfit row;
  - a VR runtime section.

### First person
- **Lara's full body** is now shown by default (`first_person_body = full`).
- **Arm stretch** for full-body arms (`first_person_arm_stretch`), off by default.

### VR runtimes
- **Older SteamVR works.** The OpenVR fallback is now built for SteamVR 2.12 and newer. 1.1.0 needed a very recent SteamVR: on older ones VR didn't start and the game ran flat.
- **More detailed logging** when OpenXR or OpenVR can't start:
  - SteamVR's version and drivers;
  - the active OpenXR runtimes;
  - why each part was refused;
  - the end of SteamVR's own log.
- **Meta Quest:** OpenXR's own grip pose is used, so the hands no longer tilt. Finger tracking is a setting (`finger_tracking = 1`).

### Extras
- **HD texture pack fix:** the AI-Enhanced HD texture pack has no mipmaps, so distant surfaces shimmer. `Optional - HD texture pack fix` rebuilds them with a guided script, and the pack's own files are not changed. See its `README.txt`.
- **`play_flat.bat`** starts the game without the VR mod. **`play_flat_mod.bat`** starts it flat with the mod loaded but no headset.

---

## Known limitations
- **Next Generation Content** is not supported (black scene). Keep it off in the Setup dialog.
- **Graphics options can only be changed in the Setup dialog** or in `trlvr.ini`.
- **Cinematics play in third person.** Theatre mode (`cutscene_mode = theatre`) shows them on a screen in the room instead.
- **OpenXR runtimes must support 32-bit games.** SteamVR versions without `steamxr_win32.json` have no 32-bit OpenXR, so the mod uses OpenVR there.
- **Windows Smart App Control** blocks unsigned mods like this one. See the README.

---

## Reporting problems
Describe what happened and roughly when, and attach these files (whichever exist):

- `trlvr.log` and `trlvr.log.prev` from the game folder
- `trlvr_crash.dmp` (written if the game crashes)
- `trl_vr_d3d9.log`
- `vrclient_trl_vr.txt` from Steam's `logs` folder, if OpenVR didn't start

A screenshot from the SteamVR mirror helps with anything visual.

## Package
| File | SHA-256 |
|---|---|
| `TRLVRmod-1.2.0.zip` | `003C957A8525BFB8FEF5AFFB9346106C28315014EC8AB45F3928A8FDF3D432A5` |
| `d3d9.dll` | `1B9B06B72DB495CEB0343C165AEC44A9D3667E6944AA7482C6D21D80ED90DCDA` |

---

*This mod was made with heavy AI (Claude) assistance. It is unofficial and not affiliated with Crystal Dynamics or the Tomb Raider rights holders. A legitimate copy of the game is required.*
