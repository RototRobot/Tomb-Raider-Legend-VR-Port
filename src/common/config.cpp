#include "config.h"
#include "log.h"
#include <cmath>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <vector>

namespace trlvr
{
    namespace
    {
        Config g_config;
        unsigned g_defaults_added = 0;
        unsigned g_physics_reset = 0;

        struct IniDefault
        {
            const wchar_t* section;
            const wchar_t* key;
            const wchar_t* value;
        };

        // Keep this list in step with kTemplate and the settings read below.
        // Existing values are never rewritten; this only migrates older INIs
        // forward when a release introduces a new setting.
        const IniDefault kDefaults[] = {
            { L"general", L"backend", L"auto" },
            { L"general", L"logging", L"1" },
            { L"general", L"force_windowed", L"1" },
            { L"general", L"window_width", L"0" },
            { L"general", L"window_height", L"0" },
            { L"general", L"window_borderless", L"0" },
            { L"general", L"release_cursor_unfocused", L"1" },

            { L"vr", L"enabled", L"1" },
            { L"vr", L"submit", L"1" },
            { L"vr", L"vr_runtime", L"auto" },
            { L"vr", L"xr_runtime_json", L"" },
            { L"vr", L"xr_copy_wait", L"1" },
            { L"vr", L"xr_grip_match_openvr", L"1" },
            { L"vr", L"view_transition_seconds", L"0.3" },
            { L"vr", L"recenter_transition_seconds", L"0.35" },
            { L"vr", L"recenter_same_view_seconds", L"0.22" },
            { L"vr", L"recenter_behind_lara", L"1" },
            { L"vr", L"picture_brightness", L"0" },
            { L"vr", L"picture_contrast", L"1" },
            { L"vr", L"picture_follow_game", L"1" },
            { L"vr", L"sharpening", L"0" },
            { L"vr", L"ambient_occlusion", L"0" },
            { L"vr", L"ambient_occlusion_radius", L"0.5" },
            { L"vr", L"picture_saturation", L"1" },
            { L"vr", L"picture_fake_hdr", L"0" },
            { L"vr", L"picture_temperature", L"0" },
            { L"vr", L"picture_tint", L"0" },
            { L"vr", L"picture_vibrance", L"0" },
            { L"vr", L"picture_lift", L"0" },
            { L"vr", L"picture_gamma", L"1" },
            { L"vr", L"picture_gain", L"1" },
            { L"vr", L"picture_lut", L"" },
            { L"vr", L"picture_lut_strength", L"1" },
            { L"vr", L"picture_posterize", L"0" },
            { L"vr", L"movie_widen_4x3", L"1" },
            { L"vr", L"body_soft_sway_hz", L"3.5" },
            { L"vr", L"body_soft_damping", L"0.65" },
            { L"vr", L"body_soft_stretch", L"0.12" },
            { L"vr", L"body_soft_ripple", L"0.12" },
            { L"vr", L"stereo", L"1" },
            { L"vr", L"stereo_same_frame", L"1" },
            { L"vr", L"stereo_dxvk", L"1" },
            { L"vr", L"xr_async_end", L"1" },
            { L"vr", L"stereo_lock_pose", L"1" },
            { L"vr", L"head_tracking", L"1" },
            { L"vr", L"head_rotation", L"1" },
            { L"vr", L"head_position", L"1" },
            { L"vr", L"hmd_drives_camera", L"1" },
            { L"vr", L"hmd_drives_position", L"1" },
            { L"vr", L"hmd_aim", L"1" },
            { L"vr", L"gaze_target", L"1" },
            { L"vr", L"gaze_target_degrees", L"25" },
            { L"vr", L"world_scale", L"291" },
            { L"vr", L"head_rotation_scale", L"1.0" },
            { L"vr", L"head_position_scale", L"1.0" },
            { L"vr", L"level_horizon", L"1" },
            { L"vr", L"camera_auto_center", L"0" },
            { L"vr", L"camera_shake", L"0" },
            { L"vr", L"first_person", L"0" },
            { L"vr", L"first_person_tracked_hands", L"1" },
            { L"vr", L"first_person_arm_stretch", L"1.5" },
            { L"vr", L"first_person_body", L"full" },
            { L"vr", L"hand_model", L"2" },
            { L"vr", L"first_person_mantle_smoothing", L"1" },
            { L"vr", L"physical_crouch", L"1" },
            { L"vr", L"auto_secure_catch", L"off" },
            { L"vr", L"msaa", L"4" },
            { L"vr", L"anisotropic_filtering", L"16" },
            { L"vr", L"first_person_object_culling", L"frustum" },
            { L"vr", L"terrain_culling", L"frustum" },
            { L"vr", L"depth_of_field", L"off" },
            { L"vr", L"fullscreen_effects", L"off" },
            { L"vr", L"fsaa", L"on" },
            { L"vr", L"comfort_vignette", L"off" },
            { L"vr", L"third_person_mode", L"all" },
            { L"vr", L"third_person_smoothing", L"0.12" },
            { L"vr", L"shoulder_distance", L"1.3" },
            { L"vr", L"shoulder_height", L"0.0" },
            { L"vr", L"shoulder_side", L"0.35" },
            { L"vr", L"board_lara_height_cm", L"15" },
            { L"vr", L"board_distance", L"0.5" },
            { L"vr", L"board_height", L"0.35" },
            { L"vr", L"classic_zoom", L"0.51" },
            { L"vr", L"shoulder_zoom", L"0.74" },
            { L"vr", L"board_zoom", L"0.56" },
            { L"vr", L"classic_zoom_speed", L"2.5" },
            { L"vr", L"board_god_hand", L"1" },
            { L"vr", L"board_leash", L"0" },
            { L"vr", L"board_leash_height", L"0.1" },
            { L"vr", L"board_follow_lara", L"0" },
            { L"vr", L"god_head_zone", L"0.3" },
            { L"vr", L"god_claim_zone", L"0.6" },
            { L"vr", L"god_arm_zone", L"0.25" },
            { L"vr", L"god_arm_lead", L"1" },
            { L"vr", L"god_hang_arm", L"0" },
            { L"vr", L"god_arms_limp", L"0" },
            { L"vr", L"god_throw", L"1" },
            { L"vr", L"god_throw_strength", L"1" },
            { L"vr", L"god_throw_max_speed", L"6" },
            { L"vr", L"god_throw_gravity", L"9.81" },
            { L"vr", L"god_land_anim", L"-1" },
            { L"vr", L"god_drop_height", L"1" },
            { L"vr", L"god_drop_min", L"0.15" },
            { L"vr", L"god_stretch_range", L"0" },
            { L"vr", L"god_stretch_start", L"40" },
            { L"vr", L"god_throw_velocity", L"1" },
            { L"vr", L"god_throw_bounce", L"0.3" },
            { L"vr", L"god_throw_friction", L"0.5" },
            { L"vr", L"god_throw_radius", L"1" },
            { L"vr", L"god_ragdoll", L"1" },
            { L"vr", L"god_knee_bend", L"12" },
            { L"vr", L"god_throw_spin", L"1" },
            { L"vr", L"god_two_hands", L"1" },
            { L"vr", L"god_torso", L"1" },
            { L"vr", L"god_torso_max_height", L"1.39" },
            { L"vr", L"god_torso_facing", L"0.3" },
            { L"vr", L"god_torso_radius", L"0.15" },
            { L"vr", L"god_torso_margin", L"0.01" },
            { L"vr", L"god_torso_lower", L"0" },
            { L"vr", L"god_torso_grace", L"0.4" },
            { L"vr", L"god_torso_fist_first", L"1" },
            { L"vr", L"god_fist_block_height", L"0.6" },
            { L"vr", L"god_torso_throw_scale", L"1" },
            { L"vr", L"god_torso_spin", L"0.25" },
            { L"vr", L"god_zone_debug", L"0" },
            { L"vr", L"god_zone_scale", L"1" },
            { L"vr", L"god_grab_pose", L"1" },
            { L"vr", L"view_switch_hold", L"0.4" },
            { L"vr", L"stick_height_speed", L"0.4" },
            { L"vr", L"board_zoom_speed", L"1" },
            { L"vr", L"board_scale_speed", L"0.7" },
            { L"vr", L"camera_speed", L"1" },
            { L"vr", L"god_drag_hand", L"0" },
            { L"vr", L"body_push", L"1" },
            { L"vr", L"body_push_strength", L"1" },
            { L"vr", L"body_push_hz", L"2.5" },
            { L"vr", L"body_push_damping", L"0.9" },
            { L"vr", L"god_swat", L"1" },
            { L"vr", L"god_swat_speed", L"2.8" },
            { L"vr", L"board_rope_turn", L"0" },
            { L"vr", L"body_push_head_degrees", L"6" },
            { L"vr", L"body_push_chest_degrees", L"4" },
            { L"vr", L"body_push_waist_degrees", L"3" },
            { L"vr", L"body_push_arm_degrees", L"8" },
            { L"vr", L"body_push_hips_degrees", L"3" },
            { L"vr", L"body_push_leg_degrees", L"2" },
            { L"vr", L"body_push_soft", L"0" },
            { L"vr", L"body_rear", L"1" },
            { L"vr", L"body_rear_hz", L"3.5" },
            { L"vr", L"body_rear_damping", L"0.49" },
            { L"vr", L"body_rear_gain", L"0.28" },
            { L"vr", L"body_rear_max_cm", L"1.3" },
            { L"vr", L"body_rear_side", L"0.45" },
            { L"vr", L"body_rear_back", L"0.02" },
            { L"vr", L"body_rear_up", L"0.93" },
            { L"vr", L"body_rear_fullness_cm", L"0.5" },
            { L"vr", L"body_rear_limit_cm", L"0.9" },
            { L"vr", L"body_rear_size", L"1.21" },
            { L"vr", L"body_rear_width", L"1.12" },
            { L"vr", L"body_rear_height", L"1.01" },
            { L"vr", L"body_rear_spread_cm", L"8" },
            { L"vr", L"body_rear_core", L"0.14" },
            { L"vr", L"body_rear_lift_cm", L"-1.8" },
            { L"vr", L"body_rear_inward", L"0.12" },
            { L"vr", L"body_rear_touch_cm", L"2" },
            { L"vr", L"body_rear_cleft_cm", L"0.15" },
            { L"vr", L"body_rear_cleft_width_cm", L"2" },
            { L"vr", L"body_rear_seam_cm", L"1" },
            { L"vr", L"body_rear_debug", L"0" },
            { L"vr", L"body_rear_test_cm", L"0" },
            { L"vr", L"body_rear_dent", L"0.62" },
            { L"vr", L"body_rear_motion", L"1" },
            { L"vr", L"body_rear_event_cm", L"2" },
            { L"vr", L"body_rear_flare_cm", L"0.2" },
            { L"vr", L"body_rear_flare_start_cm", L"3.9" },
            { L"vr", L"body_rear_cleft_close_cm", L"0.1" },
            { L"vr", L"body_rear_seam_inset_cm", L"0" },
            { L"vr", L"body_rear_up_speed", L"1.73" },
            { L"vr", L"body_rear_up_damping", L"1.41" },
            { L"vr", L"body_rear_stride", L"0.47" },
            { L"vr", L"camera_collision", L"1" },
            { L"vr", L"board_camera_collision", L"1" },
            { L"vr", L"first_person_no_spread", L"1" },
            { L"vr", L"weapon_recoil", L"1.0" },
            { L"vr", L"weapon_haptics", L"1" },
            { L"vr", L"shake_rumble", L"1" },
            { L"vr", L"roomscale", L"1" },
            { L"vr", L"roomscale_deadzone", L"0.15" },
            { L"vr", L"roomscale_walk", L"1" },
            { L"vr", L"wall_touch", L"1" },
            { L"vr", L"water_reflection", L"1" },
            { L"vr", L"water_effects", L"1" },
            { L"vr", L"water_waves", L"1" },
            { L"vr", L"water_wave_size", L"0.6" },
            { L"vr", L"wall_touch_max_speed", L"2.6" },
            { L"vr", L"first_person_hardcore", L"0" },
            { L"vr", L"first_person_hardcore_threshold", L"20" },
            { L"vr", L"hand_collision", L"0" },
            { L"vr", L"hand_body_collision", L"1" },
            { L"vr", L"body_spring", L"1" },
            { L"vr", L"body_spring_angle", L"4" },
            { L"vr", L"body_soft", L"1" },
            { L"vr", L"body_soft_angle", L"4" },
            { L"developer", L"function_keys", L"1" },
            { L"vr", L"imgui_panel", L"1" },
            { L"vr", L"cutscene_mode", L"normal" },
            { L"vr", L"cutscene_screen_width", L"3.0" },
            { L"vr", L"cutscene_screen_height", L"0" },
            { L"vr", L"cutscene_screen_distance", L"2.5" },
            { L"vr", L"cutscene_scale", L"auto" },
            { L"vr", L"gameplay_theatre", L"0" },
            { L"vr", L"theatre_backdrop", L"000000" },
            { L"vr", L"board_diorama", L"0" },
            { L"vr", L"board_diorama_round", L"0" },
            { L"vr", L"board_round_diameter", L"0.5" },
            { L"vr", L"board_round_below", L"0.1" },
            { L"vr", L"board_round_base", L"1" },
            { L"vr", L"board_round_base_size", L"1.0" },
            { L"vr", L"board_diorama_width", L"0.6" },
            { L"vr", L"board_diorama_depth", L"0.6" },
            { L"vr", L"board_diorama_height", L"0.45" },
            { L"vr", L"board_diorama_below", L"0.15" },
            { L"controls", L"gear_cross_x_rate", L"1.0" },
            { L"controls", L"control_scheme", L"interaction" },
            { L"controls", L"gear_menu", L"radial" },
            { L"controls", L"stick_walk", L"1" },
            { L"controls", L"ladder_climb", L"physics" },
            { L"controls", L"ledge_climb", L"physics" },
            { L"controls", L"finger_tracking", L"0" },
            { L"controls", L"finger_rest_curl", L"0.07" },
            { L"controls", L"reset_controller_tuning_on_load", L"0" },
            { L"controls", L"stick_walk_threshold", L"0.7" },
            { L"controls", L"walk_key", L"shift" },
            { L"vr", L"first_person_eye_height", L"70" },
            { L"vr", L"first_person_smoothing", L"0.08" },
            { L"vr", L"ui_passthrough", L"1" },
            { L"vr", L"menu_world_locked", L"1" },
            { L"vr", L"pause_world_locked", L"1" },
            { L"vr", L"menu_distance", L"2" },
            { L"vr", L"menu_pointer", L"1" },
            { L"vr", L"menu_platform", L"1" },
            { L"vr", L"menu_platform_size", L"9.7" },
            { L"vr", L"menu_platform_height", L"1.51" },
            { L"vr", L"menu_platform_turn", L"-16" },
            { L"vr", L"menu_platform_scenery", L"0" },
            { L"vr", L"menu_layout", L"1" },
            { L"vr", L"menu_style", L"1" },
            { L"vr", L"menu_opacity", L"0.75" },
            { L"vr", L"menu_blur", L"1" },
            { L"vr", L"menu_turn", L"8" },
            { L"vr", L"menu_lara_distance", L"2.2" },
            { L"vr", L"menu_lara_side", L"30" },
            { L"vr", L"menu_lara_turn", L"0" },
            { L"vr", L"menu_lara_up", L"0" },
            { L"vr", L"menu_model_distance", L"0.75" },
            { L"vr", L"menu_scene_turn", L"0" },
            { L"vr", L"photo_fov", L"110" },
            { L"vr", L"hide_gameplay_hud", L"0" },
            { L"vr", L"tp_scale_control", L"sliders" },
            { L"vr", L"ui_scale", L"0.6" },
            { L"vr", L"hud_scale", L"0.6" },
            { L"vr", L"binocular_scale", L"0.6" },
            { L"vr", L"hud_follow_degrees", L"90" },
            { L"vr", L"hud_follow", L"0.85" },
            { L"vr", L"hud_lock_height", L"1" },
            { L"vr", L"hud_height_degrees", L"10" },
            { L"vr", L"overlay_vr_distance", L"1.0" },
            { L"vr", L"overlay_vr_width_degrees", L"38" },
            { L"vr", L"overlay_vr_yaw_degrees", L"15" },
            { L"vr", L"overlay_vr_pitch_degrees", L"-10" },
            { L"vr", L"overlay_vr_open_hold", L"0.6" },
            { L"vr", L"overlay_show_advanced", L"0" },
            { L"vr", L"overlay_body_debug", L"0" },
            { L"vr", L"overlay_god_debug", L"0" },
            { L"vr", L"cull_fov_degrees", L"120" },

            { L"controls", L"controllers", L"1" },
            { L"controls", L"left_handed", L"0" },
            { L"controls", L"mirror_controls", L"0" },
            { L"controls", L"weapon_draw", L"auto" },
            { L"controls", L"two_handed_guns", L"1" },
            { L"controls", L"pistol_mode", L"akimbo" },
            { L"controls", L"aim_mode", L"hand" },
            { L"controls", L"turn_mode", L"smooth" },
            { L"controls", L"push_faces_object", L"1" },
            { L"controls", L"face_ledges", L"1" },
            { L"controls", L"invert_turn", L"0" },
            { L"controls", L"snap_turn_degrees", L"30" },
            { L"controls", L"smooth_turn_speed", L"120" },
            { L"controls", L"bike_handlebars", L"1" },
            { L"controls", L"bike_steer_range", L"0.10" },
            { L"controls", L"bike_twist_range", L"30" },
            { L"controls", L"bike_handlebar_markers", L"0" },
            { L"controls", L"two_handed_mode", L"auto" },
            { L"controls", L"two_handed_grip_distance", L"0.30" },
            { L"controls", L"two_handed_radius", L"0.15" },
            { L"controls", L"two_handed_release_radius", L"0.22" },
            { L"controls", L"controller_aim", L"1" },
            { L"controls", L"gyro_aim", L"0" },
            { L"controls", L"gyro_sensitivity", L"1.0" },
            { L"controls", L"gyro_limit_degrees", L"40" },
            { L"controls", L"vr_crosshair", L"1" },
            { L"vr", L"view_prescale_fix", L"1" },
            { L"controls", L"look_speed", L"900" },
            { L"controls", L"look_vertical", L"1" },

            { L"developer", L"hand_left_x", L"0" },
            { L"developer", L"hand_left_y", L"0" },
            { L"developer", L"hand_left_z", L"0" },
            { L"developer", L"hand_right_x", L"0" },
            { L"developer", L"hand_right_y", L"0" },
            { L"developer", L"hand_right_z", L"0" },
            { L"developer", L"hand_left_rot_x", L"0" },
            { L"developer", L"hand_left_rot_y", L"0" },
            { L"developer", L"hand_left_rot_z", L"0" },
            { L"developer", L"hand_right_rot_x", L"0" },
            { L"developer", L"hand_right_rot_y", L"0" },
            { L"developer", L"hand_right_rot_z", L"0" },
            { L"developer", L"hand_tuning_debug", L"0" },
            { L"developer", L"first_person_belt_height", L"12" },
            { L"developer", L"ledge_grab_height", L"0.12" },
            { L"developer", L"ledge_grab_debug_draw", L"0" },
            { L"developer", L"holster_debug_draw", L"0" },
            { L"developer", L"gear_tuning", L"0" },
            { L"developer", L"aim_tuning_debug", L"0" },
            { L"developer", L"grip_prompt_scale", L"0.25" },
            { L"developer", L"perf_sampler", L"0" },
        };

