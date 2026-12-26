#pragma once
#include <cstdint>
// The VR controllers, as the keyboard and mouse the game is played with.
//
// Actions are named for what they do in the game and each presses a fixed
// key; which button produces which action is suggested per controller profile
// in xr_runtime.cpp (the runtime may be rebound in its own UI). See vr_input.cpp
// for why this is keyboard and mouse rather than a gamepad.

namespace trlvr
{
    enum VrControllerStyle
    {
        VrControllerTouch,       // HP Reverb G2 and Oculus Touch
        VrControllerIndex,
        VrControllerWmr,
    };

    // Once a frame, from Present. Connects on first use; does nothing at all
    // if the runtime, the manifest or the controllers are missing, and never
    // sends anything while the game is not the foreground window.
    void vr_input_update();

    // Used by the tutorial-label hook to choose the face-button names from
    // the supplied binding for the controller SteamVR actually found.
    VrControllerStyle vr_input_controller_style();
    bool vr_input_holster_hand_drawn(bool left);
    bool vr_input_holster_combat_held();
    // The game's lock-on key (G) is being held down this frame (whatever
    // button the control scheme puts it on; not the binocular zoom).
    bool vr_input_lock_on_key_held();
    // The UI screen on top of the menu stack as of the last input update,
    // -1 in gameplay (pause root 1, its settings page 2, load game 3).
    short vr_input_top_screen_id();
    // 0 ready, 1 hand inside, 3 both pistols drawn.
    int vr_input_holster_visual_state(bool left);

    // Called after the retail game really ends combat (including scripted
    // transitions), so VR pistol placement cannot outlive equipped guns.
    void vr_input_pistol_combat_ended(uintptr_t caller);

    // Cumulative right-stick yaw for first-person. The camera owns this angle
    // directly so Lara's movement and jump steering cannot turn the view.
    float vr_input_first_person_turn();
    // Reverb G2: the right controller has a menu button for the game too.
    bool vr_input_two_menu_buttons();

    // Latched gameplay movement intent in headset-local coordinates. Matches
    // the W/A/S/D keys sent to retail movement, including diagonals.
    bool vr_input_first_person_move(float* right, float* forward);
    // The raw analog left stick (x right, y forward), before any key mapping.
    bool vr_input_first_person_stick(float* right, float* forward);
    // Alternating-hand strokes on a swing bar request retail fast traverse.
    bool vr_input_bar_fast_traverse();

    // Cached controller jump state for first-person traversal steering.
    bool vr_input_first_person_jump_held();
    // The physical crouch is holding the game's crouch key.
    bool vr_input_physical_crouch_held();

