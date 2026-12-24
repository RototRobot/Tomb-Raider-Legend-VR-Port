#include "gyro_aim.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

namespace trlvr
{
    namespace
    {
        const float kRadians = 0.0174532925f;

        short read16(const unsigned char* p)
        {
            return (short)(unsigned short)(p[0] | (p[1] << 8));
        }

        short axis(unsigned char v, bool flip)
        {
            const int centred = flip ? 127 - (int)v : (int)v - 128;
            return (short)(centred * 257 + 128);
        }

        float dot(const float a[3], const float b[3])
        {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }
    }

    bool pad_report_parse(const unsigned char* d, unsigned size,
                          bool dualsense, PadReport* out)
    {
        if (!d || !out || size < 10)
            return false;
        PadReport r{};
        const unsigned char* p = nullptr;   // the left stick's byte
        bool full = false;
        if (d[0] == 0x01)
        {
            // USB sends 64 bytes. Over Bluetooth the same id is the short
            // report without motion, in a much longer buffer.
            p = d + 1;
            full = size == 64;
        }
        else if (!dualsense && d[0] == 0x11 && size >= 45)
        {
            p = d + 3;
            full = true;
        }
        else if (dualsense && d[0] == 0x31 && size >= 45)
        {
            p = d + 2;
            full = true;
        }
        if (!p)
            return false;
        // The short Bluetooth report has the DualShock 4's layout on both.
        const bool ds5 = dualsense && full;
        const unsigned char* b = p + (ds5 ? 7 : 4);
        r.lx = axis(p[0], false);
        r.ly = axis(p[1], true);
        r.rx = axis(p[2], false);
        r.ry = axis(p[3], true);
        r.lt = p[ds5 ? 4 : 7];
        r.rt = p[ds5 ? 5 : 8];
        static const unsigned short hats[9] = {
            0x1, 0x1 | 0x8, 0x8, 0x8 | 0x2, 0x2, 0x2 | 0x4, 0x4, 0x4 | 0x1,
            0 };
        const unsigned hat = b[0] & 0x0F;
        r.buttons = hats[hat < 8 ? hat : 8];
        if (b[0] & 0x10) r.buttons |= 0x4000;   // square: X
        if (b[0] & 0x20) r.buttons |= 0x1000;   // cross: A
        if (b[0] & 0x40) r.buttons |= 0x2000;   // circle: B
        if (b[0] & 0x80) r.buttons |= 0x8000;   // triangle: Y
        if (b[1] & 0x01) r.buttons |= 0x0100;   // L1
        if (b[1] & 0x02) r.buttons |= 0x0200;   // R1
        if (b[1] & 0x10) r.buttons |= 0x0020;   // share: Back
        if (b[1] & 0x20) r.buttons |= 0x0010;   // options: Start
        if (b[1] & 0x40) r.buttons |= 0x0040;   // L3
        if (b[1] & 0x80) r.buttons |= 0x0080;   // R3
        r.touch_click = (b[2] & 0x02) != 0;
        if (full)
        {
            const unsigned char* m = p + (ds5 ? 15 : 12);
            for (int i = 0; i < 3; ++i)
            {
                r.gyro[i] = read16(m + 2 * i);
                r.accel[i] = read16(m + 6 + 2 * i);
            }
            const unsigned char* t = p + (ds5 ? 27 : 9);
            r.clock = ds5 ? (uint32_t)t[0] | (uint32_t)t[1] << 8 |
                            (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24
                          : (uint32_t)(t[0] | t[1] << 8);
            r.motion = true;
        }
        *out = r;
        return true;
    }

    float pad_clock_seconds(uint32_t from, uint32_t to, bool dualsense)
    {
        // DualSense: thirds of a microsecond. DualShock 4: 16 bits of
        // 16/3 microseconds.
        const double s = dualsense
            ? (uint32_t)(to - from) / 3.0e6
            : (uint16_t)(to - from) * (16.0 / 3.0e6);
        return s > 0.05 ? 0.05f : (float)s;
    }

    bool pad_calibration_parse(const unsigned char* d, unsigned size,
                               bool dualsense, bool bluetooth,
                               PadCalibration* out)
    {
        if (!d || !out || size < 35)
            return false;
        float bias[3], plus[3], minus[3];
        // The DualShock 4 lists all plus values first over Bluetooth.
        const bool grouped = bluetooth && !dualsense;
        for (int i = 0; i < 3; ++i)
        {
            bias[i] = read16(d + 1 + 2 * i);
            plus[i] = read16(d + 7 + (grouped ? 2 * i : 4 * i));
            minus[i] = read16(d + (grouped ? 13 + 2 * i : 9 + 4 * i));
        }
        const float speed = (float)read16(d + 19) + (float)read16(d + 21);
        PadCalibration c;
        for (int i = 0; i < 3; ++i)
        {
            const float range = fabsf(plus[i] - bias[i]) +
                                fabsf(minus[i] - bias[i]);
            if (range < 1.0f)
                return false;
            c.scale[i] = speed / range;
            c.bias[i] = bias[i];
            // Within a factor of two of the sensor's nominal 16.4 counts.
            if (!(c.scale[i] > 0.03f && c.scale[i] < 0.12f) ||
                fabsf(bias[i]) > 1000.0f)
                return false;
        }
        *out = c;
        return true;
    }

    void GyroFusion::update(const float raw[3], const float accel[3],
                            float dt, float* yaw, float* pitch)
    {
        *yaw = *pitch = 0.0f;
        if (!(dt > 0.0f))
            return;
        // Lying still for a second: what the gyro reads then is its drift.
        // A held pad never keeps this quiet.
        for (int i = 0; i < 6; ++i)
        {
            const float v = i < 3 ? raw[i] : accel[i - 3];
            if (!window_count || v < window_min[i])
                window_min[i] = v;
            if (!window_count || v > window_max[i])
                window_max[i] = v;
            if (i < 3)
                window_sum[i] = (window_count ? window_sum[i] : 0.0f) + v;
        }
        ++window_count;
        window_time += dt;
        bool quiet = true;
        for (int i = 0; i < 6; ++i)
            quiet = quiet && window_max[i] - window_min[i] <
                                 (i < 3 ? 1.0f : 0.03f);
        if (!quiet)
        {
            window_count = 0;
            window_time = 0.0f;
        }
        else if (window_time >= 1.0f)
        {
            float mean[3];
            bool small = true;
            for (int i = 0; i < 3; ++i)
            {
                mean[i] = window_sum[i] / window_count;
                small = small && fabsf(mean[i]) < 10.0f;
            }
            if (small)
            {
                memcpy(drift, mean, sizeof(drift));
                ++rests;
            }
            window_count = 0;
            window_time = 0.0f;
        }

        const float g[3] = { raw[0] - drift[0], raw[1] - drift[1],
                             raw[2] - drift[2] };
        const float weight = sqrtf(dot(accel, accel));
        if (!up_known)
        {
            if (weight < 0.5f || weight > 1.5f)
                return;
            for (int i = 0; i < 3; ++i)
                up[i] = accel[i] / weight;
            up_known = true;
        }
        // The room's up, seen from the turning pad: d(up)/dt = up x omega.
        const float w[3] = { g[0] * kRadians * dt, g[1] * kRadians * dt,
                             g[2] * kRadians * dt };
        const float turned[3] = { up[0] + up[1] * w[2] - up[2] * w[1],
                                  up[1] + up[2] * w[0] - up[0] * w[2],
                                  up[2] + up[0] * w[1] - up[1] * w[0] };
        // Pulled slowly toward the accelerometer while it reads one g.
        const float pull = weight > 0.8f && weight < 1.2f ? 1.0f * dt : 0.0f;
        for (int i = 0; i < 3; ++i)
            up[i] = turned[i] +
                    (pull > 0.0f ? (accel[i] / weight - turned[i]) * pull
                                 : 0.0f);
        const float length = sqrtf(dot(up, up));
        if (length < 1.0e-3f)
        {
            up_known = false;
            return;
        }
        for (float& v : up)
            v /= length;

        // Turning about the vertical, whether the pad is held flat or
        // upright; leaning it sideways a little does not weaken it.
        const float world = g[1] * up[1] + g[2] * up[2];
        const float most = sqrtf(g[1] * g[1] + g[2] * g[2]);
        float turn = fabsf(world) * 1.41f;
        turn = (turn < most ? turn : most) * (world < 0.0f ? -1.0f : 1.0f);
        float nod = g[0];
        // Steadies the hand's tremble without a dead zone.
        const float speed = sqrtf(turn * turn + nod * nod);
        const float steady = speed < 1.5f ? speed / 1.5f : 1.0f;
        *yaw = turn * steady * kRadians * dt;
        *pitch = nod * steady * kRadians * dt;
    }

    void aim_from_forward(const float f[3], float* yaw, float* pitch)
    {
        *yaw = atan2f(-f[0], -f[2]);
        const float y = f[1] < -1.0f ? -1.0f : f[1] > 1.0f ? 1.0f : f[1];
        *pitch = asinf(y);
    }

    void aim_to_forward(float yaw, float pitch, float f[3])
    {
        f[0] = -sinf(yaw) * cosf(pitch);
        f[1] = sinf(pitch);
        f[2] = -cosf(yaw) * cosf(pitch);
    }

    void aim_limit(const float head[3], float limit, float* yaw, float* pitch)
    {
        const float top = 85.0f * kRadians;
        *pitch = *pitch > top ? top : *pitch < -top ? -top : *pitch;
        float f[3];
        aim_to_forward(*yaw, *pitch, f);
        const float along = dot(f, head);
        if (along >= cosf(limit))
            return;
        float side[3];
        for (int i = 0; i < 3; ++i)
            side[i] = f[i] - along * head[i];
        const float length = sqrtf(dot(side, side));
        if (length < 1.0e-4f)
        {
            aim_from_forward(head, yaw, pitch);
            return;
        }
        for (int i = 0; i < 3; ++i)
            f[i] = head[i] * cosf(limit) + side[i] / length * sinf(limit);
        aim_from_forward(f, yaw, pitch);
    }

    void aim_pose(float yaw, float pitch, const float position[3],
                  float out[12])
    {
        const float cy = cosf(yaw), sy = sinf(yaw);
        const float cp = cosf(pitch), sp = sinf(pitch);
        const float m[12] = {
            cy, sy * sp, sy * cp, position[0],
            0.0f, cp, -sp, position[1],
            -sy, cy * sp, cy * cp, position[2] };
        memcpy(out, m, sizeof(m));
    }
}
