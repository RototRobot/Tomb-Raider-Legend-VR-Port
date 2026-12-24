#include "menu_panel.h"

#include <cmath>
#include <cstring>

namespace trlvr
{
    bool menu_panel_place(const float head[3], float forward_x, float forward_z,
                          float distance, float yaw_left_degrees,
                          float pitch_up_degrees, MenuPanelPose* out)
    {
        const float length = sqrtf(forward_x * forward_x + forward_z * forward_z);
        if (!out || !head || !(length > 1.0e-4f))
            return false;
        const float fx = forward_x / length, fz = forward_z / length;
        // Turned about +y (up): in these right-handed axes a positive turn
        // takes straight ahead (-z) to the left (-x).
        const float yaw = yaw_left_degrees * 0.01745329f;
        const float pitch = pitch_up_degrees * 0.01745329f;
        const float sy = sinf(yaw), cy = cosf(yaw);
        const float gx = fx * cy + fz * sy;
        const float gz = -fx * sy + fz * cy;
        const float sp = sinf(pitch), cp = cosf(pitch);
        const float d[3] = { gx * cp, sp, gz * cp };
        for (int i = 0; i < 3; ++i)
            out->centre[i] = head[i] + d[i] * distance;
        // Width level, to the right of the turned direction; height the
        // third axis (right x direction), leaning back toward the head when
        // the panel is above it.
        out->right[0] = -gz;
        out->right[1] = 0.0f;
        out->right[2] = gx;
        out->up[0] = -gx * sp;
        out->up[1] = cp;
        out->up[2] = -gz * sp;
        return true;
    }

    void menu_panel_corners(const MenuPanelPose& pose, float half_size,
                            float out[4][3])
    {
        const float sx[4] = { -1.0f, 1.0f, -1.0f, 1.0f };
        const float sy[4] = { 1.0f, 1.0f, -1.0f, -1.0f };
        for (int k = 0; k < 4; ++k)
            for (int i = 0; i < 3; ++i)
                out[k][i] = pose.centre[i] +
                            (sx[k] * pose.right[i] + sy[k] * pose.up[i]) * half_size;
    }

    float menu_panel_half_size(float distance, float width_degrees)
    {
        return distance * tanf(width_degrees * 0.5f * 0.01745329f);
    }

    namespace
    {
        enum { HoldIdle = 0, HoldPending = 1, HoldConsumed = 2 };
    }

    static Mat4 eye_projection(float tan_left, float tan_right, float tan_top,
                               float tan_bottom, float near_z, float far_z)
    {
        const float dx = tan_right - tan_left;
        const float dy = tan_bottom - tan_top;
        const float q = far_z / (far_z - near_z);
        // Eye space is x right, y up, z back, so depth is -z.
        Mat4 project{};
        project.m[0][0] = 2.0f / dx;
        project.m[1][1] = 2.0f / dy;
        project.m[2][0] = (tan_left + tan_right) / dx;
        project.m[2][1] = (tan_top + tan_bottom) / dy;
        project.m[2][2] = -q;
        project.m[2][3] = -1.0f;
        project.m[3][2] = -q * near_z;
        return project;
    }

    Mat4 menu_panel_clip(const MenuPanelPose& pose, float half_w, float half_h,
                         const MenuEyePose& eye, float tan_left,
                         float tan_right, float tan_top, float tan_bottom,
                         float near_z, float far_z)
    {
        // Rows: what one unit of clip x, y, z and w adds, in eye space.
        Mat4 to_eye{};
        for (int axis = 0; axis < 3; ++axis)
            for (int k = 0; k < 3; ++k)
            {
                const float r = eye.rot[k * 3 + axis];
                to_eye.m[0][axis] += pose.right[k] * half_w * r;
                to_eye.m[1][axis] += pose.up[k] * half_h * r;
                to_eye.m[3][axis] += (pose.centre[k] - eye.pos[k]) * r;
            }
        to_eye.m[3][3] = 1.0f;
        return to_eye * eye_projection(tan_left, tan_right, tan_top,
                                       tan_bottom, near_z, far_z);
    }

    Mat4 menu_eye_clip(const MenuEyePose& eye, float tan_left,
                       float tan_right, float tan_top, float tan_bottom,
                       float near_z, float far_z)
    {
        Mat4 to_eye{};
        for (int axis = 0; axis < 3; ++axis)
            for (int k = 0; k < 3; ++k)
            {
                const float r = eye.rot[k * 3 + axis];
                to_eye.m[k][axis] = r;
                to_eye.m[3][axis] -= eye.pos[k] * r;
            }
        to_eye.m[3][3] = 1.0f;
        return to_eye * eye_projection(tan_left, tan_right, tan_top,
                                       tan_bottom, near_z, far_z);
    }

    MenuPlatformKind menu_platform_for_scene(const char* scene)
    {
        static const struct { const char* name; MenuPlatformKind kind; }
            kScenes[] = {
            { "boliviaredux", MenuPlatformTemple },
            { "bolivia", MenuPlatformRuins },
            { "flashback", MenuPlatformRuins },
            { "tokyo", MenuPlatformRooftop },
            { "grave", MenuPlatformRooftop },
            { "amahlin", MenuPlatformJungle },
            { "russia", MenuPlatformSnow },
            { "himal", MenuPlatformSnow } };
        if (scene)
            for (const auto& s : kScenes)
                if (_strnicmp(scene, s.name, strlen(s.name)) == 0)
                    return s.kind;
        return MenuPlatformRuins;
    }

