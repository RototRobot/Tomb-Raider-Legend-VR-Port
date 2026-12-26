#include <cmath>
#include "overlay.h"
#include "window.h"

#include "../common/config.h"
#include "../common/log.h"
#include "../vr/vr_session.h"
#include "../vr/vr_submit.h"
#include "../vr/tune.h"
#include "../vr/vr_backend.h"
#include "../vr/tr7_menu_hook.h"
#include "../vr/camera_head.h"
#include "../vr/vr_input.h"
#include "../vr/ui_space.h"
#include "../vr/reflection_stereo.h"
#include "../vr/water_stereo.h"

#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <string>
#include <vector>
#include <cstdio>
#include <windows.h>
#include <xinput.h>     // the XINPUT_GAMEPAD_* bits only; nothing linked

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam,
                                                             LPARAM lParam);

namespace trlvr
{
    namespace
    {
        const UINT kToggleKey = VK_INSERT;

        IDirect3DDevice9* g_device = nullptr;   // referenced by the backend
        HWND g_hwnd = nullptr;
        WNDPROC g_game_proc = nullptr;
        HHOOK g_hook = nullptr;
        bool g_unicode = false;
        bool g_ready = false;
        bool g_failed = false;
        bool g_open = false;

        // --- the panel in the headset (overlay_vr_texture) ----------------
        //
        // While VR is up the window is laid out in a square of this many
        // pixels (io.DisplaySize), filling it, and rendered into a texture
        // of that size, which vr_submit.cpp puts into both eyes as a panel
        // in the room. The same draw data then goes to the desktop mirror
        // at window pixels, so the mouse still lines up with it.
        const unsigned kPanelSize = 768;
        IDirect3DTexture9* g_panel = nullptr;
        IDirect3DSurface9* g_panel_surface = nullptr;
        bool g_panel_failed = false;
        bool g_panel_logged = false;
        unsigned g_open_count = 0;

        // This Present's ImGui frame has been built (for the headset), so
        // overlay_frame only draws it to the mirror; the window's client
        // size at the time, which the mirror scales from.
        bool g_frame_built = false;
        ImVec2 g_client_size(0.0f, 0.0f);
        // Set at the open edge: the frame after gives the controllers a
        // visible, focused first item to start from.
        bool g_just_opened = false;

        // The controllers (vr_input.cpp, overlay_set_pad) as ImGui sees them
        // this frame; g_pad_in is the latest given, used once.
        OverlayPad g_pad_in{};
        bool g_pad_fresh = false;

        // The headset pointer (overlay_set_pointer): latest given, used once
        // by the next headset frame; when it last drove the panel, so the
        // desktop mouse is not mixed in meanwhile.
        OverlayPointer g_pointer_in{};
        bool g_pointer_fresh = false;
        ULONGLONG g_pointer_at = 0;
        // F8 presses we post for TR7-Menu-Hook, let past take_input.
        int g_pass_f8 = 0;
        OverlayPad g_pad{};
        // Buttons held when the overlay opened: only a fresh press counts,
        // so the press that was in flight (the held menu button that opened
        // it) neither activates the first item nor closes it again.
        WORD g_held_at_open = 0;
        WORD g_prev_buttons = 0;
        // The left stick as a D-pad (hysteresis, so a stick resting near the
        // threshold does not stutter): ImGui moves its focus with the D-pad
        // only; its left stick scrolls.
        WORD g_stick_dpad = 0;

        LRESULT call_game(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            return g_unicode ? CallWindowProcW(g_game_proc, hwnd, msg, wp, lp)
                             : CallWindowProcA(g_game_proc, hwnd, msg, wp, lp);
        }

        // In front of the game's window procedure. Closed, it only watches
        // for the toggle key. Open, the mouse and keyboard stop here: the
        // game recentres the cursor on every mouse move it sees, and would
        // act on every key typed into a field.
        //
        // Two places, because the game has two: its message loop reads the
        // queue itself (PeekMessage) and may act before the window
        // procedure is ever called, so queued input is taken in a
        // WH_GETMESSAGE hook, which sees each message first and can blank
        // it. The window procedure is still replaced for what is sent, not
        // queued, and as the fallback if the hook cannot be installed.
        bool is_mouse(UINT msg)
        {
            return msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST;
        }

        bool is_key(UINT msg)
        {
            return msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR ||
                   msg == WM_INPUT;
        }

        void set_open(bool open)
        {
            g_open = open;
            if (g_ready)
                ImGui::GetIO().MouseDrawCursor = g_open;
            window_block_game_mouse(g_open);
            log("overlay: %s", g_open ? "opened" : "closed");
        }

        // True if the message was the overlay's and the game must not see it.
        bool take_input(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            if (msg == WM_KEYDOWN && wp == kToggleKey)
            {
                if (!(lp & 0x40000000))
                    set_open(!g_open);
                return true;
            }
            if ((msg == WM_KEYDOWN || msg == WM_KEYUP) && wp == VK_F8 &&
                g_pass_f8 > 0)
            {
                --g_pass_f8;
                return false;
            }
            if (!g_open || !g_ready || (!is_mouse(msg) && !is_key(msg)))
                return false;
            // The headset pointer drives the panel; the desktop mouse is
            // not mixed in meanwhile.
            if (is_mouse(msg) && GetTickCount64() - g_pointer_at < 250)
                return true;
            ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
            // Key releases go on to the game as well: a key held when the
            // overlay opened (the controllers' keys, which vr_input lets go
            // of as it opens, or a real one) would otherwise stay down in
            // the game until pressed again. A release never acts.
            // Fire is the left mouse button: its release goes on too.
            if (msg == WM_KEYUP || msg == WM_SYSKEYUP ||
                msg == WM_LBUTTONUP || msg == WM_RBUTTONUP ||
                msg == WM_MBUTTONUP || msg == WM_XBUTTONUP)
                return false;
            return true;
        }

        LRESULT CALLBACK overlay_get_message(int code, WPARAM wp, LPARAM lp)
        {
            MSG* msg = reinterpret_cast<MSG*>(lp);
            if (code >= 0 && wp == PM_REMOVE && msg && g_hwnd &&
                (msg->hwnd == g_hwnd || IsChild(g_hwnd, msg->hwnd)))
            {
                // Typed characters come from TranslateMessage, which the
                // game's loop will not reach for a blanked key.
                if (g_open && g_ready && msg->message == WM_KEYDOWN &&
                    msg->wParam != kToggleKey)
                    TranslateMessage(msg);
                if (take_input(msg->hwnd, msg->message, msg->wParam,
                               msg->lParam))
                    msg->message = WM_NULL;
            }
            return CallNextHookEx(g_hook, code, wp, lp);
        }

        LRESULT CALLBACK overlay_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            if (take_input(hwnd, msg, wp, lp))
                return 0;
            if (g_open && g_ready)
                ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
            return call_game(hwnd, msg, wp, lp);
        }

        bool init(IDirect3DSwapChain9* chain)
        {
            if (g_ready)
                return true;
            if (g_failed || !chain)
                return false;

            IDirect3DDevice9* device = nullptr;
            if (FAILED(chain->GetDevice(&device)) || !device)
                return false;

            HWND hwnd = window_handle();
            if (!hwnd)
            {
                D3DDEVICE_CREATION_PARAMETERS params{};
                if (SUCCEEDED(device->GetCreationParameters(&params)))
                    hwnd = params.hFocusWindow;
            }
            if (!hwnd || !IsWindow(hwnd))
            {
                device->Release();
                return false;       // no window yet; try again next frame
            }

            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            // Window positions are not kept: another imgui.ini beside the
            // game would be shared with any other ImGui tool loaded there.
            io.IniFilename = nullptr;
            io.LogFilename = nullptr;

            // Something more legible than the built-in bitmap font, if
            // Windows has it where it always has.
            wchar_t windir[MAX_PATH]{};
            char font[MAX_PATH * 3]{};
            if (GetWindowsDirectoryW(windir, MAX_PATH))
            {
                wchar_t wide[MAX_PATH]{};
                swprintf_s(wide, L"%s\\Fonts\\segoeui.ttf", windir);
                if (GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES)
                    WideCharToMultiByte(CP_UTF8, 0, wide, -1, font,
                                        (int)sizeof(font), nullptr, nullptr);
            }
            if (!font[0] || !io.Fonts->AddFontFromFileTTF(font, 18.0f))
                io.Fonts->AddFontDefault();
            ImGui::StyleColorsDark();

            if (!ImGui_ImplWin32_Init(hwnd) || !ImGui_ImplDX9_Init(device))
            {
                log("overlay: Dear ImGui would not start; no settings overlay");
                ImGui::DestroyContext();
                device->Release();
                g_failed = true;
                return false;
            }

            // The VR controllers navigate it (feed_gamepad). The Win32
            // backend's own XInput polling is compiled out (build.bat
            // IMGUI_IMPL_WIN32_DISABLE_GAMEPAD): it would read only a real
            // pad, and fight this feed over the same keys.
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

            g_unicode = IsWindowUnicode(hwnd) != FALSE;
            g_game_proc = reinterpret_cast<WNDPROC>(g_unicode
                ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                    reinterpret_cast<LONG_PTR>(&overlay_proc))
                : SetWindowLongPtrA(hwnd, GWLP_WNDPROC,
                                    reinterpret_cast<LONG_PTR>(&overlay_proc)));
            if (!g_game_proc)
            {
                log("overlay: could not get in front of the game's window "
                    "procedure; no settings overlay");
                ImGui_ImplDX9_Shutdown();
                ImGui_ImplWin32_Shutdown();
                ImGui::DestroyContext();
                device->Release();
                g_failed = true;
                return false;
            }

