#pragma once

#include <d3d9.h>

namespace trlvr
{
    // Contrast-adaptive sharpening (AMD FidelityFX CAS, sharpen only) over a
    // single-sample surface holding the frame for the headset. `halves` is
    // 2 for the side-by-side image: each eye is sharpened inside its own
    // half, never sampling across the seam. strength 0..1 (0 does nothing).
    // False if the shader could not be made or the pass failed; the frame
    // is then left as it was.
    bool sharpen_apply(IDirect3DDevice9* device, IDirect3DSurface9* target,
                       int halves, float strength);
    // Before a device reset or a new device: drops the copy texture and the
    // shader.
    void sharpen_release();
    // Colour grade over the same image, in this order: fake HDR (local tone
    // mapping), white balance, lift / gamma / gain, a LUT, saturation,
    // vibrance, posterize. The defaults leave the image unchanged;
    // with everything at its default the pass is skipped.
    struct GradeSettings
    {
        float fake_hdr = 0.0f;      // 0 off .. 1
        float temperature = 0.0f;   // -1 cool .. 1 warm
        float tint = 0.0f;          // -1 green .. 1 magenta
        float lift = 0.0f;          // -0.5 .. 0.5, shadows
        float gamma = 1.0f;         // 0.5 .. 2, mid-tones (above 1 brighter)
        float gain = 1.0f;          // 0.5 .. 2, highlights
        const wchar_t* lut = L"";   // file in trlvr_luts, "" = none
        float lut_strength = 1.0f;  // 0 .. 1
        float saturation = 1.0f;    // 0 grey .. 2 double
        float vibrance = 0.0f;      // -1 .. 1, dull colours more than strong
        float posterize = 0.0f;     // colour levels per channel, < 2 = off
    };
    bool grade_apply(IDirect3DDevice9* device, IDirect3DSurface9* target,
                     int halves, const GradeSettings& grade);
}