        const wchar_t* kTemplate =
            L"; Tomb Raider: Legend VR settings\r\n"
            L"; Delete this file to recreate the current defaults.\r\n"
            L"; Rendering resolution is controlled by SteamVR's per-application setting.\r\n"
            L"; Restart the game after changing it.\r\n"
            L"\r\n"
            L"[general]\r\n"
            L"; auto uses d3d9_dxvk.dll when installed; dxvk requires it; system is flat test mode.\r\n"
            L"backend = auto\r\n"
            L"logging = 1\r\n"
            L"force_windowed = 1\r\n"
            L"; 0 fits the mirror window to the monitor. Set both for an exact client size.\r\n"
            L"window_width = 0\r\n"
            L"window_height = 0\r\n"
            L"window_borderless = 0\r\n"
            L"release_cursor_unfocused = 1\r\n"
            L"\r\n"
            L"[vr]\r\n"
            L"; 0 is the untouched flat-game baseline.\r\n"
            L"enabled = 1\r\n"
            L"submit = 1\r\n"
            L"; VR runtime: openxr (no fallback, so a failed start is visible), auto\r\n"
            L"; (OpenXR, or OpenVR / SteamVR if OpenXR cannot start or\r\n"
            L"; openxr_loader.dll is missing), or openvr. Needs a game restart.\r\n"
            L"vr_runtime = auto\r\n"
            L"; OpenXR runtime manifest (a 32-bit one). Empty uses the registered runtime.\r\n"
            L"xr_runtime_json =\r\n"
            L"; 1 waits for the GPU copy into the headset's image before handing it over.\r\n"
            L"xr_copy_wait = 1\r\n"
            L"; 0 = use the runtime's own OpenXR grip pose (Quest / Virtual Desktop).\r\n"
            L"; 1 = convert it to SteamVR's grip pose (Reverb G2 and Touch only).\r\n"
            L"xr_grip_match_openvr = 1\r\n"
            L"; 1 = movies, menus and loading screens drawn at 4:3; 0 = they fill the\r\n"
            L"; headset view (about 0.7x as wide as they should be).\r\n"
            L"movie_widen_4x3 = 1\r\n"
            L"stereo = 1\r\n"
            L"; Both eyes in one game frame. Keep Depth of Field and Fullscreen Effects off.\r\n"
            L"stereo_same_frame = 1\r\n"
            L"; 1 = DXVK draws the second eye itself (faster; needs the matching\r\n"
            L"; d3d9_dxvk.dll). 0 if one eye looks wrong. Needs a game restart.\r\n"
            L"stereo_dxvk = 1\r\n"
            L"; 1 = frames go to the headset from a thread of their own (faster). 0 if\r\n"
            L"; you see judder, freezes or crashes. Needs a game restart.\r\n"
            L"xr_async_end = 1\r\n"
            L"stereo_lock_pose = 1\r\n"
            L"\r\n"
            L"head_tracking = 1\r\n"
            L"head_rotation = 1\r\n"
            L"head_position = 1\r\n"
            L"hmd_drives_camera = 1\r\n"
            L"hmd_drives_position = 1\r\n"
            L"hmd_aim = 1\r\n"
            L"; Third person: lock-on picks the target nearest the centre of\r\n"
            L"; your view, within this many degrees (else the game's pick).\r\n"
            L"gaze_target = 1\r\n"
            L"gaze_target_degrees = 25\r\n"
            L"; Lara measures about 510 game units / 1.75 metres.\r\n"
            L"world_scale = 291\r\n"
            L"head_rotation_scale = 1.0\r\n"
            L"head_position_scale = 1.0\r\n"
            L"level_horizon = 1\r\n"
            L"camera_auto_center = 0\r\n"
            L"camera_shake = 0\r\n"
            L"; EXPERIMENTAL: move the view to Lara's head and hide her head render group.\r\n"
            L"; 0 preserves the normal third-person game exactly.\r\n"
            L"first_person = 0\r\n"
            L"; Experimental hands cut from Lara's source mesh at controller poses.\r\n"
            L"first_person_tracked_hands = 1\r\n"
            L"; Full body: how much her arms may lengthen to reach a controller past\r\n"
            L"; her reach: a small shoulder reach, then the upper arm and forearm\r\n"
            L"; lengthen evenly (not the wrist). 1 = off (the gap opens at the\r\n"
            L"; wrist). 1 to 2.\r\n"
            L"first_person_arm_stretch = 1.5\r\n"
            L"; hands = only Lara's hands are drawn in first person; full = her\r\n"
            L"; whole body (head removed), arms bent to reach the controllers.\r\n"
            L"first_person_body = full\r\n"
            L"; 2 = hands pivot in the palm on SteamVR's grip pose; the left hand\r\n"
            L"; mirrors the tuned right hand. 1 = the original hand placement.\r\n"
            L"hand_model = 2\r\n"
            L"; 1 keeps the view at standing height while Lara kneels at the top\r\n"
            L"; of a ledge pull-up; 0 follows the game's raw mantle animation.\r\n"
            L"first_person_mantle_smoothing = 1\r\n"
            L"; 1 = crouching for real (about 35 cm down) makes Lara crouch.\r\n"
            L"physical_crouch = 1\r\n"
            L"; One-hand catches (the game's quick grab prompt) in first person:\r\n"
            L"; off = grab the hold to secure it, bars = swing bars secure\r\n"
            L"; themselves, all = ledges and bars secure themselves.\r\n"
            L"auto_secure_catch = off\r\n"
            L"; Most anti-aliasing samples the game may use when FSAA is on\r\n"
            L"; (fsaa above): 0 (off), 2, 4 or 8. The game picks the most offered; 8 on\r\n"
            L"; a VR-sized image costs the GPU heavily. Takes effect at start-up.\r\n"
            L"msaa = 4\r\n"
            L"; Anisotropic texture filtering forced on every texture (DXVK\r\n"
            L"; only): floors and walls seen at an angle stay sharp further\r\n"
            L"; away. 0 = the game's own filtering, or 2, 4, 8, 16. Takes\r\n"
            L"; effect at start-up.\r\n"
            L"anisotropic_filtering = 16\r\n"
            L"; First-person object culling: frustum culls objects against the wide\r\n"
            L"; headset view (much faster); open draws every object in a visible\r\n"
            L"; room, also behind you. F2 switches it in game.\r\n"
            L"first_person_object_culling = frustum\r\n"
            L"; Terrain culling: frustum culls terrain strips against the wide\r\n"
            L"; headset view (much faster); open draws every strip of a visible\r\n"
            L"; room (try it if small terrain pieces ever vanish). Shift+F2.\r\n"
            L"terrain_culling = frustum\r\n"
            L"; Depth of field: off (recommended in VR: it is a flat-screen blur\r\n"
            L"; pass), on, or game (keep the launcher's setting). Read at start.\r\n"
            L"depth_of_field = off\r\n"
            L"; Fullscreen Effects (the game's glow/bloom): off (recommended\r\n"
            L"; in VR: it softens the view and treats both eyes as one\r\n"
            L"; picture), on, or game (keep the launcher's setting).\r\n"
            L"fullscreen_effects = off\r\n"
            L"; Anti-aliasing (the game's FSAA): on, off, or game (keep the\r\n"
            L"; launcher's setting). How strong is set by msaa below.\r\n"
            L"fsaa = on\r\n"
            L"; Darkens the edge of view: off, jumps (jumping and rolling) or\r\n"
            L"; full (any movement, shimmying, climbing and smooth turning).\r\n"
            L"comfort_vignette = off\r\n"
            L"; Third-person camera: classic (the game's camera, smoothed),\r\n"
            L"; shoulder (close behind Lara, life size) or board (Lara a few\r\n"
            L"; inches tall on a tabletop world); all = start in classic and let\r\n"
            L"; the view switch cycle classic, shoulder, board, first person.\r\n"
            L"third_person_mode = all\r\n"
            L"; The view the game starts in: first, classic, shoulder or board.\r\n"
            L"; Left out: first person if first_person = 1, else the third-person\r\n"
            L"; mode above (classic with all).\r\n"
            L"; start_view = classic\r\n"
            L"; Seconds the third-person camera position takes to catch up.\r\n"
            L"third_person_smoothing = 0.12\r\n"
            L"; Reset view puts each third-person camera back to these defaults\r\n"
            L"; (the stick and palm sliders move it from there until the next\r\n"
            L"; reset). Zoom: camera distance multiples, 0.3 .. 1.5.\r\n"
            L"classic_zoom = 0.51\r\n"
            L"shoulder_zoom = 0.74\r\n"
            L"board_zoom = 0.56\r\n"
            L"; Shoulder camera, metres: behind, above and to the right.\r\n"
            L"shoulder_distance = 1.3\r\n"
            L"shoulder_height = 0.0\r\n"
            L"shoulder_side = 0.35\r\n"
            L"; Board camera: Lara's apparent height (cm), and where you sit\r\n"
            L"; from her in table metres (back, up).\r\n"
            L"board_lara_height_cm = 15\r\n"
            L"board_distance = 0.5\r\n"
            L"board_height = 0.35\r\n"
            L"; Board mode cheats: pinch Lara up, stand her on a palm, flick\r\n"
            L"; her over (hold Y). Needs board mode, immersive controls and\r\n"
            L"; third person too.\r\n"
            L"board_god_hand = 1\r\n"
            L"; live: board view (god mode), how far Lara can run from the board's\r\n"
            L"; centre before the table is pulled after her, in table metres.\r\n"
            L"; 0 = the old 12 cm leash. 0 .. 2.\r\n"
            L"board_leash = 0\r\n"
            L"; live: board view, how far she can go up or down from the board's centre\r\n"
            L"; before its height follows, in table metres. 0 = at once. 0 .. 1.\r\n"
            L"board_leash_height = 0.1\r\n"
            L"; live: board view heading. 0 = the board keeps its own heading (the\r\n"
            L"; right stick and a recentre turn it, Lara never does) and the move\r\n"
            L"; stick follows the headset; 1 = it turns with the game's camera,\r\n"
            L"; which swings round behind Lara.\r\n"
            L"board_follow_lara = 0\r\n"
            L"; live: board view on a rope, pole or grapple. 0 = the board keeps its\r\n"
            L"; heading; 1 = the board turns with Lara there.\r\n"
            L"board_rope_turn = 0\r\n"
            L"; live: god mode (board view with board_god_hand), the pick-up zone round\r\n"
            L"; her head, metres at her size. 0.05 .. 1.\r\n"
            L"god_head_zone = 0.3\r\n"
            L"; live: god mode, a hand this close to her body (metres at her size)\r\n"
            L"; keeps its grip and trigger from the game. 0 .. 3.\r\n"
            L"god_claim_zone = 0.6\r\n"
            L"; live: god mode, a grip this close to one of her arms (metres at her\r\n"
            L"; size) holds that arm instead of her head. 0 = no arm grab. 0 .. 0.5.\r\n"
            L"god_arm_zone = 0.25\r\n"
            L"; live: god mode, 1 = holding her arm, only the arm follows your hand\r\n"
            L"; until you pull past her reach, then she hangs from that wrist.\r\n"
            L"; 0 = she is lifted by the arm at once.\r\n"
            L"god_arm_lead = 1\r\n"
            L"; live: god mode pick-up, 1 = Legend's old way: the dangle animation,\r\n"
            L"; hanging by her wrist. 0 = she hangs from where you pinched her.\r\n"
            L"god_hang_arm = 0\r\n"
            L"; live: god mode, 1 = her arms hang limp while she is held.\r\n"
            L"god_arms_limp = 0\r\n"
            L"; live: god mode, let go mid-swing and she flies off your hand, arcs and\r\n"
            L"; lands where she hits the level. 0 = always put down where you let go.\r\n"
            L"god_throw = 1\r\n"
            L"; live: god mode, a throw's speed: your hand's speed times this. 0.2 .. 3.\r\n"
            L"god_throw_strength = 1\r\n"
            L"god_throw_max_speed = 6\r\n"
            L"; live: god mode, a thrown Lara's gravity, m/s^2 at your size. 1 .. 30.\r\n"
            L"god_throw_gravity = 9.81\r\n"
            L"; live: god mode, a thrown Lara landing plays this animation of hers (the\r\n"
            L"; game's own, by number). -1 = none. -1 .. 4000.\r\n"
            L"god_land_anim = -1\r\n"
            L"; live: god mode, let go over a floor and she falls from where you held\r\n"
            L"; her, but from no higher than this above the floor (metres at her size).\r\n"
            L"; 0 = set straight down on the floor. 0 .. 5.\r\n"
            L"god_drop_height = 1\r\n"
            L"; live: god mode, let go and she is left at least this high above the\r\n"
            L"; floor (metres at her size) however little you lifted her, so even a\r\n"
            L"; light let-go is the game's own fall. 0 = exactly where held. 0 .. 1.\r\n"
            L"god_drop_min = 0.15\r\n"
            L"; live: board view, arm stretch for the god hands. Within\r\n"
            L"; god_stretch_start (real cm) of a point 20 cm below your head the hand\r\n"
            L"; sits on the controller; past it the hand reaches out faster than your\r\n"
            L"; arm, this many real metres further once the arm is 30 cm past the\r\n"
            L"; start (about fully out), up to 4x that but never more than 2 m.\r\n"
            L"; 0 = off. 0 .. 5.\r\n"
            L"god_stretch_range = 0\r\n"
            L"; live: where the arm stretch starts, real cm from a point below your\r\n"
            L"; head. 15 .. 80.\r\n"
            L"god_stretch_start = 40\r\n"
            L"; live: god mode, a throw's release speed: 1 = your hand's fastest 5-frame\r\n"
            L"; average of the last 0.15 s (a jitter spike or the backswing ignored);\r\n"
            L"; 0 = the old peak.\r\n"
            L"god_throw_velocity = 1\r\n"
            L"; live: god mode, a thrown Lara bouncing off a wall or ceiling keeps this\r\n"
            L"; much of her speed into it (0 = she stops dead, 1 = a full bounce). 0 .. 1.\r\n"
            L"god_throw_bounce = 0.3\r\n"
            L"; live: god mode, ... and loses this much of her speed along it. 0 .. 1.\r\n"
            L"god_throw_friction = 0.5\r\n"
            L"; live: god mode, the size of the ball round a thrown Lara's middle that\r\n"
            L"; hits the level (1 = a third of her height). 0.3 .. 2.\r\n"
            L"god_throw_radius = 1\r\n"
            L"; live: god mode, held or thrown her limbs swing loose on their own\r\n"
            L"; pendulums: this times the default swing. 0 = her limbs turn with her\r\n"
            L"; body. 0 .. 2.\r\n"
            L"god_ragdoll = 1\r\n"
            L"; live: god mode, held or thrown, her knees bend this many degrees (more\r\n"
            L"; as a thigh swings forward). 0 .. 45.\r\n"
            L"god_knee_bend = 12\r\n"
            L"; live: god mode, a throw sets her tumbling: rad/s per m/s of the throw\r\n"
            L"; across. 0 = she only keeps the swing she had. 0 .. 4.\r\n"
            L"god_throw_spin = 1\r\n"
            L"; live: god mode, holding her by one arm (god_drag_hand), grab her other\r\n"
            L"; arm with your other hand and she hangs below both hands. 0 = one hand.\r\n"
            L"god_two_hands = 1\r\n"
            L"; live: god mode, 1 = a fist with its palm toward her torso, while she\r\n"
            L"; looks small to you (god_torso_max_height), holds her as a doll that\r\n"
            L"; follows the hand, limbs swinging; let go with a swing and she is\r\n"
            L"; tossed, slowly and she is put down. Needs god_grab_pose. 0 = off.\r\n"
            L"god_torso = 1\r\n"
            L"; live: the torso grab works while she looks at most this tall to you,\r\n"
            L"; in metres. 0.05 .. 3.\r\n"
            L"god_torso_max_height = 1.39\r\n"
            L"; live: the torso grab's palm must face her torso: palm normal dotted\r\n"
            L"; with the way to her spine at least this (0 = any, 1 = dead on).\r\n"
            L"; 0 .. 1.\r\n"
            L"god_torso_facing = 0.3\r\n"
            L"; live: the torso grab zone's radius round her spine, metres at her\r\n"
            L"; size. 0.05 .. 1.\r\n"
            L"god_torso_radius = 0.15\r\n"
            L"; live: ... plus this margin, metres at her size. 0 .. 0.3.\r\n"
            L"god_torso_margin = 0.01\r\n"
            L"; live: the torso grab zone slid down her spine toward her hips, metres\r\n"
            L"; at her size (the hold is unchanged). 0 .. 0.5.\r\n"
            L"god_torso_lower = 0\r\n"
            L"; live: a fist may close this many seconds after the palm was last\r\n"
            L"; aimed at her torso (closing moves the palm). 0 .. 1.\r\n"
            L"god_torso_grace = 0.4\r\n"
            L"; live: 1 = a squeezed fist is the torso grab's, never a soft-part\r\n"
            L"; hold (chest, rear) while she is smaller than god_fist_block_height:\r\n"
            L"; only a pinch holds a part. 0 = a fist may hold parts.\r\n"
            L"god_torso_fist_first = 1\r\n"
            L"; live: ... the height (metres, to you) under which a fist never holds a\r\n"
            L"; part. 0 = never blocks. 0 .. 3.\r\n"
            L"god_fist_block_height = 0.6\r\n"
            L"; live: a torso toss's speed is your hand's speed times this. 0 = no\r\n"
            L"; toss (she is always put down). 0 .. 3.\r\n"
            L"god_torso_throw_scale = 1\r\n"
            L"; live: a torso toss tumbles at this fraction of your hand's turn.\r\n"
            L"; 0 .. 2.\r\n"
            L"god_torso_spin = 0.25\r\n"
            L"; live: 1 = draw every grab zone as a wireframe in the headset (torso\r\n"
            L"; green, head magenta, arms orange, your hand's points white).\r\n"
            L"god_zone_debug = 0\r\n"
            L"; live: multiplies every grab zone and its wireframe (head, arm,\r\n"
            L"; torso). 0.25 .. 4.\r\n"
            L"god_zone_scale = 1\r\n"
            L"; live: god mode, 1 = you grab with your hand's pose: a pinch (trigger\r\n"
            L"; and thumb down) or a fist (trigger and grip); the grip alone only\r\n"
            L"; points and presses. Needs finger_tracking. 0 = the grip button grabs.\r\n"
            L"god_grab_pose = 1\r\n"
            L"; live: control_scheme = controller, third-person views. Holding the\r\n"
            L"; right stick's click this many seconds switches the view; a quick\r\n"
            L"; click resets the angle (recentres). 0.15 .. 2.\r\n"
            L"view_switch_hold = 0.4\r\n"
            L"; live: shoulder and board views, hold the right stick in and push\r\n"
            L"; up/down to raise and lower the seat, metres a second at full tilt.\r\n"
            L"; 0 = off.\r\n"
            L"stick_height_speed = 0.4\r\n"
            L"; live: right stick up/down zooms to Lara (up = closer), e-folds a\r\n"
            L"; second at full tilt; saved as that view's zoom. 0 = off. 0 .. 5.\r\n"
            L"board_zoom_speed = 1\r\n"
            L"; live: classic view, hold the right stick in and push up/down to\r\n"
            L"; zoom, e-folds a second at full tilt. 0 = off. 0 .. 8.\r\n"
            L"classic_zoom_speed = 2.5\r\n"
            L"; live: board view, hold the right stick in and push left/right to\r\n"
            L"; scale the world (right = Lara smaller), e-folds a second at full\r\n"
            L"; tilt. 0 = off. 0 .. 5.\r\n"
            L"board_scale_speed = 0.7\r\n"
            L"; live: third-person views, multiplies every stick camera move:\r\n"
            L"; orbit, zoom, world scale and seat height. 0.1 .. 3.\r\n"
            L"camera_speed = 1\r\n"
            L"; live: EXPERIMENTAL, god mode: grab her hand or arm and drag her up\r\n"
            L"; like a ragdoll, hanging by IK. 0 = the head grab and Legend's dangle\r\n"
            L"; animation.\r\n"
            L"god_drag_hand = 0\r\n"
            L"; live: god mode, a hand leaning on her pushes her away: head, chest,\r\n"
            L"; waist, arms, hips and legs tilt a few degrees and come back. 0 = off.\r\n"
            L"body_push = 1\r\n"
            L"; live: how much any push tilts her. 0 .. 3.\r\n"
            L"body_push_strength = 1\r\n"
            L"; live: how quick the tilt is (spring Hz, 0.5 .. 6) and how damped\r\n"
            L"; (near 1 = no swing past rest; 0.2 .. 1.5).\r\n"
            L"body_push_hz = 2.5\r\n"
            L"body_push_damping = 0.9\r\n"
            L"; live: god mode, a hand hitting her faster than god_swat_speed (real\r\n"
            L"; m/s) knocks her down along its motion, as the Y flick does. 0 = off.\r\n"
            L"god_swat = 1\r\n"
            L"god_swat_speed = 2.8\r\n"
            L"; live: the most each part tilts, in degrees. Head 0 .. 20, chest and\r\n"
            L"; waist 0 .. 15, arms 0 .. 25, hips 0 .. 15, legs 0 .. 8.\r\n"
            L"body_push_head_degrees = 6\r\n"
            L"body_push_chest_degrees = 4\r\n"
            L"body_push_waist_degrees = 3\r\n"
            L"body_push_arm_degrees = 8\r\n"
            L"body_push_hips_degrees = 3\r\n"
            L"body_push_leg_degrees = 2\r\n"
            L"; live: a hand on her chest or rear pushes her whole body only this\r\n"
            L"; share as hard (the soft part gives instead). 0 .. 1.\r\n"
            L"body_push_soft = 0\r\n"
            L"; live: her buttocks: each cheek is a mass on a spring that lags and\r\n"
            L"; settles as she moves. 0 = off.\r\n"
            L"body_rear = 1\r\n"
            L"; live: how fast a cheek bounces, Hz (lower = softer, slower). 0.5 .. 8.\r\n"
            L"body_rear_hz = 3.5\r\n"
            L"; live: how quickly a bounce dies away (damping ratio). 0.05 .. 1.5.\r\n"
            L"body_rear_damping = 0.49\r\n"
            L"; live: how much of the cheeks' lag is shown. 0 = none. 0 .. 3.\r\n"
            L"body_rear_gain = 0.28\r\n"
            L"; live: the most a cheek can lag behind, cm at her size. 0 .. 8.\r\n"
            L"body_rear_max_cm = 1.3\r\n"
            L"; live: how much motion is kept along each of her axes: side to side,\r\n"
            L"; back and forth, up and down. 0 .. 2 each.\r\n"
            L"body_rear_side = 0.45\r\n"
            L"body_rear_back = 0.02\r\n"
            L"body_rear_up = 0.93\r\n"
            L"; live: baseline fullness, cm at her size: how far the cheeks stand out\r\n"
            L"; at rest (minus = slimmer). The other sizes only change the region\r\n"
            L"; that moves. -2 .. 5.\r\n"
            L"body_rear_fullness_cm = 0.5\r\n"
            L"; live: the absolute most any point of the cheeks moves from rest, cm at\r\n"
            L"; her size, whatever the gain or a hand's pull: eased toward it\r\n"
            L"; (tanh), never stopping dead at it. 0.5 .. 8.\r\n"
            L"body_rear_limit_cm = 0.9\r\n"
            L"; live: size of the moved region round each cheek. 0.5 .. 2.\r\n"
            L"body_rear_size = 1.21\r\n"
            L"; live: its width and height, multiples of the size. 0.5 .. 2.\r\n"
            L"body_rear_width = 1.12\r\n"
            L"body_rear_height = 1.01\r\n"
            L"; live: the regions are fitted to her mesh; 8 = as fitted, more moves each\r\n"
            L"; one further out from her middle by (value - 8) cm. 0 .. 16.\r\n"
            L"body_rear_spread_cm = 8\r\n"
            L"; live: how much of the region moves fully before easing out. 0 .. 0.9.\r\n"
            L"body_rear_core = 0.14\r\n"
            L"; live: moves both regions up (+) or down (-), cm. -12 .. 12.\r\n"
            L"body_rear_lift_cm = -1.8\r\n"
            L"; live: how much motion INTO her body is kept. 0 .. 1.\r\n"
            L"body_rear_inward = 0.12\r\n"
            L"; live: god mode: grows (+) or shrinks (-) each glute's touch zone, cm.\r\n"
            L"; -3 .. 3.\r\n"
            L"body_rear_touch_cm = 2\r\n"
            L"; live: pulls the cleft between the glutes into her body, cm (0 .. 3),\r\n"
            L"; over this many cm either side (0.5 .. 6).\r\n"
            L"body_rear_cleft_cm = 0.15\r\n"
            L"body_rear_cleft_width_cm = 2\r\n"
            L"; live: the cut at her midline, cm; 0 = no cut. 0 .. 4.\r\n"
            L"body_rear_seam_cm = 1\r\n"
            L"; live: tuning aid: draws each cheek's region as lines. 1 = on.\r\n"
            L"body_rear_debug = 0\r\n"
            L"; live: tuning aid: pushes both cheeks this many cm back. -5 .. 5.\r\n"
            L"body_rear_test_cm = 0\r\n"
            L"; live: god mode: your fingertip dents her buttocks; the dent's size as a\r\n"
            L"; multiple of a fingertip, 0 = no dent. 0 .. 2.\r\n"
            L"body_rear_dent = 0.62\r\n"
            L"; live: the cheeks' springs on (1) or off (0); off keeps the shape\r\n"
            L"; (fullness, flare, cleft) but nothing moves or dents.\r\n"
            L"body_rear_motion = 1\r\n"
            L"; live: jumps, landings and being carried show at full strength: the\r\n"
            L"; axis amounts below 1 ease up to 1 as a cheek's lag grows to this\r\n"
            L"; length, cm. 0 = off. 0 .. 4.\r\n"
            L"body_rear_event_cm = 2\r\n"
            L"; live: hip flare, cm: fills the outer cheeks toward the hips as a\r\n"
            L"; stretch away from her middle that starts body_rear_flare_start_cm\r\n"
            L"; out, so the cleft keeps its width. -3 .. 5; start 0 .. 10.\r\n"
            L"body_rear_flare_cm = 0.2\r\n"
            L"body_rear_flare_start_cm = 3.9\r\n"
            L"; live: moves both cheeks toward her middle to close the gap at the\r\n"
            L"; cleft, cm. 0 .. 1.5.\r\n"
            L"body_rear_cleft_close_cm = 0.1\r\n"
            L"; live: moves the cut at her midline outward, cm: motion, fullness\r\n"
            L"; and flare fade out that much further from the middle. 0 .. 6.\r\n"
            L"body_rear_seam_inset_cm = 0\r\n"
            L"; live: the up-down spring apart from the sideways sway: its speed and\r\n"
            L"; damping as multiples of body_rear_hz / body_rear_damping. 1 = the\r\n"
            L"; same spring. Speed 0.25 .. 3, damping 0.25 .. 4.\r\n"
            L"body_rear_up_speed = 1.73\r\n"
            L"body_rear_up_damping = 1.41\r\n"
            L"; live: stride bounce: how much each cheek's spring follows its thigh\r\n"
            L"; (0 = the pelvis only), so her steps lift the cheeks in turn. 0 .. 1.\r\n"
            L"body_rear_stride = 0.47\r\n"
            L"; Third-person camera collision: the view stops short of rock\r\n"
            L"; and walls instead of passing into them (0 = allow clipping).\r\n"
            L"camera_collision = 1\r\n"
            L"; God mode (board view) camera collision; 0 = the board camera\r\n"
            L"; passes through walls. camera_collision = 0 turns it off too.\r\n"
            L"board_camera_collision = 1\r\n"
            L"; First person: no random bullet spread -- shots go exactly where\r\n"
            L"; the gun points (0 = keep the game's spread).\r\n"
            L"first_person_no_spread = 1\r\n"
            L"; Visual gun kick per shot: 0 = off, 1 = default, up to 2.\r\n"
            L"weapon_recoil = 1.0\r\n"
            L"; 1 = the firing controller vibrates on each shot.\r\n"
            L"weapon_haptics = 1\r\n"
            L"; 1 = the game's controller rumble (screen shakes, explosions)\r\n"
            L"; plays on both VR controllers.\r\n"
            L"shake_rumble = 1\r\n"
            L"; Roomscale (first person): 1 = walking in your room moves Lara;\r\n"
            L"; walls stop her and your view. Leaning within the deadzone\r\n"
            L"; (metres) moves only your head.\r\n"
            L"roomscale = 1\r\n"
            L"roomscale_deadzone = 0.15\r\n"
            L"; 1 = a real step of more than 0.4 m makes Lara walk to you with\r\n"
            L"; her own walk (smaller steps move her quietly).\r\n"
            L"roomscale_walk = 1\r\n"
            L"; 1 = third person: walking beside a wall with nothing drawn,\r\n"
            L"; Lara puts her near hand out and runs it along the wall. Only\r\n"
            L"; up to wall_touch_max_speed metres per second (walking).\r\n"
            L"wall_touch = 1\r\n"
            L"; 1 = water reflections drawn for each eye (Reflections must\r\n"
            L"; also be on in the game's Setup dialog). Needs a game restart.\r\n"
            L"water_reflection = 1\r\n"
            L"; 1 = water effects (the distortion at and under the surface)\r\n"
            L"; for each eye (Water Effects on in the Setup dialog). Needs a\r\n"
            L"; game restart.\r\n"
            L"water_effects = 1\r\n"
            L"; With water_effects: 1 = the waves stay on the water surface\r\n"
            L"; in each eye; 0 = the game's own, fixed to the view.\r\n"
            L"water_waves = 1\r\n"
            L"; Length of the longer surface waves, metres.\r\n"
            L"water_wave_size = 0.6\r\n"
            L"wall_touch_max_speed = 2.6\r\n"
            L"; 1 = hardcore first person: the view turns with Lara through\r\n"
            L"; flips, rolls and spins instead of staying level.\r\n"
            L"first_person_hardcore = 0\r\n"
            L"; Tilts under first_person_hardcore_threshold degrees stay level\r\n"
            L"; (walking); bigger ones (flips, rolls) are followed fully.\r\n"
            L"first_person_hardcore_threshold = 20\r\n"
            L"; 1 = first-person hands stop at walls and the ground.\r\n"
            L"hand_collision = 0\r\n"
            L"; 1 = first-person hands cannot go into Lara's own body.\r\n"
            L"hand_body_collision = 1\r\n"
            L"; 1 = first-person full body: her chest sways a little on a spring\r\n"
            L"; (turning, steps, your hands pushing it); at most\r\n"
            L"; body_spring_angle degrees (0..15).\r\n"
            L"body_spring = 1\r\n"
            L"body_spring_angle = 4\r\n"
            L"; 1 = her soft parts bounce (mostly up and down) and give under\r\n"
            L"; your hands; at most body_soft_angle degrees (0..30).\r\n"
            L"body_soft = 1\r\n"
            L"body_soft_angle = 4\r\n"
            L"; Set by the mod: the chest and rear values above are 1.2.0's.\r\n"
            L"physics_tuning_version = 2\r\n"
            L"; 1 = other mods' ImGui menus (TR7-Menu-Hook) are shown on a\r\n"
            L"; panel over your off hand; point the main hand at it and pull\r\n"
            L"; its trigger to click.\r\n"
            L"imgui_panel = 1\r\n"
            L"; Cutscenes: normal (your head turns the cutscene camera) or\r\n"
            L"; theatre (comfort: the cutscene plays through a big window fixed\r\n"
            L"; in front of you in a dark space, still 3D -- lean to look\r\n"
            L"; round into the scene). Screen width and distance in metres.\r\n"
            L"cutscene_mode = normal\r\n"
            L"cutscene_screen_width = 3.0\r\n"
            L"; Window height in metres; 0 = 16:9 from the width. Drag the\r\n"
            L"; corner handle in game to set width and height.\r\n"
            L"cutscene_screen_height = 0\r\n"
            L"cutscene_screen_distance = 2.5\r\n"
            L"; Theatre scene scale: auto (every shot scaled so Lara sits at\r\n"
            L"; the screen, like a 3D film) or a number (1 = life size).\r\n"
            L"cutscene_scale = auto\r\n"
            L"; 1 = third-person play (not board mode) through the same window.\r\n"
            L"; Grip the bar under the window to move it; it is remembered.\r\n"
            L"gameplay_theatre = 0\r\n"
            L"; Colour of the room round the window (RRGGBB). For mixed reality\r\n"
            L"; with a chroma-key passthrough (e.g. Virtual Desktop on Quest), set\r\n"
            L"; it to the key colour, e.g. 00FF00.\r\n"
            L"theatre_backdrop = 000000\r\n"
            L"; 1 = board mode is a diorama: the tabletop world inside a box open\r\n"
            L"; at the front and top, the rest of the room dark. Box size in\r\n"
            L"; metres; below = how far it reaches under Lara's floor.\r\n"
            L"board_diorama = 0\r\n"
            L"; 1 = the diorama is a round table instead: only the world\r\n"
            L"; inside an upright cylinder on the board's centre shows, fixed\r\n"
            L"; in the room while the world scrolls through it with Lara; no\r\n"
            L"; top. Diameter and depth under the floor in table metres.\r\n"
            L"board_diorama_round = 0\r\n"
            L"board_round_diameter = 0.5\r\n"
            L"board_round_below = 0.1\r\n"
            L"; 1 = a base plate (trlvr_models\\round_table_base.travrmesh)\r\n"
            L"; under the round table; size = its centre disc to the table.\r\n"
            L"board_round_base = 1\r\n"
            L"board_round_base_size = 1.0\r\n"
            L"board_diorama_width = 0.6\r\n"
            L"board_diorama_depth = 0.6\r\n"
            L"board_diorama_height = 0.45\r\n"
            L"board_diorama_below = 0.15\r\n"
            L"; First person: eye height above Lara's HeadSegment joint, in\r\n"
            L"; game units (about 3 per cm). Lower it if your view sits too\r\n"
            L"; high on her body (e.g. 55 = 5 cm lower); -100 to 180.\r\n"
            L"first_person_eye_height = 70\r\n"
            L"; Legacy setting: the eye anchor now stays fixed relative to Lara's root.\r\n"
            L"first_person_smoothing = 0.08\r\n"
            L"\r\n"
            L"ui_passthrough = 1\r\n"
            L"; Menus stay where they opened; the gameplay HUD follows the headset.\r\n"
            L"menu_world_locked = 1\r\n"
            L"; 1 = the pause menu stays level in the room where you were looking\r\n"
            L"; when it opened; 0 = it follows the headset (head-locked).\r\n"
            L"pause_world_locked = 1\r\n"
            L"; The main and pause menus are a panel this many metres away (0.5 to\r\n"
            L"; 10). 0 = the old way, with no depth.\r\n"
            L"menu_distance = 2\r\n"
            L"; 1 = point at the menus with a controller, the trigger clicks.\r\n"
            L"menu_pointer = 1\r\n"
            L"; 1 = stand on a platform on the main menu (it suits the level): metres\r\n"
            L"; across, its floor's distance below your head, turned (degrees).\r\n"
            L"; scenery = 1 lets the title scene cover it.\r\n"
            L"menu_platform = 1\r\n"
            L"menu_platform_size = 9.7\r\n"
            L"menu_platform_height = 1.51\r\n"
            L"menu_platform_turn = -16\r\n"
            L"menu_platform_scenery = 0\r\n"
            L"; 1 = the main menu laid out for VR: the menu turned left (degrees),\r\n"
            L"; Lara on the platform (metres away, degrees to the right, turned on\r\n"
            L"; the spot, metres up), the scenery turned. 0 = as on a monitor.\r\n"
            L"menu_layout = 1\r\n"
            L"menu_turn = 8\r\n"
            L"menu_lara_distance = 2.2\r\n"
            L"menu_lara_side = 30\r\n"
            L"menu_lara_turn = 0\r\n"
            L"menu_lara_up = 0\r\n"
            L"; the outfit screen's preview Lara: her distance as a share of\r\n"
            L"; menu_distance (0.4..1, 1 = in the menu's own plane)\r\n"
            L"menu_model_distance = 0.75\r\n"
            L"menu_scene_turn = 0\r\n"
            L"; How wide the pictures of \"Take a photo\" are, degrees (60..116).\r\n"
            L"photo_fov = 110\r\n"
            L"; 1 = the main and pause menus in a dark panel with a bronze frame and\r\n"
            L"; a gold highlight. 0 = the game's own look.\r\n"
            L"menu_style = 1\r\n"
            L"; How dark those panels are (0.2 to 1); 1 = blur what is behind them.\r\n"
            L"menu_opacity = 0.75\r\n"
            L"menu_blur = 1\r\n"
            L"; 1 = hide the gameplay HUD completely (world markers stay).\r\n"
            L"hide_gameplay_hud = 0\r\n"
            L"; Third-person scale and zoom: stick (right thumbstick only), sliders\r\n"
            L"; (the palm sliders only) or both.\r\n"
            L"tp_scale_control = sliders\r\n"
            L"; Sizes (0.1 to 2): menus, the gameplay HUD, the binocular viewfinder.\r\n"
            L"ui_scale = 0.6\r\n"
            L"hud_scale = 0.6\r\n"
            L"binocular_scale = 0.6\r\n"
            L"; The gameplay HUD stays put while you look within this many degrees\r\n"
            L"; of it, then glides back in front of you. 0 to 90; 0 = use hud_follow.\r\n"
            L"; The binocular viewfinder always stays fixed to your head.\r\n"
            L"hud_follow_degrees = 90\r\n"
            L"; Only with hud_follow_degrees = 0: 1.0 is rigidly head-locked; 0.85\r\n"
            L"; gives the gameplay HUD gentle drag.\r\n"
            L"hud_follow = 0.85\r\n"
            L"; 1 = the gameplay HUD turns with you but ignores looking up and\r\n"
            L"; down, staying at hud_height_degrees from level.\r\n"
            L"hud_lock_height = 1\r\n"
            L"; The gameplay HUD's height as an angle around your head, -60 to 60\r\n"
            L"; degrees (negative = below eye level).\r\n"
            L"hud_height_degrees = 10\r\n"
            L"\r\n"
            L"; The settings window (Insert) in the headset: a panel placed in front\r\n"
            L"; of you when it opens. Distance in metres (0.3 to 5), width in degrees\r\n"
            L"; (10 to 120), yaw degrees to the left (-90 to 90, negative = right),\r\n"
            L"; pitch degrees up (-60 to 60, negative = down).\r\n"
            L"overlay_vr_distance = 1.0\r\n"
            L"overlay_vr_width_degrees = 38\r\n"
            L"overlay_vr_yaw_degrees = 15\r\n"
            L"overlay_vr_pitch_degrees = -10\r\n"
            L"; Hold the controller menu (pause) button this many seconds to open\r\n"
            L"; it; a quicker press still pauses the game. 0 = off (0 to 3).\r\n"
            L"overlay_vr_open_hold = 0.6\r\n"
            L"; The settings window shows every setting (tuning, experiments, test\r\n"
            L"; tools). 0 = only the everyday ones; the rest keep their values.\r\n"
            L"; System tab: \"Show advanced settings\".\r\n"
            L"overlay_show_advanced = 0\r\n"
            L"; With advanced settings on: the Body and God mode tabs show their\r\n"
            L"; fine-tuning sliders too (\"Show debug settings\"); 0 = presets.\r\n"
            L"overlay_body_debug = 0\r\n"
            L"overlay_god_debug = 0\r\n"
            L"\r\n"
            L"; Object visibility only. Room culling is conservatively bypassed for VR.\r\n"
            L"cull_fov_degrees = 120\r\n"
            L"; Draw the world at true proportions (removes the game's flat-screen\r\n"
            L"; aspect prescale). F7 toggles it live for comparison.\r\n"
            L"view_prescale_fix = 1\r\n"
            L"\r\n"
            L"[controls]\r\n"
            L"controllers = 1\r\n"
            L"; live: 1 = Lara's hands and what they hold follow your controllers, in\r\n"
            L"; every view. God mode, body push and the handlebars need it.\r\n"
            L"hands_on_controllers = 1\r\n"
            L"; live: 1 = first-person body gestures: holsters, belt and pouch items,\r\n"
            L"; chest + left grip for the light, grabbing ledges and poles.\r\n"
            L"gesture_controls = 1\r\n"
            L"; live: controller = the sticks do everything: right stick click\r\n"
            L"; recentres, hold switches view, up/down zooms, click-drag sets height\r\n"
            L"; or scale. interaction (the default) = the hand-based layout: right stick\r\n"
            L"; click switches weapon, long press switches view; the 3D gear cross\r\n"
            L"; and palm sliders. The Controls menu also sets gear_menu and\r\n"
            L"; tp_scale_control when you change this; those can then be fine-tuned.\r\n"
            L"; alternate = left trigger locks on, right grip interacts, X recentres\r\n"
            L"; (double click: PDA), the radial gear menu, right stick click is\r\n"
            L"; accurate aim, both stick clicks recentre (was \"underworld\"). In the\r\n"
            L"; board view the right stick held in and pushed sets the seat height\r\n"
            L"; (up/down) and the world scale (left/right).\r\n"
            L"control_scheme = interaction\r\n"
            L"; Gear in immersive third person: cross (the 3D gear cross by your\r\n"
            L"; hip) or radial (hold the left stick in, then push it toward the\r\n"
            L"; item: up medipack, right binoculars, down weapon, left light).\r\n"
            L"; With both of the settings above off the radial menu is always used.\r\n"
            L"gear_menu = radial\r\n"
            L"; 1 = a light push of the move stick walks (holds the game's Walk\r\n"
            L"; key), a full push runs. walk_key = shift or ctrl.\r\n"
            L"stick_walk = 1\r\n"
            L"stick_walk_threshold = 0.7\r\n"
            L"walk_key = shift\r\n"
            L"; 1 = Lara's fingers follow your own (SteamVR finger tracking:\r\n"
            L"; controller finger sensors, or hand tracking) instead of her\r\n"
            L"; animations. finger_rest_curl = how curled her straight hand\r\n"
            L"; already is (0..0.6).\r\n"
            L"finger_tracking = 0\r\n"
            L"finger_rest_curl = 0.07\r\n"
            L"; 1 = every start clears your saved hand tuning (Hand Calibration,\r\n"
            L"; hand alignment, aim offsets) so the defaults for your controllers\r\n"
            L"; apply (Quest's for Oculus Touch, the standard ones otherwise).\r\n"
            L"reset_controller_tuning_on_load = 0\r\n"
            L"; 1 = left-handed: long guns and aiming follow the left controller,\r\n"
            L"; the left trigger fires and the right trigger does Action/aim.\r\n"
            L"left_handed = 0\r\n"
            L"; 1 = swap the controllers' thumbsticks (and stick clicks), face\r\n"
            L"; buttons and trackpads between hands, for full left-handed play\r\n"
            L"; together with left_handed. Grips stay with their hand.\r\n"
            L"mirror_controls = 0\r\n"
            L"; First person with gesture controls off: auto = the grip draws the\r\n"
            L"; guns and they go away 5 seconds after their last use; hold = they\r\n"
            L"; are out only while the grip is held (or you fire).\r\n"
            L"weapon_draw = auto\r\n"
            L"; 1 = grip with the free hand near a long gun's front to hold it\r\n"
            L"; two-handed; the gun and aim then pivot toward that hand.\r\n"
            L"two_handed_guns = 1\r\n"
            L"; akimbo = either hip draws both pistols; single = each hip draws\r\n"
            L"; its own pistol, fired by that hand's trigger (one pistol fires at\r\n"
            L"; half the rate; draw both for akimbo).\r\n"
            L"pistol_mode = akimbo\r\n"
            L"; hand = aim with the main hand; hands = with two pistols drawn, aim\r\n"
            L"; between both hands; hands_head = the hand(s) averaged with where\r\n"
            L"; the headset looks (one gun: half hand, half headset).\r\n"
            L"aim_mode = hand\r\n"
            L"; smooth = the right stick turns continuously; snap = it turns in\r\n"
            L"; steps of snap_turn_degrees (first person).\r\n"
            L"turn_mode = smooth\r\n"
            L"; 1 = first person: while Lara holds a crate or cage the view faces\r\n"
            L"; it and the stick does not turn you; looking about stays free.\r\n"
            L"push_faces_object = 1\r\n"
            L"; 1 = first person with gesture_controls = 0: the view turns to\r\n"
            L"; the ledge when Lara catches one or goes round its corner.\r\n"
            L"face_ledges = 1\r\n"
            L"snap_turn_degrees = 30\r\n"
            L"; 1 = the right stick turns the other way.\r\n"
            L"invert_turn = 0\r\n"
            L"; Smooth turning speed at full stick, degrees per second\r\n"
            L"; (30 to 360).\r\n"
            L"smooth_turn_speed = 120\r\n"
            L"; Motorbike handlebars (first person, immersive controls): grip\r\n"
            L"; a handlebar to hold it. 0 = off; 1 = for show, the stick\r\n"
            L"; still rides; 2 = your hands steer (push the left hand forward\r\n"
            L"; to turn right, the right hand forward to turn left), the stick\r\n"
            L"; still does the throttle; 3 = as 2, and twist the right grip\r\n"
            L"; back for throttle (forward to brake).\r\n"
            L"bike_handlebars = 1\r\n"
            L"; Hand travel in metres for full steering lock.\r\n"
            L"bike_steer_range = 0.10\r\n"
            L"; Right-grip twist in degrees for full throttle.\r\n"
            L"bike_twist_range = 30\r\n"
            L"; 1 = show where to grip the handlebars (small rings).\r\n"
            L"bike_handlebar_markers = 0\r\n"
            L"; auto = bring the free hand to the foregrip to hold, move it away\r\n"
            L"; to let go; toggle = press its grip there to hold, press again to\r\n"
            L"; let go; hold = keep its grip pressed.\r\n"
            L"two_handed_mode = auto\r\n"
            L"; Foregrip distance ahead of the trigger hand, and the engage /\r\n"
            L"; release radius around it, in metres.\r\n"
            L"two_handed_grip_distance = 0.30\r\n"
            L"two_handed_radius = 0.15\r\n"
            L"two_handed_release_radius = 0.22\r\n"
            L"; First person: aim weapons with the right controller, not the headset.\r\n"
            L"controller_aim = 1\r\n"
            L"; 1 = aim the guns by turning a PlayStation pad (DualShock 4 or\r\n"
            L"; DualSense), apart from where you look. Connect it before the\r\n"
            L"; game starts; the game then sees it as an Xbox pad. The touchpad\r\n"
            L"; click brings the aim back to the middle of the view.\r\n"
            L"gyro_aim = 0\r\n"
            L"gyro_sensitivity = 1.0\r\n"
            L"; How far (degrees) the aim may leave the middle of the view.\r\n"
            L"gyro_limit_degrees = 40\r\n"
            L"; First person: 3D crosshair at the impact point replaces the game's reticles.\r\n"
            L"vr_crosshair = 1\r\n"
            L"look_speed = 900\r\n"
            L"look_vertical = 1\r\n"
            L"\r\n"
            L"[developer]\r\n"
            L"; 0 = the F1..F9 developer keys do nothing (frees them for other\r\n"
            L"; mods' menus, e.g. TR7-Menu-Hook). F1 recentre is also on the\r\n"
            L"; left stick double click.\r\n"
            L"function_keys = 1\r\n"
            L"; Headset-local hand position in game units; controller-relative rotation in degrees.\r\n"
            L"; Rotation order is X, Y, Z. Press F5 to reload.\r\n"
            L"hand_left_x = 0\r\n"
            L"hand_left_y = 0\r\n"
            L"hand_left_z = 0\r\n"
            L"hand_right_x = 0\r\n"
            L"hand_right_y = 0\r\n"
            L"hand_right_z = 0\r\n"
            L"hand_left_rot_x = 0\r\n"
            L"hand_left_rot_y = 0\r\n"
            L"hand_left_rot_z = 0\r\n"
            L"hand_right_rot_x = 0\r\n"
            L"hand_right_rot_y = 0\r\n"
            L"hand_right_rot_z = 0\r\n"
            L"; Controller crosshairs and numpad live alignment controls.\r\n"
            L"hand_tuning_debug = 0\r\n"
            L"; Visual height of player-facing holstered gear in game units. F5 reloads.\r\n"
            L"; Positive moves it up; this does not move the grip zones.\r\n"
            L"first_person_belt_height = 12\r\n"
            L"; Height above Lara's animated wrist used for ledge grip, in metres. F5 reloads.\r\n"
            L"ledge_grab_height = 0.12\r\n"
            L"; Show the shared ledge/vine grip box while climbing. F5 reloads.\r\n"
            L"ledge_grab_debug_draw = 0\r\n"
            L"; Holster grab zones in metres relative to headset yaw. F5 reloads.\r\n"
            L"; Cyan: ready; yellow: hand inside; magenta: guns drawn.\r\n"
            L"; Click either controller grip in a zone to draw or holster both pistols.\r\n"
            L"; The zones themselves (holster_left_x, holster_right_x,\r\n"
            L"; holster_y, holster_z, holster_radius_x/y/z) default to the\r\n"
            L"; built-in profile for your controllers; add them to override.\r\n"
            L"holster_debug_draw = 0\r\n"
            L"; 1 enables gear placement: double-click the right stick (or F6) in\r\n"
            L"; first person, then place pistols, binoculars/grapple and the light\r\n"
            L"; with the triggers. The positions save here automatically.\r\n"
            L"gear_tuning = 0\r\n"
            L"; 1 shows the controller aim laser in first person. Numpad 8/2 pitch,\r\n"
            L"; 4/6 yaw, 5 reset, 7 saves aim_pitch/aim_yaw. F5 reloads.\r\n"
            L"aim_tuning_debug = 0\r\n"
            L"; Size of the secure-grip prompt shown on the left hand, as a\r\n"
            L"; fraction of its retail size. F5 reloads.\r\n"
            L"grip_prompt_scale = 0.25\r\n"
            L"; 1 samples where the render thread spends its time (module and\r\n"
            L"; address, every millisecond) and logs it every 5 s as \"perf where\"\r\n"
            L"; lines in trlvr.log. Read once at start; costs a little CPU.\r\n"
            L"perf_sampler = 0\r\n";

