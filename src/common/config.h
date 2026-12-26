#pragma once
// User-facing settings read from trlvr.ini beside the game executable.

#include <windows.h>

namespace trlvr
{
    struct Config
    {
        wchar_t backend[MAX_PATH] = L"auto";
        bool logging = true;
        bool force_windowed = true;
        int window_width = 0;
        int window_height = 0;
        bool window_borderless = false;
        bool release_cursor_unfocused = true;

        bool vr_enabled = true;
        bool vr_submit = true;
        // OpenXR: a runtime manifest to use instead of the registered
        // 32-bit one (XR_RUNTIME_JSON), and whether each frame's copy
        // into the runtime's swapchain is waited for before it is handed
        // over.
        // VR backend (1.1.0): 0 auto (OpenXR, falling back to OpenVR when
        // openxr_loader.dll is missing or no OpenXR runtime starts),
        // 1 OpenXR only, 2 OpenVR / SteamVR only.
        int vr_runtime = 0;
        wchar_t xr_runtime_json[MAX_PATH] = L"";
        bool xr_copy_wait = true;
        // OpenXR: convert the controllers' grip pose to the OpenVR grip pose
        // the hand tuning was made against (known for Reverb G2 and Touch).
        // Off by default: on Quest over Virtual Desktop the raw grip lines up.
        bool xr_grip_match_openvr = true;
        bool stereo = true;
        bool stereo_same_frame = true;
        // Each scene draw is handed to DXVK once with both eyes, and DXVK
        // records the second eye itself (d3d9_vr.h IDirect3DVR9_1, 2026-11-22).
        // Needs the matching d3d9_dxvk.dll; off, or an older DLL, falls back
        // to two draws from the game's thread. System tab > Performance.
        bool stereo_dxvk = true;
        // The frame is ended on a thread of its own, so the game's thread no
        // longer waits for DXVK to finish the frame before going on to the
        // next (vr_submit.cpp, end thread, 2026-11-22). System tab.
        bool xr_async_end = true;
        bool stereo_lock_pose = true;

        bool head_tracking = true;
        bool head_rotation = true;
        bool head_position = true;
        bool hmd_drives_camera = true;
        bool hmd_drives_position = true;
        // Roomscale (2026-10-09): in first person on the ground, walking in
        // the room moves Lara (beyond a lean deadzone, metres), with the
        // game's collision probe stopping her -- and the view -- at walls.
        bool roomscale = true;
        float roomscale_deadzone = 0.15f;
        // Roomscale walk (2026-10-10): a real step of more than 0.4 m is
        // walked by the game itself (walk key + direction keys), so Lara
        // turns and walks with her own animations.
        bool roomscale_walk = true;
        // Wall touch (user 2026-10-10, as in the newer Tomb Raider games):
        // in third person, walking beside a wall with nothing drawn, Lara
        // reaches out and runs her near hand along it. Up to
        // wall_touch_max_speed metres per second (walking, not running).
        bool wall_touch = true;
        // Stereo water reflection (2026-10-11): the game's planar reflection
        // drawn once per eye. Needs Reflections on in the Setup dialog. Set
        // up at start (System > Performance, restart to change).
        bool water_reflection = true;
        // Water Effects (underwater / surface distortion) per eye: the
        // screen copy it samples is split by eye, and with water_waves the
        // waves stay on the surface (2026-11-12). Needs Water Effects on in
        // the Setup dialog. Set up at start (System > Performance).
        bool water_effects = true;
        // With water_effects (2026-11-12): the distortion's waves are worked
        // out per eye from where each eye looks at the water surface
        // (water_waves.cpp) instead of the game's, which are fixed to the
        // screen and so turned with the head. water_wave_size is the longer
        // wave's length in metres.
        bool water_waves = true;
        float water_wave_size = 0.6f;
        float wall_touch_max_speed = 2.6f;
        // Hardcore first person (2026-10-10, a user's request): the view
        // turns with Lara's body through flips, rolls and spins instead of
        // staying level.
        bool first_person_hardcore = false;
        // Tilts under this many degrees stay level (walking); it eases in
        // to a full follow at three times it.
        float first_person_hardcore_threshold = 20.0f;
        // First person: the hands (and what they hold) stop at walls and
        // the ground instead of passing through (2026-10-09; off by default
        // since 2026-10-10 at the user's request).
        bool hand_collision = false;
        // First person: the hands cannot go into Lara's own torso.
        bool hand_body_collision = true;
        // Torso spring (2026-10-10, first-person full body): her chest
        // sways on a damped spring about the neck -- rotation only, at most
        // body_spring_angle degrees -- from turning, the walk's bob and the
        // player's hands pressing on it.
        bool body_spring = true;
        float body_spring_angle = 4.0f;
        // Soft parts (2026-10-10): the chest's own front children (her
        // breast bones in the skeleton dump) bounce on their own springs,
        // mostly up and down, and give under the hands; at most
        // body_soft_angle degrees.
        bool body_soft = true;
        float body_soft_angle = 4.0f;
        // Undocumented: size of the soft parts (1 = as modelled).
        float body_soft_scale = 1.0f;
        // F1..F9 developer keys (0 frees them for other mods' menus).
        bool function_keys = true;
        // Other mods' Dear ImGui menus shown as a VR panel.
        bool imgui_panel = true;
        // Third person (2026-10-14): how loose the soft parts are sideways
        // -- their side-to-side frequency in Hz (lower swings wider and
        // slower; up and down stays at 2.2) -- and how quickly a swing
        // dies away (damping ratio; lower rings longer).
        float body_soft_sway_hz = 3.5f;
        float body_soft_damping = 0.65f;
        // Soft parts' shape (2026-10-14): squash and stretch along the bone
        // (0 none .. 1 strong, volume kept) and how much of a lighter second
        // mass's overrun -- the ripple on top of the swing -- is shown.
        float body_soft_stretch = 0.12f;
        float body_soft_ripple = 0.12f;
        bool hmd_aim = true;
        // Third-person lock-on picks the target nearest the headset's gaze,
        // within gaze_target_degrees (else the game's own pick).
        bool gaze_target = true;
        float gaze_target_degrees = 25.0f;
        float world_scale = 291.0f;
        float head_rotation_scale = 1.0f;
        float head_position_scale = 1.0f;
        bool level_horizon = true;
        bool camera_auto_center = false;
        bool camera_shake = false;

