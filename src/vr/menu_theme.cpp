#include "menu_theme.h"

#include <cmath>

namespace trlvr
{
    namespace
    {
        struct Tone
        {
            float r, g, b, a;
        };

        // Heights as a share of the screen's height.
        const float kSoft = 0.0014f;        // the smoothed edge
        const float kPanelRadius = 0.020f;
        const int kCorner = 5;              // steps round a corner
        const int kPoints = 4 * (kCorner + 1);

        float channel(unsigned color, int k)
        {
            return ((color >> (8 * k)) & 255) / 128.0f;
        }

        unsigned pack(const Tone& t)
        {
            const float v[4] = { t.r, t.g, t.b, t.a };
            unsigned out = 0;
            for (int k = 0; k < 4; ++k)
            {
                float c = v[k] * 128.0f + 0.5f;
                c = c < 0.0f ? 0.0f : c > 255.0f ? 255.0f : c;
                if (k == 3 && c > 128.0f)
                    c = 128.0f;
                out |= (unsigned)c << (8 * k);
            }
            return out;
        }

        Tone mix(const Tone& a, const Tone& b, float t)
        {
            t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
            return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                     a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
        }

        // A colour running from the box's top to its bottom.
        struct Shade
        {
            Tone top, bottom;
        };

        struct Box
        {
            float x0, y0, x1, y1, aspect, radius, fade;
            MenuThemeVertex* out;
            int count, capacity;
            bool full;

            void vertex(float x, float y, const Shade& s, float alpha)
            {
                Tone t = mix(s.top, s.bottom, (y - y0) / (y1 - y0));
                t.a *= alpha * fade;
                out[count++] = { x, y, pack(t) };
            }

            bool room()
            {
                if (count + 4 > capacity)
                    full = true;
                return !full;
            }

            // The outline moved inward by `inset` (outward when negative),
            // clockwise from the top left corner.
            void outline(float inset, float p[kPoints][2]) const
            {
                const float r = radius - inset > 0.0f ? radius - inset : 0.0f;
                const float c = inset + r;
                const float cx[4] = { x0 + c / aspect, x1 - c / aspect,
                                      x1 - c / aspect, x0 + c / aspect };
                const float cy[4] = { y0 + c, y0 + c, y1 - c, y1 - c };
                for (int k = 0; k < 4; ++k)
                    for (int i = 0; i <= kCorner; ++i)
                    {
                        const float a = 1.57079633f *
                                        (k + 2.0f + (float)i / kCorner);
                        p[k * (kCorner + 1) + i][0] =
                            cx[k] + r * std::cos(a) / aspect;
                        p[k * (kCorner + 1) + i][1] = cy[k] + r * std::sin(a);
                    }
            }

            void ring(float from, const Shade& a, float alpha_a, float to,
                      const Shade& b, float alpha_b)
            {
                float outer[kPoints][2], inner[kPoints][2];
                outline(from, outer);
                outline(to, inner);
                for (int i = 0; i < kPoints && room(); ++i)
                {
                    const int j = (i + 1) % kPoints;
                    vertex(outer[i][0], outer[i][1], a, alpha_a);
                    vertex(outer[j][0], outer[j][1], a, alpha_a);
                    vertex(inner[i][0], inner[i][1], b, alpha_b);
                    vertex(inner[j][0], inner[j][1], b, alpha_b);
                }
            }

            // Everything inside the outline at `inset`, in level bands.
            void fill(float inset, const Shade& s)
            {
                float p[kPoints][2];
                outline(inset, p);
                const int n = kCorner + 1;
                float left[2 * (kCorner + 1)][2], right[2 * (kCorner + 1)][2];
                // Top to bottom on both sides: the outline goes up on the
                // left and down on the right.
                for (int i = 0; i < n; ++i)
                    for (int k = 0; k < 2; ++k)
                    {
                        left[i][k] = p[n - 1 - i][k];
                        left[n + i][k] = p[4 * n - 1 - i][k];
                        right[i][k] = p[n + i][k];
                        right[n + i][k] = p[2 * n + i][k];
                    }
                for (int i = 0; i + 1 < 2 * n && room(); ++i)
                {
                    vertex(left[i][0], left[i][1], s, 1.0f);
                    vertex(right[i][0], right[i][1], s, 1.0f);
                    vertex(left[i + 1][0], left[i + 1][1], s, 1.0f);
                    vertex(right[i + 1][0], right[i + 1][1], s, 1.0f);
                }
            }
        };

        Shade flat(float r, float g, float b, float a)
        {
            return { { r, g, b, a }, { r, g, b, a } };
        }
    }

    MenuBoxStyle menu_box_style(float x0, float y0, float x1, float y1,
                                unsigned color, bool highlight)
    {
        const float w = x1 - x0, h = y1 - y0;
        if (!(w > 0.0f && h > 0.0f) || (w > 0.97f && h > 0.97f))
            return MenuBoxLeave;
        if (h < 0.008f)
            return w > 0.08f ? MenuBoxLine : MenuBoxLeave;
        if (w < 0.03f || h < 0.02f)
            return MenuBoxLeave;
        if (highlight)
            return MenuBoxSelected;
        const float light = 0.3f * channel(color, 0) +
                            0.59f * channel(color, 1) +
                            0.11f * channel(color, 2);
        return light > 0.35f && h < 0.1f ? MenuBoxSelected : MenuBoxPanel;
    }