        bool read_bool(const wchar_t* section, const wchar_t* key,
                       bool fallback, const wchar_t* path)
        {
            return GetPrivateProfileIntW(section, key, fallback ? 1 : 0, path) != 0;
        }

        float read_float(const wchar_t* section, const wchar_t* key,
                         const wchar_t* fallback, const wchar_t* path)
        {
            wchar_t text[64]{};
            GetPrivateProfileStringW(section, key, fallback, text, 64, path);
            return (float)_wtof(text);
        }

        // 1.2.0 reworked the chest and rear physics; the tuning an older
        // trlvr.ini carries was made for the old code. Once per INI (user
        // 2026-11-25: reset once), those values are removed so the new
        // defaults apply; [vr] physics_tuning_version = 2 marks it done.
        void reset_old_physics_tuning(const wchar_t* path)
        {
            g_physics_reset = 0;
            if (GetPrivateProfileIntW(L"vr", L"physics_tuning_version", 0,
                                      path) >= 2)
                return;
            static const wchar_t* const keys[] = {
                L"body_soft_angle", L"body_soft_damping", L"body_soft_ripple",
                L"body_soft_stretch", L"body_soft_sway_hz",
                L"body_rear_back", L"body_rear_cleft_cm", L"body_rear_core",
                L"body_rear_damping", L"body_rear_dent",
                L"body_rear_fullness_cm", L"body_rear_gain",
                L"body_rear_height", L"body_rear_hz", L"body_rear_inward",
                L"body_rear_lift_cm", L"body_rear_limit_cm",
                L"body_rear_max_cm", L"body_rear_side", L"body_rear_size",
                L"body_rear_spread_cm", L"body_rear_touch_cm",
                L"body_rear_up", L"body_rear_width",
            };
            static const wchar_t* missing = L"{TRLVR-SETTING-NOT-PRESENT}";
            wchar_t current[128]{};
            for (const wchar_t* key : keys)
            {
                GetPrivateProfileStringW(L"vr", key, missing, current,
                                         _countof(current), path);
                if (wcscmp(current, missing) != 0 &&
                    WritePrivateProfileStringW(L"vr", key, nullptr, path))
                    ++g_physics_reset;
            }
            WritePrivateProfileStringW(L"vr", L"physics_tuning_version",
                                       L"2", path);
        }