        // Experimental and deliberately opt-in. The ordinary third-person
        // path remains untouched unless this is enabled.
        bool first_person = false;
        // Experimental source-mesh hand-only rendering.
        bool first_person_tracked_hands = true;
        // First-person body: false = hands only, true = Lara's full body
        // (head removed) with her arms bent to reach the tracked hands.
        bool first_person_full_body = true;
        // Full body: how much her arms may lengthen to reach a controller
        // past her reach, with a small shoulder reach first. 1 = off, the
        // gap opens at the wrist. 1..2.
        float first_person_arm_stretch = 1.5f;
        // 2: hands hang off SteamVR's grip pose (palm pivot, controller-local
        // tuning, left = mirror of right). 1: the original raw-pose model.
        int hand_model = 2;
        // Hold the eye at standing height over the ledge top during the
        // retail mantle's kneel (1), or follow the raw animation (0).
        bool first_person_mantle_smoothing = true;
        // Crouching the real body far enough holds the game's crouch button.
        bool physical_crouch = true;
        // One-hand catches (the game's quick "grab" prompt) secure
        // themselves in first person: no grab or button needed.
        // One-hand catches secured automatically in first person:
        // 0 off, 1 swing bars only, 2 ledges and bars.
        int auto_secure_catch = 0;
        // MSAA cap in samples (0 off, 2, 4, 8) when the game's FSAA is on.
        int msaa = 4;
        // Anisotropic filtering DXVK forces on every texture (0 = the
        // game's own, 2..16). Read at start-up, before DXVK loads.
        int anisotropic_filtering = 16;
        // First-person world objects: true = drawn whenever their room is
        // visible (no object culling), false = culled against the wide
        // headset frustum (much cheaper on the CPU; the default since the
        // user's A/B test, 2026-10-05). F2 toggles it in game.
        bool first_person_object_culling_open = false;
        // Terrain strips: true = every strip of a visible room is drawn
        // (fixes small strips vanishing in VR), false = culled against the
        // wide headset frustum (cheaper, may bring that back). Shift+F2.
        bool terrain_culling_open = false; // frustum by default (user test 2026-10-05)
        // Depth of field: -1 = the game's own setting (launcher), 0 = off,
        // 1 = on. Applied when the game loads its graphics settings.
        int depth_of_field = 0;
        // Fullscreen Effects (the game's glow/bloom pass, which reads the
        // two-eye target as one image): same choices, off by default.
        int fullscreen_effects = 0;
        // The game's FSAA (anti-aliasing): on by default; its strength is
        // capped by msaa.
        int fsaa = 1;
        // Comfort vignette: 0 off, 1 while jumping/rolling, 2 on any
        // movement (walk, run, jump, roll, shimmy, climb, smooth turn).
        int comfort_vignette = 0;
        // Third-person camera preset: 0 classic (the game's camera,
        // smoothed), 1 shoulder (close behind Lara at 1:1, auto-centre),
        // 2 board (Lara a few inches tall on a tabletop world).
        int third_person_mode = 0;
        // third_person_mode = all: start in classic, and the view switch
        // cycles classic -> shoulder -> board -> first person (2026-10-06).
        bool view_cycle_all = true;
        // [vr] start_view (2026-12-22): the view a session starts in --
        // 0 first person, 1 classic, 2 shoulder, 3 board. Not set: from
        // first_person and third_person_mode as before.
        int start_view = 1;
        float third_person_smoothing = 0.12f;   // seconds
        // Seconds a view switch takes to glide from one view to the next
        // (position and world scale); 0 cuts.
        float view_transition_seconds = 0.3f;
        // Seconds the view glides after a recentre / reset view; 0 snaps.
        float recenter_transition_seconds = 0.35f;
        // ... the same, for a recentre that stays in the same view (faster,
        // user 2026-11-24); recenter_transition_seconds is then only the
        // glide alongside a view switch.
        float recenter_same_view_seconds = 0.22f;
        // A recentre also swings the shoulder and board cameras behind
        // Lara (classic always does), with the view's defaults.
        bool recenter_behind_lara = true;
        // Picture (2026-10-14): brightness (-0.5 .. 0.5, added) and contrast
        // (0.5 .. 2, about mid grey) on the frame sent to the headset, and
        // whether the game's own brightness / contrast sliders (its gamma
        // ramp, ignored by Windows in a window) are applied too.
        float picture_brightness = 0.0f;
        float picture_contrast = 1.0f;
        // CAS sharpening of the headset image, 0 (off) .. 1.
        float sharpening = 0.0f;
        // Screen space ambient occlusion: strength 0 (off) .. 1, reach in
        // metres, and a test view of the shading alone.
        float ambient_occlusion = 0.0f;
        float ambient_occlusion_radius = 0.5f;
        bool ambient_occlusion_show = false;
        // Saturation (0 .. 2, 1 = unchanged) and fake HDR (local tone
        // mapping, 0 off .. 1) of the headset image (from Anniversary).
        float picture_saturation = 1.0f;
        float picture_fake_hdr = 0.0f;
        // More colour controls (2026-12-22), same pass: white balance
        // (-1 .. 1), vibrance (-1 .. 1), lift (-0.5 .. 0.5) / gamma
        // (0.5 .. 2) / gain (0.5 .. 2), a colour-grading LUT from
        // trlvr_luts (file name, "" = none) and its strength (0 .. 1),
        // and posterize (colour levels 0 / 2 .. 32, 0 = off).
        float picture_temperature = 0.0f;
        float picture_tint = 0.0f;
        float picture_vibrance = 0.0f;
        float picture_lift = 0.0f;
        float picture_gamma = 1.0f;
        float picture_gain = 1.0f;
        wchar_t picture_lut[MAX_PATH] = L"";
        float picture_lut_strength = 1.0f;
        float picture_posterize = 0.0f;
        bool picture_follow_game = true;
        // Upstream 1.1.0 widens the screen to 4:3 while a Bink movie plays
        // (cutscene movies, and the menus drawn over a movie backdrop).
        // false = the old look: the movie fills the eye's nearly square view.
        // Live.
        bool movie_widen_4x3 = true;
        float shoulder_distance = 1.3f;         // metres behind the focus
        float shoulder_height = 0.0f;          // metres above it
        float shoulder_side = 0.35f;            // metres to the right
        float board_lara_height_cm = 15.0f;     // Lara's apparent height
        float board_distance = 0.5f;            // table metres back
        float board_height = 0.35f;              // table metres up
        // These positions (and board_lara_height_cm, the board's scale) are
        // the defaults reset view returns to; the stick and palm sliders
        // move the live view (third_person_*_<preset> in the ini). The
        // default zoom per view, camera distance multiples (0.3 .. 1.5).
        float classic_zoom = 0.51f;
        float shoulder_zoom = 0.74f;
        float board_zoom = 0.56f;
        // Classic view: hold the right stick in and push up/down to zoom
        // (e-folds a second at full tilt; it shared board_zoom_speed and
        // was slow, user 2026-11-23).
        float classic_zoom_speed = 2.5f;
        float board_hand_back = 0.08f;          // metres, fingertips->palm
        // Board-mode god-hand cheats (pinch pick-up, palm platform, finger
        // flick). Only with third_person_mode = board, hands_on_controllers
        // = 1 and first_person = 0 as well.
        bool board_god_hand = true;
        // Board leash: Lara runs free inside this radius (table metres) of
        // the board's centre before the board follows her; board_leash_height
        // is the same for up/down. 0 = the old 12 cm leash.
        float board_leash = 0.0f;
        float board_leash_height = 0.1f;
        // Board view heading (user 2026-11-12, as Underworld): 0 = the board
        // keeps its own heading (right stick and recentre turn it, Lara
        // never does) and her movement follows the headset; 1 = the board
        // turns with the game's camera, which swings round behind Lara.
        bool board_follow_lara = false;
        // Board view on a rope, pole or grapple: false = the board keeps its
        // heading, true = it turns with Lara there (the game switches its
        // camera to mode 2 on a grab).
        bool board_rope_turn = false;
        // God-hand pick-up (board mode with board_god_hand only). Zones are
        // metres at her size: head grip zone, claim zone (a hand this close
        // keeps its grip/trigger from the game) and arm grip zone (0 = no
        // arm grab). god_arm_lead: a held arm leads until pulled past her
        // reach. god_hang_arm: Legend's old dangle by the wrist. god_throw:
        // letting go mid-swing throws her (speed x strength, own gravity);
        // god_land_anim plays that animation on landing (-1 none);
        // god_drop_height caps the fall when put down over a floor.
        float god_head_zone = 0.3f;
        float god_claim_zone = 0.6f;
        float god_arm_zone = 0.25f;
        bool god_arm_lead = true;
        bool god_hang_arm = false;
        bool god_arms_limp = false;
        bool god_throw = true;
        float god_throw_strength = 1.0f;
        // A throw's launch speed is capped at this many real m/s of hand
        // speed (before god_throw_strength); a harder swing is no faster.
        float god_throw_max_speed = 6.0f;
        float god_throw_gravity = 9.81f;
        int god_land_anim = -1;
        float god_drop_height = 1.0f;
        // Let go over a floor: she is left at least this high above it
        // (metres at her size), so even a light let-go is the game's own fall.
        float god_drop_min = 0.15f;             // 0..1
        // Arm stretch (go-go reach, ported from Underworld) for the board
        // view's god hands: within god_stretch_start real cm of a point 20 cm
        // below the head the hand sits on the controller; past it the hand
        // reaches out faster, god_stretch_range real metres further once the
        // arm is 30 cm past the start, up to 4x that. 0 = off.
        float god_stretch_range = 0.0f;         // 0..5 real metres (push capped at 2 m)
        float god_stretch_start = 40.0f;        // 15..80 real cm
        // Throws and ragdoll (ported back from Underworld). god_throw_velocity:
        // the release speed is the hand's fastest 5-frame average of the last
        // 0.15 s (0 = the old peak). A thrown Lara is a ball round her centre
        // (a third of her height times god_throw_radius) swept against the
        // level; off a wall or ceiling she keeps god_throw_bounce of the speed
        // into it and 1 - god_throw_friction of the speed along it. Held or
        // thrown, her limbs swing on pendulums (god_ragdoll times the default,
        // 0 = they turn with her body), the knees bend god_knee_bend degrees,
        // a throw starts a tumble of god_throw_spin rad/s per m/s. Holding her
        // by one arm, the other hand can take her other arm (god_two_hands).
        // god_arm_lead is parsed but ignored: the arm lead is off.
        bool god_throw_velocity = true;
        float god_throw_bounce = 0.3f;          // 0..1
        float god_throw_friction = 0.5f;        // 0..1
        float god_throw_radius = 1.0f;          // 0.3..2
        float god_ragdoll = 1.0f;               // 0..2
        float god_knee_bend = 12.0f;            // degrees, 0..45
        float god_throw_spin = 1.0f;            // 0..4
        bool god_two_hands = true;
        // Torso fist "doll" grab (ported back from Underworld, god_torso.h):
        // a fist with its palm toward her torso, while she looks at most
        // god_torso_max_height tall to you (metres), holds her as a doll
        // that follows the hand rigidly, limbs swinging. The zone is the
        // pelvis-to-chest capsule of god_torso_radius (metres at her size)
        // plus god_torso_margin (metres at her size), slid down toward
        // her hips by god_torso_lower (metres at her size); the palm must face
        // her within god_torso_facing (a cosine), and the fist may close
        // god_torso_grace seconds after it was aimed. god_torso_fist_first: a
        // squeezed fist never holds a soft part (chest, rear) while she is
        // smaller than god_fist_block_height (0 = never). A swing on release
        // is a toss at the hand's speed times god_torso_throw_scale, tumbling at
        // god_torso_spin of the hand's turn; slower: she is put down.
        // god_zone_debug draws every grab zone as a wireframe; god_zone_scale
        // multiplies the grab zones (and the wireframes).
        bool god_torso = true;
        float god_torso_max_height = 1.39f;     // 0.05..3
        float god_torso_facing = 0.3f;          // 0..1
        float god_torso_radius = 0.15f;         // 0.05..1
        float god_torso_margin = 0.01f;         // 0..0.3
        float god_torso_lower = 0.0f;           // 0..0.5
        float god_torso_grace = 0.4f;           // 0..1
        bool god_torso_fist_first = true;
        float god_fist_block_height = 0.6f;     // 0..3
        float god_torso_throw_scale = 1.0f;     // 0..3
        float god_torso_spin = 0.25f;           // 0..2
        bool god_zone_debug = false;
        float god_zone_scale = 1.0f;            // 0.25..4
        // god_grab_pose: grabs come from the hand's pose -- a pinch (trigger
        // + thumb down) or a fist (trigger + grip); grip alone only points
        // and presses. 0 = the old grip-button grabs.
        bool god_grab_pose = true;
        // Right stick, control_scheme = controller (immersive third person):
        // a quick hold of its click (seconds) switches the view, a click
        // recentres; up/down zooms (board_zoom_speed); click-drag up/down
        // moves the seat (stick_height_speed), left/right scales the board
        // (board_scale_speed), as the Alternate scheme.
        float view_switch_hold = 0.4f;
        float stick_height_speed = 0.4f;
        float board_zoom_speed = 1.0f;
        float board_scale_speed = 0.7f;
        // Multiplies every stick-driven third-person camera move: orbit
        // (look stick turn), zoom, world scale and seat height.
        float camera_speed = 1.0f;
        // Experimental: grab her hand or arm and drag her up like a
        // ragdoll (arm zones, procedural IK hang). Off: the head grab with
        // Legend's own dangle animation.
        bool god_drag_hand = false;
        // Whole-body push (god mode): a hand leaning on her tilts head,
        // chest, waist, arms, hips and legs by up to these degrees on a
        // spring (hz, damping), scaled by body_push_strength.
        bool body_push = true;
        float body_push_strength = 1.0f;
        float body_push_hz = 2.5f;
        float body_push_damping = 0.9f;
        // Swat: a free god hand hitting her faster than god_swat_speed (real
        // m/s, the hand relative to her) knocks her down along its motion,
        // as the Y flick does.
        bool god_swat = true;
        float god_swat_speed = 2.8f;
        float body_push_head_degrees = 6.0f;
        float body_push_chest_degrees = 4.0f;
        float body_push_waist_degrees = 3.0f;
        float body_push_arm_degrees = 8.0f;
        float body_push_hips_degrees = 3.0f;
        float body_push_leg_degrees = 2.0f;
        // A hand on a soft part (chest or rear) pushes her whole body only
        // this share as hard as one on the rest of her (0 = not at all): the
        // soft part gives, the body barely does.
        float body_push_soft = 0.0f;
        // Rear soft body: the buttocks as masses on springs (hz, damping,
        // gain, max_cm of lag), the share of motion kept per axis, the
        // region's size/shape/placement, the dent a fingertip makes, and two
        // tuning aids (debug lines, test push).
        bool body_rear = true;
        float body_rear_hz = 3.5f;
        float body_rear_damping = 0.49f;
        float body_rear_gain = 0.28f;
        float body_rear_max_cm = 1.3f;
        float body_rear_side = 0.45f;
        float body_rear_back = 0.02f;
        float body_rear_up = 0.93f;
        // Baseline fullness (cm at her size, negative = slimmer): how far
        // the cheeks stand out at rest, along the same falloff. The size,
        // width and height only change the region that moves.
        float body_rear_fullness_cm = 0.5f;
        // The absolute most any point of the cheeks moves from rest, cm at
        // her size, whatever the gain or a hand's pull (limit x tanh(move /
        // limit): eased toward it all the way, never stopping dead at it).
        float body_rear_limit_cm = 0.9f;
        float body_rear_size = 1.21f;
        float body_rear_width = 1.12f;
        float body_rear_height = 1.01f;
        float body_rear_spread_cm = 8.0f;
        float body_rear_core = 0.14f;
        float body_rear_lift_cm = -1.8f;
        float body_rear_inward = 0.12f;
        float body_rear_touch_cm = 2.0f;
        float body_rear_cleft_cm = 0.15f;
        float body_rear_cleft_width_cm = 2.0f;
        float body_rear_seam_cm = 1.0f;
        bool body_rear_debug = false;
        float body_rear_test_cm = 0.0f;
        float body_rear_dent = 0.62f;
        // The springs on or off, apart from the shape (body_rear): off keeps
        // the fullness, flare and cleft but nothing moves or dents.
        bool body_rear_motion = true;
        // Big motions (jumps, landings, being carried) ease the axis gains
        // below 1 up toward 1 as a cheek's lag grows to this length (cm at
        // her size, capped at 0.6 x max_cm). 0 = off (Underworld port).
        float body_rear_event_cm = 2.0f;
        // Hip flare (cm at her size, minus = in): a stretch away from her
        // midline that grows with the distance from it, starting
        // flare_start_cm out, so the outer cheeks fill toward the hips while
        // the cleft keeps its width (Underworld's "flare keeps the cleft").
        float body_rear_flare_cm = 0.2f;
        float body_rear_flare_start_cm = 3.9f;
        // Both cheeks moved toward her midline, closing the gap at the
        // cleft (cm); fades out at the seam. 0 = as modelled.
        float body_rear_cleft_close_cm = 0.1f;
        // Moves each cheek's seam ramp out from her midline (cm): motion,
        // fullness and flare fade out that much further from the middle.
        float body_rear_seam_inset_cm = 0.0f;
        // The spring along her up axis apart from the sideways and back-
        // forth sway: its speed and damping as multiples of body_rear_hz /
        // body_rear_damping (1 = one spring, as before). Firmer up-down
        // with a soft sway is the modern jiggle-bone look.
        float body_rear_up_speed = 1.73f;
        float body_rear_up_damping = 1.41f;
        // Stride bounce: each cheek's spring follows its thigh this much
        // (0 = the pelvis only, as before; 1 = the thigh), so a walk or run
        // lifts the cheeks in turn instead of together.
        float body_rear_stride = 0.47f;
        // Third-person camera collision: the board seat and the head-moved
        // eye stop short of geometry (0 = allow clipping into it).
        bool camera_collision = true;
        // God mode (board view) only: the same, 0 = the board camera passes
        // through walls (camera_collision still applies to the others).
        bool board_camera_collision = true;
        // First person: bullets go exactly where the gun points (0 = keep
        // the game's random spread).
        bool first_person_no_spread = true;
        // Visual recoil kick on each of Lara's shots (0 = off, 1 = default
        // strength, up to 2) and a controller vibration per shot.
        float weapon_recoil = 1.0f;
        bool weapon_haptics = true;
        // The game's own gamepad rumble (screen shakes, explosions) played
        // on both VR controllers (2026-10-08).
        bool shake_rumble = true;
        // Cutscenes (2026-10-09): false = as before (the head turns the
        // cutscene camera), true = theatre -- the cutscene is seen through
        // a window fixed in the room, in a black space, still 3D (leaning
        // looks round into the scene). [vr] cutscene_mode = normal/theatre.
        bool cutscene_theatre = false;
        float cutscene_screen_width = 3.0f;      // metres
        // metres; 0 = 16:9 from the width. The corner handle sets both.
        float cutscene_screen_height = 0.0f;
        float cutscene_screen_distance = 2.5f;   // metres ahead
        // Scene scale in the theatre: 0 = auto (each shot scaled so Lara
        // sits at the screen), else a fixed factor (1 = life size).
        float cutscene_scale = 0.0f;
        // Gameplay theatre (2026-10-10): third-person play (not board mode)
        // through the same room-fixed window. Off by default.
        bool gameplay_theatre = false;
        // The room round the window, 0xRRGGBB: black, or a chroma-key
        // colour for headsets/streamers that swap it for passthrough.
        unsigned theatre_backdrop = 0x000000;
        // Board-mode diorama (2026-10-10): the tabletop world seen through
        // a box with open front and top; outside it the room is dark
        // (theatre_backdrop). Metres; the box is centred on Lara's spot and
        // reaches board_diorama_below under her floor.
        bool board_diorama = false;
        float board_diorama_width = 0.6f;
        float board_diorama_depth = 0.6f;
        float board_diorama_height = 0.45f;
        float board_diorama_below = 0.15f;
        // Round-table diorama (from Anniversary): the world cut to a
        // cylinder on a fixed table in the room; its diameter and how far
        // under Lara's floor the slice reaches (table metres), and the
        // tray base plate (later step).
        bool board_diorama_round = false;
        float board_round_diameter = 0.5f;
        float board_round_below = 0.1f;
        bool board_round_base = true;
        float board_round_base_size = 1.0f;
        // Extra height from Lara's HeadSegment joint to her eye position,
        // measured in game units. The joint is at neck/collar level.
        float first_person_eye_height = 70.0f;
        // Legacy INI setting retained for old installations. First person
        // now fixes Lara's eye offset in root space to remove idle sway.
        float first_person_smoothing = 0.08f;

