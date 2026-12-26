#pragma once
// The VR session: headset, eye frusta, poses.
//
// The runtime is OpenXR (xr_runtime.cpp). This DLL is the game's d3d9.dll,
// so a missing or broken runtime must not stop the game from starting -- it
// logs why and the game runs flat.
#include "vr_math.h"

namespace trlvr
{
    struct TrackedPose;
    struct XrEyeView;

    // EyeCenter is not a real eye: it is the average of the two frusta with no
    // lateral offset, used while a single image is being sent to both eyes.
    enum Eye { EyeLeft = 0, EyeRight = 1, EyeCenter = 2 };

    // One eye's frustum, as the runtime describes it.
    struct EyeInfo
    {
        // Tangents of the half-angles from the view axis. Asymmetric on every
        // real headset, which is why the eye projection is off-centre.
        float tan_left, tan_right, tan_top, tan_bottom;

        // Offset from the head origin, in metres.
        float offset_x, offset_y, offset_z;

        // Eye-to-head rotation (-Z forward, +Y up; row-major). Identity on most
        // headsets; canted displays (Pimax and others) turn each eye outward,
        // and the tangents above are measured about that turned axis.
        float rot[3][3];
    };

    bool vr_init();

    void vr_shutdown();
    bool vr_ready();

    // Empty until vr_init succeeds.
    const char* vr_status();

    const EyeInfo& vr_eye(Eye eye);
    void vr_render_target_size(unsigned* width, unsigned* height);

    // Distance between the eyes in metres, from the runtime.
    float vr_ipd();

    // Width over height of an eye's frustum. Submitting a texture of a
    // different shape makes the compositor stretch it, because Submit with no
    // bounds means "this image is the whole frustum".
    float vr_eye_aspect();

    // The widest half-angle tangent either eye needs, across both axes. The
    // engine's culling frustum has to reach at least this far or geometry the
    // headset can see gets thrown away.
    float vr_max_tangent();

    // Once a frame, at the frame boundary. The poses themselves arrive
    // through vr_set_render_poses.
    void vr_update_pose();

    // The poses predicted for the frame about to be rendered (LOCAL space),
    // kPoseCount of them: head, left hand, right hand.
    void vr_set_render_poses(const TrackedPose* poses, unsigned count);

    // The eye frusta and offsets for that frame. Until the first call the
    // session reports a provisional symmetric frustum.
    void vr_set_eye_views(const XrEyeView eyes[2]);
    // The next frame drawn is a wide level photo (photo.h), `degrees` across,
    // until vr_photo_end. After the frame's eye views and poses are set.
    bool vr_photo_begin(float degrees);
    void vr_photo_end();
    bool vr_photo_frame();

    // Head pose as a view matrix in the engine's row-vector convention,
    // in game units. Identity until a pose has been read.
    const Mat4& vr_head_view();

    // The head's heading in the horizontal plane, radians. Driving the game
    // camera with this is what makes room visibility follow the head --
    // portals are projected from the camera and cannot be aimed any other
    // way. Reported whether or not the camera is being driven.
    float vr_head_yaw();
    // F4: distinct world origins of the next left-eye scene draws (skybox hunt).
    void vr_world_capture_start();

    // Call the direction the player is currently facing 'forward'. With a
    // mouse and keyboard the headset is rarely pointing where the desk is,
    // and reaching for the keyboard turns the chair.
    void vr_recenter();
    // The player's reset view: vr_recenter plus the live view's hand
    // adjustments (zoom, side, height, dragged board/theatre), scale kept.
    void vr_reset_view();
    unsigned vr_recenter_generation();

    // The head's displacement from the recentred origin, in engine units,
    // in the camera's own space.
    // The head rotation the camera should be given: recentred, turn-scaled,
    // rotation only. Composed onto the transform the engine built rather than
    // converted into its Euler convention -- see camera_head.cpp.
    Mat4 vr_head_rotation();

    // The complete view-space transform composed onto the game camera:
    // recentred/scaled rotation plus the optional scaled head displacement.
    // Keeping this construction in one place lets a paused frame advance from
    // the last camera-baked pose to the live pose without changing conventions.
    Mat4 vr_head_camera_view();

    // First-person uses Lara's live head bone as its world anchor, so the
    // headset translation must be relative to the physical position at which
    // that mode was entered rather than the SteamVR seated origin.
    void vr_set_head_position_origin(const float* xyz, bool active);

