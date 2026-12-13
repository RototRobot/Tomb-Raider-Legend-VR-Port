# Building an in-game VR settings menu (how TRL VR does it)

This guide is for another VR mod session that wants the same kind of
settings panel the Tomb Raider: Legend VR mod has. The TRL VR panel is a
Dear ImGui window. On the desktop it draws over the game. In the headset it
floats in the room as a panel. You can point at it with a controller, drive
it with the controller sticks, or use a gamepad. Every change applies at once
and is saved to the INI file.

The reference code is in this repo:

| File | What it holds |
|---|---|
| `src/proxy/overlay.cpp` / `overlay.h` | The ImGui window, the tabs, the widget helpers, rendering to the panel texture, and pad and pointer input |
| `src/common/config.cpp` / `config.h` | The `Config` struct, INI defaults, loading with clamping, and `config_save_setting` |
| `src/vr/vr_submit.cpp` (around `overlay_vr_texture`) | Placing the panel in the room, the controller ray hit test, and submitting it as a layer |
| `src/vr/vr_input.cpp` (`overlay_request_open`, `gamepad_into_overlay`) | Opening it (menu-button hold, pad L3 hold) and feeding controller and pad buttons |
| `src/vr/menu_panel.cpp` | Placing the panel in front of the head and sizing it from distance and angular width |

---

## 1. The design in one picture

```
 trlvr.ini  <--load/clamp--  Config (one global struct)  --read every frame-->  mod code
     ^                              ^
     | config_save_setting()        | widgets edit the live fields directly
     |                              |
 ImGui widget helpers (slider / toggle / combo)  <--  build_ui(): tabs + sections
                                                          |
                    +-------------------------------------+------------------+
                    | desktop: drawn on the back buffer   | VR: drawn into a 768x768
                    | before Present                      | premultiplied texture -> room quad
                    +-------------------------------------+------------------+
 input: mouse/keys (Win32 WndProc) | VR controller ray -> mouse | VR sticks + XInput pad -> ImGui gamepad nav
```

The rules that make it work:

1. **One `Config` struct is the single source of truth.** Mod code reads
   `config().x` every frame rather than caching the value, so a widget that
   edits `config_edit().x` takes effect at once.
2. **Every widget saves its own key** to the INI when it changes. There is
   no "Apply" or "Save" button.
3. **The same `build_ui()`** runs on both the desktop and in VR. Only the
   window size, position and flags differ.
4. **While the panel is open it takes all input.** The game sees no mouse,
   keys or controller buttons until it closes.

---

## 2. Adding a new setting (the common case)

Most of the work is here. As an example, take the 1.2.1 "Sharpening"
slider, `[vr] sharpening`, a float from 0 to 1 with a default of 0. It
needs four small edits.

### a) Add the field to `Config` (`config.h`)

```cpp
// CAS sharpening of the headset image, 0 (off) .. 1.
float sharpening = 0.0f;
```

### b) Add the INI default (`config.cpp`, the `kDefaults` table)

```cpp
{ L"vr", L"sharpening", L"0" },
```

`add_missing_defaults()` writes any missing key into an existing user's INI
on start-up, so existing players get the new key without losing their other
settings. If the mod also generates a fresh INI with comments, add a short
commented line there too, saying what it does, its range, and whether it
needs a restart.

### c) Load and clamp it (`config.cpp`, the load function)

```cpp
value = read_float(L"vr", L"sharpening", L"0", path);
g_config.sharpening = std::isfinite(value)
    ? (value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value) : 0.0f;
```

Always clamp, and always fall back to the default when the value is NaN or
garbage. A hand-edited INI must never crash the game.

### d) Add the widget (`overlay.cpp`, in the right section)

```cpp
slider("Sharpening", &c.sharpening, 0.0f, 1.0f, "%.2f",
       L"vr", L"sharpening",
       "Contrast-adaptive sharpening (AMD CAS) on the headset image: soft "
       "areas are sharpened more than edges, so it adds little halo or "
       "shimmer. 0 = off.");
```