    void menu_box_fit(MenuBoxStyle style, float* x0, float* y0, float* x1,
                      float* y1)
    {
        if (style == MenuBoxPanel)
        {
            *x0 -= 0.004f;
            *x1 += 0.004f;
            *y0 -= 0.011f;
            *y1 += 0.011f;
        }
        else if (style == MenuBoxSelected)
        {
            *x0 += 0.002f;
            *x1 -= 0.001f;
            *y0 += 0.003f;
            *y1 -= 0.003f;
        }
    }

    int menu_box_mesh(MenuBoxStyle style, float x0, float y0, float x1,
                      float y1, float aspect, float fade, float opacity,
                      MenuThemeVertex* out, int capacity)
    {
        if (!out || !(x1 > x0) || !(y1 > y0) || !(aspect > 0.1f) ||
            !(fade > 0.0f))
            return 0;
        Box b{ x0, y0, x1, y1, aspect, 0.0f, fade > 1.0f ? 1.0f : fade, out,
               0, capacity, false };
        const float h = y1 - y0, w = (x1 - x0) * aspect;
        const float most = 0.5f * (h < w ? h : w);
        if (style == MenuBoxLine)
        {
            if (!b.room())
                return 0;
            const Tone gold = { 0.86f, 0.70f, 0.42f, 0.9f * b.fade };
            Tone end = gold;
            end.a *= 0.15f;
            out[0] = { x0, y0, pack(gold) };
            out[1] = { x1, y0, pack(end) };
            out[2] = { x0, y1, pack(gold) };
            out[3] = { x1, y1, pack(end) };
            return 4;
        }
        if (style == MenuBoxPanel)
        {
            b.radius = most < kPanelRadius ? most : kPanelRadius;
            opacity = opacity < 0.0f ? 0.0f : opacity > 1.0f ? 1.0f : opacity;
            const float frame = 0.0034f, lip = 0.0058f;
            const Shade shadow = flat(0.0f, 0.0f, 0.0f, 0.40f);
            const Shade bronze = { { 0.50f, 0.41f, 0.29f, 1.0f },
                                   { 0.27f, 0.21f, 0.145f, 1.0f } };
            const Shade dark = { { 0.17f, 0.135f, 0.095f, 1.0f },
                                 { 0.10f, 0.08f, 0.055f, 1.0f } };
            const Shade inside = { { 0.065f, 0.067f, 0.075f, opacity },
                                   { 0.030f, 0.030f, 0.034f, opacity } };
            b.ring(-0.014f, shadow, 0.0f, 0.0f, shadow, 1.0f);
            b.ring(-kSoft, bronze, 0.0f, 0.0f, bronze, 1.0f);
            b.ring(0.0f, bronze, 1.0f, frame, bronze, 1.0f);
            b.ring(frame, dark, 1.0f, lip, dark, 1.0f);
            b.fill(lip, inside);
        }
        else if (style == MenuBoxBackdrop)
        {
            b.radius = most < kPanelRadius ? most : kPanelRadius;
            b.fill(0.0f, flat(1.0f, 1.0f, 1.0f, 1.0f));
        }
        else if (style == MenuBoxSelected)
        {
            b.radius = most < 0.010f ? most : 0.010f;
            const float edge = 0.0026f;
            const Shade glow = flat(1.0f, 0.78f, 0.42f, 0.42f);
            const Shade rim = { { 1.0f, 0.88f, 0.60f, 1.0f },
                                { 0.90f, 0.72f, 0.42f, 1.0f } };
            const Shade inside = { { 0.82f, 0.67f, 0.41f, 0.52f },
                                   { 0.55f, 0.43f, 0.24f, 0.42f } };
            b.ring(-0.011f, glow, 0.0f, 0.0f, glow, 1.0f);
            b.ring(-kSoft, rim, 0.0f, 0.0f, rim, 1.0f);
            b.ring(0.0f, rim, 1.0f, edge, rim, 1.0f);
            b.ring(edge, rim, 1.0f, edge + kSoft, inside, 1.0f);
            b.fill(edge + kSoft, inside);
        }
        return b.full ? 0 : b.count;
    }

    unsigned menu_text_color(unsigned color)
    {
        const float r = channel(color, 0), g = channel(color, 1),
                    b = channel(color, 2);
        const float most = r > g ? (r > b ? r : b) : (g > b ? g : b);
        const float least = r < g ? (r < b ? r : b) : (g < b ? g : b);
        Tone t;
        if (most - least <= 0.12f * most)
            t = { most, 0.965f * most, 0.885f * most, 0.0f };
        else if (b >= 0.9f * g && g > 1.25f * r)
            t = { most, 0.80f * most, 0.48f * most, 0.0f };
        else
            return color;
        return (pack(t) & 0xFFFFFFu) | (color & 0xFF000000u);
    }

    bool menu_text_yellow(unsigned color)
    {
        const float r = channel(color, 0), g = channel(color, 1),
                    b = channel(color, 2);
        return r > 0.4f && g > 0.75f * r && b < 0.4f * r;
    }
}
