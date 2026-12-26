// Tests for src/vr/menu_panel (included by mathtest.cpp).
#include "../vr/menu_panel.h"

// The game's menu as a panel: its clip matrix must agree with projecting the
// same points by hand, and a ray must find the point it was aimed at.
static void test_game_menu_panel()
{
    const float head[3] = { 0.3f, 1.6f, -0.2f };
    MenuPanelPose pose{};
    CHECK(menu_panel_place(head, 0.4f, -1.0f, 2.0f, 10.0f, 5.0f, &pose));
    const float half_w = 1.1f, half_h = 0.8f;
    // An eye off to the side, turned 20 degrees about the vertical.
    const float c = cosf(0.349f), s = sinf(0.349f);
    const MenuEyePose eye = { { 0.33f, 1.58f, -0.15f },
                              { c, 0, s, 0, 1, 0, -s, 0, c } };
    const float l = -1.2f, r = 0.9f, t = -1.1f, b = 1.0f;
    const Mat4 m = menu_panel_clip(pose, half_w, half_h, eye, l, r, t, b,
                                   0.05f, 1000.0f);
    const float spots[5][3] = { { 0, 0, 1 }, { -1, 1, 1 }, { 1, 1, 1 },
                                { 0.4f, -0.7f, 1 }, { 1.0f, -2.0f, 2.0f } };
    for (const auto& p : spots)
    {
        float clip[4];
        for (int k = 0; k < 4; ++k)
            clip[k] = p[0] * m.m[0][k] + p[1] * m.m[1][k] + p[2] * m.m[3][k];
        const float x = p[0] / p[2], y = p[1] / p[2];
        float point[3], local[3]{};
        for (int k = 0; k < 3; ++k)
            point[k] = pose.centre[k] + pose.right[k] * x * half_w +
                       pose.up[k] * y * half_h;
        for (int a = 0; a < 3; ++a)
            for (int k = 0; k < 3; ++k)
                local[a] += eye.rot[k * 3 + a] * (point[k] - eye.pos[k]);
        const float depth = -local[2];
        const float u = (local[0] / depth - l) / (r - l);
        const float v = (b - local[1] / depth) / (b - t);
        CHECK(clip[3] > 0.0f && fabsf(clip[3] / p[2] - depth) < 1e-4f);
        CHECK(fabsf(clip[0] / clip[3] - (2.0f * u - 1.0f)) < 1e-4f);
        CHECK(fabsf(clip[1] / clip[3] - (1.0f - 2.0f * v)) < 1e-4f);
        CHECK(clip[2] >= 0.0f && clip[2] <= clip[3]);

        const float from[3] = { 0.5f, 1.2f, -0.4f };
        float d[3], length = 0.0f;
        for (int k = 0; k < 3; ++k)
            length += (point[k] - from[k]) * (point[k] - from[k]);
        length = sqrtf(length);
        for (int k = 0; k < 3; ++k)
            d[k] = (point[k] - from[k]) / length;
        float pu = 0, pv = 0, hit[3]{};
        CHECK(menu_panel_ray(pose, half_w, half_h, from, d, &pu, &pv, hit));
        CHECK(fabsf(pu - (0.5f + 0.5f * x)) < 1e-4f);
        CHECK(fabsf(pv - (0.5f - 0.5f * y)) < 1e-4f);
        for (float& k : d)
            k = -k;
        CHECK(!menu_panel_ray(pose, half_w, half_h, from, d, &pu, &pv, hit));
    }
}