    // The main camera hook calls this immediately after baking the head pose.
    // During pause, GPU-side scene correction then starts from this exact pose
    // instead of applying the current pose twice.
    void vr_note_main_camera_head_applied();

    void vr_head_position(float* xyz);
    // How far the headset is below the position first person started at,
    // game units, positive downward (0 without an origin or positional
    // tracking). This is the physical height already in the camera.
    float vr_head_drop();
    bool vr_pose_valid();

    // Latest controller position in a yaw-only body frame, metres. This is a
    // practical torso approximation for gestures when no body tracker exists:
    // right/up/forward are positive along those player-relative directions.
    // The controller's own tracked point (no hand model), body frame.
    bool vr_controller_raw_body_position(bool left, float* right, float* up,
                                         float* forward);
    bool vr_controller_body_position(bool left, float* right, float* up,
                                     float* forward);
    // A controller's raw pose in SteamVR's tracking space: position in
    // metres and the 3x3 rotation (row-major, local axes as columns).
    bool vr_controller_tracking_pose(bool left, float pos[3], float rot[9]);
    // The same for pointing at menus: OpenXR's aim pose where there is one,
    // otherwise the controller pose.
    bool vr_pointer_tracking_pose(bool left, float pos[3], float rot[9]);
    // The headset's yaw-only forward in tracking space (x, z), unit.
    bool vr_hmd_tracking_forward(float* fx, float* fz);

    // Controller velocity relative to the headset along its yaw-only forward
    // direction, metres/second. Head turning alone does not count as a throw.
    bool vr_controller_body_forward_speed(bool left, float* speed);

    // Endpoint of a tracked controller-local +X, +Y or forward (-Z) axis,
    // in the same yaw-only body frame. Used by the hand alignment gizmo.
    bool vr_controller_body_axis_endpoint(bool left, int axis, float metres,
                                          float* right, float* up,
                                          float* forward);

    // Project a point in the same yaw-only body frame used by gestures into
    // an eye's normalized texture coordinates. This keeps the debug boundary
    // aligned with the actual classifier even while the player looks down.
    bool vr_project_body_point(Eye eye, float right, float up, float forward,
                               float* u, float* v);
    // Project an engine head-space point (game units, X right/Y down/Z
    // forward), as used by the tracked-hand grab-zone renderer.
    // The depth range the eyes' scene projection uses (game units) and game
    // units per head metre, to write depth values matching the scene's.
    bool vr_scene_depth_range(float* near_z, float* far_z, float* scale);
    // The same with the point's depth in front of the eye (metres); accepts
    // points from 5 mm out (vr_project_head_point needs 8 cm).
    bool vr_project_head_point_depth(Eye eye, float x, float y, float z,
                                     float* u, float* v, float* depth);
    bool vr_project_head_point(Eye eye, float x, float y, float z,
                               float* u, float* v);
    // The headset in the runtime's tracking space (metres, x right, y up,
    // z back): its position and its level forward (x, z; unit length).
    // False without a valid head pose or when it looks straight up/down.
    bool vr_head_tracking_level(float position[3], float* forward_x,
                                float* forward_z);
    // Project a fixed point in that tracking space into an eye's normalized
    // texture coordinates, with its depth in front of the eye in metres
    // (negative or small behind it -- the caller decides; u and v are only
    // meaningful with a positive depth). False without a head pose.
    bool vr_project_tracking_point(Eye eye, const float point[3], float* u,
                                   float* v, float* depth);

    // Pointing at the game's menu panel with a controller. The ray in
    // tracking space (metres), ending on the panel when it meets it, and the
    // place it points at in the game's own menu cursor coordinates (0..1
    // from the top left). hit: inside the menu picture. False when no menu
    // panel is up, the setting is off or the controller is not tracked.
    struct MenuPointer
    {
        bool hit;
        float u, v;
        float from[3], to[3];
    };
    bool vr_menu_pointer(bool left, MenuPointer* out);

    // The ruins platform under the player on the main menu (2026-12-24): up
    // while the main menu is and its panel is placed. The clip matrix takes
    // the model (menu_platform_place) to this eye's clip space, with the
    // scene's own depth mapping.
    bool vr_menu_platform_active();
    // The title scene's name in the game's table; false if there is none.
    bool vr_menu_scene_name(char out[17]);
    // Width over height of the menu's picture as it hangs in the room.
    float vr_menu_panel_aspect();
    // The menu panel's picture place (u, v, 0, 1; 0..1, v down) to this
    // eye's clip space, row vectors. False while no menu hangs as a panel.
    bool vr_menu_panel_clip(Eye eye, float out[4][4]);
    bool vr_menu_platform_clip(Eye eye, float out[4][4]);
    // Once per frame: Lara and the title camera where [vr] menu_layout puts
    // them, by editing the title scene's own table.
    void vr_menu_layout_frame();
    // The still camera a menu item at depth z is placed from, instead of the
    // head's. False when no main menu hangs in the room.
    bool vr_menu_model_camera(float z, float camera_to_world[16],
                              float* projection_distance);

