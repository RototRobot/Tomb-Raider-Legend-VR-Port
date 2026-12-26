#pragma once

#include <cmath>

// Pure part of ambient_occlusion.cpp (unit-tested in mathtest).
namespace trlvr
{
    // What turns one eye's depth and place in the picture back into a point
    // in front of that eye, in game units.
    struct AoView
    {
        // depth (units) = b / (ndc z - a)
        float a = 0.0f, b = 0.0f;
        // x (units) = (ndc x - ox) * tx * depth, and y alike
        float tx = 0.0f, ty = 0.0f, ox = 0.0f, oy = 0.0f;
    };

    // From the matrix the world itself was drawn with (world -> clip, row
    // vectors), so whatever near plane, zoom or lens shape is in use is
    // already right. False for anything that is not a perspective view.
    inline bool ao_view_from_clip(const float m[4][4], AoView* out)
    {
        const auto dot = [&](int p, int q)
        {
            return m[0][p] * m[0][q] + m[1][p] * m[1][q] + m[2][p] * m[2][q];
        };
        const float ww = dot(3, 3);
        if (!out || !std::isfinite(ww) || ww < 1.0e-12f)
            return false;
        const float k = sqrtf(ww);          // clip w per game unit
        AoView v;
        v.a = dot(2, 3) / ww;
        v.b = (m[3][2] - v.a * m[3][3]) / k;
        v.ox = dot(0, 3) / ww;
        v.oy = dot(1, 3) / ww;
        const float sx2 = dot(0, 0) - v.ox * v.ox * ww;
        const float sy2 = dot(1, 1) - v.oy * v.oy * ww;
        if (!(sx2 > 1.0e-12f) || !(sy2 > 1.0e-12f) || !std::isfinite(v.b) ||
            fabsf(v.b) < 1.0e-6f)
            return false;
        v.tx = k / sqrtf(sx2);
        v.ty = k / sqrtf(sy2);
        if (!std::isfinite(v.tx) || !std::isfinite(v.ty))
            return false;
        *out = v;
        return true;
    }
}