        bool ui_passthrough = true;
        bool menu_world_locked = true;
        // The in-game pause menu: true pins it
        // level in the room at the heading the head had when it opened.
        bool pause_world_locked = true;
        // The main and pause menus as a panel in the room this many metres
        // away (0 = as before 1.3.0: no depth, like a picture at infinity).
        float menu_distance = 2.0f;
        // Point at the menus with a controller: a laser moves the game's own
        // menu cursor, the trigger clicks.
        bool menu_pointer = true;
        // The ruins platform under the player on the main menu: metres
        // across, how far below the head its floor is, turned to the left
        // (degrees), and whether the title scene can hide it.
        bool menu_platform = true;
        float menu_platform_size = 9.7f;
        float menu_platform_height = 1.51f;
        float menu_platform_turn = -16.0f;
        bool menu_platform_scenery = false;
        // The dark, bronze-framed look of the main and pause menus with a
        // gold highlight. Off: the game's own.
        bool menu_style = true;
        // How dark its panels are (0..1), and the scene behind them blurred.
        float menu_opacity = 0.75f;
        bool menu_blur = true;
        // The main menu laid out for VR: the menu turned to the left, Lara standing on the floor on the right
        // (metres away, degrees to the right, degrees turned on the spot,
        // metres up), the scenery turned (degrees).
        bool menu_layout = true;
        float menu_turn = 8.0f;
        float menu_lara_distance = 2.2f;
        float menu_lara_side = 30.0f;
        float menu_lara_turn = 0.0f;
        float menu_lara_up = 0.0f;
        float menu_model_distance = 0.75f;  // outfit preview, share of menu_distance
        float menu_scene_turn = 0.0f;
        // How wide "Take a photo" pictures are, degrees across.
        float photo_fov = 110.0f;
        // Hide the gameplay HUD (health, ammo, prompts) outright instead of
        // letting it fade. World markers and the binocular view stay.
        bool hide_gameplay_hud = false;
        // Third-person scale / zoom: 0 both, 1 right stick only, 2 palm
        // sliders only.
        int tp_scale_control = 2;
        // Sizes, each on its own: menus (and movies, loading screens), the
        // gameplay HUD, and the binocular viewfinder.
        float ui_scale = 0.6f;
        float hud_scale = 0.6f;
        float binocular_scale = 0.6f;
        // The gameplay HUD stays put in the room while the gaze is within
        // this many degrees of it, then glides back in front (as Underworld's
        // [hud] follow_degrees). 0 = use hud_follow below. 0..90. The
        // binocular viewfinder is always rigidly head-locked.
        float hud_follow_degrees = 90.0f;
        // Only with hud_follow_degrees = 0. 1 follows the headset exactly;
        // lower values leave part of the current head angle in the gameplay
        // HUD so edge elements move toward the centre of view. 0 is fully
        // world-relative. Menus have their own policies.
        float hud_follow = 0.85f;
        // Lock height: the gameplay HUD turns left and right with the head
        // but ignores looking up and down, staying at hud_height_degrees
        // from level (look down at it like a dashboard).
        bool hud_lock_height = true;
        // The gameplay HUD's elevation, swung around the head as the pivot:
        // degrees up from the gaze (or from level with hud_lock_height),
        // negative = below. -60..60. The binocular viewfinder ignores it.
        float hud_height_degrees = 10.0f;

