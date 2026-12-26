// The VR controllers, as the keyboard and mouse the game is played with.
//
// The first version fed XInput. The game has a gamepad scheme, so looking like
// a pad seemed the shortest route, and it was wrong twice over.
//
// Structurally: a thumbstick maps deflection to a turn *rate*, capped by the
// game's sensitivity. It cannot flick the way a mouse can, and aim here is
// deliberately decoupled from the head so the controllers can drive it later.
// Routing that through a stick builds in exactly the limit you would then
// have to take out again.
//
// Practically: the game calls XInputGetState once at startup, is told no pad
// is connected -- because no action happened to be active in that instant --
// and never asks again. trlvr_input.log showed it plainly: runtime found,
// manifest accepted, every handle resolved, and the "after 300 polls" line
// never reached. A perfect gamepad mapping would have been polled once and
// abandoned.
//
// So this drives the keyboard and mouse the game is actually played with,
// through SendInput, from the d3d9 side -- which is guaranteed to be loaded
// and runs every frame. The game takes its keyboard through window messages
// (USER32 gives it only cursor functions, no GetAsyncKeyState) and its mouse
// through GetCursorPos with a recentre, and synthesised input reaches both.
//
// Keys are sent as scan codes. The game binds physical keys (DirectInput
// scan codes, its Input slots), so the mod's internal names (W A S D, E, Q
// ...) only say which of the game's actions is meant: each is sent as the key
// the game has bound to that action right now (game_binding_scan), whatever
// the keyboard layout or the player's own bindings (French tester
// 2026-12-22: on AZERTY, A went out as the grapple key; the French game also
// moves with the arrows).
//
// One action set stays active everywhere. In menus, the same physical inputs
// are translated to arrows, Enter and Escape. This avoids depending on a
// second SteamVR action set (which some runtimes left completely unbound).
// Menu state comes from the engine's UI screen stack at 0x00F16E90.
//
//     mov ecx,[0x00F16E90] / test ecx,ecx / setge al
//
// so knowing a menu is up needs no hook at all. The top screen's id is logged
// on every change, because if HUD elements turn out to live on the same stack
// the menu set would be live during play -- and the log would say so at once.
#include "vr_input.h"
#include "vr_backend.h"
#include "lang.h"
#include "../proxy/window.h"
#include "../proxy/overlay.h"
#include "menu_panel.h"
#include "dpad_gesture.h"

#include "camera_head.h"
#include "hud_capture.h"
#include "ui_space.h"
#include "tune.h"
#include "vr_gesture.h"
#include "finger_input.h"
#include "gyro_pad.h"
#include "godmode/board_leash.h"
#include "vr_session.h"
#include "vr_submit.h"

#include "../common/config.h"
#include "../common/log.h"

#include "xr_runtime.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <windows.h>
#include <xinput.h>     // types only; XInputGetState is loaded at run time

namespace trlvr
{
    namespace
    {
        enum Output { KEY, MOUSE_LEFT, RECENTRE, GEAR_TUNING };

        struct Button
        {
            const char*          path;
            Output               out;
            WORD                 vk;
            int                  handle;   // logical action id + 1
            bool                 was;      // for the edge-triggered recentre
        };

        Button g_game[] = {
            { "/actions/gameplay/in/jump",       KEY,        VK_SPACE,  0, false },
            { "/actions/gameplay/in/interact",   KEY,        'E',       0, false },
            { "/actions/gameplay/in/dive",       KEY,        'F',       0, false },
            { "/actions/gameplay/in/fire",       MOUSE_LEFT, 0,         0, false },
            { "/actions/gameplay/in/grapple",    KEY,        'Q',       0, false },
            { "/actions/gameplay/in/grenade",    KEY,        'K',       0, false },
            { "/actions/gameplay/in/aim",        KEY,        'Z',       0, false },
            { "/actions/gameplay/in/lockon",     KEY,        'G',       0, false },
            { "/actions/gameplay/in/weapon",     KEY,        VK_END,    0, false },
            { "/actions/gameplay/in/pause",      KEY,        VK_ESCAPE, 0, false },
            { "/actions/gameplay/in/medkit",     KEY,        VK_HOME,   0, false },
            { "/actions/gameplay/in/light",      KEY,        VK_DELETE, 0, false },
            { "/actions/gameplay/in/binoculars", KEY,        VK_NEXT,   0, false },
            { "/actions/gameplay/in/recentre",   RECENTRE,   0,         0, false },
            { "/actions/gameplay/in/gear_tuning", GEAR_TUNING, 0,       0, false },
            // The PDA (retail Tab, Input slot 11; tester report 2026-10-06:
            // it had no button). Right stick double-click, which developer
            // gear tuning had (F6 still opens that).
            { "/actions/gameplay/in/pda",        KEY,        VK_TAB,    0, false },
        };

        const int kGameButtons = (int)(sizeof(g_game) / sizeof(g_game[0]));
        enum GameButton
        {
            GameJump, GameInteract, GameDive, GameFire, GameGrapple,
            GameGrenade, GameAim, GameLockOn, GameWeapon, GamePause,
            GameMedkit, GameLight, GameBinoculars, GameRecentre,
            GameGearTuning, GamePda
        };

        // Logical actions: one per g_game entry, then the held flick. A
        // handle is the id plus one, so zero still means "none".
        const int kLogicalFlick = kGameButtons;
        // The left stick held in, as it is: the radial gear menu is open
        // for as long as it is.
        const int kLogicalStickHeld = kGameButtons + 1;
        const int kLogicalCount = kGameButtons + 2;
        const int kMoveHandle = kLogicalCount + 1;
        const int kLookHandle = kLogicalCount + 2;
        bool g_logical[kLogicalCount]{};

        int g_move = kMoveHandle;
        int g_look = kLookHandle;
        // Y held as a plain button (beside its click/long-press bindings):
        // the board-mode finger flick. The long-press "light" output only
        // pulses, so it could not hold the flick loaded (test 2026-10-03).
        int g_flick_action = kLogicalFlick + 1;
        bool g_handhold_haptic[2] = { true, true };
        // Grip buttons as last sampled by vr_input_update (left, right).
        bool g_grip_held[2] = { false, false };
        // Snap turning: the right stick must return near centre between steps.
        bool g_snap_turn_armed = true;
        // Physical crouch holding the crouch key, and when it last ended.
        bool g_physical_crouch = false;
        // Hand calibration or holster setup ran: how low the headset was
        // when it ended is not a crouch (user 2026-12-26).
        bool g_crouch_after_setup = false;
        float g_crouch_base = 0.0f;
        ULONGLONG g_physical_stand_at = 0;
        // Physical triggers (left, right), as last sampled in gameplay.
        bool g_trigger_held[2] = { false, false };
        // SteamVR skeletal input (finger tracking, 2026-10-10): per hand,
        // the finger curls and splays read after each UpdateActionState.
        struct FingerState
        {
            bool valid = false;
            int level = -1;            // EVRSkeletalTrackingLevel
            float curl[5]{};
            float splay[4]{};
            // Each finger's sideways angle from the middle finger (index,
            // middle = 0, ring, pinky; radians, pinky-ward positive),
            // measured on SteamVR's bones.
            float spread[4]{};
            bool spread_valid = false;
            // The thumb tip in the hand's own frame (thumb_from_bones) and
            // how far it has closed on the index tip (0..1).
            float thumb[4]{};
            bool thumb_valid = false;
            float palm_sign = 0.0f;    // which side of the knuckles is palm
            bool reported_on = false;
            bool reported_off = false;
            FingerCurls eased;         // finger_input's eased curls
        };
        FingerState g_fingers[2];
        // God mode: each hand's grab from its finger pose (finger_grabbing;
        // pinch or fist), physical hands (left, right). False while the
        // finger data is off (vr_input_hand_grab falls back to the grip).
        bool g_pose_grab[2] = { false, false };
        // God mode's claim on each physical hand (as Underworld's
        // update_claims): a grip / trigger press made while the hand is the
        // mod's (near or on table-Lara) stays withheld from the game until
        // it is released, wherever the hand goes. g_god_claim_was: last
        // frame's claim, which keeps that hand off the gear cross.
        bool g_claim_grip[2] = { false, false };
        bool g_claim_trig[2] = { false, false };
        bool g_god_claim_was[2] = { false, false };
        // finger_debug: SteamVR's bone positions (model space, metres,
        // without the controller) and its animation-side curls.
        float g_finger_bones[2][31][3];
        bool g_finger_bones_valid[2] = { false, false };
        ULONGLONG g_finger_debug_logged = 0;
        unsigned g_grip_samples[2] = { 0, 0 };
        bool g_grip_missing_reported[2] = { false, false };
        bool g_handhold_haptic_error_reported[2] = { false, false };

        bool g_ready = false;
        bool g_given_up = false;

        // What the mod itself is holding down. A key is released exactly once
        // and only if it was pressed here, so there is never a stray key-up
        // for something the player is holding on the real keyboard.
        bool g_held[256] = { false };
        bool g_mouse_left = false;

        // Stick directions, latched with hysteresis so a stick resting near
        // the threshold does not chatter the key up and down.
        bool g_stick_dir[4] = { false };  // Physical left-stick latch
        bool g_move_dir[4] = { false };   // W A S D after traversal mapping
        bool g_first_person_jump_held = false;
        bool g_nav_dir[4]  = { false };   // up left down right
        unsigned g_move_reports = 0;
        unsigned g_last_move_mask = 0;
        int g_last_ledge_pull_dir = 0;
        bool g_last_ledge_pull_up = false;
        bool g_ledge_pull_left = false;
        bool g_ledge_pull_right = false;
        bool g_ledge_pull_up = false;
        DWORD g_ledge_pull_requested_at = 0;
        bool g_ledge_climb_followthrough = false;
        // Jump is tapped, not held, for a two-hand pull-up: holding it is
        // what picks the game's slow pull-up (user 2026-10-06).
        DWORD g_ledge_jump_until = 0;
        bool g_vine_pull_up = false;
        bool g_vine_pull_down = false;
        DWORD g_ledge_hand_keys_at = 0;   // ledge shimmy keys from the hands
        DWORD g_menu_back_until = 0;      // Escape pulse in the menus
        bool g_vine_pull_left = false;
        bool g_vine_pull_right = false;
        int g_last_vine_pull_dir = 0;
        int g_last_vine_pull_side = 0;
        int g_vine_look_side = 0;
        unsigned g_vine_look_reports = 0;
        // A vine pull holds its direction at least kVineStrokeMs while a
        // hand still holds (user 2026-10-11: pulls failed now and then).
        // Lara's climb carries the controller up past the anchor within a
        // fraction of a second, which released the key before the game's
        // climb step had started or finished.
        const DWORD kVineStrokeMs = 800;   // was 500 (still missed pulls)
        // Each held climb key's effect, for diagnosing missed pulls.
        DWORD g_vine_key_at = 0;
        int g_vine_key_dir = 0;
        float g_vine_key_height = 0.0f;
        unsigned g_vine_key_reports = 0;
        DWORD g_vine_stroke_until = 0;
        int g_vine_stroke_dir = 0;
        // One direction per grip (user 2026-10-11): the first clear pull of
        // the driving grip decides up or down; after climbing past the hand
        // it reads the other way, which pulled Lara back. A new grip
        // decides again.
        unsigned g_vine_lock_serial = 0;
        int g_vine_lock_dir = 0;
        bool g_vine_lock_reported = false;
        unsigned g_vine_pull_reports = 0;
        unsigned g_ledge_pull_reports = 0;
        // Hand-over-hand on a ledge or swing bar. A "stroke" is one fresh
        // grip that then pulls >= 8 cm sideways. Strokes by alternating
        // hands in the same direction, each within 1 s of the last, request
        // the retail fast traversal: FastTraversal::Update (0x00564360, run
        // by PlayerSM::Process on PlayerSM+0x4C) sets its "doing" bit while
        // the Action button (LT here, key E) is HELD, and the shimmy /
        // traverse animation scripts ask IsFastTraversing. On a bar the
        // HPoleFastTraverse flag is also set directly (camera_head.cpp).
        struct FastShimmyState
        {
            unsigned seen_serial[2] = { 0, 0 };
            unsigned stroke_serial[2] = { 0, 0 };
            DWORD regrip_at = 0;
            int last_hand = -1;
            int last_direction = 0;
            int strokes = 0;
            DWORD last_stroke_at = 0;
            int held_direction = 0;
            bool active = false;
            bool holding = false;
            DWORD released_at = 0;
            unsigned last_flags = 0xFFFFFFFFu;
            unsigned flag_reports = 0;
        };
        FastShimmyState g_fast_shimmy;
        // Hand-over-hand on a vertical hold (vine, chain, ladder): the same
        // stroke idea with the up pull. Climbing carries across the hand
        // swap, and Action (E, retail fast traversal) is held while hands
        // alternate when the game allows it there.
        FastShimmyState g_fast_climb;
        // Raw left stick this frame: x right, y forward.
        float g_move_raw[2] = { 0.0f, 0.0f };
        // Radial gear menu (user 2026-10-09): the medipack button (left
        // stick long press) opens it, the left stick then picks a direction
        // instead of moving -- up medipack (Home), right binoculars (Page
        // Down), down weapon switch (End), left light (Delete) -- with the
        // game's own flat cross shown. Closes on a pick, the button again,
        // a menu or after 4 s; the stick then moves Lara only once it has
        // been back near centre.
        bool      g_radial_open = false;
        bool      g_radial_button_was = false;
        bool      g_radial_wait_centre = false;
        ULONGLONG g_radial_open_at = 0;
        WORD      g_radial_key = 0;
        ULONGLONG g_radial_key_until = 0;

        // Immersive off: always. Immersive third person: gear_menu = radial.
        // Immersive first person keeps its hand gestures.
        bool radial_gear_menu_enabled()
        {
            if (!config().immersive_any())
                return true;
            // First person: the gear buttons give way to the gestures, and
            // the stick click is the radial menu, the hold the pause (user
            // 2026-10-12: "worked in third person but not first person").
            if (camera_first_person_active())
                return true;
            return config().gear_menu_radial && !camera_first_person_active();
        }

        float g_mouse_rem[2] = { 0.0f, 0.0f };
        float g_first_person_turn = 0.0f;
        LARGE_INTEGER g_qpf{};
        LARGE_INTEGER g_last{};

