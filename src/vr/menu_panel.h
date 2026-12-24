#pragma once
#include "vr_math.h"

// The settings overlay in the headset (ported from the Underworld mod):
// where its panel goes in the room, and the menu button's hold-to-open.
// Pure logic, tested in mathtest; vr_submit.cpp draws the panel and
// vr_input.cpp feeds the button.

namespace trlvr
{
    // A square panel in OpenVR tracking space (metres; x right, y up, z
    // back, so straight ahead is -z): its centre and the unit axes along its
    // width (level) and height. It faces the head it was placed from.
    struct MenuPanelPose
    {
        float centre[3];
        float right[3];
        float up[3];
    };

    // Placed from the head at head[3], whose level forward is (forward_x,
    // forward_z) (need not be normalised; false if it has no length): the
    // level direction straight ahead, turned yaw_left_degrees to the left
    // and pitch_up_degrees up, distance metres out.
    bool menu_panel_place(const float head[3], float forward_x, float forward_z,
                          float distance, float yaw_left_degrees,
                          float pitch_up_degrees, MenuPanelPose* out);

    // Its corners at half_size metres from the centre each way, in triangle
    // strip order: top left, top right, bottom left, bottom right (texture
    // u, v = 0,0 / 1,0 / 0,1 / 1,1).
    void menu_panel_corners(const MenuPanelPose& pose, float half_size,
                            float out[4][3]);

    // Half its width for a panel width_degrees wide at distance metres.
    float menu_panel_half_size(float distance, float width_degrees);

    // An eye as a rigid pose in tracking space: position and row-major
    // rotation whose columns are its right, up and back axes.
    struct MenuEyePose
    {
        float pos[3];
        float rot[9];
    };

    // The game's menu layer as a real panel in the room: maps its flat clip
    // coordinates (x, y in -1..1 times w; z is dropped) onto the panel at
    // half_w x half_h metres and through the eye's frustum (tangents as
    // EyeInfo has them). Row vectors, like the rest of vr_math.
    Mat4 menu_panel_clip(const MenuPanelPose& pose, float half_w, float half_h,
                         const MenuEyePose& eye, float tan_left,
                         float tan_right, float tan_top, float tan_bottom,
                         float near_z, float far_z);

    // The main menu's floor model (metres of size 1; X right, Y down, Z
    // forward, its origin on the floor surface) in the room: `size` metres
    // across with its origin at `floor`, the direction face_degrees (from
    // its +Z toward its +X) turned to the level heading (forward_x,
    // forward_z). Row vectors, model to tracking space. False without a
    // heading.
    // Which platform suits a title scene, by the scene's name in the game's
    // own table (bolivia13, flashback45, tokyo100, grave90, amahlin97,
    // russia21, himalayas8, boliviaredux2). User's choice 2026-12-24.
    enum MenuPlatformKind
    {
        MenuPlatformRuins,      // Bolivia, Peru, and anything unknown
        MenuPlatformRooftop,    // Japan, England
        MenuPlatformJungle,     // West Africa
        MenuPlatformSnow,       // Kazakhstan, Nepal
        MenuPlatformTemple,     // Bolivia Redux
        MenuPlatformKinds
    };
    MenuPlatformKind menu_platform_for_scene(const char* scene);

    bool menu_platform_place(const float floor[3], float forward_x,
                             float forward_z, float face_degrees, float size,
                             Mat4* out);

    // Tracking space to the eye's clip space, as menu_panel_clip.
    Mat4 menu_eye_clip(const MenuEyePose& eye, float tan_left,
                       float tan_right, float tan_top, float tan_bottom,
                       float near_z, float far_z);

    // Where a ray (from, unit direction) meets the panel's plane, in panel
    // coordinates (u, v = 0,0 top left, 1,1 bottom right; may lie outside).
    // False when it points away from the panel or along it.
    bool menu_panel_ray(const MenuPanelPose& pose, float half_w, float half_h,
                        const float from[3], const float direction[3],
                        float* u, float* v, float hit[3]);

    // One clickable row of a game menu: its area (0..1, y down) and what
    // it belongs to. Rows of one entry share `item`.
    struct MenuRow
    {
        float x0, y0, x1, y1;
        const void* item;
    };

    // The game makes a row clickable only over its text. Grows every row to
    // the highlight bar's width (bar_x0..bar_x1) and height, stopping half
    // way to the neighbouring entries so no point lies in two of them.
    void menu_rows_widen(MenuRow* rows, int count, float bar_x0, float bar_x1,
                         float bar_height);

    // The menu (pause) button with hold-to-open. With the overlay closed
    // and hold_seconds > 0 the button does not reach the game while it is
    // down: let go before hold_seconds it is a tap (the caller pulses
    // pause), held to hold_seconds it opens the overlay and that press never
    // reaches the game. While the overlay is open, or its input is held
    // back after closing (`overlay_busy`), the button is the overlay's.
    enum MenuHoldEvent
    {
        MenuHoldNone,
        MenuHoldTap,        // pulse the game's pause
        MenuHoldOpen,       // open the overlay
    };

    struct MenuHold
    {
        int state = 0;                  // idle, pending, consumed
        unsigned long long down_ms = 0;
    };

    // Once a frame. *to_game: the button as the game should see it held
    // this frame (only with hold-to-open off).
    MenuHoldEvent menu_hold_update(MenuHold& hold, bool down,
                                   unsigned long long now_ms,
                                   float hold_seconds, bool overlay_busy,
                                   bool* to_game);
}