            g_device = device;      // the backend took its own reference
            device->Release();
            g_hwnd = hwnd;
            g_hook = SetWindowsHookExW(WH_GETMESSAGE, &overlay_get_message,
                nullptr, GetWindowThreadProcessId(hwnd, nullptr));
            if (!g_hook)
                log("overlay: no message hook (error %lu); input is taken at "
                    "the window procedure only", GetLastError());
            g_ready = true;
            log("overlay: settings overlay ready -- Insert opens it on the "
                "desktop window; in the headset, hold the menu button %.1f s",
                (double)config().overlay_vr_open_hold);
            return true;
        }

        void release_panel()
        {
            if (g_panel_surface)
                g_panel_surface->Release();
            if (g_panel)
                g_panel->Release();
            g_panel_surface = nullptr;
            g_panel = nullptr;
        }

        bool ensure_panel()
        {
            if (g_panel_surface)
                return true;
            if (g_panel_failed || !g_device)
                return false;
            const HRESULT hr = g_device->CreateTexture(kPanelSize, kPanelSize,
                1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                &g_panel, nullptr);
            if (FAILED(hr) || !g_panel ||
                FAILED(g_panel->GetSurfaceLevel(0, &g_panel_surface)))
            {
                log("overlay: could not create the %ux%u VR panel target "
                    "(0x%08lX); the settings overlay stays on the desktop "
                    "only", kPanelSize, kPanelSize, (unsigned long)hr);
                g_panel_failed = true;
                release_panel();
                return false;
            }
            return true;
        }

        // The open and close edges, seen once a frame by whichever of
        // overlay_vr_texture / overlay_frame runs first. set_open() may run
        // from the window procedure at any time; this is where the rest of
        // the overlay hears of it.
        void sync_open()
        {
            static bool was_open = false;
            if (g_open == was_open)
                return;
            was_open = g_open;
            if (g_open)
            {
                g_just_opened = true;
                ++g_open_count;             // the panel goes in front again
                g_held_at_open = 0xFFFF;    // everything held until let go
                g_prev_buttons = 0;
                g_stick_dpad = 0;
            }
            else
            {
                // Closed with the window's own close button too: give the
                // mouse back.
                ImGui::GetIO().MouseDrawCursor = false;
                window_block_game_mouse(false);
                g_frame_built = false;
            }
        }

        // Once a frame while open: the controllers' pad, with presses that
        // began before the overlay opened masked until released. The menu
        // (Start) button closes it. False if it just closed.
        bool poll_pad()
        {
            OverlayPad pad{};
            if (g_pad_fresh)
                pad = g_pad_in;
            g_pad_fresh = false;
            g_held_at_open &= pad.buttons;
            pad.buttons &= ~g_held_at_open;
            const WORD pressed = pad.buttons & ~g_prev_buttons;
            g_prev_buttons = pad.buttons;
            if (pressed & XINPUT_GAMEPAD_START)
            {
                log("overlay: menu button pressed -- closing");
                set_open(false);
                sync_open();
                return false;
            }

            // The left stick as a D-pad: in at 0.5, out at 0.3.
            const struct { WORD bit; float v; } dirs[] = {
                { XINPUT_GAMEPAD_DPAD_LEFT, -pad.lx },
                { XINPUT_GAMEPAD_DPAD_RIGHT, pad.lx },
                { XINPUT_GAMEPAD_DPAD_DOWN, -pad.ly },
                { XINPUT_GAMEPAD_DPAD_UP, pad.ly },
            };
            for (const auto& d : dirs)
            {
                if (d.v > 0.5f)
                    g_stick_dpad |= d.bit;
                else if (d.v < 0.3f)
                    g_stick_dpad &= ~d.bit;
            }
            g_pad = pad;
            return true;
        }

        // g_pad into ImGui. ImGui 1.91 moves its focus with the D-pad (and
        // tweaks an active slider with it) and scrolls with its left stick;
        // the Quest's controllers have no D-pad, so the left stick feeds the
        // D-pad keys (poll_pad) and the right stick ImGui's left-stick keys
        // (scrolling), as well as its own.
        void feed_gamepad(ImGuiIO& io)
        {
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            const WORD buttons = (WORD)(g_pad.buttons | g_stick_dpad);
            const struct { ImGuiKey key; WORD bit; } map[] = {
                { ImGuiKey_GamepadFaceDown, XINPUT_GAMEPAD_A },
                { ImGuiKey_GamepadFaceRight, XINPUT_GAMEPAD_B },
                { ImGuiKey_GamepadFaceLeft, XINPUT_GAMEPAD_X },
                { ImGuiKey_GamepadFaceUp, XINPUT_GAMEPAD_Y },
                { ImGuiKey_GamepadL1, XINPUT_GAMEPAD_LEFT_SHOULDER },
                { ImGuiKey_GamepadR1, XINPUT_GAMEPAD_RIGHT_SHOULDER },
                { ImGuiKey_GamepadDpadLeft, XINPUT_GAMEPAD_DPAD_LEFT },
                { ImGuiKey_GamepadDpadRight, XINPUT_GAMEPAD_DPAD_RIGHT },
                { ImGuiKey_GamepadDpadUp, XINPUT_GAMEPAD_DPAD_UP },
                { ImGuiKey_GamepadDpadDown, XINPUT_GAMEPAD_DPAD_DOWN },
                { ImGuiKey_GamepadBack, XINPUT_GAMEPAD_BACK },
            };
            for (const auto& m : map)
                io.AddKeyEvent(m.key, (buttons & m.bit) != 0);

            // Past XInput's own right-stick dead zone, 0..1 (as the Win32
            // backend does).
            const auto analog = [&io](ImGuiKey key, float v) {
                const float dead = (float)XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE /
                                   32767.0f;
                float n = (v - dead) / (1.0f - dead);
                n = n < 0.0f ? 0.0f : n > 1.0f ? 1.0f : n;
                io.AddKeyAnalogEvent(key, n > 0.1f, n);
            };
            const float rx = g_pad.rx, ry = g_pad.ry;
            analog(ImGuiKey_GamepadLStickLeft, -rx);
            analog(ImGuiKey_GamepadLStickRight, rx);
            analog(ImGuiKey_GamepadLStickUp, ry);
            analog(ImGuiKey_GamepadLStickDown, -ry);
            analog(ImGuiKey_GamepadRStickLeft, -rx);
            analog(ImGuiKey_GamepadRStickRight, rx);
            analog(ImGuiKey_GamepadRStickUp, ry);
            analog(ImGuiKey_GamepadRStickDown, -ry);
        }

        // --- widgets: each edits the live value and saves it ---------------

        void save_float(const wchar_t* section, const wchar_t* key, float v)
        {
            wchar_t text[32]{};
            swprintf_s(text, L"%.4g", v);
            config_save_setting(section, key, text);
        }

        // Show advanced settings (System tab), as in the Underworld mod. Off:
        // only the settings a player who just wants to play would touch;
        // the hidden ones keep their values. Set at the top of build_ui.
        bool g_adv = false;

        void help(const char* text)
        {
            if (!text || !ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                return;
            // Wrapped to about two lines (user 2026-11-24: one long line ran
            // off the menu), never wider than the screen allows.
            const float full = ImGui::CalcTextSize(text).x;
            const float screen = ImGui::GetIO().DisplaySize.x;
            const float pad = ImGui::GetStyle().WindowPadding.x * 2.0f;
            float wrap = full * 0.5f + ImGui::GetFontSize() * 2.0f;
            wrap = (std::max)(wrap, ImGui::GetFontSize() * 12.0f);
            wrap = (std::min)(wrap, (std::max)(screen - pad - 8.0f,
                                               ImGui::GetFontSize() * 8.0f));
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(wrap);
            ImGui::TextUnformatted(text);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }

        // Saved when the drag ends, not on every frame of it.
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

        // The LUT files in trlvr_luts (image files only), read when the
        // list is opened.
        std::vector<std::wstring> lut_files()
        {
            std::vector<std::wstring> files;
            wchar_t pattern[MAX_PATH]{};
            swprintf(pattern, MAX_PATH, L"%ls\\trlvr_luts\\*", exe_dir());
            WIN32_FIND_DATAW found{};
            HANDLE h = FindFirstFileW(pattern, &found);
            if (h == INVALID_HANDLE_VALUE)
                return files;
            do
            {
                if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                const wchar_t* dot = wcsrchr(found.cFileName, L'.');
                if (dot && (!_wcsicmp(dot, L".png") || !_wcsicmp(dot, L".bmp") ||
                            !_wcsicmp(dot, L".jpg") || !_wcsicmp(dot, L".tif") ||
                            !_wcsicmp(dot, L".tiff")))
                    files.push_back(found.cFileName);
            } while (FindNextFileW(h, &found));
            FindClose(h);
            std::sort(files.begin(), files.end(),
                      [](const std::wstring& a, const std::wstring& b) {
                          return _wcsicmp(a.c_str(), b.c_str()) < 0; });
            return files;
        }

        std::string utf8(const wchar_t* text)
        {
            char out[MAX_PATH * 3]{};
            WideCharToMultiByte(CP_UTF8, 0, text, -1, out, sizeof(out),
                                nullptr, nullptr);
            return out;
        }

        void colour_grading_section(Config& c)
        {
            ImGui::SeparatorText("Colour grading");
            slider("Lift (shadows)", &c.picture_lift, -0.5f, 0.5f, "%+.2f",
                   L"vr", L"picture_lift",
                   "Raises (above 0) or crushes (below 0) the darkest parts "
                   "while leaving white alone. 0 = off.");
            slider("Gamma (mid-tones)", &c.picture_gamma, 0.5f, 2.0f, "%.2f",
                   L"vr", L"picture_gamma",
                   "Above 1 brightens the mid-tones, below 1 darkens them; "
                   "black and white stay put. 1 = off.");
            slider("Gain (highlights)", &c.picture_gain, 0.5f, 2.0f, "%.2f",
                   L"vr", L"picture_gain",
                   "Scales the whole image from black up: above 1 brighter "
                   "highlights, below 1 dimmer. 1 = off.");

            static std::vector<std::wstring> files;
            const std::string current = c.picture_lut[0]
                ? utf8(c.picture_lut) : std::string("None");
            if (ImGui::BeginCombo("LUT", current.c_str()))
            {
                if (ImGui::IsWindowAppearing())
                    files = lut_files();
                if (ImGui::Selectable("None", c.picture_lut[0] == L'\0'))
                {
                    c.picture_lut[0] = L'\0';
                    config_save_setting(L"vr", L"picture_lut", L"");
                }
                for (const std::wstring& f : files)
                {
                    const bool chosen = _wcsicmp(f.c_str(), c.picture_lut) == 0;
                    if (ImGui::Selectable(utf8(f.c_str()).c_str(), chosen))
                    {
                        wcsncpy_s(c.picture_lut, f.c_str(), _TRUNCATE);
                        config_save_setting(L"vr", L"picture_lut",
                                            c.picture_lut);
                    }
                }
                if (files.empty())
                    ImGui::TextDisabled("No files in trlvr_luts");
                ImGui::EndCombo();
            }
            help("A colour-grading look-up table from the trlvr_luts folder "
                 "beside the game: an image N*N wide and N high (1024x32 or "
                 "4096x64), the layout ReShade LUTs use. Edit neutral_32.png "
                 "in an image editor to make your own.");
            if (c.picture_lut[0])
                slider("LUT strength", &c.picture_lut_strength, 0.0f, 1.0f,
                       "%.2f", L"vr", L"picture_lut_strength",
                       "How much of the LUT's look is mixed in. 1 = all of it.");
            slider("Posterize", &c.picture_posterize, 0.0f, 32.0f, "%.0f",
                   L"vr", L"picture_posterize",
                   "Cuts each colour down to this many levels for a cartoon "
                   "or retro look. 0 = off (values below 2 count as off).");
        }

        void reset_colour(Config& c)
        {
            c.picture_saturation = 1.0f;
            c.picture_fake_hdr = 0.0f;
            c.picture_vibrance = 0.0f;
            c.picture_temperature = 0.0f;
            c.picture_tint = 0.0f;
            c.picture_lift = 0.0f;
            c.picture_gamma = 1.0f;
            c.picture_gain = 1.0f;
            c.picture_lut[0] = L'\0';
            c.picture_lut_strength = 1.0f;
            c.picture_posterize = 0.0f;
            const wchar_t* keys[][2] = {
                { L"picture_saturation", L"1" }, { L"picture_fake_hdr", L"0" },
                { L"picture_vibrance", L"0" }, { L"picture_temperature", L"0" },
                { L"picture_tint", L"0" }, { L"picture_lift", L"0" },
                { L"picture_gamma", L"1" }, { L"picture_gain", L"1" },
                { L"picture_lut", L"" }, { L"picture_lut_strength", L"1" },
                { L"picture_posterize", L"0" } };
            for (const auto& k : keys)
                config_save_setting(L"vr", k[0], k[1]);
        }

        void scale_section(Config& c)
        {
            slider("World scale", &c.world_scale, 100.0f, 600.0f, "%.0f",
                   L"vr", L"world_scale",
                   "Game units per metre. Lara is about 510 units tall, so "
                   "291 makes her 1.75 m. Higher makes the world smaller.");
            slider("Head movement scale", &c.head_position_scale, 0.0f, 3.0f,
                   "%.2f", L"vr", L"head_position_scale",
                   "How far the view moves for your head's movement. 1 is "
                   "one to one.");
            slider("Head rotation scale", &c.head_rotation_scale, 0.5f, 2.0f,
                   "%.2f", L"vr", L"head_rotation_scale",
                   "How far the view turns for your head's turn. Anything "
                   "but 1 is uncomfortable for most people.");
        }

        // Everything that only matters from Lara's eyes. Each control here
        // is read every frame, so it applies at once.
        void first_person_section(Config& c)
        {
            if (!c.hands_on_controllers)
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                                   "Hands on controllers is off (Controls "
                                   "tab): her hands play the game's animation, "
                                   "so the Hands settings do nothing.");
            ImGui::SeparatorText("Body");
            int body = c.first_person_full_body ? 1 : 0;
            if (ImGui::Combo("What you see of Lara", &body,
                             "Hands only\0Full body\0"))
                config_set_full_body(body == 1);
            help("Hands only draws just her hands. Full body draws all of her "
                 "except the head, with her arms bent to reach your hands.");
            slider("Eye height", &c.first_person_eye_height,
                   -100.0f, 180.0f, "%.0f units", L"vr",
                   L"first_person_eye_height",
                   "Eye height above Lara's neck joint, about 3 units per "
                   "cm. Lower it if the view sits too high on her body.");

            ImGui::SeparatorText("Hands");
            toggle("Hands follow your controllers",
                   &c.first_person_tracked_hands, L"vr",
                   L"first_person_tracked_hands",
                   "First person only. Off: her arms keep the game's "
                   "animation. Needs Hands on controllers.");
            if (g_adv)
            {
                ImGui::BeginDisabled(!c.first_person_full_body);
                slider("Arm stretch", &c.first_person_arm_stretch,
                       1.0f, 2.0f, "x%.2f", L"vr", L"first_person_arm_stretch",
                       "Full body only: how much her arms may lengthen so her "
                       "hands reach your controllers without stretching at the "
                       "wrist. 1 = off.");
                ImGui::EndDisabled();
            }

            ImGui::SeparatorText("Moving your body");
            toggle("Roomscale", &c.roomscale, L"vr", L"roomscale",
                   "Walking around your room moves Lara, stopped by walls.");
            ImGui::BeginDisabled(!c.roomscale);
            if (g_adv)
                slider("Lean deadzone", &c.roomscale_deadzone, 0.02f,
                       0.6f, "%.2f m", L"vr", L"roomscale_deadzone",
                       "Leaning this far moves only your head; beyond it "
                       "Lara moves to you.");
            toggle("Walk with her animations", &c.roomscale_walk, L"vr",
                   L"roomscale_walk",
                   "A real step of more than 0.4 m is walked by the game "
                   "itself, so Lara turns and walks normally.");
            ImGui::EndDisabled();
            toggle("Crouch for real", &c.physical_crouch, L"vr",
                   L"physical_crouch",
                   "Crouching about 35 cm down makes Lara crouch.");

            ImGui::SeparatorText("View");
            bool hardcore = c.first_person_hardcore;
            if (ImGui::Checkbox("Hardcore view", &hardcore))
                config_set_first_person_hardcore(hardcore);
            help("The view turns with Lara through flips, rolls and spins "
                 "instead of staying level.");
            if (g_adv)
            {
                ImGui::BeginDisabled(!c.first_person_hardcore);
                slider("Hardcore threshold",
                       &c.first_person_hardcore_threshold, 0.0f, 60.0f,
                       "%.0f deg", L"vr", L"first_person_hardcore_threshold",
                       "Tilts smaller than this stay level (walking); bigger "
                       "ones are followed.");
                ImGui::EndDisabled();
                toggle("Keep the view up on a ledge pull-up",
                       &c.first_person_mantle_smoothing, L"vr",
                       L"first_person_mantle_smoothing",
                       "Holds the view at standing height while Lara kneels "
                       "at the top of a ledge. Off follows the game's "
                       "animation.");
            }

            ImGui::SeparatorText("Play");
            int secure = c.auto_secure_catch;
            if (ImGui::Combo("One-hand catches", &secure,
                             "Grab to secure\0Bars secure themselves\0"
                             "Bars and ledges secure themselves\0"))
            {
                c.auto_secure_catch = secure;
                config_save_setting(L"vr", L"auto_secure_catch",
                    secure == 1 ? L"bars" : secure == 2 ? L"all" : L"off");
            }
            help("The game's quick-grab prompt when Lara catches something "
                 "with one hand.");
            toggle("No bullet spread", &c.first_person_no_spread, L"vr",
                   L"first_person_no_spread",
                   "Shots go exactly where the gun points. Off keeps the "
                   "game's random spread.");
        }

        void hud_section(Config& c)
        {
            slider("Menu scale", &c.ui_scale, 0.1f, 2.0f, "%.2f",
                   L"vr", L"ui_scale", "Size of menus, loading screens and "
                   "movies in the headset.");
            slider("HUD scale", &c.hud_scale, 0.1f, 2.0f, "%.2f",
                   L"vr", L"hud_scale", "Size of the gameplay HUD (health, "
                   "ammo, prompts).");
            if (g_adv)
                slider("Binocular scale", &c.binocular_scale, 0.1f, 2.0f,
                       "%.2f", L"vr", L"binocular_scale", "Size of the "
                       "binocular viewfinder. Separate from the HUD and "
                       "menus.");
            slider("HUD follow", &c.hud_follow_degrees, 0.0f, 90.0f,
                   "%.0f deg", L"vr", L"hud_follow_degrees",
                   "The gameplay HUD stays where it is while you look within "
                   "this many degrees of it, then glides back in front of "
                   "you. 0 = stuck to your head. The binoculars always stay "
                   "fixed to your head.");
            toggle("Lock HUD height", &c.hud_lock_height, L"vr",
                   L"hud_lock_height",
                   "The gameplay HUD turns left and right with you but "
                   "ignores looking up and down, so you can glance down at "
                   "it like a dashboard.");
            slider("HUD height", &c.hud_height_degrees, -60.0f, 60.0f,
                   "%.0f deg", L"vr", L"hud_height_degrees",
                   "Swings the gameplay HUD up or down around your head. "
                   "Negative = below eye level. With Lock HUD height this "
                   "is measured from level, otherwise from where you look.");
            if (g_adv)
                toggle("Pause menu fixed in the room", &c.pause_world_locked,
                       L"vr", L"pause_world_locked",
                       "On: the pause menu stays level where you were looking "
                       "when it opened, like the main menu. Off: it follows "
                       "the headset. The gameplay HUD has its own HUD follow "
                       "above.");
            toggle("Point at menus", &c.menu_pointer, L"vr", L"menu_pointer",
                   "Point a controller at the game's main and pause menus and "
                   "pull its trigger to click. The thumbstick and buttons "
                   "still work.");
            slider("Menu distance", &c.menu_distance, 0.5f, 10.0f, "%.1f m",
                   L"vr", L"menu_distance",
                   "How far away the main and pause menus are. They keep the "
                   "same apparent size.");
            toggle("VR menu look", &c.menu_style, L"vr", L"menu_style",
                   "On: the main and pause menus in a dark panel with a "
                   "bronze frame and a gold highlight. Off: the game's own "
                   "look.");
            if (c.menu_style)
            {
                slider("Menu darkness", &c.menu_opacity, 0.2f, 1.0f, "%.2f",
                       L"vr", L"menu_opacity",
                       "How dark the menu panels are. 1 = nothing behind them "
                       "shows through.");
                toggle("Blur behind menus", &c.menu_blur, L"vr", L"menu_blur",
                       "Blurs what shows through the menu panels.");
            }
            toggle("Main menu platform", &c.menu_platform, L"vr",
                   L"menu_platform",
                   "Stand on a platform on the main menu. Which one depends on "
                   "the level you last played.");
            if (c.menu_platform)
            {
                slider("Platform size", &c.menu_platform_size, 2.0f, 20.0f,
                       "%.1f m", L"vr", L"menu_platform_size",
                       "How far across the platform is.");
                slider("Platform floor below you", &c.menu_platform_height,
                       0.3f, 3.0f, "%.2f m", L"vr", L"menu_platform_height",
                       "How far below your head its floor is. Set it to your "
                       "eye height so the floor meets your feet.");
                slider("Platform turn", &c.menu_platform_turn, -180.0f,
                       180.0f, "%.0f deg", L"vr", L"menu_platform_turn",
                       "Turns the platform round you. 0 = its open corner "
                       "straight ahead.");
                toggle("Scenery can cover the platform",
                       &c.menu_platform_scenery, L"vr",
                       L"menu_platform_scenery",
                       "On: Lara and the rocks of the title scene hide the "
                       "platform where they are nearer. Off: it is always "
                       "drawn over them.");
            }
            toggle("Main menu laid out for VR", &c.menu_layout, L"vr",
                   L"menu_layout",
                   "On: the main menu turned to the left, "
                   "Lara standing on the platform to the right. Off: where "
                   "the game puts them on a monitor.");
            if (c.menu_layout)
            {
                slider("Menu to the left", &c.menu_turn, -60.0f, 60.0f,
                       "%.0f deg", L"vr", L"menu_turn",
                       "How far the main menu is turned to your left.");
                slider("Lara's distance", &c.menu_lara_distance, 0.5f, 10.0f,
                       "%.1f m", L"vr", L"menu_lara_distance",
                       "How far from you Lara stands on the main menu.");
                slider("Lara to the right", &c.menu_lara_side, -180.0f,
                       180.0f, "%.0f deg", L"vr", L"menu_lara_side",
                       "How far to your right she stands.");
                slider("Lara turned", &c.menu_lara_turn, -180.0f, 180.0f,
                       "%.0f deg", L"vr", L"menu_lara_turn",
                       "Turns her on the spot.");
                slider("Lara up / down", &c.menu_lara_up, -1.5f, 1.5f,
                       "%.2f m", L"vr", L"menu_lara_up",
                       "Raises or lowers her if her feet miss the floor.");
                slider("Outfit preview distance", &c.menu_model_distance,
                       0.4f, 1.0f, "%.2f", L"vr", L"menu_model_distance",
                       "How far the outfit screen's preview Lara stands, as "
                       "a share of the menu's distance. She keeps her place "
                       "and size against the menu.");
                slider("Scenery turn", &c.menu_scene_turn, -180.0f, 180.0f,
                       "%.0f deg", L"vr", L"menu_scene_turn",
                       "Turns the scenery round you, to centre the "
                       "waterfall.");
            }
            toggle("Hide the gameplay HUD", &c.hide_gameplay_hud, L"vr",
                   L"hide_gameplay_hud",
                   "Turns off the head-locked gameplay HUD (health, ammo, "
                   "prompts) completely. World markers, the binocular view "
                   "and menus are not affected.");
        }

        void view_section(Config& c)
        {
            static const char* const kThird[3] = { "Classic", "Shoulder",
                                                   "Board" };
            const int third = camera_third_person_mode();
            ImGui::Text("Now: %s", camera_view_first_person()
                ? "First person" : kThird[third >= 0 && third <= 2 ? third : 0]);
            ImGui::SameLine();
            ImGui::BeginDisabled(ui_menu_active() ||
                                 ui_loading_screen_active());
            if (ImGui::Button("Switch view"))
                camera_toggle_view("settings menu");
            ImGui::EndDisabled();
            help("The same as the view switch on the controller. Not during "
                 "the game's menus or loading.");
            int mode = c.view_cycle_all ? 3 : c.third_person_mode;
            if (ImGui::Combo("View switch goes to", &mode,
                             "First person and Classic\0"
                             "First person and Shoulder\0"
                             "First person and Board\0"
                             "All four in turn\0"))
            {
                config_set_third_person_mode(mode);
                camera_set_third_person_mode(mode);
            }
            help("All four in turn: Classic, Shoulder, Board, First person.");
            int start = c.start_view;
            if (ImGui::Combo("Start in", &start,
                             "First person\0Classic\0Shoulder\0Board\0"))
            {
                config_set_start_view(start);
                // A pair has one third-person view: the start one becomes it.
                if (start >= 1 && !c.view_cycle_all)
                {
                    config_set_third_person_mode(start - 1);
                    camera_set_third_person_mode(start - 1);
                }
            }
            help("The view the game starts in (from the next level load or "
                 "start). The view switch still changes it while you play.");
            if (!g_adv)
                return;
            slider("Glide between views", &c.view_transition_seconds, 0.0f,
                   2.0f, "%.2f s", L"vr", L"view_transition_seconds",
                   "How long a view switch takes to glide from one view to "
                   "the next. 0 cuts instantly.");
            slider("View switch hold", &c.view_switch_hold, 0.15f, 2.0f,
                   "%.2f s", L"vr", L"view_switch_hold",
                   "Controller scheme: hold the right stick's click this long "
                   "to switch view. A quick click recentres.");
        }

        // A third-person default (where a recentre puts that view): the
        // view takes it live while dragging and keeps it after.
        void default_slider(const char* label, float* value, float low,
                            float high, const char* format,
                            const wchar_t* key, const char* tip, int mode,
                            int what)
        {
            if (ImGui::SliderFloat(label, value, low, high, format,
                                   ImGuiSliderFlags_AlwaysClamp))
                camera_tp_apply_default(mode, what, false);
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                save_float(L"vr", key, *value);
                camera_tp_apply_default(mode, what, true);
            }
            help(tip);
        }

        void camera_section(Config& c)
        {
            ImGui::SeparatorText("Moving the camera");
            slider("Camera speed", &c.camera_speed, 0.1f, 3.0f, "x%.2f",
                   L"vr", L"camera_speed",
                   "Third-person views: how fast the stick moves the camera "
                   "-- orbit, zoom, world scale and seat height all at once. "
                   "1 = normal.");
            slider("Camera smoothing", &c.third_person_smoothing, 0.0f, 0.5f,
                   "%.2f s", L"vr", L"third_person_smoothing",
                   "How softly the camera follows Lara's moves. 0 = rigid.");
            slider("Classic zoom speed", &c.classic_zoom_speed, 0.0f, 8.0f,
                   "%.2f", L"vr", L"classic_zoom_speed",
                   "Controller scheme, classic view: hold the right stick in "
                   "and push up/down to zoom. Higher is faster. 0 = off.");
            ImGui::SeparatorText("Defaults (on recentre)");
            ImGui::TextWrapped("Each view's default: where it starts, and "
                               "where a recentre (reset view) puts it back. "
                               "The stick and palm sliders move the view "
                               "from here until the next recentre.");
            toggle("Recentre puts the camera behind Lara",
                   &c.recenter_behind_lara, L"vr", L"recenter_behind_lara",
                   "Shoulder and board views: a recentre also swings the "
                   "camera round behind her, so she is in front of you, "
                   "with the defaults below. Off: they keep their heading. "
                   "Classic always swings behind her.");
            slider("Recentre glide", &c.recenter_same_view_seconds, 0.0f,
                   1.0f, "%.2f s", L"vr", L"recenter_same_view_seconds",
                   "How long a recentre in the same view takes to glide "
                   "into place. 0 snaps.");
            static const char* const kZoomTip =
                "Camera distance multiple: below 1 is closer, above 1 "
                "further. A recentre returns to this default.";
            ImGui::SeparatorText("Classic camera");
            default_slider("Default zoom##classic", &c.classic_zoom, 0.3f,
                           1.5f, "x%.2f", L"classic_zoom", kZoomTip, 0, 0);
            ImGui::SeparatorText("Shoulder camera");
            slider("Distance behind", &c.shoulder_distance, 0.3f, 6.0f,
                   "%.2f m", L"vr", L"shoulder_distance",
                   "How far behind her the camera sits, at zoom x1.");
            default_slider("Default zoom##shoulder", &c.shoulder_zoom, 0.3f,
                           1.5f, "x%.2f", L"shoulder_zoom", kZoomTip, 1, 0);
            default_slider("Default height##shoulder", &c.shoulder_height,
                           -1.0f, 2.0f, "%.2f m", L"shoulder_height",
                           "How far above her the camera sits. A recentre "
                           "returns to this default.", 1, 1);
            default_slider("Default side (right)", &c.shoulder_side, -1.0f,
                           1.0f, "%.2f m", L"shoulder_side",
                           "How far to her right the camera sits (negative: "
                           "left). A recentre returns to this default.", 1, 2);
            ImGui::SeparatorText("Board camera");
            default_slider("Default Lara's height", &c.board_lara_height_cm,
                           7.0f, 100.0f, "%.0f cm", L"board_lara_height_cm",
                           "The board's default scale: how tall Lara "
                           "appears on the tabletop. A recentre returns to "
                           "this default.", 2, 3);
            slider("Seat distance", &c.board_distance, 0.0f, 3.0f, "%.2f m",
                   L"vr", L"board_distance",
                   "How far back you sit from her, at zoom x1.");
            default_slider("Default zoom##board", &c.board_zoom, 0.3f, 1.5f,
                           "x%.2f", L"board_zoom", kZoomTip, 2, 0);
            default_slider("Default seat height", &c.board_height, 0.0f,
                           3.0f, "%.2f m", L"board_height",
                           "How far above her you sit. A recentre returns to "
                           "this default.", 2, 1);
        }

        // Soft-part presets. High is the tuning the user settled on
        // (2026-10-14); the others step evenly either side of it.
        struct SoftPreset
        {
            const char* name;
            bool on;
            float angle, sway_hz, damping, stretch, ripple;
        };
        const SoftPreset kSoftPresets[] = {
            { "Off",    false, 21.8f, 2.6f, 0.47f, 0.50f, 0.40f },
            { "Low",    true,   4.0f, 3.5f, 0.65f, 0.12f, 0.12f },
            { "Medium", true,  14.0f, 3.0f, 0.53f, 0.35f, 0.30f },
            { "High",   true,  21.8f, 2.6f, 0.47f, 0.50f, 0.40f },
            { "Max",    true,  30.0f, 2.2f, 0.40f, 0.70f, 0.60f },
        };

        bool near_value(float a, float b)
        {
            return std::fabs(a - b) < 0.006f;
        }

        void apply_soft_preset(Config& c, const SoftPreset& preset)
        {
            c.body_soft = preset.on;
            config_save_setting(L"vr", L"body_soft", preset.on ? L"1" : L"0");
            if (!preset.on)
                return;             // Off keeps the tuning for next time
            c.body_soft_angle = preset.angle;
            c.body_soft_sway_hz = preset.sway_hz;
            c.body_soft_damping = preset.damping;
            c.body_soft_stretch = preset.stretch;
            c.body_soft_ripple = preset.ripple;
            save_float(L"vr", L"body_soft_angle", preset.angle);
            save_float(L"vr", L"body_soft_sway_hz", preset.sway_hz);
            save_float(L"vr", L"body_soft_damping", preset.damping);
            save_float(L"vr", L"body_soft_stretch", preset.stretch);
            save_float(L"vr", L"body_soft_ripple", preset.ripple);
        }

        bool soft_preset_matches(const Config& c, const SoftPreset& p)
        {
            if (!p.on)
                return !c.body_soft;
            return c.body_soft && near_value(c.body_soft_angle, p.angle) &&
                near_value(c.body_soft_sway_hz, p.sway_hz) &&
                near_value(c.body_soft_damping, p.damping) &&
                near_value(c.body_soft_stretch, p.stretch) &&
                near_value(c.body_soft_ripple, p.ripple);
        }

        // A row of preset buttons, the one that matches the current settings
        // lit. Returns the index pressed, or -1.
        int preset_row(const char* const* names, int count, int active)
        {
            int pressed = -1;
            for (int i = 0; i < count; ++i)
            {
                ImGui::SameLine();
                const bool lit = i == active;
                if (lit)
                    ImGui::PushStyleColor(ImGuiCol_Button,
                        ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                if (ImGui::Button(names[i]))
                    pressed = i;
                if (lit)
                    ImGui::PopStyleColor();
            }
            return pressed;
        }

        void soft_presets(Config& c)
        {
            ImGui::PushID("soft");
            ImGui::TextUnformatted("Preset");
            static const char* const names[5] = { "Off", "Low", "Medium",
                                                  "High", "Max" };
            int active = -1;
            for (int i = 0; i < 5; ++i)
                if (soft_preset_matches(c, kSoftPresets[i]))
                {
                    active = i;
                    break;
                }
            const int pressed = preset_row(names, 5, active);
            if (pressed >= 0)
                apply_soft_preset(c, kSoftPresets[pressed]);
            ImGui::PopID();
            help("Sets the chest's limit, sideways looseness and "
                 "damping together. The sliders below still fine-tune.");
        }

        // Rear presets. High is the tuning the user settled on (2026-11-23).
        // The presets mostly keep the same spring (the up-down spring,
        // where it stiffens: max lag, the landing ramp) so they keep the
        // same weight; what changes is how far the motion shows: the gain,
        // with the absolute limit scaled by the same ratio so the round-off
        // has the same shape (user: less movement, not a stiffer spring).
        // Low and Medium also cut the sideways share hardest, and settle a
        // little sooner (slightly quicker, better damped: user 2026-11-23).
        // Low is the user's own tuning (2026-11-23): almost no back-forward
        // share, little inward pull, a short max lag. The presets only set
        // the motion: the shape is left as it is. Off stops the motion and
        // keeps the shape.
        struct RearPreset
        {
            const char* name;
            bool on;
            float hz, damping, gain, max_cm, limit_cm, dent;
            float up_speed, up_damping, event_cm, stride;
            float side, up, back, inward;
        };
        const RearPreset kRearPresets[] = {
            { "Off",    false, 3.2f, 0.29f, 0.66f, 4.4f, 2.0f, 0.62f,
              1.35f, 1.4f, 2.0f, 0.80f, 0.74f, 0.93f, 1.0f, 0.5f },
            { "Low",    true,  3.5f, 0.49f, 0.28f, 1.3f, 0.9f, 0.62f,
              1.73f, 1.41f, 2.0f, 0.47f, 0.45f, 0.93f, 0.02f, 0.12f },
            { "Medium", true,  3.35f, 0.33f, 0.45f, 4.4f, 1.35f, 0.62f,
              1.35f, 1.4f, 2.0f, 0.75f, 0.62f, 0.93f, 1.0f, 0.5f },
            { "High",   true,  3.2f, 0.29f, 0.66f, 4.4f, 2.0f, 0.62f,
              1.35f, 1.4f, 2.0f, 0.80f, 0.74f, 0.93f, 1.0f, 0.5f },
            { "Max",    true,  3.2f, 0.29f, 0.83f, 4.4f, 2.5f, 0.62f,
              1.35f, 1.4f, 2.0f, 0.80f, 0.74f, 0.93f, 1.0f, 0.5f },
        };

        // Rear shape presets (2026-11-23): her shape at rest, apart from the
        // motion. Off is the mesh as modelled (the motion carries on); Low to
        // High fuller, wider at the hips (flare, cleft kept) and a slightly
        // deeper, closed cleft. Every preset also puts the region settings
        // back to the defaults (the user's 2026-11-23 tuning, which brings
        // the hip area into the motion), so a preset always looks the same.
        struct RearShapePreset
        {
            const char* name;
            float fullness_cm, flare_cm, cleft_close_cm, cleft_cm;
        };
        const RearShapePreset kRearShapePresets[] = {
            { "Off",    0.0f, 0.0f, 0.0f,  0.0f },
            { "Low",    0.5f, 0.2f, 0.1f,  0.15f },
            { "Medium", 1.0f, 0.4f, 0.2f,  0.3f },
            { "High",   1.5f, 0.6f, 0.3f,  0.4f },
        };
        struct RearShapeShared
        {
            const wchar_t* key;
            float value;
            float Config::*field;
        };
        const RearShapeShared kRearShapeShared[] = {
            { L"body_rear_size", 1.21f, &Config::body_rear_size },
            { L"body_rear_width", 1.12f, &Config::body_rear_width },
            // Height (body_rear_lift_cm) and tallness (body_rear_height) are
            // left to the user: they do not change with fullness (user
            // 2026-11-23).
            { L"body_rear_spread_cm", 8.0f, &Config::body_rear_spread_cm },
            { L"body_rear_core", 0.14f, &Config::body_rear_core },
            { L"body_rear_seam_cm", 1.0f, &Config::body_rear_seam_cm },
            { L"body_rear_seam_inset_cm", 0.0f,
              &Config::body_rear_seam_inset_cm },
            { L"body_rear_cleft_width_cm", 2.0f,
              &Config::body_rear_cleft_width_cm },
            { L"body_rear_flare_start_cm", 3.9f,
              &Config::body_rear_flare_start_cm },
        };

        void apply_rear_shape_preset(Config& c, const RearShapePreset& p)
        {
            if (!c.body_rear)
            {
                c.body_rear = true;
                config_save_setting(L"vr", L"body_rear", L"1");
            }
            c.body_rear_fullness_cm = p.fullness_cm;
            c.body_rear_flare_cm = p.flare_cm;
            c.body_rear_cleft_close_cm = p.cleft_close_cm;
            c.body_rear_cleft_cm = p.cleft_cm;
            save_float(L"vr", L"body_rear_fullness_cm", p.fullness_cm);
            save_float(L"vr", L"body_rear_flare_cm", p.flare_cm);
            save_float(L"vr", L"body_rear_cleft_close_cm", p.cleft_close_cm);
            save_float(L"vr", L"body_rear_cleft_cm", p.cleft_cm);
            for (const RearShapeShared& s : kRearShapeShared)
            {
                c.*(s.field) = s.value;
                save_float(L"vr", s.key, s.value);
            }
        }

        bool rear_shape_preset_matches(const Config& c,
                                       const RearShapePreset& p)
        {
            if (!c.body_rear)
                return false;
            for (const RearShapeShared& s : kRearShapeShared)
                if (!near_value(c.*(s.field), s.value))
                    return false;
            return near_value(c.body_rear_fullness_cm, p.fullness_cm) &&
                near_value(c.body_rear_flare_cm, p.flare_cm) &&
                near_value(c.body_rear_cleft_close_cm, p.cleft_close_cm) &&
                near_value(c.body_rear_cleft_cm, p.cleft_cm);
        }

        void rear_shape_presets(Config& c)
        {
            ImGui::PushID("rear_shape");
            ImGui::TextUnformatted("Rear shape preset");
            static const char* const names[4] = { "Off", "Low", "Medium",
                                                  "High" };
            int active = -1;
            for (int i = 0; i < 4; ++i)
                if (rear_shape_preset_matches(c, kRearShapePresets[i]))
                {
                    active = i;
                    break;
                }
            const int pressed = preset_row(names, 4, active);
            if (pressed >= 0)
                apply_rear_shape_preset(c, kRearShapePresets[pressed]);
            ImGui::PopID();
            help("Sets her shape at rest: fullness, hip flare and the cleft, "
                 "with the region settings below put back to their defaults "
                 "(except height and tallness, which stay as you set them). "
                 "Off is her mesh as modelled. The motion is not changed. "
                 "The sliders below still fine-tune.");
        }

        void apply_rear_preset(Config& c, const RearPreset& preset)
        {
            c.body_rear_motion = preset.on;
            config_save_setting(L"vr", L"body_rear_motion",
                                preset.on ? L"1" : L"0");
            if (!preset.on)
                return;             // Off keeps the tuning for next time
            if (!c.body_rear)
            {
                // The springs need the rear on (it was the old Off).
                c.body_rear = true;
                config_save_setting(L"vr", L"body_rear", L"1");
            }
            c.body_rear_hz = preset.hz;
            c.body_rear_damping = preset.damping;
            c.body_rear_gain = preset.gain;
            c.body_rear_max_cm = preset.max_cm;
            c.body_rear_limit_cm = preset.limit_cm;
            c.body_rear_dent = preset.dent;
            c.body_rear_up_speed = preset.up_speed;
            c.body_rear_up_damping = preset.up_damping;
            c.body_rear_event_cm = preset.event_cm;
            c.body_rear_stride = preset.stride;
            c.body_rear_side = preset.side;
            c.body_rear_up = preset.up;
            c.body_rear_back = preset.back;
            c.body_rear_inward = preset.inward;
            save_float(L"vr", L"body_rear_back", preset.back);
            save_float(L"vr", L"body_rear_inward", preset.inward);
            save_float(L"vr", L"body_rear_side", preset.side);
            save_float(L"vr", L"body_rear_up", preset.up);
            save_float(L"vr", L"body_rear_up_speed", preset.up_speed);
            save_float(L"vr", L"body_rear_up_damping", preset.up_damping);
            save_float(L"vr", L"body_rear_event_cm", preset.event_cm);
            save_float(L"vr", L"body_rear_stride", preset.stride);
            save_float(L"vr", L"body_rear_hz", preset.hz);
            save_float(L"vr", L"body_rear_damping", preset.damping);
            save_float(L"vr", L"body_rear_gain", preset.gain);
            save_float(L"vr", L"body_rear_max_cm", preset.max_cm);
            save_float(L"vr", L"body_rear_limit_cm", preset.limit_cm);
            save_float(L"vr", L"body_rear_dent", preset.dent);
        }

        bool rear_preset_matches(const Config& c, const RearPreset& p)
        {
            const bool moving = c.body_rear && c.body_rear_motion;
            if (!p.on)
                return !moving;
            return moving && near_value(c.body_rear_hz, p.hz) &&
                near_value(c.body_rear_damping, p.damping) &&
                near_value(c.body_rear_gain, p.gain) &&
                near_value(c.body_rear_max_cm, p.max_cm) &&
                near_value(c.body_rear_limit_cm, p.limit_cm) &&
                near_value(c.body_rear_dent, p.dent) &&
                near_value(c.body_rear_up_speed, p.up_speed) &&
                near_value(c.body_rear_up_damping, p.up_damping) &&
                near_value(c.body_rear_event_cm, p.event_cm) &&
                near_value(c.body_rear_stride, p.stride) &&
                near_value(c.body_rear_side, p.side) &&
                near_value(c.body_rear_up, p.up) &&
                near_value(c.body_rear_back, p.back) &&
                near_value(c.body_rear_inward, p.inward);
        }

        void rear_presets(Config& c)
        {
            ImGui::PushID("rear");
            ImGui::TextUnformatted("Rear physics preset");
            static const char* const names[5] = { "Off", "Low", "Medium",
                                                  "High", "Max" };
            int active = -1;
            for (int i = 0; i < 5; ++i)
                if (rear_preset_matches(c, kRearPresets[i]))
                {
                    active = i;
                    break;
                }
            const int pressed = preset_row(names, 5, active);
            if (pressed >= 0)
                apply_rear_preset(c, kRearPresets[pressed]);
            ImGui::PopID();
            help("Sets the rear's speed, damping, gain, max lag, absolute "
                 "max, dent, up-down spring, big motion ramp and stride "
                 "bounce together; the shape is not changed. Off "
                 "stops the motion, keeps the shape and keeps the tuning. "
                 "The sliders below still fine-tune.");
        }

        // One "Physics" amount for everything soft: the chest spring (first
        // person), the soft parts and the rear all take the same step.
        void apply_physics_preset(Config& c, int index)
        {
            apply_soft_preset(c, kSoftPresets[index]);
            apply_rear_preset(c, kRearPresets[index]);
            c.body_spring = index != 0;
            config_save_setting(L"vr", L"body_spring",
                                c.body_spring ? L"1" : L"0");
        }

        void physics_presets(Config& c)
        {
            ImGui::PushID("physics");
            ImGui::TextUnformatted("Physics");
            static const char* const names[5] = { "Off", "Low", "Medium",
                                                  "High", "Max" };
            int active = -1;
            for (int i = 0; i < 5; ++i)
                if (soft_preset_matches(c, kSoftPresets[i]) &&
                    rear_preset_matches(c, kRearPresets[i]) &&
                    c.body_spring == (i != 0))
                {
                    active = i;
                    break;
                }
            const int pressed = preset_row(names, 5, active);
            if (pressed >= 0)
                apply_physics_preset(c, pressed);
            ImGui::PopID();
            help("How much her chest and rear move and bounce, "
                 "in first and third person and under your hands. Off stops "
                 "the motion; the rear's shape settings stay as they are. "
                 "No button lit means the advanced settings have been tuned "
                 "by hand.");
        }

        void rear_physics_section(Config& c);
        void rear_shape_section(Config& c);

        void body_section(Config& c)
        {
            if (tr7_menu_hook_present())
            {
                // The menu hook's outfit switch, here as well as in the mod
                // menu: back, the model she wears now, next.
                ImGui::TextUnformatted("Outfit");
                ImGui::SameLine();
                if (ImGui::Button("<"))
                    tr7_previous_outfit();
                ImGui::SameLine();
                char outfit[64];
                ImGui::TextUnformatted(tr7_current_outfit_name(outfit,
                    sizeof(outfit)) ? outfit : "-");
                ImGui::SameLine();
                if (ImGui::Button(">"))
                    tr7_next_outfit();
                help("Back and next through the game's outfits for this "
                     "level (with a model mod, its models too).");
                ImGui::Spacing();
            }
            physics_presets(c);
            if (!g_adv)
                return;
            // Advanced: each part's presets; the fine-tuning sliders only
            // with Show debug settings (user 2026-11-24).
            toggle("Show debug settings", &c.overlay_body_debug, L"vr",
                   L"overlay_body_debug",
                   "Shows every fine-tuning slider under the chest and rear "
                   "presets. Off = the presets only; the values are kept.");
            if (ImGui::CollapsingHeader("Chest physics"))
            {
                soft_presets(c);
                if (c.overlay_body_debug)
                {
                ImGui::Spacing();
                slider("Spring limit", &c.body_spring_angle, 0.0f,
                       15.0f, "%.1f deg", L"vr", L"body_spring_angle",
                       "First-person full body: how far her chest sways on "
                       "its spring.");
                slider("Bounce limit", &c.body_soft_angle, 0.0f, 30.0f,
                       "%.1f deg", L"vr", L"body_soft_angle", nullptr);
                slider("Squash and stretch", &c.body_soft_stretch, 0.0f, 1.0f,
                       "%.2f", L"vr", L"body_soft_stretch",
                       "Shape change as well as swing: longer and narrower "
                       "pulled out, shorter and wider pushed in, same volume.");
                slider("Ripple", &c.body_soft_ripple, 0.0f, 1.0f, "%.2f", L"vr",
                       L"body_soft_ripple",
                       "A lighter second motion on top of the swing: the outer "
                       "part catching up and overrunning.");
                slider("Sideways looseness", &c.body_soft_sway_hz, 0.8f, 4.0f,
                       "%.1f Hz", L"vr", L"body_soft_sway_hz",
                       "Side-to-side spring rate. Lower swings wider and slower "
                       "and is carried by her stride; 3 is the old, stiff value.");
                slider("Damping", &c.body_soft_damping, 0.03f, 1.0f, "%.2f",
                       L"vr", L"body_soft_damping",
                       "How quickly a swing dies away. Lower rings longer; 0.22 "
                       "is the old value.");
                }
            }
            if (ImGui::CollapsingHeader("Rear physics"))
                rear_physics_section(c);
            if (ImGui::CollapsingHeader("Rear shape"))
                rear_shape_section(c);
        }

        // The rear's motion: the springs, how much of each axis shows, the
        // hands' dent.
        void rear_physics_section(Config& c)
        {
            rear_presets(c);
            if (!c.overlay_body_debug)
                return;
            slider("Rear speed", &c.body_rear_hz, 0.5f, 8.0f, "%.1f Hz",
                   L"vr", L"body_rear_hz",
                   "How fast a cheek bounces. Lower is softer and slower.");
            slider("Rear damping", &c.body_rear_damping, 0.05f, 1.5f, "%.2f",
                   L"vr", L"body_rear_damping",
                   "How quickly a bounce dies away.");
            slider("Rear gain", &c.body_rear_gain, 0.0f, 3.0f, "%.2f", L"vr",
                   L"body_rear_gain",
                   "The overall amount of movement: all of it scales with "
                   "this (0 = none). Use this, not the size, to move less.");
            slider("Rear max lag", &c.body_rear_max_cm, 0.0f, 8.0f, "%.1f cm",
                   L"vr", L"body_rear_max_cm",
                   "The most a cheek lags behind, at her size.");
            slider("Rear absolute max", &c.body_rear_limit_cm, 0.5f, 8.0f,
                   "%.1f cm", L"vr", L"body_rear_limit_cm",
                   "The most any point of the cheeks ever moves from rest, "
                   "however hard a hand pulls or high the gain is. Motion "
                   "eases toward it rather than stopping at it.");
            slider("Side to side", &c.body_rear_side, 0.0f, 2.0f, "%.2f",
                   L"vr", L"body_rear_side",
                   "How much of the motion is kept along her side axis.");
            slider("Back and forth", &c.body_rear_back, 0.0f, 2.0f, "%.2f",
                   L"vr", L"body_rear_back",
                   "How much of the motion is kept along her forward axis.");
            slider("Up and down", &c.body_rear_up, 0.0f, 2.0f, "%.2f",
                   L"vr", L"body_rear_up",
                   "How much of the motion is kept along her up axis.");
            slider("Inward", &c.body_rear_inward, 0.0f, 1.0f, "%.2f", L"vr",
                   L"body_rear_inward",
                   "How much of the motion into her body (toward the "
                   "pelvis) is kept, hands included. 0 = none.");
            slider("Big motion ramp", &c.body_rear_event_cm, 0.0f, 4.0f,
                   "%.2f cm", L"vr", L"body_rear_event_cm",
                   "Jumps, landings and being carried show at full strength: "
                   "the gain and the side / back / up amounts ease up to 1 "
                   "as a cheek's lag grows to this length, while walking "
                   "keeps the tuned amounts. 0 = off; try about 2.");
            slider("Up-down speed", &c.body_rear_up_speed, 0.25f, 3.0f,
                   "x%.2f", L"vr", L"body_rear_up_speed",
                   "The up-down bounce's speed as a multiple of Rear speed; "
                   "the sideways sway keeps Rear speed. Above 1 = a firmer, "
                   "quicker landing bounce under a soft sway. 1 = one "
                   "spring for all.");
            slider("Up-down damping", &c.body_rear_up_damping, 0.25f, 4.0f,
                   "x%.2f", L"vr", L"body_rear_up_damping",
                   "How quickly the up-down bounce dies away, as a multiple "
                   "of Rear damping. Higher = one drop and rebound on a "
                   "landing, not a ring. 1 = as the sway.");
            slider("Stride bounce", &c.body_rear_stride, 0.0f, 1.0f, "%.2f",
                   L"vr", L"body_rear_stride",
                   "Each cheek follows its own thigh this much, so walking "
                   "and running lift them in turn instead of together. "
                   "0 = the hips only; try 0.3.");
            slider("Rear dent", &c.body_rear_dent, 0.0f, 2.0f, "%.2f", L"vr",
                   L"body_rear_dent",
                   "God mode: a fingertip dents her where it presses, as a "
                   "multiple of a fingertip. 0 = no dent.");
        }

        // The rear's shape at rest (fullness, hip flare, cleft) and the
        // region the motion moves.
        void rear_shape_section(Config& c)
        {
            toggle("Rear shape and physics", &c.body_rear, L"vr", L"body_rear",
                   "Off shows her stock mesh: no shape changes and no "
                   "motion.");
            rear_shape_presets(c);
            if (!c.overlay_body_debug)
                return;
            slider("Rear fullness", &c.body_rear_fullness_cm, -2.0f, 5.0f,
                   "%.1f cm", L"vr", L"body_rear_fullness_cm",
                   "How far the cheeks stand out at rest (her real size): "
                   "the baseline size. Minus = slimmer.");
            slider("Hip flare", &c.body_rear_flare_cm, -3.0f, 5.0f, "%.1f cm",
                   L"vr", L"body_rear_flare_cm",
                   "Fills the outer cheeks toward the hips, for more curve "
                   "between hip and cheek. A stretch away from her middle "
                   "that starts at Flare start, so the cleft keeps its "
                   "width. 0 = as modelled.");
            slider("Flare start", &c.body_rear_flare_start_cm, 0.0f, 10.0f,
                   "%.1f cm", L"vr", L"body_rear_flare_start_cm",
                   "How far out from her middle the hip flare begins. More "
                   "keeps the inner cheeks and the cleft as they are.");
            slider("Cleft close", &c.body_rear_cleft_close_cm, 0.0f, 1.5f,
                   "%.2f cm", L"vr", L"body_rear_cleft_close_cm",
                   "Moves both cheeks toward her middle to close the gap at "
                   "the cleft. Above about 0.8 cm the skin there can fold "
                   "unless Seam cut is raised. 0 = as modelled.");
            slider("Cleft depth", &c.body_rear_cleft_cm, 0.0f, 3.0f, "%.2f cm",
                   L"vr", L"body_rear_cleft_cm",
                   "Pulls the cleft between the glutes into her body. 0 = as "
                   "modelled (magenta in the debug lines).");
            slider("Cleft width", &c.body_rear_cleft_width_cm, 0.5f, 6.0f,
                   "%.1f cm", L"vr", L"body_rear_cleft_width_cm",
                   "How far either side of the cleft that pull reaches.");
            slider("Seam cut", &c.body_rear_seam_cm, 0.0f, 4.0f, "%.1f cm",
                   L"vr", L"body_rear_seam_cm",
                   "Each cheek's shape and motion fade out this far past her "
                   "midline, so one cheek never moves the other. 0 = no cut.");
            slider("Seam inset", &c.body_rear_seam_inset_cm, 0.0f, 6.0f,
                   "%.1f cm", L"vr", L"body_rear_seam_inset_cm",
                   "Moves that cut outward: motion, fullness and flare fade "
                   "out this much further from the middle. Needs Seam cut "
                   "above 0.");
            ImGui::SeparatorText("Region that moves");
            slider("Rear height", &c.body_rear_lift_cm, -12.0f, 12.0f,
                   "%.1f cm", L"vr", L"body_rear_lift_cm",
                   "Moves the regions and the flare up (+) or down (-), cm. "
                   "0 = as fitted to her glutes.");
            slider("Rear spread", &c.body_rear_spread_cm, 0.0f, 16.0f,
                   "%.1f cm", L"vr", L"body_rear_spread_cm",
                   "8 = as fitted to her mesh; more moves each region out "
                   "from her middle.");
            slider("Rear size", &c.body_rear_size, 0.5f, 2.0f, "%.2f", L"vr",
                   L"body_rear_size",
                   "Size of the region that moves and fills out; 1 = fitted "
                   "to her glutes (top to crease, middle to outer edge).");
            slider("Rear width", &c.body_rear_width, 0.5f, 2.0f, "%.2f",
                   L"vr", L"body_rear_width", "The region's width, times "
                   "its size. 1 = fitted.");
            slider("Rear tallness", &c.body_rear_height, 0.5f, 2.0f, "%.2f",
                   L"vr", L"body_rear_height", "The region's height, times "
                   "its size. 1 = fitted.");
            slider("Rear core", &c.body_rear_core, 0.0f, 0.9f, "%.2f",
                   L"vr", L"body_rear_core", "How much of a region moves "
                   "fully before it eases out. 0 = an even ease from the "
                   "middle (the most natural).");
            slider("Touch zone", &c.body_rear_touch_cm, -3.0f, 3.0f,
                   "%.1f cm", L"vr", L"body_rear_touch_cm",
                   "God mode: grows (+) or shrinks (-) the cheeks' touch "
                   "zones (cyan in the debug lines).");
            toggle("Rear debug lines", &c.body_rear_debug, L"vr",
                   L"body_rear_debug",
                   "Tuning aid: draws the regions as boxes (yellow = moves, "
                   "green = moves fully, magenta = the cleft, cyan = where "
                   "your hand touches, white cross = the pelvis origin).");
        }

        // Arm stretch: how many real metres further than your arm the god
        // hand reaches with the arm fully out. Small is the least worth
        // having (0.5 m), Max the most (2.5 m).
        struct StretchPreset
        {
            const char* name;
            float range;
        };
        const StretchPreset kStretchPresets[] = {
            { "Off",    0.0f },
            { "Small",  0.5f },
            { "Medium", 1.0f },
            { "Large",  1.75f },
            { "Max",    2.5f },
        };

        void stretch_presets(Config& c)
        {
            ImGui::PushID("stretch");
            ImGui::TextUnformatted("Reach");
            static const char* const names[5] = { "Off", "Small", "Medium",
                                                  "Large", "Max" };
            int active = -1;
            for (int i = 0; i < 5; ++i)
                if (near_value(c.god_stretch_range, kStretchPresets[i].range))
                {
                    active = i;
                    break;
                }
            const int pressed = preset_row(names, 5, active);
            if (pressed >= 0)
            {
                c.god_stretch_range = kStretchPresets[pressed].range;
                save_float(L"vr", L"god_stretch_range", c.god_stretch_range);
            }
            ImGui::PopID();
            help("Board view: how much further than your arm the hand can "
                 "reach: Small 0.5 m, Medium 1 m, Large 1.75 m, Max 2.5 m "
                 "past your real hand with the arm fully out. Off = the hand "
                 "stays on the controller.");
        }

        // Toss: how lively a thrown or swung Lara is. Medium is the tuning
        // the user settled on (2026-11-22); Low is heavier and stiffer, High
        // and Max float more, bounce more, tumble and flop more.
        struct TossPreset
        {
            const char* name;
            bool on;
            float strength, gravity, bounce, friction;
            float ragdoll, knee, spin, torso_strength, torso_spin;
            float max_speed;        // hand speed a throw is capped at, m/s
        };
        const TossPreset kTossPresets[] = {
            { "Off",    false, 1.0f,  9.81f,  0.3f,  0.5f,  1.0f, 12.0f, 1.0f,
              1.0f, 0.25f,  6.0f },
            { "Low",    true,  0.7f, 11.81f,  0.1f,  0.7f,  0.5f,  6.0f, 0.4f,
              0.7f, 0.10f,  5.0f },
            { "Medium", true,  1.0f,  9.81f,  0.3f,  0.5f,  1.0f, 12.0f, 1.0f,
              1.0f, 0.25f,  6.0f },
            { "High",   true,  1.4f,  8.31f,  0.25f, 0.4f,  1.4f, 18.0f, 1.8f,
              1.4f, 0.50f,  8.0f },
            { "Max",    true,  1.8f,  7.81f,  0.25f, 0.35f, 2.0f, 30.0f, 3.0f,
              1.8f, 1.00f, 10.0f },
        };

        void apply_toss_preset(Config& c, const TossPreset& p)
        {
            c.god_throw = p.on;
            config_save_setting(L"vr", L"god_throw", p.on ? L"1" : L"0");
            if (!p.on)
                return;             // Off keeps the tuning for next time
            c.god_throw_strength = p.strength;
            c.god_throw_max_speed = p.max_speed;
            c.god_throw_gravity = p.gravity;
            c.god_throw_bounce = p.bounce;
            c.god_throw_friction = p.friction;
            c.god_ragdoll = p.ragdoll;
            c.god_knee_bend = p.knee;
            c.god_throw_spin = p.spin;
            c.god_torso_throw_scale = p.torso_strength;
            c.god_torso_spin = p.torso_spin;
            save_float(L"vr", L"god_throw_strength", p.strength);
            save_float(L"vr", L"god_throw_max_speed", p.max_speed);
            save_float(L"vr", L"god_throw_gravity", p.gravity);
            save_float(L"vr", L"god_throw_bounce", p.bounce);
            save_float(L"vr", L"god_throw_friction", p.friction);
            save_float(L"vr", L"god_ragdoll", p.ragdoll);
            save_float(L"vr", L"god_knee_bend", p.knee);
            save_float(L"vr", L"god_throw_spin", p.spin);
            save_float(L"vr", L"god_torso_throw_scale", p.torso_strength);
            save_float(L"vr", L"god_torso_spin", p.torso_spin);
        }

        bool toss_preset_matches(const Config& c, const TossPreset& p)
        {
            if (!p.on)
                return !c.god_throw;
            return c.god_throw && near_value(c.god_throw_strength, p.strength) &&
                near_value(c.god_throw_max_speed, p.max_speed) &&
                near_value(c.god_throw_gravity, p.gravity) &&
                near_value(c.god_throw_bounce, p.bounce) &&
                near_value(c.god_throw_friction, p.friction) &&
                near_value(c.god_ragdoll, p.ragdoll) &&
                near_value(c.god_knee_bend, p.knee) &&
                near_value(c.god_throw_spin, p.spin) &&
                near_value(c.god_torso_throw_scale, p.torso_strength) &&
                near_value(c.god_torso_spin, p.torso_spin);
        }

        void toss_presets(Config& c)
        {
            ImGui::PushID("toss");
            ImGui::TextUnformatted("Toss physics");
            static const char* const names[5] = { "Off", "Low", "Medium",
                                                  "High", "Max" };
            int active = -1;
            for (int i = 0; i < 5; ++i)
                if (toss_preset_matches(c, kTossPresets[i]))
                {
                    active = i;
                    break;
                }
            const int pressed = preset_row(names, 5, active);
            if (pressed >= 0)
                apply_toss_preset(c, kTossPresets[pressed]);
            ImGui::PopID();
            help("How lively she is when you swing, throw or toss her: "
                 "throw speed, gravity, bounce and friction off walls, limb "
                 "flop, knee bend and tumble, for both the head and the "
                 "fist grab. Low is heavy and stiff, Max floaty and wild. "
                 "Off = no throwing: let go and she is put down. No button "
                 "lit means the advanced settings were tuned by hand.");
        }

        void god_section(Config& c)
        {
            ImGui::TextWrapped("Board view with god hands only.");
            // Advanced shows the presets and switches; the fine-tuning
            // sliders only with Show debug settings (user 2026-11-24).
            if (g_adv)
                toggle("Show debug settings", &c.overlay_god_debug, L"vr",
                       L"overlay_god_debug",
                       "Shows every fine-tuning slider: zones, speeds, throw "
                       "and drop details. Off = presets and switches only; "
                       "the values are kept.");
            const bool dbg = g_adv && c.overlay_god_debug;
            ImGui::SeparatorText("Board");
            if (dbg)
            {
                slider("Leash radius", &c.board_leash, 0.0f, 2.0f, "%.2f m",
                       L"vr", L"board_leash",
                       "Lara runs free this far (table metres) before the board "
                       "follows her. 0 = the old 12 cm leash.");
                slider("Leash height", &c.board_leash_height, 0.0f, 1.0f,
                       "%.2f m", L"vr", L"board_leash_height",
                       "Same for up and down. 0 = height follows at once.");
            }
            if (g_adv)
            {
                toggle("Camera collision", &c.board_camera_collision, L"vr",
                       L"board_camera_collision",
                       "On: the board camera stops short of walls, floor and "
                       "rock. Off: it passes through them (classic and "
                       "shoulder keep their own collision).");
            }
            toggle("Board turns with Lara", &c.board_follow_lara, L"vr",
                   L"board_follow_lara",
                   "Off (as Underworld): the board keeps its heading -- the "
                   "right stick and a recentre turn it -- and the move stick "
                   "follows your head. On: the board turns with the game's "
                   "camera, which swings round behind Lara.");
            toggle("Board turns on ropes and grapples", &c.board_rope_turn,
                   L"vr", L"board_rope_turn",
                   "Off: the board keeps its heading while Lara hangs on a "
                   "rope, pole or grapple. On: it turns with her there.");
            if (dbg)
            {
                slider("Zoom speed (shoulder, board)", &c.board_zoom_speed, 0.0f, 5.0f, "%.2f",
                       L"vr", L"board_zoom_speed",
                       "Controller scheme: right stick up/down zooms to Lara (up "
                       "= closer). 0 = off.");
                slider("World scale speed", &c.board_scale_speed, 0.0f, 5.0f,
                       "%.2f", L"vr", L"board_scale_speed",
                       "Board view: hold the right stick in and push left/"
                       "right to scale the world (right = Lara smaller). "
                       "0 = off.");
                slider("Seat height speed", &c.stick_height_speed, 0.0f,
                       3.0f, "%.2f m/s", L"vr", L"stick_height_speed",
                       "Shoulder and board views: hold the right stick in "
                       "and push up/down to raise and lower the seat. 0 = off.");
            }
            ImGui::SeparatorText("Arm stretch");
            stretch_presets(c);
            if (dbg)
                slider("Arm stretch starts at", &c.god_stretch_start, 15.0f,
                       80.0f, "%.0f cm", L"vr", L"god_stretch_start",
                       "How far from your chest the hand stays on the "
                       "controller before it starts to stretch.");
            ImGui::SeparatorText("Pick-up");
            toggle("Grab with hand pose",&c.god_grab_pose, L"vr",
                   L"god_grab_pose",
                   "Pinch (trigger + thumb down) or fist (trigger + grip) "
                   "grabs; grip alone only points and presses. Needs finger "
                   "tracking. Off = the grip button grabs.");
            if (dbg)
            {
                slider("Head zone", &c.god_head_zone, 0.05f, 1.0f, "%.2f m",
                       L"vr", L"god_head_zone",
                       "Grip zone round her head, metres at her size. Off "
                       "Drag by hand, a grab there snaps her arms up into the "
                       "hang pose.");
                slider("Claim zone", &c.god_claim_zone, 0.0f, 3.0f, "%.2f m",
                       L"vr", L"god_claim_zone",
                       "A hand this close to her keeps its grip and trigger "
                       "from the game.");
            }
            if (g_adv)
            {
                toggle("Drag by hand (experimental)", &c.god_drag_hand, L"vr",
                       L"god_drag_hand",
                       "Grab her hand or arm and drag her up like a ragdoll, "
                       "hanging by IK. Off: the head grab and the dangle "
                       "animation.");
                if (c.god_drag_hand)
                {
                    if (dbg)
                        slider("Arm zone", &c.god_arm_zone, 0.0f, 0.5f,
                               "%.2f m", L"vr", L"god_arm_zone",
                               "A grip this close to an arm holds that arm. "
                               "0 = no arm grab.");
                    toggle("Two hands", &c.god_two_hands, L"vr", L"god_two_hands",
                           "Holding her by one arm, grab her other arm with your "
                           "other hand: she hangs below both hands. Let go of one "
                           "and she hangs by the other.");
                    toggle("Limp arms", &c.god_arms_limp, L"vr",
                           L"god_arms_limp",
                           "Her arms hang limp while she is held by the head.");
                }
            }
            if (g_adv)
            {
                ImGui::SeparatorText("Swat");
                toggle("Swat to knock her down", &c.god_swat, L"vr",
                       L"god_swat",
                       "Hit her with a free hand fast and she stumbles and "
                       "falls along your hand's motion, front or back, as the "
                       "Y flick does.");
                if (dbg)
                {
                    ImGui::BeginDisabled(!c.god_swat);
                    slider("Swat speed", &c.god_swat_speed, 0.5f, 6.0f,
                           "%.1f m/s", L"vr", L"god_swat_speed",
                           "How fast your real hand must be moving when it "
                           "hits her. Lower = easier to trigger; slower hits "
                           "only shove.");
                    ImGui::EndDisabled();
                }
            }
            ImGui::SeparatorText("Throw and drop");
            toss_presets(c);
            if (dbg)
            {
                slider("Throw strength", &c.god_throw_strength, 0.2f, 3.0f,
                       "%.2f", L"vr", L"god_throw_strength",
                       "Your hand's speed times this.");
                slider("Throw max speed", &c.god_throw_max_speed, 2.0f, 20.0f,
                       "%.1f m/s", L"vr", L"god_throw_max_speed",
                       "Your hand's speed is capped at this before the "
                       "strength applies: a harder swing is no faster. Raise "
                       "it if throws feel slow.");
                slider("Throw gravity", &c.god_throw_gravity, 1.0f, 30.0f,
                       "%.2f m/s2", L"vr", L"god_throw_gravity",
                       "9.81 = a doll thrown on your table; lower floats more.");
                toggle("Throw: averaged speed", &c.god_throw_velocity, L"vr",
                       L"god_throw_velocity",
                       "On: a throw takes your hand's fastest 5-frame average (a "
                       "jitter or the backswing is ignored). Off: the old peak.");
                slider("Throw bounce", &c.god_throw_bounce, 0.0f, 1.0f, "%.2f",
                       L"vr", L"god_throw_bounce",
                       "Off a wall or ceiling she keeps this much of her speed "
                       "into it. 0 = stops dead.");
                slider("Throw friction", &c.god_throw_friction, 0.0f, 1.0f,
                       "%.2f", L"vr", L"god_throw_friction",
                       "... and loses this much of her speed along it.");
                slider("Throw radius", &c.god_throw_radius, 0.3f, 2.0f, "%.2fx",
                       L"vr", L"god_throw_radius",
                       "The ball round a thrown Lara's middle that hits the "
                       "level (1 = a third of her height).");
                slider("Ragdoll", &c.god_ragdoll, 0.0f, 2.0f, "%.2fx", L"vr",
                       L"god_ragdoll",
                       "How loosely her limbs swing, held or thrown. 0 = they "
                       "turn with her body.");
                slider("Knee bend", &c.god_knee_bend, 0.0f, 45.0f, "%.0f deg",
                       L"vr", L"god_knee_bend",
                       "How far her knees bend while held or thrown.");
                slider("Throw spin", &c.god_throw_spin, 0.0f, 4.0f, "%.2f",
                       L"vr", L"god_throw_spin",
                       "The tumble a throw starts, rad/s per m/s across. 0 = "
                       "she keeps only the swing she had.");
                ImGui::SliderInt("Landing animation", &c.god_land_anim, -1, 4000,
                                 "%d", ImGuiSliderFlags_AlwaysClamp);
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    wchar_t text[16]{};
                    swprintf_s(text, L"%d", c.god_land_anim);
                    config_save_setting(L"vr", L"god_land_anim", text);
                }
                help("Animation (game's own, by number) a thrown Lara plays on "
                     "landing. -1 = none.");
                slider("Drop height", &c.god_drop_height, 0.0f, 5.0f, "%.2f m",
                       L"vr", L"god_drop_height",
                       "Let go over a floor and she falls from no higher than "
                       "this. 0 = set straight down.");
                slider("Drop minimum", &c.god_drop_min, 0.0f, 1.0f, "%.2f m",
                       L"vr", L"god_drop_min",
                       "Let go and she is left at least this high above the "
                       "floor, so even a light let-go is the game's own fall.");
            }
            if (!g_adv)
                return;
            ImGui::SeparatorText("Grab to throw (fist)");
            toggle("God mode grab to throw", &c.god_torso, L"vr", L"god_torso",
                   "Make a fist with the palm toward her waist, back or "
                   "belly and hold her like a doll: she follows your hand, "
                   "her limbs hang. Let go with a swing to toss her. Needs "
                   "'Grab with hand pose'.");
            toggle("Show grab zones", &c.god_zone_debug, L"vr",
                   L"god_zone_debug",
                   "Wireframes in the headset: body green, head magenta, "
                   "arms orange, your hand's points white. Board view only "
                   "(the god hand does not run in classic or shoulder).");
            if (!dbg)
                return;
            slider("Max height", &c.god_torso_max_height, 0.05f, 3.0f,
                   "%.2f m", L"vr", L"god_torso_max_height",
                   "Only while she looks no taller than this to you.");
            slider("Facing", &c.god_torso_facing, 0.0f, 1.0f, "%.2f",
                   L"vr", L"god_torso_facing",
                   "How squarely the palm must face her spine "
                   "(0 = any, 1 = dead on).");
            slider("Zone radius", &c.god_torso_radius, 0.05f, 1.0f,
                   "%.2f m", L"vr", L"god_torso_radius",
                   "Round her spine, metres at her size.");
            slider("Hand margin", &c.god_torso_margin, 0.0f, 0.3f,
                   "%.2f m", L"vr", L"god_torso_margin",
                   "Plus this margin, metres at her size (the zones keep "
                   "their size against her at any world scale).");
            slider("Zone lower", &c.god_torso_lower, 0.0f, 0.5f,
                   "%.2f m", L"vr", L"god_torso_lower",
                   "Slide the zone down her spine toward her hips.");
            slider("Grab grace", &c.god_torso_grace, 0.0f, 1.0f,
                   "%.2f s", L"vr", L"god_torso_grace",
                   "The fist may close this long after the palm was aimed.");
            slider("Fist block height", &c.god_fist_block_height, 0.0f, 3.0f,
                   "%.2f m", L"vr", L"god_fist_block_height",
                   "A fist never holds a soft part while she looks smaller "
                   "than this. 0 = never blocks.");
            slider("Toss strength", &c.god_torso_throw_scale, 0.0f,
                   3.0f, "%.2fx", L"vr", L"god_torso_throw_scale",
                   "Toss speed = your hand's speed times this. 0 = always "
                   "put down.");
            slider("Toss spin", &c.god_torso_spin, 0.0f, 2.0f, "%.2f",
                   L"vr", L"god_torso_spin",
                   "The tumble, as a fraction of your hand's turn.");
            slider("Grab zone size", &c.god_zone_scale, 0.25f, 4.0f, "%.2fx",
                   L"vr", L"god_zone_scale",
                   "Multiplies the head, arm and body grab zones.");
        }

        void theatre_section(Config& c)
        {
            int mode = c.gameplay_theatre && c.cutscene_theatre ? 2
                     : c.cutscene_theatre ? 1 : 0;
            if (ImGui::Combo("Theatre window", &mode,
                             "Off\0Cutscenes\0Cutscenes and gameplay\0"))
                config_set_theatre(mode);
            help("Cutscenes (and optionally third-person play) seen through "
                 "a window fixed in a dark room, still in 3D.");

            float width = c.cutscene_screen_width;
            float height = c.cutscene_screen_height;
            bool wide = height <= 0.0f;
            bool size_changed = false, size_done = false;
            size_changed |= ImGui::SliderFloat("Screen width", &width, 0.5f,
                8.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
            size_done |= ImGui::IsItemDeactivatedAfterEdit();
            if (g_adv && ImGui::Checkbox("16:9 height from the width", &wide))
            {
                height = wide ? 0.0f : width * 9.0f / 16.0f;
                size_changed = size_done = true;
            }
            if (g_adv && !wide)
            {
                size_changed |= ImGui::SliderFloat("Screen height", &height,
                    0.1f, 8.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
                size_done |= ImGui::IsItemDeactivatedAfterEdit();
            }
            if (size_changed || size_done)
                config_set_theatre_size(width, height, size_done);

            slider("Screen distance", &c.cutscene_screen_distance, 0.5f, 8.0f,
                   "%.2f m", L"vr", L"cutscene_screen_distance", nullptr);

            bool automatic = c.cutscene_scale <= 0.0f;
            if (g_adv && ImGui::Checkbox("Scene scale: automatic", &automatic))
            {
                c.cutscene_scale = automatic ? 0.0f : 1.0f;
                if (automatic)
                    config_save_setting(L"vr", L"cutscene_scale", L"auto");
                else
                    save_float(L"vr", L"cutscene_scale", c.cutscene_scale);
            }
            help("Automatic scales every shot so Lara sits at the screen, "
                 "like a 3D film.");
            if (g_adv && !automatic)
                slider("Scene scale", &c.cutscene_scale, 0.1f, 5.0f, "%.2f",
                       L"vr", L"cutscene_scale", "1 is life size.");

            float colour[3] = {
                ((c.theatre_backdrop >> 16) & 0xFF) / 255.0f,
                ((c.theatre_backdrop >> 8) & 0xFF) / 255.0f,
                (c.theatre_backdrop & 0xFF) / 255.0f };
            if (ImGui::ColorEdit3("Room colour", colour))
                c.theatre_backdrop =
                    ((unsigned)(colour[0] * 255.0f + 0.5f) << 16) |
                    ((unsigned)(colour[1] * 255.0f + 0.5f) << 8) |
                    (unsigned)(colour[2] * 255.0f + 0.5f);
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                wchar_t text[16]{};
                swprintf_s(text, L"%06X", c.theatre_backdrop & 0xFFFFFFu);
                config_save_setting(L"vr", L"theatre_backdrop", text);
            }
            help("The room round the window. A chroma-key colour here lets "
                 "a passthrough headset replace it with your real room.");
        }

        void diorama_section(Config& c)
        {
            toggle("Board mode as a diorama", &c.board_diorama, L"vr",
                   L"board_diorama",
                   "The tabletop world inside a box open at the front and "
                   "top, the rest of the room dark.");
            toggle("Round table", &c.board_diorama_round, L"vr",
                   L"board_diorama_round",
                   "Only the world inside an upright cylinder shows, cut "
                   "cleanly at its wall; everything else is dark.");
            if (c.board_diorama_round)
            {
                slider("Table diameter", &c.board_round_diameter, 0.1f,
                       2.0f, "%.2f m", L"vr", L"board_round_diameter",
                       "The round table's size in your room.");
                slider("Depth below the floor", &c.board_round_below, 0.0f,
                       1.0f, "%.2f m", L"vr", L"board_round_below",
                       "How far the slice of world reaches under Lara's "
                       "floor. Above it nothing is cut.");
                toggle("Base plate", &c.board_round_base, L"vr",
                       L"board_round_base",
                       "A carved tray under the table (trlvr_models\\"
                       "round_table_base.travrmesh).");
                if (c.board_round_base)
                    slider("Base plate size", &c.board_round_base_size,
                           0.5f, 3.0f, "%.2f", L"vr",
                           L"board_round_base_size",
                           "Its centre disc to the table's width: 1 fits "
                           "the table on the disc.");
                return;
            }
            slider("Box width", &c.board_diorama_width, 0.1f, 3.0f, "%.2f m",
                   L"vr", L"board_diorama_width", nullptr);
            slider("Box depth", &c.board_diorama_depth, 0.1f, 3.0f, "%.2f m",
                   L"vr", L"board_diorama_depth", nullptr);
            slider("Box height", &c.board_diorama_height, 0.1f, 3.0f,
                   "%.2f m", L"vr", L"board_diorama_height", nullptr);
            slider("Depth below the floor", &c.board_diorama_below, 0.0f,
                   1.0f, "%.2f m", L"vr", L"board_diorama_below",
                   "How far the box reaches under Lara's floor.");
        }

        void controls_section(Config& c)
        {
            // The scheme is a preset over these three: "Custom" says so when
            // Gear menu or scale control were changed after choosing it.
            const bool preset_controller = c.control_scheme == 0 &&
                c.gear_menu_radial && c.tp_scale_control == 1;
            const bool preset_interaction = c.control_scheme == 1 &&
                !c.gear_menu_radial && c.tp_scale_control == 2;
            const bool preset_underworld = c.control_scheme == 2 &&
                c.gear_menu_radial && c.tp_scale_control == 1;
            int scheme = preset_controller ? 0 : preset_interaction ? 1
                : preset_underworld ? 2 : 3;
            if (ImGui::Combo("Control scheme", &scheme,
                             "Controller (sticks)\0Interaction (hands)\0"
                             "Alternate\0Custom\0") && scheme != 3)
                config_set_control_scheme(scheme);
            help("Controller: right stick click recentres, hold switches "
                 "view, up/down zooms, click-drag sets height or scale; radial "
                 "gear menu. Interaction: right stick click switches weapon, "
                 "long press switches view; the 3D gear cross and palm "
                 "sliders. Alternate: left "
                 "trigger locks on, right grip interacts, X recentres (double "
                 "click: PDA), the radial gear menu, right stick click "
                 "is accurate aim, both stick clicks recentre; in the board "
                 "view, right stick held in and pushed: up/down = seat "
                 "height, left/right = world scale. Custom: you "
                 "changed Gear menu or Scale and zoom "
                 "below; choose a scheme to reset them.");
            static const bool hands_at_start = c.hands_on_controllers;
            static const bool gestures_at_start = c.gesture_controls;
            toggle("Hands on controllers", &c.hands_on_controllers,
                   L"controls", L"hands_on_controllers",
                   "In every view, Lara's hands and what they hold follow "
                   "your controllers. Off: her hands play the game's "
                   "animation, and god mode, body push and the motorbike "
                   "handlebars are off too.");
            toggle("Gesture controls", &c.gesture_controls, L"controls",
                   L"gesture_controls",
                   "First person: draw from holsters, take belt and pouch "
                   "items, chest + left grip for the light, grab ledges and "
                   "poles. Off: those are on buttons, as a normal gamepad "
                   "game. Put drawn weapons away before switching this.");
            if ((c.hands_on_controllers && !hands_at_start) ||
                (c.gesture_controls && !gestures_at_start))
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                                   "Restart the game for this to apply fully.");
            ImGui::SeparatorText("Fingers");
            toggle("Finger tracking", &c.finger_tracking, L"controls",
                   L"finger_tracking",
                   "Lara's fingers follow yours from the controller's touch "
                   "sensors, trigger and grip.");
            if (!g_adv)
                return;
            slider("Relaxed finger curl", &c.finger_rest_curl, 0.0f, 0.6f,
                   "%.2f", L"controls", L"finger_rest_curl",
                   "How curled her fingers are with your hand open.");
            ImGui::SeparatorText("Fine-tuning the scheme");
            int menu = c.gear_menu_radial ? 1 : 0;
            if (ImGui::Combo("Gear menu", &menu, "Cross by the hip\0Radial\0"))
            {
                c.gear_menu_radial = menu == 1;
                config_save_setting(L"controls", L"gear_menu",
                                    c.gear_menu_radial ? L"radial" : L"cross");
            }
            help("Third person: the 3D gear cross by your hip, or hold the "
                 "left stick in and push it toward the item. First person "
                 "uses the radial menu and gestures.");
            {
                int control = c.tp_scale_control;
                if (ImGui::Combo("Scale and zoom", &control,
                                 "Both\0Thumbstick\0Palm sliders\0"))
                    config_set_tp_scale_control(control);
                help("Third person: how scale and zoom are changed: the right "
                     "thumbstick, the sliders on the off hand's upturned "
                     "palm, or both.");
            }
        }

        // Always shown at the top of Controls. The same settings in the same
        // places as Tomb Raider: Anniversary VR (user 2026-12-26).
        void hands_section(Config& c)
        {
            bool lefty = c.left_handed;
            if (ImGui::Checkbox("Left-handed", &lefty))
                config_set_left_handed(lefty);
            help("Long guns and aiming follow the left controller; the left "
                 "trigger fires and the right does Action/aim.");
            bool mirror = c.mirror_controls;
            if (ImGui::Checkbox("Swap sticks and buttons", &mirror))
                config_set_mirror_controls(mirror);
            help("Swaps the thumbsticks (and their clicks), face buttons and "
                 "trackpads between the controllers: with Left-handed on, a "
                 "full mirror of the controls. Grips stay with their hand.");
            {
                int draw = c.draw_auto ? 1 : 0;
                ImGui::BeginDisabled(c.gesture_controls);
                if (ImGui::Combo("Draw guns", &draw, "Hold\0Auto\0"))
                    config_set_draw_auto(draw == 1);
                ImGui::EndDisabled();
                help("First person with Gesture controls off. Auto: the grip "
                     "draws the guns, and they go away 5 seconds after you "
                     "last use them. Hold: they are out only while the grip "
                     "is held, or while you fire. Third person always uses "
                     "Auto.");
            }
            int aim = c.aim_mode;
            if (ImGui::Combo("Aim with", &aim,
                             "Main hand\0Both hands\0Hands and head\0"))
            {
                c.aim_mode = aim;
                config_save_setting(L"controls", L"aim_mode",
                    aim == 2 ? L"hands_head" : aim == 1 ? L"hands" : L"hand");
            }
            help("Both hands: with two pistols drawn, aim between them. Hands "
                 "and head: averaged with where the headset looks.");
            ImGui::BeginDisabled(!c.gesture_controls);
            int pistols = c.single_pistols ? 1 : 0;
            if (ImGui::Combo("Pistols from the hips", &pistols,
                             "Either hip draws both\0Each hip draws its own\0"))
            {
                c.single_pistols = pistols == 1;
                config_save_setting(L"controls", L"pistol_mode",
                                    pistols == 1 ? L"single" : L"akimbo");
            }
            help("Needs Gesture controls. Each hip: a pistol is fired by its "
                 "own hand's trigger; one pistol fires at half the rate.");
            ImGui::EndDisabled();
            {
                const bool world = c.hand_collision;
                const bool body_hit = c.hand_body_collision;
                int hits = world ? (body_hit ? 2 : 1) : (body_hit ? 3 : 0);
                if (ImGui::Combo("Hand collision", &hits,
                                 "Off\0Walls and floors\0"
                                 "Walls, floors and her body\0"
                                 "Her body only\0"))
                    config_set_hand_collision(hits == 1 || hits == 2,
                                              hits == 2 || hits == 3);
                help("Whether your hands stop at walls and floors, and at "
                     "Lara's own body (full body).");
            }
        }

        void weapons_section(Config& c)
        {
            toggle("Two-handed long guns", &c.two_handed_guns, L"controls",
                   L"two_handed_guns",
                   "Grip with the free hand near a long gun's front to hold "
                   "it two-handed; the gun and aim pivot toward that hand.");
            ImGui::BeginDisabled(!c.two_handed_guns);
            int two_hand = c.two_handed_mode;
            if (ImGui::Combo("Two-hand grip", &two_hand,
                             "Auto\0Grip toggle\0Grip hold\0"))
            {
                c.two_handed_mode = two_hand;
                config_save_setting(L"controls", L"two_handed_mode",
                    two_hand == 1 ? L"toggle"
                    : two_hand == 2 ? L"hold" : L"auto");
            }
            help("Auto: the free hand takes the front of the gun when it "
                 "comes near. Grip toggle: press grip near it to take "
                 "hold, press again to let go. Grip hold: hold grip near "
                 "it; release to let go. Only the grip lets go "
                 "in these two modes.");
            ImGui::EndDisabled();
            toggle("Aim along the controller", &c.controller_aim, L"controls",
                   L"controller_aim",
                   "First person: weapons aim along the controller. Off: "
                   "along the centre of the headset's view.");
            static const bool gyro_at_start = c.gyro_aim;
            toggle("Gyro aiming (PlayStation pad)", &c.gyro_aim, L"controls",
                   L"gyro_aim",
                   "The guns aim where a DualShock 4 or DualSense points, "
                   "apart from where you look. Connect the pad before you "
                   "start the game. The touchpad click brings the aim back "
                   "to the middle of the view. While you play on the pad, "
                   "Hands on controllers and Gesture controls are off; they "
                   "return when you use the VR controllers.");
            if (c.gyro_aim && !gyro_at_start)
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                                   "Restart the game for this to apply.");
            if (c.gyro_aim)
            {
                slider("Gyro speed", &c.gyro_sensitivity, 0.2f, 5.0f, "%.1f",
                       L"controls", L"gyro_sensitivity",
                       "1 = the aim turns exactly as far as the pad.");
                slider("Gyro range", &c.gyro_limit_degrees, 10.0f, 80.0f,
                       "%.0f degrees", L"controls", L"gyro_limit_degrees",
                       "How far the aim can leave the middle of your view; "
                       "beyond it, turning your head takes the aim along.");
            }
            toggle("3D crosshair", &c.vr_crosshair, L"controls",
                   L"vr_crosshair",
                   "A crosshair at the point the shot will hit, instead of "
                   "the game's flat reticles.");
        }

        void turning_section(Config& c)
        {
            int snap = c.snap_turn ? 1 : 0;
            if (ImGui::Combo("Turning", &snap, "Smooth\0Snap\0"))
            {
                c.snap_turn = snap == 1;
                config_save_setting(L"controls", L"turn_mode",
                                    snap == 1 ? L"snap" : L"smooth");
            }
            help("How the right stick turns you in first person.");
            toggle("Invert turning", &c.invert_turn, L"controls",
                   L"invert_turn",
                   "Reverses the right stick: pushing left turns right.");
            if (c.snap_turn)
                slider("Snap angle", &c.snap_turn_degrees, 5.0f, 180.0f,
                       "%.0f deg", L"controls", L"snap_turn_degrees", nullptr);
            else
                slider("Turn speed", &c.smooth_turn_speed, 30.0f, 360.0f,
                       "%.0f deg/s", L"controls", L"smooth_turn_speed",
                       "At full stick.");
            toggle("Face crates while moving them", &c.push_faces_object,
                   L"controls", L"push_faces_object",
                   "First person: while Lara holds a crate or cage you face "
                   "it, and the turn stick moves it sideways instead of "
                   "turning you. You can still look around. Off: the stick "
                   "turns you as usual.");
            toggle("Face ledges when she grabs them", &c.face_ledges,
                   L"controls", L"face_ledges",
                   "First person with Gesture controls off: you turn to the "
                   "ledge Lara catches, and with her round its corners.");
            int vignette = c.comfort_vignette;
            if (ImGui::Combo("Comfort vignette", &vignette,
                             "Off\0Jumps and rolls\0All movement\0"))
            {
                c.comfort_vignette = vignette;
                config_save_setting(L"vr", L"comfort_vignette",
                    vignette == 2 ? L"full"
                    : vignette == 1 ? L"jumps" : L"off");
            }
            help("Darkens the edge of your view while Lara moves.");
        }

        // --- Button layout: what each Quest 3 (Touch Plus) input does -------
        // Built from the same settings vr_input.cpp reads (control scheme,
        // gear menu, scale and zoom, hands / gestures, left-handed, turning),
        // for a view picked here, so it follows the Controls tab live. Keep
        // in step with update_logical_actions and the key-output skips in
        // vr_input.cpp.
        enum BindInput
        {
            BindLeftStick, BindLeftClick, BindMenu, BindMenuRight,
            BindX, BindY,
            BindLeftTrigger, BindLeftGrip,
            BindRightStick, BindRightClick, BindA, BindB,
            BindRightTrigger, BindRightGrip,
            BindBothSticks, BindPalm, BindGodHands,
            BindCount
        };

        struct Binding
        {
            const char* input = nullptr;
            char brief[48] = {};    // the drawing's label ("" = unused)
            char full[200] = {};    // the table's text ("" = row hidden)
        };

        void set_binding(Binding& b, const char* input, const char* brief,
                         const char* full)
        {
            b.input = input;
            snprintf(b.brief, sizeof(b.brief), "%s", brief ? brief : "");
            snprintf(b.full, sizeof(b.full), "%s", full ? full : "");
        }

        // view: 0 first person, 1 classic, 2 shoulder, 3 board.
        void build_bindings(const Config& c, int view, Binding out[BindCount])
        {
            const bool imm = c.hands_on_controllers || c.gesture_controls;
            const bool fp = view == 0;
            const bool ifp = c.gesture_controls && fp;  // gestures in first person
            const bool itp = imm && !fp;                // immersive third person
            const bool alt = c.control_scheme == 2;
            const bool interaction = c.control_scheme == 1;
            const bool radial = !imm || fp || c.gear_menu_radial;
            char t[200];

            set_binding(out[BindLeftStick], "Left stick", "Move",
                        c.stick_walk ? "Move. A light push walks." : "Move.");
            snprintf(t, sizeof(t), "Double click: recentre.%s", radial
                ? " Hold: gear menu, push up = medipack, right = binoculars, "
                  "down = weapon switch, left = light."
                : " Hold: nothing (the gear cross by your hip, grabbed with "
                  "a grip).");
            set_binding(out[BindLeftClick], "Left stick click",
                        radial ? "2x: recentre. Hold: gear" : "2x: recentre", t);
            if (c.overlay_vr_open_hold > 0.0f)
                snprintf(t, sizeof(t), "Pause. Hold %.1f s: this settings "
                         "menu.", c.overlay_vr_open_hold);
            else
                snprintf(t, sizeof(t), "Pause.");
            set_binding(out[BindMenu], "Menu (left)", "Pause", t);
            const bool two = vr_input_two_menu_buttons();
            set_binding(out[BindMenuRight], "Menu (right)",
                        two ? "PDA. Hold: recentre" : "",
                        two ? "PDA. Hold: recentre." : "");

            if (alt && !ifp)
                set_binding(out[BindX], "X", "Recentre. 2x: PDA",
                            "Recentre. Double click: PDA.");
            else if (ifp)
                set_binding(out[BindX], "X", "-",
                            "Nothing (draw guns at the holsters).");
            else
                set_binding(out[BindX], "X", "Aim", "Aim (draws the guns).");

            {
                const bool grenade = !ifp;
                const bool light = !itp;
                const bool flick = view == 3 && imm;
                snprintf(t, sizeof(t), "%s%s%s",
                         grenade ? "Grenade." : "Nothing on a click (belt "
                                                "and pouches).",
                         light ? " Hold: light." : "",
                         flick ? " Held in the board view: finger flick "
                                 "(knocks her over)." : "");
                set_binding(out[BindY], "Y",
                            flick ? "Grenade. Hold: flick"
                            : grenade && light ? "Grenade. Hold: light"
                            : grenade ? "Grenade" : light ? "Hold: light"
                            : "-", t);
            }

            // The triggers: Action on the off hand's, fire on the main
            // hand's; left-handed swaps which physical trigger is which.
            const char* action_brief = alt ? "Lock-on" : "Action";
            const char* action_full = alt ? "Lock-on."
                : ifp ? "Action. Precision aim with a gun drawn."
                      : "Action.";
            const char* fire_brief = "Fire";
            const char* fire_full = ifp
                ? (c.single_pistols
                    ? "Fire, with a gun drawn (single pistols: each "
                      "pistol its own trigger)."
                    : "Fire, with a gun drawn.")
                : "Fire.";
            set_binding(out[BindLeftTrigger], "Left trigger",
                        c.left_handed ? fire_brief : action_brief,
                        c.left_handed ? fire_full : action_full);
            set_binding(out[BindRightTrigger], "Right trigger",
                        c.left_handed ? action_brief : fire_brief,
                        c.left_handed ? action_full : fire_full);

            const char* cross = itp && !radial ? " Grabs the gear cross." : "";
            if (ifp)
                snprintf(t, sizeof(t), "Draw and holster, belt items, grab "
                         "ledges and poles. At your chest: light.");
            else
                snprintf(t, sizeof(t), "Grapple.%s", cross);
            set_binding(out[BindLeftGrip], "Left grip",
                        ifp ? "Draw / grab" : "Grapple", t);
            if (alt)
                snprintf(t, sizeof(t), "Action.%s", cross);
            else if (ifp)
                snprintf(t, sizeof(t), "Draw and holster, grab ledges and "
                         "poles.");
            else
                snprintf(t, sizeof(t), "Lock-on.%s", cross);
            set_binding(out[BindRightGrip], "Right grip",
                        alt ? "Action" : ifp ? "Draw / grab" : "Lock-on", t);

            // Right stick: turning in first person, the camera otherwise
            // (the seat stick unless the Interaction scheme).
            const bool stick_zoom = !interaction && c.tp_scale_control != 2;
            if (fp)
            {
                if (c.snap_turn)
                    snprintf(t, sizeof(t), "Snap turn, %.0f deg.",
                             c.snap_turn_degrees);
                else
                    snprintf(t, sizeof(t), "Smooth turn, %.0f deg/s.",
                             c.smooth_turn_speed);
                set_binding(out[BindRightStick], "Right stick",
                            c.snap_turn ? "Snap turn" : "Turn", t);
            }
            else if (view == 1 || !stick_zoom)
                set_binding(out[BindRightStick], "Right stick", "Orbit",
                            "Orbit the camera.");
            else
                set_binding(out[BindRightStick], "Right stick",
                            "Turn. Up/down: zoom",
                            view == 3 ? "Left/right: turn the board. Up/down: "
                                        "zoom to Lara."
                                      : "Left/right: orbit. Up/down: zoom.");

            {
                char brief[48], full[200];
                if (imm && !interaction)
                {
                    const char* click = alt ? (ifp ? nullptr : "accurate aim")
                                            : "recentre";
                    const char* drag = nullptr;
                    if (view == 3)
                        drag = c.tp_scale_control != 2
                            ? "up/down = seat height, left/right = world "
                              "scale"
                            : "up/down = seat height";
                    else if (view == 2)
                        drag = "up/down = seat height";
                    else if (view == 1 && c.tp_scale_control != 2)
                        drag = "up/down = zoom";
                    snprintf(full, sizeof(full), "%s%s%sHold %.2f s: switch "
                             "view.%s%s%s",
                             click ? "Click: " : "", click ? click : "",
                             click ? (alt ? ". " : ". Double click: PDA. ")
                                   : "",
                             c.view_switch_hold,
                             drag ? " Click and push: " : "",
                             drag ? drag : "", drag ? "." : "");
                    snprintf(brief, sizeof(brief), "%s%s",
                             alt ? (click ? "Accurate aim" : "")
                                 : "Recentre. 2x: PDA",
                             alt && !click ? "Hold: view" : ". Hold: view");
                }
                else
                {
                    // Interaction scheme and plain buttons: weapon switch
                    // (the gestures or the gear cross do it in immersive
                    // play), PDA, and the long press.
                    const bool weapon = !(ifp || itp);
                    const char* hold = imm ? "switch view" : "binoculars";
                    snprintf(full, sizeof(full), "%sDouble click: PDA. "
                             "Hold: %s.",
                             weapon ? "Click: weapon switch. " : "", hold);
                    snprintf(brief, sizeof(brief), "%s2x: PDA. Hold: %s",
                             weapon ? "Weapon. " : "",
                             imm ? "view" : "binoculars");
                }
                set_binding(out[BindRightClick], "Right stick click", brief,
                            full);
            }

            set_binding(out[BindA], "A", "Jump", "Jump.");
            set_binding(out[BindB], "B", "Crouch / roll",
                        "Crouch, roll, dive.");
            set_binding(out[BindBothSticks], "Both stick clicks", "",
                        alt ? "Recentre." : "");

            const bool palm = itp && c.tp_scale_control != 1;
            set_binding(out[BindPalm], c.left_handed ? "Right palm up"
                                                     : "Left palm up", "",
                        palm ? "Scale and zoom sliders; grip a knob to move "
                               "it." : "");
            const bool god = view == 3 && c.hands_on_controllers &&
                c.board_god_hand;
            set_binding(out[BindGodHands], "God hands", "",
                        !god ? ""
                        : c.god_grab_pose
                            ? "Pinch (trigger + thumb down) or fist (trigger "
                              "+ grip) grabs Lara; grip alone points and "
                              "presses."
                            : "Grip grabs Lara.");
        }

        // A Quest 3 controller pair seen from above, drawn with ImGui shapes
        // and labelled from the bindings. A test of the look; sizes follow
        // the font so it scales with the menu.
        void draw_controllers(const Binding b[BindCount])
        {
            const float s = ImGui::GetFontSize() / 13.0f;
            const float width = ImGui::GetContentRegionAvail().x;
            const float height = 228.0f * s;
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            // Opaque: the style's colours are see-through, and the shell's
            // overlapping shapes would show their seams.
            const auto opaque = [](ImGuiCol col, float shade) {
                ImVec4 v = ImGui::GetStyleColorVec4(col);
                return ImGui::ColorConvertFloat4ToU32(
                    ImVec4(v.x * shade, v.y * shade, v.z * shade, 1.0f));
            };
            const ImU32 body = opaque(ImGuiCol_FrameBg, 1.0f);
            const ImU32 part = opaque(ImGuiCol_Button, 0.8f);
            const ImU32 edge = ImGui::GetColorU32(ImGuiCol_Border, 2.0f);
            const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
            const ImU32 lead = ImGui::GetColorU32(ImGuiCol_TextDisabled);
            const float mid = p0.x + width * 0.5f;
            const float face_r = 40.0f * s;
            const float cy = p0.y + 76.0f * s;

            for (int hand = 0; hand < 2; ++hand)
            {
                // inner: +1 toward the other controller.
                const float inner = hand == 0 ? 1.0f : -1.0f;
                const float cx = mid - inner * 58.0f * s;
                const ImVec2 c(cx, cy);
                const auto at = [&](float dx, float dy) {
                    return ImVec2(cx + inner * dx * s, cy + dy * s);
                };

                // Under the shell: trigger at the front, grip on the inner
                // side of the handle.
                dl->AddRectFilled(ImVec2(cx - 14.0f * s, cy - face_r - 9.0f * s),
                                  ImVec2(cx + 14.0f * s, cy - face_r + 8.0f * s),
                                  part, 5.0f * s);
                const ImVec2 g0 = at(16.0f, 36.0f), g1 = at(27.0f, 66.0f);
                dl->AddRectFilled(ImVec2((std::min)(g0.x, g1.x), g0.y),
                                  ImVec2((std::max)(g0.x, g1.x), g1.y),
                                  part, 4.0f * s);

                // The shell: a round face and a tapering handle.
                const ImVec2 handle[4] = { at(-24.0f, 20.0f), at(24.0f, 20.0f),
                                           at(17.0f, 112.0f),
                                           at(-17.0f, 112.0f) };
                dl->AddConvexPolyFilled(handle, 4, body);
                dl->AddCircleFilled(at(0.0f, 112.0f), 17.0f * s, body);
                dl->AddCircleFilled(c, face_r, body, 48);
                dl->AddCircle(c, face_r, edge, 48, 1.0f);

                // Face, as the Quest 3: the stick toward the outside, the
                // two buttons toward the inside, the menu / Meta button
                // below the stick.
                const ImVec2 stick = at(-19.0f, -12.0f);
                dl->AddCircleFilled(stick, 13.0f * s, part, 24);
                dl->AddCircle(stick, 13.0f * s, edge, 24, 1.0f);
                dl->AddCircleFilled(stick, 7.0f * s, body, 16);
                const ImVec2 top_button = at(12.0f, -13.0f);
                const ImVec2 low_button = at(0.0f, 8.0f);
                const ImVec2 small_button = at(-23.0f, 14.0f);
                dl->AddCircleFilled(top_button, 7.5f * s, part, 20);
                dl->AddCircleFilled(low_button, 7.5f * s, part, 20);
                dl->AddCircleFilled(small_button, 3.5f * s, part, 12);
                const char* top_name = hand == 0 ? "Y" : "B";
                const char* low_name = hand == 0 ? "X" : "A";
                const ImVec2 tn = ImGui::CalcTextSize(top_name);
                dl->AddText(ImVec2(top_button.x - tn.x * 0.5f,
                                   top_button.y - tn.y * 0.5f), ink, top_name);
                const ImVec2 ln = ImGui::CalcTextSize(low_name);
                dl->AddText(ImVec2(low_button.x - ln.x * 0.5f,
                                   low_button.y - ln.y * 0.5f), ink, low_name);

                // Labels on the outer side, one row each, with a leader to
                // the part.
                struct Label { ImVec2 anchor; const char* text; };
                const Label labels[7] = {
                    { ImVec2(cx, cy - face_r - 5.0f * s),
                      b[hand == 0 ? BindLeftTrigger : BindRightTrigger].brief },
                    { top_button, b[hand == 0 ? BindY : BindB].brief },
                    { low_button, b[hand == 0 ? BindX : BindA].brief },
                    { stick, b[hand == 0 ? BindLeftStick : BindRightStick].brief },
                    { stick, b[hand == 0 ? BindLeftClick : BindRightClick].brief },
                    { small_button, hand == 0 ? b[BindMenu].brief
                        : b[BindMenuRight].brief[0] ? b[BindMenuRight].brief
                                                    : "System" },
                    { ImVec2((g0.x + g1.x) * 0.5f, (g0.y + g1.y) * 0.5f),
                      b[hand == 0 ? BindLeftGrip : BindRightGrip].brief },
                };
                static const char* const kPrefix[7] = { "Trigger: ", "",
                    "", "Stick: ", "Click: ", "", "Grip: " };
                const float column = cx - inner * (face_r + 14.0f * s);
                for (int i = 0; i < 7; ++i)
                {
                    char text[64];
                    snprintf(text, sizeof(text), "%s%s", kPrefix[i],
                             labels[i].text[0] ? labels[i].text : "-");
                    // Two lines when it does not fit beside the controller:
                    // split at the last space that fits.
                    const float room = inner > 0.0f
                        ? column - 3.0f * s - p0.x
                        : p0.x + width - column - 3.0f * s;
                    const char* split = nullptr;
                    if (ImGui::CalcTextSize(text).x > room)
                        for (const char* q = text; *q; ++q)
                            if (*q == ' ' &&
                                ImGui::CalcTextSize(text, q).x <= room)
                                split = q;
                    const float line = ImGui::GetTextLineHeight();
                    const float y = p0.y + (6.0f + i * 31.0f) * s;
                    const float lines = split ? 2.0f : 1.0f;
                    dl->AddLine(labels[i].anchor,
                                ImVec2(column + inner * 3.0f * s,
                                       y + line * lines * 0.5f), lead, 1.0f);
                    const char* parts[2][2] = { { text, split ? split : nullptr },
                                                { split ? split + 1 : nullptr,
                                                  nullptr } };
                    for (int k = 0; k < (split ? 2 : 1); ++k)
                    {
                        const char* from = parts[k][0];
                        const char* to = parts[k][1];
                        const float w = ImGui::CalcTextSize(from, to).x;
                        const float x = inner > 0.0f
                            ? column - 3.0f * s - w : column + 3.0f * s;
                        dl->AddText(ImVec2(x, y + k * line), ink, from, to);
                    }
                }
            }
            ImGui::Dummy(ImVec2(width, height));
        }

        void layout_section(Config& c)
        {
            static int view = -1;
            if (view < 0)
                view = camera_view_first_person() ? 0
                     : (std::max)(0, (std::min)(2, camera_third_person_mode())) + 1;
            ImGui::Combo("Show for", &view,
                         "First person\0Classic\0Shoulder\0Board\0");
            help("The view the layout below is for. It follows the control "
                 "settings above as you change them.");
            Binding b[BindCount];
            build_bindings(c, view, b);
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("Meta Quest 3 (Touch Plus). Other controllers "
                               "differ: without a menu button, pause is a "
                               "long left stick press and both sticks held "
                               "open this menu (those work on the Reverb G2 "
                               "too, if its driver keeps the menu buttons).");
            ImGui::PopStyleColor();
            draw_controllers(b);
            if (ImGui::BeginTable("##bindings", 2,
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_BordersInnerH |
                                  ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Input",
                                        ImGuiTableColumnFlags_WidthFixed,
                                        ImGui::CalcTextSize(
                                            "Right stick click  ").x);
                ImGui::TableSetupColumn("Action");
                ImGui::TableHeadersRow();
                for (int i = 0; i < BindCount; ++i)
                {
                    if (!b[i].input || !b[i].full[0])
                        continue;
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(b[i].input);
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextWrapped("%s", b[i].full);
                }
                ImGui::EndTable();
            }
        }

        void bike_section(Config& c)
        {
            ImGui::BeginDisabled(!c.hands_on_controllers);
            int bars = c.bike_handlebars;
            if (ImGui::Combo("Handlebars", &bars,
                             "Off\0Grab for show\0Hands steer\0"
                             "Hands steer, grip twists throttle\0"))
            {
                static const wchar_t* const kValues[4] = { L"0", L"1", L"2",
                                                           L"3" };
                c.bike_handlebars = bars;
                config_save_setting(L"controls", L"bike_handlebars",
                                    kValues[bars]);
            }
            help("Needs Hands on controllers. Grab for show: the stick still "
                 "rides.");
            if (g_adv)
            {
                slider("Steering travel", &c.bike_steer_range, 0.03f, 0.4f,
                       "%.2f m", L"controls", L"bike_steer_range",
                       "Hand travel for full steering lock.");
                slider("Throttle twist", &c.bike_twist_range, 10.0f, 90.0f,
                       "%.0f deg", L"controls", L"bike_twist_range",
                       "Twist for full throttle.");
                toggle("Show grab points", &c.bike_handlebar_markers, L"controls",
                       L"bike_handlebar_markers", "Rings on the handlebars.");
            }
            ImGui::EndDisabled();
        }

        // The two stereo speed-ups (2026-11-22, on by default after the
        // headset test) and the per-eye water. All are set up when the VR
        // session starts, so a change needs a restart; they stay in the
        // everyday settings so a player with trouble can find them. The GPU
        // copy wait and the live water switches are advanced.
        void performance_section(Config& c)
        {
            static const int af_started = c.anisotropic_filtering;
            {
                static const int levels[5] = { 0, 2, 4, 8, 16 };
                int pick = 0;
                for (int i = 0; i < 5; ++i)
                    if (levels[i] == c.anisotropic_filtering)
                        pick = i;
                if (ImGui::Combo("Texture filtering", &pick,
                                 "Game's own\0" "2x\0" "4x\0" "8x\0" "16x\0"))
                {
                    c.anisotropic_filtering = levels[pick];
                    wchar_t text[8]{};
                    swprintf_s(text, L"%d", levels[pick]);
                    config_save_setting(L"vr", L"anisotropic_filtering", text);
                }
                help("Anisotropic filtering: floors and walls seen at an angle "
                     "stay sharp further away. Costs very little on a modern "
                     "GPU. Takes effect after restarting the game.");
            }
            static const bool dxvk_started = c.stereo_dxvk;
            static const bool async_started = c.xr_async_end;
            static const bool refl_started = c.water_reflection;
            static const bool fx_started = c.water_effects;
            toggle("Draw both eyes in one pass", &c.stereo_dxvk, L"vr",
                   L"stereo_dxvk",
                   "On: each scene draw is handed to the graphics driver once "
                   "for both eyes, which is faster. Turn off if the picture "
                   "looks wrong in one eye. Takes effect after restarting the "
                   "game.");
            toggle("Hand frames to the headset in the background",
                   &c.xr_async_end, L"vr", L"xr_async_end",
                   "On: the game goes on to the next frame while the last one "
                   "is still being sent to the headset, which is faster. Turn "
                   "off if you see judder, freezes or crashes. Takes effect "
                   "after restarting the game.");
            toggle("Water reflections for each eye", &c.water_reflection,
                   L"vr", L"water_reflection",
                   "On: the game's water reflection is drawn for each eye, so "
                   "it sits at the right depth. Needs Reflections on in the "
                   "game's Setup dialog. Takes effect after restarting the "
                   "game.");
            toggle("Water effects for each eye", &c.water_effects, L"vr",
                   L"water_effects",
                   "On: the distortion at and under the water surface is drawn "
                   "for each eye, its waves staying on the water. Needs Water "
                   "Effects on in the game's Setup dialog. Takes effect after "
                   "restarting the game.");
            if (c.anisotropic_filtering != af_started ||
                c.stereo_dxvk != dxvk_started || c.xr_async_end != async_started ||
                c.water_reflection != refl_started ||
                c.water_effects != fx_started)
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                                   "Restart the game to apply this.");
            if (g_adv)
            {
                toggle("Wait for the GPU copy", &c.xr_copy_wait, L"vr",
                       L"xr_copy_wait",
                       "Wait for each frame's copy to finish before handing it "
                       "to the headset. Leave on unless a runtime stutters.");
                // Live switches for this session, while the per-eye water
                // set up at start is running.
                if (refl_started)
                {
                    // Performance test (user 2026-11-22: fps halves at water):
                    // the per-eye reflection draws the mirrored scene twice.
                    int refl = reflection_stereo_reflection_mode();
                    if (ImGui::Combo("Water reflection", &refl,
                                     "Per eye\0One image (both eyes)\0Off\0"))
                        reflection_stereo_set_reflection_mode(refl);
                    help("Per eye draws the mirrored scene once for each eye "
                         "(correct, most expensive). One image draws it once. "
                         "Off skips it. This session only; the performance log "
                         "records each change.");
                }
                bool fx = false;
                if (fx_started && water_stereo_effects_live(&fx))
                {
                    if (ImGui::Checkbox("Water effects", &fx))
                        water_stereo_set_effects_live(fx);
                    help("The game's distortion at and under the water surface. "
                         "This session only; the performance log records each "
                         "change.");
                }
            }
        }

        // OpenXR / Quest settings. The runtime is chosen once at startup, so
        // that one needs a restart; the rest apply at once.
        void runtime_section(Config& c)
        {
            static const int started_with = c.vr_runtime;
            const VrBackend running = vr_backend();
            ImGui::Text("Running on: %s",
                        running == VrBackendOpenXr ? "OpenXR"
                        : running == VrBackendOpenVr ? "OpenVR / SteamVR"
                                                     : "none");
            int runtime = c.vr_runtime;
            if (ImGui::Combo("VR runtime", &runtime,
                             "Auto (OpenXR, then SteamVR)\0OpenXR only\0"
                             "OpenVR / SteamVR only\0"))
            {
                c.vr_runtime = runtime;
                config_save_setting(L"vr", L"vr_runtime",
                    runtime == 1 ? L"openxr"
                    : runtime == 2 ? L"openvr" : L"auto");
            }
            help("Which VR system the game starts on. OpenXR only never "
                 "starts SteamVR behind your back: if OpenXR fails, the log "
                 "says why. Takes effect after restarting the game.");
            help("Reverb G2 with the Oasis driver: the controllers' menu "
                 "buttons only work with OpenVR. SteamVR's OpenXR does not "
                 "pass them on.");
            if (c.vr_runtime != started_with)
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                                   "Restart the game to apply this.");
            if (!g_adv)
                return;
            toggle("Match SteamVR grip pose", &c.xr_grip_match_openvr, L"vr",
                   L"xr_grip_match_openvr",
                   "Off: hands use OpenXR's own grip pose (Quest over Virtual "
                   "Desktop). On: the pose is converted to SteamVR's, which "
                   "the built-in hand tuning was made against.");
        }

        void overlay_section(Config& c)
        {
            slider("Panel distance", &c.overlay_vr_distance, 0.3f, 5.0f,
                   "%.2f m", L"vr", L"overlay_vr_distance",
                   "How far in front of you this window floats in the "
                   "headset, in metres.");
            slider("Panel width", &c.overlay_vr_width_degrees, 10.0f, 120.0f,
                   "%.0f deg", L"vr", L"overlay_vr_width_degrees",
                   "How wide this window looks in the headset, in degrees.");
            if (!g_adv)
                return;
            slider("Panel to the left", &c.overlay_vr_yaw_degrees, -90.0f,
                   90.0f, "%.0f deg", L"vr", L"overlay_vr_yaw_degrees",
                   "How far to the left of straight ahead this window floats, "
                   "in degrees, round your head (negative = to the right). "
                   "It keeps facing you.");
            slider("Panel up", &c.overlay_vr_pitch_degrees, -60.0f, 60.0f,
                   "%.0f deg", L"vr", L"overlay_vr_pitch_degrees",
                   "How far above straight ahead this window floats, in "
                   "degrees (negative = below).");
            slider("Hold menu to open", &c.overlay_vr_open_hold, 0.0f, 3.0f,
                   "%.1f s", L"vr", L"overlay_vr_open_hold",
                   "Hold the controller menu (pause) button this long to open "
                   "this window; a quicker press still pauses the game. 0 = "
                   "off. Touch and Reverb controllers only for now.");
        }

        // `vr`: laid out for the headset panel (the window fills the
        // panel's square and stays put), else for the desktop window.
        // TR7-Menu-Hook (1.1.0, user 2026-10-27: "lets not have a sub
        // window, lets just take the options from the TR7 mod and format
        // them into the VR mod"). Its useful items, done here directly
        // (tr7_menu_hook.cpp): player, time and display through the game's
        // own functions and switches, its saved options through its
        // registry values. Its developer windows (instance viewer, material
        // editor, script debug) stay behind F8, on the off-hand panel.
        void tr7_check(const char* label, Tr7Flag flag, const char* tip)
        {
            bool on = false;
            if (!tr7_flag(flag, &on))
                return;
            if (ImGui::Checkbox(label, &on))
                tr7_set_flag(flag, on);
            help(tip);
        }

        void tr7_saved_check(const char* label, const char* name,
                             bool fallback, const char* tip)
        {
            bool on = tr7_option_bool(name, fallback);
            if (ImGui::Checkbox(label, &on))
                tr7_set_option_bool(name, on);
            help(tip);
        }

        void tr7_saved_slider(const char* label, const char* name,
                              float fallback, float lo, float hi,
                              const char* format)
        {
            static float editing[8];
            static const char* editing_name[8] = {};
            int slot = 0;
            while (slot < 7 && editing_name[slot] && editing_name[slot] != name)
                ++slot;
            if (editing_name[slot] != name)
            {
                editing_name[slot] = name;
                editing[slot] = tr7_option_float(name, fallback);
            }
            ImGui::SliderFloat(label, &editing[slot], lo, hi, format);
            // Saved once let go, not every frame of a drag.
            if (ImGui::IsItemDeactivatedAfterEdit())
                tr7_set_option_float(name, editing[slot]);
        }

        void mod_menu_section()
        {
            ImGui::SeparatorText("Player");
            if (ImGui::Button("Refill health"))
                tr7_refill_health();
            ImGui::SameLine();
            if (ImGui::Button("Next outfit"))
                tr7_next_outfit();
            help("Next outfit cycles Lara's outfits (with a model mod, its "
                 "models too).");
            if (float* time = tr7_time_multiplier())
            {
                ImGui::SliderFloat("Game speed", time, 0.1f, 4.0f, "%.2fx");
                ImGui::SameLine();
                if (ImGui::Button("Normal"))
                    *time = 1.0f;
            }

            if (g_adv)
            {
                ImGui::SeparatorText("Display");
                tr7_check("Wireframe", Tr7Wireframe,
                          "Draws the world as wireframe.");
                tr7_check("Hide the game's interface", Tr7HideUi,
                          "Hides the game's own menus and HUD.");
                tr7_check("Debug keypad", Tr7DebugKeypad,
                          "The game's developer keypad.");
            }

            ImGui::SeparatorText("Its saved settings (next game start)");
            {
                int skip = tr7_option_int("IntroSkip", 1);
                if (ImGui::Combo("Legal screen and intros", &skip,
                                 "Don't skip\0Skip legal\0Skip legal and intros\0"))
                    tr7_set_option_int("IntroSkip", skip);
            }
            tr7_saved_check("No cinematic bars", "NoCinematicBars", true,
                            "Removes the black bars in cutscenes.");
            tr7_saved_check("No motion blur", "NoMotionBlur", false,
                            "Turns off the game's motion blur.");
            tr7_saved_check("Hide its main-menu watermark", "NoWatermark", false,
                            "TR7-Menu-Hook's name on the main menu.");
            if (!g_adv)
                return;
            tr7_saved_slider("Free camera slow speed", "CameraSlowSpeed", 20.0f,
                             0.0f, 1000.0f, "%.0f");
            tr7_saved_slider("Free camera speed", "CameraNormalSpeed", 80.0f,
                             0.0f, 1000.0f, "%.0f");
            tr7_saved_slider("Free camera fast speed", "CameraFastSpeed", 200.0f,
                             0.0f, 1000.0f, "%.0f");

            ImGui::SeparatorText("Developer tools");
            if (ImGui::Button("Open its full menu (F8)") && g_hwnd)
            {
                // Shown on the off-hand panel, which this window hides.
                set_open(false);
                g_pass_f8 = 2;
                const LPARAM scan = (LPARAM)(MapVirtualKeyW(VK_F8, 0) << 16);
                PostMessageW(g_hwnd, WM_KEYDOWN, VK_F8, scan | 1);
                PostMessageW(g_hwnd, WM_KEYUP, VK_F8, scan | 1 | 0xC0000000);
                log("overlay: closed and F8 sent to TR7-Menu-Hook");
            }
            help("Its instance viewer, material editor and debug drawing. "
                 "Opens on your off hand; point with your main hand. F8 or "
                 "this button again closes it.");
        }

        void build_ui(bool vr)
        {
            Config& c = config_edit();
            g_adv = c.overlay_show_advanced;
            ImGuiWindowFlags flags = 0;
            if (vr)
            {
                ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
                ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize,
                                         ImGuiCond_Always);
                flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoCollapse;
            }
            else
            {
                ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f),
                                        ImGuiCond_FirstUseEver);
                ImGui::SetNextWindowSize(ImVec2(470.0f, 640.0f),
                                         ImGuiCond_FirstUseEver);
            }
            // Focused on opening, so the controllers start on its first item
            // (the Recentre button) without a click.
            if (g_just_opened)
                ImGui::SetNextWindowFocus();
            if (!ImGui::Begin("Tomb Raider: Legend VR settings", &g_open,
                              flags))
            {
                ImGui::End();
                return;
            }
            ImGui::TextWrapped("Changes apply at once and are saved to "
                               "trlvr.ini. Insert closes this window; the "
                               "game takes no mouse, keys or controllers "
                               "while it is open.");
            if (vr)
                ImGui::TextWrapped("Controllers: point with your main hand and "
                                   "pull the trigger, or: left stick moves, A "
                                   "selects, B goes back, right stick scrolls. "
                                   "On a slider: A, then left/right (hold LB / "
                                   "RB for slower / faster), then A. The menu "
                                   "button closes this (WMR, Index: "
                                   "hold both sticks in).");
            if (ImGui::Button("Recentre"))
                vr_reset_view();
            if (g_just_opened)
                ImGui::SetItemDefaultFocus();
            help("Recentre the view on where you are looking now (the same "
                 "as a double click of the left stick). This window is put "
                 "in front of you again too.");
            // Moved here from the pause menu's old "VR Settings" page (user
            // 2026-12-15). Both start once back in gameplay (an open pause
            // menu is backed out of), so this window closes.
            if (vr)
            {
                ImGui::SameLine();
                if (ImGui::Button("Holster setup"))
                {
                    tune_gear_tuning_request_from_menu();
                    set_open(false);
                }
                help("Place the holsters, belt items and pouches where they "
                     "suit your body: hold each where you want it and "
                     "pull the trigger. Starts in gameplay; this window "
                     "closes.");
                ImGui::SameLine();
                if (ImGui::Button("Hand calibration"))
                {
                    vr_hand_calibration_request_from_menu();
                    set_open(false);
                }
                help("Line Lara's hands and aim up with your controllers: "
                     "move each controller into her hand and squeeze the "
                     "grip, then aim the pistol at the target and pull the "
                     "trigger. Starts in gameplay; this window closes.");
            }
            ImGui::Spacing();
            if (!ImGui::BeginTabBar("##tabs",
                                    ImGuiTabBarFlags_FittingPolicyResizeDown))
            {
                ImGui::End();
                return;
            }
            // Each page scrolls by itself, so the tabs stay in reach.
            const auto begin_tab = [](const char* name) {
                if (!ImGui::BeginTabItem(name))
                    return false;
                ImGui::BeginChild("##page", ImVec2(0.0f, 0.0f),
                                  ImGuiChildFlags_NavFlattened);
                ImGui::PushItemWidth(
                    ImGui::GetContentRegionAvail().x * 0.5f);
                return true;
            };
            const auto end_tab = []() {
                ImGui::PopItemWidth();
                ImGui::EndChild();
                ImGui::EndTabItem();
            };
            if (begin_tab("View"))
            {
                view_section(c);
                if (g_adv)
                {
                    ImGui::SeparatorText("World and head scale");
                    scale_section(c);
                }
                if (ImGui::CollapsingHeader("Third-person cameras"))
                    camera_section(c);
                if (ImGui::CollapsingHeader("Cutscene theatre"))
                    theatre_section(c);
                if (ImGui::CollapsingHeader("Board diorama"))
                    diorama_section(c);
                end_tab();
            }
            if (begin_tab("First person"))
            {
                first_person_section(c);
                if (ImGui::CollapsingHeader("Motorbike"))
                    bike_section(c);
                end_tab();
            }
            if (begin_tab("God mode"))
            {
                god_section(c);
                end_tab();
            }
            if (begin_tab("Body"))
            {
                body_section(c);
                end_tab();
            }
            if (begin_tab("HUD"))
            {
                hud_section(c);
                if (ImGui::CollapsingHeader("This window in the headset"))
                    overlay_section(c);
                end_tab();
            }
            if (begin_tab("Controls"))
            {
                ImGui::SeparatorText("Hands and aiming");
                hands_section(c);
                ImGui::SeparatorText("Controls");
                controls_section(c);
                if (ImGui::CollapsingHeader("Weapons and aiming"))
                    weapons_section(c);
                if (ImGui::CollapsingHeader("Turning and comfort"))
                    turning_section(c);
                if (ImGui::CollapsingHeader("Button layout"))
                    layout_section(c);
                end_tab();
            }
            if (begin_tab("System"))
            {
                toggle("Show advanced settings", &c.overlay_show_advanced,
                       L"vr", L"overlay_show_advanced",
                       "Shows every setting in every tab: tuning, physics, "
                       "experiments and test tools. Off: only the everyday "
                       "ones; the hidden settings keep their values.");
                if (vr)
                {
                    ImGui::SeparatorText("Photo");
                    if (ImGui::Button("Take a photo"))
                    {
                        vr_submit_take_photo();
                        set_open(false);
                    }
                    help("Saves a wide flat picture (PNG, up to 3840x2160) "
                         "in the photos folder next to the game, to show "
                         "outside VR. This window closes and a three second "
                         "countdown starts: look at the middle of what you "
                         "want in the picture.");
                    slider("Photo width", &c.photo_fov, 60.0f, 116.0f,
                           "%.0f deg", L"vr", L"photo_fov",
                           "How much fits in: wider shows more, but "
                           "stretches things at the edges.");
                }
                ImGui::SeparatorText("Picture");
                slider("Brightness", &c.picture_brightness, -0.5f, 0.5f,
                       "%+.2f", L"vr", L"picture_brightness",
                       "Added to the whole image in the headset.");
                slider("Contrast", &c.picture_contrast, 0.5f, 2.0f, "%.2f",
                       L"vr", L"picture_contrast",
                       "Spread about mid grey. Above 1 deepens a washed-out "
                       "picture.");
                slider("Sharpening", &c.sharpening, 0.0f, 1.0f, "%.2f",
                       L"vr", L"sharpening",
                       "Contrast-adaptive sharpening (AMD CAS) on the headset "
                       "image: soft areas are sharpened more than edges, so it "
                       "adds little halo or shimmer. 0 = off.");
                slider("Ambient occlusion", &c.ambient_occlusion, 0.0f, 1.0f,
                       "%.2f", L"vr", L"ambient_occlusion",
                       "Soft shading in corners, cracks and where things "
                       "touch the ground. Costs graphics card time. 0 = off.");
                if (c.ambient_occlusion > 0.0f)
                {
                    slider("Occlusion reach", &c.ambient_occlusion_radius,
                           0.1f, 1.5f, "%.2f m", L"vr",
                           L"ambient_occlusion_radius",
                           "How far from a corner the shading spreads.");
                    toggle("Show the shading only", &c.ambient_occlusion_show,
                          L"vr", L"ambient_occlusion_show",
                          "Test view: the shading alone, on white.");
                }
                slider("Saturation", &c.picture_saturation, 0.0f, 2.0f,
                       "%.2f", L"vr", L"picture_saturation",
                       "Colour strength of the headset image. 1 = as the "
                       "game draws it, 0 = black and white, 2 = double.");
                slider("Vibrance", &c.picture_vibrance, -1.0f, 1.0f, "%+.2f",
                       L"vr", L"picture_vibrance",
                       "A gentler saturation: dull colours are strengthened "
                       "more than strong ones, so skin and bright colours "
                       "stay natural. 0 = off.");
                slider("Temperature", &c.picture_temperature, -1.0f, 1.0f,
                       "%+.2f", L"vr", L"picture_temperature",
                       "White balance: below 0 cooler (bluer), above 0 "
                       "warmer (more orange). 0 = as the game draws it.");
                slider("Tint", &c.picture_tint, -1.0f, 1.0f, "%+.2f", L"vr",
                       L"picture_tint",
                       "White balance: below 0 greener, above 0 more "
                       "magenta. 0 = as the game draws it.");
                slider("Fake HDR", &c.picture_fake_hdr, 0.0f, 1.0f, "%.2f",
                       L"vr", L"picture_fake_hdr",
                       "Local tone mapping: dark areas lifted and bright ones "
                       "rolled off while local detail and contrast are "
                       "boosted, like an HDR photo. 0 = off.");
                toggle("Use the game's brightness / contrast",
                       &c.picture_follow_game, L"vr", L"picture_follow_game",
                       "The game's own sliders only work fullscreen; this "
                       "applies what they set to the headset image instead.");
                if (g_adv)
                    colour_grading_section(c);
                if (ImGui::Button("Reset colour"))
                    reset_colour(c);
                help("Puts Saturation, Fake HDR, Vibrance, Temperature, Tint "
                     "and the colour grading settings back to their defaults "
                     "(Brightness, Contrast and Sharpening are left alone).");
                if (g_adv)
                    toggle("Movies, menus and loading screens at 4:3",
                           &c.movie_widen_4x3, L"vr", L"movie_widen_4x3",
                           "On: movies, menus and loading screens are drawn at "
                           "4:3, as the game made them. Off: they fill the "
                           "headset view and come out about 0.7x too narrow.");
                ImGui::SeparatorText("Performance");
                performance_section(c);
                ImGui::SeparatorText("VR runtime (OpenXR / Quest)");
                runtime_section(c);
                if (tr7_menu_hook_present() &&
                    ImGui::CollapsingHeader("TR7-Menu-Hook"))
                    mod_menu_section();
                end_tab();
            }
            ImGui::EndTabBar();
            ImGui::End();
        }
    }

    bool overlay_open()
    {
        return g_ready && g_open;
    }

    void overlay_before_reset()
    {
        // The panel target is in D3DPOOL_DEFAULT: made again on next use.
        release_panel();
        g_panel_failed = false;
        g_frame_built = false;
        if (g_ready)
            ImGui_ImplDX9_InvalidateDeviceObjects();
    }

    void overlay_device_closing(IDirect3DDevice9* real_device)
    {
        if (!g_ready || real_device != g_device)
            return;
        // The window outlives the device (the game makes a new one when
        // anti-aliasing is switched), so hand its procedure back and start
        // again on the next device.
        if (g_hwnd && IsWindow(g_hwnd) && g_game_proc)
        {
            if (g_unicode)
                SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC,
                                  reinterpret_cast<LONG_PTR>(g_game_proc));
            else
                SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC,
                                  reinterpret_cast<LONG_PTR>(g_game_proc));
        }
        if (g_hook)
            UnhookWindowsHookEx(g_hook);
        g_hook = nullptr;
        window_block_game_mouse(false);
        release_panel();
        g_panel_failed = false;
        g_frame_built = false;
        ImGui_ImplDX9_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        g_device = nullptr;
        g_hwnd = nullptr;
        g_game_proc = nullptr;
        g_ready = false;
        g_open = false;
    }

    namespace
    {
        // One ImGui frame: the controllers in, the window laid out, drawn
        // into draw data. False if the menu button closed it instead.
        bool build_frame(bool vr)
        {
            // Never inside itself: something it calls into that makes the
            // game present again would end this frame under it.
            static bool building = false;
            if (building)
                return false;
            struct Guard { bool& b; ~Guard() { b = false; } } guard{ building };
            building = true;
            if (!poll_pad())
                return false;
            ImGui_ImplDX9_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGuiIO& io = ImGui::GetIO();
            g_client_size = io.DisplaySize;     // the Win32 backend's: client pixels
            if (vr)
                io.DisplaySize = ImVec2((float)kPanelSize, (float)kPanelSize);
            feed_gamepad(io);
            // After the Win32 backend's own mouse position: the last event
            // in a frame wins.
            if (vr && g_pointer_fresh)
            {
                io.AddMousePosEvent(g_pointer_in.u * (float)kPanelSize,
                                    g_pointer_in.v * (float)kPanelSize);
                io.AddMouseButtonEvent(0, g_pointer_in.down);
                g_pointer_at = GetTickCount64();
            }
            g_pointer_fresh = false;
            ImGui::NewFrame();
            // The focus ring on the first item from the start: by default
            // ImGui shows it only after a directional press.
            if (g_just_opened)
                ImGui::SetNavCursorVisible(true);
            build_ui(vr);
            g_just_opened = false;
            ImGui::Render();
            g_frame_built = true;
            return true;
        }

        // The draw data onto `target`, with the device state restored
        // around it (the backend restores what it changes, but not the
        // render target, which the game may have left on anything). `clear`
        // first clears it to transparent (the panel: ImGui's blending then
        // leaves it premultiplied); the game's depth buffer is left out
        // (ImGui does not depth test, and it may not fit).
        void render_to(IDirect3DSurface9* target, ImDrawData* data, bool clear)
        {
            IDirect3DSurface9* old_target = nullptr;
            IDirect3DSurface9* old_depth = nullptr;
            D3DVIEWPORT9 old_viewport{};
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetDepthStencilSurface(&old_depth);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, target)))
            {
                g_device->SetDepthStencilSurface(nullptr);
                if (clear)
                    g_device->Clear(0, nullptr, D3DCLEAR_TARGET,
                                    D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    ImGui_ImplDX9_RenderDrawData(data);
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                g_device->SetViewport(&old_viewport);
                old_target->Release();
            }
            g_device->SetDepthStencilSurface(old_depth);
            if (old_depth)
                old_depth->Release();
        }
    }

    bool overlay_request_open(bool open)
    {
        if (!g_ready)
            return false;
        if (open != g_open)
            set_open(open);                 // the same path as Insert
        return true;
    }

    unsigned overlay_open_count()
    {
        return g_open_count;
    }

    void overlay_set_pointer(const OverlayPointer& pointer)
    {
        g_pointer_in = pointer;
        g_pointer_fresh = true;
    }

    void overlay_set_pad(const OverlayPad& pad)
    {
        g_pad_in = pad;
        g_pad_fresh = true;
    }

    IDirect3DTexture9* overlay_vr_texture()
    {
        // Nothing at all while closed (or before the overlay is up: it
        // starts from the first overlay_frame).
        if (!g_ready || !g_open)
            return nullptr;
        sync_open();
        if (!g_open || !ensure_panel() || !build_frame(true))
            return nullptr;
        ImDrawData* data = ImGui::GetDrawData();
        if (!data || data->DisplaySize.x <= 0.0f ||
            data->DisplaySize.y <= 0.0f)
            return nullptr;
        render_to(g_panel_surface, data, true);
        if (!g_panel_logged)
        {
            g_panel_logged = true;
            log("overlay: shown in the headset as a %ux%u panel, %.2f m away, "
                "%.0f deg wide", kPanelSize, kPanelSize,
                (double)config().overlay_vr_distance,
                (double)config().overlay_vr_width_degrees);
        }
        return g_panel;
    }

    void overlay_frame(IDirect3DSwapChain9* chain)
    {
        // Initialised even while closed: the toggle key is seen by the
        // window procedure this installs.
        if (!init(chain))
            return;
        sync_open();
        if (!g_open)
        {
            g_frame_built = false;
            return;
        }

        IDirect3DSurface9* back = nullptr;
        D3DSURFACE_DESC desc{};
        if (FAILED(chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &back)) ||
            !back)
            return;
        if (FAILED(back->GetDesc(&desc)) || !desc.Width || !desc.Height)
        {
            back->Release();
            return;
        }

        // Already built for the headset this frame (overlay_vr_texture): the
        // same draw data, not a second frame.
        const bool built = g_frame_built;
        g_frame_built = false;
        if (!built && !build_frame(false))
        {
            back->Release();
            return;
        }

        // ImGui laid this out in the window's client pixels (for the
        // headset, in the panel's square at the client's top left). The back
        // buffer is the two-eye image, usually far larger and of another
        // shape, and is squeezed into the window when presented -- so the
        // draw data is stretched to the back buffer here, and comes out at
        // its intended size and shape on the monitor, under the mouse.
        ImDrawData* data = ImGui::GetDrawData();
        const ImVec2 client = g_client_size.x > 0.0f && g_client_size.y > 0.0f
            ? g_client_size
            : (data ? data->DisplaySize : ImVec2(0.0f, 0.0f));
        if (data && client.x > 0.0f && client.y > 0.0f)
        {
            const ImVec2 scale((float)desc.Width / client.x,
                               (float)desc.Height / client.y);
            for (int n = 0; n < data->CmdListsCount; ++n)
            {
                ImDrawList* list = data->CmdLists[n];
                for (int i = 0; i < list->VtxBuffer.Size; ++i)
                {
                    list->VtxBuffer[i].pos.x *= scale.x;
                    list->VtxBuffer[i].pos.y *= scale.y;
                }
            }
            data->ScaleClipRects(scale);
            data->DisplayPos.x *= scale.x;
            data->DisplayPos.y *= scale.y;
            data->DisplaySize = ImVec2((float)desc.Width, (float)desc.Height);
            render_to(back, data, false);
        }
        back->Release();
    }
}
