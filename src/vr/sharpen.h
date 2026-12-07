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
}