    // Latest tracked controller transform relative to the HMD, in engine
    // coordinates and units. This is intentionally independent of the game
    // camera so first-person rendering can compose it with the camera's final
    // camera-to-world transform without feeding controller motion into game
    // simulation.
    bool vr_controller_head_pose(bool left, Mat4* controller_to_head);
    // Gyro aiming ([controls] gyro_aim), in the same terms: at the eyes,
    // pointing where the PlayStation pad was turned to. False unless that
    // pad is what is being played with. Called every frame while aiming;
    // after a pause it starts from the middle of the view.
    bool vr_gyro_aim_head_pose(Mat4* aim_to_head);
    // The pointing pose of vr_pointer_tracking_pose, in the same head frame.
    bool vr_pointer_head_pose(bool left, Mat4* pointer_to_head);

    // A yaw-only body-frame point (metres, as vr_controller_body_position
    // reports it) in the same head space and units as the translation of
    // vr_controller_head_pose. Lets placed gear be drawn exactly where its
    // grab zone is tested.
    bool vr_body_point_head_position(float right, float up, float forward,
                                     float out[3]);

    // The per-eye projection, built to match the conventions of the projection
    // the game itself uploaded.
    Mat4 vr_eye_projection(Eye eye, const GameProjection& game);

    // The projection above with the head pose composed in front of it. This is
    // what replaces the game's c0..c3.
    Mat4 vr_eye_matrix(Eye eye, const GameProjection& game);

    // Replace a c0..c3 upload with the headset's equivalent. Handles both the
    // pure projection that view-space geometry gets and the full
    // world-view-projection that world-space geometry gets. Returns false if
    // these registers should be left exactly as they are.
    bool vr_substitute_c0(const float* in_regs16, float* out_regs16);

    // The same, for an explicit eye rather than whichever one the alternating
    // path is currently on. Same-frame stereo issues each draw twice and needs
    // to choose the matrix per pass.
    // SteamVR grip pose (palm-centred, mirrored left/right) as a fixed offset
    // from each controller's raw pose: grip-local -> raw-local, metres.
    void vr_set_controller_grip_offset(bool left, const Mat4& metres);
    bool vr_controller_grip_offset(bool left, Mat4* metres);
    // The grip pose in the head frame, like vr_controller_head_pose.
    bool vr_controller_grip_head_pose(bool left, Mat4* grip_to_head);