        // The settings overlay in the headset: a square panel placed in the
        // room in front of the head when it opens (and at a recentre or a
        // change of these), distance metres away, width degrees wide, turned
        // yaw degrees to the left and pitch degrees up. Holding the menu
        // button open_hold seconds opens it (0 = off: the button always goes
        // to the game).
        float overlay_vr_distance = 1.0f;
        float overlay_vr_width_degrees = 38.0f;
        float overlay_vr_yaw_degrees = 15.0f;
        float overlay_vr_pitch_degrees = -10.0f;
        float overlay_vr_open_hold = 0.6f;
        bool overlay_show_advanced = false;    // the settings window shows every setting
        // Advanced only: the Body / God mode tabs' fine-tuning sliders.
        bool overlay_body_debug = false;
        bool overlay_god_debug = false;

        // The safe production policy keeps portal/room culling bypassed and
        // widens only the engine's much cheaper object frustum.
        float cull_fov_degrees = 120.0f;

        // Remove the flat-screen aspect prescale (screenX/YRatio) that the
        // engine bakes into wcTransformf. Left in, it sits before the head
        // rotation and bends every view ray away from the true one as the
        // head pitches or turns.
        bool view_prescale_fix = true;

        bool controllers = true;
        // Two halves of the old immersive_controls (an INI that only has
        // that key sets both). hands_on_controllers: Lara's hands and what
        // they hold follow the controllers, in every view; god mode, body
        // push and the motorbike handlebars need it. gesture_controls:
        // first-person body gestures (holsters, belt and pouch items, chest
        // light, grabbing ledges and poles), layered over the normal
        // bindings.
        bool hands_on_controllers = true;
        bool gesture_controls = true;
        // Either half: the right stick layouts, the view switch, the
        // third-person gear and the game's own VR Settings page.
        bool immersive_any() const
        {
            return hands_on_controllers || gesture_controls;
        }
        // Gear (medipack, binoculars, weapon switch, light) in immersive
        // third person: false = the 3D gear cross, true = the radial menu
        // (left stick long press, then a stick direction, with the game's
        // own flat cross shown). Immersive off always uses the radial menu.
        // [controls] gear_menu = cross / radial (2026-10-09).
        bool gear_menu_radial = true;
        // [controls] control_scheme: 0 controller (the sticks do everything),
        // 1 interaction (hand-based: upstream's right stick, 3D gear cross,
        // palm sliders), 2 underworld (the Underworld mod's layout: left
        // trigger locks on, right grip interacts, X recentres and its
        // double click is the PDA, a right stick click is accurate aim).
        // Live.
        int control_scheme = 1;
        // Analog walk (2026-10-10): the game only gets keys, so the stick
        // was run-or-nothing. A light push also holds the game's Walk key
        // (input slot 20 Left Shift or 21 Left Ctrl, whichever is Walk).
        bool stick_walk = true;
        // Finger tracking (2026-10-10): Lara's fingers follow SteamVR's
        // skeletal input (controller finger sensors, or Quest / Index hand
        // tracking), from her model's straight rest pose instead of her
        // animation. finger_rest_curl is how curled that pose already is.
        bool finger_tracking = false;    // on: god mode gestures need it (user 2026-11-03)
        float finger_rest_curl = 0.07f;
        float stick_walk_threshold = 0.7f;   // stick below this walks
        unsigned short walk_vk = 0xA0;       // VK_LSHIFT
        // Left-handed: long guns and the aim ray use the left controller and
        // the triggers swap (left fires; right does Action / precision aim).
        bool left_handed = false;
        // [controls] mirror_controls (French tester 2026-12-22): the two
        // controllers' thumbsticks (and their clicks), face buttons and
        // trackpads swap hands, for full southpaw play with left_handed.
        // Triggers follow left_handed; grips stay with their hand.
        bool mirror_controls = false;
        // [controls] weapon_draw, first person with gesture controls off:
        // auto = the lock-on grip draws the guns and they go away 5 s after
        // their last use (the game's own way); hold = only while it is held.
        bool draw_auto = true;
        // Gripping near a long gun's fore-end with the free hand steadies it:
        // the gun then points from the trigger hand toward that hand.
        bool two_handed_guns = true;
        // Immersive pistols: false = akimbo (either hip draws both), true =
        // single (each hip draws its own pistol; one pistol fires at half
        // the rate, both together are akimbo).
        bool single_pistols = false;
        // Controller aim ray: 0 = main hand; 1 = both hands averaged when
        // two pistols are drawn; 2 = those hand(s) averaged with the HMD.
        int aim_mode = 0;
        // First-person turning on the right stick: smooth (false) or snap
        // turns of snap_turn_degrees.
        bool snap_turn = false;
        bool face_ledges = true;        // the view turns to a caught ledge
        bool push_faces_object = true;  // the view faces a crate being moved
        // Right stick turning reversed (left pushes turn right).
        bool invert_turn = false;
        float snap_turn_degrees = 30.0f;
        // Smooth turning speed at full stick, degrees per second.
        float smooth_turn_speed = 120.0f;
        // Motorbike handlebars (first person, immersive): 0 off, 1 grab
        // for show (the stick rides), 2 the hands steer (stick throttle),
        // 3 the hands steer and the right grip twists the throttle.
        int bike_handlebars = 1;
        // Hand travel (metres) for full steering lock, and twist (degrees)
        // for full throttle.
        float bike_steer_range = 0.10f;
        float bike_twist_range = 30.0f;
        // Draw the handlebar grab points (rings).
        bool bike_handlebar_markers = false;
        // 0 auto (proximity engages and releases, no button), 1 toggle
        // (free-hand grip press at the foregrip takes hold, press again to
        // let go), 2 hold (grip must stay pressed).
        int two_handed_mode = 0;
        // Foregrip distance ahead of the trigger palm along the barrel, and
        // the engage / release radii around it (metres). Release is wider so
        // a hand hovering at the edge does not flicker the hold.
        float two_handed_grip_distance = 0.30f;
        float two_handed_radius = 0.15f;
        float two_handed_release_radius = 0.22f;
        // First-person weapons aim along the right controller instead of
        // the headset centre ray.
        bool controller_aim = true;
        // Gyro aiming with a PlayStation pad (gyro_pad.cpp), started with
        // the game: the guns aim where the pad points, apart from the head.
        // Its turn times gyro_sensitivity; never further than
        // gyro_limit_degrees from the middle of the view.
        bool gyro_aim = false;
        float gyro_sensitivity = 1.0f;
        float gyro_limit_degrees = 40.0f;
        // Replace the game's flat combat reticles with a 3D crosshair at the
        // point the shot will actually hit (first person only).
        bool vr_crosshair = true;
        float look_speed = 900.0f;
        bool look_vertical = true;
    };