// The main menu's platform: its open side ahead, level, floor at `floor`.
static void test_menu_theme()
{
    using namespace trlvr;
    // Which box becomes what: full screen fades and small marks stay.
    CHECK(menu_box_style(0.0f, 0.0f, 1.0f, 1.0f, 0x40000000u, false) == MenuBoxLeave);
    CHECK(menu_box_style(0.1f, 0.1f, 0.12f, 0.2f, 0x40000000u, false) == MenuBoxLeave);
    CHECK(menu_box_style(0.075f, 0.385f, 0.385f, 0.735f, 0x40000000u, false) == MenuBoxPanel);
    CHECK(menu_box_style(0.084f, 0.391f, 0.374f, 0.447f, 0x20808080u, true) == MenuBoxSelected);
    CHECK(menu_box_style(0.084f, 0.391f, 0.374f, 0.447f, 0x20808080u, false) == MenuBoxSelected);
    CHECK(menu_box_style(0.1f, 0.40f, 0.9f, 0.403f, 0x80808080u, false) == MenuBoxLine);
    static MenuThemeVertex v[kMenuBoxVertices];
    const MenuBoxStyle styles[] = { MenuBoxPanel, MenuBoxSelected, MenuBoxLine, MenuBoxBackdrop };
    for (MenuBoxStyle style : styles)
    {
        const int n = menu_box_mesh(style, 0.1f, 0.4f, 0.4f, 0.7f, 1.5f, 1.0f, 0.75f, v, kMenuBoxVertices);
        CHECK(n > 0 && n % 4 == 0);
        float fill = 0.0f;
        for (int i = 0; i < n; i += 4)
        {
            // Every quad the same way round as the game's own (or empty).
            const float ax = v[i + 1].x - v[i].x, ay = v[i + 1].y - v[i].y;
            const float bx = v[i + 2].x - v[i].x, by = v[i + 2].y - v[i].y;
            const float cx = v[i + 2].x - v[i + 3].x, cy = v[i + 2].y - v[i + 3].y;
            const float dx = v[i + 1].x - v[i + 3].x, dy = v[i + 1].y - v[i + 3].y;
            const float one = ax * by - ay * bx, two = cx * dy - cy * dx;
            CHECK(one > -1.0e-7f && two > -1.0e-7f);
            // Covered area of what is not a fading edge.
            bool solid = true;
            for (int k = 0; k < 4; ++k)
            {
                CHECK(v[i + k].x > 0.1f - 0.011f && v[i + k].x < 0.4f + 0.011f);
                CHECK(v[i + k].y > 0.4f - 0.015f && v[i + k].y < 0.7f + 0.015f);
                CHECK((v[i + k].color >> 24) <= 128u);
                solid = solid && (v[i + k].color >> 24) > 0u;
            }
            if (solid)
                fill += 0.5f * (one + two);
        }
        // The box itself is covered exactly once (less its cut corners).
        CHECK(fill > 0.0895f && fill <= 0.09001f);
        // Half faded: half as opaque; gone: nothing.
        const unsigned whole = v[n - 1].color >> 24;
        CHECK(menu_box_mesh(style, 0.1f, 0.4f, 0.4f, 0.7f, 1.5f, 0.5f, 0.75f, v, kMenuBoxVertices) == n);
        const unsigned half = v[n - 1].color >> 24;
        CHECK(half * 2 + 2 >= whole && half * 2 <= whole + 2);
        CHECK(menu_box_mesh(style, 0.1f, 0.4f, 0.4f, 0.7f, 1.5f, 0.0f, 0.75f, v, kMenuBoxVertices) == 0);
        CHECK(n == 4 || menu_box_mesh(style, 0.1f, 0.4f, 0.4f, 0.7f, 1.5f, 1.0f, 0.75f, v, n - 4) == 0);
    }
    // The main menu's own measures: the first row's highlight ends up the
    // same distance from the frame at the top, left and right.
    {
        float p[4] = { 0.075f, 0.385f, 0.385f, 0.735f }, h[4] = { 0.084f, 0.391f, 0.374f, 0.447f };
        menu_box_fit(MenuBoxPanel, &p[0], &p[1], &p[2], &p[3]);
        menu_box_fit(MenuBoxSelected, &h[0], &h[1], &h[2], &h[3]);
        const float aspect = 4.0f / 3.0f;
        const float left = (h[0] - p[0]) * aspect, right = (p[2] - h[2]) * aspect, top = h[1] - p[1];
        CHECK(std::fabs(left - top) < 0.002f && std::fabs(right - top) < 0.002f);
    }
    // White to warm white, cyan to gold, opacity kept; yellow and red stay.
    const unsigned white = menu_text_color(0x50808080u);
    CHECK((white >> 24) == 0x50u && (white & 255) == 0x80u && ((white >> 16) & 255) < 0x78u);
    const unsigned title = menu_text_color(0x80806020u);
    CHECK((title >> 24) == 0x80u && (title & 255) == 0x80u && ((title >> 16) & 255) < 0x48u);
    CHECK(menu_text_color(0x80008080u) == 0x80008080u && menu_text_color(0x80000080u) == 0x80000080u);
    CHECK(menu_text_yellow(0x80008080u) && !menu_text_yellow(0x80808080u) && !menu_text_yellow(0x80000080u));
}