    // Hand calibration (pause menu "Hand Calibration", user 2026-10-06:
    // Quest testers' hands did not line up with their controllers). Lara's
    // hands are held in a fixed pose in front of the player -- guns forward,
    // thumbs up -- and the player brings each controller to where it should
    // sit in that hand and squeezes its grip. The difference becomes a rigid
    // correction in that controller's grip frame, applied inside
    // vr_controller_grip_head_pose, so hands, guns, aim and grab zones all
    // follow it. Saved to [vr] hand_calibration_left/_right.
    void vr_hand_calibration_request_from_menu();
    bool vr_hand_calibration_menu_pending();
    void vr_hand_calibration_clear_menu_request();
    // Fixes the reference pose in front of the current head. False (and
    // logged) without grip poses for both hands. with_aim: after the hands,
    // a pistol aim step (first person with the pistols drawn).
    bool vr_hand_calibration_begin(bool with_aim);
    // Steps (user 2026-10-07): 0 hand alignment, 1 pistol aim. Each can be
    // skipped (keeping what was saved before) and saves on its own.
    int vr_hand_calibration_step();
    void vr_hand_calibration_skip();
    // Pistol aim: the aim hand (left_handed picks it) points its drawn
    // pistol at the target and pulls the trigger; the direction from its
    // grip to the target becomes the grip aim (mirrored for the other hand).
    bool vr_hand_calibration_aim(bool left);
    // The aim target in head space (game units), while step 1 is up.
    bool vr_hand_calibration_target(float head_point[3]);
    void vr_hand_calibration_cancel(const char* reason);
    bool vr_hand_calibration_active();
    bool vr_hand_calibration_locked(bool left);
    // Lock one hand where its controller is now. True when it locked; the
    // second hand saves both and ends calibration.
    bool vr_hand_calibration_lock(bool left);
    // The SteamVR grip pose without any calibration (head frame, game
    // units): where the palm really is, for the calibration guide.
    bool vr_controller_grip_uncorrected_head_pose(bool left, Mat4* out);
    // The headset's forward direction flattened to the floor, in tracking
    // space (x, z) -- the yaw the body-frame zones are measured in.
    bool vr_head_forward_xz(float* x, float* z);
    // The head's displacement from its position origin as the camera uses
    // it (vr_head_camera_view): the base camera's own axes, game units,
    // move scale applied. False without a position origin.
    bool vr_head_position_offset(float out[3]);
    // Move the position origin by d (same axes and units): the eye keeps
    // its place in the world while the body under it is moved (roomscale),
    // or stops where it is when the body cannot follow (a wall).
    void vr_shift_head_position_origin(const float d[3]);
    // The palm of Lara's hand model (hand_model 2, after hand calibration)
    // in the head frame, game units -- the same for every controller,
    // since calibration fits the model to the real hand.
    bool vr_hand_palm_head_position(bool left, float out[3]);
    // Lara's index fingertip, estimated: 9 cm from the palm along the
    // grip's forward. Head frame (game units) / body frame (metres).
    // Interaction zones (gear cross, sliders, theatre handles) accept it
    // as well as the palm (user 2026-10-12).
    bool vr_hand_fingertip_head_position(bool left, float out[3]);
    bool vr_hand_fingertip_body_position(bool left, float* right, float* up,
                                         float* forward);
    // A head-frame point (game units) in the body frame of
    // vr_controller_body_position (metres: right, up, forward).
    bool vr_head_point_body_position(const float head[3], float* right,
                                     float* up, float* forward);
    bool vr_hand_palm_body_position(bool left, float* right, float* up,
                                    float* forward);

    // Cutscene theatre (cutscene_mode = theatre): true while a cutscene is
    // shown through the room-fixed window. The head view is then measured
    // from where the head was when the cutscene began (so the cutscene
    // camera is "at" that spot, looking through the window), at 1:1.
    bool vr_theatre_active();
    // The black surround as a triangle list in the head frame (game
    // units): a closed box round the player with the window cut out of its
    // front. Returns the vertex count (0 when inactive); alpha fades in.
    unsigned vr_theatre_surround(float (*out)[3], unsigned* colours,
                                 unsigned max, float* alpha);
    // The theatre window's move handle (a bar under the window): grip it
    // to drag the window round the room. claim[hand] while that grip is
    // on it (not the game's grapple/lock-on); entered[hand] the frame a
    // hand first reaches it.
    void vr_theatre_handle_update(bool left_grip, bool right_grip,
                                  bool claim[2], bool entered[2]);
    // Board-mode diorama (board_diorama): active while board-mode play is
    // shown through the box. The box is fixed in the room round Lara's
    // spot (board_distance ahead, board_height below the head at the last
    // recentre). Writes the open faces to mark as head-frame triangles
    // (game units) and whether the eye is inside the box: from outside the
    // world shows only through the facing openings, from inside everywhere
    // but the openings.
    bool vr_diorama_active();
    // Round-table diorama: on, and its closed cylinder (one winding all
    // round). Game-world triangles (z up) on the board's centre; 576
    // vertices.
    bool vr_diorama_round();
    unsigned vr_diorama_cylinder(float (*out)[3], unsigned max);
    // Game world -> this eye's clip space, as this frame's world draws.
    bool vr_world_clip_matrix(Eye eye, float out[4][4]);
    // Round table: the clip planes (clip space, kept where >= 0) of the
    // world draw just substituted for this eye, so geometry outside the
    // table on the head's side is not drawn. False: none for this draw.
    bool vr_draw_cut_planes(Eye eye, float out[6][4], unsigned* count);
    // A hand is at (or holding) one of the tray's handles.
    bool vr_round_tray_hover();
    // Which tray handle to light (0 +x, 1 -x, 2 +y, 3 -y), or -1.
    int vr_round_tray_glow();
    // Where the round table stands this frame: its centre at Lara's floor
    // (game world, z up), its radius and the game units per table metre.
    bool vr_round_table_place(float centre[3], float* radius, float* units);
    // The viewport depth range of the draw just substituted (stereo), kept
    // with this frame's world-draw depth set-ups; the most used one's
    // range; and a new frame's count.
    void vr_note_draw_viewport_depth(float min_z, float max_z);
    bool vr_world_viewport_depth(float* min_z, float* max_z);
    void vr_world_depth_kinds_reset();
    // The round table's rim: a flat band at its edge (game world), 576
    // vertices, from the last vr_diorama_cylinder.
    unsigned vr_diorama_rim(float (*out)[3], unsigned max);
    // Where the diorama's handle has moved the board: metres (right, up,
    // forward) in the recentred frame. camera_head places the board seat
    // by it, so the world moves with the box.
    void vr_board_offset(float out[3]);
    // The diorama's handle bar and size handle as head-frame triangles,
    // with a colour per vertex (0xRRGGBB); 18 vertices.
    unsigned vr_diorama_handle(float (*out)[3], unsigned max,
                               unsigned* colours);
    unsigned vr_diorama_openings(float (*out)[3], unsigned max,
                                 bool* eye_inside);
    // The dark room (theatre or diorama) is being drawn this frame.
    bool vr_dark_room_active();
    // Diorama marks its openings with kTheatreHandStencil + 1, so one
    // masked test (mask 0xFE) skips hands and openings together.