That's all. The code that uses the setting just reads
`config().sharpening` each frame.

### The widget helpers (copy these)

```cpp
// Tooltip on hover, wrapped to about two lines, never wider than the panel.
void help(const char* text);

// Saved when the drag ends, not on every frame of the drag (no INI spam).
bool slider(const char* label, float* value, float low, float high,
            const char* format, const wchar_t* section,
            const wchar_t* key, const char* tip)
{
    const bool changed = ImGui::SliderFloat(label, value, low, high,
        format, ImGuiSliderFlags_AlwaysClamp);
    if (key && ImGui::IsItemDeactivatedAfterEdit())
        save_float(section, key, *value);
    help(tip);
    return changed;
}

bool toggle(const char* label, bool* value, const wchar_t* section,
            const wchar_t* key, const char* tip)
{
    const bool changed = ImGui::Checkbox(label, value);
    if (changed && key)
        config_save_setting(section, key, *value ? L"1" : L"0");
    help(tip);
    return changed;
}
```

To pick from a fixed set, use `ImGui::Combo` and save the result yourself.
This is the "Texture filtering" example:

```cpp
static const int levels[5] = { 0, 2, 4, 8, 16 };
int pick = 0;
for (int i = 0; i < 5; ++i)
    if (levels[i] == c.anisotropic_filtering) pick = i;
if (ImGui::Combo("Texture filtering", &pick,
                 "Game's own\0" "2x\0" "4x\0" "8x\0" "16x\0"))
{
    c.anisotropic_filtering = levels[pick];
    wchar_t text[8]{};
    swprintf_s(text, L"%d", levels[pick]);
    config_save_setting(L"vr", L"anisotropic_filtering", text);
}
help("... Takes effect after restarting the game.");
```

`config_save_setting` is a thin wrapper around `WritePrivateProfileStringW`
on the mod's INI, next to the game exe. Follow each write with a
`WritePrivateProfileStringW(nullptr, nullptr, nullptr, path)` to flush it.

### Settings that only apply at start-up

Some settings can't change live: DXVK config, swap-chain setup, or anything
created when the VR session starts. For those:

1. Remember the value the game started with in a `static const` captured
   the first time the section is drawn.
2. If the value now differs, show a coloured "Restart the game to apply
   this." line.
3. Say "Takes effect after restarting the game." in the tooltip.

```cpp
static const int af_started = c.anisotropic_filtering;
...
if (c.anisotropic_filtering != af_started)
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                       "Restart the game to apply this.");
```

### Everyday and advanced settings

A global `g_adv` flag, set from an "Show advanced settings" toggle, hides
tuning, physics and debug controls from normal players. Wrap such controls
in `if (g_adv) { ... }`. Hidden settings keep their saved values.

---

## 3. Layout: tabs and sections

`build_ui(bool vr)` builds one ImGui window:

- A short line of instructions at the top. In VR, add one line on how the
  controllers drive the panel.
- A **Recentre** button as the first item. It gets default focus, so a
  controller user lands on it when the panel opens.
- A tab bar using `ImGuiTabBarFlags_FittingPolicyResizeDown`. Each tab's
  content goes in its own `BeginChild("##page", ..., ImGuiChildFlags_NavFlattened)`,
  so the page scrolls while the tabs stay in reach. `NavFlattened` lets
  gamepad navigation move between the tabs and the page.
- Each tab calls small functions such as `performance_section(c)` and
  `first_person_section(c)`, with `ImGui::SeparatorText("Picture")`
  headings inside.
- Item width is half the available width, so labels fit to the right.

In VR the window fills the panel exactly:

```cpp
if (vr) {
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
    flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
             ImGuiWindowFlags_NoCollapse;
}
```

---

## 4. Rendering it in VR

