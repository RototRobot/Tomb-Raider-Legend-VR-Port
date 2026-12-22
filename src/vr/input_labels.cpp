#include "input_labels.h"
#include "lang.h"

#include "camera_head.h"
#include "hook.h"
#include "tune.h"
#include "ui_space.h"
#include "vr_input.h"
#include "vr_session.h"

#include "../common/config.h"
#include "../common/log.h"

#include <cstring>

namespace trlvr
{
    namespace
    {
        // InputRemapDevice::GetButtonName(int) in the retail Steam exe. Hint
        // translation calls this for the coloured action token, so replacing
        // the returned name changes the token without touching ordinary text.
        const uintptr_t kGetButtonName = 0x004E1E00;

        struct GameUtf8String
        {
            int            characters;
            unsigned       bytes;
            unsigned       capacity;
            unsigned char* data;
        };
        static_assert(sizeof(GameUtf8String) == 16,
                      "retail cdc::UTF8String layout changed");

        typedef GameUtf8String* (__thiscall* GetButtonNameFn)(void*, int);
        typedef GameUtf8String* (__thiscall* StringCtorFn)(GameUtf8String*,
                                                           const char*);

        GetButtonNameFn g_original = nullptr;
        const StringCtorFn game_string_ctor =
            (StringCtorFn)0x005DCB70;

        struct Label
        {
            const char* text;
            GameUtf8String value;
            bool ready;
            unsigned generation;
        };

        Label g_labels[] = {
            { "LT", {}, false },
            { "RT", {}, false },
            { "Left Grip", {}, false },
            { "Right Grip", {}, false },
            { "Right A", {}, false },
            { "Right B", {}, false },
            { "Left X", {}, false },
            { "Left Y", {}, false },
            { "Left A", {}, false },
            { "Left B", {}, false },
            { "Left Pad", {}, false },
            { "Right Pad", {}, false },
            { "Left Menu", {}, false },
            { "Right Menu", {}, false },
            { "Left Stick", {}, false },
            { "Right Stick", {}, false },
            { "Left Stick Hold", {}, false },
            { "Right Stick Hold", {}, false },
            { "Left Y Hold", {}, false },
            { "Left B Hold", {}, false },
            { "Right Menu Hold", {}, false },
            { "Chest + Left Grip", {}, false },
            { "Belt Grapple", {}, false },
            { "Belt Binoculars", {}, false },
            { "Hip Grip", {}, false },
            { "Auto Target", {}, false },
            { "Gear Cross", {}, false },
            { "Grip over your Shoulder", {}, false },
            { "Right Stick Double", {}, false },
        };

        GameUtf8String* label(const char* text)
        {
            for (Label& item : g_labels)
            {
                if (strcmp(item.text, text) != 0)
                    continue;
                // In the game's language (lang.cpp); rebuilt when it
                // changes (the old game string is left, a few bytes).
                if (!item.ready || item.generation != lang_generation())
                {
                    game_string_ctor(&item.value, tr(item.text));
                    item.ready = true;
                    item.generation = lang_generation();
                }
                return &item.value;
            }
            return nullptr;
        }

        bool same(const char* value, const char* wanted)
        {
            return value && _stricmp(value, wanted) == 0;
        }

        bool any(const char* value, const char* a, const char* b = nullptr,
                 const char* c = nullptr, const char* d = nullptr)
        {
            return same(value, a) || (b && same(value, b)) ||
                   (c && same(value, c)) || (d && same(value, d));
        }