    // Theatre: the stencil value the third-person controller hands write
    // (all eight bits) as they are drawn; the dark room is drawn wherever
    // the stencil is not exactly this. A single bit was not enough: the
    // game's own water marks the stencil with the high bit set too (user
    // screenshots 2026-10-10: ground behind water showed through).
    const unsigned kTheatreHandStencil = 0x5A;
    // The outfit screen's preview Lara: the menu and its blur skip these
    // pixels. The platform skips them too (its test leaves out the top bit).
    const unsigned kMenuModelStencil = kTheatreHandStencil | 0x80;
    // Head frame (game units) -> this eye's D3D clip space, row vectors:
    // the headset's own frustum, for drawing with fixed-function clipping.
    bool vr_head_clip_matrix(Eye eye, float out[4][4]);
    bool vr_substitute_c0_for_eye(const float* in_regs16, float* out_regs16, Eye eye);
    // The other eye of the draw just substituted (stereo draws in DXVK work
    // out both eyes back to back): a world-space draw reuses the first eye's
    // decomposition and only takes this eye's tail; anything else goes the
    // full way.
    bool vr_substitute_c0_other_eye(const float* in_regs16, float* out_regs16, Eye eye);

    // Remember what the game asked for and what we uploaded instead, so a
    // draw can revisit the decision. The state that identifies the interface
    // -- depth testing off -- is not set until after the matrix is uploaded,
    // so upload time is too early to judge. Same-frame stereo will want the
    // same thing for the opposite reason: a matrix per draw, not per upload.
    void vr_note_c0(const float* game, const float* uploaded);

    // True if the draw about to be issued needs different registers from the
    // ones currently uploaded, and fills them in.
    bool vr_draw_c0_override(float* out_regs16);

    // What to put back afterwards.
    const float* vr_draw_c0_restore();

    // What the game last uploaded, before any substitution. Same-frame
    // stereo rebuilds a matrix per eye from this.
    const float* vr_game_c0();
    bool vr_have_game_c0();

    // Bounded ledge-hand diagnostic. Call after the per-eye c0 upload and
    // immediately before the tagged GPU draw. `actual_regs16` is the device's
    // current c0..c3, or null if GetVertexShaderConstantF failed.
    void vr_log_hand_draw_c0_sample(int hand, int marker, Eye eye,
                                    const float* actual_regs16);

    // Whether the surface currently bound is the one the scene is drawn
    // into. Shadow maps and post targets are not.
    bool vr_drawing_the_scene();

    // Size of one eye within the render target currently bound. Besides the
    // main scene, this recognises the explicitly marked half-resolution water
    // pass, whose two eyes are packed into that smaller target as well.
    bool vr_stereo_target_eye_size(unsigned* width, unsigned* height);

    // The render target currently bound. Recorded so the log can say which
    // surface each kind of projection belongs to -- the menu and the scene
    // are not necessarily drawn to the same one.
    void vr_set_render_target_size(unsigned width, unsigned height);

    // The back buffer's size, which is what the main scene is drawn at. Passes
    // targeting anything else -- shadow maps especially -- are left alone.
    void vr_set_scene_size(unsigned width, unsigned height);

    Eye vr_current_eye();
    void vr_set_current_eye(Eye eye);

}