The desktop path is standard ImGui DX9 rendering: build the frame, then
`ImGui_ImplDX9_RenderDrawData` onto the back buffer just before the real
`Present`. The VR path differs:

1. **Render into a square texture.** We use 768x768
   `D3DFMT_A8R8G8B8` with `D3DUSAGE_RENDERTARGET`. Before
   `ImGui::NewFrame()`, set `io.DisplaySize = (768, 768)`. Clear the texture
   to transparent black (0,0,0,0). ImGui's normal blending then leaves it
   **premultiplied alpha**, which is what compositor quad layers expect.
2. **Save and restore device state.** The ImGui backend restores most of
   what it changes, but not the render target, depth surface or viewport,
   and the game may have left anything bound. Save them, set your texture,
   set a null depth surface (ImGui doesn't depth test), then BeginScene,
   render, EndScene, and restore.
3. **Build the frame once per game frame.** If the VR path built it, the
   desktop mirror reuses the same draw data (a `g_frame_built` flag), and
   it's stretched to the back buffer's size. Building twice would
   double-count input.
4. **Guard against re-entry.** A `static bool building` flag stops the
   frame from nesting. Something the UI calls might make the game present
   again.
5. **Place it in the room once per opening.** `menu_panel_place(head, ...)`
   puts it in front of the head, level, at `overlay_vr_distance` metres
   (default about 1 m), sized from `overlay_vr_width_degrees`. It stays
   world-locked while open and is re-placed each time it opens (an
   `overlay_open_count()` change) or when distance or size changes. Never
   head-lock it: that's uncomfortable and makes the ray hard to aim.
6. **Draw it into each eye.** TRL VR doesn't use a compositor layer. Just
   before submit, it projects the panel's four world-space corners into each
   eye's half of the side-by-side image. It draws the panel there as a
   textured quad (pretransformed `XYZRHW` vertices) with depth off and
   premultiplied blending (`SRCBLEND = ONE`, `DESTBLEND = INVSRCALPHA`).
   Capture and restore the whole device state around this
   (`CreateStateBlock(D3DSBT_ALL)`). This works the same on OpenXR and
   OpenVR, and it sits over the game, its menus and its HUD. An
   `XrCompositionLayerQuad` or an OpenVR overlay is a fine alternative. It
   gives a sharper panel, but needs its own swapchain per runtime.

---

## 5. Input

### Controller pointer (main hand)

Cast a ray from the main-hand aim pose along its −Z axis and intersect the
panel plane. Map the hit point to `u` (right) and `v` (down), each 0..1:

```cpp
pu = 0.5f + dot(hit - centre, right) / (2 * half);
pv = 0.5f - dot(hit - centre, up)    / (2 * half);
if (0 <= pu && pu <= 1 && 0 <= pv && pv <= 1)
    overlay_set_pointer({ pu, pv, trigger > 0.6f });
```

Draw a short laser to the hit point (or 0.6 m when it misses). In the frame
build, after the Win32 backend has added its own mouse events, add:

```cpp
io.AddMousePosEvent(u * 768, v * 768);
io.AddMouseButtonEvent(0, down);
```

ImGui takes the last mouse event in a frame, so the ray overrides the
desktop mouse while it's on the panel.

### Controller sticks and buttons as an ImGui gamepad

Set `ImGuiConfigFlags_NavEnableGamepad`. Each frame, map the VR controllers
to an XInput-style `OverlayPad { buttons; lx, ly, rx, ry; }` and feed ImGui
`ImGuiKey_Gamepad*` events:

| Input | Action |
|---|---|
| Left stick / D-pad | Move between items |
| A | Activate |
| B | Back or cancel |
| Right stick | Scroll |
| A on a slider | Edit it: left/right to change (LB slower, RB faster), A to confirm |

A frame with no pad data must read as "nothing held". Otherwise a button
can stick down.

### A real gamepad (XInput)

1. Load `xinput1_4.dll`, then `xinput1_3.dll`, then `xinput9_1_0.dll` at run
   time with `LoadLibrary` and `GetProcAddress`. Don't link it, so a
   missing DLL can't stop the mod from loading.
2. Rescan the slots every 2 s.
3. Each frame, OR the pad's buttons into the `OverlayPad`. Use the pad's
   sticks wherever the VR stick reads under 0.2 on that axis.
4. Leave out the button you use to open the menu (L3 here), so the press
   that opened it doesn't also activate something.

### Opening and closing

- **Desktop:** Insert, handled in the window-procedure hook the overlay
  installs.
- **VR controllers:** hold the menu button (`overlay_vr_open_hold` seconds).
  On controllers without a usable menu button, such as WMR, Reverb G2 and
  Index, use a two-sticks-click chord.
- **Gamepad:** hold L3 for 1 s. A short L3 click is the view switch. Latch
  the hold so it fires once and the release that follows doesn't also count
  as a click.
- Every path goes through one `overlay_request_open(bool)`, so the state
  can't diverge. Opening focuses the window (`SetNextWindowFocus` plus
  `SetNavCursorVisible(true)`), so the focus ring shows straight away.