        // Labels follow what vr_input actually does (reviewed 2026-10-04):
        //  - left_handed swaps the triggers' roles in every mode (Action E
        //    on RT, fire on LT); the grips and buttons stay put;
        //  - first-person immersive drops Q, G, Z, Delete and Page Down
        //    for gestures: grapple and binoculars from the belt, guns drawn
        //    at the hips (precision aim is then the Action trigger),
        //    targeting automatic, light on the chest with the left grip;
        //  - third-person immersive moves weapon switch, medipack,
        //    binoculars and light onto the 3D gear cross.
        const char* replacement(const char* key, VrControllerStyle style)
        {
            const bool lefty = config().left_handed;
            const char* action_trigger = lefty ? "RT" : "LT";
            const char* fire_trigger = lefty ? "LT" : "RT";
            const bool immersive = config().immersive_any();
            const bool first = config().gesture_controls && camera_first_person_active();
            const bool third = immersive && !camera_first_person_active();

            // Underworld scheme outside first-person gestures: its own
            // places for the keys it moves.
            if (config().control_scheme == 2 && !first)
            {
                if (same(key, "E"))
                    return "Right Grip";
                if (same(key, "G"))
                    return action_trigger;
                if (same(key, "Z"))
                    return "Right Stick";
                if (same(key, "Tab"))
                    return "X Double";
                if (same(key, "Home"))
                    return "Left Stick Hold + Up";
                if (any(key, "Page Down", "PageDown", "PgDn", "Pg Dn"))
                    return "Left Stick Hold + Right";
                if (same(key, "End"))
                    return "Left Stick Hold + Down";
                if (any(key, "Delete", "Del"))
                    return "Left Stick Hold + Left";
                if (any(key, "Escape", "Esc"))
                    return "Menu";
            }
            if (same(key, "E"))
                return action_trigger;
            if (any(key, "Mouse 1", "Mouse Button 1",
                    "Left Mouse Button", "Left Button"))
                return fire_trigger;
            if (same(key, "Q"))
                return first ? "Belt Grapple" : "Left Grip";
            if (same(key, "G"))
                return first ? "Auto Target" : "Right Grip";
            if (any(key, "Escape", "Esc"))
                return "Left Stick";
            if (same(key, "Tab"))
                return "Right Stick Double";
            if (same(key, "End"))
                return third ? "Gear Cross"
                     : first ? "Grip over your Shoulder" : "Right Stick";
            if (same(key, "Home"))
                return third ? "Gear Cross"
                     : style == VrControllerIndex ? "Left Pad"
                                                  : "Left Stick Hold";
            if (any(key, "Page Down", "PageDown", "PgDn", "Pg Dn"))
                return first ? "Belt Binoculars"
                     : third ? "Gear Cross"
                     : style == VrControllerIndex ? "Right Pad"
                                                  : "Right Stick Hold";
            if (immersive && any(key, "Delete", "Del"))
                return "Chest + Left Grip";
            if (first && same(key, "Z"))
                return vr_input_holster_combat_held() ? action_trigger
                                                      : "Hip Grip";

            if (style == VrControllerWmr)
            {
                if (any(key, "Space", "Spacebar")) return "Right Pad";
                if (same(key, "F"))                return "Left Pad";
                if (same(key, "Z"))                return "Left Menu";
                if (same(key, "K"))                return "Right Menu";
                if (any(key, "Delete", "Del"))   return "Right Menu Hold";
            }
            else if (style == VrControllerIndex)
            {
                if (any(key, "Space", "Spacebar")) return "Right A";
                if (same(key, "F"))                return "Right B";
                if (same(key, "Z"))                return "Left A";
                if (same(key, "K"))                return "Left B";
                if (any(key, "Delete", "Del"))   return "Left B Hold";
            }
            else
            {
                // HP Reverb G2 and Oculus Touch share these face-button
                // names, and this is also the safest fallback before SteamVR
                // has reported a controller type.
                if (any(key, "Space", "Spacebar")) return "Right A";
                if (same(key, "F"))                return "Right B";
                if (same(key, "Z"))                return "Left X";
                if (same(key, "K"))                return "Left Y";
                if (any(key, "Delete", "Del"))   return "Left Y Hold";
            }
            return nullptr;
        }

        // The key an action is bound to, as the English name replacement()
        // knows, from its code -- the same in every language (2026-10-11:
        // localised key names such as "Espace" or "Suppr" matched nothing).
        // GetButtonName(action) reads the code at [this+0x94] + action*16;
        // SetDefaultMapping (0x004E2440) shows keyboard codes are 0x80 + the
        // DirectInput scan code (action 0 -> 0x92, E, as logged) and the
        // mouse buttons 0x60 / 0x61.
        const char* english_key_name(void* self, int button)
        {
            if (button < 0 || button > 255)
                return nullptr;
            unsigned code = 0;
            __try
            {
                const unsigned char* table =
                    *reinterpret_cast<unsigned char* const*>(
                        static_cast<unsigned char*>(self) + 0x94);
                if (!table)
                    return nullptr;
                code = *reinterpret_cast<const unsigned short*>(
                    table + button * 16);
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return nullptr;
            }
            if (code == 0x60)
                return "Mouse 1";
            if (code < 0x80)
                return nullptr;
            switch (code - 0x80)
            {
            case 0x01: return "Escape";
            case 0x0F: return "Tab";
            case 0x10: return "Q";
            case 0x12: return "E";
            case 0x21: return "F";
            case 0x22: return "G";
            case 0x25: return "K";
            case 0x2C: return "Z";
            case 0x39: return "Space";
            case 0xC7: return "Home";
            case 0xCF: return "End";
            case 0xD1: return "Page Down";
            case 0xD3: return "Delete";
            default: return nullptr;
            }
        }

