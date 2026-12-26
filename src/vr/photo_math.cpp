#include "photo.h"

#include <cmath>

namespace trlvr
{
    bool photo_remap(const float t[4], int eye, float half_w, float half_h,
                     float up_x, float up_y, PhotoRemap* out)
    {
        const float dx = 0.5f * (t[1] - t[0]), mx = 0.5f * (t[1] + t[0]);
        const float dy = 0.5f * (t[3] - t[2]), my = 0.5f * (t[3] + t[2]);
        if (!out || !(dx > 1e-4f) || !(dy > 1e-4f) || !(half_w > 0.05f) ||
            !(half_h > 0.05f))
            return false;
        // Looking nearly straight up or down there is no level: as held.
        float length = std::sqrt(up_x * up_x + up_y * up_y);
        if (!(length > 0.25f))
        {
            up_x = 0.0f;
            up_y = length = 1.0f;
        }
        const float s = up_x / length, c = up_y / length;
        // The left eye takes -half_w..0, the right 0..half_w.
        const float k = 2.0f / half_w;
        out->x[0] = k * c * dx;
        out->x[1] = -k * s * dy;
        out->x[2] = k * (c * mx - s * my) + (eye == 0 ? 1.0f : -1.0f);
        out->y[0] = s * dx / half_h;
        out->y[1] = c * dy / half_h;
        out->y[2] = (s * mx + c * my) / half_h;
        return true;
    }

    void photo_size(unsigned width, unsigned* out_w, unsigned* out_h)
    {
        const unsigned units = width >= 3840 ? 240 : width / 16;
        *out_w = (units ? units : 1) * 16;
        *out_h = (units ? units : 1) * 9;
    }
}
