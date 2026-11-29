# Tomb Raider: Legend VR — 1.1.1 Preview 2

A test build with fixes for OpenVR on older SteamVR versions and for Valve Index controllers. It otherwise plays the same as 1.1.0. Bug reports with logs are very welcome (see **Reporting problems** below).

**Download:** `TRLVRmod-1.1.1-preview2.zip`. Copy everything inside `Main - Copy these into the base game folder` into the folder containing `trl.exe`, replacing the old files. Your `trlvr.ini` keeps its settings.

---

## What's new since 1.1.0

### Fixes
- **OpenVR works with older SteamVR.**
  - **Before:** 1.1.0 asked SteamVR for interface versions that only recent SteamVR releases have. On older ones, such as SteamVR 2.12, VR didn't start, the main menu said "no headset", and the game ran flat.
  - **Now:** the OpenVR side is built against the OpenVR SDK 2.12.14. Newer SteamVR versions still support it.
- **Valve Index thumbsticks under OpenVR.** The Index binding used the wrong name for the stick, so the sticks didn't walk or turn under OpenVR. This was already the case in 1.0.0. If you picked a custom binding in SteamVR, switch back to the Tomb Raider: Legend VR default.

### Diagnostics
When VR doesn't start, `trlvr.log` now records:
- the Windows build;
- SteamVR's location and version, its registered drivers, and any WMR driver folder;
- whether SteamVR has a 32-bit OpenXR runtime;
- the 32-bit and 64-bit OpenXR runtimes that are set;
- the newest interface versions SteamVR offers, against what the mod needs;
- why each part was refused;
- the end of SteamVR's own log for the game.

SteamVR is also asked a few more times before the mod gives up.

---

## Known limitations
The same as 1.1.0. Also:
- **OpenXR runtimes must support 32-bit games.** SteamVR versions without `steamxr_win32.json` have no 32-bit OpenXR, so the mod uses OpenVR there.

---

## Reporting problems
Describe what happened and roughly when, and attach these files (whichever exist):

- `trlvr.log` and `trlvr.log.prev` from the game folder
- `trlvr_crash.dmp` (written if the game crashes)
- `trl_vr_d3d9.log`
- `vrclient_trl_vr.txt` from Steam's `logs` folder, if OpenVR didn't start

## Package
| File | SHA-256 |
|---|---|
| `TRLVRmod-1.1.1-preview2.zip` | `C980B1E61B82B9BEE994B4F819DDA6C7FF2BC2013F7A000245F865D5F765D4A6` |
| `d3d9.dll` | `3C4B4DFB9A831DB36386050514990B7B27B9570A00F25DB42EB6987BB9F2982A` |

---

*This mod was made with heavy AI (Claude) assistance. It is unofficial and not affiliated with Crystal Dynamics or the Tomb Raider rights holders. A legitimate copy of the game is required.*