    const Config& config();
    // For the in-game settings overlay: the live values, and one key
    // written to trlvr.ini. Everything else reads config().
    Config& config_edit();
    void config_save_setting(const wchar_t* section, const wchar_t* key,
                             const wchar_t* value);
    // Hardcore first person from the pause menu: set and saved.
    void config_set_first_person_hardcore(bool on);
    // The other VR Settings toggles (pause menu, 2026-10-10): each sets the
    // live value and saves it to trlvr.ini.
    void config_set_left_handed(bool on);
    // Theatre window / board diorama size from their corner handles
    // (metres); `save` writes trlvr.ini (at the end of a drag).
    void config_set_theatre_size(float width, float height, bool save);
    void config_set_diorama_size(float width, float height, float below,
                                 bool save);
    // 0 off, 1 cutscenes, 2 cutscenes and gameplay.
    void config_set_theatre(int mode);
    // 0 classic, 1 shoulder, 2 board, 3 all (the view switch cycles them).
    void config_set_third_person_mode(int mode);
    void config_set_start_view(int view);
    void config_set_mirror_controls(bool on);
    void config_set_draw_auto(bool on);
    // 0 both, 1 stick, 2 sliders.
    void config_set_tp_scale_control(int mode);
    // 0 controller, 1 interaction; also presets gear_menu and tp_scale_control.
    void config_set_control_scheme(int scheme);
    void config_set_full_body(bool on);
    // 0 both, 1 stick, 2 sliders.
    // Hands against the world and Lara's body.
    void config_set_hand_collision(bool world, bool body);
    void load_config();
    unsigned config_defaults_added();
    // Old chest / rear tuning values removed from trlvr.ini at this start
    // (once, on the first 1.2.0 start).
    unsigned config_physics_reset();
}