        bool     g_in_menu = false;
        int      g_last_index = -2;
        short    g_last_screen = -2;
        unsigned g_frames_in_set = 0;
        bool     g_first_output = false;
        bool     g_light_grip_was = false;
        // Third-person immersive: a left grip that toggled the chest light
        // is not also the grapple key until it is released.
        bool     g_light_grip_claim = false;
        // Third-person gear cross: a d-pad of gear icons in front of the
        // waist, grabbed with either hand. Body frame metres.
        // Centre, movable with the middle handle and saved to the INI
        // ([controls] gear_cross_right/up/forward).
        float kGearCross[3] = { 0.0f, -0.42f, 0.34f };
        bool  g_gear_loaded = false;
        // How much the cross stays put when the head turns (user
        // 2026-10-08): 0 = turns with the head (the old behaviour), 1 =
        // fixed in the room at the recentred forward, between = follows that
        // fraction less. [controls] gear_cross_x_rate.
        float g_gear_x_rate = 1.0f;
        bool  g_gear_anchor_valid = false;
        float g_gear_anchor = 0.0f;         // tracking-space yaw, radians
        // Cross frame -> body frame: right = r0*a + f0*b, forward =
        // r0*c + f0*d (a rotation about the vertical).
        float g_gear_basis[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        const float kGearSpacing = 0.10f;
        // Grab reach per icon, a sphere round each (6 cm was too small to
        // hit easily, user 2026-10-08); neighbours overlap and the nearest
        // icon wins. The middle handle keeps a smaller sphere. Both 40%
        // smaller once tested from Lara's palm (user 2026-10-09, with the
        // debug spheres): 9 -> 5.4 cm, 5 -> 3 cm.
        const float kGearRadius = 0.054f;
        const float kGearHandleRadius = 0.03f;
        const float kGearNearRange = 0.35f;   // icons brighten inside this
        // The retail gear cross (user, 2026-10-01): up = medipack,
        // right = binoculars, down = weapon switch, left = flashlight.
        const WORD  kGearKeys[4] = { VK_HOME, VK_NEXT, VK_END, VK_DELETE };
        const char* const kGearNames[4] = {
            "medipack", "binoculars", "weapon switch", "flashlight" };
        // The middle handle: grip it to drag the whole cross.
        int       g_gear_drag_hand = -1;
        float     g_gear_drag_offset[3]{};
        int       g_gear_handle_hover[2] = { -1, -1 };

        void gear_cross_load()
        {
            if (g_gear_loaded)
                return;
            g_gear_loaded = true;
            wchar_t path[MAX_PATH]{}, value[32]{};
            swprintf_s(path, L"%strlvr.ini", exe_dir());
            const wchar_t* keys[3] = { L"gear_cross_right", L"gear_cross_up",
                                       L"gear_cross_forward" };
            for (int k = 0; k < 3; ++k)
            {
                // The controller profile supplies a default (tune.cpp).
                tune_profile_read(L"controls", keys[k], value, 32);
                wchar_t* end = nullptr;
                const float v = wcstof(value, &end);
                if (end != value && std::isfinite(v) && fabsf(v) < 1.5f)
                    kGearCross[k] = v;
            }
            wchar_t rate[32]{};
            GetPrivateProfileStringW(L"controls", L"gear_cross_x_rate",
                                     L"1.0", rate, 32, path);
            const float r = (float)_wtof(rate);
            g_gear_x_rate = std::isfinite(r) ? fminf(fmaxf(r, 0.0f), 1.0f)
                                             : 1.0f;
            log("controls: gear cross centre (%+.2f, %+.2f, %+.2f) m, "
                "stays put for %.0f%% of head turns", kGearCross[0],
                kGearCross[1], kGearCross[2], g_gear_x_rate * 100.0f);
        }

        // Within arm's reach of the body (user 2026-10-08: players could drag
        // it somewhere they could not get back to): 0.65 m round the body
        // horizontally, in front of it, from 0.9 m below the eyes to 0.2 m
        // above.
        void gear_cross_clamp()
        {
            const float kReach = 0.65f;
            const float h = sqrtf(kGearCross[0] * kGearCross[0] +
                                  kGearCross[2] * kGearCross[2]);
            if (h > kReach)
            {
                kGearCross[0] *= kReach / h;
                kGearCross[2] *= kReach / h;
            }
            kGearCross[2] = fmaxf(kGearCross[2], 0.05f);
            kGearCross[1] = fminf(fmaxf(kGearCross[1], -0.9f), 0.2f);
        }

        void gear_cross_save()
        {
            wchar_t path[MAX_PATH]{}, value[32]{};
            swprintf_s(path, L"%strlvr.ini", exe_dir());
            const wchar_t* keys[3] = { L"gear_cross_right", L"gear_cross_up",
                                       L"gear_cross_forward" };
            for (int k = 0; k < 3; ++k)
            {
                swprintf_s(value, L"%.3f", kGearCross[k]);
                WritePrivateProfileStringW(L"controls", keys[k], value, path);
            }
            WritePrivateProfileStringW(nullptr, nullptr, nullptr, path);
            log("controls: gear cross moved and saved at (%+.2f, %+.2f, "
                "%+.2f) m", kGearCross[0], kGearCross[1], kGearCross[2]);
        }
        bool      g_gear_active = false;
        int       g_gear_hover[2] = { -1, -1 };
        bool      g_gear_grip_was[2] = { false, false };
        bool      g_gear_grip_claim[2] = { false, false };
        WORD      g_gear_pulse_key = 0;
        ULONGLONG g_gear_pulse_until = 0;
        int       g_gear_flash_item = -1;
        ULONGLONG g_gear_flash_at = 0;
        float     g_gear_nearness = 0.0f;

        // The cross's own yaw: the anchor (recentred forward) plus
        // (1 - rate) of the head's turn away from it.
        void gear_cross_frame_update()
        {
            float hx = 0.0f, hz = 1.0f;
            if (!vr_head_forward_xz(&hx, &hz))
                return;
            const float head = atan2f(hx, hz);
            if (!g_gear_anchor_valid)
            {
                g_gear_anchor = head;
                g_gear_anchor_valid = true;
            }
            float turn = head - g_gear_anchor;
            while (turn > 3.14159265f) turn -= 6.28318531f;
            while (turn < -3.14159265f) turn += 6.28318531f;
            const float yaw = g_gear_anchor + (1.0f - g_gear_x_rate) * turn;
            const float cx = sinf(yaw), cz = cosf(yaw);
            // Right vectors are (-z, x) of the forwards (as the body frame).
            const float crx = -cz, crz = cx;
            const float hrx = -hz, hrz = hx;
            g_gear_basis[0] = crx * hrx + crz * hrz;   // cr . hr
            g_gear_basis[1] = cx * hrx + cz * hrz;     // c  . hr
            g_gear_basis[2] = crx * hx + crz * hz;     // cr . h
            g_gear_basis[3] = cx * hx + cz * hz;       // c  . h
        }

        void gear_cross_to_body(const float in[3], float out[3])
        {
            const float r = in[0], f = in[2];
            out[0] = r * g_gear_basis[0] + f * g_gear_basis[1];
            out[1] = in[1];
            out[2] = r * g_gear_basis[2] + f * g_gear_basis[3];
        }

        void body_to_gear_cross(const float in[3], float out[3])
        {
            const float r = in[0], f = in[2];
            out[0] = r * g_gear_basis[0] + f * g_gear_basis[2];
            out[1] = in[1];
            out[2] = r * g_gear_basis[1] + f * g_gear_basis[3];
        }

        // Positions in the body frame (head yaw), as the hands are measured.
        void gear_item_position(int item, float out[3])
        {
            static const float dir[4][2] = {
                { 0.0f, 1.0f }, { 1.0f, 0.0f }, { 0.0f, -1.0f },
                { -1.0f, 0.0f } };
            const float local[3] = {
                kGearCross[0] + dir[item][0] * kGearSpacing,
                kGearCross[1] + dir[item][1] * kGearSpacing,
                kGearCross[2] };
            gear_cross_to_body(local, out);
        }
        // Third-person immersive test log: button press edges (capped).
        bool     g_tp_button_was[32] = { false };
        unsigned g_tp_button_reports = 0;
        bool     g_tp_reported = false;
        bool     g_light_key_pulse = false;
        bool     g_reported_immersive_light = false;
        bool     g_in_movie = false;
        bool     g_holster_drawn[2] = { false, false };
        bool     g_holster_inside[2] = { false, false };
        bool     g_holster_grip_was[2] = { false, false };
        bool     g_holster_grip_consumed[2] = { false, false };
        bool left_hand_at_chest();
        int      g_pistol_draw_hand = -1;
        ULONGLONG g_pistol_drawn_at = 0;
        unsigned g_holster_reports[2] = { 0, 0 };
        int      g_binocular_hand = -1;
        bool     g_binocular_view = false;
        bool     g_binocular_key_pulse = false;
        ULONGLONG g_binocular_cancel_until = 0;
        int      g_grapple_hand = -1;
        // Pouches (immersive): a grenade/flare taken from the front of the
        // belt (between binoculars and grapple; first build had it on the
        // right chest) is thrown by a forward fling on release; a medipack
        // taken from the lower-left chest is used by releasing it at the
        // mouth. Body frame (metres from the HMD, yaw only): right, up,
        // forward. Both are drawn as outlines (vr_submit).
        const float kGrenadePouch[3] = { 0.0f, -0.42f, 0.06f };
        // Right chest (moved from the left; the light took that spot).
        const float kMedipackPouch[3] = { 0.13f, -0.25f, 0.03f };
        // Pouch items: 0 grenade, 1 medipack, 2 flare. The flare shares
        // the grenade's pouch (user 2026-12-12): a level gives Lara one or
        // the other (camera_throwable_item), and K throws whichever it is.
        TuneGear pouch_gear(int item)
        {
            return item == 1 ? TuneGearMedipack : TuneGearGrenade;
        }

        // A pouch's point: saved by the holster setup, else the default.
        void pouch_point(int item, float out[3])
        {
            if (tune_gear_position(pouch_gear(item), out))
                return;
            const float* p = item == 1 ? kMedipackPouch : kGrenadePouch;
            out[0] = p[0];
            out[1] = p[1];
            out[2] = p[2];
        }
        const float kMouth[3] = { 0.0f, -0.09f, 0.07f };
        const float kPouchRadius = 0.09f;
        const float kMouthRadius = 0.13f;
        // The hand holding a throwable (grenade or flare: one at a time)
        // and which pouch it came from (0 grenade, 2 flare).
        int      g_grenade_hand = -1;
        int      g_throwable_item = 0;
        int      g_medipack_hand = -1;
        float    g_grenade_start_forward = 0.0f;
        float    g_grenade_fast_speed = 0.0f;
        ULONGLONG g_grenade_fast_at = 0;
        bool     g_grenade_throw_pulse = false;
        bool     g_medipack_pulse = false;

        bool near_point(const float* point, float right, float up,
                        float forward, float radius)
        {
            const float dx = right - point[0];
            const float dy = up - point[1];
            const float dz = forward - point[2];
            return dx * dx + dy * dy + dz * dz <= radius * radius;
        }

        void vr_input_handhold_haptic_fwd(bool left);

        // The point of each hand tested against the cross: the palm of
        // Lara's hand model (user 2026-10-09: relative to the game's hand,
        // not the controller -- a controller held 15 degrees differently
        // moves its own origin, but hand calibration keeps her palm on the
        // real palm). The controller's tracked origin without the model.
        float g_gear_hand_point[2][3]{};
        bool  g_gear_hand_valid[2] = { false, false };
        bool  g_gear_hand_palm[2] = { false, false };

        bool gear_hand_point(int hand, float* r, float* u, float* fw)
        {
            const bool left = hand == 0;
            const bool palm = vr_hand_palm_body_position(left, r, u, fw);
            if (!palm && !vr_controller_body_position(left, r, u, fw))
                return false;
            static int reported[2] = { -1, -1 };
            if (reported[hand] != (palm ? 1 : 0))
            {
                reported[hand] = palm ? 1 : 0;
                log("controls: gear cross tests the %s hand's %s", left
                    ? "left" : "right", palm ? "palm (Lara's hand model)"
                                             : "controller origin");
            }
            g_gear_hand_palm[hand] = palm;
            return true;
        }

        // Hover and grab on the third-person gear cross. A grip press on a
        // hovered icon pulses that item's game key for 120 ms and claims
        // the grip (no grapple / lock-on key) until it is released.
        // blocked: hands that are god mode's (near or on table-Lara, last
        // frame's claim): they neither hover nor grab an icon.
        void update_gear_cross(bool active, bool left_grip, bool right_grip,
                               ULONGLONG now, const bool blocked[2])
        {
            const bool grips[2] = { left_grip, right_grip };
            gear_cross_load();
            // A recentre (left stick double-click, F1) also brings the
            // cross back to its default if it was left out of reach --
            // including positions saved before the drag limit existed.
            static unsigned recentre_seen = vr_recenter_generation();
            if (vr_recenter_generation() != recentre_seen)
            {
                recentre_seen = vr_recenter_generation();
                g_gear_anchor_valid = false;   // back in front of you
                const float before[3] = {
                    kGearCross[0], kGearCross[1], kGearCross[2] };
                gear_cross_clamp();
                const bool moved = before[0] != kGearCross[0] ||
                                   before[1] != kGearCross[1] ||
                                   before[2] != kGearCross[2];
                if (moved)
                {
                    const wchar_t* keys[3] = { L"gear_cross_right",
                        L"gear_cross_up", L"gear_cross_forward" };
                    const float fallback[3] = { 0.0f, -0.42f, 0.34f };
                    for (int k = 0; k < 3; ++k)
                        if (!tune_profile_default(L"controls", keys[k],
                                                  &kGearCross[k]))
                            kGearCross[k] = fallback[k];
                    log("controls: gear cross was out of reach -- reset by "
                        "the recentre");
                    gear_cross_save();
                }
            }
            gear_cross_frame_update();
            if (active != g_gear_active)
            {
                g_gear_active = active;
                log("controls: third-person gear cross %s", active
                    ? "on (up medipack, right binoculars, down weapon "
                      "switch, left flashlight; middle handle moves it)"
                    : "off");
            }
            float nearest = 1.0e9f;
            for (int hand = 0; hand < 2; ++hand)
            {
                if (!grips[hand])
                    g_gear_grip_claim[hand] = false;
                const bool pressed = grips[hand] && !g_gear_grip_was[hand];
                g_gear_grip_was[hand] = grips[hand];
                float r = 0.0f, u = 0.0f, fw = 0.0f;
                g_gear_hand_valid[hand] = active &&
                    gear_hand_point(hand, &r, &u, &fw);
                g_gear_hand_point[hand][0] = r;
                g_gear_hand_point[hand][1] = u;
                g_gear_hand_point[hand][2] = fw;
                if (!g_gear_hand_valid[hand])
                {
                    g_gear_hover[hand] = -1;
                    g_gear_handle_hover[hand] = -1;
                    if (g_gear_drag_hand == hand)
                        g_gear_drag_hand = -1; // tracking lost: no save
                    continue;
                }
                // Dragging by the middle handle: the centre follows the
                // hand; releasing the grip saves it.
                if (g_gear_drag_hand == hand)
                {
                    g_gear_hover[hand] = -1;
                    if (grips[hand])
                    {
                        const float body[3] = { r + g_gear_drag_offset[0],
                                                u + g_gear_drag_offset[1],
                                                fw + g_gear_drag_offset[2] };
                        body_to_gear_cross(body, kGearCross);
                        gear_cross_clamp();
                    }
                    else
                    {
                        g_gear_drag_hand = -1;
                        gear_cross_save();
                    }
                    nearest = 0.0f;
                    continue;
                }
                // A hand at table-Lara (god mode): hers, not the cross's.
                if (blocked && blocked[hand])
                {
                    g_gear_hover[hand] = -1;
                    g_gear_handle_hover[hand] = -1;
                    continue;
                }
                float centre[3];
                gear_cross_to_body(kGearCross, centre);
                // The index fingertip counts as well as the palm (user
                // 2026-10-12): whichever is nearer.
                float tip[3];
                const bool have_tip = vr_hand_fingertip_body_position(
                    hand == 0, &tip[0], &tip[1], &tip[2]);
                const auto dist2 = [&](const float p[3]) {
                    const float dx = r - p[0], dy = u - p[1], dz = fw - p[2];
                    float d = dx * dx + dy * dy + dz * dz;
                    if (have_tip)
                    {
                        const float tx = tip[0] - p[0], ty = tip[1] - p[1],
                                    tz = tip[2] - p[2];
                        d = fminf(d, tx * tx + ty * ty + tz * tz);
                    }
                    return d;
                };
                const float to_centre = sqrtf(dist2(centre));
                nearest = to_centre < nearest ? to_centre : nearest;
                int hover = -1;
                float best = kGearRadius * kGearRadius;
                for (int item = 0; item < 4; ++item)
                {
                    float p[3];
                    gear_item_position(item, p);
                    const float d = dist2(p);
                    if (d <= best)
                    {
                        best = d;
                        hover = item;
                    }
                }
                const int handle = to_centre <= kGearHandleRadius &&
                    (hover < 0 || to_centre * to_centre < best) ? 1 : -1;
                if (handle > 0)
                    hover = -1;
                if ((hover >= 0 && hover != g_gear_hover[hand]) ||
                    (handle > 0 && g_gear_handle_hover[hand] < 0))
                    vr_input_handhold_haptic_fwd(hand == 0);
                g_gear_hover[hand] = hover;
                g_gear_handle_hover[hand] = handle;
                if (pressed && handle > 0 && g_gear_drag_hand < 0)
                {
                    g_gear_grip_claim[hand] = true;
                    g_gear_drag_hand = hand;
                    g_gear_drag_offset[0] = centre[0] - r;
                    g_gear_drag_offset[1] = centre[1] - u;
                    g_gear_drag_offset[2] = centre[2] - fw;
                    log("controls: [3P] %s hand took the gear cross handle",
                        hand == 0 ? "left" : "right");
                }
                else if (pressed && hover >= 0)
                {
                    g_gear_grip_claim[hand] = true;
                    g_gear_pulse_key = kGearKeys[hover];
                    g_gear_pulse_until = now + 120;
                    g_gear_flash_item = hover;
                    g_gear_flash_at = now;
                    log("controls: [3P] %s hand grabbed the %s from the gear "
                        "cross", hand == 0 ? "left" : "right",
                        kGearNames[hover]);
                }
            }
            g_gear_nearness = !active ? 0.0f
                : nearest >= kGearNearRange ? 0.0f
                : 1.0f - nearest / kGearNearRange;
            if (!active)
            {
                g_gear_pulse_until = 0;
                g_gear_pulse_key = 0;
                if (g_gear_drag_hand >= 0)
                {
                    g_gear_drag_hand = -1;
                    gear_cross_save();
                }
            }
        }
        bool     g_grapple_throw_armed = false;
        bool     g_grapple_throw_pulse = false;
        // The throw holds the grapple key 150 ms: a one-frame tap worked
        // holstered but was ignored with a pistol drawn (log 2026-10-04: no
        // hook on any armed throw; third person holds it with the grip).
        ULONGLONG g_grapple_key_until = 0;
        ULONGLONG g_grapple_key_from = 0;
        // Gear placement started from the pause menu: allowed without the
        // developer gear_tuning switch.
        bool      g_menu_tuning = false;
        ULONGLONG g_menu_request_at = 0;
        // Retail target, seen within the last moments (it flickers; log
        // 2026-10-04 had a target 120 ms after a "no target" throw).
        ULONGLONG g_grapple_target_seen_at = 0;
        // Guns put away for a no-target throw, drawn again unless the hook
        // latches onto something (user, 2026-10-04).
        bool      g_regrab_pending = false;
        bool      g_regrab_deployed = false;
        bool      g_regrab_drawn[2] = { false, false };
        int       g_regrab_kind = 0;
        int       g_regrab_hand = -1;
        ULONGLONG g_regrab_since = 0;
        float    g_grapple_start_forward = 0.0f;
        float    g_grapple_fast_speed = 0.0f;
        ULONGLONG g_grapple_fast_at = 0;
        int      g_grapple_pull_state_was = 0;
        bool     g_grapple_pull_trigger_was[2] = { false, false };
        bool     g_grapple_pull_armed[2] = { false, false };
        bool     g_grapple_pull_fired[2] = { false, false };
        float    g_grapple_pull_start_forward[2] = { 0.0f, 0.0f };
        unsigned g_item_miss_reports[2]{};
        VrControllerStyle g_controller_style = VrControllerTouch;
        bool     g_tuning_trigger_was[2] = { false, false };
        // The trigger that placed the last item is ignored until released.
        bool     g_tuning_trigger_hold[2] = { false, false };
        // Hand calibration: button edges, and whether it drew the pistols
        // (put away again when it ends).
        bool     g_cal_grip_was[2] = { false, false };
        bool     g_cal_pause_was = false;
        // A (jump) skips a calibration step; the aim hand's trigger sets
        // the pistol aim.
        bool     g_cal_skip_was = false;
        bool     g_cal_trigger_was[2] = { false, false };
        // Holster setup: the menu button cancels it (the right-stick
        // double-click that used to is now the PDA).
        bool     g_tuning_pause_was = false;
        // The menu button that cancelled a setup does not also pause the
        // game: held back until it is released.
        bool     g_pause_hold = false;
        // Controller type for the tuning profile: decided once a controller
        // reports its type (SteamVR Prop_ControllerType_String).
        bool      g_profile_decided = false;
        ULONGLONG g_profile_next_check = 0;
        // The A press that skipped the last calibration step is not a jump.
        bool     g_cal_jump_hold = false;
        bool     g_cal_drew_guns = false;

        using PFN_PlayerCombat = void(__cdecl*)();
        using PFN_CombatAllowed = bool(__cdecl*)();
        const uintptr_t kPlayerInvEnterIndicatorMode = 0x005AC310;
        const uintptr_t kPlayerInvEndCombatMode = 0x005AC4B0;
        const uintptr_t kPlayerCombatAllowed = 0x005A52D0;

        // [controls] weapon_draw = hold (first person, gestures off): the
        // guns are out only while the lock-on button is down or she fires.
        // The game's own hold mode (targeting mode 3) picks targets another
        // way and is a saved game option, so its timed mode (0) stays and is
        // ended early here, with the button and fire bits that mode 3 reads
        // (0x005B1AB7..0x005B1B3E). Any other mode is left alone.
        void hold_weapon_draw_update(bool wanted)
        {
            static bool refused = false;
            static bool ended = false;
            if (!wanted || refused)
                return;
            __try
            {
                unsigned char* player =
                    *reinterpret_cast<unsigned char**>(0x0111713C);
                const unsigned char* machine =
                    *reinterpret_cast<unsigned char* const*>(0x01117554);
                if (!player || !machine || player[0x3E6] != 0)
                    return;
                const unsigned flags =
                    *reinterpret_cast<const unsigned*>(player + 0x440);
                if (!(flags & 0x03000000u))
                {
                    ended = false;
                    return;
                }
                const unsigned char* state =
                    **reinterpret_cast<unsigned char* const* const*>(
                        machine + 4);
                const int kind = *reinterpret_cast<const int*>(state + 4);
                const int combat = *reinterpret_cast<const int*>(
                    *reinterpret_cast<unsigned char* const*>(state + 0x10) + 4);
                // Precision aim, and what mode 3 keeps them out for too.
                if (combat == 0x20 || kind == 0x18 || kind == 0x21 ||
                    (flags & 0x30000000u))
                    return;
                bool held = *reinterpret_cast<const float*>(player + 0x4D4) >
                            0.0f; // just fired
                if (*reinterpret_cast<const unsigned char*>(0x00F15AB4))
                {
                    const unsigned char* pad =
                        *reinterpret_cast<unsigned char* const*>(0x01101680);
                    const unsigned char* actions =
                        **reinterpret_cast<unsigned char* const* const*>(
                            pad + 0x18);
                    held = held || (actions[0x11B8] & 4) ||
                           (actions[0x1188] & 4);
                }
                if (held)
                {
                    // The five seconds start again, so a long hold keeps them.
                    *reinterpret_cast<float*>(player + 0x4CC) = 150.0f;
                    ended = false;
                    return;
                }
                if (ended)
                    return;
                ended = true;
                reinterpret_cast<PFN_PlayerCombat>(
                    kPlayerInvEndCombatMode)();
                static unsigned reports = 0;
                if (reports < 40)
                {
                    ++reports;
                    log("controls: guns put away, the button was let go "
                        "(Draw guns: hold)");
                }
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                refused = true;
                log("controls: Draw guns: hold could not read the game; the "
                    "guns go away by themselves instead");
            }
        }

        bool digital(int h);
        bool movie_active();

        // Weapon selection (playerInvProcess 0x005B1DA4..0x005B1DDA):
        // PlayerData+0x3E1 is the selected weapon slot, +0x3E5 the requested
        // one; when they differ and Lara can attack, retail swaps (with its
        // animation in combat). +0x3E8 + slot*8 is the slot's weapon
        // instance. playerInvSelectWeapon(slot) selects immediately.
        using PFN_SelectWeapon = void(__cdecl*)(char);
        const uintptr_t kPlayerInvSelectWeapon = 0x005A6F20;
        const uintptr_t kPlayerDataPointer = 0x0111713C;
        enum WeaponKind { WeaponNone = 0, WeaponPistols = 1, WeaponLong = 2 };

        int weapon_slot_kind(int slot)
        {
            __try
            {
                const unsigned char* pd = *reinterpret_cast<unsigned char**>(
                    kPlayerDataPointer);
                if (!pd || slot < 0 || slot > 10)
                    return WeaponNone;
                const unsigned char* inst =
                    *reinterpret_cast<unsigned char* const*>(
                        pd + 0x3E8 + slot * 8);
                if (!inst)
                    return WeaponNone;
                const unsigned char* object =
                    *reinterpret_cast<unsigned char* const*>(inst + 0x94);
                const char* name = object
                    ? *reinterpret_cast<const char* const*>(object + 0x48)
                    : nullptr;
                if (!name)
                    return WeaponNone;
                if (strncmp(name, "handgun", 7) == 0)
                    return WeaponPistols;
                const size_t n = strlen(name);
                return n > 9 && strcmp(name + n - 9, "_rbweapon") == 0
                    ? WeaponLong : WeaponNone;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return WeaponNone;
            }
        }

        int selected_weapon_slot()
        {
            __try
            {
                const unsigned char* pd = *reinterpret_cast<unsigned char**>(
                    kPlayerDataPointer);
                return pd ? static_cast<signed char>(pd[0x3E1]) : -1;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return -1;
            }
        }

        int find_weapon_slot(int kind)
        {
            const int current = selected_weapon_slot();
            if (weapon_slot_kind(current) == kind)
                return current;
            for (int slot = 0; slot <= 10; ++slot)
                if (weapon_slot_kind(slot) == kind)
                    return slot;
            return -1;
        }

        void log_weapon_slots()
        {
            static unsigned reports = 0;
            if (reports++ >= 4)
                return;
            char text[160] = {};
            int used = 0;
            for (int slot = 0; slot <= 10; ++slot)
            {
                const int kind = weapon_slot_kind(slot);
                if (kind != WeaponNone)
                    used += sprintf_s(text + used, sizeof(text) - used,
                                      " %d=%s", slot,
                                      kind == WeaponPistols ? "pistols"
                                                            : "long gun");
            }
            log("controls: weapon slots%s; selected %d", used ? text : " none",
                selected_weapon_slot());
        }

        // Make `kind` the selected weapon. Out of combat it is selected at
        // once (so the following draw brings it out); in combat the request
        // slot lets retail play its own swap. False if Lara has none.
        bool select_weapon_kind(int kind, bool in_combat)
        {
            log_weapon_slots();
            const int slot = find_weapon_slot(kind);
            if (slot < 0)
                return false;
            if (selected_weapon_slot() == slot)
                return true;
            __try
            {
                unsigned char* pd = *reinterpret_cast<unsigned char**>(
                    kPlayerDataPointer);
                if (!pd)
                    return false;
                if (in_combat)
                    pd[0x3E5] = static_cast<unsigned char>(slot);
                else
                    reinterpret_cast<PFN_SelectWeapon>(
                        kPlayerInvSelectWeapon)(static_cast<char>(slot));
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
            log("controls: %s %s (slot %d)",
                in_combat ? "requested swap to" : "selected",
                kind == WeaponPistols ? "pistols" : "long gun", slot);
            return true;
        }

        // Over either shoulder: the hand behind the head's plane and no
        // lower than the chest, within reach of the body's centreline
        // (metres, HMD-yaw body frame as vr_controller_body_position).
        // Lower edge raised from -0.35 m (user 2026-10-12: reaching for the
        // medipack or the chest light drew the long gun).
        // Again from -0.20 m (user 2026-12-26: it reached down into the
        // chest); the logged long gun draws go down to about -0.15 m.
        bool in_shoulder_zone(float right, float up, float forward)
        {
            return forward <= 0.0f && up >= -0.155f && up <= 0.25f &&
                   fabsf(right) <= 0.45f;
        }

        // Something the player put on the chest is under this hand: the
        // light (left hand), or a pistol holster moved up there (its inner
        // part; the zone itself is large). It wins over the shoulder.
        bool chest_gear_claims(bool left, float right, float up,
                               float forward, const VrHolsterZone& zone)
        {
            if (left && left_hand_at_chest())
                return true;
            VrHolsterZone inner = zone;
            inner.radius_x *= 0.7f;
            inner.radius_y *= 0.7f;
            inner.radius_z *= 0.7f;
            return vr_gesture_in_holster_zone(left, right, up, forward,
                                              &inner);
        }

        void reset_holster_gesture()
        {
            const bool pistols_were_drawn =
                g_holster_drawn[0] || g_holster_drawn[1];
            camera_first_person_gear_release(0);
            camera_first_person_gear_release(1);
            g_binocular_hand = -1;
            g_binocular_view = false;
            g_binocular_key_pulse = false;
            g_grapple_hand = -1;
            g_grapple_throw_armed = false;
            g_grapple_throw_pulse = false;
            g_grenade_hand = -1;
            g_medipack_hand = -1;
            g_grenade_throw_pulse = false;
            g_medipack_pulse = false;
            g_grapple_fast_at = 0;
            g_grapple_pull_state_was = 0;
            for (int hand = 0; hand < 2; ++hand)
            {
                g_grapple_pull_trigger_was[hand] = digital(
                    g_game[hand == 0 ? GameInteract : GameFire].handle);
                g_grapple_pull_armed[hand] = false;
                g_grapple_pull_fired[hand] = false;
            }
            for (int hand = 0; hand < 2; ++hand)
            {
                g_holster_drawn[hand] = false;
                g_holster_inside[hand] = false;
                g_holster_grip_consumed[hand] = false;
            }
            g_pistol_draw_hand = -1;
            g_pistol_drawn_at = 0;
            // Traversal, UI entry, or focus loss can end the gesture before
            // a hip return. Keep the game's combat mode in step with the
            // mod's gun pose while first-person gameplay is still active.
            if (pistols_were_drawn && camera_first_person_active() &&
                !movie_active())
            {
                reinterpret_cast<PFN_PlayerCombat>(
                    kPlayerInvEndCombatMode)();
                log("controls: ended pistol combat when immersive input "
                    "context changed");
            }
        }

        // suspended: a menu is open. Pausing used to reset the gesture,
        // which cleared the VR draw state and called EndCombatMode while
        // the game was paused; if retail did not act on it, Lara came back
        // with pistols out that the mod thought were holstered (open hands,
        // retail-placed guns). Now a pause leaves everything as it was.
        bool binocular_view_now()
        {
            return g_binocular_view || hud_binocular_view_active();
        }

        // Binoculars back on the belt, closing the view if it is open.
        void binoculars_put_back(const char* why)
        {
            if (g_binocular_view)
            {
                g_binocular_view = false;
                g_binocular_key_pulse = true;
            }
            if (g_binocular_hand >= 0)
            {
                g_binocular_hand = -1;
                camera_first_person_gear_release(0);
            }
            log("controls: binoculars put back on the belt (%s)", why);
        }

        void update_holster_gesture(bool active, bool suspended = false)
        {
            if (!active && suspended)
            {
                g_holster_grip_was[0] = digital(g_game[GameGrapple].handle);
                g_holster_grip_was[1] = digital(g_game[GameLockOn].handle);
                return;
            }
            if (!active)
            {
                reset_holster_gesture();
                g_holster_grip_was[0] = digital(g_game[GameGrapple].handle);
                g_holster_grip_was[1] = digital(g_game[GameLockOn].handle);
                return;
            }
            bool toggled_this_frame = false;
            const ULONGLONG now = GetTickCount64();
            // The guns come first (user 2026-10-12): reaching for a holster
            // with gear still in a hand puts the gear away -- binoculars and
            // grapple back on the belt, a pouch item back in its pouch --
            // and the draw goes ahead.
            const auto put_away_gear = [&](const char* why) {
                if (g_binocular_hand >= 0)
                {
                    if (g_binocular_view)
                    {
                        g_binocular_view = false;
                        g_binocular_key_pulse = true;
                    }
                    g_binocular_hand = -1;
                    camera_first_person_gear_release(0);
                    log("controls: binoculars put back on the belt (%s)", why);
                }
                if (g_grapple_hand >= 0)
                {
                    g_grapple_hand = -1;
                    g_grapple_throw_armed = false;
                    camera_first_person_gear_release(1);
                    log("controls: grapple put back on the belt (%s)", why);
                }
                if (g_grenade_hand >= 0)
                {
                    g_grenade_hand = -1;
                    log("controls: %s put back (%s)",
                        g_throwable_item == 2 ? "flare" : "grenade", why);
                }
                if (g_medipack_hand >= 0)
                {
                    g_medipack_hand = -1;
                    log("controls: medipack put back (%s)", why);
                }
            };
            for (int hand = 0; hand < 2; ++hand)
            {
                const VrHolsterZone& zone = tune_holster_zone();
                const bool left = hand == 0;
                const bool grip = digital(g_game[left ? GameGrapple :
                    GameLockOn].handle);
                const bool grip_pressed = grip && !g_holster_grip_was[hand];
                const bool grip_released = !grip && g_holster_grip_was[hand];
                g_holster_grip_was[hand] = grip;
                if (!grip)
                    g_holster_grip_consumed[hand] = false;
                // The free hand at the long gun's fore-end: its grip holds
                // the gun, not the holster, belt items or grapple.
                if (camera_two_hand_grip_claims(left) ||
                    camera_bike_grip_claims(left) ||
                    camera_lever_grip_claims(left))
                {
                    if (grip)
                        g_holster_grip_consumed[hand] = true;
                    continue;
                }
                float right = 0.0f, up = 0.0f, forward = 0.0f;
                if (!vr_controller_body_position(
                        left, &right, &up, &forward))
                {
                    g_holster_inside[hand] = false;
                    if (hand == g_grapple_hand && grip_released)
                    {
                        g_grapple_throw_armed = false;
                        log("controls: grapple retained; controller tracking "
                            "unavailable at release");
                    }
                    continue;
                }

                // Gear in this hand and a grip at a holster or the
                // shoulder: put the gear away and let the draw below run.
                // (A held pouch item keeps its grip down, so for those the
                // hand arriving in the zone counts.)
                {
                    const bool holding = hand == g_binocular_hand ||
                        hand == g_grapple_hand || hand == g_grenade_hand ||
                        hand == g_medipack_hand;
                    const bool pouch = hand == g_grenade_hand ||
                                       hand == g_medipack_hand;
                    // Pouch items: the hips only (the shoulder zone is
                    // close to the mouth, where a medipack is used).
                    // A held pouch item no longer swaps itself for a gun
                    // when the hand passes a holster (user 2026-12-10, from
                    // the Anniversary port: one object at a time); its grip
                    // stays down, so no new press can happen until it is
                    // put back, thrown or used.
                    if (holding && grip_pressed && !pouch &&
                        ((!pouch && in_shoulder_zone(right, up, forward) &&
                          !chest_gear_claims(left, right, up, forward,
                                             zone)) ||
                         vr_gesture_in_holster_zone(left, right, up, forward,
                                                    &zone)))
                    {
                        put_away_gear("reaching for a gun");
                        if (pouch)
                        {
                            // The grip is still down: treat it as a fresh
                            // press at the holster.
                            g_holster_grip_was[hand] = false;
                            g_holster_inside[hand] = false;
                            continue;
                        }
                    }
                }
                // Chest pouches: an item in hand first, then a new pickup.
                if (hand == g_grenade_hand)
                {
                    g_holster_grip_consumed[hand] = true;
                    float speed = 0.0f;
                    if (grip && vr_controller_body_forward_speed(left, &speed) &&
                        speed >= 1.15f)
                    {
                        g_grenade_fast_speed = speed;
                        g_grenade_fast_at = now;
                    }
                    if (grip_released)
                    {
                        const float recent = g_grenade_fast_at &&
                            now - g_grenade_fast_at <= 180
                            ? g_grenade_fast_speed : 0.0f;
                        const float travel =
                            forward - g_grenade_start_forward;
                        g_grenade_throw_pulse = vr_gesture_grapple_throw(
                            travel, forward, recent);
                        g_grenade_hand = -1;
                        if (g_grenade_throw_pulse)
                            vr_input_weapon_haptic(left, 0.6f);
                        log("controls: %s %s (forward %.2f m, "
                            "travel %.2f m, recent speed %.2f m/s)",
                            g_throwable_item == 2 ? "flare" : "grenade",
                            g_grenade_throw_pulse ? "thrown"
                                                  : "put back",
                            forward, travel, recent);
                    }
                    continue;
                }
                if (hand == g_medipack_hand)
                {
                    g_holster_grip_consumed[hand] = true;
                    if (grip_released)
                    {
                        const bool at_mouth = near_point(kMouth, right, up,
                            forward, kMouthRadius);
                        g_medipack_hand = -1;
                        g_medipack_pulse = at_mouth;
                        if (at_mouth)
                            vr_input_weapon_haptic(left, 0.4f);
                        log("controls: medipack %s (hand at right %+.2f, up "
                            "%+.2f, forward %+.2f m)", at_mouth
                            ? "used at the mouth" : "put back", right, up,
                            forward);
                    }
                    continue;
                }
                if (grip_pressed && hand != g_binocular_hand &&
                    hand != g_grapple_hand)
                {
                    float grenade_pouch[3], medipack_pouch[3];
                    pouch_point(0, grenade_pouch);
                    pouch_point(1, medipack_pouch);
                    // The throwable pouch: a grenade or a flare, whichever
                    // this level gives Lara; one held at a time.
                    if (g_grenade_hand < 0 &&
                        near_point(grenade_pouch, right, up, forward,
                                   kPouchRadius))
                    {
                        const int throwable = camera_throwable_item();
                        g_grenade_hand = hand;
                        g_throwable_item = throwable;
                        g_grenade_start_forward = forward;
                        g_grenade_fast_at = 0;
                        g_grenade_fast_speed = 0.0f;
                        g_holster_grip_consumed[hand] = true;
                        vr_input_handhold_haptic(left);
                        log("controls: %s hand took a %s from its pouch",
                            left ? "left" : "right",
                            throwable == 2 ? "flare" : "grenade");
                        continue;
                    }
                    if (g_medipack_hand < 0 &&
                        near_point(medipack_pouch, right, up, forward,
                                   kPouchRadius))
                    {
                        g_medipack_hand = hand;
                        g_holster_grip_consumed[hand] = true;
                        vr_input_handhold_haptic(left);
                        log("controls: %s hand took a medipack from the "
                            "chest pouch", left ? "left" : "right");
                        continue;
                    }
                    if (up > -0.40f && up < -0.05f && forward > -0.05f &&
                        fabsf(right) < 0.30f)
                    {
                        static unsigned near_reports = 0;
                        if (near_reports++ < 8)
                            log("controls: %s grip at the chest outside the "
                                "pouches (right %+.2f, up %+.2f, forward "
                                "%+.2f m)", left ? "left" : "right", right,
                                up, forward);
                    }
                }

                if (hand == g_binocular_hand)
                {
                    const bool at_face = vr_gesture_binoculars_at_face(
                        right, up, forward);
                    float belt_distance = 0.0f;
                    const bool at_belt = grip_pressed &&
                        camera_first_person_gear_belt_distance(
                            0, left, &belt_distance) &&
                        belt_distance <= 0.14f;
                    // Held, not a toggle (user 2026-10-12): let go before
                    // they reach the face and they go back on the belt. In
                    // the view the hands are free; any grip press leaves
                    // it (binocular_grip_cancel).
                    if (grip_released && !g_binocular_view)
                    {
                        binoculars_put_back("grip released");
                        g_holster_grip_consumed[hand] = true;
                        continue;
                    }
                    if (at_belt ||
                        (grip_pressed && at_face && g_binocular_view))
                    {
                        const bool was_viewing = g_binocular_view;
                        if (was_viewing)
                        {
                            g_binocular_view = false;
                            g_binocular_key_pulse = true;
                        }
                        g_binocular_hand = -1;
                        camera_first_person_gear_release(0);
                        g_holster_grip_consumed[hand] = true;
                        log("controls: %s grip %s returned binoculars "
                            "to belt%s", left ? "left" : "right",
                            at_belt ? "at belt" : "at face",
                            was_viewing ? " and closed view" : "");
                    }
                    else
                    {
                        if (at_face && !g_binocular_view)
                        {
                            g_binocular_view = true;
                            g_binocular_key_pulse = true;
                            log("controls: binoculars reached face; opened view");
                        }
                        if (grip)
                            g_holster_grip_consumed[hand] = true;
                    }
                    continue;
                }

                if (hand == g_grapple_hand)
                {
                    float belt_distance = 0.0f;
                    if (grip_pressed &&
                        camera_first_person_gear_belt_distance(
                            1, left, &belt_distance) &&
                        belt_distance <= 0.14f)
                    {
                        g_grapple_hand = -1;
                        g_grapple_throw_armed = false;
                        camera_first_person_gear_release(1);
                        g_holster_grip_consumed[hand] = true;
                        log("controls: %s grip at belt returned grapple "
                            "without throwing", left ? "left" : "right");
                        continue;
                    }
                    if (grip_pressed && !g_grapple_throw_armed)
                    {
                        g_grapple_throw_armed = true;
                        g_grapple_start_forward = forward;
                        g_grapple_fast_at = 0;
                        g_grapple_fast_speed = 0.0f;
                    }
                    float speed = 0.0f;
                    if (grip && g_grapple_throw_armed &&
                        vr_controller_body_forward_speed(left, &speed) &&
                        speed >= 1.15f)
                    {
                        g_grapple_fast_speed = speed;
                        g_grapple_fast_at = now;
                    }
                    if (grip_released && g_grapple_throw_armed)
                    {
                        const float recent_speed = g_grapple_fast_at &&
                            now - g_grapple_fast_at <= 180
                            ? g_grapple_fast_speed : 0.0f;
                        const float travel =
                            forward - g_grapple_start_forward;
                        g_grapple_throw_pulse = vr_gesture_grapple_throw(
                            travel, forward, recent_speed);
                        g_grapple_throw_armed = false;
                        // Thrown, or -- held, not a toggle (user
                        // 2026-10-12) -- back on the belt.
                        g_grapple_hand = -1;
                        camera_first_person_gear_release(1);
                        log("controls: grapple %s on release "
                            "(forward %.2f m, travel %.2f m, "
                            "recent speed %.2f m/s)",
                            g_grapple_throw_pulse ? "thrown"
                                                  : "put back on the belt",
                            forward, travel, recent_speed);
                    }
                    else if (grip)
                        g_holster_grip_consumed[hand] = true;
                    continue;
                }

                // Belt items. The binoculars need both hands free; the
                // grapple can be taken by any hand but the one holding the
                // long gun -- with one pistol out, the long gun, or a pistol
                // in that very hand (user, 2026-10-04: in combat the grapple
                // could not be reached at all).
                const bool any_gun = g_holster_drawn[0] || g_holster_drawn[1];
                const bool long_gun_hand = any_gun &&
                    weapon_slot_kind(selected_weapon_slot()) == WeaponLong &&
                    hand == (config().left_handed ? 0 : 1);
                if (grip_pressed && !long_gun_hand)
                {
                    int item = -1;
                    float nearest_distance = 1.0f;
                    for (int candidate = 0; candidate < 2; ++candidate)
                    {
                        if ((candidate == 0 &&
                             (g_binocular_hand >= 0 || any_gun)) ||
                            (candidate == 1 && g_grapple_hand >= 0))
                            continue;
                        float distance = 0.0f;
                        if (camera_first_person_gear_belt_distance(
                                candidate, left, &distance) &&
                            distance < nearest_distance)
                        {
                            item = candidate;
                            nearest_distance = distance;
                        }
                    }
                    float distance = nearest_distance;
                    if (item >= 0 && camera_first_person_gear_grab(
                            item, left, 0.14f, &distance))
                    {
                        g_holster_grip_consumed[hand] = true;
                        if (item == 0)
                        {
                            g_binocular_hand = hand;
                            log("controls: %s grip picked up binoculars "
                                "(%.2f m from visible item)",
                                left ? "left" : "right", distance);
                        }
                        else
                        {
                            g_grapple_hand = hand;
                            g_grapple_throw_armed = true;
                            g_grapple_start_forward = forward;
                            g_grapple_fast_at = 0;
                            g_grapple_fast_speed = 0.0f;
                            log("controls: %s grip picked up grapple "
                                "(%.2f m from visible item)",
                                left ? "left" : "right", distance);
                        }
                        continue;
                    }
                    if (item >= 0 && distance < 0.45f &&
                        g_item_miss_reports[item]++ < 12)
                        log("controls: %s grip %.2f m from %s; "
                            "pickup needs 0.14 m",
                            left ? "left" : "right", distance,
                            item == 0 ? "binoculars" : "grapple");
                }
                // Shoulder: the long gun. Draw it (selecting it first), swap
                // to it from the pistols, or put it away if already out.
                if (grip_pressed && !toggled_this_frame &&
                    in_shoulder_zone(right, up, forward) &&
                    !chest_gear_claims(left, right, up, forward, zone))
                {
                    g_holster_grip_consumed[hand] = true;
                    toggled_this_frame = true;
                    put_away_gear("drawing the long gun");
                    const bool drawn = g_holster_drawn[0] ||
                                       g_holster_drawn[1];
                    log("controls: %s shoulder reach (right %+.2f, up %+.2f, "
                        "forward %+.2f metres)", left ? "left" : "right",
                        right, up, forward);
                    if (find_weapon_slot(WeaponLong) < 0)
                    {
                        log_weapon_slots();
                        log("controls: shoulder grip -- Lara has no long gun");
                        continue;
                    }
                    const bool long_out = weapon_slot_kind(
                        selected_weapon_slot()) == WeaponLong;
                    if (drawn && long_out)
                    {
                        g_holster_drawn[0] = g_holster_drawn[1] = false;
                        g_pistol_draw_hand = -1;
                        g_pistol_drawn_at = 0;
                        log("controls: %s shoulder grip put the long gun away",
                            left ? "left" : "right");
                        reinterpret_cast<PFN_PlayerCombat>(
                            kPlayerInvEndCombatMode)();
                    }
                    else if (drawn)
                    {
                        select_weapon_kind(WeaponLong, true);
                        g_holster_drawn[0] = g_holster_drawn[1] = true;
                    }
                    else
                    {
                        bool allowed = false;
                        __try
                        {
                            allowed = reinterpret_cast<PFN_CombatAllowed>(
                                kPlayerCombatAllowed)();
                        }
                        __except(EXCEPTION_EXECUTE_HANDLER)
                        {
                            allowed = false;
                        }
                        if (!allowed)
                        {
                            log("controls: %s shoulder grip; combat denied",
                                left ? "left" : "right");
                            continue;
                        }
                        select_weapon_kind(WeaponLong, false);
                        g_holster_drawn[0] = g_holster_drawn[1] = true;
                        g_pistol_draw_hand = hand;
                        g_pistol_drawn_at = now;
                        reinterpret_cast<PFN_PlayerCombat>(
                            kPlayerInvEnterIndicatorMode)();
                        log("controls: %s shoulder grip drew the long gun",
                            left ? "left" : "right");
                    }
                    continue;
                }
                // Near-misses, to tune the shoulder zone from the log.
                if (grip_pressed && up >= -0.30f && forward < 0.12f &&
                    fabsf(right) <= 0.5f)
                {
                    static unsigned near_reports = 0;
                    if (near_reports++ < 8)
                        log("controls: %s grip near the shoulder but outside "
                            "it (right %+.2f, up %+.2f, forward %+.2f)",
                            left ? "left" : "right", right, up, forward);
                }

                const bool inside = vr_gesture_in_holster_zone(
                    left, right, up, forward, &zone);
                const bool entered = inside && !g_holster_inside[hand];
                g_holster_inside[hand] = inside;
                if (entered &&
                    g_holster_reports[hand]++ < 8)
                    log("controls: %s hip reach (right %+.2f, up %+.2f, "
                        "forward %+.2f metres)",
                        left ? "left" : "right", right, up, forward);
                if (!inside || !grip_pressed)
                    continue;
                // A left grip in the chest-light ball as well: the light
                // wins (user 2026-12-12: a high left holster took a left
                // chest grab and drew the guns).
                if (left && left_hand_at_chest())
                {
                    log("controls: left grip in the hip and chest-light zones; "
                        "left to the light");
                    continue;
                }
                // Nothing to draw (levels without pistols): leave the grip
                // unclaimed instead of entering combat with no gun, which
                // showed the crosshair (user 2026-12-12).
                if (!g_holster_drawn[0] && !g_holster_drawn[1] &&
                    find_weapon_slot(WeaponPistols) < 0 &&
                    find_weapon_slot(WeaponLong) < 0)
                {
                    static unsigned no_gun_reports = 0;
                    if (no_gun_reports++ < 8)
                        log("controls: %s hip grip -- Lara has no pistols "
                            "here; nothing drawn", left ? "left" : "right");
                    continue;
                }
                g_holster_grip_consumed[hand] = true;
                if (toggled_this_frame)
                    continue;
                toggled_this_frame = true;
                put_away_gear("drawing a pistol");
                // Hip with the long gun out: swap to the pistols instead of
                // putting everything away.
                if ((g_holster_drawn[0] || g_holster_drawn[1]) &&
                    weapon_slot_kind(selected_weapon_slot()) == WeaponLong &&
                    find_weapon_slot(WeaponPistols) >= 0)
                {
                    select_weapon_kind(WeaponPistols, true);
                    if (config().single_pistols)
                    {
                        // Only this hip's pistol comes out.
                        g_holster_drawn[0] = hand == 0;
                        g_holster_drawn[1] = hand == 1;
                    }
                    log("controls: %s hip grip swapped the long gun for the "
                        "pistol%s", left ? "left" : "right",
                        config().single_pistols ? "" : "s");
                    continue;
                }
                // Single-pistol mode: this hip holds this hand's pistol only.
                if (config().single_pistols &&
                    (g_holster_drawn[0] || g_holster_drawn[1]))
                {
                    const int other = 1 - hand;
                    if (g_holster_drawn[hand])
                    {
                        g_holster_drawn[hand] = false;
                        if (!g_holster_drawn[other])
                        {
                            g_pistol_draw_hand = -1;
                            g_pistol_drawn_at = 0;
                            reinterpret_cast<PFN_PlayerCombat>(
                                kPlayerInvEndCombatMode)();
                        }
                        log("controls: %s hip grip holstered the %s pistol%s",
                            left ? "left" : "right", left ? "left" : "right",
                            g_holster_drawn[other] ? "" : "; combat ended");
                    }
                    else
                    {
                        g_holster_drawn[hand] = true;
                        log("controls: %s hip grip drew the %s pistol "
                            "(akimbo)", left ? "left" : "right",
                            left ? "left" : "right");
                    }
                    continue;
                }
                if (g_holster_drawn[0] || g_holster_drawn[1])
                {
                    if (hand != g_pistol_draw_hand &&
                        now - g_pistol_drawn_at < 1000)
                    {
                        log("controls: %s hip grip ignored during "
                            "other-hand draw cooldown",
                            left ? "left" : "right");
                        continue;
                    }
                    g_holster_drawn[0] = g_holster_drawn[1] = false;
                    g_pistol_draw_hand = -1;
                    g_pistol_drawn_at = 0;
                    log("controls: %s grip holstered both pistols",
                        left ? "left" : "right");
                    reinterpret_cast<PFN_PlayerCombat>(
                        kPlayerInvEndCombatMode)();
                }
                else
                {
                    bool allowed = false;
                    __try
                    {
                        allowed = reinterpret_cast<PFN_CombatAllowed>(
                            kPlayerCombatAllowed)();
                    }
                    __except(EXCEPTION_EXECUTE_HANDLER)
                    {
                        allowed = false;
                    }
                    if (!allowed)
                    {
                        log("controls: %s grip in holster zone; combat denied",
                            left ? "left" : "right");
                        continue;
                    }
                    // The hip holds the pistols: select them first so a
                    // selected long gun does not come out here.
                    select_weapon_kind(WeaponPistols, false);
                    if (config().single_pistols)
                    {
                        g_holster_drawn[0] = hand == 0;
                        g_holster_drawn[1] = hand == 1;
                    }
                    else
                        g_holster_drawn[0] = g_holster_drawn[1] = true;
                    g_pistol_draw_hand = hand;
                    g_pistol_drawn_at = now;
                    reinterpret_cast<PFN_PlayerCombat>(
                        kPlayerInvEnterIndicatorMode)();
                    log("controls: %s grip drew %s; "
                        "combat remains until grip-holstered",
                        left ? "left" : "right",
                        config().single_pistols
                            ? (left ? "the left pistol" : "the right pistol")
                            : "both pistols");
                }
            }
        }

        int update_grapple_pull(bool active, bool left_trigger,
                                bool right_trigger, bool* pulse)
        {
            const int state = active &&
                !g_holster_drawn[0] && !g_holster_drawn[1]
                ? camera_first_person_grapple_state() : 0;
            if (state != g_grapple_pull_state_was)
            {
                g_grapple_pull_state_was = state;
                log("controls: grapple hook %s",
                    state == 2 ? "attached; hold either trigger and pull back"
                    : state == 1 ? "deployed; hold either trigger and pull back"
                                 : "stowed or released");
            }
            const bool triggers[2] = { left_trigger, right_trigger };
            for (int hand = 0; hand < 2; ++hand)
            {
                const bool down = triggers[hand] &&
                    !g_tuning_trigger_hold[hand];
                const bool pressed = down &&
                    !g_grapple_pull_trigger_was[hand];
                g_grapple_pull_trigger_was[hand] = down;
                // The target query can lag the live hook handle. A yank is
                // still gesture-gated while deployed; retail ignores E until
                // a target actually supports the pull action.
                if (state == 0 || !down)
                {
                    g_grapple_pull_armed[hand] = false;
                    if (!down)
                        g_grapple_pull_fired[hand] = false;
                    continue;
                }
                float right = 0.0f, up = 0.0f, forward = 0.0f;
                if (!vr_controller_body_position(hand == 0, &right, &up,
                                                 &forward))
                {
                    g_grapple_pull_armed[hand] = false;
                    continue;
                }
                if (pressed)
                {
                    g_grapple_pull_start_forward[hand] = forward;
                    g_grapple_pull_armed[hand] = true;
                }
                if (!g_grapple_pull_armed[hand] ||
                    g_grapple_pull_fired[hand])
                    continue;
                float speed = 0.0f;
                if (!vr_controller_body_forward_speed(hand == 0, &speed))
                    speed = 0.0f;
                const float travel =
                    g_grapple_pull_start_forward[hand] - forward;
                if (vr_gesture_grapple_pull(travel, -speed))
                {
                    *pulse = true;
                    g_grapple_pull_fired[hand] = true;
                    log("controls: %s trigger grapple yank sent E "
                        "(back %.2f m, speed %.2f m/s)",
                        hand == 0 ? "left" : "right", travel, -speed);
                }
            }
            return state;
        }

        bool movie_active()
        {
            // Retail MOVIE_StartPlay stores its Bink handle at 0x0100257C;
            // MOVIE_StopPlay clears it. The UI screen stack is -1 for parts
            // of startup playback, so it cannot classify this input context.
            __try
            {
                return *reinterpret_cast<void* const*>(0x0100257C) != nullptr;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool extended(WORD vk)
        {
            switch (vk)
            {
            case VK_HOME: case VK_END: case VK_DELETE: case VK_INSERT:
            case VK_PRIOR: case VK_NEXT:
            case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
                return true;
            default:
                return false;
            }
        }

        // The game's Input slot for each key the mod uses for an action
        // (retail defaults, SetDefaultMapping 0x004E2440: 0 E Action,
        // 1 Q Grapple (8 is Q too), 2 F, 3 Space Jump, 4 G, 5 H + mouse 1
        // Fire, 6 J, 7 K, 9 Z, 11 Tab, 12-15 Home End Delete Page Down,
        // 16-19 D A S W (arrows as second keys), 20 Left Shift, 21 Left
        // Ctrl). -1: not one of the game's actions (menus, F keys), sent
        // as that key on the current layout.
        int game_slot_for_vk(WORD vk)
        {
            switch (vk)
            {
            case 'E': return 0;
            case 'Q': return 1;
            case 'F': return 2;
            case VK_SPACE: return 3;
            case 'G': return 4;
            case 'H': return 5;
            case 'J': return 6;
            case 'K': return 7;
            case 'Z': return 9;
            case VK_TAB: return 11;
            case VK_HOME: return 12;
            case VK_END: return 13;
            case VK_DELETE: return 14;
            case VK_NEXT: return 15;
            case 'D': return 16;
            case 'A': return 17;
            case 'S': return 18;
            case 'W': return 19;
            case VK_LSHIFT: return 20;
            case VK_LCONTROL: return 21;
            default: return -1;
            }
        }

        const unsigned short kRetailSlotCode[22] = {
            0x92, 0x90, 0xA1, 0xB9, 0xA2, 0xA3, 0xA4, 0xA5, 0x90, 0xAC,
            0x81, 0x8F, 0x147, 0x14F, 0x153, 0x151, 0xA0, 0x9E, 0x9F, 0x91,
            0xAA, 0x9D };

        bool keyboard_code(unsigned code)
        {
            return code >= 0x81 && code <= 0x17F;
        }

        // The slot's first keyboard key from the game's live table:
        // InputRemapDevice [[0x01101680]+8], its entries at [+0x94] +
        // slot*16, the first word the main binding (as GetButtonName reads
        // it; 0x80 + the DirectInput scan code, 0x60/0x61 the mouse).
        unsigned live_slot_code(int slot)
        {
            __try
            {
                const unsigned char* holder =
                    *reinterpret_cast<unsigned char* const*>(0x01101680);
                if (!holder)
                    return 0;
                const unsigned char* device =
                    *reinterpret_cast<unsigned char* const*>(holder + 8);
                if (!device)
                    return 0;
                const unsigned char* table =
                    *reinterpret_cast<unsigned char* const*>(device + 0x94);
                if (!table)
                    return 0;
                return *reinterpret_cast<const unsigned short*>(
                    table + slot * 16);
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }

        // The slot's keyboard key from the saved bindings (HKCU ...\Tomb
        // Raider: Legend\Input\<slot>, "code[,code]"), for when the live
        // main binding is a mouse button. Read once.
        unsigned saved_slot_code(int slot)
        {
            static unsigned codes[22]{};
            static bool read = false;
            if (!read)
            {
                read = true;
                HKEY key = nullptr;
                if (RegOpenKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Crystal Dynamics\\Tomb Raider: Legend\\Input",
                        0, KEY_READ, &key) == ERROR_SUCCESS)
                {
                    for (int i = 0; i < 22; ++i)
                    {
                        wchar_t name[8]{}, text[64]{};
                        swprintf_s(name, L"%d", i);
                        DWORD type = 0, bytes = sizeof(text) - sizeof(wchar_t);
                        if (RegQueryValueExW(key, name, nullptr, &type,
                                reinterpret_cast<BYTE*>(text), &bytes) !=
                                ERROR_SUCCESS || type != REG_SZ)
                            continue;
                        for (const wchar_t* p = text; *p;)
                        {
                            const unsigned c = (unsigned)wcstoul(p, nullptr, 10);
                            if (keyboard_code(c))
                            {
                                codes[i] = c;
                                break;
                            }
                            p = wcschr(p, L',');
                            if (!p)
                                break;
                            ++p;
                        }
                    }
                    RegCloseKey(key);
                }
            }
            return slot >= 0 && slot < 22 ? codes[slot] : 0;
        }

        // The scan code (and extended flag) the game has bound to the
        // action this key stands for. False: not an action key.
        bool game_binding_scan(WORD vk, WORD* scan, bool* ext)
        {
            const int slot = game_slot_for_vk(vk);
            if (slot < 0)
                return false;
            unsigned code = live_slot_code(slot);
            const char* from = "the game";
            if (!keyboard_code(code))
            {
                code = saved_slot_code(slot);
                from = "the saved bindings";
            }
            if (!keyboard_code(code))
            {
                code = kRetailSlotCode[slot];
                from = "the retail defaults";
            }
            const unsigned dik = code - 0x80;
            *scan = (WORD)(dik & 0x7F);
            *ext = (dik & 0x80) != 0;
            // Each slot's key logged when first used or changed.
            static unsigned logged[22]{};
            if (logged[slot] != code)
            {
                logged[slot] = code;
                log("controls: game action %d is key 0x%02X%s (from %s)",
                    slot, *scan, *ext ? " extended" : "", from);
            }
            return true;
        }

        // The scan code each held key went down with, so it comes up with
        // the same one even if the binding changed meanwhile.
        WORD g_sent_scan[256]{};
        bool g_sent_ext[256]{};

        void send_key(WORD vk, bool down)
        {
            WORD scan = 0;
            bool ext = false;
            if (!down && vk < 256 && g_sent_scan[vk])
            {
                scan = g_sent_scan[vk];
                ext = g_sent_ext[vk];
            }
            else if (!game_binding_scan(vk, &scan, &ext))
            {
                scan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
                ext = extended(vk);
            }
            if (vk < 256)
            {
                g_sent_scan[vk] = down ? scan : 0;
                g_sent_ext[vk] = down && ext;
            }
            INPUT in{};
            in.type = INPUT_KEYBOARD;
            in.ki.wScan = scan;
            in.ki.dwFlags = KEYEVENTF_SCANCODE
                          | (ext ? KEYEVENTF_EXTENDEDKEY : 0)
                          | (down ? 0 : KEYEVENTF_KEYUP);
            SendInput(1, &in, sizeof(in));
        }

        void send_mouse(DWORD flags, LONG dx, LONG dy)
        {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dx = dx;
            in.mi.dy = dy;
            in.mi.dwFlags = flags;
            SendInput(1, &in, sizeof(in));
        }

        void note_output(const char* what)
        {
            if (g_first_output)
                return;
            g_first_output = true;
            log("controls: first input sent to the game (%s)", what);
        }

        // Bring what the mod is holding into line with what is wanted now.
        void apply(const bool want[256], bool want_mouse_left)
        {
            for (int vk = 1; vk < 256; ++vk)
            {
                if (want[vk] == g_held[vk])
                    continue;
                send_key((WORD)vk, want[vk]);
                g_held[vk] = want[vk];
                if (want[vk])
                    note_output("a key");
            }
            if (want_mouse_left != g_mouse_left)
            {
                if (want_mouse_left)
                    window_keep_cursor_inside();
                send_mouse(want_mouse_left ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP,
                           0, 0);
                g_mouse_left = want_mouse_left;
                if (want_mouse_left)
                    note_output("the left mouse button");
            }
        }

        // keep_gear: leave drawn guns and held gear alone (hand calibration
        // releases every key each frame but wants the pistols out; resetting
        // the holster gesture ended combat at once, user test 2026-10-06).
        void release_all(bool keep_gear = false)
        {
            static const bool none[256] = { false };
            apply(none, false);
            for (bool& d : g_stick_dir) d = false;
            for (bool& d : g_move_dir) d = false;
            g_first_person_jump_held = false;
            g_last_ledge_pull_dir = 0;
            g_last_ledge_pull_up = false;
            g_ledge_pull_left = false;
            g_ledge_pull_right = false;
            g_ledge_pull_up = false;
            g_ledge_pull_requested_at = 0;
            g_ledge_climb_followthrough = false;
            g_fast_shimmy = FastShimmyState{};
            g_vine_pull_up = false;
            g_vine_pull_down = false;
            g_vine_pull_left = false;
            g_vine_pull_right = false;
            g_last_vine_pull_dir = 0;
            g_last_vine_pull_side = 0;
            g_vine_look_side = 0;
            g_vine_stroke_dir = 0;
            for (bool& d : g_nav_dir)  d = false;
            g_mouse_rem[0] = g_mouse_rem[1] = 0.0f;
            g_light_grip_was = false;
            g_light_key_pulse = false;
            if (!keep_gear)
                reset_holster_gesture();
            camera_first_person_ledge_grip_input(
                true, digital(g_game[GameGrapple].handle), false);
            camera_first_person_ledge_grip_input(
                false, digital(g_game[GameLockOn].handle), false);
        }

        unsigned fast_traversal_flags()
        {
            __try
            {
                const unsigned char* sm =
                    *reinterpret_cast<unsigned char* const*>(0x01117554);
                return sm ? *reinterpret_cast<const unsigned*>(sm + 0x50) : 0;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }

        void fast_traversal_report(FastShimmyState& f, const char* where)
        {
            const unsigned flags = fast_traversal_flags() & 3u;
            if (flags != f.last_flags && f.flag_reports < 40)
            {
                ++f.flag_reports;
                log("controls: %s fast traversal: retail %s (flags 0x%X)",
                    where, (flags & 2u) ? "fast-traversing"
                         : (flags & 1u) ? "allowed, not yet fast"
                                        : "not allowed now", flags);
            }
            f.last_flags = flags;
        }

        // Vertical hand-over-hand: a stroke is a fresh grip that pulls the
        // body >= 8 cm up or down. Returns the vertical direction to send
        // (+1 up, -1 down, 0 none), carrying it across a hand swap.
        int climb_hand_over_hand(const HandholdPullSample hands[2],
                                 int direction)
        {
            const DWORD now = GetTickCount();
            FastShimmyState& f = g_fast_climb;
            bool holding = false;
            for (int hand = 0; hand < 2; ++hand)
            {
                const HandholdPullSample& sample = hands[hand];
                if (!sample.grip_serial)
                    continue;
                holding = true;
                if (sample.grip_serial == f.stroke_serial[hand] ||
                    fabsf(sample.up_metres) < 0.08f)
                    continue;
                f.stroke_serial[hand] = sample.grip_serial;
                const int stroke = sample.up_metres > 0.0f ? 1 : -1;
                if (f.last_hand == 1 - hand && f.last_direction == stroke &&
                    now - f.last_stroke_at <= 1600)
                    ++f.strokes;
                else
                    f.strokes = 1;
                f.last_hand = hand;
                f.last_direction = stroke;
                f.last_stroke_at = now;
            }
            if (f.holding && !holding)
                f.released_at = now;
            f.holding = holding;
            if (direction == 0 && f.last_direction != 0)
            {
                // Between strokes of alternating hands, or across one
                // release-and-regrab.
                if ((f.strokes >= 2 && now - f.last_stroke_at <= 1100) ||
                    (!holding && now - f.released_at <= 450 &&
                     now - f.last_stroke_at <= 1600))
                    direction = f.last_direction;
            }
            const bool active = f.strokes >= 2 &&
                now - f.last_stroke_at <= 1600 &&
                direction != 0 && direction == f.last_direction;
            if (active != f.active)
                log("controls: vertical hand-over-hand %s (%d alternating "
                    "strokes)", active ? "-> continuous climb" : "ended",
                    f.strokes);
            f.active = active;
            if (active)
                fast_traversal_report(f, "vertical");
            else
                f.last_flags = 0xFFFFFFFFu;
            return direction;
        }

        // Updates the stroke detector and returns the lateral direction to
        // send. Swapping hands briefly drops the averaged pull to zero (the
        // new hand starts at its anchor while the old one lets go), which
        // stopped the traverse on every swap; hold the previous direction
        // through that gap.
        int hand_over_hand(const HandholdPullSample hands[2],
                           int direction, bool bar)
        {
            const DWORD now = GetTickCount();
            FastShimmyState& f = g_fast_shimmy;
            for (int hand = 0; hand < 2; ++hand)
            {
                const HandholdPullSample& sample = hands[hand];
                if (!sample.grip_serial)
                    continue;
                if (sample.grip_serial != f.seen_serial[hand])
                {
                    f.seen_serial[hand] = sample.grip_serial;
                    f.regrip_at = now;
                }
                // 6 cm and 1.4 s (2026-10-05, were 8 cm and 1 s): the
                // user found fast shimmy hard to keep going.
                if (sample.grip_serial == f.stroke_serial[hand] ||
                    fabsf(sample.right_metres) < 0.06f)
                    continue;
                f.stroke_serial[hand] = sample.grip_serial;
                const int stroke = sample.right_metres > 0.0f ? 1 : -1;
                if (f.last_hand == 1 - hand && f.last_direction == stroke &&
                    now - f.last_stroke_at <= 1400)
                    ++f.strokes;
                else
                    f.strokes = 1;
                f.last_hand = hand;
                f.last_direction = stroke;
                f.last_stroke_at = now;
            }

            // One grip pulls one way. Once it has made a stroke, an opposite
            // reading from it means Lara's body overtook the world anchor
            // (fast traverse carries her further than the hand moved), not
            // a reversal: in the first test that flipped her to the other
            // direction and cancelled fast traverse after one stroke. A
            // real reversal starts with a fresh grip, which registers its
            // stroke (8 cm) before the 10 cm key latch.
            const bool overtaken = direction != 0 &&
                direction == -f.last_direction &&
                now - f.last_stroke_at <= 1500;
            if (overtaken)
                direction = 0;
            bool holding = false;
            for (int hand = 0; hand < 2; ++hand)
                holding = holding || hands[hand].grip_serial != 0;
            if (f.holding && !holding)
                f.released_at = now;
            f.holding = holding;
            if (direction == 0 && f.held_direction != 0 &&
                now - f.regrip_at <= 400)
                direction = f.held_direction;
            // While hands keep alternating, carry the direction between
            // strokes so the retail fast-traverse chain is not interrupted.
            // 2026-10-05: also with no hand held (released before the
            // other hand grabbed), 1 s (was 700 ms, holding only).
            if (direction == 0 && f.strokes >= 2 &&
                now - f.last_stroke_at <= 1000)
                direction = f.last_direction;
            // A single stroke: bridge the gap between letting go and the
            // next grab (log: the shimmy stopped at every hand swap).
            if (direction == 0 && !holding && f.last_direction != 0 &&
                now - f.released_at <= 450 &&
                now - f.last_stroke_at <= 1500)
                direction = f.last_direction;
            f.held_direction = direction;

            const bool active = f.strokes >= 2 &&
                now - f.last_stroke_at <= 1400 &&
                direction != 0 && direction == f.last_direction;
            if (active != f.active)
                log("controls: %s hand-over-hand %s (%d alternating "
                    "strokes)", bar ? "bar" : "ledge",
                    active ? "-> fast traverse" : "ended", f.strokes);
            f.active = active;

            // Proof from the game: FastTraversal's flags at PlayerSM+0x50;
            // bit 1 = allowed here, bit 2 = currently fast-traversing.
            // Logged on every change while active (the one-shot report
            // caught transitional frames: "not allowed" half the time).
            if (active)
                fast_traversal_report(f, bar ? "bar" : "ledge");
            else
                f.last_flags = 0xFFFFFFFFu;
            return direction;
        }

        bool left_hand_at_chest()
        {
            float right = 0.0f;
            float up = 0.0f;
            float forward = 0.0f;
            return vr_controller_body_position(true, &right, &up, &forward) &&
                   vr_gesture_in_chest_zone(right, up, forward,
                                            tune_light_zone_centre());
        }

        // Only ever type into the game. SendInput goes to whatever has focus,
        // and a controller left on a desk while you alt-tab should not be
        // pressing keys in your browser.
        bool game_has_focus()
        {
            HWND fg = GetForegroundWindow();
            if (!fg)
                return false;
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            return pid == GetCurrentProcessId();
        }

        // The engine's UI screen stack -- see the note at the top.
        int screen_index()
        {
            return *(volatile const int*)0x00F16E90;
        }

        // GetTopScreenID: movsx eax, word ptr [[0x01116158 + index*4]]. The
        // engine makes exactly this read whenever the index is non-negative,
        // so the pointer is valid when it does.
        // Pointing at the game's menus (user 2026-12-24). The game has a
        // menu cursor and a list of clickable areas that UIMouse::ProcessHit
        // (0x004F66F0) tests it against each frame; it is driven through
        // the same functions its window procedure calls for a real mouse.
        const uintptr_t kPcMouseSetPosition = 0x004055C0;   // (x, y) 0..1
        const uintptr_t kPcMouseHideCursor = 0x004056B0;
        const uintptr_t kPcMouseButtonDown = 0x00405800;    // (button)
        const uintptr_t kPcMouseButtonUp = 0x00405810;
        const uintptr_t kUiMouseRegionCount = 0x0111614C;
        int g_menu_pointer_hand = -1;       // 0 left, 1 right, -1 not chosen
        bool g_menu_pointer_down = false;
        bool g_menu_trigger_was[2] = { true, true };
        bool g_menu_pointer_paused = false; // the stick took over
        float g_menu_pointer_rest[3]{};     // where the ray rested meanwhile
        float g_menu_pointer_fade = 1.0f;
        ULONGLONG g_menu_pointer_at = 0;
        float g_menu_pointer_last[2] = { -1.0f, -1.0f };

        bool pc_mouse_available()
        {
            static int state = -1;
            if (state < 0)
            {
                static const unsigned char set_position[7] =
                    { 0x51, 0xD9, 0x05, 0x88, 0x20, 0xF1, 0x00 };
                static const unsigned char button[7] =
                    { 0x8B, 0x44, 0x24, 0x04, 0xC7, 0x04, 0x85 };
                __try
                {
                    state = memcmp((const void*)kPcMouseSetPosition,
                                   set_position, sizeof(set_position)) == 0 &&
                            memcmp((const void*)kPcMouseButtonDown, button,
                                   sizeof(button)) == 0 &&
                            memcmp((const void*)kPcMouseButtonUp, button,
                                   sizeof(button)) == 0;
                }
                __except(EXCEPTION_EXECUTE_HANDLER)
                {
                    state = 0;
                }
                log("menu: pointing at menus %s", state
                    ? "drives the game's own cursor"
                    : "is off -- the game's mouse code is not as expected");
            }
            return state == 1;
        }

        void menu_pointer_release()
        {
            if (!g_menu_pointer_down)
                return;
            g_menu_pointer_down = false;
            reinterpret_cast<void(__cdecl*)(int)>(kPcMouseButtonUp)(0);
        }

        // Once a frame in a menu. other_input: the stick or a button is
        // being used, which hides the cursor until the ray moves again.
        // True while the ray owns the triggers.
        bool menu_pointer_update(bool other_input)
        {
            const bool trigger[2] = {
                xr_input_trigger(0) > (g_menu_trigger_was[0] ? 0.4f : 0.6f),
                xr_input_trigger(1) > (g_menu_trigger_was[1] ? 0.4f : 0.6f) };
            const bool pressed[2] = { trigger[0] && !g_menu_trigger_was[0],
                                      trigger[1] && !g_menu_trigger_was[1] };
            g_menu_trigger_was[0] = trigger[0];
            g_menu_trigger_was[1] = trigger[1];
            if (vr_submit_imgui_pointing() || !pc_mouse_available())
            {
                menu_pointer_release();
                return false;
            }
            const ULONGLONG now = GetTickCount64();
            const float dt = g_menu_pointer_at && now - g_menu_pointer_at < 100
                ? (float)(now - g_menu_pointer_at) * 0.001f : 0.0f;
            g_menu_pointer_at = now;
            int hand = vr_input_menu_pointer_left() ? 0 : 1;
            MenuPointer ray{};
            // Pulling the other hand's trigger while it points at the menu
            // makes it the pointer; that pull clicks too.
            if (!g_menu_pointer_paused && !g_menu_pointer_down &&
                pressed[1 - hand] && vr_menu_pointer(hand == 1, &ray) &&
                ray.hit)
            {
                hand = 1 - hand;
                g_menu_pointer_hand = hand;
            }
            const bool tracked = vr_menu_pointer(hand == 0, &ray);
            // The stick or A takes over (user 2026-12-24: the laser should
            // fade out then). The ray comes back on a deliberate turn of
            // the hand, 4 degrees within about a second; slow drift while
            // holding the controller moves the rest direction along.
            if (tracked)
            {
                float d[3], length = 0.0f;
                for (int k = 0; k < 3; ++k)
                {
                    d[k] = ray.to[k] - ray.from[k];
                    length += d[k] * d[k];
                }
                length = sqrtf(length);
                float turned = 0.0f;
                for (int k = 0; k < 3; ++k)
                {
                    d[k] = length > 1e-6f ? d[k] / length : 0.0f;
                    turned += (d[k] - g_menu_pointer_rest[k]) *
                              (d[k] - g_menu_pointer_rest[k]);
                }
                if (other_input)
                {
                    if (!g_menu_pointer_paused)
                        reinterpret_cast<void(__cdecl*)()>(
                            kPcMouseHideCursor)();
                    g_menu_pointer_paused = true;
                    memcpy(g_menu_pointer_rest, d, sizeof(d));
                }
                else if (g_menu_pointer_paused)
                {
                    if (turned > 0.07f * 0.07f)
                    {
                        g_menu_pointer_paused = false;
                        g_menu_pointer_last[0] = -1.0f;
                    }
                    else
                        for (int k = 0; k < 3; ++k)
                            g_menu_pointer_rest[k] +=
                                (d[k] - g_menu_pointer_rest[k]) *
                                fminf(1.0f, dt);
                }
            }
            g_menu_pointer_fade = g_menu_pointer_paused
                ? fmaxf(0.0f, g_menu_pointer_fade - dt / 0.35f)
                : fminf(1.0f, g_menu_pointer_fade + dt / 0.12f);
            const bool have = tracked && ray.hit && !g_menu_pointer_paused;
            if (!trigger[hand] || !have)
                menu_pointer_release();
            if (!have)
                return false;
            const float du = ray.u - g_menu_pointer_last[0];
            const float dv = ray.v - g_menu_pointer_last[1];
            if (du * du + dv * dv > 0.0005f * 0.0005f)
            {
                g_menu_pointer_last[0] = ray.u;
                g_menu_pointer_last[1] = ray.v;
                reinterpret_cast<void(__cdecl*)(float, float)>(
                    kPcMouseSetPosition)(ray.u, ray.v);
            }
            // Not while a slider is dragged past its end onto a row.
            if (!g_menu_pointer_down)
                ui_menu_widen_rows(ray.u, ray.v);
            const int regions =
                *reinterpret_cast<volatile const int*>(kUiMouseRegionCount);
            if (pressed[hand] && regions > 0)
            {
                g_menu_pointer_down = true;
                reinterpret_cast<void(__cdecl*)(int)>(kPcMouseButtonDown)(0);
                static unsigned reports = 0;
                if (reports++ < 40)
                    log("menu: %s trigger clicked at %.3f, %.3f (screen %d, "
                        "%d clickable areas)", hand == 0 ? "left" : "right",
                        ray.u, ray.v, (int)g_last_screen, regions);
            }
            // A screen with nothing to click keeps the trigger as Enter.
            return regions > 0;
        }

        short top_screen_id(int index)
        {
            if (index < 0 || index > 63)
                return -1;
            const short* const* stack = (const short* const*)0x01116158;
            const short* entry = stack[index];
            return entry ? *entry : (short)-1;
        }

        // Pressed past `on`, released below `off`.
        bool latch(bool was, float v, float on, float off)
        {
            return was ? (v > off) : (v > on);
        }

        // A dead zone, then a square: fine control near the centre, fast at
        // the edge -- roughly the shape a mouse user gets from their wrist.
        float shape(float v)
        {
            const float dz = 0.12f;
            const float a = fabsf(v);
            if (a <= dz)
                return 0.0f;
            const float s = (a - dz) / (1.0f - dz);
            return (v < 0.0f ? -1.0f : 1.0f) * s * s;
        }

        bool digital(int h)
        {
            return h > 0 && h <= kLogicalCount && g_logical[h - 1];
        }

        // A real gamepad (XInput). The game reads the pad itself; the mod
        // reads it too, once a frame (gamepad_poll), for what only the mod
        // does: the first-person and board turn (user 2026-10-12, 12-08),
        // the view switch and the settings panel on the left stick click
        // (12-08), and the game's rumble when the pad is what you play with
        // (12-08). XInput is loaded at run time; nothing is linked.
        typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD, XINPUT_STATE*);
        typedef DWORD(WINAPI* PFN_XInputSetState)(DWORD, XINPUT_VIBRATION*);
        PFN_XInputGetState g_xi_get = nullptr;
        PFN_XInputSetState g_xi_set = nullptr;
        bool g_xi_tried = false;
        bool g_xi_have = false;
        DWORD g_pad_slot = 0;
        XINPUT_STATE g_xi_state{};
        // The pad in use: that one, or the PlayStation pad (gyro_pad).
        bool g_pad_have = false, g_pad_is_ps = false;
        XINPUT_STATE g_pad_state{};
        ULONGLONG g_pad_retry_at = 0;
        // When each input was last used, for the rumble.
        ULONGLONG g_pad_used_at = 0;
        ULONGLONG g_vr_used_at = 0;

        void xinput_poll()
        {
            if (!g_xi_tried)
            {
                g_xi_tried = true;
                const wchar_t* dlls[3] = { L"xinput1_4.dll", L"xinput1_3.dll",
                                           L"xinput9_1_0.dll" };
                for (const wchar_t* dll : dlls)
                {
                    HMODULE m = LoadLibraryW(dll);
                    if (m && (g_xi_get = reinterpret_cast<PFN_XInputGetState>(
                                  GetProcAddress(m, "XInputGetState"))))
                    {
                        g_xi_set = reinterpret_cast<PFN_XInputSetState>(
                            GetProcAddress(m, "XInputSetState"));
                        break;
                    }
                }
            }
            if (!g_xi_get)
                return;
            const ULONGLONG now = GetTickCount64();
            if (g_xi_have &&
                g_xi_get(g_pad_slot, &g_xi_state) != ERROR_SUCCESS)
            {
                g_xi_have = false;
                log("controls: gamepad %lu disconnected", g_pad_slot);
            }
            // Polling absent pads is slow: with none found, look again
            // only every 2 s.
            if (!g_xi_have && now >= g_pad_retry_at)
            {
                g_pad_retry_at = now + 2000;
                for (DWORD pad = 0; pad < 4 && !g_xi_have; ++pad)
                    if (g_xi_get(pad, &g_xi_state) == ERROR_SUCCESS)
                    {
                        g_xi_have = true;
                        g_pad_slot = pad;
                        log("controls: gamepad %lu found -- right stick turns "
                            "the first-person and board views, left stick "
                            "click switches view, held 1 s opens the "
                            "settings panel", pad);
                    }
            }
        }

        bool gamepad_in_use(const XINPUT_GAMEPAD& g)
        {
            const int dz = 8000;
            return g.wButtons || g.bLeftTrigger > 40 || g.bRightTrigger > 40 ||
                   abs(g.sThumbLX) > dz || abs(g.sThumbLY) > dz ||
                   abs(g.sThumbRX) > dz || abs(g.sThumbRY) > dz;
        }

        // The XInput pad, or the PlayStation pad read for its gyro: whichever
        // was used last.
        void gamepad_poll()
        {
            xinput_poll();
            const ULONGLONG now = GetTickCount64();
            PadReport ps;
            const bool have_ps = gyro_pad_state(&ps);
            XINPUT_GAMEPAD pad{};
            if (have_ps)
                pad = { ps.buttons, ps.lt, ps.rt, ps.lx, ps.ly, ps.rx, ps.ry };
            // The touchpad click counts as using it.
            if (have_ps && (gamepad_in_use(pad) || ps.touch_click))
            {
                g_pad_is_ps = true;
                g_pad_used_at = now;
            }
            else if (g_xi_have && gamepad_in_use(g_xi_state.Gamepad))
            {
                g_pad_is_ps = false;
                g_pad_used_at = now;
            }
            if (!have_ps)
                g_pad_is_ps = false;
            else if (!g_xi_have)
                g_pad_is_ps = true;
            g_pad_have = have_ps || g_xi_have;
            g_pad_state = XINPUT_STATE{};
            if (g_pad_is_ps)
                g_pad_state.Gamepad = pad;
            else if (g_xi_have)
                g_pad_state = g_xi_state;
        }

        // Playing on the gyro pad, Lara's hands and guns are the game's own
        // animation, not resting VR controllers, and the guns are drawn with
        // the pad's button: both hand settings are off until the VR
        // controllers are used again. Only for now -- nothing is saved.
        void gyro_pad_takes_over()
        {
            static bool taken = false, hands = false, gestures = false;
            const bool pad = vr_input_gyro_pad_in_use();
            Config& c = config_edit();
            if (pad)
            {
                if (!taken || c.hands_on_controllers || c.gesture_controls)
                {
                    if (!taken)
                        log("gyro: playing on the pad -- hands on controllers "
                            "and gesture controls off meanwhile");
                    // Switched on in the settings meanwhile: for later.
                    hands = (taken && hands) || c.hands_on_controllers;
                    gestures = (taken && gestures) || c.gesture_controls;
                    c.hands_on_controllers = c.gesture_controls = false;
                }
            }
            else if (taken)
            {
                c.hands_on_controllers = hands;
                c.gesture_controls = gestures;
                log("gyro: back to the VR controllers");
            }
            taken = pad;
        }

        // A pad stick axis, past XInput's usual dead zone (8689 / 32767),
        // -1..1.
        float gamepad_axis(SHORT raw)
        {
            const float v = raw / 32767.0f;
            return fabsf(v) < 0.265f ? 0.0f
                : (v - (v > 0.0f ? 0.265f : -0.265f)) / 0.735f;
        }

        // The pad's right stick, for the views whose turn the mod owns when
        // the VR look stick is idle; 0 when there is no pad.
        float gamepad_right_stick_x()
        {
            return g_pad_have ? gamepad_axis(g_pad_state.Gamepad.sThumbRX)
                              : 0.0f;
        }

        // The left stick click: 1 = a click (view switch), 2 = held 1 s
        // (settings panel, once per hold), 0 = nothing this frame. The game
        // gets the click too; it does nothing with it.
        int gamepad_left_click()
        {
            static ULONGLONG since = 0;
            static bool latched = false;
            const bool held = g_pad_have &&
                (g_pad_state.Gamepad.wButtons & XINPUT_GAMEPAD_LEFT_THUMB);
            const ULONGLONG now = GetTickCount64();
            if (held)
            {
                if (!since)
                    since = now;
                if (!latched && now - since >= 1000)
                {
                    latched = true;
                    return 2;
                }
                return 0;
            }
            const bool click = since && !latched && now - since < 1000;
            since = 0;
            latched = false;
            return click ? 1 : 0;
        }

        // The pad, merged into the settings panel's controls while it is
        // open: its buttons as they are (the panel reads XInput bits), its
        // sticks where the VR ones rest. Not the left stick click, which
        // holds the panel open and shut.
        void gamepad_into_overlay(OverlayPad* pad)
        {
            if (!g_pad_have || !pad)
                return;
            const XINPUT_GAMEPAD& g = g_pad_state.Gamepad;
            pad->buttons |= g.wButtons & ~XINPUT_GAMEPAD_LEFT_THUMB;
            const auto merge = [](float* vr, SHORT raw)
            {
                if (fabsf(*vr) < 0.2f)
                    *vr = gamepad_axis(raw);
            };
            merge(&pad->lx, g.sThumbLX);
            merge(&pad->ly, g.sThumbLY);
            merge(&pad->rx, g.sThumbRX);
            merge(&pad->ry, g.sThumbRY);
        }

        void analog(int h, float* x, float* y)
        {
            *x = *y = 0.0f;
            if (h == kMoveHandle)
                xr_input_stick(0, x, y);
            else if (h == kLookHandle)
                xr_input_stick(1, x, y);
        }

        // SteamVR's bindings used to turn one button into a click, a double
        // click and a long press. OpenXR only reports the button, so that
        // lives here, with the same 0.65 s long press. Each result is a
        // short pulse on its action, as SteamVR's was.
        const ULONGLONG kLongPressMs = 650;
        const ULONGLONG kDoubleClickMs = 350;
        const ULONGLONG kPulseMs = 120;

        struct ComplexButton
        {
            bool down = false;
            bool long_fired = false;
            bool click_pending = false;
            // single_on_press: this press was the second of a double.
            bool press_was_double = false;
            ULONGLONG pressed_at = 0;
            ULONGLONG released_at = 0;
        };
        // Per hand: stick click, and the button that carries grenade / light.
        ComplexButton g_complex_stick[2];
        ComplexButton g_complex_face;
        ULONGLONG g_pulse_until[kLogicalCount]{};
        bool g_trigger_down[2] = { false, false };
        bool g_squeeze_down[2] = { false, false };
        // The right stick's long press (immersive): switch the view.
        bool g_view_switch_request = false;
        // Controller scheme: the right stick pushed while held in, a
        // click-drag like the left stick's radial menu. Seat height / world
        // scale follow the stick until it is let go.
        bool g_seat_drag = false;

        // The settings overlay (proxy/overlay.cpp) from the controllers:
        // the menu button's hold-to-open (menu_panel.h), and, once the
        // overlay has closed, the game kept from the controllers until
        // every button is let go (the press that closed it is not the
        // game's).
        MenuHold g_menu_hold;
        bool g_overlay_until_release = false;
        // Both sticks clicked in together (1.1.0): held kBothSticksMs it opens
        // or closes the settings overlay where the left menu button is not
        // the game's (SteamVR keeps it on the G2 / WMR; Index has none).
        // Until both are let go afterwards the sticks are nothing else -- no
        // pause, view switch, weapon click or radial menu.
        const ULONGLONG kBothSticksMs = 600;
        ULONGLONG g_both_sticks_since = 0;
        bool g_both_sticks_latched = false;
        bool g_overlay_was_open = false;
        // control_scheme = underworld: X click recentres, double click is
        // the PDA (user 2026-11-10; it used to arm a D-pad gesture, X then a
        // left-stick slide, with X + menu for the PDA -- gear is the left
        // stick's radial menu again).
        ComplexButton g_complex_x;
        ComplexButton g_complex_menu;   // the Reverb G2's right menu button
        bool underworld_scheme() { return config().control_scheme == 2; }

        void pulse(int logical, ULONGLONG now)
        {
            if (logical >= 0 && logical < kLogicalCount)
                g_pulse_until[logical] = now + kPulseMs;
        }

        // single / twice / held: logical ids, -1 for none.
        // single_on_press (held unused): the single fires the moment the
        // button goes down, and a second press within the double-click
        // window fires twice as well -- for an action that must not lag
        // (the reset view on X, user 2026-11-12: it waited out the window).
        void complex_update(ComplexButton& c, bool down, ULONGLONG now,
                            int single, int twice, int held,
                            bool single_on_press = false)
        {
            if (single_on_press)
            {
                if (down && !c.down)
                {
                    c.press_was_double = c.click_pending && twice >= 0 &&
                        now - c.released_at <= kDoubleClickMs;
                    c.click_pending = false;
                    pulse(c.press_was_double ? twice : single, now);
                }
                if (!down && c.down && !c.press_was_double)
                {
                    c.click_pending = true;
                    c.released_at = now;
                }
                if (c.click_pending && now - c.released_at > kDoubleClickMs)
                    c.click_pending = false;
                c.down = down;
                return;
            }
            if (down && !c.down)
            {
                c.pressed_at = now;
                c.long_fired = false;
            }
            if (down && held >= 0 && !c.long_fired &&
                now - c.pressed_at >= kLongPressMs)
            {
                c.long_fired = true;
                c.click_pending = false;
                pulse(held, now);
            }
            if (!down && c.down && !c.long_fired)
            {
                if (twice < 0)
                    pulse(single, now);
                else if (c.click_pending &&
                         now - c.released_at <= kDoubleClickMs)
                {
                    c.click_pending = false;
                    pulse(twice, now);
                }
                else
                {
                    // A second click too late to be a double: the first one
                    // was a click of its own.
                    if (c.click_pending)
                        pulse(single, now);
                    c.click_pending = true;
                    c.released_at = now;
                }
            }
            // A click waits out the double-click window before it counts.
            if (!down && c.click_pending &&
                now - c.released_at > kDoubleClickMs)
            {
                c.click_pending = false;
                pulse(single, now);
            }
            c.down = down;
        }

        // Analogue to button, with a gap between press and release so a
        // finger resting at the threshold does not chatter.
        bool threshold(bool was, float value, float press, float release)
        {
            return was ? value > release : value >= press;
        }

        // The physical inputs of this frame as the game's actions. This is
        // the table the SteamVR bindings_*.json files used to hold.
        void update_logical_actions()
        {
            const ULONGLONG now = GetTickCount64();
            bool held[kLogicalCount]{};
            if (!xr_input_active())
            {
                // Not focused (headset off, system menu open): nothing is
                // held and no half-finished click survives.
                for (int i = 0; i < kLogicalCount; ++i)
                {
                    g_logical[i] = false;
                    g_pulse_until[i] = 0;
                }
                g_complex_stick[0] = g_complex_stick[1] = ComplexButton{};
                g_complex_face = ComplexButton{};
                g_complex_x = ComplexButton{};
                g_complex_menu = ComplexButton{};
                g_trigger_down[0] = g_trigger_down[1] = false;
                g_squeeze_down[0] = g_squeeze_down[1] = false;
                g_menu_hold = MenuHold{};
                g_seat_drag = false;
                return;
            }

            for (int hand = 0; hand < 2; ++hand)
            {
                g_trigger_down[hand] = threshold(g_trigger_down[hand],
                    xr_input_trigger(hand), 0.30f, 0.20f);
                g_squeeze_down[hand] = threshold(g_squeeze_down[hand],
                    xr_input_squeeze(hand), 0.50f, 0.35f);
            }
            held[GameInteract] = g_trigger_down[0];
            held[GameFire] = g_trigger_down[1];
            held[GameGrapple] = g_squeeze_down[0];
            held[GameLockOn] = g_squeeze_down[1];

            const XrControllerKind left = xr_input_controller(0);
            const XrControllerKind right = xr_input_controller(1);
            const bool index = left == XrControllerIndex ||
                               right == XrControllerIndex;

            // Left stick (user 2026-10-14): a single click does nothing,
            // a double click recentres, and holding it in opens the radial
            // gear menu, picked by pushing the stick while it is held. A
            // hold that pushed the stick is not a click afterwards. Pause
            // is the menu button where the controller has one (Touch,
            // Reverb G2); where it has none it stays the long press, unless
            // the stick was pushed for the radial menu meanwhile.
            // Reverb G2: with Microsoft's driver SteamVR keeps the menu
            // button for its dashboard and never passes it on (1.1.0 test,
            // 2026-10-27), so the sticks keep pause and the settings panel
            // there. The Oasis driver does pass both on (2026-12-26): they
            // work as well, below.
            const bool left_menu = left == XrControllerTouch;
            bool left_stick = xr_input_button(0, XrButtonStick);
            {
                const bool right_click = xr_input_button(1, XrButtonStick);
                const bool both = left_stick && right_click;
                if (!left_stick && !right_click)
                {
                    g_both_sticks_since = 0;
                    g_both_sticks_latched = false;
                }
                else if (both && left_menu && underworld_scheme() &&
                         !g_both_sticks_latched)
                {
                    // As Underworld: both stick clicks recentre.
                    g_both_sticks_latched = true;
                    pulse(GameRecentre, now);
                }
                else if (both && !left_menu && !g_both_sticks_latched)
                {
                    if (!g_both_sticks_since)
                        g_both_sticks_since = now;
                    else if (now - g_both_sticks_since >= kBothSticksMs)
                    {
                        g_both_sticks_latched = true;
                        const bool open = !overlay_open();
                        if (overlay_request_open(open))
                        {
                            log("controls: both sticks held %.1f s: settings "
                                "overlay %s", kBothSticksMs / 1000.0,
                                open ? "opened" : "closed");
                            xr_input_haptic(0, 0.05f, 160.0f, 0.4f);
                            xr_input_haptic(1, 0.05f, 160.0f, 0.4f);
                        }
                    }
                }
                if (g_both_sticks_latched)
                {
                    g_complex_stick[0] = g_complex_stick[1] = ComplexButton{};
                    left_stick = false;
                }
            }
            {
                float sx = 0.0f, sy = 0.0f;
                xr_input_stick(0, &sx, &sy);
                if (g_complex_stick[0].down && sx * sx + sy * sy > 0.25f)
                    g_complex_stick[0].long_fired = true;
            }
            complex_update(g_complex_stick[0], left_stick, now, -1,
                           GameRecentre, left_menu ? -1 : GamePause);
            // Not while both sticks are in (the overlay gesture).
            held[kLogicalStickHeld] = left_stick &&
                !(g_both_sticks_since && xr_input_button(1, XrButtonStick));
            if (left_menu || left == XrControllerHpReverb)
            {
                // [vr] overlay_vr_open_hold (Underworld's start hold): with
                // the settings overlay closed the menu button is kept from
                // the game while down. Let go before the hold time it is a
                // tap, a short press of pause; held to the hold time the
                // overlay opens and the game never sees that press (it
                // stays masked from the overlay too until let go, by
                // overlay.cpp poll_pad). 0 = straight to the game. Index /
                // WMR pause is the left stick's long press (above), left
                // alone for now: there Insert still opens the overlay.
                bool to_game = false;
                const MenuHoldEvent event = menu_hold_update(g_menu_hold,
                    xr_input_button(0, XrButtonMenu), now,
                    config().overlay_vr_open_hold,
                    overlay_open() || g_overlay_until_release, &to_game);
                held[GamePause] = to_game;
                if (event == MenuHoldTap)
                {
                    pulse(GamePause, now);
                    log("controls: menu tapped: pause");
                }
                else if (event == MenuHoldOpen)
                {
                    release_all();
                    if (overlay_request_open(true))
                    {
                        log("controls: menu held %.1f s: settings overlay "
                            "opened", (double)config().overlay_vr_open_hold);
                        xr_input_haptic(0, 0.05f, 160.0f, 0.4f);
                    }
                    else
                        log("controls: menu held, but the settings overlay "
                            "is not up yet");
                }
            }
            // Reverb G2, right menu button: PDA, held: recentre. (The
            // Touch's belongs to the system.)
            {
                const bool down = right == XrControllerHpReverb &&
                    xr_input_button(1, XrButtonMenu);
                if (down && !g_complex_menu.down)
                {
                    static unsigned reports = 0;
                    if (reports++ < 8)
                        log("controls: right menu button pressed");
                }
                complex_update(g_complex_menu, down, now, GamePda, -1,
                               GameRecentre);
            }
            // Right stick, control_scheme = controller (immersive): a quick
            // hold (view_switch_hold) switches the view, a click recentres, a
            // double click is the PDA. Pushing the stick while it is down
            // (past half, as the left stick's radial menu) starts the seat
            // drag instead (g_seat_drag, read by the look stick).
            // Underworld scheme: the same, but a click is accurate aim.
            if (config().immersive_any() && config().control_scheme != 1)
            {
                ComplexButton& s = g_complex_stick[1];
                const bool r3 = xr_input_button(1, XrButtonStick) &&
                                !g_both_sticks_latched;
                float rx = 0.0f, ry = 0.0f;
                xr_input_stick(1, &rx, &ry);
                if (!r3)
                    g_seat_drag = false;
                if (s.down && !s.long_fired)
                {
                    if (rx * rx + ry * ry > 0.25f)
                    {
                        s.long_fired = true;
                        g_seat_drag = r3;
                    }
                    else if (r3 && now - s.pressed_at >=
                             (ULONGLONG)(config().view_switch_hold * 1000.0f))
                    {
                        s.long_fired = true;
                        g_view_switch_request = true;
                    }
                }
                if (underworld_scheme())
                    complex_update(s, r3, now, GameAim, -1, -1);
                else
                    complex_update(s, r3, now, GameRecentre, GamePda, -1);
            }
            // Right stick (1.0.0 layout): click weapon switch, double
            // click PDA, long press binoculars -- in immersive play the long
            // press switches the view instead (binoculars are on the gear
            // cross). The Index has trackpads for the long-press actions.
            else if (config().immersive_any())
            {
                g_seat_drag = false;
                ComplexButton& s = g_complex_stick[1];
                const bool r3 = xr_input_button(1, XrButtonStick) &&
                                !g_both_sticks_latched;
                if (s.down && !s.long_fired && r3 &&
                    now - s.pressed_at >= kLongPressMs)
                {
                    s.long_fired = true;
                    g_view_switch_request = true;
                }
                complex_update(s, r3, now, GameWeapon, GamePda, -1);
            }
            else
            {
                g_seat_drag = false;
                complex_update(g_complex_stick[1],
                    xr_input_button(1, XrButtonStick) && !g_both_sticks_latched,
                    now, GameWeapon, GamePda, index ? -1 : GameBinoculars);
            }

            bool face = false;      // the grenade / light / flick button
            if (left == XrControllerWmr || right == XrControllerWmr)
            {
                // No face buttons: trackpad presses and the menu buttons.
                held[GameJump] = xr_input_button(1, XrButtonTrackpad);
                held[GameDive] = xr_input_button(0, XrButtonTrackpad);
                held[GameAim] = xr_input_button(0, XrButtonMenu);
                face = xr_input_button(1, XrButtonMenu);
            }
            else
            {
                // Touch, Reverb G2 and Index: A / B on the right, X / Y (or
                // the left A / B) on the left.
                held[GameJump] = xr_input_button(1, XrButtonPrimary);
                held[GameDive] = xr_input_button(1, XrButtonSecondary);
                // Underworld: X click recentres, double click is the PDA.
                // In first person with gestures on, X gives way to them.
                const bool x_underworld = underworld_scheme() &&
                    !(config().gesture_controls &&
                      camera_first_person_active());
                complex_update(g_complex_x, x_underworld &&
                               xr_input_button(0, XrButtonPrimary),
                               now, GameRecentre, GamePda, -1, true);
                held[GameAim] = !underworld_scheme() &&
                    xr_input_button(0, XrButtonPrimary);
                face = xr_input_button(0, XrButtonSecondary);
                if (index)
                {
                    held[GameMedkit] = xr_input_button(0, XrButtonTrackpad);
                    held[GameBinoculars] = xr_input_button(1, XrButtonTrackpad);
                }
            }
            held[kLogicalFlick] = face;
            complex_update(g_complex_face, face, now, GameGrenade, -1,
                           GameLight);
            // The settings menu has the controllers: no click counted there
            // fires into the game later (a view switch, a grenade).
            if (overlay_open() || g_overlay_until_release)
            {
                g_complex_stick[0] = g_complex_stick[1] = ComplexButton{};
                g_complex_face = ComplexButton{};
                g_complex_x = ComplexButton{};
                g_complex_menu = ComplexButton{};
                g_view_switch_request = false;
                g_seat_drag = false;
                for (int i = 0; i < kLogicalCount; ++i)
                    g_pulse_until[i] = 0;
            }

            for (int i = 0; i < kLogicalCount; ++i)
                g_logical[i] = held[i] || now < g_pulse_until[i];
        }

        const char* controller_type_name(XrControllerKind kind)
        {
            switch (kind)
            {
            case XrControllerTouch:    return "oculus_touch";
            case XrControllerIndex:    return "knuckles";
            case XrControllerWmr:      return "holographic_controller";
            case XrControllerHpReverb: return "hpmotioncontroller";
            case XrControllerSimple:   return "simple_controller";
            default:                   return "";
            }
        }

        // Which controller the runtime says each hand is. Decides the button
        // layout above and the face-button names in the tutorial labels.
        XrControllerKind g_logged_kind[2] = { XrControllerNone, XrControllerNone };

        void log_controllers()
        {
            for (int hand = 0; hand < 2; ++hand)
            {
                const XrControllerKind kind = xr_input_controller(hand);
                if (kind == g_logged_kind[hand])
                    continue;
                g_logged_kind[hand] = kind;
                if (kind == XrControllerIndex)
                    g_controller_style = VrControllerIndex;
                else if (kind == XrControllerWmr)
                    g_controller_style = VrControllerWmr;
                else if (kind != XrControllerNone)
                    g_controller_style = VrControllerTouch;
                log("controls: %s hand is a \"%s\" (%s)",
                    hand == 0 ? "left" : "right",
                    kind == XrControllerNone ? "?" : controller_type_name(kind),
                    xr_input_profile(hand)[0] ? xr_input_profile(hand)
                                              : "no controller yet");
            }
        }

        bool connect()
        {
            if (g_ready)
                return true;
            if (g_given_up || !vr_ready())
                return false;
            // The actions belong to the OpenXR session, which the submit
            // path creates with the device.
            if (!vr_submit_ready())
                return false;

            for (int i = 0; i < kGameButtons; ++i)
                g_game[i].handle = i + 1;
            QueryPerformanceFrequency(&g_qpf);
            QueryPerformanceCounter(&g_last);

            log("controls: connected -- OpenXR actions");
            if (config().gesture_controls)
                log("controls: immersive gestures enabled -- chest + left "
                    "grip toggles the personal light; either grip picks "
                    "up the nearer belt item; fast forward grip release "
                    "throws the grapple; trigger plus backward pull yanks "
                    "an attached target; grip near the upper ledge holds "
                    "a hand, sideways pulls shimmy and downward pulls "
                    "request climb-up");
            log_controllers();
            g_ready = true;
            return true;
        }
    }

    namespace
    {
        // The grip pose is a rigid, per-controller-model offset from the raw
        // device pose. Sample both at the same instant ("now", seated space)
        // and hand the offset to vr_session, which applies it to the
        // render-time (WaitGetPoses) raw poses -- same latency as before.
        // Each finger's sideways angle from the middle finger, on SteamVR's
        // model-space bones (OpenVR hand skeleton: knuckles 7 index, 12
        // middle, 17 ring, 22 pinky; the next bone ends the proximal
        // phalanx). Sideways = index knuckle -> pinky knuckle, square to
        // the middle metacarpal (11 -> 12). asin of the sideways part of
        // each proximal phalanx: a curl turns about that axis and leaves it.
        bool finger_spread_from_bones(const float b[31][3], float out[4])
        {
            const auto sub = [&](int to, int from, float v[3])
            {
                for (int k = 0; k < 3; ++k)
                    v[k] = b[to][k] - b[from][k];
                const float len = sqrtf(v[0] * v[0] + v[1] * v[1] +
                                        v[2] * v[2]);
                if (!(len > 1e-5f))
                    return false;
                for (int k = 0; k < 3; ++k)
                    v[k] /= len;
                return true;
            };
            float fwd[3], lat[3];
            if (!sub(12, 11, fwd) || !sub(22, 7, lat))
                return false;
            const float along = lat[0] * fwd[0] + lat[1] * fwd[1] +
                                lat[2] * fwd[2];
            for (int k = 0; k < 3; ++k)
                lat[k] -= along * fwd[k];
            const float len = sqrtf(lat[0] * lat[0] + lat[1] * lat[1] +
                                    lat[2] * lat[2]);
            if (!(len > 1e-5f))
                return false;
            for (int k = 0; k < 3; ++k)
                lat[k] /= len;
            const int knuckle[4] = { 7, 12, 17, 22 };
            float angle[4];
            for (int i = 0; i < 4; ++i)
            {
                float dir[3];
                if (!sub(knuckle[i] + 1, knuckle[i], dir))
                    return false;
                float s = dir[0] * lat[0] + dir[1] * lat[1] + dir[2] * lat[2];
                s = s < -1.0f ? -1.0f : s > 1.0f ? 1.0f : s;
                angle[i] = asinf(s);
            }
            for (int i = 0; i < 4; ++i)
                out[i] = angle[i] - angle[1];
            return std::isfinite(out[0]) && std::isfinite(out[2]) &&
                   std::isfinite(out[3]);
        }

        // The thumb tip in the hand's own frame, for Lara's thumb (user
        // 2026-10-10: the curl-only thumb had no base-joint movement): from
        // the index knuckle (7) along forward (middle metacarpal 11 -> 12),
        // sideways (index -> pinky knuckle 22) and palm-ward, in knuckle
        // spans (index -> pinky knuckle). Palm-ward is the side a curled
        // middle finger's tip (15) goes to, learned per hand. out[3]: the
        // thumb tip (5) closing on the index tip (10), 0 at 3.5 cm .. 1 at
        // 1.5 cm.
        bool thumb_from_bones(const float b[31][3], float middle_curl,
                              float& palm_sign, float out[4])
        {
            float fwd[3], lat[3], n[3];
            for (int k = 0; k < 3; ++k)
            {
                fwd[k] = b[12][k] - b[11][k];
                lat[k] = b[22][k] - b[7][k];
            }
            const auto norm = [](float v[3])
            {
                const float len = sqrtf(v[0] * v[0] + v[1] * v[1] +
                                        v[2] * v[2]);
                if (!(len > 1e-5f))
                    return 0.0f;
                for (int k = 0; k < 3; ++k)
                    v[k] /= len;
                return len;
            };
            const float span = norm(lat);
            if (!norm(fwd) || !(span > 0.02f))
                return false;
            const float along = lat[0] * fwd[0] + lat[1] * fwd[1] +
                                lat[2] * fwd[2];
            for (int k = 0; k < 3; ++k)
                lat[k] -= along * fwd[k];
            if (!norm(lat))
                return false;
            n[0] = fwd[1] * lat[2] - fwd[2] * lat[1];
            n[1] = fwd[2] * lat[0] - fwd[0] * lat[2];
            n[2] = fwd[0] * lat[1] - fwd[1] * lat[0];
            float curled = 0.0f;
            for (int k = 0; k < 3; ++k)
                curled += (b[15][k] - b[12][k]) * n[k];
            // Learned only from a clearly curled middle finger: a flat or
            // slightly over-straightened one flipped it, throwing the
            // thumb behind the hand (user 2026-10-10, log: palm-ward -0.98).
            if (middle_curl > 0.4f && fabsf(curled) > 0.02f)
                palm_sign = curled > 0.0f ? 1.0f : -1.0f;
            if (palm_sign == 0.0f)
                return false;
            float rel[3];
            for (int k = 0; k < 3; ++k)
                rel[k] = b[5][k] - b[7][k];
            out[0] = (rel[0] * fwd[0] + rel[1] * fwd[1] + rel[2] * fwd[2]) /
                     span;
            out[1] = (rel[0] * lat[0] + rel[1] * lat[1] + rel[2] * lat[2]) /
                     span;
            out[2] = palm_sign *
                     (rel[0] * n[0] + rel[1] * n[1] + rel[2] * n[2]) / span;
            // Never more than a little behind the palm.
            if (out[2] < -0.15f)
                out[2] = -0.15f;
            float gap = 0.0f;
            for (int k = 0; k < 3; ++k)
                gap += (b[5][k] - b[10][k]) * (b[5][k] - b[10][k]);
            gap = sqrtf(gap);
            const float pinch = (0.035f - gap) / 0.02f;
            out[3] = pinch < 0.0f ? 0.0f : pinch > 1.0f ? 1.0f : pinch;
            return std::isfinite(out[0]) && std::isfinite(out[1]) &&
                   std::isfinite(out[2]);
        }

        // Finger tracking: each hand's skeleton summary (curl per finger,
        // splay between neighbours) as SteamVR reports it from the device
        // -- estimated from the controller's touch sensors on Touch / Index
        // controllers, full with hand tracking.
        void read_fingers()
        {
            // Finger poses from the controller's own sensors (user
            // 2026-10-14), as SteamVR's estimated skeleton made them for
            // Touch and Index: OpenXR has no skeleton in its core, but it
            // does report the trigger and grip values and whether a finger
            // rests on the trigger or the thumb on the stick, a face button
            // or the thumb rest. Index: off the trigger it points, resting
            // on it it is part curled, and the trigger's pull curls it the
            // rest of the way. Middle, ring and pinky: the grip. Thumb: down
            // on the controller while it touches anything, up otherwise.
            // Controllers without touch sensors use the pulls alone. Eased
            // over 50 ms so a sensor flicking does not snap a finger.
            // The curls come from finger_input (shared with the Underworld
            // mod), which also counts a real trigger pull as the finger on
            // it when the touch sensor drops out at full press.
            static ULONGLONG last_ms = 0;
            const ULONGLONG now_ms = GetTickCount64();
            const float step = last_ms && now_ms - last_ms < 250
                ? (float)(now_ms - last_ms) / 1000.0f : 1.0f;
            last_ms = now_ms;
            for (int hand = 0; hand < 2; ++hand)
            {
                FingerState& f = g_fingers[hand];
                f.spread_valid = false;
                f.thumb_valid = false;
                g_finger_bones_valid[hand] = false;
                if (!config().finger_tracking || !xr_input_active() ||
                    xr_input_controller(hand) == XrControllerNone)
                {
                    f.valid = false;
                    finger_curls_reset(f.eased);
                    g_pose_grab[hand] = false;
                    continue;
                }
                const XrControllerKind kind = xr_input_controller(hand);
                FingerInput in;
                in.has_sensors = kind == XrControllerTouch ||
                                 kind == XrControllerIndex;
                in.trigger = xr_input_trigger(hand);
                in.grip = xr_input_squeeze(hand);
                in.touch_trigger = xr_input_button(hand, XrTouchTrigger);
                in.touch_thumb = xr_input_button(hand, XrTouchThumb);
                in.thumb_button = xr_input_button(hand, XrButtonPrimary) ||
                                  xr_input_button(hand, XrButtonSecondary) ||
                                  xr_input_button(hand, XrButtonStick);
                // 0.9 is a full curl (a real fist, see pose_fingers).
                finger_curls_step(f.eased, in, 0.0f, step);
                for (int i = 0; i < 5; ++i)
                    f.curl[i] = f.eased.curl[i];
                for (int i = 0; i < 4; ++i)
                    f.splay[i] = f.eased.spread[i];
                // God mode's grab: a pinch (trigger + thumb down) or a fist
                // (trigger + grip), from the player's own fingers, with
                // hysteresis so a flickering trigger does not drop her.
                g_pose_grab[hand] = finger_grabbing(f.curl, g_pose_grab[hand]);
                f.valid = true;
                f.level = 1;
                if (!f.reported_on)
                {
                    f.reported_on = true;
                    log("fingers: %s hand follows the controller's %s",
                        hand == 0 ? "left" : "right",
                        in.has_sensors ? "touch sensors, trigger and grip"
                                : "trigger and grip (no touch sensors)");
                }
            }
            // finger_record: numpad / starts and stops a recording of both
            // hands' poses (20 per second) into trlvr_finger_poses.csv --
            // exactly what drives Lara's fingers (curls, spread from the
            // middle, thumb tip in the hand's frame, pinch), so a recorded
            // pose can be replayed as the pinch or the flick.
            {
                static FILE* file = nullptr;
                static int take = 0;
                static unsigned rows = 0;
                static ULONGLONG started = 0, last_row = 0;
                const bool toggle = (GetAsyncKeyState(VK_DIVIDE) & 1) != 0;
                if (toggle && !file && tune_finger_record())
                {
                    wchar_t path[MAX_PATH]{};
                    swprintf_s(path, L"%strlvr_finger_poses.csv", exe_dir());
                    const bool fresh =
                        GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES;
                    _wfopen_s(&file, path, L"ab");
                    if (file)
                    {
                        if (fresh)
                            fputs("take,ms,hand,level,curl_thumb,curl_index,"
                                  "curl_middle,curl_ring,curl_pinky,"
                                  "spread_index_deg,spread_ring_deg,"
                                  "spread_pinky_deg,thumb_forward,"
                                  "thumb_side,thumb_palm,pinch,thumb_ok\r\n",
                                  file);
                        ++take;
                        rows = 0;
                        started = last_row = GetTickCount64();
                        log("fingers: recording take %d to "
                            "trlvr_finger_poses.csv (numpad / stops)", take);
                    }
                    else
                        log("fingers: could not open trlvr_finger_poses.csv");
                }
                else if (toggle && file)
                {
                    fclose(file);
                    file = nullptr;
                    log("fingers: take %d stopped -- %u rows over %.1f s",
                        take, rows, (GetTickCount64() - started) / 1000.0);
                }
                if (file && GetTickCount64() - last_row >= 50)
                {
                    last_row = GetTickCount64();
                    const unsigned ms = (unsigned)(last_row - started);
                    for (int hand = 0; hand < 2; ++hand)
                    {
                        const FingerState& f = g_fingers[hand];
                        if (!f.valid)
                            continue;
                        fprintf(file, "%d,%u,%s,%d,%.3f,%.3f,%.3f,%.3f,%.3f,"
                                "%.1f,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%d\r\n",
                                take, ms, hand == 0 ? "left" : "right",
                                f.level, f.curl[0], f.curl[1], f.curl[2],
                                f.curl[3], f.curl[4],
                                f.spread[0] * 57.29578f,
                                f.spread[2] * 57.29578f,
                                f.spread[3] * 57.29578f,
                                f.thumb[0], f.thumb[1], f.thumb[2],
                                f.thumb[3], f.thumb_valid ? 1 : 0);
                        ++rows;
                    }
                }
            }
            // Numpad 0: a snapshot of both hands' fingers, for designing
            // poses (hold the pose, press the key, send the log).
            if (GetAsyncKeyState(VK_NUMPAD0) & 1)
                for (int hand = 0; hand < 2; ++hand)
                {
                    const FingerState& f = g_fingers[hand];
                    if (!f.valid)
                        log("fingers: snapshot %s -- no skeleton",
                            hand == 0 ? "left" : "right");
                    else
                        log("fingers: snapshot %s -- curl thumb %.2f index "
                            "%.2f middle %.2f ring %.2f pinky %.2f; splay "
                            "%.2f %.2f %.2f %.2f (level %d)",
                            hand == 0 ? "left" : "right", f.curl[0],
                            f.curl[1], f.curl[2], f.curl[3], f.curl[4],
                            f.splay[0], f.splay[1], f.splay[2], f.splay[3],
                            f.level);
                }
        }

        // The hand poses the session tracks are already OpenXR grip poses,
        // so the grip is the tracked pose itself: an identity offset, set
        // once that hand's controller is first seen.
        void measure_grip_offsets()
        {
            if (config().hand_model != 2)
                return;
            for (int hand = 0; hand < 2; ++hand)
            {
                if (g_grip_samples[hand])
                    continue;
                float position[3], rotation[9];
                if (!vr_controller_tracking_pose(hand == 0, position, rotation))
                {
                    if (!g_grip_missing_reported[hand] &&
                        g_frames_in_set > 300)
                    {
                        g_grip_missing_reported[hand] = true;
                        log("controls: no %s grip pose from the runtime yet "
                            "-- that hand keeps the original placement until "
                            "its controller is tracked",
                            hand == 0 ? "left" : "right");
                    }
                    continue;
                }
                g_grip_samples[hand] = 1;
                vr_set_controller_grip_offset(hand == 0, Mat4::identity());
                log("controls: %s grip pose live", hand == 0 ? "left" : "right");
            }
        }
    }

    void vr_input_handhold_haptic(bool left)
    {
        const int hand = left ? 0 : 1;
        if (!g_ready || !g_handhold_haptic[hand] ||
            !config().gesture_controls || !game_has_focus())
            return;

        // One short tactile cue per zone entry; the draw hook owns the
        // entry/exit latch and never calls this continuously while inside.
        if (!xr_input_haptic(hand, 0.04f, 120.0f, 0.30f) &&
            !g_handhold_haptic_error_reported[hand])
        {
            g_handhold_haptic_error_reported[hand] = true;
            log("controls: %s handhold haptic failed",
                left ? "left" : "right");
        }
    }

    namespace
    {
        void vr_input_handhold_haptic_fwd(bool left)
        {
            vr_input_handhold_haptic(left);
        }
    }

    namespace
    {
        // Third-person scale / zoom sliders (user 2026-10-10). The off hand
        // held palm-up 1.2 s opens two translucent bars above it (scale
        // nearer the palm, zoom above), following it, facing the player.
        // The other hand's palm on a knob plus its grip drags it along the
        // bar: the view changes live (camera_set_tp_view) and is saved on
        // release. Turning the palm down (0.4 s) closes them. Scale runs
        // 1x-25x (Lara life size to ~7 cm), zoom 0.3x-3.5x, both on a log
        // scale along the 20 cm bars; the third (2026-10-28) moves the
        // camera sideways, -1 m (over her left shoulder) to +1 m, linear,
        // centre = behind her.
        struct TpSliderState
        {
            bool open = false;
            ULONGLONG up_since = 0, down_since = 0, opened_at = 0;
            int grabbed = -1;               // slider held, -1 none
            int grab_hand = -1;
            int grab_probe = 0;             // 0 palm, 1 index tip
            int in_notch = -1;              // notch the held knob sits in
            float grab_offset = 0.0f;       // probe x minus knob x, metres
            bool grip_was[2] = { false, false };
            VrTpSliders draw;
        };
        TpSliderState g_tp_sliders;
        const float kSliderHalf = 0.10f;    // metres
        const float kScaleMin = 1.0f, kScaleMax = 25.0f;
        const float kZoomMin = 0.3f, kZoomMax = 3.5f;
        const float kSideMax = 1.0f;        // metres at Lara's size
        const int kSliders = 3;             // scale, zoom, side
        // Half-width of a notch, as a fraction of the bar (8 mm).
        const float kNotchHalf = 0.04f;
        const float kKnobReach = 0.045f;    // metres, palm or tip to knob

        bool slider_debug()
        {
            static int on = -1;
            if (on < 0)
            {
                wchar_t path[MAX_PATH]{};
                swprintf_s(path, L"%strlvr.ini", exe_dir());
                on = GetPrivateProfileIntW(L"developer", L"slider_debug", 0,
                                           path) != 0 ? 1 : 0;
                if (on)
                    log("view: slider debug on -- grab spheres and the "
                        "palm / index-tip test points drawn");
            }
            return on != 0;
        }

        float slider_fraction(float value, float lo, float hi)
        {
            const float t = logf(value / lo) / logf(hi / lo);
            return t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        }

        float slider_value(float t, float lo, float hi)
        {
            t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
            return lo * powf(hi / lo, t);
        }

        // Called each frame in gameplay; claims a grip that holds a knob.
        void update_tp_sliders(bool left_grip, bool right_grip, bool menu,
                               bool claim[2])
        {
            TpSliderState& s = g_tp_sliders;
            const bool grips[2] = { left_grip, right_grip };
            const int off = config().left_handed ? 1 : 0;
            const int other = 1 - off;
            const ULONGLONG now = GetTickCount64();
            const bool available = !menu && camera_tp_view_available() &&
                config().tp_scale_control != 1;
            const float up = available ? camera_palm_up(off) : -2.0f;
            float palm[3]{};
            const bool have_palm = available &&
                vr_hand_palm_body_position(off == 0, &palm[0], &palm[1],
                                           &palm[2]);
            if (!s.open)
            {
                s.grabbed = -1;
                if (have_palm && up > 0.8f)
                {
                    if (!s.up_since)
                        s.up_since = now;
                    if (now - s.up_since >= 1200)
                    {
                        s.open = true;
                        s.opened_at = now;
                        s.down_since = 0;
                        vr_input_handhold_haptic(off == 0);
                        log("view: scale / zoom / side sliders open on the "
                            "%s palm (scale x%.2f, zoom x%.2f, side %+.2f m)",
                            off == 0 ? "left" : "right", camera_tp_scale(),
                            camera_tp_zoom(), camera_tp_side());
                    }
                }
                else
                    s.up_since = 0;
            }
            else
            {
                const bool down = !have_palm || up < 0.4f;
                if (down && s.grabbed < 0)
                {
                    if (!s.down_since)
                        s.down_since = now;
                    if (now - s.down_since >= 400 || !available)
                    {
                        s.open = false;
                        s.up_since = 0;
                        log("view: scale / zoom sliders closed");
                    }
                }
                else
                    s.down_since = 0;
            }
            s.draw.visible = s.open && have_palm;
            if (!s.draw.visible)
            {
                for (int h = 0; h < 2; ++h)
                    s.grip_was[h] = grips[h];
                return;
            }
            s.draw.opacity = fminf(1.0f, (now - s.opened_at) / 250.0f);
            const float values[kSliders] = { camera_tp_scale(),
                camera_tp_zoom(), camera_tp_side() };
            const float lows[kSliders] = { kScaleMin, kZoomMin, -kSideMax };
            const float highs[kSliders] = { kScaleMax, kZoomMax, kSideMax };
            // Scale and zoom are logarithmic, side linear.
            const auto fraction = [&](int i, float v) {
                if (i < 2)
                    return slider_fraction(v, lows[i], highs[i]);
                const float t = (v - lows[i]) / (highs[i] - lows[i]);
                return t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
            };
            const auto value_at = [&](int i, float t) {
                if (i < 2)
                    return slider_value(t, lows[i], highs[i]);
                t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
                return lows[i] + (highs[i] - lows[i]) * t;
            };
            // Notches: each bar's preset default, and centre on the side
            // bar (user 2026-10-28), as fractions along it.
            float defaults[kSliders];
            camera_tp_defaults(&defaults[0], &defaults[1], &defaults[2]);
            float notch_t[kSliders][2]{};
            int notch_n[kSliders]{};
            for (int i = 0; i < kSliders; ++i)
            {
                notch_t[i][notch_n[i]++] = fraction(i, defaults[i]);
                if (i == 2 && fabsf(defaults[i]) > 1e-3f)
                    notch_t[i][notch_n[i]++] = fraction(i, 0.0f);
            }
            for (int i = 0; i < kSliders; ++i)
            {
                const float y = palm[1] + 0.07f + 0.06f * i;
                s.draw.notches[i] = notch_n[i];
                for (int k = 0; k < notch_n[i]; ++k)
                    s.draw.notch[i][k] = palm[0] - kSliderHalf +
                                         2.0f * kSliderHalf * notch_t[i][k];
                s.draw.start[i][0] = palm[0] - kSliderHalf;
                s.draw.end[i][0] = palm[0] + kSliderHalf;
                s.draw.start[i][1] = s.draw.end[i][1] = y;
                s.draw.start[i][2] = s.draw.end[i][2] = palm[2];
                const float t = fraction(i, values[i]);
                s.draw.knob[i][0] = palm[0] - kSliderHalf +
                                    2.0f * kSliderHalf * t;
                s.draw.knob[i][1] = y;
                s.draw.knob[i][2] = palm[2];
                s.draw.icon[i][0] = palm[0] - kSliderHalf - 0.035f;
                s.draw.icon[i][1] = y;
                s.draw.icon[i][2] = palm[2];
                s.draw.hover[i] = s.draw.held[i] = false;
            }
            // The other hand: hover, grab, drag.
            float hand[3]{};
            const bool have_hand = vr_hand_palm_body_position(
                other == 0, &hand[0], &hand[1], &hand[2]);
            int knob_near = -1;
            int probe_near = 0;
            float tip[3]{};
            const bool have_tip = vr_hand_fingertip_body_position(
                other == 0, &tip[0], &tip[1], &tip[2]);
            s.draw.debug = slider_debug();
            s.draw.reach = kKnobReach;
            s.draw.probe_ok[0] = have_hand;
            s.draw.probe_ok[1] = have_tip;
            memcpy(s.draw.probe[0], hand, sizeof(hand));
            memcpy(s.draw.probe[1], tip, sizeof(tip));
            // Where the test points are against the knobs, at most once a
            // second while the sliders are open (60 lines a run).
            {
                static ULONGLONG last = 0;
                static int lines = 0;
                if (lines < 60 && now - last >= 1000)
                {
                    last = now;
                    ++lines;
                    float d[2][2];
                    for (int p = 0; p < 2; ++p)
                        for (int i = 0; i < 2; ++i)
                        {
                            const float* q = p ? tip : hand;
                            float t = 0.0f;
                            for (int k = 0; k < 3; ++k)
                                t += (q[k] - s.draw.knob[i][k]) *
                                     (q[k] - s.draw.knob[i][k]);
                            d[p][i] = sqrtf(t) * 100.0f;
                        }
                    log("view: sliders -- %s palm %s (%+.1f, %+.1f, %+.1f) cm "
                        "from the scale knob, tip %s (%+.1f, %+.1f, %+.1f); "
                        "distances scale/zoom: palm %.1f/%.1f, tip %.1f/%.1f "
                        "cm (grab within %.1f)",
                        other == 0 ? "left" : "right",
                        have_hand ? "ok" : "MISSING",
                        (hand[0] - s.draw.knob[0][0]) * 100.0f,
                        (hand[1] - s.draw.knob[0][1]) * 100.0f,
                        (hand[2] - s.draw.knob[0][2]) * 100.0f,
                        have_tip ? "ok" : "MISSING",
                        (tip[0] - s.draw.knob[0][0]) * 100.0f,
                        (tip[1] - s.draw.knob[0][1]) * 100.0f,
                        (tip[2] - s.draw.knob[0][2]) * 100.0f,
                        d[0][0], d[0][1], d[1][0], d[1][1],
                        kKnobReach * 100.0f);
                }
            }
            if (have_hand || have_tip)
            {
                float best = kKnobReach * kKnobReach;
                for (int i = 0; i < kSliders; ++i)
                {
                    float d = 1.0e9f;
                    int probe = 0;
                    if (have_hand)
                    {
                        d = 0.0f;
                        for (int k = 0; k < 3; ++k)
                            d += (hand[k] - s.draw.knob[i][k]) *
                                 (hand[k] - s.draw.knob[i][k]);
                    }
                    // The index fingertip on the knob counts too.
                    if (have_tip)
                    {
                        float t = 0.0f;
                        for (int k = 0; k < 3; ++k)
                            t += (tip[k] - s.draw.knob[i][k]) *
                                 (tip[k] - s.draw.knob[i][k]);
                        if (t < d)
                        {
                            d = t;
                            probe = 1;
                        }
                    }
                    if (d < best)
                    {
                        best = d;
                        knob_near = i;
                        probe_near = probe;
                    }
                }
            }
            const bool grip = grips[other];
            if (s.grabbed < 0 && knob_near >= 0 && grip && !s.grip_was[other])
            {
                s.grabbed = knob_near;
                s.grab_hand = other;
                // The point that took the knob drags it, from where it
                // touched (no jump to the palm).
                s.grab_probe = probe_near;
                s.grab_offset = (probe_near ? tip[0] : hand[0]) -
                                s.draw.knob[knob_near][0];
                s.in_notch = -1;
                static const char* const names[kSliders] = { "scale",
                                                             "zoom", "side" };
                log("view: %s slider taken by the %s", names[knob_near],
                    probe_near ? "index tip" : "palm");
                vr_input_handhold_haptic(other == 0);
            }
            const bool have_probe = s.grab_probe ? have_tip : have_hand;
            if (s.grabbed >= 0 && (!grip || !have_probe))
            {
                camera_set_tp_view(camera_tp_scale(), camera_tp_zoom(),
                                   camera_tp_side(), true);
                s.grabbed = -1;
            }
            if (s.grabbed >= 0)
            {
                const int i = s.grabbed;
                const float x = (s.grab_probe ? tip[0] : hand[0]) -
                                s.grab_offset;
                float t = (x - (palm[0] - kSliderHalf)) /
                           (2.0f * kSliderHalf);
                // Within a notch the knob sticks to it; a tick on the way in.
                int notch = -1;
                for (int k = 0; k < notch_n[i]; ++k)
                    if (fabsf(t - notch_t[i][k]) < kNotchHalf)
                    {
                        t = notch_t[i][k];
                        notch = k;
                        break;
                    }
                if (notch >= 0 && notch != s.in_notch)
                    vr_input_handhold_haptic(other == 0);
                s.in_notch = notch;
                const float value = notch >= 0 && notch_t[i][notch] ==
                    fraction(i, defaults[i]) ? defaults[i] : value_at(i, t);
                float v[kSliders] = { camera_tp_scale(), camera_tp_zoom(),
                                      camera_tp_side() };
                v[i] = value;
                camera_set_tp_view(v[0], v[1], v[2], false);
                s.draw.knob[i][0] = palm[0] - kSliderHalf +
                    2.0f * kSliderHalf * fraction(i, value);
                s.draw.held[i] = true;
                claim[other] = true;
            }
            else if (knob_near >= 0)
            {
                s.draw.hover[knob_near] = true;
                // A grip pressed on a knob is the slider's, not Q / G.
                if (grip)
                    claim[other] = true;
            }
            for (int h = 0; h < 2; ++h)
                s.grip_was[h] = grips[h];
        }
    }

    bool vr_input_tp_sliders(VrTpSliders* out)
    {
        if (!out || !g_tp_sliders.draw.visible)
            return false;
        *out = g_tp_sliders.draw;
        return true;
    }

    bool vr_input_gear_cross(VrGearCross* out)
    {
        if (!out || !g_ready || !g_gear_active)
            return false;
        out->visible = true;
        gear_cross_to_body(kGearCross, out->centre);
        for (int item = 0; item < 4; ++item)
            gear_item_position(item, out->items[item]);
        out->hover[0] = g_gear_hover[0];
        out->hover[1] = g_gear_hover[1];
        out->handle_hover = g_gear_handle_hover[0] > 0 ||
                            g_gear_handle_hover[1] > 0;
        out->dragging = g_gear_drag_hand >= 0;
        out->item_radius = kGearRadius;
        out->handle_radius = kGearHandleRadius;
        for (int hand = 0; hand < 2; ++hand)
        {
            out->hand_point_valid[hand] = g_gear_hand_valid[hand];
            out->hand_point_palm[hand] = g_gear_hand_palm[hand];
            for (int k = 0; k < 3; ++k)
                out->hand_point[hand][k] = g_gear_hand_point[hand][k];
        }
        out->flash_item = g_gear_flash_item;
        const ULONGLONG age = GetTickCount64() - g_gear_flash_at;
        out->flash = g_gear_flash_item >= 0 && age < 400
            ? 1.0f - age / 400.0f : 0.0f;
        out->nearness = g_gear_nearness;
        return true;
    }

    bool vr_input_pouch_item(int item, float body[3], int* held_hand)
    {
        if (!g_ready || !body || !held_hand || item < 0 || item > 2 ||
            !config().gesture_controls)
            return false;
        // The throwable pouch shows the grenade or the flare, not both.
        const int throwable = g_grenade_hand >= 0 ? g_throwable_item
                                                  : camera_throwable_item();
        if (item != 1 && item != throwable)
            return false;
        pouch_point(item, body);
        *held_hand = item == 1 ? g_medipack_hand
                   : g_throwable_item == item ? g_grenade_hand : -1;
        // Holster setup: the pouch item rides its controller until placed.
        const int follow = tune_gear_tuning_hand(pouch_gear(item));
        if (follow >= 0)
            *held_hand = follow;
        return true;
    }

    bool vr_input_menu_pointer_left()
    {
        return g_menu_pointer_hand < 0 ? config().left_handed
                                       : g_menu_pointer_hand == 0;
    }

    float vr_input_menu_pointer_fade()
    {
        return g_menu_pointer_fade;
    }

    bool vr_input_trigger_held(bool left)
    {
        return g_ready && g_trigger_held[left ? 0 : 1];
    }

    bool vr_input_gamepad_last_used()
    {
        return g_pad_have && g_pad_used_at && g_pad_used_at >= g_vr_used_at;
    }

    bool vr_input_gyro_pad_in_use()
    {
        return config().gyro_aim && g_pad_is_ps &&
               vr_input_gamepad_last_used();
    }

    void vr_input_menu_back_pulse()
    {
        g_menu_back_until = GetTickCount() + 100;
    }

    bool vr_input_ledge_hand_keys()
    {
        return g_ledge_hand_keys_at &&
               GetTickCount() - g_ledge_hand_keys_at <= 100;
    }

    bool vr_input_stick_moving()
    {
        return g_move_dir[0] || g_move_dir[1] || g_move_dir[2] ||
               g_move_dir[3];
    }

    bool vr_input_finger_bones(bool left, float out[31][3])
    {
        const int hand = left ? 0 : 1;
        if (!out || !g_finger_bones_valid[hand])
            return false;
        memcpy(out, g_finger_bones[hand], sizeof(g_finger_bones[hand]));
        return true;
    }

    bool vr_input_thumb_target(bool left, float out[4])
    {
        const FingerState& f = g_fingers[left ? 0 : 1];
        if (!f.valid || !f.thumb_valid || !out)
            return false;
        for (int i = 0; i < 4; ++i)
            out[i] = f.thumb[i];
        return true;
    }

    bool vr_input_finger_spread(bool left, float angle[4])
    {
        const FingerState& f = g_fingers[left ? 0 : 1];
        if (!f.valid || !f.spread_valid || !angle)
            return false;
        for (int i = 0; i < 4; ++i)
            angle[i] = f.spread[i];
        return true;
    }

    bool vr_input_finger_pose(bool left, float curl[5], float splay[4])
    {
        const FingerState& f = g_fingers[left ? 0 : 1];
        if (!f.valid || !curl || !splay)
            return false;
        for (int i = 0; i < 5; ++i)
            curl[i] = f.curl[i];
        for (int i = 0; i < 4; ++i)
            splay[i] = f.splay[i];
        return true;
    }

    bool vr_input_grip_held(bool left)
    {
        return g_ready && g_grip_held[left ? 0 : 1];
    }

    bool vr_input_hand_grab(int hand)
    {
        if (!g_ready || hand < 0 || hand > 1)
            return false;
        if (config().god_grab_pose && g_fingers[hand].valid)
            return g_pose_grab[hand];
        return g_grip_held[hand];
    }

    void vr_input_weapon_haptic(bool left, float strength)
    {
        const int hand = left ? 0 : 1;
        if (!g_ready || !g_handhold_haptic[hand] ||
            !config().weapon_haptics || !game_has_focus())
            return;
        // A short, sharp pulse per shot; strength 0..1 scales amplitude and
        // length (pistol lighter, long guns heavier).
        const float s = strength < 0.0f ? 0.0f : strength > 1.0f ? 1.0f
                                                                  : strength;
        xr_input_haptic(hand, 0.03f + 0.04f * s, 180.0f - 60.0f * s,
                        0.45f + 0.55f * s);
    }

    // The game's own rumble, as it would drive a pad (user 2026-10-09:
    // the made-up ramped rumble did not feel like the original). The
    // game's PadShock mixer -- authored curves started by sounds, plus the
    // simple shocks -- runs against a stand-in two-motor pad (camera_head)
    // and its motor levels arrive here every frame. They are replayed as
    // short overlapping pulses (50 ms every 25 ms) so the curve is
    // followed closely and stops when the game stops it. The big motor is
    // a low thump, the small one a higher buzz; mixed, the frequency
    // slides between them by their share.
    namespace
    {
        float g_motor[2] = { 0.0f, 0.0f };
        ULONGLONG g_motor_at = 0, g_rumble_next = 0;
        bool g_motor_quiet = true;

        // The pad's motors as last sent, so they are stopped once.
        bool g_pad_rumbling = false;

        void pad_motors(float low, float high)
        {
            if (g_pad_is_ps)
                gyro_pad_rumble(low, high);
            if (!g_xi_set || !g_xi_have)
                return;
            if (low <= 0.0f && high <= 0.0f && !g_pad_rumbling)
                return;
            XINPUT_VIBRATION v{};
            v.wLeftMotorSpeed = (WORD)(fminf(fmaxf(low, 0.0f), 1.0f) * 65535.0f);
            v.wRightMotorSpeed = (WORD)(fminf(fmaxf(high, 0.0f), 1.0f) * 65535.0f);
            g_xi_set(g_pad_slot, &v);
            g_pad_rumbling = low > 0.0f || high > 0.0f;
        }

        void rumble_tick()
        {
            const ULONGLONG now = GetTickCount64();
            // The game's rumble goes to the input in use (user 2026-12-08):
            // the gamepad when it was used more recently than the VR
            // controllers, else the controllers.
            const bool to_pad = g_pad_have && g_pad_used_at &&
                                g_pad_used_at >= g_vr_used_at;
            {
                static int last = -1;
                if ((int)to_pad != last)
                {
                    last = (int)to_pad;
                    log("controls: game rumble goes to the %s", to_pad
                        ? "gamepad" : "VR controllers");
                }
            }
            // No update for a while (paused mixer, loading): silent.
            if (!g_motor_at || now - g_motor_at > 200 || !game_has_focus())
            {
                pad_motors(0.0f, 0.0f);
                return;
            }
            const float low = g_motor[0], high = g_motor[1];
            const float amplitude = fmaxf(low, high);
            if (to_pad)
            {
                // The pad's own two motors, as retail drove them.
                pad_motors(amplitude < 0.02f ? 0.0f : low,
                           amplitude < 0.02f ? 0.0f : high);
                return;
            }
            pad_motors(0.0f, 0.0f);
            if (amplitude < 0.02f || now < g_rumble_next || !g_ready)
                return;
            g_rumble_next = now + 25;
            const float frequency = (low * 55.0f + high * 170.0f) /
                                    (low + high);
            for (int hand = 0; hand < 2; ++hand)
                if (g_handhold_haptic[hand])
                    xr_input_haptic(hand, 0.05f, frequency, amplitude);
        }
    }

    void vr_input_game_motors(float low, float high)
    {
        const auto clamp01 = [](float v)
        {
            return std::isfinite(v) ? fminf(fmaxf(v, 0.0f), 1.0f) : 0.0f;
        };
        if (!config().shake_rumble)
            low = high = 0.0f;
        g_motor[0] = clamp01(low);
        g_motor[1] = clamp01(high);
        g_motor_at = GetTickCount64();
        // Each rumble's start, for matching against what was felt.
        const bool quiet = fmaxf(g_motor[0], g_motor[1]) < 0.02f;
        static unsigned reports = 0;
        if (g_motor_quiet && !quiet && reports < 40)
        {
            ++reports;
            log("controls: game rumble starts (big motor %.2f, small %.2f)",
                g_motor[0], g_motor[1]);
        }
        g_motor_quiet = quiet;
        rumble_tick();
    }

    void vr_input_update()
    {
        if (!config().controllers || !connect())
            return;
        gamepad_poll();
        // The VR controllers in use, for the rumble's choice of input.
        {
            // Only a new, deliberate press counts: a controller resting
            // nearby with something held or a stick off centre took over
            // each time the gamepad's buttons were let go (user log
            // 2026-12-24). And not while the gamepad is being used.
            static unsigned held[2] = {};
            const ULONGLONG now = GetTickCount64();
            for (int hand = 0; hand < 2; ++hand)
            {
                float sx = 0.0f, sy = 0.0f;
                xr_input_stick(hand, &sx, &sy);
                const float stick = fmaxf(fabsf(sx), fabsf(sy));
                const auto down = [&](unsigned bit, float value)
                {
                    // On past 0.6, off again under 0.2.
                    return value > (held[hand] & bit ? 0.2f : 0.6f) ? bit : 0u;
                };
                unsigned on = down(1u, xr_input_trigger(hand)) |
                              down(2u, xr_input_squeeze(hand)) |
                              down(4u, stick);
                for (int b = 0; b < XrTouchTrigger; ++b)
                    if (xr_input_button(hand, (XrButton)b))
                        on |= 8u << b;
                const unsigned fresh = on & ~held[hand];
                held[hand] = on;
                if (!fresh || (g_pad_used_at && now - g_pad_used_at < 1000))
                    continue;
                static unsigned reports = 0;
                if (g_pad_used_at > g_vr_used_at && reports < 40)
                {
                    ++reports;
                    log("controls: VR controllers in use again (%s hand, "
                        "input 0x%X: 1 trigger, 2 grip, 4 stick, 8+ buttons)",
                        hand == 0 ? "left" : "right", fresh);
                }
                g_vr_used_at = now;
            }
        }
        gyro_pad_takes_over();
        gyro_pad_hold_from_game(overlay_open());
        // The pad's left stick click: held 1 s opens or closes the settings
        // panel; a click is the view switch below.
        const int pad_click = gamepad_left_click();
        if (pad_click == 2)
        {
            const bool open = !overlay_open();
            if (overlay_request_open(open))
                log("controls: gamepad left stick held 1 s: settings overlay "
                    "%s", open ? "opened" : "closed");
        }
        rumble_tick();

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        float dt = (float)(now.QuadPart - g_last.QuadPart) / (float)g_qpf.QuadPart;
        g_last = now;
        // A load, a hitch or a breakpoint must never become a lurch.
        if (dt < 0.0f || dt > 0.1f)
            dt = 0.0f;

        const int index = screen_index();
        const bool menu = index >= 0;
        const short screen = top_screen_id(index);
        if (menu != g_in_menu || index != g_last_index || screen != g_last_screen)
        {
            log("controls: %s  (UI screen stack index %d, top screen id %d)",
                menu ? "menu controls" : "gameplay controls", index, (int)screen);
            g_in_menu = menu;
            g_last_index = index;
            g_last_screen = screen;
        }

        // First gameplay since launch: recentre once on the first frame of
        // real play (no menu, load or cinematic, Lara present), so the view
        // starts facing forward wherever the player stood (user,
        // 2026-10-04). Snapped, not glided, and at the first frame rather
        // than 0.5 s in (user 2026-11-13: resuming a game, the view slid a
        // little just after the first render -- the recentre glide easing
        // this one).
        {
            static bool recentred = false;
            if (!recentred)
            {
                bool lara = false;
                __try
                {
                    lara = *reinterpret_cast<void* const*>(0x010E537C) !=
                           nullptr;
                }
                __except(EXCEPTION_EXECUTE_HANDLER)
                {
                    lara = false;
                }
                const bool playing = !menu && lara &&
                    !ui_loading_screen_active() && !camera_cinematic_playing();
                if (playing && vr_pose_valid())
                {
                    recentred = true;
                    camera_recentre_snap_next();
                    vr_recenter();
                    log("controls: first gameplay since launch -- view "
                        "recentred once");
                }
            }
        }

        // xrSyncActions already ran with the frame's poses (xr_frame_wait).
        update_logical_actions();
        log_controllers();

        ++g_frames_in_set;
        measure_grip_offsets();
        read_fingers();

        // The settings overlay open (held menu button or Insert): the
        // controllers are its gamepad and the game gets nothing. Closed, the
        // game stays cut off until every button is let go, so the press that
        // closed it (or one still held) does not land in the game.
        {
            const bool open = overlay_open();
            if (open != g_overlay_was_open)
            {
                g_overlay_was_open = open;
                if (open)
                    log("controls: settings overlay open -- the controllers "
                        "drive it, the game gets nothing");
                else
                    g_overlay_until_release = true;
            }
            if (g_overlay_until_release && !open)
            {
                bool any = false;
                for (int hand = 0; hand < 2 && !any; ++hand)
                {
                    any = xr_input_trigger(hand) > 0.20f ||
                          xr_input_squeeze(hand) > 0.35f;
                    // Buttons only: the capacitive sensors after them read
                    // a resting finger.
                    for (int b = 0; b < XrTouchTrigger && !any; ++b)
                        any = xr_input_button(hand, (XrButton)b);
                }
                if (!any)
                {
                    g_overlay_until_release = false;
                    log("controls: settings overlay closed and the "
                        "controllers let go; the game has them again");
                }
            }
            if (open || g_overlay_until_release)
            {
                if (open)
                {
                    OverlayPad pad{};
                    const bool wmr = xr_input_controller(0) == XrControllerWmr ||
                                     xr_input_controller(1) == XrControllerWmr;
                    struct { bool on; WORD bit; } map[] = {
                        { xr_input_button(1, wmr ? XrButtonTrackpad
                                                 : XrButtonPrimary),
                          XINPUT_GAMEPAD_A },
                        { xr_input_button(1, XrButtonSecondary) ||
                          (wmr && xr_input_button(0, XrButtonTrackpad)),
                          XINPUT_GAMEPAD_B },
                        { xr_input_button(0, XrButtonPrimary),
                          XINPUT_GAMEPAD_X },
                        { xr_input_button(0, XrButtonSecondary),
                          XINPUT_GAMEPAD_Y },
                        { xr_input_squeeze(0) > 0.5f,
                          XINPUT_GAMEPAD_LEFT_SHOULDER },
                        { xr_input_squeeze(1) > 0.5f,
                          XINPUT_GAMEPAD_RIGHT_SHOULDER },
                        { xr_input_button(0, XrButtonMenu),
                          XINPUT_GAMEPAD_START },
                    };
                    for (const auto& m : map)
                        if (m.on)
                            pad.buttons |= m.bit;
                    xr_input_stick(0, &pad.lx, &pad.ly);
                    xr_input_stick(1, &pad.rx, &pad.ry);
                    gamepad_into_overlay(&pad);
                    overlay_set_pad(pad);
                }
                release_all();
                g_holster_grip_was[0] = digital(g_game[GameGrapple].handle);
                g_holster_grip_was[1] = digital(g_game[GameLockOn].handle);
                g_light_grip_was = g_holster_grip_was[0];
                return;
            }
        }

        if (!game_has_focus())
        {
            release_all();
            g_holster_grip_was[0] = digital(g_game[GameGrapple].handle);
            g_holster_grip_was[1] = digital(g_game[GameLockOn].handle);
            g_light_grip_was = g_holster_grip_was[0];
            return;
        }

        const bool movie = movie_active();
        if (movie != g_in_movie)
        {
            g_in_movie = movie;
            log("controls: %s movie input", movie ? "entered" : "left");
        }
        if (movie)
        {
            reset_holster_gesture();
            camera_first_person_ledge_grip_input(
                true, digital(g_game[GameGrapple].handle), false);
            camera_first_person_ledge_grip_input(
                false, digital(g_game[GameLockOn].handle), false);
            g_holster_grip_was[0] = digital(g_game[GameGrapple].handle);
            g_holster_grip_was[1] = digital(g_game[GameLockOn].handle);
            g_light_grip_was = g_holster_grip_was[0];
            g_light_key_pulse = false;
            // Enter is the game's proven skip key. During Bink playback the
            // ordinary UI stack can be absent, and the old path emitted a
            // gameplay mouse click or E/Delete from controller triggers.
            // Release gameplay output and route either trigger to Enter.
            bool want[256]{};
            want[VK_RETURN] = digital(g_game[GameFire].handle) ||
                              digital(g_game[GameInteract].handle) ||
                              digital(g_game[GameJump].handle);
            apply(want, false);
            for (bool& d : g_stick_dir) d = false;
            for (bool& d : g_move_dir) d = false;
            g_first_person_jump_held = false;
            for (bool& d : g_nav_dir) d = false;
            g_mouse_rem[0] = g_mouse_rem[1] = 0.0f;
            return;
        }

        const bool immersive_first_person =
            config().gesture_controls && camera_first_person_active();
        // Third-person immersive (branch started 2026-10-01): for now the
        // VR-gamepad button layout in full -- nothing taken away for
        // gestures that need the first-person hands -- plus the body
        // gestures that work without them (chest-grip light). See
        // CONTROLS_IMMERSIVE.md.
        const bool immersive_third_person =
            config().immersive_any() && !camera_first_person_active();
        hold_weapon_draw_update(!config().draw_auto && !menu &&
                                !g_cal_drew_guns &&
                                !config().gesture_controls &&
                                camera_first_person_active());
        if (immersive_third_person && !g_tp_reported)
        {
            g_tp_reported = true;
            log("controls: third-person immersive -- VR-gamepad buttons "
                "plus chest-grip light; press log on (first 400 presses)");
        }
        if (immersive_third_person && !menu)
        {
            static const char* names[] = {
                "A jump", "LT interact", "B dive/crouch", "RT fire",
                "left grip grapple", "Y grenade", "X aim",
                "right grip lock-on", "right stick weapon",
                "left stick pause", "left stick long medkit",
                "Y long light", "right stick long binoculars",
                "left stick double recentre", "right stick double tuning",
                "right stick double PDA" };
            for (int i = 0; i < kGameButtons && i < 32; ++i)
            {
                const bool on = digital(g_game[i].handle);
                if (on && !g_tp_button_was[i] &&
                    g_tp_button_reports < 400)
                {
                    ++g_tp_button_reports;
                    float r = 0.0f, u = 0.0f, fw = 0.0f;
                    const bool hand_side = i == GameGrapple ||
                        i == GameInteract || i == GameAim ||
                        i == GameGrenade || i == GameLight ||
                        i == GameMedkit || i == GamePause ||
                        i == GameRecentre;
                    if (vr_controller_body_position(hand_side, &r, &u, &fw))
                        log("controls: [3P] %s pressed (%s hand at right "
                            "%+.2f, up %+.2f, forward %+.2f m)", names[i],
                            hand_side ? "left" : "right", r, u, fw);
                    else
                        log("controls: [3P] %s pressed", names[i]);
                }
                g_tp_button_was[i] = on;
            }
        }

        // Hand calibration, chosen in the pause menu (the Next Generation
        // Content entry, user 2026-10-06). Starts once back in gameplay:
        // Lara's hands are held out in front, pistols drawn in first person,
        // and each grip locks its hand where the controller is.
        if (vr_hand_calibration_menu_pending() && !menu)
        {
            vr_hand_calibration_clear_menu_request();
            g_menu_request_at = 0;
            const bool hands_shown =
                config().hands_on_controllers &&
                (!camera_first_person_active() ||
                 config().first_person_tracked_hands);
            if (!hands_shown)
            {
                log("controls: hand calibration needs immersive controls "
                    "with tracked hands");
                vr_submit_notice(trw(L"Hand Calibration"),
                    trw(L"Hand calibration needs Lara's hands on your "
                        L"controllers: first person with "
                        L"first_person_tracked_hands = 1, or third person."));
            }
            else if (tune_gear_tuning_active())
                log("controls: hand calibration waits for holster setup");
            else
            {
                // Held items go first; then the pistols (drawn here, or
                // swapped in for a long gun) so the aim step has one.
                if (g_binocular_hand >= 0 || g_grapple_hand >= 0 ||
                    g_grenade_hand >= 0 || g_medipack_hand >= 0)
                    reset_holster_gesture();
                g_cal_drew_guns = false;
                bool pistols = false;
                if (immersive_first_person &&
                    find_weapon_slot(WeaponPistols) >= 0)
                {
                    if (g_holster_drawn[0] || g_holster_drawn[1])
                    {
                        if (weapon_slot_kind(selected_weapon_slot()) ==
                            WeaponLong)
                            select_weapon_kind(WeaponPistols, true);
                        g_holster_drawn[0] = g_holster_drawn[1] = true;
                        pistols = true;
                    }
                    else
                    {
                        bool allowed = false;
                        __try
                        {
                            allowed = reinterpret_cast<PFN_CombatAllowed>(
                                kPlayerCombatAllowed)();
                        }
                        __except(EXCEPTION_EXECUTE_HANDLER)
                        {
                            allowed = false;
                        }
                        if (allowed)
                        {
                            select_weapon_kind(WeaponPistols, false);
                            g_holster_drawn[0] = g_holster_drawn[1] = true;
                            g_pistol_draw_hand = 1;
                            g_pistol_drawn_at = GetTickCount64();
                            reinterpret_cast<PFN_PlayerCombat>(
                                kPlayerInvEnterIndicatorMode)();
                            g_cal_drew_guns = true;
                            pistols = true;
                        }
                        else
                            log("controls: hand calibration without pistols "
                                "(combat not allowed here); no aim step");
                    }
                }
                if (!vr_hand_calibration_begin(pistols))
                {
                    vr_submit_notice(trw(L"Hand Calibration"),
                        trw(L"Your controllers' grip poses are not available "
                            L"yet. Make sure both controllers are on and "
                            L"tracked, then try again."));
                    if (g_cal_drew_guns)
                    {
                        g_holster_drawn[0] = g_holster_drawn[1] = false;
                        g_pistol_draw_hand = -1;
                        g_pistol_drawn_at = 0;
                        reinterpret_cast<PFN_PlayerCombat>(
                            kPlayerInvEndCombatMode)();
                        g_cal_drew_guns = false;
                    }
                }
                else
                {
                    release_all(true);
                    g_cal_grip_was[0] = digital(g_game[GameGrapple].handle);
                    g_cal_grip_was[1] = digital(g_game[GameLockOn].handle);
                    g_cal_pause_was = digital(g_game[GamePause].handle);
                    g_cal_skip_was = digital(g_game[GameJump].handle);
                    g_cal_trigger_was[0] =
                        digital(g_game[GameInteract].handle);
                    g_cal_trigger_was[1] = digital(g_game[GameFire].handle);
                }
            }
        }
        if (vr_hand_calibration_active())
        {
            g_crouch_after_setup = true;
            if (menu)
                vr_hand_calibration_cancel("menu opened");
            else
            {
                Button& recentre_button = g_game[GameRecentre];
                const bool recentre_down = digital(recentre_button.handle);
                if (recentre_down && !recentre_button.was)
                    vr_reset_view();
                recentre_button.was = recentre_down;
                release_all(true);
                const bool pause_down = digital(g_game[GamePause].handle);
                const bool pause_pressed = pause_down && !g_cal_pause_was;
                g_cal_pause_was = pause_down;
                const bool grips[2] = {
                    digital(g_game[GameGrapple].handle),
                    digital(g_game[GameLockOn].handle)
                };
                if (pause_pressed)
                {
                    vr_hand_calibration_cancel("menu button");
                    g_pause_hold = true;
                }
                const int step = vr_hand_calibration_step();
                for (int hand = 0; hand < 2; ++hand)
                {
                    const bool pressed = grips[hand] && !g_cal_grip_was[hand];
                    g_cal_grip_was[hand] = grips[hand];
                    if (pressed && step == 0 &&
                        vr_hand_calibration_lock(hand == 0))
                        vr_input_handhold_haptic(hand == 0);
                }
                // Physical triggers: the aim hand's sets the pistol aim.
                const bool triggers[2] = {
                    digital(g_game[GameInteract].handle),
                    digital(g_game[GameFire].handle)
                };
                const int aim_hand = config().left_handed ? 0 : 1;
                for (int hand = 0; hand < 2; ++hand)
                {
                    const bool pressed = triggers[hand] &&
                                         !g_cal_trigger_was[hand];
                    g_cal_trigger_was[hand] = triggers[hand];
                    if (pressed && hand == aim_hand && step == 1 &&
                        vr_hand_calibration_aim(hand == 0))
                        vr_input_handhold_haptic(hand == 0);
                }
                const bool skip_down = digital(g_game[GameJump].handle);
                if (skip_down && !g_cal_skip_was &&
                    vr_hand_calibration_active())
                    vr_hand_calibration_skip();
                g_cal_skip_was = skip_down;
                if (!vr_hand_calibration_active())
                {
                    if (g_cal_drew_guns && g_holster_drawn[0] &&
                        g_holster_drawn[1])
                    {
                        g_holster_drawn[0] = g_holster_drawn[1] = false;
                        g_pistol_draw_hand = -1;
                        g_pistol_drawn_at = 0;
                        reinterpret_cast<PFN_PlayerCombat>(
                            kPlayerInvEndCombatMode)();
                    }
                    g_cal_drew_guns = false;
                    // Grips and triggers still held must not grab or fire.
                    g_holster_grip_was[0] = grips[0];
                    g_holster_grip_was[1] = grips[1];
                    g_light_grip_was = grips[0];
                    g_tuning_trigger_hold[0] =
                        digital(g_game[GameInteract].handle);
                    g_tuning_trigger_hold[1] =
                        digital(g_game[GameFire].handle);
                    g_cal_jump_hold = digital(g_game[GameJump].handle);
                }
                return;
            }
        }

        // Tuning profile by controller type (2026-10-08): oculus_touch gets
        // the Quest tester's hand/aim/holster defaults, anything else the
        // Reverb G2 ones. Checked every 2 s until a controller reports.
        if (!g_profile_decided &&
            GetTickCount64() >= g_profile_next_check)
        {
            g_profile_next_check = GetTickCount64() + 2000;
            XrControllerKind kind = xr_input_controller(1);
            if (kind == XrControllerNone)
                kind = xr_input_controller(0);
            if (kind != XrControllerNone)
            {
                const char* type = controller_type_name(kind);
                g_profile_decided = true;
                tune_set_controller_profile(
                    kind == XrControllerTouch ? 1 : 0, type);
                g_gear_loaded = false;   // the gear cross re-reads too
            }
        }

        // Live first/third-person switch (user request 2026-10-06). Not in
        // menus, setups or calibration; guns and held gear are put away
        // first so neither view inherits the other's hand state.
        {
            const bool view_key = (GetAsyncKeyState(VK_OEM_5) & 1) != 0;
            const bool view_pad = pad_click == 1;
            const bool pressed = (config().immersive_any() &&
                                  g_view_switch_request) || view_key ||
                                 view_pad;
            g_view_switch_request = false;
            if (pressed && !menu && !tune_gear_tuning_active() &&
                !vr_hand_calibration_active() && !ui_loading_screen_active() &&
                !camera_cinematic_playing())
            {
                reset_holster_gesture();
                release_all();
                camera_toggle_view(view_key ? "\\ key"
                                   : view_pad ? "gamepad left stick click"
                                              : "right stick long press");
                // Recentred with the switch, not after it (user 2026-11-13:
                // the view slid sideways once the switch had landed -- the
                // recentre 250 ms after the flight moved the view by the
                // head's drift from the old centre, eased by the recentre
                // glide). Now the recentre glide runs alongside the view's
                // flight, so it is part of the switch's own move.
                vr_recenter();
            }
        }

        // Gear tuning. The double-click is its own SteamVR action (F6 on the
        // keyboard), so it never reaches the game as a weapon switch.
        Button& tuning = g_game[GameGearTuning];
        const bool tuning_on = digital(tuning.handle);
        const bool tuning_pressed = (tuning_on && !tuning.was) ||
                                    tune_gear_tuning_take_request();
        tuning.was = tuning_on;
        if (!tune_gear_tuning_active())
            g_menu_tuning = false;
        bool menu_start = false;
        if (tune_gear_tuning_menu_pending() && !menu)
        {
            tune_gear_tuning_clear_menu_request();
            g_menu_request_at = 0;
            if (immersive_first_person && config().first_person_tracked_hands)
            {
                menu_start = true;
                g_menu_tuning = true;
            }
            else
            {
                log("controls: holster setup needs immersive first person "
                    "with tracked hands");
                vr_submit_notice(trw(L"VR Holster Setup"),
                    trw(L"Holster setup works in first person with tracked "
                        L"hands. Set first_person = 1 and "
                        L"first_person_tracked_hands = 1 in trlvr.ini."));
            }
        }
        const bool tuning_possible =
            (tune_gear_tuning_enabled() || g_menu_tuning) &&
            immersive_first_person && !menu &&
            config().first_person_tracked_hands;
        if (tune_gear_tuning_active() && !tuning_possible)
            tune_gear_tuning_cancel(menu ? "menu opened"
                                         : "left first-person gameplay");
        else if (tuning_pressed && tune_gear_tuning_active())
            tune_gear_tuning_cancel("double-click");
        else if ((tuning_pressed || menu_start) && tuning_possible)
        {
            if (menu_start && (g_holster_drawn[0] || g_holster_drawn[1] ||
                               g_binocular_hand >= 0 || g_grapple_hand >= 0 ||
                               g_grenade_hand >= 0 || g_medipack_hand >= 0))
            {
                // Put the guns away and drop anything held (binoculars,
                // grapple, pouch items) so the placement can start.
                log("controls: holster setup put away the guns / held gear");
                reset_holster_gesture();
            }
            if (g_holster_drawn[0] || g_holster_drawn[1] ||
                g_binocular_hand >= 0 || g_grapple_hand >= 0)
            {
                log("controls: gear tuning needs pistols holstered and no "
                    "belt item in hand");
                vr_submit_notice(trw(L"VR Holster Setup"),
                    trw(L"Holster your pistols and put down any item in your "
                        L"hands, then choose VR Holster Setup again."));
            }
            else
            {
                release_all();
                g_tuning_trigger_was[0] =
                    digital(g_game[GameInteract].handle);
                g_tuning_trigger_was[1] = digital(g_game[GameFire].handle);
                g_tuning_pause_was = digital(g_game[GamePause].handle);
                tune_gear_tuning_begin();
            }
        }
        else if (tuning_pressed && tune_gear_tuning_enabled())
            log("controls: gear tuning needs immersive first-person "
                "gameplay with tracked hands");

        if (tune_gear_tuning_active())
        {
            g_crouch_after_setup = true;
            // Every game output stays released; only recentre and the two
            // triggers mean anything. Grips are ignored entirely.
            Button& recentre_button = g_game[GameRecentre];
            const bool recentre_down = digital(recentre_button.handle);
            if (recentre_down && !recentre_button.was)
                vr_reset_view();
            recentre_button.was = recentre_down;
            release_all();
            const bool pause_down = digital(g_game[GamePause].handle);
            if (pause_down && !g_tuning_pause_was)
            {
                tune_gear_tuning_cancel("menu button");
                g_pause_hold = true;
            }
            g_tuning_pause_was = pause_down;
            const bool triggers[2] = {
                digital(g_game[GameInteract].handle),
                digital(g_game[GameFire].handle)
            };
            for (int hand = 0; hand < 2; ++hand)
            {
                const bool pressed = triggers[hand] &&
                                     !g_tuning_trigger_was[hand];
                g_tuning_trigger_was[hand] = triggers[hand];
                float body[3]{};
                if (!pressed || !vr_controller_body_position(
                        hand == 0, &body[0], &body[1], &body[2]))
                    continue;
                {
                    // How far the palm (used) is from the controller's raw
                    // point (used before 2026-10-10), per headset.
                    float raw[3]{};
                    if (vr_controller_raw_body_position(hand == 0, &raw[0],
                                                        &raw[1], &raw[2]))
                        log("tune: %s hand -- Lara's palm is %.3f m from the "
                            "controller's raw point (right %+.3f, up %+.3f, "
                            "forward %+.3f m)", hand == 0 ? "left" : "right",
                            sqrtf((body[0] - raw[0]) * (body[0] - raw[0]) +
                                  (body[1] - raw[1]) * (body[1] - raw[1]) +
                                  (body[2] - raw[2]) * (body[2] - raw[2])),
                            body[0] - raw[0], body[1] - raw[1],
                            body[2] - raw[2]);
                }
                if (tune_gear_tuning_trigger(hand == 0, body) != 0)
                    vr_input_handhold_haptic(hand == 0);
                if (!tune_gear_tuning_active())
                    break;
            }
            // A trigger still held when tuning ends must not fire or act.
            if (!tune_gear_tuning_active())
            {
                g_tuning_trigger_hold[0] = triggers[0];
                g_tuning_trigger_hold[1] = triggers[1];
                g_holster_grip_was[0] = digital(g_game[GameGrapple].handle);
                g_holster_grip_was[1] = digital(g_game[GameLockOn].handle);
                g_light_grip_was = g_holster_grip_was[0];
            }
            return;
        }
        const bool left_trigger = digital(g_game[GameInteract].handle);
        const bool right_trigger = digital(g_game[GameFire].handle);
        g_grip_held[0] = digital(g_game[GameGrapple].handle);
        g_grip_held[1] = digital(g_game[GameLockOn].handle);
        g_trigger_held[0] = left_trigger && !g_tuning_trigger_hold[0];
        g_trigger_held[1] = right_trigger && !g_tuning_trigger_hold[1];
        g_tuning_trigger_hold[0] = g_tuning_trigger_hold[0] && left_trigger;
        g_tuning_trigger_hold[1] = g_tuning_trigger_hold[1] && right_trigger;
        // Left-handed play swaps the triggers' gameplay roles: the physical
        // left trigger fires and the right one does Action / precision aim.
        // Gear tuning, menus and the grapple pull keep the physical hands.
        const bool swap_triggers = config().left_handed;
        const bool action_trigger = (swap_triggers ? right_trigger : left_trigger) &&
            !vr_submit_imgui_pointing();
        const int action_hold = swap_triggers ? 1 : 0;
        // Single-pistol mode with pistols (not the long gun) in hand.
        const bool single_pistols_out = config().single_pistols &&
            config().gesture_controls &&
            (g_holster_drawn[0] || g_holster_drawn[1]) &&
            weapon_slot_kind(selected_weapon_slot()) != WeaponLong;

        const bool ledge_hanging = immersive_first_person && !menu &&
            camera_first_person_ledge_hanging();
        const bool bar_hanging = immersive_first_person && !menu &&
            camera_first_person_bar_hanging();
        const bool vine_climbing = immersive_first_person && !menu &&
            camera_first_person_vine_climbing();
        const bool handhold_active = ledge_hanging || bar_hanging ||
            vine_climbing;
        const bool left_grip = digital(g_game[GameGrapple].handle);
        const bool right_grip = digital(g_game[GameLockOn].handle);
        // The theatre window's move handle claims a grip that holds it.
        bool theatre_claim[2] = { false, false };
        {
            bool entered[2] = { false, false };
            vr_theatre_handle_update(left_grip, right_grip, theatre_claim,
                                     entered);
            for (int hand = 0; hand < 2; ++hand)
                if (entered[hand])
                    vr_input_handhold_haptic(hand == 0);
            // The palm scale / zoom sliders claim a grip on a knob too.
            update_tp_sliders(left_grip, right_grip, menu, theatre_claim);
        }
        // Binocular view: a grip press with either hand, anywhere, leaves
        // it (user 2026-10-12). Immersive binoculars go back on the belt;
        // a view opened by button / radial menu is closed with its key.
        {
            static bool cancel_was[2] = { false, false };
            const bool grips_now[2] = { left_grip, right_grip };
            for (int hand = 0; hand < 2; ++hand)
            {
                const bool pressed = grips_now[hand] && !cancel_was[hand];
                cancel_was[hand] = grips_now[hand];
                if (!pressed || menu || !binocular_view_now())
                    continue;
                if (g_binocular_view || g_binocular_hand >= 0)
                    binoculars_put_back("grip pressed in the view");
                else
                {
                    g_binocular_cancel_until = GetTickCount64() + 120;
                    log("controls: binocular view closed by a grip");
                }
                // This press is spent: the holsters and belt do not see it.
                g_holster_grip_was[hand] = true;
                g_holster_grip_consumed[hand] = true;
            }
        }
        camera_first_person_ledge_grip_input(
            true, left_grip, handhold_active);
        camera_first_person_ledge_grip_input(
            false, right_grip, handhold_active);
        update_holster_gesture(immersive_first_person && !menu &&
                               !handhold_active, menu);
        bool grapple_pull_pulse = false;
        const int grapple_state = update_grapple_pull(
            immersive_first_person && !menu && !handhold_active,
            left_trigger, right_trigger, &grapple_pull_pulse);
        // Resolve the visible belt items and pistol holsters first. Their
        // pickup consumes this grip edge; only an unclaimed upper-chest grip
        // may toggle the personal light.
        g_light_key_pulse = config().gesture_controls && !menu &&
            !handhold_active &&
            left_grip && !g_light_grip_was &&
            !g_holster_grip_consumed[0] &&
            g_binocular_hand < 0 && g_grapple_hand < 0 &&
            left_hand_at_chest();
        g_light_grip_was = left_grip;
        if (g_light_key_pulse)
            g_light_grip_claim = true;
        else if (!left_grip)
            g_light_grip_claim = false;
        const ULONGLONG gear_now = GetTickCount64();
        // Gameplay only: no menus (pause included), loading screens or
        // cutscenes (user, 2026-10-02).
        const bool tp_gameplay = immersive_third_person && !menu &&
            !ui_menu_active() && !ui_loading_screen_active() &&
            !camera_cinematic_playing();
        // Not with first person on: between levels and in loads the
        // first-person view is not active yet, which read as third person
        // and showed the cross (user, 2026-10-04).
        // A hand god mode claimed last frame (at table-Lara) neither hovers
        // nor grabs the cross (it sits waist-high, where she often is).
        update_gear_cross(tp_gameplay && !camera_view_first_person() &&
                          !radial_gear_menu_enabled(), left_grip,
                          right_grip, gear_now, g_god_claim_was);
        // Board mode: a grab around the tiny Lara picks her up (after the
        // gear cross, which keeps any grip on or hovering it). The grab is
        // the hand's pose with god_grab_pose (pinch or fist; the grip
        // alone only points and presses), else the grip button.
        bool pluck_claim[2] = { false, false };
        const bool grab[2] = {
            config().god_grab_pose ? vr_input_hand_grab(0) : left_grip,
            config().god_grab_pose ? vr_input_hand_grab(1) : right_grip };
        camera_set_hand_grips(grab[0], grab[1]);
        {
            const bool pluck_grip[2] = {
                grab[0] && !g_gear_grip_claim[0] && g_gear_hover[0] < 0 &&
                    g_gear_handle_hover[0] < 0,
                grab[1] && !g_gear_grip_claim[1] && g_gear_hover[1] < 0 &&
                    g_gear_handle_hover[1] < 0 };
            camera_board_pluck_update(tp_gameplay, pluck_grip, pluck_claim);
            // Y long press (light, freed in third-person immersive): the
            // board-mode finger flick on the left hand.
            camera_board_flick_update(tp_gameplay,
                g_flick_action && digital(g_flick_action));
        }
        // God mode's claims latch per physical hand (as Underworld): a grip
        // or trigger pressed while claimed stays the mod's until released.
        // Cleared in menus and first person.
        {
            const bool live = tp_gameplay && !camera_view_first_person();
            for (int hand = 0; hand < 2; ++hand)
            {
                const bool claim = live && pluck_claim[hand];
                g_god_claim_was[hand] = claim;
                // Held until the game's own grip lets go (0.35, not the
                // 0.5 press): a relaxed grip must not grapple on the way out.
                g_claim_grip[hand] = live &&
                    (xr_input_squeeze(hand) > 0.5f ||
                     (g_claim_grip[hand] && g_squeeze_down[hand])) &&
                    (g_claim_grip[hand] || claim);
                g_claim_trig[hand] = live &&
                    xr_input_trigger(hand) > 0.05f &&
                    (g_claim_trig[hand] || claim);
            }
        }

        bool want[256] = { false };
        bool want_mouse_left = false;

        // Recentring is available in either mode and is edge-triggered.
        Button& recentre = g_game[GameRecentre];
        const bool recentre_on = digital(recentre.handle);
        if (recentre_on && !recentre.was)
            vr_reset_view();
        recentre.was = recentre_on;

        if (!menu)
        {
            for (int i = 0; i < kGameButtons; ++i)
            {
                Button& b = g_game[i];
                if (b.out == RECENTRE || b.out == GEAR_TUNING)
                    continue;
                if ((i == GameInteract &&
                     g_tuning_trigger_hold[swap_triggers ? 1 : 0]) ||
                    (i == GameFire &&
                     g_tuning_trigger_hold[swap_triggers ? 0 : 1]))
                    continue;
                // Immersive mode routes LT contextually below and the chest
                // grip to light. The old light action remains unused here.
                // Third person keeps every button (no hands to replace them).
                if (immersive_first_person &&
                    (i == GameInteract || i == GameLight))
                    continue;
                if (immersive_first_person &&
                    (i == GameGrapple || i == GameBinoculars))
                    continue;
                // The holsters, belt and pouches do these in first person
                // (user 2026-10-12: Y still threw grenades): grenade / flare
                // (Y) and weapon switch (right stick click).
                if (immersive_first_person &&
                    (i == GameGrenade || i == GameWeapon))
                    continue;
                // Pointing at another mod's ImGui menu: the triggers are
                // its mouse button.
                if (vr_submit_imgui_pointing() &&
                    (i == GameFire || i == GameInteract))
                    continue;
                // Binocular view: only the triggers (the view's own mode
                // keys), pause and recentre; the left stick zooms and a
                // grip leaves (handled above).
                if (binocular_view_now() &&
                    i != GameInteract && i != GameFire &&
                    i != GamePause && i != GameRecentre && i != GameMedkit)
                    continue;
                // The left grip that just toggled the chest light.
                if (i == GameGrapple && g_light_grip_claim)
                    continue;
                // Third-person immersive: the 3D gear cross does these, so
                // their buttons are left free (user, 2026-10-01): right
                // stick click (weapon switch) and long press (binoculars),
                // left stick long press (medipack), Y long press (light).
                if (immersive_third_person &&
                    (i == GameWeapon || i == GameBinoculars ||
                     i == GameMedkit || i == GameLight))
                    continue;
                // Radial gear menu: it picks the medipack itself.
                if (i == GameMedkit && radial_gear_menu_enabled())
                    continue;
                if (i == GamePause && g_pause_hold)
                {
                    g_pause_hold = digital(g_game[GamePause].handle);
                    continue;
                }
                if (i == GameJump && g_cal_jump_hold)
                {
                    g_cal_jump_hold = digital(g_game[GameJump].handle);
                    continue;
                }
                // A grip that grabbed from the gear cross, or holds Lara.
                if ((i == GameGrapple && (g_gear_grip_claim[0] ||
                                          pluck_claim[0] ||
                                          g_claim_grip[0] ||
                                          theatre_claim[0])) ||
                    (i == GameLockOn && (g_gear_grip_claim[1] ||
                                         pluck_claim[1] ||
                                         g_claim_grip[1] ||
                                         theatre_claim[1])))
                    continue;
                // God mode: the trigger of a hand at table-Lara (or one
                // pressed there and still held) neither interacts nor
                // fires -- she would draw her pistols and shoot. Left
                // trigger = Interact, right = Fire; left_handed swaps.
                if (i == GameInteract || i == GameFire)
                {
                    const int th = (i == GameInteract) != swap_triggers ? 0 : 1;
                    if (pluck_claim[th] || g_claim_trig[th])
                        continue;
                }
                // A hand on Lara's body (third person): its trigger and grip
                // are not game buttons while it is (user 2026-10-14). The
                // god hand's pick-up reads the grips itself and still works.
                // A press that began (or was held) on her stays hers after
                // the hand leaves her body: the action waits for a new
                // press, not the moment the hand comes out (user
                // 2026-10-14).
                {
                    static bool held_back[kGameButtons] = {};
                    const bool touch_button = i == GameGrapple ||
                        i == GameLockOn || i == GameInteract || i == GameFire;
                    if (touch_button)
                    {
                        const bool touching =
                            (i == GameGrapple && camera_hand_touching_lara(true)) ||
                            (i == GameLockOn && camera_hand_touching_lara(false)) ||
                            (i == GameInteract &&
                             camera_hand_touching_lara(!swap_triggers)) ||
                            (i == GameFire &&
                             camera_hand_touching_lara(swap_triggers));
                        const bool pressed = digital(
                            swap_triggers && i == GameFire
                                ? g_game[GameInteract].handle
                            : swap_triggers && i == GameInteract
                                ? g_game[GameFire].handle
                                : b.handle);
                        if (touching && pressed)
                            held_back[i] = true;
                        else if (!pressed)
                            held_back[i] = false;
                        if (touching || held_back[i])
                            continue;
                    }
                }
                // While Lara is held she neither jumps nor rolls.
                // On a palm she may jump and crouch (2026-10-04).
                if (camera_board_pluck_carried() &&
                    (i == GameJump || i == GameDive))
                    continue;
                // Right grip drives spatial gestures in immersive first person.
                // Sending its retail lock-on key outside a gesture zone can
                // end pistol combat even though the hand is nowhere near a holster.
                if (immersive_first_person && i == GameLockOn)
                    continue;
                // X (aim) drew weapons straight into retail combat, which
                // bypasses the hip-grip holster state: the guns then floated
                // at the hidden body's hands. Immersive play draws at the
                // holster instead; non-immersive keeps X.
                if (immersive_first_person && i == GameAim)
                    continue;
                // A grip that is steadying the long gun is not also the
                // retail grapple / lock-on key.
                if ((i == GameGrapple && (camera_two_hand_grip_claims(true) ||
                                          camera_lever_grip_claims(true))) ||
                    (i == GameLockOn && (camera_two_hand_grip_claims(false) ||
                                         camera_lever_grip_claims(false))))
                    continue;
                // On the mounted gun the trigger fires it (user 2026-12-13:
                // no button fired it -- no holstered gun is drawn there).
                if (immersive_first_person &&
                    i == GameFire && !camera_on_turret() &&
                    (!g_holster_drawn[0] && !g_holster_drawn[1] ||
                     grapple_state != 0))
                    continue;
                if (immersive_first_person &&
                    i == GameGrapple && g_holster_grip_consumed[0])
                    continue;
                bool on = digital(
                    swap_triggers && i == GameFire
                        ? g_game[GameInteract].handle
                    : swap_triggers && i == GameInteract
                        ? g_game[GameFire].handle
                        : b.handle);
                // Single pistols: each drawn pistol's own trigger fires.
                if (single_pistols_out && i == GameFire)
                    on = (left_trigger && g_holster_drawn[0] &&
                          !g_tuning_trigger_hold[0]) ||
                         (right_trigger && g_holster_drawn[1] &&
                          !g_tuning_trigger_hold[1]);
                // Excalibur: a swing attacks (user 2026-12-13).
                if (i == GameFire && immersive_first_person &&
                    camera_sword_swing_pulse())
                    on = true;
                if (b.out == KEY && on)
                {
                    // Underworld scheme: the buttons keep their physical
                    // names here (gestures read them), only the keys swap:
                    // left trigger locks on, right grip interacts. Not in
                    // binocular view, where G zooms.
                    int vk = b.vk;
                    if (underworld_scheme() && !binocular_view_now())
                    {
                        if (i == GameInteract)
                            vk = 'G';
                        else if (i == GameLockOn)
                            vk = 'E';
                    }
                    want[vk] = true;
                }
                else if (b.out == MOUSE_LEFT && on)
                {
                    want_mouse_left = true;
                    // The game's default for Fire is H and left mouse, but
                    // the mouse half can be missing from its saved bindings
                    // (2026-11-09: Input\5 was "163", and no gun fired). H
                    // is held too, except in binocular view, where H zooms.
                    if (!binocular_view_now())
                        want['H'] = true;
                }
            }

            if (immersive_first_person)
            {
                // A trigger whose hand holds a single-mode pistol fires it
                // instead of doing Action / precision aim.
                if (action_trigger && !g_tuning_trigger_hold[action_hold] &&
                    !(single_pistols_out && g_holster_drawn[action_hold]))
                {
                    // X and LT now use exactly the same held Z output. The
                    // game edge-detects Z as an accurate-aim toggle; sending
                    // another pulse on LT release toggled it straight back.
                    if (immersive_first_person &&
                        (g_holster_drawn[0] || g_holster_drawn[1]))
                        want['Z'] = true;
                    else if (grapple_state == 0)
                        want['E'] = true;
                }
                // Precision aim is a toggle on Z, and in first person it
                // barely shows: one stray trigger left Lara rooted with only
                // turning working (log 2026-10-04, camera mode 13 from 41.8
                // to 60 s). Pushing the left stick with the trigger released
                // toggles it off again.
                {
                    static ULONGLONG move_since = 0;
                    static ULONGLONG z_until = 0;
                    static ULONGLONG last_exit = 0;
                    const ULONGLONG t = GetTickCount64();
                    const bool moving = g_move_dir[0] || g_move_dir[1] ||
                                        g_move_dir[2] || g_move_dir[3];
                    if (moving && !action_trigger &&
                        camera_accurate_aim_active())
                    {
                        if (!move_since)
                            move_since = t;
                        if (t - move_since > 300 && t - last_exit > 1000)
                        {
                            z_until = t + 100;
                            last_exit = t;
                            log("controls: left stick while precision aim "
                                "was on -- precision aim toggled off");
                        }
                    }
                    else
                        move_since = 0;
                    if (t < z_until)
                        want['Z'] = true;
                }
                if (grapple_pull_pulse)
                    want['E'] = true;
                if (camera_first_person_secure_grip_pulse())
                    want['E'] = true; // grab secures a precarious catch
                if (camera_first_person_button_pulse())
                    want['E'] = true; // a hand pushed a button / pulled a lever
            }
            if (config().gesture_controls)
            {
                if (g_light_key_pulse)
                {
                    want[VK_DELETE] = true;
                    if (!g_reported_immersive_light)
                    {
                        g_reported_immersive_light = true;
                        log("controls: first immersive chest + left grip gesture "
                            "sent as personal light");
                    }
                }
            }
            if (g_binocular_cancel_until &&
                GetTickCount64() < g_binocular_cancel_until)
                want[VK_NEXT] = true;
            if (immersive_first_person)
            {
                if (g_binocular_key_pulse)
                    want[VK_NEXT] = true;
                const bool armed = g_holster_drawn[0] || g_holster_drawn[1];
                if (armed && camera_grapple_has_target())
                    g_grapple_target_seen_at = GetTickCount64();
                if (g_grapple_throw_pulse)
                {
                    // With a gun out, retail only throws the grapple at
                    // an enemy it has targeted (log 2026-10-04). With no
                    // target the gun is put away for the throw, so the hook
                    // flies as it does holstered, and drawn again below
                    // unless the hook latches onto something.
                    const ULONGLONG t = GetTickCount64();
                    g_grapple_key_from = t;
                    if (armed && t - g_grapple_target_seen_at > 400)
                    {
                        g_regrab_pending = true;
                        g_regrab_deployed = false;
                        g_regrab_drawn[0] = g_holster_drawn[0];
                        g_regrab_drawn[1] = g_holster_drawn[1];
                        g_regrab_kind = weapon_slot_kind(selected_weapon_slot());
                        g_regrab_hand = g_pistol_draw_hand;
                        g_regrab_since = t;
                        g_holster_drawn[0] = g_holster_drawn[1] = false;
                        g_pistol_draw_hand = -1;
                        g_pistol_drawn_at = 0;
                        reinterpret_cast<PFN_PlayerCombat>(
                            kPlayerInvEndCombatMode)();
                        g_grapple_key_from = t + 120;
                        log("controls: grapple thrown with a gun out and no "
                            "target -- gun holstered for the throw");
                    }
                    g_grapple_key_until = g_grapple_key_from + 150;
                }
                {
                    const ULONGLONG t = GetTickCount64();
                    if (t >= g_grapple_key_from && t < g_grapple_key_until)
                        want['Q'] = true;
                }
                if (g_regrab_pending)
                {
                    const ULONGLONG t = GetTickCount64();
                    const int hook = camera_first_person_grapple_state();
                    if (g_holster_drawn[0] || g_holster_drawn[1])
                        g_regrab_pending = false; // drawn by hand meanwhile
                    else if (hook == 2)
                    {
                        g_regrab_pending = false;
                        log("controls: grapple latched on -- guns stay "
                            "holstered");
                    }
                    else if (hook == 1)
                        g_regrab_deployed = true;
                    else if ((g_regrab_deployed && t - g_regrab_since > 300) ||
                             t - g_regrab_since > 2500)
                    {
                        g_regrab_pending = false;
                        bool allowed = false;
                        __try
                        {
                            allowed = reinterpret_cast<PFN_CombatAllowed>(
                                kPlayerCombatAllowed)();
                        }
                        __except(EXCEPTION_EXECUTE_HANDLER)
                        {
                            allowed = false;
                        }
                        if (allowed)
                        {
                            const int kind = g_regrab_kind == WeaponLong
                                ? WeaponLong : WeaponPistols;
                            select_weapon_kind(kind, false);
                            // The grapple left the requested slot (+0x3E5)
                            // on the pistols, so retail swapped the long gun
                            // back to them (user, 2026-10-04).
                            const int slot = find_weapon_slot(kind);
                            __try
                            {
                                unsigned char* pd =
                                    *reinterpret_cast<unsigned char**>(
                                        kPlayerDataPointer);
                                if (pd && slot >= 0)
                                    pd[0x3E5] =
                                        static_cast<unsigned char>(slot);
                            }
                            __except(EXCEPTION_EXECUTE_HANDLER)
                            {
                            }
                            g_holster_drawn[0] = g_regrab_drawn[0];
                            g_holster_drawn[1] = g_regrab_drawn[1];
                            g_pistol_draw_hand = g_regrab_hand;
                            g_pistol_drawn_at = t;
                            reinterpret_cast<PFN_PlayerCombat>(
                                kPlayerInvEnterIndicatorMode)();
                        }
                        log("controls: grapple caught nothing -- %s",
                            allowed ? "guns drawn again"
                                    : "combat not allowed, guns stay away");
                    }
                }
                if (g_grenade_throw_pulse)
                    want['K'] = true;
                if (g_medipack_pulse)
                    want[VK_HOME] = true;
            }
            if (g_gear_pulse_key && gear_now < g_gear_pulse_until)
                want[g_gear_pulse_key] = true;
            g_binocular_key_pulse = false;
            g_grapple_throw_pulse = false;
            g_grenade_throw_pulse = false;
            g_medipack_pulse = false;
            g_light_key_pulse = false;
        }

        float x = 0.0f, y = 0.0f;
        if (menu)
        {
            // A grip held while leaving a menu must be released before it
            // can start the chest light gesture in gameplay.
            g_light_key_pulse = false;
            analog(g_move, &x, &y);
            g_nav_dir[0] = latch(g_nav_dir[0],  y, 0.6f, 0.35f);
            g_nav_dir[1] = latch(g_nav_dir[1], -x, 0.6f, 0.35f);
            g_nav_dir[2] = latch(g_nav_dir[2], -y, 0.6f, 0.35f);
            g_nav_dir[3] = latch(g_nav_dir[3],  x, 0.6f, 0.35f);
            const WORD keys[4] = { VK_UP, VK_LEFT, VK_DOWN, VK_RIGHT };
            for (int i = 0; i < 4; ++i)
                if (g_nav_dir[i])
                    want[keys[i]] = true;

            // Reuse the normal gameplay bindings so shipped or cached SteamVR
            // layouts work in menus without a separately bound action set.
            const bool nav = g_nav_dir[0] || g_nav_dir[1] || g_nav_dir[2] ||
                g_nav_dir[3] || digital(g_game[GameJump].handle);
            const bool pointing = menu_pointer_update(nav);
            if (digital(g_game[GameJump].handle) ||
                (!pointing && digital(g_game[GameFire].handle)))
                want[VK_RETURN] = true;
            if (digital(g_game[GameDive].handle) ||
                digital(g_game[GamePause].handle))
                want[VK_ESCAPE] = true;
            if (g_menu_back_until &&
                (int)(g_menu_back_until - GetTickCount()) > 0)
                want[VK_ESCAPE] = true;
            // Holster setup chosen in the pause menu: back out of it (Esc
            // held 100 ms every 450 ms) so placement starts in gameplay.
            // Hand calibration backs out the same way.
            if (tune_gear_tuning_menu_pending() ||
                vr_hand_calibration_menu_pending())
            {
                const ULONGLONG t = GetTickCount64();
                if (!g_menu_request_at)
                    g_menu_request_at = t;
                const ULONGLONG since = t - g_menu_request_at;
                if (since > 6000)
                {
                    tune_gear_tuning_clear_menu_request();
                    vr_hand_calibration_clear_menu_request();
                    g_menu_request_at = 0;
                    log("controls: holster setup / hand calibration dropped "
                        "(menu did not close)");
                }
                else if (since > 200 && (since - 200) % 450 < 100)
                    want[VK_ESCAPE] = true;
            }
            for (bool& d : g_stick_dir) d = false;
            for (bool& d : g_move_dir) d = false;
            g_fast_shimmy = FastShimmyState{};
            g_fast_climb = FastShimmyState{};
            g_vine_look_side = 0;
            g_first_person_jump_held = false;
            g_mouse_rem[0] = g_mouse_rem[1] = 0.0f;
        }
        else
        {
            menu_pointer_release();
            // The next menu opens with the laser on; a trigger already
            // held then is no click.
            g_menu_pointer_paused = false;
            g_menu_pointer_fade = 1.0f;
            g_menu_pointer_last[0] = -1.0f;
            g_menu_trigger_was[0] = g_menu_trigger_was[1] = true;
            g_first_person_jump_held = digital(g_game[GameJump].handle);
            analog(g_move, &x, &y);
            g_move_raw[0] = x;
            g_move_raw[1] = y;
            g_stick_dir[0] = latch(g_stick_dir[0],  y, 0.45f, 0.30f);
            g_stick_dir[1] = latch(g_stick_dir[1], -x, 0.45f, 0.30f);
            g_stick_dir[2] = latch(g_stick_dir[2], -y, 0.45f, 0.30f);
            g_stick_dir[3] = latch(g_stick_dir[3],  x, 0.45f, 0.30f);
            for (int i = 0; i < 4; ++i)
                g_move_dir[i] = g_stick_dir[i];
            float ledge_pull = 0.0f;
            float ledge_pull_up = 0.0f;
            HandholdPullSample hand_pulls[2]{};
            const bool pulling_handhold = handhold_active &&
                camera_first_person_ledge_pull(&ledge_pull,
                                               &ledge_pull_up,
                                               hand_pulls);
            if (pulling_handhold && vine_climbing)
            {
                g_fast_shimmy = FastShimmyState{};
                g_vine_look_side = 0;
                // 2026-10-05: a pull up or down that drifts sideways no
                // longer adds a sideways move (on a chain that turned Lara
                // round it): sideways counts only when it clearly
                // dominates. The vertical pull wins otherwise.
                {
                    int drive = -1;
                    for (int h = 0; h < 2; ++h)
                        if (hand_pulls[h].grip_serial &&
                            ledge_pull_up != 0.0f &&
                            hand_pulls[h].up_metres == ledge_pull_up)
                            drive = h;
                    if (drive >= 0)
                    {
                        const unsigned serial = hand_pulls[drive].grip_serial;
                        if (serial != g_vine_lock_serial)
                        {
                            g_vine_lock_serial = serial;
                            g_vine_lock_dir = 0;
                            g_vine_lock_reported = false;
                        }
                        if (g_vine_lock_dir == 0 &&
                            fabsf(ledge_pull_up) >= 0.12f)
                            g_vine_lock_dir = ledge_pull_up > 0.0f ? 1 : -1;
                        if (g_vine_lock_dir != 0 &&
                            ledge_pull_up * g_vine_lock_dir < 0.0f)
                        {
                            if (!g_vine_lock_reported &&
                                fabsf(ledge_pull_up) >= 0.12f)
                            {
                                g_vine_lock_reported = true;
                                log("controls: vine grip locked %s; its "
                                    "%+.2f m the other way is ignored",
                                    g_vine_lock_dir > 0 ? "up" : "down",
                                    ledge_pull_up);
                            }
                            ledge_pull_up = 0.0f;
                        }
                    }
                }
                if (fabsf(ledge_pull) < 1.3f * fabsf(ledge_pull_up))
                    ledge_pull = 0.0f;
                // On an attached vine, ladder or vertical pole, the latest
                // anchored hand drives the retail up/down climbing keys.
                // Sideways pull uses the same hand gesture as ledge shimmy.
                // A free hand can reach for the next hold. The stick resumes
                // as soon as both hands release.
                g_vine_pull_up = latch(g_vine_pull_up,
                                       ledge_pull_up, 0.12f, 0.04f);
                g_vine_pull_down = latch(g_vine_pull_down,
                                         -ledge_pull_up, 0.12f, 0.04f);
                g_vine_pull_left = latch(g_vine_pull_left,
                                         -ledge_pull, 0.10f, 0.04f);
                g_vine_pull_right = latch(g_vine_pull_right,
                                          ledge_pull, 0.10f, 0.04f);
                int pulled = int(g_vine_pull_up) - int(g_vine_pull_down);
                const DWORD now_ms = GetTickCount();
                if (pulled != 0)
                {
                    g_vine_stroke_dir = pulled;
                    g_vine_stroke_until = now_ms + kVineStrokeMs;
                }
                else if (g_vine_stroke_dir != 0 &&
                         (int)(g_vine_stroke_until - now_ms) > 0)
                    pulled = g_vine_stroke_dir;
                else
                    g_vine_stroke_dir = 0;
                int climb = climb_hand_over_hand(hand_pulls, pulled);
                // Physical ladder climbing: the view follows the hand and
                // Lara's own climb is asked for only to catch the view up.
                int ladder_dir = 0;
                if (camera_first_person_ladder_drive(&ladder_dir))
                {
                    climb = ladder_dir;
                    g_fast_climb = FastShimmyState{};
                    g_vine_pull_left = false;
                    g_vine_pull_right = false;
                }
                g_move_dir[0] = climb > 0;
                g_move_dir[2] = climb < 0;
                g_move_dir[1] = g_vine_pull_left;
                g_move_dir[3] = g_vine_pull_right;
                // Hold Action (fast traversal) while hands alternate, only
                // where the game allows it.
                if (g_fast_climb.active &&
                    (fast_traversal_flags() & 1u) != 0)
                    want['E'] = true;
                const int direction = climb;
                if (direction != g_last_vine_pull_dir &&
                    g_vine_pull_reports < 128)
                {
                    log("controls: vertical hand pull %+.2f m -> %s",
                        ledge_pull_up, direction > 0 ? "up" :
                        direction < 0 ? "down" : "stop");
                    ++g_vine_pull_reports;
                }
                g_last_vine_pull_dir = direction;
                const int side = int(g_vine_pull_right) -
                                 int(g_vine_pull_left);
                if (side != g_last_vine_pull_side &&
                    g_vine_pull_reports < 128)
                {
                    log("controls: vertical hold lateral pull %+.2f m -> %s",
                        ledge_pull, side > 0 ? "right" :
                        side < 0 ? "left" : "stop");
                    ++g_vine_pull_reports;
                }
                g_last_vine_pull_side = side;
                g_last_ledge_pull_dir = 0;
                g_last_ledge_pull_up = false;
                g_ledge_pull_left = false;
                g_ledge_pull_right = false;
                g_ledge_pull_up = false;
            }
            else if (pulling_handhold && (ledge_hanging || bar_hanging))
            {
                g_fast_climb = FastShimmyState{};
                g_vine_look_side = 0;
                g_vine_pull_up = false;
                g_vine_pull_down = false;
                g_vine_pull_left = false;
                g_vine_pull_right = false;
                g_last_vine_pull_dir = 0;
                g_last_vine_pull_side = 0;
                // A held hand stays at its world anchor. Pulling the
                // controller to the left moves Lara to the right (and vice
                // versa). The game's own A/D shimmy keeps ledge collision,
                // corners and animation authoritative. Hysteresis prevents
                // key chatter as the body catches up to the anchor.
                g_ledge_pull_left = latch(g_ledge_pull_left,
                                          -ledge_pull, 0.10f, 0.04f);
                g_ledge_pull_right = latch(g_ledge_pull_right,
                                           ledge_pull, 0.10f, 0.04f);
                // Both anchored hands pulling down request Up plus the
                // controller A/jump action (Space in the game's keyboard
                // path). On a bar, the left stick's forward/back input must
                // remain available for the separate swing action.
                g_ledge_pull_up = ledge_hanging &&
                    fabsf(ledge_pull) < 0.15f &&
                    latch(g_ledge_pull_up, ledge_pull_up, 0.22f, 0.08f);
                // Physical ledge hanging: the view follows the hand and
                // the shimmy / climb keys only catch Lara up with it.
                int ledge_lateral = 0;
                bool ledge_up = false;
                // The keys now come from the hands' pulls (user 2026-12-13:
                // "the shimmy direction should be on which way the hands
                // are pulling", pull-up a two-hand pull down); the view
                // still follows the gripping hand. The view-offset drive
                // got stuck after hand swaps and climbed by itself.
                // 2026-12-13 (second pass, "like Vertigo or Boneworks"):
                // the view hangs from the hands; Lara is sent only the way
                // the hands pull (camera_head ledge drive).
                const bool ledge_drive = ledge_hanging && !bar_hanging &&
                    camera_first_person_ledge_drive(&ledge_lateral,
                                                    &ledge_up);
                if (ledge_drive)
                {
                    g_ledge_pull_up = ledge_up;
                    g_ledge_pull_left = ledge_lateral < 0;
                    g_ledge_pull_right = ledge_lateral > 0;
                    if (ledge_lateral != 0)
                        g_ledge_hand_keys_at = GetTickCount();
                    // Far behind the view: retail's fast shimmy (Action).
                    if (ledge_lateral != 0 && !ledge_up &&
                        camera_first_person_ledge_fast() &&
                        (fast_traversal_flags() & 1u) != 0)
                        want['E'] = true;
                }
                g_move_dir[0] = bar_hanging
                    ? g_stick_dir[0] : g_ledge_pull_up;
                g_move_dir[2] = bar_hanging && g_stick_dir[2];
                g_move_dir[1] = !g_ledge_pull_up && g_ledge_pull_left;
                g_move_dir[3] = !g_ledge_pull_up && g_ledge_pull_right;
                if (ledge_hanging && g_ledge_pull_up &&
                    !g_last_ledge_pull_up)
                {
                    g_ledge_pull_requested_at = GetTickCount();
                    g_ledge_jump_until = GetTickCount() + 100;
                }
                if (g_ledge_pull_up &&
                    (int)(g_ledge_jump_until - GetTickCount()) > 0)
                    want[VK_SPACE] = true;
                if (g_ledge_pull_up != g_last_ledge_pull_up &&
                    g_ledge_pull_reports < 128)
                {
                    log("controls: ledge vertical pull %+.2f m -> %s",
                        ledge_pull_up,
                        g_ledge_pull_up ? "climb Up+Jump" : "stop");
                    ++g_ledge_pull_reports;
                }
                g_last_ledge_pull_up = g_ledge_pull_up;
                int direction = g_ledge_pull_up ? 0 :
                    int(g_move_dir[3]) - int(g_move_dir[1]);
                if (!g_ledge_pull_up && !ledge_drive)
                {
                    direction = hand_over_hand(hand_pulls, direction,
                                               bar_hanging);
                    g_move_dir[1] = direction < 0;
                    g_move_dir[3] = direction > 0;
                    g_ledge_hand_keys_at = ledge_hanging && direction != 0
                        ? GetTickCount() : g_ledge_hand_keys_at;
                    // Hold Action (the game's LT fast-traversal button)
                    // while hands alternate.
                    if (g_fast_shimmy.active)
                        want['E'] = true;
                }
                else
                    g_fast_shimmy = FastShimmyState{};
                if (direction != g_last_ledge_pull_dir &&
                    g_ledge_pull_reports < 128)
                {
                    log("controls: %s pull %+.2f m -> %s",
                        bar_hanging ? "swing bar" : "ledge",
                        ledge_pull, direction < 0 ? "left" :
                        direction > 0 ? "right" : "stop");
                    ++g_ledge_pull_reports;
                }
                g_last_ledge_pull_dir = direction;
            }
            else
            {
                g_fast_shimmy = FastShimmyState{};
                // Physical ladder with both hands off: Lara still catches
                // up with the view (which holds still meanwhile) unless the
                // stick is used.
                bool climb_carried = false;
                {
                    const bool stick_idle = !g_move_dir[0] &&
                        !g_move_dir[1] && !g_move_dir[2] && !g_move_dir[3];
                    int ladder_dir = 0, ledge_lateral = 0;
                    bool ledge_up = false;
                    if (stick_idle && vine_climbing &&
                        camera_first_person_ladder_drive(&ladder_dir) &&
                        ladder_dir != 0)
                    {
                        g_move_dir[0] = ladder_dir > 0;
                        g_move_dir[2] = ladder_dir < 0;
                        climb_carried = true;
                    }
                    else if (stick_idle && ledge_hanging &&
                             camera_first_person_ledge_drive(&ledge_lateral,
                                                             &ledge_up) &&
                             ledge_lateral != 0)
                    {
                        g_move_dir[1] = ledge_lateral < 0;
                        g_move_dir[3] = ledge_lateral > 0;
                        climb_carried = true;
                        g_ledge_hand_keys_at = GetTickCount();
                    }
                }
                // A vertical climb keeps its direction through the moment
                // both hands are off (hand swap); otherwise it is reset.
                if (vine_climbing && !climb_carried)
                {
                    HandholdPullSample none[2]{};
                    const int climb = climb_hand_over_hand(none, 0);
                    if (climb != 0 && !g_move_dir[0] && !g_move_dir[2] &&
                        !g_move_dir[1] && !g_move_dir[3])
                    {
                        g_move_dir[0] = climb > 0;
                        g_move_dir[2] = climb < 0;
                        climb_carried = true;
                    }
                }
                else
                    g_fast_climb = FastShimmyState{};
                g_last_ledge_pull_dir = 0;
                g_last_ledge_pull_up = false;
                g_ledge_pull_left = false;
                g_ledge_pull_right = false;
                g_ledge_pull_up = false;
                g_vine_pull_up = false;
                g_vine_pull_down = false;
                g_vine_pull_left = false;
                g_vine_pull_right = false;
                g_last_vine_pull_dir = 0;
                g_last_vine_pull_side = 0;
                // Only a forward stick on an unheld vertical handhold is
                // redirected. Direct left/right stick input, backward input,
                // attached jumps and controller hand pulls retain their
                // existing retail bindings.
                if (vine_climbing && !g_first_person_jump_held &&
                    !climb_carried && !camera_first_person_free_pole())
                {
                    float look = 0.0f;
                    int side = 0;
                    if (camera_first_person_vine_look_angle(&look))
                    {
                        const float absolute = fabsf(look);
                        const int sign = look < 0.0f ? -1 : 1;
                        // Enter at 30 degrees so a short right-stick turn
                        // reaches the side sector; stay there down to 20.
                        // Beyond 135 degrees is a backward view.
                        if (absolute < 2.35619449f &&
                            (absolute >= 0.52359878f ||
                             (sign == g_vine_look_side &&
                              absolute >= 0.34906585f)))
                            side = sign;
                        if (side != g_vine_look_side &&
                            g_vine_look_reports < 64)
                        {
                            log("controls: vine view %+.1f deg -> forward %s (%s)",
                                look * 57.2957795f,
                                side < 0 ? "left" :
                                side > 0 ? "right" : "up",
                                side < 0 ? "D" : side > 0 ? "A" : "W");
                            ++g_vine_look_reports;
                        }
                    }
                    g_vine_look_side = side;
                    if (g_move_dir[0] &&
                        !g_move_dir[1] && !g_move_dir[3] && side != 0)
                    {
                        g_move_dir[0] = false;
                        // Vine lateral keys are reversed relative to the
                        // avatar's view: the prior build sent D for a
                        // rightward look and the headset test moved left.
                        g_move_dir[side < 0 ? 3 : 1] = true;
                    }
                }
                else
                    g_vine_look_side = 0;
            }
            // Holding a crate with the view locked to it, the turn stick has
            // nothing to turn: it moves the crate sideways, as the move
            // stick's left / right does (user report 2026-12-26). It counts
            // from the stick's first rest, so a turn still held at the grab
            // is not a push.
            {
                static bool armed = false;
                static int side = 0;
                float turn_x = 0.0f, turn_y = 0.0f;
                if (!camera_first_person_push_locked())
                {
                    armed = false;
                    side = 0;
                }
                else
                {
                    analog(g_look, &turn_x, &turn_y);
                    if (fabsf(turn_x) < 0.3f)
                    {
                        armed = true;
                        side = 0;
                    }
                    else if (armed && fabsf(turn_x) > 0.5f)
                    {
                        const int next = turn_x > 0.0f ? 1 : -1;
                        if (side != next)
                            log("controls: turn stick %s -> crate sideways",
                                next > 0 ? "right" : "left");
                        side = next;
                    }
                    if (side && !g_move_dir[0] && !g_move_dir[1] &&
                        !g_move_dir[2] && !g_move_dir[3])
                        g_move_dir[side > 0 ? 3 : 1] = true;
                }
            }
            // Forklift tank sticks (user 2026-12-13): with a hand on a
            // stick they drive, unless the thumbstick is pushed.
            {
                unsigned fork = 0;
                if (!g_move_dir[0] && !g_move_dir[1] && !g_move_dir[2] &&
                    !g_move_dir[3] && (camera_forklift_keys(&fork) ||
                                       camera_turret_keys(&fork)))
                    for (int k = 0; k < 4; ++k)
                        g_move_dir[k] = (fork & (1u << k)) != 0;
            }
            const unsigned move_mask =
                (g_move_dir[0] ? 1u : 0u) |
                (g_move_dir[1] ? 2u : 0u) |
                (g_move_dir[2] ? 4u : 0u) |
                (g_move_dir[3] ? 8u : 0u);
            // Keep directional transitions in the headset log long enough to
            // diagnose backward/strafe travel after extended forward play.
            if (move_mask != g_last_move_mask && g_move_reports < 256)
            {
                log("controls: movement (stick %.2f, %.2f%s) -> %s%s%s%s",
                    x, y, pulling_handhold ? ", hand pull" : "",
                    g_move_dir[0] ? "W" : "",
                    g_move_dir[1] ? "A" : "",
                    g_move_dir[2] ? "S" : "",
                    g_move_dir[3] ? "D" : "");
                ++g_move_reports;
            }
            g_last_move_mask = move_mask;
            // Lara held in board mode: she does not walk (on a palm she
            // may).
            if (camera_board_pluck_carried())
                for (bool& d : g_move_dir)
                    d = false;
            // Binocular view: the left stick zooms instead of moving (the
            // PC zoom keys are H in / G out, beside the mouse wheel).
            {
                static int zoom_was = 0;
                int zoom = 0;
                if (hud_binocular_view_active())
                {
                    zoom = g_move_raw[1] >= 0.5f ? 1
                         : g_move_raw[1] <= -0.5f ? -1 : 0;
                    for (bool& d : g_move_dir)
                        d = false;
                    if (zoom > 0)
                        want['H'] = true;
                    else if (zoom < 0)
                        want['G'] = true;
                }
                if (zoom != zoom_was)
                {
                    static unsigned reports = 0;
                    if (reports++ < 32)
                        log("controls: binocular zoom %s", zoom > 0
                            ? "in (H)" : zoom < 0 ? "out (G)" : "stop");
                    zoom_was = zoom;
                }
            }
            {
                // Open while the left stick is held in (after 150 ms, so a
                // click or the recentre double click does not flash it);
                // pushing the stick picks; letting go closes. One pick per
                // hold.
                const bool enabled = radial_gear_menu_enabled();
                const bool button = enabled &&
                    digital(kLogicalStickHeld + 1);
                const ULONGLONG t = GetTickCount64();
                const float mx = g_move_raw[0], my = g_move_raw[1];
                const float reach = mx * mx + my * my;
                static ULONGLONG held_since = 0;
                static bool picked = false;
                const auto close_menu = [&](const char* why)
                {
                    g_radial_open = false;
                    g_radial_wait_centre = true;
                    log("controls: radial gear menu closed (%s)", why);
                };
                if (button && !g_radial_button_was)
                {
                    held_since = t;
                    picked = false;
                }
                g_radial_button_was = button;
                if (button && !g_radial_open && !picked &&
                    t - held_since >= 150)
                {
                    g_radial_open = true;
                    g_radial_open_at = t;
                    vr_input_handhold_haptic(true);
                    log("controls: radial gear menu open -- hold the left "
                        "stick in and push it: up medipack, right "
                        "binoculars, down weapon, left light");
                }
                if (g_radial_open && !button)
                    close_menu(enabled ? "stick released"
                                       : "gear menu off here");
                if (g_radial_open)
                {
                    camera_show_retail_gear_cross();
                    if (reach >= 0.7f * 0.7f)
                    {
                        // Order as kGearKeys: up, right, down, left.
                        const int item = fabsf(mx) > fabsf(my)
                            ? (mx > 0.0f ? 1 : 3) : (my > 0.0f ? 0 : 2);
                        g_radial_key = kGearKeys[item];
                        g_radial_key_until = t + 120;
                        vr_input_handhold_haptic(true);
                        log("controls: radial gear menu -- %s",
                            kGearNames[item]);
                        picked = true;
                        close_menu("picked");
                    }
                }
                // Held in, the stick is for the menu, not for walking --
                // from the press, not only once the menu shows.
                if (button)
                    for (bool& d : g_move_dir)
                        d = false;
                if (g_radial_wait_centre && !g_radial_open &&
                    reach < 0.3f * 0.3f)
                    g_radial_wait_centre = false;
                if (g_radial_open || g_radial_wait_centre)
                    for (bool& d : g_move_dir)
                        d = false;
                if (g_radial_key && t < g_radial_key_until)
                    want[g_radial_key] = true;
            }
            const WORD keys[4] = { 'W', 'A', 'S', 'D' };
            for (int i = 0; i < 4; ++i)
                if (g_move_dir[i])
                    want[keys[i]] = true;
            // Vine climb log: each held stretch of up or down, how long and
            // how far Lara actually moved (user 2026-10-11: pulls that
            // "didn't work").
            {
                const int dir = vine_climbing
                    ? (g_move_dir[0] ? 1 : g_move_dir[2] ? -1 : 0) : 0;
                if (dir != g_vine_key_dir)
                {
                    float height = 0.0f;
                    const bool have = camera_first_person_lara_height(&height);
                    if (g_vine_key_dir != 0 && have &&
                        g_vine_key_reports < 200)
                    {
                        ++g_vine_key_reports;
                        log("controls: vine stroke %s held %u ms -> Lara "
                            "moved %+.2f m", g_vine_key_dir > 0 ? "up"
                                                               : "down",
                            (unsigned)(GetTickCount() - g_vine_key_at),
                            height - g_vine_key_height);
                    }
                    g_vine_key_dir = dir;
                    g_vine_key_at = GetTickCount();
                    g_vine_key_height = have ? height : 0.0f;
                }
            }
            // Roomscale walk: Lara walks to the player's real position with
            // the game's own walk (never while the stick moves her).
            if (!(g_move_dir[0] || g_move_dir[1] || g_move_dir[2] ||
                  g_move_dir[3]))
            {
                bool room[4] = { false, false, false, false };
                if (camera_roomscale_walk_keys(room))
                {
                    for (int i = 0; i < 4; ++i)
                        if (room[i])
                            want[keys[i]] = true;
                    want[config().walk_vk] = true;
                }
            }
            // Analog walk: a light push holds the game's Walk key.
            {
                static int pace_was = 0;   // 0 still, 1 walk, 2 run
                int pace = 0;
                // Only for the stick on the ground: a vine, ledge or bar
                // hand pull sends the keys with the stick at rest, and the
                // held Walk key stopped Lara climbing a vine at all (user
                // 2026-10-11: ten pulls, no climb; log: "stick walk" with
                // every pull).
                const bool stick_moving = g_stick_dir[0] || g_stick_dir[1] ||
                                          g_stick_dir[2] || g_stick_dir[3];
                if (stick_moving && !vine_climbing && !ledge_hanging &&
                    !bar_hanging &&
                    (g_move_dir[0] || g_move_dir[1] || g_move_dir[2] ||
                     g_move_dir[3]))
                {
                    const float push = sqrtf(g_move_raw[0] * g_move_raw[0] +
                                             g_move_raw[1] * g_move_raw[1]);
                    pace = config().stick_walk &&
                           push < config().stick_walk_threshold ? 1 : 2;
                    if (pace == 1)
                        want[config().walk_vk] = true;
                }
                if (pace != pace_was && pace != 0)
                {
                    static unsigned reports = 0;
                    if (reports++ < 40)
                        log("controls: stick %s%s", pace == 1 ? "walk"
                            : "run", pace == 1 ? (config().walk_vk == 0xA2
                                ? " (Left Ctrl held)" : " (Left Shift held)")
                                : "");
                }
                pace_was = pace;
            }
            for (bool& d : g_nav_dir) d = false;

            // The look stick as a mouse: pixels per second at full
            // deflection, integrated with the remainder carried so slow
            // movements are not lost to rounding.
            analog(g_look, &x, &y);
            // Control scheme "controller": the right stick runs the seat.
            // Board: y zooms, x turns, click-drag y = seat height, x = world
            // scale (both schemes). Shoulder:
            // y zooms, click-drag is the height. Classic: y pitches, click-
            // drag zooms. While the stick is in (and 200 ms after, its release
            // spring) it neither turns nor pitches. Saved once it is centred.
            {
                const int view = camera_third_person_mode();
                const bool seat_stick = config().control_scheme != 1 &&
                    tp_gameplay && !camera_view_first_person() &&
                    view >= 0 && view <= 2;
                static ULONGLONG r3_down_at = 0;
                const ULONGLONG t = GetTickCount64();
                const bool r3 = xr_input_button(1, XrButtonStick);
                if (r3)
                    r3_down_at = t;
                float height_in = 0.0f, zoom_in = 0.0f, scale_in = 0.0f;
                if (seat_stick && r3 && g_seat_drag)
                {
                    if (view == 2)
                    {
                        // Both schemes, as the Underworld port (the
                        // controller scheme's own up/down scale merged in,
                        // user 2026-11-24): clicked and pushed, up/down =
                        // seat height (up = higher), left/right = world
                        // scale (right = Lara smaller, the world bigger).
                        // x does not turn the board (zeroed below while the
                        // stick is in).
                        height_in = board_stick_axis(y, 0.2f);
                        scale_in = board_stick_axis(x, 0.2f);
                    }
                    else if (view == 1)
                        height_in = board_stick_axis(y, 0.2f);
                    else
                        zoom_in = board_stick_axis(y, 0.2f);
                }
                else if (seat_stick && view != 0 && t - r3_down_at > 200)
                    zoom_in = board_stick_axis(y, 0.2f);
                if (seat_stick && (r3 || t - r3_down_at <= 200))
                {
                    y = 0.0f;
                    x = 0.0f;
                }
                else if (seat_stick && view != 0)
                    y = 0.0f;
                // Round table, any scheme (user 2026-12-22: wanted the
                // right stick to zoom there, as in Anniversary): up/down
                // zooms, which on the fixed table scales the world.
                if (!seat_stick && tp_gameplay && view == 2 &&
                    !camera_view_first_person() &&
                    camera_round_table_active())
                {
                    zoom_in = board_stick_axis(y, 0.2f);
                    y = 0.0f;
                }
                camera_view_stick(height_in, zoom_in, scale_in, dt);
            }
            if ((camera_first_person_active() ||
                 camera_board_owns_heading()) && fabsf(x) < 0.05f)
            {
                const float pad = gamepad_right_stick_x();
                if (pad != 0.0f)
                    x = fmaxf(-1.0f, fminf(1.0f, pad));
            }
            // Third person: the look stick orbits the camera, so the
            // camera speed multiplier applies to it too.
            const float speed = tune_look_speed() *
                (tp_gameplay && !camera_view_first_person()
                     ? config().camera_speed : 1.0f);
            // Turn diagnostic (user 2026-10-12: no turning in first person
            // without immersive controls): what the stick reads and where
            // the first-person turn goes, every 2 s while it is pushed.
            {
                static ULONGLONG at = 0;
                static unsigned reports = 0;
                const ULONGLONG t = GetTickCount64();
                if (fabsf(x) > 0.3f && t - at > 2000 && reports < 30)
                {
                    at = t;
                    ++reports;
                    log("controls: look stick x %+.2f y %+.2f -> %s, first-"
                        "person turn %.1f deg", x, y,
                        camera_first_person_active() ? "first-person turn"
                                                     : "mouse",
                        g_first_person_turn * 57.2957795f);
                }
            }
            // The board view with its own heading turns the same way
            // (camera_head reads the turn as a delta).
            if (camera_first_person_active() || camera_board_owns_heading())
            {
                // Independent first-person heading. Letting the third-person
                // camera own yaw made strafing and jumps swing the headset.
                // One full stick gives smooth_turn_speed degrees/second
                // (120 by default), with the existing fine-control dead
                // zone and response curve.
                if (config().invert_turn)
                    x = -x;
                if (camera_first_person_push_locked())
                    g_snap_turn_armed = false; // no turn left over on release
                else if (config().snap_turn)
                {
                    // One step per push past 0.6, re-armed under 0.3.
                    if (g_snap_turn_armed && fabsf(x) >= 0.6f)
                    {
                        const float step = config().snap_turn_degrees *
                                           0.0174532925f;
                        g_first_person_turn -= x > 0.0f ? step : -step;
                        g_snap_turn_armed = false;
                    }
                    else if (fabsf(x) < 0.3f)
                        g_snap_turn_armed = true;
                }
                else
                    g_first_person_turn -= shape(x) *
                        config().smooth_turn_speed * 0.0174532925f * dt;
                g_mouse_rem[0] = 0.0f;
            }
            else
                g_mouse_rem[0] += shape(x) * speed * dt;
            if (config().look_vertical)
                g_mouse_rem[1] -= shape(y) * speed * dt;
            const LONG dx = (LONG)g_mouse_rem[0];
            const LONG dy = (LONG)g_mouse_rem[1];
            g_mouse_rem[0] -= (float)dx;
            g_mouse_rem[1] -= (float)dy;
            if (dx || dy)
            {
                send_mouse(MOUSEEVENTF_MOVE, dx, dy);
                note_output("mouse movement");
            }
        }

        // The two-hand pull begins retail LedgeClimb, but its grip-based W
        // stops as soon as the hang state releases. Carry only Up through
        // that specific animation; do not repeat Jump or push after landing.
        const bool ledge_climb = immersive_first_person && !menu &&
            camera_first_person_ledge_climbing();
        const DWORD input_ticks = GetTickCount();
        if (!immersive_first_person || menu)
        {
            g_ledge_pull_requested_at = 0;
            g_ledge_climb_followthrough = false;
        }
        else if (ledge_climb)
        {
            if (!g_ledge_climb_followthrough &&
                g_ledge_pull_requested_at &&
                input_ticks - g_ledge_pull_requested_at <= 1000)
            {
                g_ledge_climb_followthrough = true;
                log("controls: two-hand pull entered LedgeClimb; "
                    "holding Up through the mantle");
            }
            if (g_ledge_climb_followthrough)
            {
                if (want['S'])
                {
                    g_ledge_climb_followthrough = false;
                    g_ledge_pull_requested_at = 0;
                    log("controls: ledge climb follow-through cancelled "
                        "by backward input");
                }
                else
                    want['W'] = true;
            }
        }
        else if (g_ledge_climb_followthrough)
        {
            g_ledge_climb_followthrough = false;
            g_ledge_pull_requested_at = 0;
            log("controls: ledge climb follow-through ended at state exit");
        }
        else if (!ledge_hanging && g_ledge_pull_requested_at &&
                 input_ticks - g_ledge_pull_requested_at > 1000)
            g_ledge_pull_requested_at = 0;

        // Physical crouch holds the crouch key (F, the "dive" action: a
        // crouch when standing, a roll when running -- so it only starts
        // with the move stick near centre). Hysteresis 0.35 / 0.25 m below
        // the height first person started at. The camera takes the deeper
        // of the real and animated crouch, so pressing the button as well
        // does not double the drop. If retail treats crouch as a toggle
        // and she stays down after standing up, one pulse stands her up.
        {
            const float scale = tune_world_scale();
            const float head_drop =
                scale > 0.0f ? vr_head_drop() / scale : 0.0f;
            const bool eligible = config().physical_crouch &&
                immersive_first_person && !menu &&
                camera_first_person_grounded();
            // After a setup the crouch counts from where the head was then,
            // and from higher as soon as the head comes up.
            if (g_crouch_after_setup && eligible)
            {
                g_crouch_after_setup = false;
                g_crouch_base = fmaxf(head_drop, 0.0f);
                if (g_crouch_base > 0.05f)
                    log("controls: setup ended with the headset %.2f m "
                        "down; crouch counts from there", g_crouch_base);
            }
            g_crouch_base = fmaxf(0.0f, fminf(g_crouch_base, head_drop));
            const float drop = head_drop - g_crouch_base;
            const float stick = sqrtf(g_move_raw[0] * g_move_raw[0] +
                                      g_move_raw[1] * g_move_raw[1]);
            const ULONGLONG t = GetTickCount64();
            if (!eligible)
            {
                if (g_physical_crouch)
                    log("controls: physical crouch released (context)");
                g_physical_crouch = false;
                g_physical_stand_at = 0;
            }
            else if (!g_physical_crouch && drop >= 0.35f && stick < 0.3f)
            {
                g_physical_crouch = true;
                g_physical_stand_at = 0;
                log("controls: physical crouch (headset %.2f m down) -> "
                    "crouch held", drop);
            }
            else if (g_physical_crouch && drop < 0.25f)
            {
                g_physical_crouch = false;
                g_physical_stand_at = t;
                log("controls: physical crouch ended (headset %.2f m down)",
                    drop);
            }
            if (g_physical_crouch)
                want['F'] = true;
            // Toggle safeguard: still crouched 0.5 s after standing up, and
            // the crouch button is not held -> one 100 ms pulse.
            if (g_physical_stand_at && eligible &&
                t - g_physical_stand_at >= 500)
            {
                if (camera_first_person_crouched() &&
                    !digital(g_game[GameDive].handle))
                {
                    if (t - g_physical_stand_at < 600)
                        want['F'] = true;
                    else
                    {
                        log("controls: Lara stayed crouched after a physical "
                            "stand; crouch pulsed to stand");
                        g_physical_stand_at = 0;
                    }
                }
                else
                    g_physical_stand_at = 0;
            }
        }

        apply(want, want_mouse_left);
    }

    bool vr_input_physical_crouch_held()
    {
        return g_physical_crouch;
    }

    bool vr_input_two_menu_buttons()
    {
        // SteamVR's OpenXR does not pass the G2's menu buttons on (Oasis
        // driver); our OpenVR bindings do (Anniversary session 2026-12-26).
        return g_logged_kind[1] == XrControllerHpReverb &&
               vr_backend() == VrBackendOpenVr;
    }

    VrControllerStyle vr_input_controller_style()
    {
        return g_controller_style;
    }

    bool vr_input_holster_hand_drawn(bool left)
    {
        return config().gesture_controls &&
            g_holster_drawn[left ? 0 : 1];
    }

    short vr_input_top_screen_id()
    {
        return g_in_menu ? g_last_screen : (short)-1;
    }

    bool vr_input_holster_combat_held()
    {
        return config().gesture_controls &&
            (g_holster_drawn[0] || g_holster_drawn[1]);
    }

    bool vr_input_lock_on_key_held()
    {
        // The gyro pad's lock-on is the game's own (left trigger).
        const bool pad = vr_input_gyro_pad_in_use() &&
                         g_pad_state.Gamepad.bLeftTrigger > 40;
        return (g_held['G'] || pad) && !binocular_view_now();
    }

    int vr_input_holster_visual_state(bool left)
    {
        const int hand = left ? 0 : 1;
        if (g_holster_drawn[hand]) return 3;
        if (g_holster_inside[hand]) return 1;
        return 0;
    }

    void vr_input_pistol_combat_ended(uintptr_t caller)
    {
        if (!g_holster_drawn[0] && !g_holster_drawn[1])
            return;
        g_holster_drawn[0] = g_holster_drawn[1] = false;
        g_pistol_draw_hand = -1;
        g_pistol_drawn_at = 0;
        log("controls: retail combat ended (caller %p); cleared VR pistol "
            "draw state", reinterpret_cast<void*>(caller));
    }

    float vr_input_first_person_turn()
    {
        return g_first_person_turn;
    }

    bool vr_input_bar_fast_traverse()
    {
        return g_fast_shimmy.active;
    }

    bool vr_input_first_person_move(float* right, float* forward)
    {
        if (!right || !forward)
            return false;
        *right = float(g_move_dir[3]) - float(g_move_dir[1]);
        *forward = float(g_move_dir[0]) - float(g_move_dir[2]);
        return *right != 0.0f || *forward != 0.0f;
    }

    bool vr_input_first_person_stick(float* right, float* forward)
    {
        if (!right || !forward)
            return false;
        *right = g_move_raw[0];
        *forward = g_move_raw[1];
        return true;
    }

    bool vr_input_first_person_jump_held()
    {
        return g_first_person_jump_held;
    }
}