    // A brief pulse on the matching controller when a free hand first
    // enters an immersive ledge or vine grab zone.
    void vr_input_handhold_haptic(bool left);
    // One vibration pulse for a shot from the gun in that hand (0..1).
    void vr_input_weapon_haptic(bool left, float strength);
    // The game's own pad motors this frame (0..1): low = the big, heavy
    // motor, high = the small, buzzing one. Played on both controllers.
    void vr_input_game_motors(float low, float high);
    // The grip button of one controller, as last sampled.
    bool vr_input_grip_held(bool left);
    // God mode's grab for one physical hand (0 left, 1 right): with
    // [vr] god_grab_pose and finger data, a pinch (trigger + thumb down) or
    // a fist (trigger + grip) from the player's fingers (finger_grabbing);
    // otherwise the grip button.
    bool vr_input_hand_grab(int hand);
    // SteamVR skeletal input (finger tracking): each finger's curl, 0
    // straight .. 1 curled (thumb, index, middle, ring, pinky), and the
    // splay between neighbours (0 touching .. 1 apart). False when that
    // hand has no skeleton this frame or [controls] finger_tracking = 0.
    bool vr_input_finger_pose(bool left, float curl[5], float splay[4]);
    // Each finger's measured sideways angle from the middle finger (index,
    // middle = 0, ring, pinky; radians, pinky-ward positive), from
    // SteamVR's bones. False without bone data.
    bool vr_input_finger_spread(bool left, float angle[4]);
    // The thumb tip in the hand's frame, from SteamVR's bones: out[0..2] =
    // forward, sideways (towards the pinky) and palm-ward of the index
    // knuckle, in index-to-pinky knuckle spans; out[3] = 0..1 as the thumb
    // tip meets the index tip. False without bone data.
    bool vr_input_thumb_target(bool left, float out[4]);
    // SteamVR's 31 hand bone positions (model space, metres, OpenVR axes,
    // relative to the controller's raw pose), while finger data is live.
    bool vr_input_finger_bones(bool left, float out[31][3]);
    // The move stick is walking Lara this frame (any of W/A/S/D).
    bool vr_input_stick_moving();
    // Press Escape for 100 ms in the menus (backs out of a pause-menu page).
    void vr_input_menu_back_pulse();
    // The gamepad is present and was used more recently than the VR controllers.
    bool vr_input_gamepad_last_used();
    // The PlayStation pad read for its gyro is what is being played with.
    bool vr_input_gyro_pad_in_use();
    // Ledge shimmy keys this frame came from hand pulls (not the stick).
    bool vr_input_ledge_hand_keys();
    // The physical trigger of one controller, as last sampled in gameplay.
    bool vr_input_trigger_held(bool left);
    // The hand whose ray points at the game's menus (the last one to pull its
    // trigger there; the main hand at first).
    bool vr_input_menu_pointer_left();
    // How visible its laser is: 1 pointing, fading to 0 when the stick or a
    // button takes over.
    float vr_input_menu_pointer_fade();
    // Pouch item 0 = grenade (belt), 1 = medipack (chest), 2 = flare (the
    // grenade's pouch, in levels that give flares instead): its body
    // position (metres: right, up, forward) and the hand holding it (-1).
    bool vr_input_pouch_item(int item, float body[3], int* held_hand);

    // Third-person immersive gear cross (d-pad layout in front of the
    // waist). Body-frame metres (right, up, forward). Items: 0 up =
    // medipack, 1 right = binoculars, 2 down = weapon switch, 3 left =
    // flashlight. The centre is a handle that moves the whole cross.
    // Third-person scale / zoom sliders on the off hand's upturned palm
    // (2026-10-10). Body-frame metres (right, up, forward), as
    // vr_body_point_head_position takes them. Slider 0 is scale, 1 zoom,
    // 2 side.
    struct VrTpSliders
    {
        bool visible = false;
        float opacity = 0.0f;           // 0..1, fading in
        float start[3][3]{};            // each bar's ends
        float end[3][3]{};
        float knob[3][3]{};             // each knob's centre
        bool hover[3] = { false, false, false };
        bool held[3] = { false, false, false };
        float icon[3][3]{};             // where each slider's icon sits
        int notches[3] = { 0, 0, 0 };   // sticking points per bar
        float notch[3][2]{};            // their body-frame x
        // [developer] slider_debug = 1: the grab sphere round each knob
        // and the other hand's two test points (0 palm, 1 index tip).
        bool debug = false;
        float reach = 0.0f;             // metres
        bool probe_ok[2] = { false, false };
        float probe[2][3]{};
    };
    bool vr_input_tp_sliders(VrTpSliders* out);

    struct VrGearCross
    {
        bool visible = false;
        float centre[3]{};
        float items[4][3]{};
        int hover[2] = { -1, -1 };  // item under each hand (left, right)
        int flash_item = -1;        // last used item
        float flash = 0.0f;         // 1 -> 0 over 0.4 s after use
        float nearness = 0.0f;      // 0 far .. 1 a hand at the cross
        bool handle_hover = false;  // a hand on the middle handle
        bool dragging = false;      // the cross is being moved
        float item_radius = 0.0f;   // grab sphere round each icon, metres
        float handle_radius = 0.0f; // grab sphere round the middle handle
        // The point of each hand tested against the spheres (body frame,
        // metres), and whether it is Lara's palm (else the controller).
        float hand_point[2][3]{};
        bool hand_point_valid[2] = { false, false };
        bool hand_point_palm[2] = { false, false };
    };
    bool vr_input_gear_cross(VrGearCross* out);
}