static void test_menu_platform()
{
    const float floor[3] = { 0.3f, -1.6f, -0.2f };
    Mat4 m{};
    CHECK(menu_platform_place(floor, 0.0f, -2.0f, 135.0f, 6.0f, &m));
    const auto at = [&](float x, float y, float z, float out[4],
                        const Mat4& t)
    {
        for (int k = 0; k < 4; ++k)
            out[k] = x * t.m[0][k] + y * t.m[1][k] + z * t.m[2][k] + t.m[3][k];
    };
    float p[4];
    at(0, 0, 0, p, m);
    CHECK(near(p[0], 0.3f) && near(p[1], -1.6f) && near(p[2], -0.2f));
    const float h = 0.70710678f;
    at(0.5f * h, 0, -0.5f * h, p, m);           // bearing 135: 3 m ahead
    CHECK(near(p[0], 0.3f) && near(p[1], -1.6f) && near(p[2], -3.2f));
    at(-0.5f * h, 0, -0.5f * h, p, m);          // bearing 225: to the right
    CHECK(near(p[0], 3.3f) && near(p[2], -0.2f));
    at(0, -0.1f, 0, p, m);                      // Y down: up in the room
    CHECK(near(p[1], -1.0f));
    CHECK(!menu_platform_place(floor, 0.0f, 0.0f, 0.0f, 6.0f, &m));
    CHECK(menu_platform_for_scene("bolivia13") == MenuPlatformRuins);
    CHECK(menu_platform_for_scene("flashback45") == MenuPlatformRuins);
    CHECK(menu_platform_for_scene("tokyo100") == MenuPlatformRooftop);
    CHECK(menu_platform_for_scene("grave90") == MenuPlatformRooftop);
    CHECK(menu_platform_for_scene("amahlin97") == MenuPlatformJungle);
    CHECK(menu_platform_for_scene("russia21") == MenuPlatformSnow);
    CHECK(menu_platform_for_scene("himalayas8") == MenuPlatformSnow);
    CHECK(menu_platform_for_scene("boliviaredux2") == MenuPlatformTemple);
    CHECK(menu_platform_for_scene("") == MenuPlatformRuins);
    CHECK(menu_platform_for_scene(nullptr) == MenuPlatformRuins);
    // The same eye mapping as the menu panel's.
    const float head[3] = { 0.0f, 0.0f, 0.0f };
    MenuPanelPose pose{};
    CHECK(menu_panel_place(head, 0.2f, -1.0f, 2.0f, 5.0f, 0.0f, &pose));
    const float c = cosf(0.3f), s = sinf(0.3f);
    const MenuEyePose eye = { { 0.03f, 0.02f, 0.1f },
                              { c, 0, s, 0, 1, 0, -s, 0, c } };
    const Mat4 a = menu_panel_clip(pose, 1.0f, 0.8f, eye, -1.2f, 0.9f, -1.1f,
                                   1.0f, 0.05f, 100.0f);
    const Mat4 b = menu_eye_clip(eye, -1.2f, 0.9f, -1.1f, 1.0f, 0.05f, 100.0f);
    float q[4], r[4];
    at(0.5f, -0.3f, 0, q, a);
    at(pose.centre[0] + 0.5f * pose.right[0] - 0.24f * pose.up[0],
       pose.centre[1] + 0.5f * pose.right[1] - 0.24f * pose.up[1],
       pose.centre[2] + 0.5f * pose.right[2] - 0.24f * pose.up[2], r, b);
    for (int k = 0; k < 4; ++k)
        CHECK(near(q[k], r[k]));
}

