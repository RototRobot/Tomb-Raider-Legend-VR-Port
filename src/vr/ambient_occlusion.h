#pragma once

#include <d3d9.h>

namespace trlvr
{
    struct AoSettings
    {
        float strength = 0.0f;      // 0 off .. 1
        float radius = 0.5f;        // metres
        bool show_only = false;     // the shading alone, on white
    };
    // Screen space ambient occlusion over the scene in the bound render
    // target (both eyes side by side), from the bound depth buffer. `clip`
    // is the world -> clip matrix the world was drawn with for each eye,
    // min_z / max_z its viewport depth range, units the game units in a
    // metre. Call when the scene is finished and before the interface.
    // All device state is put back. False if nothing was drawn.
    bool ao_draw(IDirect3DDevice9* device, const float clip[2][4][4],
                 float min_z, float max_z, float units,
                 const AoSettings& settings);
    // Before a device reset or a new device, and when it is switched off.
    void ao_release();
}