        GameUtf8String* __fastcall detour(void* self, void*, int button)
        {
            GameUtf8String* original = g_original(self, button);
            if (!config().controllers || !original || original->bytes == 0 ||
                original->bytes > 128 || !original->data)
                return original;

            const char* name = (const char*)original->data;
            // Which key number each (possibly localised) name belongs to,
            // once each: the table for matching keys by number in every
            // language (2026-10-10).
            {
                static int seen[64];
                static int seen_count = 0;
                bool known = false;
                for (int i = 0; i < seen_count; ++i)
                    known = known || seen[i] == button;
                if (!known && seen_count < 64)
                {
                    seen[seen_count++] = button;
                    const char* english = english_key_name(self, button);
                    log("controls: key token %d (0x%X) is \"%s\" (by its "
                        "code: %s)", button, button, name,
                        english ? english : "not a mapped key");
                }
            }
            // By name (English, unchanged), else by the bound key's code --
            // localised names ("Espace", "Suppr") are recognised that way.
            const char* text = replacement(name, vr_input_controller_style());
            if (!text)
            {
                const char* english = english_key_name(self, button);
                if (english)
                    text = replacement(english, vr_input_controller_style());
            }
            GameUtf8String* changed = text ? label(text) : nullptr;
            return changed ? changed : original;
        }

        // The pause menu is the game's own again (user 2026-12-15: the
        // old "VR Settings" takeover of the Display page is replaced by the
        // settings panel, which now has Holster Setup and Hand Calibration;
        // with a gamepad, B on that page toggled the highlighted entry
        // instead of backing out). What stays, in a level only: the Display
        // page must not rebuild the device -- that crashed the game in VR
        // (2026-10-10) -- so its entries do nothing there, and leaving the
        // page skips the keep-these-settings screen.