### Blocking the game's input while open

While `overlay_open()` is true:

- **Mouse and keyboard:** the WndProc hook passes messages to
  `ImGui_ImplWin32_WndProcHandler` and doesn't forward them to the game.
- **Controllers:** the VR input mapping sends nothing to the game. No
  buttons, sticks or triggers, and no rumble.
- Pausing the game isn't required, but it's kind to the player if the game
  has an easy pause hook.

---

## 6. Lifetime and device resets (DX9)

- Create the ImGui context and backends on the first frame you see a swap
  chain: `ImGui_ImplWin32_Init(hwnd)` and `ImGui_ImplDX9_Init(device)`.
- Before `Reset`, call `ImGui_ImplDX9_InvalidateDeviceObjects()` and release
  the panel texture. Recreate them lazily afterwards (`ensure_panel()`).
- When the device closes, release the panel texture, shut down the
  backends, and drop the overlay's device reference before the device goes.
- Set `io.IniFilename = nullptr`. Window state isn't worth a second
  `imgui.ini`, and the panel is fixed-size in VR anyway.

---

## 7. Checklist for a new setting

1. Add the field and default value in `Config` (`config.h`).
2. Add the `kDefaults` entry, so existing INIs get the key.
3. Read it with clamping and a NaN fallback in the load function.
4. Add a commented line in the generated INI template, if there is one.
5. Add the widget, using `slider`, `toggle` or `Combo`, in the right tab
   and section, with a plain-language tooltip that gives the range and what
   0 or off means.
6. If it can't apply live, add the "Restart the game to apply this." check.
7. If it's for tuning only, put it under `if (g_adv)`.
8. Read it live, as `config().x`, wherever it's used.
9. Optionally log it once on start-up, so a player's log shows what they
   had set.
10. Test in the headset: point with the ray, drive it with the controller
    sticks, then a gamepad, and check the INI changed.

## Things that bit us

- **Saving every frame of a slider drag** hammered the INI. Save on
  `IsItemDeactivatedAfterEdit()` instead.
- **Long tooltips ran off the panel.** Wrap them to about two lines and
  clamp them to the display width.
- **Building the ImGui frame twice in one game frame** (once for VR, once
  for the desktop mirror) double-counted clicks. Build once and reuse the
  draw data.
- **Not clearing the panel to transparent black** gave wrong alpha edges
  on the quad layer. Clear it to (0,0,0,0) for premultiplied output.
- **Using the same button to open the panel and to activate items** made
  opening it also press the first item. Remove that button from the pad
  you feed ImGui.
- **Mapping the gamepad's right-stick click to a menu or view action**
  clashed with the game's own aim or look click. Check what the game
  already uses before you take a button.