// Rows as wide as the highlight bar, never overlapping another entry's.
static void test_menu_rows()
{
    int id[3];
    MenuRow rows[4] = { { 0.20f, 0.40f, 0.35f, 0.43f, &id[0] },
                        { 0.20f, 0.46f, 0.30f, 0.49f, &id[1] },
                        { 0.40f, 0.46f, 0.45f, 0.49f, &id[1] },
                        { 0.20f, 0.60f, 0.27f, 0.63f, &id[2] } };
    menu_rows_widen(rows, 4, 0.18f, 0.80f, 0.08f);
    for (int k = 0; k < 4; ++k)
        CHECK(k == 2 || (near(rows[k].x0, 0.18f) && near(rows[k].x1, 0.80f)));
    CHECK(near(rows[0].y0, 0.375f) && near(rows[0].y1, 0.445f));
    CHECK(near(rows[1].y0, 0.445f) && near(rows[1].y1, 0.515f));
    CHECK(near(rows[3].y0, 0.575f) && near(rows[3].y1, 0.655f));
    // A click anywhere lands on one area at most, also when the same areas
    // are widened again.
    for (int pass = 0; pass < 3; ++pass)
    {
        for (float y = 0.30f; y < 0.70f; y += 0.0037f)
            for (float x = 0.0f; x < 1.0f; x += 0.01f)
            {
                int hits = 0;
                for (const MenuRow& r : rows)
                    hits += x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1;
                CHECK(hits <= 1);
            }
        CHECK(near(rows[1].x0, 0.18f) && near(rows[1].x1, 0.80f));
        menu_rows_widen(rows, 4, 0.18f, 0.80f, 0.08f);
    }
    // No bar measured: untouched.
    MenuRow alone = { 0.2f, 0.4f, 0.3f, 0.43f, &id[0] };
    menu_rows_widen(&alone, 1, 0.0f, 0.0f, 0.08f);
    CHECK(near(alone.x1, 0.3f) && near(alone.y0, 0.4f));
}

static void test_menu_panel()
{
    using namespace trlvr;
    // Straight ahead (-z), no turn: 1 m out, width +x, height +y.
    const float head[3] = { 0.5f, 1.6f, -0.2f };
    MenuPanelPose p{};
    CHECK(menu_panel_place(head, 0.0f, -2.0f, 1.0f, 0.0f, 0.0f, &p));
    CHECK(near(p.centre[0], 0.5f) && near(p.centre[1], 1.6f) && near(p.centre[2], -1.2f));
    CHECK(near(p.right[0], 1.0f) && near(p.right[1], 0.0f) && near(p.right[2], 0.0f));
    CHECK(near(p.up[0], 0.0f) && near(p.up[1], 1.0f) && near(p.up[2], 0.0f));
    // 90 degrees left: out along -x, width now toward -z (still the
    // viewer's right as they face it).
    CHECK(menu_panel_place(head, 0.0f, -1.0f, 2.0f, 90.0f, 0.0f, &p));
    CHECK(near(p.centre[0], -1.5f) && near(p.centre[1], 1.6f) && near(p.centre[2], -0.2f));
    CHECK(near(p.right[0], 0.0f) && near(p.right[2], -1.0f));
    // Facing +x, whose right is +z: 90 degrees right (-90 left) goes there.
    CHECK(menu_panel_place(head, 1.0f, 0.0f, 1.0f, -90.0f, 0.0f, &p));
    CHECK(near(p.centre[0], 0.5f) && near(p.centre[2], 0.8f));
    // Pitched up 30: up 0.5 m at 1 m, top edge leaning back toward the head,
    // axes orthonormal and the panel square to the line of sight.
    CHECK(menu_panel_place(head, 0.0f, -1.0f, 1.0f, 0.0f, 30.0f, &p));
    CHECK(near(p.centre[1], 2.1f) && near(p.centre[2], -0.2f - 0.8660254f));
    CHECK(p.up[2] > 0.0f && near(p.up[1], 0.8660254f));
    {
        const float d[3] = { p.centre[0] - head[0], p.centre[1] - head[1], p.centre[2] - head[2] };
        const float du = d[0] * p.up[0] + d[1] * p.up[1] + d[2] * p.up[2];
        const float dr = d[0] * p.right[0] + d[1] * p.right[1] + d[2] * p.right[2];
        const float ur = p.up[0] * p.right[0] + p.up[1] * p.right[1] + p.up[2] * p.right[2];
        CHECK(near(du, 0.0f) && near(dr, 0.0f) && near(ur, 0.0f));
    }
    CHECK(!menu_panel_place(head, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, &p));
    // Corners: strip order TL, TR, BL, BR.
    CHECK(menu_panel_place(head, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f, &p));
    float c[4][3];
    menu_panel_corners(p, 0.25f, c);
    CHECK(near(c[0][0], 0.25f) && near(c[0][1], 1.85f));
    CHECK(near(c[1][0], 0.75f) && near(c[1][1], 1.85f));
    CHECK(near(c[2][0], 0.25f) && near(c[2][1], 1.35f));
    CHECK(near(c[3][0], 0.75f) && near(c[3][1], 1.35f) && near(c[3][2], -1.2f));
    // 90 degrees wide at 1 m is 1 m each way.
    CHECK(near(menu_panel_half_size(1.0f, 90.0f), 1.0f));
    CHECK(near(menu_panel_half_size(2.0f, 38.0f), 2.0f * std::tan(19.0f * 0.01745329f)));

    // Hold-to-open: a tap is a pause, a hold opens and never reaches the game.
    MenuHold h;
    bool game = true;
    CHECK(menu_hold_update(h, false, 1000, 0.6f, false, &game) == MenuHoldNone && !game);
    CHECK(menu_hold_update(h, true, 1000, 0.6f, false, &game) == MenuHoldNone && !game);
    CHECK(menu_hold_update(h, true, 1300, 0.6f, false, &game) == MenuHoldNone && !game);
    CHECK(menu_hold_update(h, false, 1400, 0.6f, false, &game) == MenuHoldTap && !game);
    CHECK(menu_hold_update(h, false, 1500, 0.6f, false, &game) == MenuHoldNone);
    CHECK(menu_hold_update(h, true, 2000, 0.6f, false, &game) == MenuHoldNone);
    CHECK(menu_hold_update(h, true, 2599, 0.6f, false, &game) == MenuHoldNone);
    CHECK(menu_hold_update(h, true, 2600, 0.6f, false, &game) == MenuHoldOpen && !game);
    // Now open: still down, then released, then pressed to close -- the
    // overlay's, never the game's, and no tap when it closes with it down.
    CHECK(menu_hold_update(h, true, 2700, 0.6f, true, &game) == MenuHoldNone && !game);
    CHECK(menu_hold_update(h, false, 2800, 0.6f, true, &game) == MenuHoldNone);
    CHECK(menu_hold_update(h, true, 3000, 0.6f, true, &game) == MenuHoldNone);
    CHECK(menu_hold_update(h, true, 3100, 0.6f, false, &game) == MenuHoldNone && !game);
    CHECK(menu_hold_update(h, true, 4000, 0.6f, false, &game) == MenuHoldNone && !game);
    CHECK(menu_hold_update(h, false, 4100, 0.6f, false, &game) == MenuHoldNone && !game);
    // Off: straight through, held as held.
    CHECK(menu_hold_update(h, true, 5000, 0.0f, false, &game) == MenuHoldNone && game);
    CHECK(menu_hold_update(h, true, 9000, 0.0f, false, &game) == MenuHoldNone && game);
    CHECK(menu_hold_update(h, false, 9100, 0.0f, false, &game) == MenuHoldNone && !game);
}

