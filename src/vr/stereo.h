#pragma once
// Same-frame stereo: both eyes drawn in the same frame, in step.
//
// Alternating eyes gave real depth cheaply, but each eye only refreshes at
// half the frame rate and the two are taken a frame apart. See stereo.cpp.

#include <windows.h>
#include <d3d9.h>

namespace trlvr
{
    // On, and everything it needs is in place.
    bool stereo_same_frame_active();

    // The size of one eye's half of the target. The surface itself is twice
    // this wide.
    void stereo_set_eye_size(unsigned width, unsigned height);
    unsigned stereo_eye_width();
    unsigned stereo_eye_height();

    // Double the width of a surface the game is asking for, if it is one the
    // scene is drawn into.
    void stereo_widen(UINT* width, UINT height);

    // How many times the draw about to be issued should be sent: two while the
    // scene is being drawn, one otherwise.
    int stereo_passes();
    // Stereo draws in DXVK: both eyes' viewports and c0..c3 for this draw,
    // worked out as stereo_begin_pass does for each pass, without touching
    // the device (which is left with the game's own viewport and c0).
    void stereo_fill_eyes(IDirect3DDevice9* device, D3DVIEWPORT9 viewport[2],
                          float c0[2][16]);

    // Point the next draw at one eye's half of the target.
    void stereo_begin_pass(IDirect3DDevice9* device, int pass);

    // Round table cut planes (vr_draw_cut_planes) for the draw being issued.
    // stereo_begin_pass sets each eye's own; stereo_fill_eyes enables them
    // and leaves both eyes' for the DXVK stereo draw to take
    // (stereo_take_cut). stereo_cut_end, after the draw, switches them off.
    bool stereo_take_cut(unsigned* count, float planes[2][6][4]);
    void stereo_cut_end(IDirect3DDevice9* device);

    // The passes leave the viewport and c0..c3 as the last eye set them; the
    // game's own values are put back only when something needs them. Call
    // this before anything that reads or depends on the device's viewport or
    // c0..c3 (a draw that is not stereo, a Get*, Clear, a target change,
    // Present, mod drawing on the real device).
    void stereo_restore_game_state(IDirect3DDevice9* device);

    // The game itself set the viewport / vertex constants [start, start +
    // count): its value now stands, so there is nothing of ours to restore.
    void stereo_note_game_viewport();
    void stereo_note_game_constants(UINT start, UINT count);

    // Something other than begin_pass changed the viewport after it.
    void stereo_note_viewport_modified();
}