    bool menu_platform_place(const float floor[3], float forward_x,
                             float forward_z, float face_degrees, float size,
                             Mat4* out)
    {
        const float length = sqrtf(forward_x * forward_x +
                                   forward_z * forward_z);
        if (!out || !(length > 1.0e-4f) || !(size > 0.0f))
            return false;
        const float f[3] = { forward_x / length, 0.0f, forward_z / length };
        const float r[3] = { -f[2], 0.0f, f[0] };
        const float a = face_degrees * 0.01745329252f;
        const float s = sinf(a), c = cosf(a);
        *out = Mat4::identity();
        for (int k = 0; k < 3; ++k)
        {
            out->m[0][k] = size * (s * f[k] + c * r[k]);
            out->m[1][k] = k == 1 ? -size : 0.0f;
            out->m[2][k] = size * (c * f[k] - s * r[k]);
            out->m[3][k] = floor[k];
        }
        return true;
    }

    bool menu_panel_ray(const MenuPanelPose& pose, float half_w, float half_h,
                        const float from[3], const float direction[3],
                        float* u, float* v, float hit[3])
    {
        const float* r = pose.right;
        const float* p = pose.up;
        const float n[3] = { r[1] * p[2] - r[2] * p[1],
                             r[2] * p[0] - r[0] * p[2],
                             r[0] * p[1] - r[1] * p[0] };
        float along = 0.0f, away = 0.0f;
        for (int k = 0; k < 3; ++k)
        {
            along += direction[k] * n[k];
            away += (pose.centre[k] - from[k]) * n[k];
        }
        if (fabsf(along) < 1.0e-4f || half_w <= 0.0f || half_h <= 0.0f)
            return false;
        const float t = away / along;
        if (!(t > 0.0f))
            return false;
        float x = 0.0f, y = 0.0f;
        for (int k = 0; k < 3; ++k)
        {
            hit[k] = from[k] + direction[k] * t;
            x += (hit[k] - pose.centre[k]) * r[k];
            y += (hit[k] - pose.centre[k]) * p[k];
        }
        *u = 0.5f + 0.5f * x / half_w;
        *v = 0.5f - 0.5f * y / half_h;
        return true;
    }

    void menu_rows_widen(MenuRow* rows, int count, float bar_x0, float bar_x1,
                         float bar_height)
    {
        const int kMax = 64;
        if (!rows || count <= 0 || count > kMax || !(bar_x1 > bar_x0))
            return;
        float y0[kMax], y1[kMax];
        for (int i = 0; i < count; ++i)
        {
            const float c = 0.5f * (rows[i].y0 + rows[i].y1);
            float top = c - 0.5f * bar_height, bottom = c + 0.5f * bar_height;
            if (rows[i].y0 < top) top = rows[i].y0;
            if (rows[i].y1 > bottom) bottom = rows[i].y1;
            for (int k = 0; k < count; ++k)
            {
                if (rows[k].item == rows[i].item)
                    continue;
                const float o = 0.5f * (rows[k].y0 + rows[k].y1);
                const float middle = 0.5f * (c + o);
                if (o < c && top < middle) top = middle;
                if (o > c && bottom > middle) bottom = middle;
            }
            y0[i] = top;
            y1[i] = bottom;
        }
        for (int i = 0; i < count; ++i)
        {
            rows[i].y0 = y0[i];
            rows[i].y1 = y1[i];
            if (bar_x0 < rows[i].x0) rows[i].x0 = bar_x0;
            if (bar_x1 > rows[i].x1) rows[i].x1 = bar_x1;
        }
        // The game acts on every area under the pointer, and an entry can
        // have two (its label and its value). With both this wide, one click
        // opened Options twice; closing one of them freed the state the
        // other still drew with (crash at 0x004E8BF3, 2026-12-24). So the
        // first area takes the whole row and the others none.
        for (int i = 0; i < count; ++i)
            for (int k = 0; k < i; ++k)
                if (rows[k].item == rows[i].item)
                {
                    if (rows[i].y0 < rows[k].y0) rows[k].y0 = rows[i].y0;
                    if (rows[i].y1 > rows[k].y1) rows[k].y1 = rows[i].y1;
                    rows[i].x0 = rows[i].x1 = -10.0f;
                    break;
                }
    }

    MenuHoldEvent menu_hold_update(MenuHold& hold, bool down,
                                   unsigned long long now_ms,
                                   float hold_seconds, bool overlay_busy,
                                   bool* to_game)
    {
        bool pass = false;
        MenuHoldEvent event = MenuHoldNone;
        if (overlay_busy)
        {
            // The overlay's button now; a press still down when it closes
            // is not a new one for the game.
            hold.state = down ? HoldConsumed : HoldIdle;
        }
        else if (!(hold_seconds > 0.0f))
        {
            // Off: the button goes straight to the game, except the rest of
            // a press that opened the overlay.
            if (hold.state == HoldConsumed && down)
                pass = false;
            else
            {
                hold.state = HoldIdle;
                pass = down;
            }
        }
        else
        {
            switch (hold.state)
            {
            case HoldIdle:
                if (down)
                {
                    hold.state = HoldPending;
                    hold.down_ms = now_ms;
                }
                break;
            case HoldPending:
                if (!down)
                {
                    hold.state = HoldIdle;
                    event = MenuHoldTap;
                }
                else if (now_ms - hold.down_ms >=
                         (unsigned long long)(hold_seconds * 1000.0f + 0.5f))
                {
                    hold.state = HoldConsumed;
                    event = MenuHoldOpen;
                }
                break;
            default:
                if (!down)
                    hold.state = HoldIdle;
                break;
            }
        }
        if (to_game)
            *to_game = pass;
        return event;
    }
}