        // IsFrontEnd (0x004E5980): the game state at 0x010E5868 is 6 in
        // the front end.
        bool in_level()
        {
            __try
            {
                return *reinterpret_cast<const volatile int*>(0x010E5868) != 6;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        typedef void (__cdecl* SetWideScreenFn)(bool);
        SetWideScreenFn g_set_wide = nullptr;
        bool g_wide_forced_reported = false;

        // Widescreen is forced off in VR (user, 2026-10-04: narrow UI and
        // squashed intro movies). The flag only reshapes the 2D UI and
        // movies for a 16:9 monitor; each eye here is about square and the
        // 3D view is the mod's own, so "on" squeezes them. The registry
        // value is shared with the GOG copy and was found set to 1.
        void __cdecl detour_set_wide(bool on)
        {
            if (on && !g_wide_forced_reported)
            {
                g_wide_forced_reported = true;
                log("menu: widescreen request ignored -- kept off in VR "
                    "(each eye is about square)");
            }
            g_set_wide(false);
        }

        typedef int (__cdecl* MenuCommandFn)(void*, void*, int, const char*,
                                             int);
        MenuCommandFn g_switch_nextgen = nullptr;
        MenuCommandFn g_test_display = nullptr;

        // The graphics settings block (see hook.cpp): FSAA +0x0A, depth of
        // field +0x0C, shadows +0x0E, reflection +0x2A, water +0x2B. Copied
        // every frame on the Display page, so a change can be undone
        // before the device is rebuilt.
        unsigned char* const kGraphicsSettings =
            reinterpret_cast<unsigned char*>(0x00F12008);
        const int kGraphicsSettingsSize = 0x30;
        unsigned char g_settings_before[kGraphicsSettingsSize]{};
        bool g_settings_before_valid = false;

        void settings_snapshot()
        {
            const int index = *(volatile const int*)0x00F16E90;
            if (index < 0 || vr_input_top_screen_id() != 2)
            {
                g_settings_before_valid = false;
                return;
            }
            __try
            {
                memcpy(g_settings_before, kGraphicsSettings,
                       kGraphicsSettingsSize);
                g_settings_before_valid = true;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                g_settings_before_valid = false;
            }
        }

        // UpdateDisplayProcess (0x004E5780, the Display page's item
        // callback 14) pushes screen 4700, the keep-these-settings check,
        // which rebuilds the device. A gamepad's B leaves the page through
        // it (the keyboard's Escape does not). In a level: any change is
        // undone and the page is left with an Escape press instead.
        typedef int (__cdecl* KeepCheckFn)(int);
        KeepCheckFn g_keep_check = nullptr;
        int __cdecl detour_keep_check(int arg)
        {
            if (!in_level() || vr_input_top_screen_id() != 2)
                return g_keep_check(arg);
            int changes = 0;
            if (g_settings_before_valid)
            {
                __try
                {
                    for (int i = 0; i < kGraphicsSettingsSize; ++i)
                        if (kGraphicsSettings[i] != g_settings_before[i])
                        {
                            kGraphicsSettings[i] = g_settings_before[i];
                            ++changes;
                        }
                }
                __except(EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }
            static int reports = 0;
            if (reports++ < 8)
                log("menu: Display page left in a level -- keep-settings "
                    "screen skipped (%d setting byte(s) undone); backing out "
                    "with Escape", changes);
            vr_input_menu_back_pulse();
            return 1;
        }

        // menucommand_PcTestDisplayMode (0x004E5030): select on a
        // Display-page entry applies the display mode (a device rebuild).
        // In a level that crashed VR, so it is not run there.
        int __cdecl detour_test_display(void* menu, void* item, int screen,
                                        const char* text, int control)
        {
            if (control == 5 && in_level())
            {
                static int reports = 0;
                if (reports++ < 8)
                    log("menu: display mode change blocked in a level -- it "
                        "rebuilds the device, which VR cannot survive "
                        "(change it in the main menu)");
                return 5;
            }
            return g_test_display(menu, item, screen, text, control);
        }

        // Next Generation Content in a level: not supported in VR (black
        // scene) and a renderer switch, so blocked there. The front end
        // keeps retail.
        int __cdecl detour_switch_nextgen(void* menu, void* item, int screen,
                                          const char* text, int control)
        {
            if (!in_level())
                return g_switch_nextgen(menu, item, screen, text, control);
            static int reports = 0;
            if (reports++ < 4)
                log("menu: Next Generation Content blocked in a level "
                    "(control %d)", control);
            return 0;
        }
    }

    void input_labels_update()
    {
        if (!config().vr_enabled)
            return;
        settings_snapshot();
    }

    void input_labels_init()
    {
        // Flat run (play_flat_mod.bat / vr enabled = 0): leave the pause menu
        // alone so Widescreen and the Display page's resolution work.
        if (!config().vr_enabled)
        {
            log("controls: flat run -- pause-menu guards not installed");
            return;
        }
        // push esi / mov esi,[esp+8] -- two complete instructions.
        const unsigned char sig[] = { 0x56, 0x8B, 0x74, 0x24, 0x08 };
        if (hook_install((void*)kGetButtonName, (void*)&detour,
                         (void**)&g_original, sig, sizeof(sig),
                         "InputRemapDevice::GetButtonName"))
        {
            log("controls: tutorial key tokens use VR controller labels");
        }
        // cmp dword ptr [esp+14h], 5 -- one complete instruction.
        const unsigned char push_sig[] = { 0x83, 0x7C, 0x24, 0x14, 0x05 };
        hook_install((void*)0x004E5030, (void*)&detour_test_display,
                     (void**)&g_test_display, push_sig, sizeof(push_sig),
                     "menucommand_PcTestDisplayMode (no device rebuild in a "
                     "level)");
        // push 0 / push 4700 -- two complete instructions.
        const unsigned char keep_sig[] =
            { 0x6A, 0x00, 0x68, 0x5C, 0x12, 0x00, 0x00 };
        hook_install((void*)0x004E5780, (void*)&detour_keep_check,
                     (void**)&g_keep_check, keep_sig, sizeof(keep_sig),
                     "UpdateDisplayProcess (no keep-settings screen in a "
                     "level)");
        // mov eax, [esp+14h] / cmp eax, 5 -- two complete instructions.
        const unsigned char nextgen_sig[] =
            { 0x8B, 0x44, 0x24, 0x14, 0x83, 0xF8, 0x05 };
        hook_install((void*)0x004E5560, (void*)&detour_switch_nextgen,
                     (void**)&g_switch_nextgen, nextgen_sig,
                     sizeof(nextgen_sig),
                     "menucommand_PcSwitchNextgenContent (blocked in a level)");
        // mov ecx, [0x010FC914] -- one complete instruction.
        const unsigned char wide_sig[] =
            { 0x8B, 0x0D, 0x14, 0xC9, 0x0F, 0x01 };
        if (hook_install((void*)0x0040CA30, (void*)&detour_set_wide,
                         (void**)&g_set_wide, wide_sig, sizeof(wide_sig),
                         "RenderG2_SetWideScreen (kept off)"))
        {
            // Already applied from the registry before the hook went in?
            // Clear the flag only; the projection it feeds is the mod's.
            bool* wide = reinterpret_cast<bool*>(0x00F48B0C);
            if (*wide)
            {
                *wide = false;
                log("menu: widescreen was on (registry) -- switched off "
                    "for VR");
            }
        }
    }
}