        void add_missing_defaults(const wchar_t* path)
        {
            static const wchar_t* missing = L"{TRLVR-SETTING-NOT-PRESENT}";
            wchar_t current[128]{};

            g_defaults_added = 0;
            for (const IniDefault& setting : kDefaults)
            {
                GetPrivateProfileStringW(setting.section, setting.key,
                    missing, current, _countof(current), path);
                if (wcscmp(current, missing) == 0 &&
                    WritePrivateProfileStringW(setting.section, setting.key,
                                               setting.value, path))
                {
                    ++g_defaults_added;
                }
            }
        }
    }

    const Config& config()
    {
        return g_config;
    }

    void config_set_first_person_hardcore(bool on)
    {
        g_config.first_person_hardcore = on;
        wchar_t path[MAX_PATH]{};
        swprintf_s(path, L"%strlvr.ini", exe_dir());
        WritePrivateProfileStringW(L"vr", L"first_person_hardcore",
                                   on ? L"1" : L"0", path);
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, path);
    }

    namespace
    {
        void save_setting(const wchar_t* section, const wchar_t* key,
                          const wchar_t* value)
        {
            wchar_t path[MAX_PATH]{};
            swprintf_s(path, L"%strlvr.ini", exe_dir());
            WritePrivateProfileStringW(section, key, value, path);
            WritePrivateProfileStringW(nullptr, nullptr, nullptr, path);
        }
    }

    Config& config_edit()
    {
        return g_config;
    }

    void config_save_setting(const wchar_t* section, const wchar_t* key,
                             const wchar_t* value)
    {
        save_setting(section, key, value);
    }

    void config_set_theatre_size(float width, float height, bool save)
    {
        g_config.cutscene_screen_width = width;
        g_config.cutscene_screen_height = height;
        if (!save)
            return;
        wchar_t w[32]{}, h[32]{};
        swprintf_s(w, L"%.2f", width);
        swprintf_s(h, L"%.2f", height);
        save_setting(L"vr", L"cutscene_screen_width", w);
        save_setting(L"vr", L"cutscene_screen_height", h);
    }

    void config_set_diorama_size(float width, float height, float below,
                                 bool save)
    {
        g_config.board_diorama_width = width;
        g_config.board_diorama_height = height;
        g_config.board_diorama_below = below;
        if (!save)
            return;
        wchar_t w[32]{}, h[32]{}, b[32]{};
        swprintf_s(w, L"%.2f", width);
        swprintf_s(h, L"%.2f", height);
        swprintf_s(b, L"%.2f", below);
        save_setting(L"vr", L"board_diorama_width", w);
        save_setting(L"vr", L"board_diorama_height", h);
        save_setting(L"vr", L"board_diorama_below", b);
    }

    void config_set_left_handed(bool on)
    {
        g_config.left_handed = on;
        save_setting(L"controls", L"left_handed", on ? L"1" : L"0");
    }

    void config_set_theatre(int mode)
    {
        g_config.cutscene_theatre = mode >= 1;
        g_config.gameplay_theatre = mode >= 2;
        save_setting(L"vr", L"cutscene_mode",
                     mode >= 1 ? L"theatre" : L"normal");
        save_setting(L"vr", L"gameplay_theatre", mode >= 2 ? L"1" : L"0");
    }

    void config_set_tp_scale_control(int mode)
    {
        g_config.tp_scale_control = mode >= 0 && mode <= 2 ? mode : 0;
        config_save_setting(L"vr", L"tp_scale_control",
            mode == 1 ? L"stick" : mode == 2 ? L"sliders" : L"both");
    }

    void config_set_control_scheme(int scheme)
    {
        const bool interaction = scheme == 1;
        g_config.control_scheme = scheme == 1 || scheme == 2 ? scheme : 0;
        config_save_setting(L"controls", L"control_scheme",
                            interaction ? L"interaction"
                            : scheme == 2 ? L"alternate" : L"controller");
        g_config.gear_menu_radial = !interaction;
        config_save_setting(L"controls", L"gear_menu",
                            interaction ? L"cross" : L"radial");
        config_set_tp_scale_control(interaction ? 2 : 1);
    }

    void config_set_start_view(int view)
    {
        if (view < 0 || view > 3)
            view = 1;
        g_config.start_view = view;
        g_config.first_person = view == 0;
        static const wchar_t* const kNames[4] = {
            L"first", L"classic", L"shoulder", L"board" };
        save_setting(L"vr", L"start_view", kNames[view]);
        save_setting(L"vr", L"first_person", view == 0 ? L"1" : L"0");
    }

    void config_set_draw_auto(bool on)
    {
        g_config.draw_auto = on;
        save_setting(L"controls", L"weapon_draw", on ? L"auto" : L"hold");
    }

    void config_set_mirror_controls(bool on)
    {
        g_config.mirror_controls = on;
        save_setting(L"controls", L"mirror_controls", on ? L"1" : L"0");
    }

    void config_set_third_person_mode(int mode)
    {
        g_config.view_cycle_all = mode == 3;
        g_config.third_person_mode = mode >= 0 && mode <= 2 ? mode : 0;
        static const wchar_t* const kNames[4] = {
            L"classic", L"shoulder", L"board", L"all" };
        save_setting(L"vr", L"third_person_mode",
                     kNames[mode >= 0 && mode <= 3 ? mode : 0]);
    }

    void config_set_full_body(bool on)
    {
        g_config.first_person_full_body = on;
        save_setting(L"vr", L"first_person_body", on ? L"full" : L"hands");
    }

    void config_set_hand_collision(bool world, bool body)
    {
        g_config.hand_collision = world;
        g_config.hand_body_collision = body;
        save_setting(L"vr", L"hand_collision", world ? L"1" : L"0");
        save_setting(L"vr", L"hand_body_collision", body ? L"1" : L"0");
    }

    void load_config()
    {
        wchar_t path[MAX_PATH]{};
        swprintf_s(path, L"%strlvr.ini", exe_dir());

        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
        {
            FILE* f = nullptr;
            _wfopen_s(&f, path, L"wb");
            if (f)
            {
                const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
                fwrite(bom, 1, sizeof(bom), f);
                const int bytes = WideCharToMultiByte(CP_UTF8, 0, kTemplate,
                    -1, nullptr, 0, nullptr, nullptr);
                if (bytes > 1)
                {
                    std::vector<char> utf8((size_t)bytes);
                    WideCharToMultiByte(CP_UTF8, 0, kTemplate, -1,
                        utf8.data(), bytes, nullptr, nullptr);
                    fwrite(utf8.data(), 1, (size_t)bytes - 1, f);
                }
                fclose(f);
            }
        }

        reset_old_physics_tuning(path);
        add_missing_defaults(path);

        GetPrivateProfileStringW(L"general", L"backend", L"auto",
                                 g_config.backend, MAX_PATH, path);
        g_config.logging = read_bool(L"general", L"logging", true, path);
        g_config.force_windowed = read_bool(L"general", L"force_windowed", true, path);
        g_config.window_width = GetPrivateProfileIntW(L"general", L"window_width", 0, path);
        g_config.window_height = GetPrivateProfileIntW(L"general", L"window_height", 0, path);
        g_config.window_borderless = read_bool(L"general", L"window_borderless", false, path);
        g_config.release_cursor_unfocused =
            read_bool(L"general", L"release_cursor_unfocused", true, path);

        g_config.vr_enabled = read_bool(L"vr", L"enabled", true, path);
        // play_flat_mod.bat: the mod without VR for one run, ini untouched --
        // no OpenXR session (so no headset or simulator), and the game's own
        // window mode, fullscreen included.
        {
            wchar_t flat[8]{};
            if (GetEnvironmentVariableW(L"TRLVR_FLAT", flat, 8) && flat[0] == L'1')
            {
                g_config.vr_enabled = false;
                g_config.force_windowed = false;
            }
        }
        g_config.vr_submit = read_bool(L"vr", L"submit", true, path);
        {
            wchar_t text[16]{};
            GetPrivateProfileStringW(L"vr", L"vr_runtime", L"auto", text, 16,
                                     path);
            g_config.vr_runtime = _wcsicmp(text, L"openxr") == 0 ? 1
                : _wcsicmp(text, L"openvr") == 0 ? 2 : 0;
        }
        GetPrivateProfileStringW(L"vr", L"xr_runtime_json", L"",
                                 g_config.xr_runtime_json, MAX_PATH, path);
        g_config.xr_copy_wait = read_bool(L"vr", L"xr_copy_wait", true, path);
        g_config.xr_grip_match_openvr =
            read_bool(L"vr", L"xr_grip_match_openvr", true, path);
        g_config.stereo = read_bool(L"vr", L"stereo", true, path);
        g_config.stereo_same_frame = read_bool(L"vr", L"stereo_same_frame", true, path);
        g_config.stereo_dxvk = read_bool(L"vr", L"stereo_dxvk", true, path);
        g_config.xr_async_end = read_bool(L"vr", L"xr_async_end", true, path);
        g_config.stereo_lock_pose = read_bool(L"vr", L"stereo_lock_pose", true, path);
        g_config.head_tracking = read_bool(L"vr", L"head_tracking", true, path);
        g_config.head_rotation = read_bool(L"vr", L"head_rotation", true, path);
        g_config.head_position = read_bool(L"vr", L"head_position", true, path);
        g_config.hmd_drives_camera = read_bool(L"vr", L"hmd_drives_camera", true, path);
        g_config.hmd_drives_position = read_bool(L"vr", L"hmd_drives_position", true, path);
        g_config.hmd_aim = read_bool(L"vr", L"hmd_aim", true, path);
        g_config.gaze_target = read_bool(L"vr", L"gaze_target", true, path);
        {
            const float degrees =
                read_float(L"vr", L"gaze_target_degrees", L"25", path);
            g_config.gaze_target_degrees = !std::isfinite(degrees) ? 25.0f
                : degrees < 2.0f ? 2.0f : degrees > 90.0f ? 90.0f : degrees;
        }

        float value = read_float(L"vr", L"world_scale", L"291", path);
        g_config.world_scale = value > 0.0f ? value : 291.0f;
        value = read_float(L"vr", L"head_rotation_scale", L"1.0", path);
        g_config.head_rotation_scale =
            value >= 0.1f && value <= 5.0f ? value : 1.0f;
        value = read_float(L"vr", L"head_position_scale", L"1.0", path);
        g_config.head_position_scale = value >= 0.0f ? value : 1.0f;

        g_config.level_horizon = read_bool(L"vr", L"level_horizon", true, path);
        g_config.camera_auto_center = read_bool(L"vr", L"camera_auto_center", false, path);
        g_config.camera_shake = read_bool(L"vr", L"camera_shake", false, path);
        g_config.first_person = read_bool(L"vr", L"first_person", false, path);
        g_config.first_person_tracked_hands = read_bool(
            L"vr", L"first_person_tracked_hands", true, path);
        {
            wchar_t body[32] = {};
            GetPrivateProfileStringW(L"vr", L"first_person_body", L"full",
                                     body, 32, path);
            g_config.first_person_full_body = _wcsnicmp(body, L"full", 4) == 0;
        }
        g_config.hand_model = GetPrivateProfileIntW(L"vr", L"hand_model", 2,
                                                    path) == 1 ? 1 : 2;
        g_config.first_person_mantle_smoothing = read_bool(
            L"vr", L"first_person_mantle_smoothing", true, path);
        g_config.physical_crouch = read_bool(
            L"vr", L"physical_crouch", true, path);
        {
            // off / bars / all; 0 and 1 as before (1 = everything, as
            // Preview 1 documented it), 2 also reads as all.
            wchar_t secure[16]{};
            GetPrivateProfileStringW(L"vr", L"auto_secure_catch", L"off",
                                     secure, 16, path);
            g_config.auto_secure_catch =
                _wcsnicmp(secure, L"bar", 3) == 0 ? 1 :
                (_wcsicmp(secure, L"all") == 0 || _wcsicmp(secure, L"1") == 0 ||
                 _wcsicmp(secure, L"2") == 0 || _wcsicmp(secure, L"on") == 0)
                    ? 2 : 0;
        }
        g_config.msaa = GetPrivateProfileIntW(L"vr", L"msaa", 4, path);
        {
            const int af = GetPrivateProfileIntW(L"vr",
                L"anisotropic_filtering", 16, path);
            g_config.anisotropic_filtering = af >= 16 ? 16 : af >= 8 ? 8
                : af >= 4 ? 4 : af >= 2 ? 2 : 0;
        }
        {
            wchar_t culling[32]{};
            GetPrivateProfileStringW(L"vr", L"first_person_object_culling",
                                     L"frustum", culling, 32, path);
            g_config.first_person_object_culling_open =
                _wcsnicmp(culling, L"open", 4) == 0;
            GetPrivateProfileStringW(L"vr", L"terrain_culling", L"frustum",
                                     culling, 32, path);
            g_config.terrain_culling_open =
                _wcsnicmp(culling, L"open", 4) == 0;
            GetPrivateProfileStringW(L"vr", L"depth_of_field", L"off",
                                     culling, 32, path);
            g_config.depth_of_field =
                _wcsnicmp(culling, L"on", 2) == 0 ? 1
                : _wcsnicmp(culling, L"game", 4) == 0 ? -1 : 0;
            GetPrivateProfileStringW(L"vr", L"fsaa", L"on", culling, 32,
                                     path);
            g_config.fsaa =
                _wcsnicmp(culling, L"off", 3) == 0 ? 0
                : _wcsnicmp(culling, L"game", 4) == 0 ? -1 : 1;
            GetPrivateProfileStringW(L"vr", L"fullscreen_effects", L"off",
                                     culling, 32, path);
            g_config.fullscreen_effects =
                _wcsnicmp(culling, L"on", 2) == 0 ? 1
                : _wcsnicmp(culling, L"game", 4) == 0 ? -1 : 0;
        }
        {
            wchar_t vignette[32] = {};
            GetPrivateProfileStringW(L"vr", L"comfort_vignette", L"off",
                                     vignette, 32, path);
            g_config.comfort_vignette =
                _wcsicmp(vignette, L"full") == 0 ? 2
                : _wcsicmp(vignette, L"jumps") == 0 ? 1 : 0;
        }
        {
            wchar_t mode[32] = {};
            GetPrivateProfileStringW(L"vr", L"third_person_mode", L"all",
                                     mode, 32, path);
            g_config.third_person_mode =
                _wcsicmp(mode, L"shoulder") == 0 ? 1
                : _wcsicmp(mode, L"board") == 0 ? 2 : 0;
            g_config.view_cycle_all = _wcsicmp(mode, L"all") == 0;
            wchar_t start[32] = {};
            GetPrivateProfileStringW(L"vr", L"start_view", L"", start, 32,
                                     path);
            g_config.start_view =
                _wcsicmp(start, L"first") == 0 ? 0
                : _wcsicmp(start, L"classic") == 0 ? 1
                : _wcsicmp(start, L"shoulder") == 0 ? 2
                : _wcsicmp(start, L"board") == 0 ? 3
                : g_config.first_person ? 0
                : g_config.view_cycle_all ? 1
                : g_config.third_person_mode + 1;
            g_config.first_person = g_config.start_view == 0;
            auto clamp_read = [&](const wchar_t* key, const wchar_t* def,
                                  float lo, float hi, float fallback) {
                const float v = read_float(L"vr", key, def, path);
                return std::isfinite(v) && v >= lo && v <= hi ? v : fallback;
            };
            g_config.third_person_smoothing = clamp_read(
                L"third_person_smoothing", L"0.12", 0.0f, 2.0f, 0.12f);
            g_config.shoulder_distance = clamp_read(
                L"shoulder_distance", L"1.3", 0.3f, 6.0f, 1.3f);
            g_config.shoulder_height = clamp_read(
                L"shoulder_height", L"0.0", -1.0f, 2.0f, 0.0f);
            g_config.shoulder_side = clamp_read(
                L"shoulder_side", L"0.35", -1.5f, 1.5f, 0.35f);
            g_config.board_lara_height_cm = clamp_read(
                L"board_lara_height_cm", L"15", 3.0f, 100.0f, 15.0f);
            g_config.board_distance = clamp_read(
                L"board_distance", L"0.5", 0.0f, 3.0f, 0.5f);
            g_config.board_height = clamp_read(
                L"board_height", L"0.35", 0.0f, 3.0f, 0.35f);
            g_config.classic_zoom = clamp_read(
                L"classic_zoom", L"0.51", 0.3f, 1.5f, 0.51f);
            g_config.shoulder_zoom = clamp_read(
                L"shoulder_zoom", L"0.74", 0.3f, 1.5f, 0.74f);
            g_config.board_zoom = clamp_read(
                L"board_zoom", L"0.56", 0.3f, 1.5f, 0.56f);
            g_config.classic_zoom_speed = clamp_read(
                L"classic_zoom_speed", L"2.5", 0.0f, 8.0f, 2.5f);
            g_config.board_hand_back = clamp_read(
                L"board_hand_back", L"0.08", -0.3f, 0.3f, 0.08f);
            g_config.board_god_hand = read_bool(
                L"vr", L"board_god_hand", true, path);
            g_config.camera_collision = read_bool(
                L"vr", L"camera_collision", true, path);
            g_config.board_camera_collision = read_bool(
                L"vr", L"board_camera_collision", true, path);
            g_config.first_person_no_spread = read_bool(
                L"vr", L"first_person_no_spread", true, path);
        }
        value = read_float(L"vr", L"weapon_recoil", L"1.0", path);
        g_config.weapon_recoil = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 2.0f ? 2.0f : value) : 1.0f;
        g_config.weapon_haptics = read_bool(
            L"vr", L"weapon_haptics", true, path);
        g_config.shake_rumble = read_bool(
            L"vr", L"shake_rumble", true, path);
        g_config.roomscale = read_bool(L"vr", L"roomscale", true, path);
        g_config.hand_collision =
            read_bool(L"vr", L"hand_collision", false, path);
        g_config.hand_body_collision =
            read_bool(L"vr", L"hand_body_collision", true, path);
        g_config.body_spring = read_bool(L"vr", L"body_spring", true, path);
        g_config.body_soft = read_bool(L"vr", L"body_soft", true, path);
        value = read_float(L"vr", L"body_soft_angle", L"4", path);
        g_config.body_soft_angle = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 30.0f ? 30.0f : value) : 4.0f;
        // Undocumented (not written to the INI): [vr] body_soft_scale.
        value = read_float(L"vr", L"body_soft_scale", L"1", path);
        g_config.body_soft_scale = std::isfinite(value) && value >= 0.5f &&
            value <= 2.0f ? value : 1.0f;
        g_config.function_keys = read_bool(L"developer", L"function_keys",
                                           true, path);
        g_config.imgui_panel = read_bool(L"vr", L"imgui_panel", true, path);
        value = read_float(L"vr", L"body_soft_sway_hz", L"3.5", path);
        g_config.body_soft_sway_hz = std::isfinite(value)
            ? (value < 0.8f ? 0.8f : value > 4.0f ? 4.0f : value) : 3.5f;
        value = read_float(L"vr", L"body_soft_damping", L"0.65", path);
        g_config.body_soft_damping = std::isfinite(value)
            ? (value < 0.03f ? 0.03f : value > 1.0f ? 1.0f : value) : 0.65f;
        value = read_float(L"vr", L"picture_brightness", L"0", path);
        g_config.picture_brightness = std::isfinite(value)
            ? (value < -0.5f ? -0.5f : value > 0.5f ? 0.5f : value) : 0.0f;
        value = read_float(L"vr", L"picture_contrast", L"1", path);
        g_config.picture_contrast = std::isfinite(value)
            ? (value < 0.5f ? 0.5f : value > 2.0f ? 2.0f : value) : 1.0f;
        g_config.picture_follow_game =
            read_bool(L"vr", L"picture_follow_game", true, path);
        value = read_float(L"vr", L"picture_saturation", L"1", path);
        g_config.picture_saturation = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 2.0f ? 2.0f : value) : 1.0f;
        value = read_float(L"vr", L"picture_fake_hdr", L"0", path);
        g_config.picture_fake_hdr = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value) : 0.0f;
        {
            auto clamped = [&](const wchar_t* key, const wchar_t* fallback,
                               float low, float high, float def) {
                const float v = read_float(L"vr", key, fallback, path);
                return std::isfinite(v) ? (v < low ? low : v > high ? high : v)
                                        : def;
            };
            g_config.picture_temperature =
                clamped(L"picture_temperature", L"0", -1.0f, 1.0f, 0.0f);
            g_config.picture_tint =
                clamped(L"picture_tint", L"0", -1.0f, 1.0f, 0.0f);
            g_config.picture_vibrance =
                clamped(L"picture_vibrance", L"0", -1.0f, 1.0f, 0.0f);
            g_config.picture_lift =
                clamped(L"picture_lift", L"0", -0.5f, 0.5f, 0.0f);
            g_config.picture_gamma =
                clamped(L"picture_gamma", L"1", 0.5f, 2.0f, 1.0f);
            g_config.picture_gain =
                clamped(L"picture_gain", L"1", 0.5f, 2.0f, 1.0f);
            g_config.picture_lut_strength =
                clamped(L"picture_lut_strength", L"1", 0.0f, 1.0f, 1.0f);
            g_config.picture_posterize =
                clamped(L"picture_posterize", L"0", 0.0f, 32.0f, 0.0f);
            GetPrivateProfileStringW(L"vr", L"picture_lut", L"",
                                     g_config.picture_lut, MAX_PATH, path);
            // A bare file name inside trlvr_luts, nothing else.
            if (wcschr(g_config.picture_lut, L'\\') ||
                wcschr(g_config.picture_lut, L'/') ||
                wcsstr(g_config.picture_lut, L".."))
                g_config.picture_lut[0] = L'\0';
        }
        value = read_float(L"vr", L"sharpening", L"0", path);
        g_config.sharpening = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value) : 0.0f;
        value = read_float(L"vr", L"ambient_occlusion", L"0", path);
        g_config.ambient_occlusion = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value) : 0.0f;
        value = read_float(L"vr", L"ambient_occlusion_radius", L"0.5", path);
        g_config.ambient_occlusion_radius = std::isfinite(value)
            ? (value < 0.1f ? 0.1f : value > 1.5f ? 1.5f : value) : 0.5f;
        g_config.ambient_occlusion_show =
            read_bool(L"vr", L"ambient_occlusion_show", false, path);
        g_config.movie_widen_4x3 =
            read_bool(L"vr", L"movie_widen_4x3", true, path);
        value = read_float(L"vr", L"body_soft_stretch", L"0.12", path);
        g_config.body_soft_stretch = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value) : 0.12f;
        value = read_float(L"vr", L"body_soft_ripple", L"0.12", path);
        g_config.body_soft_ripple = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value) : 0.12f;
        {
            auto rf = [&](const wchar_t* key, const wchar_t* def, float lo,
                          float hi, float fallback) {
                const float v = read_float(L"vr", key, def, path);
                return std::isfinite(v) ? (v < lo ? lo : v > hi ? hi : v)
                                        : fallback;
            };
            auto rb = [&](const wchar_t* key, bool fallback) {
                return read_bool(L"vr", key, fallback, path);
            };
            Config& c = g_config;
            c.board_leash = rf(L"board_leash", L"0", 0.0f, 2.0f, 0.0f);
            c.board_leash_height =
                rf(L"board_leash_height", L"0.1", 0.0f, 1.0f, 0.1f);
            c.board_follow_lara = rb(L"board_follow_lara", false);
            c.board_rope_turn = rb(L"board_rope_turn", false);
            c.god_head_zone = rf(L"god_head_zone", L"0.3", 0.05f, 1.0f, 0.3f);
            c.god_claim_zone = rf(L"god_claim_zone", L"0.6", 0.0f, 3.0f, 0.6f);
            c.god_arm_zone = rf(L"god_arm_zone", L"0.25", 0.0f, 0.5f, 0.25f);
            c.god_arm_lead = rb(L"god_arm_lead", true);
            c.god_hang_arm = rb(L"god_hang_arm", false);
            c.god_arms_limp = rb(L"god_arms_limp", false);
            c.god_throw = rb(L"god_throw", true);
            c.god_throw_strength =
                rf(L"god_throw_strength", L"1", 0.2f, 3.0f, 1.0f);
            c.god_throw_max_speed =
                rf(L"god_throw_max_speed", L"6", 2.0f, 20.0f, 6.0f);
            c.god_throw_gravity =
                rf(L"god_throw_gravity", L"9.81", 1.0f, 30.0f, 9.81f);
            c.god_land_anim = (int)rf(L"god_land_anim", L"-1", -1.0f,
                                      4000.0f, -1.0f);
            c.god_drop_height =
                rf(L"god_drop_height", L"1", 0.0f, 5.0f, 1.0f);
            c.god_drop_min = rf(L"god_drop_min", L"0.15", 0.0f, 1.0f, 0.15f);
            c.god_stretch_range =
                rf(L"god_stretch_range", L"0", 0.0f, 5.0f, 0.0f);
            c.god_stretch_start =
                rf(L"god_stretch_start", L"40", 15.0f, 80.0f, 40.0f);
            c.god_throw_velocity = rb(L"god_throw_velocity", true);
            c.god_throw_bounce =
                rf(L"god_throw_bounce", L"0.3", 0.0f, 1.0f, 0.3f);
            c.god_throw_friction =
                rf(L"god_throw_friction", L"0.5", 0.0f, 1.0f, 0.5f);
            c.god_throw_radius =
                rf(L"god_throw_radius", L"1", 0.3f, 2.0f, 1.0f);
            c.god_ragdoll = rf(L"god_ragdoll", L"1", 0.0f, 2.0f, 1.0f);
            c.god_knee_bend = rf(L"god_knee_bend", L"12", 0.0f, 45.0f, 12.0f);
            c.god_throw_spin = rf(L"god_throw_spin", L"1", 0.0f, 4.0f, 1.0f);
            c.god_two_hands = rb(L"god_two_hands", true);
            c.god_torso = rb(L"god_torso", true);
            c.god_torso_max_height =
                rf(L"god_torso_max_height", L"1.39", 0.05f, 3.0f, 1.39f);
            c.god_torso_facing =
                rf(L"god_torso_facing", L"0.3", 0.0f, 1.0f, 0.3f);
            c.god_torso_radius =
                rf(L"god_torso_radius", L"0.15", 0.05f, 1.0f, 0.15f);
            c.god_torso_margin =
                rf(L"god_torso_margin", L"0.01", 0.0f, 0.3f, 0.01f);
            c.god_torso_lower =
                rf(L"god_torso_lower", L"0", 0.0f, 0.5f, 0.0f);
            c.god_torso_grace =
                rf(L"god_torso_grace", L"0.4", 0.0f, 1.0f, 0.4f);
            c.god_torso_fist_first = rb(L"god_torso_fist_first", true);
            c.god_fist_block_height =
                rf(L"god_fist_block_height", L"0.6", 0.0f, 3.0f, 0.6f);
            c.god_torso_throw_scale =
                rf(L"god_torso_throw_scale", L"1", 0.0f, 3.0f, 1.0f);
            c.god_torso_spin = rf(L"god_torso_spin", L"0.25", 0.0f, 2.0f, 0.25f);
            c.god_zone_debug = rb(L"god_zone_debug", false);
            c.god_zone_scale = rf(L"god_zone_scale", L"1", 0.25f, 4.0f, 1.0f);
            c.god_grab_pose = rb(L"god_grab_pose", true);
            c.view_switch_hold =
                rf(L"view_switch_hold", L"0.4", 0.15f, 2.0f, 0.4f);
            c.stick_height_speed =
                rf(L"stick_height_speed", L"0.4", 0.0f, 3.0f, 0.4f);
            c.board_zoom_speed =
                rf(L"board_zoom_speed", L"1", 0.0f, 5.0f, 1.0f);
            c.board_scale_speed =
                rf(L"board_scale_speed", L"0.7", 0.0f, 5.0f, 0.7f);
            c.camera_speed = rf(L"camera_speed", L"1", 0.1f, 3.0f, 1.0f);
            c.god_drag_hand = rb(L"god_drag_hand", false);
            c.body_push = rb(L"body_push", true);
            c.body_push_strength =
                rf(L"body_push_strength", L"1", 0.0f, 3.0f, 1.0f);
            c.body_push_hz = rf(L"body_push_hz", L"2.5", 0.5f, 6.0f, 2.5f);
            c.body_push_damping =
                rf(L"body_push_damping", L"0.9", 0.2f, 1.5f, 0.9f);
            c.god_swat = rb(L"god_swat", true);
            c.god_swat_speed = rf(L"god_swat_speed", L"2.8", 0.5f, 6.0f, 2.8f);
            c.body_push_head_degrees =
                rf(L"body_push_head_degrees", L"6", 0.0f, 40.0f, 6.0f);
            c.body_push_chest_degrees =
                rf(L"body_push_chest_degrees", L"4", 0.0f, 30.0f, 4.0f);
            c.body_push_waist_degrees =
                rf(L"body_push_waist_degrees", L"3", 0.0f, 30.0f, 3.0f);
            c.body_push_arm_degrees =
                rf(L"body_push_arm_degrees", L"8", 0.0f, 50.0f, 8.0f);
            c.body_push_hips_degrees =
                rf(L"body_push_hips_degrees", L"3", 0.0f, 30.0f, 3.0f);
            c.body_push_leg_degrees =
                rf(L"body_push_leg_degrees", L"2", 0.0f, 15.0f, 2.0f);
            c.body_push_soft = rf(L"body_push_soft", L"0", 0.0f, 1.0f, 0.0f);
            c.body_rear = rb(L"body_rear", true);
            c.body_rear_hz = rf(L"body_rear_hz", L"3.5", 0.5f, 8.0f, 3.5f);
            c.body_rear_damping =
                rf(L"body_rear_damping", L"0.49", 0.05f, 1.5f, 0.49f);
            c.body_rear_gain = rf(L"body_rear_gain", L"0.28", 0.0f, 3.0f, 0.28f);
            c.body_rear_max_cm =
                rf(L"body_rear_max_cm", L"1.3", 0.0f, 8.0f, 1.3f);
            c.body_rear_side = rf(L"body_rear_side", L"0.45", 0.0f, 2.0f, 0.45f);
            c.body_rear_back = rf(L"body_rear_back", L"0.02", 0.0f, 2.0f, 0.02f);
            c.body_rear_up = rf(L"body_rear_up", L"0.93", 0.0f, 2.0f, 0.93f);
            c.body_rear_fullness_cm =
                rf(L"body_rear_fullness_cm", L"0.5", -2.0f, 5.0f, 0.5f);
            c.body_rear_limit_cm =
                rf(L"body_rear_limit_cm", L"0.9", 0.5f, 8.0f, 0.9f);
            c.body_rear_size = rf(L"body_rear_size", L"1.21", 0.5f, 2.0f, 1.21f);
            c.body_rear_width = rf(L"body_rear_width", L"1.12", 0.5f, 2.0f, 1.12f);
            c.body_rear_height =
                rf(L"body_rear_height", L"1.01", 0.5f, 2.0f, 1.01f);
            c.body_rear_spread_cm =
                rf(L"body_rear_spread_cm", L"8", 0.0f, 16.0f, 8.0f);
            c.body_rear_core = rf(L"body_rear_core", L"0.14", 0.0f, 0.9f, 0.14f);
            c.body_rear_lift_cm =
                rf(L"body_rear_lift_cm", L"-1.8", -12.0f, 12.0f, -1.8f);
            c.body_rear_inward =
                rf(L"body_rear_inward", L"0.12", 0.0f, 1.0f, 0.12f);
            c.body_rear_touch_cm =
                rf(L"body_rear_touch_cm", L"2", -3.0f, 3.0f, 2.0f);
            c.body_rear_cleft_cm =
                rf(L"body_rear_cleft_cm", L"0.15", 0.0f, 3.0f, 0.15f);
            c.body_rear_cleft_width_cm =
                rf(L"body_rear_cleft_width_cm", L"2", 0.5f, 6.0f, 2.0f);
            c.body_rear_seam_cm =
                rf(L"body_rear_seam_cm", L"1", 0.0f, 4.0f, 1.0f);
            c.body_rear_debug = rb(L"body_rear_debug", false);
            c.body_rear_test_cm =
                rf(L"body_rear_test_cm", L"0", -5.0f, 5.0f, 0.0f);
            c.body_rear_dent = rf(L"body_rear_dent", L"0.62", 0.0f, 2.0f, 0.62f);
            c.body_rear_motion = rb(L"body_rear_motion", true);
            c.body_rear_event_cm =
                rf(L"body_rear_event_cm", L"2", 0.0f, 4.0f, 2.0f);
            c.body_rear_flare_cm =
                rf(L"body_rear_flare_cm", L"0.2", -3.0f, 5.0f, 0.2f);
            c.body_rear_flare_start_cm =
                rf(L"body_rear_flare_start_cm", L"3.9", 0.0f, 10.0f, 3.9f);
            c.body_rear_cleft_close_cm =
                rf(L"body_rear_cleft_close_cm", L"0.1", 0.0f, 1.5f, 0.1f);
            c.body_rear_seam_inset_cm =
                rf(L"body_rear_seam_inset_cm", L"0", 0.0f, 6.0f, 0.0f);
            c.body_rear_up_speed =
                rf(L"body_rear_up_speed", L"1.73", 0.25f, 3.0f, 1.73f);
            c.body_rear_up_damping =
                rf(L"body_rear_up_damping", L"1.41", 0.25f, 4.0f, 1.41f);
            c.body_rear_stride =
                rf(L"body_rear_stride", L"0.47", 0.0f, 1.0f, 0.47f);
        }
        value = read_float(L"vr", L"view_transition_seconds", L"0.3", path);
        g_config.view_transition_seconds = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 2.0f ? 2.0f : value) : 0.3f;
        value = read_float(L"vr", L"recenter_transition_seconds", L"0.35",
                           path);
        g_config.recenter_transition_seconds = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 2.0f ? 2.0f : value) : 0.35f;
        value = read_float(L"vr", L"recenter_same_view_seconds", L"0.22",
                           path);
        g_config.recenter_same_view_seconds = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 2.0f ? 2.0f : value) : 0.22f;
        g_config.recenter_behind_lara =
            read_bool(L"vr", L"recenter_behind_lara", true, path);
        value = read_float(L"vr", L"body_spring_angle", L"4", path);
        g_config.body_spring_angle = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 15.0f ? 15.0f : value) : 4.0f;
        g_config.roomscale_walk =
            read_bool(L"vr", L"roomscale_walk", true, path);
        g_config.wall_touch = read_bool(L"vr", L"wall_touch", true, path);
        g_config.water_reflection =
            read_bool(L"vr", L"water_reflection", true, path);
        g_config.water_effects =
            read_bool(L"vr", L"water_effects", true, path);
        g_config.water_waves = read_bool(L"vr", L"water_waves", true, path);
        value = read_float(L"vr", L"water_wave_size", L"0.6", path);
        g_config.water_wave_size = std::isfinite(value)
            ? (value < 0.05f ? 0.05f : value > 5.0f ? 5.0f : value) : 0.6f;
        value = read_float(L"vr", L"wall_touch_max_speed", L"2.6", path);
        g_config.wall_touch_max_speed = std::isfinite(value)
            ? (value < 0.5f ? 0.5f : value > 10.0f ? 10.0f : value) : 2.6f;
        g_config.first_person_hardcore =
            read_bool(L"vr", L"first_person_hardcore", false, path);
        value = read_float(L"vr", L"first_person_hardcore_threshold", L"20",
                           path);
        g_config.first_person_hardcore_threshold = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 60.0f ? 60.0f : value) : 20.0f;
        value = read_float(L"vr", L"roomscale_deadzone", L"0.15", path);
        g_config.roomscale_deadzone = std::isfinite(value)
            ? (value < 0.02f ? 0.02f : value > 0.6f ? 0.6f : value) : 0.15f;
        {
            wchar_t mode[32] = {};
            GetPrivateProfileStringW(L"vr", L"cutscene_mode", L"normal",
                                     mode, 32, path);
            g_config.cutscene_theatre = _wcsicmp(mode, L"theatre") == 0 ||
                                        _wcsicmp(mode, L"theater") == 0 ||
                                        _wcsicmp(mode, L"1") == 0;
        }
        value = read_float(L"vr", L"cutscene_screen_height", L"0", path);
        g_config.cutscene_screen_height =
            std::isfinite(value) && value >= 0.1f && value <= 10.0f
                ? value : 0.0f;
        value = read_float(L"vr", L"cutscene_screen_width", L"3.0", path);
        g_config.cutscene_screen_width = std::isfinite(value)
            ? (value < 0.5f ? 0.5f : value > 20.0f ? 20.0f : value) : 3.0f;
        g_config.gameplay_theatre =
            read_bool(L"vr", L"gameplay_theatre", false, path);
        g_config.board_diorama =
            read_bool(L"vr", L"board_diorama", false, path);
        g_config.board_diorama_round =
            read_bool(L"vr", L"board_diorama_round", false, path);
        {
            const float d = read_float(L"vr", L"board_round_diameter",
                                       L"0.5", path);
            g_config.board_round_diameter =
                std::isfinite(d) && d >= 0.05f && d <= 5.0f ? d : 0.5f;
            const float b = read_float(L"vr", L"board_round_below", L"0.1",
                                       path);
            g_config.board_round_below =
                std::isfinite(b) && b >= 0.0f && b <= 2.0f ? b : 0.1f;
            g_config.board_round_base =
                read_bool(L"vr", L"board_round_base", true, path);
            const float s = read_float(L"vr", L"board_round_base_size",
                                       L"1.0", path);
            g_config.board_round_base_size =
                std::isfinite(s) && s >= 0.3f && s <= 4.0f ? s : 1.0f;
        }
        {
            const wchar_t* keys[4] = { L"board_diorama_width",
                L"board_diorama_depth", L"board_diorama_height",
                L"board_diorama_below" };
            const wchar_t* defaults[4] = { L"0.6", L"0.6", L"0.45", L"0.15" };
            float* fields[4] = { &g_config.board_diorama_width,
                &g_config.board_diorama_depth, &g_config.board_diorama_height,
                &g_config.board_diorama_below };
            const float fallback[4] = { 0.6f, 0.6f, 0.45f, 0.15f };
            for (int k = 0; k < 4; ++k)
            {
                const float v = read_float(L"vr", keys[k], defaults[k], path);
                *fields[k] = std::isfinite(v) && v >= 0.0f && v <= 5.0f
                    ? v : fallback[k];
            }
        }
        {
            wchar_t colour[32] = {};
            GetPrivateProfileStringW(L"vr", L"theatre_backdrop", L"000000",
                                     colour, 32, path);
            const wchar_t* digits = colour;
            if (digits[0] == L'#')
                ++digits;
            else if (digits[0] == L'0' &&
                     (digits[1] == L'x' || digits[1] == L'X'))
                digits += 2;
            g_config.theatre_backdrop =
                (unsigned)wcstoul(digits, nullptr, 16) & 0xFFFFFFu;
        }
        value = read_float(L"vr", L"cutscene_screen_distance", L"2.5", path);
        g_config.cutscene_screen_distance = std::isfinite(value)
            ? (value < 0.5f ? 0.5f : value > 20.0f ? 20.0f : value) : 2.5f;
        {
            wchar_t scale[32] = {};
            GetPrivateProfileStringW(L"vr", L"cutscene_scale", L"auto",
                                     scale, 32, path);
            const float fixed = (float)_wtof(scale);
            g_config.cutscene_scale = _wcsicmp(scale, L"auto") != 0 &&
                std::isfinite(fixed) && fixed > 0.0f
                ? (fixed < 0.1f ? 0.1f : fixed > 50.0f ? 50.0f : fixed)
                : 0.0f;
        }
        value = read_float(L"vr", L"first_person_eye_height", L"70", path);
        g_config.first_person_eye_height =
            value >= -100.0f && value <= 180.0f ? value : 70.0f;
        value = read_float(L"vr", L"first_person_smoothing", L"0.08", path);
        g_config.first_person_smoothing =
            value >= 0.0f && value <= 1.0f ? value : 0.08f;
        g_config.ui_passthrough = read_bool(L"vr", L"ui_passthrough", true, path);
        g_config.menu_world_locked = read_bool(L"vr", L"menu_world_locked", true, path);
        g_config.pause_world_locked =
            read_bool(L"vr", L"pause_world_locked", true, path);
        value = read_float(L"vr", L"menu_distance", L"2", path);
        g_config.menu_distance = value <= 0.0f ? 0.0f
            : value < 0.5f ? 0.5f : value > 10.0f ? 10.0f
            : value == value ? value : 2.0f;
        g_config.menu_pointer = read_bool(L"vr", L"menu_pointer", true, path);
        g_config.menu_platform =
            read_bool(L"vr", L"menu_platform", true, path);
        value = read_float(L"vr", L"menu_platform_size", L"9.7", path);
        g_config.menu_platform_size =
            value >= 2.0f && value <= 20.0f ? value : 9.7f;
        value = read_float(L"vr", L"menu_platform_height", L"1.51", path);
        g_config.menu_platform_height =
            value >= 0.3f && value <= 3.0f ? value : 1.51f;
        value = read_float(L"vr", L"menu_platform_turn", L"-16", path);
        g_config.menu_platform_turn =
            value >= -180.0f && value <= 180.0f ? value : -16.0f;
        g_config.menu_platform_scenery =
            read_bool(L"vr", L"menu_platform_scenery", false, path);
        g_config.menu_layout = read_bool(L"vr", L"menu_layout", true, path);
        g_config.menu_style = read_bool(L"vr", L"menu_style", true, path);
        g_config.menu_blur = read_bool(L"vr", L"menu_blur", true, path);
        value = read_float(L"vr", L"menu_opacity", L"0.75", path);
        g_config.menu_opacity =
            value >= 0.2f && value <= 1.0f ? value : 0.75f;
        value = read_float(L"vr", L"menu_turn", L"8", path);
        g_config.menu_turn = value >= -60.0f && value <= 60.0f ? value : 8.0f;
        value = read_float(L"vr", L"menu_lara_distance", L"2.2", path);
        g_config.menu_lara_distance =
            value >= 0.5f && value <= 10.0f ? value : 2.2f;
        value = read_float(L"vr", L"menu_lara_side", L"30", path);
        g_config.menu_lara_side =
            value >= -180.0f && value <= 180.0f ? value : 30.0f;
        value = read_float(L"vr", L"menu_lara_turn", L"0", path);
        g_config.menu_lara_turn =
            value >= -180.0f && value <= 180.0f ? value : 0.0f;
        value = read_float(L"vr", L"menu_lara_up", L"0", path);
        g_config.menu_lara_up = value >= -1.5f && value <= 1.5f ? value : 0.0f;
        value = read_float(L"vr", L"menu_model_distance", L"0.75", path);
        g_config.menu_model_distance =
            value >= 0.4f && value <= 1.0f ? value : 0.75f;
        value = read_float(L"vr", L"photo_fov", L"110", path);
        g_config.photo_fov =
            value >= 60.0f && value <= 116.0f ? value : 110.0f;
        value = read_float(L"vr", L"menu_scene_turn", L"0", path);
        g_config.menu_scene_turn =
            value >= -180.0f && value <= 180.0f ? value : 0.0f;
        g_config.hide_gameplay_hud =
            read_bool(L"vr", L"hide_gameplay_hud", false, path);
        {
            wchar_t text[32]{};
            GetPrivateProfileStringW(L"vr", L"tp_scale_control", L"sliders",
                                     text, 32, path);
            g_config.tp_scale_control = _wcsicmp(text, L"both") == 0 ? 0
                : _wcsicmp(text, L"sliders") == 0 ? 2 : 1;
        }
        {
            wchar_t text[32]{};
            GetPrivateProfileStringW(L"controls", L"control_scheme",
                                     L"interaction", text, 32, path);
            g_config.control_scheme =
                _wcsicmp(text, L"interaction") == 0 ? 1
                : (_wcsicmp(text, L"alternate") == 0 ||
                   _wcsicmp(text, L"underworld") == 0) ? 2 : 0;
        }
        value = read_float(L"vr", L"ui_scale", L"0.6", path);
        g_config.ui_scale = value >= 0.1f && value <= 2.0f ? value : 0.6f;
        value = read_float(L"vr", L"first_person_arm_stretch", L"1.5", path);
        g_config.first_person_arm_stretch =
            value >= 1.0f && value <= 2.0f ? value : 1.0f;
        value = read_float(L"vr", L"hud_scale", L"0.6", path);
        g_config.hud_scale = value >= 0.1f && value <= 2.0f ? value : 0.6f;
        value = read_float(L"vr", L"binocular_scale", L"0.6", path);
        g_config.binocular_scale = value >= 0.1f && value <= 2.0f ? value : 0.6f;
        value = read_float(L"vr", L"hud_follow_degrees", L"90", path);
        g_config.hud_follow_degrees = value >= 0.0f && value <= 90.0f ? value : 90.0f;
        value = read_float(L"vr", L"hud_follow", L"0.85", path);
        g_config.hud_follow = value >= 0.0f && value <= 1.0f ? value : 0.85f;
        g_config.hud_lock_height =
            read_bool(L"vr", L"hud_lock_height", true, path);
        value = read_float(L"vr", L"hud_height_degrees", L"10", path);
        g_config.hud_height_degrees =
            value >= -60.0f && value <= 60.0f ? value : 10.0f;
        {
            const auto clamped = [](float v, float low, float high,
                                    float fallback) {
                return std::isfinite(v) ? (v < low ? low : v > high ? high : v)
                                        : fallback;
            };
            g_config.overlay_vr_distance = clamped(
                read_float(L"vr", L"overlay_vr_distance", L"1.0", path),
                0.3f, 5.0f, 1.0f);
            g_config.overlay_vr_width_degrees = clamped(
                read_float(L"vr", L"overlay_vr_width_degrees", L"38", path),
                10.0f, 120.0f, 38.0f);
            g_config.overlay_vr_yaw_degrees = clamped(
                read_float(L"vr", L"overlay_vr_yaw_degrees", L"15", path),
                -90.0f, 90.0f, 15.0f);
            g_config.overlay_vr_pitch_degrees = clamped(
                read_float(L"vr", L"overlay_vr_pitch_degrees", L"-10", path),
                -60.0f, 60.0f, -10.0f);
            g_config.overlay_vr_open_hold = clamped(
                read_float(L"vr", L"overlay_vr_open_hold", L"0.6", path),
                0.0f, 3.0f, 0.6f);
            g_config.overlay_show_advanced =
                read_bool(L"vr", L"overlay_show_advanced", false, path);
            g_config.overlay_body_debug =
                read_bool(L"vr", L"overlay_body_debug", false, path);
            g_config.overlay_god_debug =
                read_bool(L"vr", L"overlay_god_debug", false, path);
        }
        value = read_float(L"vr", L"cull_fov_degrees", L"120", path);
        g_config.cull_fov_degrees =
            value >= 100.0f && value <= 150.0f ? value : 120.0f;
        g_config.view_prescale_fix =
            read_bool(L"vr", L"view_prescale_fix", true, path);

        g_config.controllers = read_bool(L"controls", L"controllers", true, path);
        {
            // Deliberately not in kDefaults: writing the new keys' defaults
            // into an older INI would override its immersive_controls.
            const bool legacy =
                read_bool(L"controls", L"immersive_controls", true, path);
            g_config.hands_on_controllers =
                read_bool(L"controls", L"hands_on_controllers", legacy, path);
            g_config.gesture_controls =
                read_bool(L"controls", L"gesture_controls", legacy, path);
        }
        {
            wchar_t menu[32] = {};
            GetPrivateProfileStringW(L"controls", L"gear_menu", L"radial",
                                     menu, 32, path);
            g_config.gear_menu_radial = _wcsicmp(menu, L"radial") == 0;
        }
        g_config.stick_walk = read_bool(L"controls", L"stick_walk", true, path);
        g_config.finger_tracking =
            read_bool(L"controls", L"finger_tracking", false, path);
        value = read_float(L"controls", L"finger_rest_curl", L"0.07", path);
        g_config.finger_rest_curl = std::isfinite(value)
            ? (value < 0.0f ? 0.0f : value > 0.6f ? 0.6f : value) : 0.07f;
        value = read_float(L"controls", L"stick_walk_threshold", L"0.7", path);
        g_config.stick_walk_threshold = std::isfinite(value)
            ? (value < 0.3f ? 0.3f : value > 1.0f ? 1.0f : value) : 0.7f;
        {
            wchar_t key[32] = {};
            GetPrivateProfileStringW(L"controls", L"walk_key", L"shift",
                                     key, 32, path);
            g_config.walk_vk = _wcsicmp(key, L"ctrl") == 0 ||
                               _wcsicmp(key, L"control") == 0
                ? (unsigned short)0xA2 : (unsigned short)0xA0;
        }
        g_config.left_handed =
            read_bool(L"controls", L"left_handed", false, path);
        g_config.mirror_controls =
            read_bool(L"controls", L"mirror_controls", false, path);
        {
            wchar_t draw[32] = {};
            GetPrivateProfileStringW(L"controls", L"weapon_draw", L"auto",
                                     draw, 32, path);
            g_config.draw_auto = _wcsicmp(draw, L"hold") != 0;
        }
        g_config.two_handed_guns =
            read_bool(L"controls", L"two_handed_guns", true, path);
        {
            wchar_t mode[32] = {};
            GetPrivateProfileStringW(L"controls", L"pistol_mode", L"akimbo",
                                     mode, 32, path);
            g_config.single_pistols = _wcsnicmp(mode, L"single", 6) == 0;
            wchar_t aim[32] = {};
            GetPrivateProfileStringW(L"controls", L"aim_mode", L"hand", aim,
                                     32, path);
            g_config.aim_mode = _wcsicmp(aim, L"hands_head") == 0 ? 2
                              : _wcsicmp(aim, L"hands") == 0 ? 1 : 0;
            wchar_t turn[32] = {};
            GetPrivateProfileStringW(L"controls", L"turn_mode", L"smooth",
                                     turn, 32, path);
            g_config.snap_turn = _wcsicmp(turn, L"snap") == 0;
            g_config.face_ledges =
                read_bool(L"controls", L"face_ledges", true, path);
            g_config.push_faces_object =
                read_bool(L"controls", L"push_faces_object", true, path);
            g_config.invert_turn = read_bool(L"controls", L"invert_turn",
                                             false, path);
            const float degrees = read_float(L"controls",
                                             L"snap_turn_degrees", L"30",
                                             path);
            g_config.snap_turn_degrees =
                std::isfinite(degrees) && degrees >= 5.0f && degrees <= 180.0f
                    ? degrees : 30.0f;
            const float speed = read_float(L"controls",
                                           L"smooth_turn_speed", L"120",
                                           path);
            g_config.smooth_turn_speed =
                std::isfinite(speed) && speed >= 30.0f && speed <= 360.0f
                    ? speed : 120.0f;
            const int bars = GetPrivateProfileIntW(L"controls",
                                                   L"bike_handlebars", 1,
                                                   path);
            g_config.bike_handlebars = bars >= 0 && bars <= 3 ? bars : 1;
            const float steer = read_float(L"controls", L"bike_steer_range",
                                           L"0.10", path);
            g_config.bike_steer_range =
                std::isfinite(steer) && steer >= 0.03f && steer <= 0.4f
                    ? steer : 0.10f;
            const float twist = read_float(L"controls", L"bike_twist_range",
                                           L"30", path);
            g_config.bike_twist_range =
                std::isfinite(twist) && twist >= 10.0f && twist <= 90.0f
                    ? twist : 30.0f;
            g_config.bike_handlebar_markers = GetPrivateProfileIntW(
                L"controls", L"bike_handlebar_markers", 0, path) != 0;
        }
        {
            wchar_t mode[32] = {};
            GetPrivateProfileStringW(L"controls", L"two_handed_mode", L"auto",
                                     mode, 32, path);
            g_config.two_handed_mode =
                _wcsnicmp(mode, L"toggle", 6) == 0 ? 1
                : _wcsnicmp(mode, L"hold", 4) == 0 ? 2 : 0;
            float v = read_float(L"controls", L"two_handed_grip_distance",
                                 L"0.30", path);
            g_config.two_handed_grip_distance =
                std::isfinite(v) && v >= 0.10f && v <= 0.80f ? v : 0.30f;
            v = read_float(L"controls", L"two_handed_radius", L"0.15", path);
            g_config.two_handed_radius =
                std::isfinite(v) && v >= 0.03f && v <= 0.40f ? v : 0.15f;
            v = read_float(L"controls", L"two_handed_release_radius", L"0.22",
                           path);
            g_config.two_handed_release_radius =
                std::isfinite(v) && v <= 0.60f ? v : 0.22f;
            if (g_config.two_handed_release_radius <
                g_config.two_handed_radius + 0.03f)
                g_config.two_handed_release_radius =
                    g_config.two_handed_radius + 0.03f;
        }
        g_config.look_vertical = read_bool(L"controls", L"look_vertical", true, path);
        g_config.gyro_aim = read_bool(L"controls", L"gyro_aim", false, path);
        value = read_float(L"controls", L"gyro_sensitivity", L"1.0", path);
        g_config.gyro_sensitivity =
            value >= 0.2f && value <= 5.0f ? value : 1.0f;
        value = read_float(L"controls", L"gyro_limit_degrees", L"40", path);
        g_config.gyro_limit_degrees =
            value >= 10.0f && value <= 80.0f ? value : 40.0f;
        g_config.controller_aim =
            read_bool(L"controls", L"controller_aim", true, path);
        g_config.vr_crosshair =
            read_bool(L"controls", L"vr_crosshair", true, path);
        value = read_float(L"controls", L"look_speed", L"900", path);
        g_config.look_speed = value >= 50.0f && value <= 20000.0f ? value : 900.0f;
    }

    unsigned config_defaults_added()
    {
        return g_defaults_added;
    }

    unsigned config_physics_reset()
    {
        return g_physics_reset;
    }
}
