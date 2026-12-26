#pragma once

// A wide flat picture of the game for people outside VR (user 2026-12-26).
// For one frame the two eyes stand in the same place and each draws half of
// one wide view; side by side they are the picture. The matrices every draw
// already gets are remapped, so nothing else has to know about it.

namespace trlvr
{
    // Clip x and y in the photo from an eye's clip x, y and w.
    struct PhotoRemap
    {
        float x[3], y[3];
    };

    // tangents: the eye's left, right, down and up edge (EyeInfo's order).
    // half_w, half_h: tangents of half the photo's view. up: where the
    // world's up points in the head's right / up plane; the photo is level.
    bool photo_remap(const float tangents[4], int eye, float half_w,
                     float half_h, float up_x, float up_y, PhotoRemap* out);

    // The photo's size from the two eyes' image: 3840x2160, or smaller when
    // the image has fewer pixels than that across.
    void photo_size(unsigned width, unsigned* out_w, unsigned* out_h);

    // Scales `pixels` (32-bit BGRX rows of w * 4 bytes, from malloc; freed
    // here) and writes them as a PNG into the game folder's "photos", on a
    // thread of its own. False if it could not be started.
    bool photo_save_async(unsigned char* pixels, unsigned w, unsigned h);

    // True once when a save has ended; name: the file, empty if it failed.
    bool photo_save_result(wchar_t* name, unsigned capacity);

    // The work of that thread (also for tests).
    bool photo_write_png(const wchar_t* path, unsigned char* pixels,
                         unsigned w, unsigned h, unsigned out_w,
                         unsigned out_h);
}