// The photo's halves: a direction lands where a wide camera would put it.
static void test_photo_remap()
{
    const float eyes[2][4] = { { -1.2f, 0.9f, -1.1f, 1.0f }, { -0.9f, 1.2f, -1.1f, 1.0f } };
    const float w = 1.428f, h = w * 9.0f / 16.0f, roll = 0.2f;
    for (int eye = 0; eye < 2; ++eye)
    {
        PhotoRemap p{};
        const float* t = eyes[eye];
        CHECK(photo_remap(t, eye, w, h, sinf(roll), cosf(roll), &p));
        const float spots[4][2] = { { 0, 0 }, { 0.7f, -0.4f }, { -0.6f, 0.5f }, { 1.3f, 0.1f } };
        for (const auto& s : spots)
        {
            // The direction in the tilted head, then in that eye's picture.
            const float x = s[0] * cosf(roll) + s[1] * sinf(roll);
            const float y = -s[0] * sinf(roll) + s[1] * cosf(roll);
            const float nx = (2 * x - t[0] - t[1]) / (t[1] - t[0]);
            const float ny = (2 * y - t[2] - t[3]) / (t[3] - t[2]);
            const float px = p.x[0] * nx + p.x[1] * ny + p.x[2];
            const float py = p.y[0] * nx + p.y[1] * ny + p.y[2];
            // Across the whole photo: its left half is the left eye's.
            const float across = 0.5f * (px + (eye ? 1.0f : -1.0f));
            CHECK(fabsf(across - s[0] / w) < 1e-4f && fabsf(py - s[1] / h) < 1e-4f);
        }
    }
    unsigned a = 0, b = 0;
    photo_size(4992, &a, &b);
    CHECK(a == 3840 && b == 2160);
    photo_size(3000, &a, &b);
    CHECK(a <= 3000 && a * 9 == b * 16);
}
