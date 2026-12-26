// Classify the game's HUD batches at their owning BasicDrawable boundary.

#include "ui_space.h"
#include "perf_cpu.h"
#include "camera_head.h"
#include "hook.h"
#include "hud_capture.h"
#include "menu_panel.h"
#include "menu_theme.h"
#include "vr_session.h"

#include "../common/config.h"
#include "../common/log.h"

#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <cstring>
#include <cmath>

namespace trlvr
{
    namespace
    {
        constexpr uintptr_t kBasicDrawableDraw = 0x00415AB0;
        constexpr uintptr_t kHandleScreenWipes = 0x00450430;
        constexpr uintptr_t kSimpleDrawableVtable = 0x00EFE3E0;
        constexpr uintptr_t kHudDrawableVtable = 0x00EFE3F4;
        constexpr uintptr_t kScreenStackIndex = 0x00F16E90;
        constexpr uintptr_t kScreenStack = 0x01116158;
        constexpr short kPauseRootScreen = 1;
        constexpr uintptr_t kLooseLedgePromptTexturePage = 0x00002096;
        constexpr uintptr_t kCinematicBarsTexturePage = 0x00002000;
        constexpr unsigned char kDrawSignature[5] =
            { 0x53, 0x8B, 0x5C, 0x24, 0x08 };
        constexpr unsigned char kScreenWipeSignature[5] =
            { 0xA0, 0x53, 0x54, 0x0E, 0x01 };
        // The screen wipe draws nothing itself (disassembly 2026-11-11):
        // its three quad calls (0x00406F20 -> 0x00406640) append to the
        // current batched 2D drawable (pointer at 0x01002520, extended by
        // 0x00414C10 while texture and state match), which BasicDrawable::Draw
        // renders later -- often merged with the menu's own quads, so the
        // fade went into the floating menu. With 0x010024E8 set the quads go
        // to a separate deferred list (0x010028E0) instead.
        constexpr uintptr_t kDrawQuads2D = 0x00406F20;
        constexpr uintptr_t kCurrentBatchDrawable = 0x01002520;
        constexpr uintptr_t kDeferred2DList = 0x010024E8;
        constexpr unsigned char kDrawQuads2DSignature[7] =
            { 0x8B, 0x44, 0x24, 0x0C, 0x8B, 0x48, 0x08 };

        using PFN_Draw = void(__thiscall*)(void*, unsigned, void*);
        PFN_Draw g_original = nullptr;
        using PFN_ScreenWipes = void(__cdecl*)();
        PFN_ScreenWipes g_original_screen_wipes = nullptr;
        using PFN_DrawQuads2D = void(__cdecl*)(uintptr_t, uintptr_t,
                                               uintptr_t, uintptr_t);
        PFN_DrawQuads2D g_original_draw_quads = nullptr;
        // Drawables that hold this frame's screen-wipe quads. Drawables come
        // from a per-frame pool, so the list is replaced by every wipe pass
        // and dropped at the second Present without one.
        void* g_wipe_drawables[8]{};
        unsigned g_wipe_drawable_count = 0;
        unsigned g_wipe_presents = 0;
        bool g_drawing_hud = false;
        bool g_drawing_world_marker = false;
        // 0x202F caution triangle, 0x204E/0x205A lock-on reticle ring and
        // arrows, 0x2096 grab-prompt hand.
        bool world_marker_page(uintptr_t page)
        {
            return page == 0x202F || page == 0x204E || page == 0x205A ||
                   page == 0x2096;
        }

        // Every world sprite the player code draws at a point in the world
        // (user, 2026-10-05: the grapple swing-target ring floated like the
        // caution icon once did). playerDrawSpriteScreen (0x005A5060) takes
        // its texture from [0x011186AC + type * 4]; types 0..0x1F are the
        // sense-target, caution and lock-on sprites, 0x20..0x23 the hit
        // flash wedges (screen-edge, not world). A page found in the first
        // range is a world marker. The plain white and font pages are never
        // taken from it, so solid HUD bars and text stay where they are.
        constexpr uintptr_t kWorldSpriteTextures = 0x011186AC;
        bool g_sprite_table_reported = false;
        uintptr_t g_sprite_pages_reported[16]{};
        unsigned g_sprite_pages_reported_count = 0;

        int world_sprite_type(uintptr_t page)
        {
            if (!page || page == 0x2000 || page == 0x2001 || page == 0x2002)
                return -1;
            __try
            {
                const uintptr_t* table =
                    reinterpret_cast<const uintptr_t*>(kWorldSpriteTextures);
                if (!g_sprite_table_reported && table[5])
                {
                    g_sprite_table_reported = true;
                    log("ui: world sprite textures 0-7: %X %X %X %X %X %X %X "
                        "%X; 8-15: %X %X %X %X %X %X %X %X", table[0],
                        table[1], table[2], table[3], table[4], table[5],
                        table[6], table[7], table[8], table[9], table[10],
                        table[11], table[12], table[13], table[14],
                        table[15]);
                    log("ui: world sprite textures 16-23: %X %X %X %X %X %X "
                        "%X %X; 24-31: %X %X %X %X %X %X %X %X", table[16],
                        table[17], table[18], table[19], table[20],
                        table[21], table[22], table[23], table[24],
                        table[25], table[26], table[27], table[28],
                        table[29], table[30], table[31]);
                }
                // The table holds the interface texture's index; the
                // drawable's page is 0x2000 + index (log 2026-10-05: 4E,
                // 5A, 2F for the known 0x204E, 0x205A, 0x202F).
                for (int type = 0; type < 0x20; ++type)
                    if (table[type] && (table[type] == page ||
                                        0x2000 + table[type] == page))
                        return type;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
            }
            return -1;
        }
        bool g_world_locked_hud = false;
        bool g_drawing_screen_wipe = false;
        bool g_classification_ready = false;

        uintptr_t object_vtable(void* object)
        {
            if (!object)
                return 0;
            __try
            {
                return *reinterpret_cast<const uintptr_t*>(object);
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }

        bool basic_fields(void* object, uintptr_t* texture_page,
                          unsigned* indices)
        {
            __try
            {
                const unsigned char* p = static_cast<const unsigned char*>(object);
                *texture_page = *reinterpret_cast<const uintptr_t*>(p + 0x0C);
                *indices = *reinterpret_cast<const unsigned*>(p + 0x1C);
                return true;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool validate_vtables()
        {
            __try
            {
                return *reinterpret_cast<const uintptr_t*>(kSimpleDrawableVtable + 4)
                           == kBasicDrawableDraw &&
                       *reinterpret_cast<const uintptr_t*>(kHudDrawableVtable + 4)
                           == kBasicDrawableDraw;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        int read_menu_screen_index()
        {
            __try
            {
                return *reinterpret_cast<volatile const int*>(kScreenStackIndex);
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return -1;
            }
        }

        short read_screen_id_at(int slot)
        {
            if (slot < 0 || slot > 63)
                return -1;
            __try
            {
                const short* const* stack =
                    reinterpret_cast<const short* const*>(kScreenStack);
                const short* entry = stack[slot];
                return entry ? *entry : (short)-1;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return -1;
            }
        }

        // The menu stack as read at the start of a UiStateScope. Valid only
        // inside one; the render thread is the only reader that opens it.
        struct MenuSnapshot
        {
            int depth;
            int index;
            short root;
        };
        MenuSnapshot g_menu_snapshot{};

        int menu_screen_index()
        {
            return g_menu_snapshot.depth > 0 ? g_menu_snapshot.index
                                             : read_menu_screen_index();
        }

        bool menu_screen_active()
        {
            return menu_screen_index() >= 0;
        }

        // The highlight bar of a game menu, measured as it is drawn. UIMenu::
        // Draw (0x004F4820) draws the menu's bar (UIMenu+0x18, a UIItem)
        // through this one call just before the selected entry; everything
        // it draws goes through the textured rectangle at 0x00401530.
        constexpr uintptr_t kSelectionBarCall = 0x004F4A18;
        constexpr unsigned char kSelectionBarCallSignature[6] =
            { 0xFF, 0x51, 0x10, 0x83, 0xC4, 0x08 };
        constexpr uintptr_t kDrawRect2D = 0x00401530;
        constexpr unsigned char kDrawRect2DSignature[7] =
            { 0x83, 0xEC, 0x20, 0xD9, 0x44, 0x24, 0x28 };
        constexpr uintptr_t kMouseRegions = 0x01114148;     // stride 0x40
        constexpr uintptr_t kMouseRegionCount = 0x0111614C;

        struct SelectionBar
        {
            const void* item;
            float x0, y0, x1, y1;
        };
        SelectionBar g_bars[8]{};
        unsigned g_bar_next = 0;
        SelectionBar* g_bar_recording = nullptr;

        // UIItemRoundedRect's draw (0x004EFAF0), where its rectangle is
        // worked out: x and y on the FPU stack, width and height at
        // [esp+8] and [esp+0xC] (0..1). The highlight bars are these (log
        // of 2026-12-24: drawn by 0x004F0270).
        constexpr uintptr_t kRoundedRect = 0x004EFDCB;
        constexpr unsigned char kRoundedRectSignature[10] =
            { 0xD9, 0x44, 0x24, 0x08, 0x8B, 0x44, 0x24, 0x2C, 0xD8, 0xC1 };
        uintptr_t g_rounded_rect_back = kRoundedRect + 8;
        float g_rounded_x = 0.0f, g_rounded_y = 0.0f;
        float g_rounded_w = 0.0f, g_rounded_h = 0.0f;
        unsigned g_rounded_drawn = 0;
        const void* g_rounded_item = nullptr;
        bool g_rounded_hooked = false;

        __declspec(naked) void rounded_rect_stub()
        {
            __asm
            {
                fst dword ptr [g_rounded_x]
                fxch st(1)
                fst dword ptr [g_rounded_y]
                fxch st(1)
                mov eax, dword ptr [esp + 8]
                mov dword ptr [g_rounded_w], eax
                mov eax, dword ptr [esp + 0Ch]
                mov dword ptr [g_rounded_h], eax
                inc dword ptr [g_rounded_drawn]
                mov dword ptr [g_rounded_item], esi
                fld dword ptr [esp + 8]
                mov eax, dword ptr [esp + 2Ch]
                jmp dword ptr [g_rounded_rect_back]
            }
        }

        // Every flat interface picture, line of text and box is appended to
        // an interface drawable by one of these two (the only callers of
        // 0x00414C10): quads and triangles, x and y -1..1 with y down. The
        // first argument is how to draw, the second the texture (0 = none).
        constexpr uintptr_t kQuads2D = 0x00406640;
        constexpr uintptr_t kTriangles2D = 0x00406840;
        constexpr unsigned char kShapes2DSignature[5] =
            { 0xA1, 0x18, 0x2E, 0x39, 0x01 };
        struct Vertex2D
        {
            float x, y, z;
            unsigned color;
            float u, v;
            unsigned unused[2];
        };
        static_assert(sizeof(Vertex2D) == 0x20, "DRAWVERTEX");
        using PFN_Shapes2D = void(__cdecl*)(unsigned, uintptr_t, Vertex2D*,
                                            int, float);
        PFN_Shapes2D g_original_quads = nullptr;
        PFN_Shapes2D g_original_triangles = nullptr;

        // The place in the game that asked: past the two thin wrappers
        // (0x00406EF0, 0x00406F20, 0x00406A10), whose own return address
        // lies right after the five arguments.
        uintptr_t shapes_caller(const uintptr_t* frame)
        {
            return frame[0] >= 0x00406A10 && frame[0] < 0x00406F50 ? frame[6]
                                                                   : frame[0];
        }

        // Who asks for them: UIItemRoundedRect draws its middle, its sides
        // and its corners; UIItemImage and the text one quad at a time.
        constexpr uintptr_t kBoxMiddle = 0x004EFFB1;
        constexpr uintptr_t kBoxLeft = 0x004F0072;
        constexpr uintptr_t kBoxRight = 0x004F00F1;
        constexpr uintptr_t kBoxCorners = 0x004EFADC;
        constexpr uintptr_t kTextQuad = 0x00432340;
        constexpr uintptr_t kCursor = 0x00401882;
        constexpr unsigned kBlendedBatch = 0xC02;

        // The box being drawn has the new look: the rest of the game's own
        // is dropped.
        bool g_box_replaced = false;

        // The main and pause menus with everything opened from them.
        bool menu_style_active()
        {
            if (!config().menu_style || g_drawing_screen_wipe)
                return false;
            const short root = ui_root_screen_id();
            return root == 1001 || root == kPauseRootScreen;
        }

        // The panels of the frame being drawn and the one before.
        MenuBackdrop g_backdrops[8]{}, g_last_backdrops[8]{};
        int g_backdrop_count = 0, g_last_backdrop_count = 0;
        float g_main_box_x = 0.0f, g_main_box_y = 0.0f;
        ULONGLONG g_main_box_at = 0;

        // The strip with the button hints along the bottom, which is not
        // drawn (user 2026-12-24), nor any line of text begun in it. The
        // letters come one by one, so a line is told by where it starts.
        MenuBackdrop g_hint_bar{};
        ULONGLONG g_hint_bar_at = 0;
        float g_letter_x = 0.0f, g_letter_y = -1.0f;
        bool g_line_in_hints = false;

        bool menu_hint_bar(float x0, float y0, float x1, float y1)
        {
            if (!(y0 > 0.78f && x1 - x0 > 0.6f))
                return false;
            g_hint_bar = { x0, y0, x1, y1, 1.0f };
            g_hint_bar_at = GetTickCount64();
            return true;
        }

        bool menu_hint_letter(float x0, float y0, float x1, float y1)
        {
            const bool goes_on = fabsf(y0 - g_letter_y) < 0.02f &&
                                 x0 > g_letter_x - 0.02f &&
                                 x0 < g_letter_x + 0.04f;
            if (!goes_on)
            {
                const float y = 0.5f * (y0 + y1);
                g_line_in_hints = GetTickCount64() - g_hint_bar_at < 250 &&
                    x0 > g_hint_bar.x0 && x0 < g_hint_bar.x1 &&
                    y > g_hint_bar.y0 && y < g_hint_bar.y1;
            }
            g_letter_x = x1;
            g_letter_y = y0;
            return g_line_in_hints;
        }

        void menu_panel_drawn(float x0, float y0, float x1, float y1,
                              float fade)
        {
            if (g_backdrop_count < 8)
                g_backdrops[g_backdrop_count++] = { x0, y0, x1, y1, fade };
            if (ui_root_screen_id() == 1001 && menu_screen_index() == 0 &&
                x0 < 0.2f && y0 < 0.6f)
            {
                g_main_box_x = x0;
                g_main_box_y = y1;
                g_main_box_at = GetTickCount64();
            }
        }

        // How far the box is faded in: its opacity now over its own.
        float menu_box_fade(const void* item, unsigned color)
        {
            unsigned own = 0;
            __try
            {
                const unsigned char* state =
                    *reinterpret_cast<unsigned char* const*>(
                        static_cast<const unsigned char*>(item) + 0x48);
                own = *reinterpret_cast<const unsigned*>(state + 8) >> 24;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
            }
            const float now = (float)(color >> 24);
            return own ? (now < (float)own ? now / (float)own : 1.0f)
                       : now / 128.0f;
        }

        bool draw_menu_box(MenuBoxStyle style, float x0, float y0, float x1,
                           float y1, float fade, const Vertex2D& like,
                           float sort)
        {
            static MenuThemeVertex mesh[kMenuBoxVertices];
            static Vertex2D shape[kMenuBoxVertices];
            const int n = menu_box_mesh(style, x0, y0, x1, y1,
                                        vr_menu_panel_aspect(), fade,
                                        config().menu_opacity, mesh,
                                        kMenuBoxVertices);
            if (n <= 0)
                return false;
            for (int i = 0; i < n; ++i)
            {
                shape[i] = like;
                shape[i].x = 2.0f * mesh[i].x - 1.0f;
                shape[i].y = 2.0f * mesh[i].y - 1.0f;
                shape[i].color = mesh[i].color;
            }
            g_original_quads(kBlendedBatch, 0, shape, n / 4, sort);
            return true;
        }

        void log_menu_shape(uintptr_t texture, uintptr_t caller, int count,
                            const char* what, float x0, float y0, float x1,
                            float y1, unsigned color)
        {
            static struct { uintptr_t texture, caller; float x, y; } seen[48]{};
            static unsigned seen_count = 0;
            for (unsigned i = 0; i < seen_count; ++i)
                if (seen[i].texture == texture && seen[i].caller == caller &&
                    (caller == kTextQuad || (fabsf(seen[i].x - x0) < 0.02f &&
                                             fabsf(seen[i].y - y0) < 0.02f)))
                    return;
            if (seen_count >= 48)
                return;
            seen[seen_count++] = { texture, caller, x0, y0 };
            log("menu: screen %d draws %d %s, texture 0x%X, from 0x%08X, x "
                "%.3f..%.3f, y %.3f..%.3f, colour %08X",
                (int)ui_root_screen_id(), count, what, (unsigned)texture,
                (unsigned)caller, x0, x1, y0, y1, color);
        }

        void __cdecl quads_detour(unsigned flags, uintptr_t texture,
                                  Vertex2D* v, int count, float sort)
        {
            const uintptr_t caller = shapes_caller(
                static_cast<const uintptr_t*>(_AddressOfReturnAddress()));
            if (g_box_replaced && (caller == kBoxLeft || caller == kBoxRight))
                return;
            g_box_replaced = false;
            // The menu's mouse cursor has no place in a photo.
            if (caller == kCursor && vr_photo_frame())
                return;
            if (!v || count <= 0 || !menu_style_active())
            {
                g_original_quads(flags, texture, v, count, sort);
                return;
            }
            float x0 = 0.5f * (v[0].x + 1.0f), y0 = 0.5f * (v[0].y + 1.0f);
            float x1 = 0.5f * (v[3].x + 1.0f), y1 = 0.5f * (v[3].y + 1.0f);
            if (caller == kTextQuad && count <= 16)
            {
                log_menu_shape(texture, caller, count, "letters", x0, y0, x1,
                               y1, v[0].color);
                // The game's version number under the main menu.
                if (ui_root_screen_id() == 1001 && y0 > 0.88f &&
                    menu_text_yellow(v[0].color))
                    return;
                if (menu_hint_letter(x0, y0, x1, y1))
                    return;
                Vertex2D tinted[64];
                memcpy(tinted, v, count * 4 * sizeof(Vertex2D));
                for (int i = 0; i < count * 4; ++i)
                    tinted[i].color = menu_text_color(v[i].color);
                g_original_quads(flags, texture, tinted, count, sort);
                return;
            }
            if (caller == kBoxMiddle && g_rounded_hooked)
            {
                x0 = g_rounded_x;
                y0 = g_rounded_y;
                x1 = x0 + g_rounded_w;
                y1 = y0 + g_rounded_h;
            }
            // Not the cursor, which is everywhere.
            if (caller != kCursor)
                log_menu_shape(texture, caller, count, "quads", x0, y0, x1,
                               y1, v[0].color);
            // The highlight bar has a small texture of its own.
            const bool highlight = caller == kBoxMiddle && g_rounded_hooked &&
                                   g_bar_recording != nullptr;
            if (count == 1 && (!texture || highlight))
            {
                MenuBoxStyle style = MenuBoxLeave;
                float fade = 1.0f;
                if (caller == kBoxMiddle && g_rounded_hooked)
                {
                    style = menu_box_style(x0, y0, x1, y1, v[0].color,
                                           highlight);
                    fade = menu_box_fade(g_rounded_item, v[0].color);
                }
                else if (menu_box_style(x0, y0, x1, y1, v[0].color, false) ==
                         MenuBoxLine)
                {
                    style = MenuBoxLine;
                    fade = (v[0].color >> 24) / 128.0f;
                }
                if (style == MenuBoxPanel && menu_hint_bar(x0, y0, x1, y1))
                {
                    g_box_replaced = true;
                    return;
                }
                menu_box_fit(style, &x0, &y0, &x1, &y1);
                if (style == MenuBoxPanel)
                    menu_panel_drawn(x0, y0, x1, y1, fade);
                if (style != MenuBoxLeave &&
                    draw_menu_box(style, x0, y0, x1, y1, fade, v[0], sort))
                {
                    g_box_replaced = caller == kBoxMiddle;
                    return;
                }
            }
            g_original_quads(flags, texture, v, count, sort);
        }

        void __cdecl triangles_detour(unsigned flags, uintptr_t texture,
                                      Vertex2D* v, int count, float sort)
        {
            const uintptr_t caller = shapes_caller(
                static_cast<const uintptr_t*>(_AddressOfReturnAddress()));
            if (!(g_box_replaced && caller == kBoxCorners))
                g_original_triangles(flags, texture, v, count, sort);
        }

        void menu_shapes_init()
        {
            void* trampoline = nullptr;
            if (hook_install((void*)kQuads2D, (void*)&quads_detour,
                             &trampoline, kShapes2DSignature,
                             sizeof(kShapes2DSignature),
                             "DrawQuads2DForceSort (menu look)"))
                g_original_quads = reinterpret_cast<PFN_Shapes2D>(trampoline);
            trampoline = nullptr;
            if (hook_install((void*)kTriangles2D, (void*)&triangles_detour,
                             &trampoline, kShapes2DSignature,
                             sizeof(kShapes2DSignature),
                             "DrawTriangles2DForceSort (menu look)"))
                g_original_triangles =
                    reinterpret_cast<PFN_Shapes2D>(trampoline);
        }

        using PFN_DrawRect2D = void(__cdecl*)(void*, float, float, float,
                                              float, float, float, float,
                                              float, float, int);
        PFN_DrawRect2D g_original_draw_rect = nullptr;

        void __cdecl draw_rect_detour(void* texture, float x, float y, float w,
                                      float h, float z, float r, float g,
                                      float b, float a, int flag)
        {
            if (SelectionBar* bar = g_bar_recording)
            {
                const float x0 = w < 0.0f ? x + w : x;
                const float y0 = h < 0.0f ? y + h : y;
                const float x1 = w < 0.0f ? x : x + w;
                const float y1 = h < 0.0f ? y : y + h;
                if (x0 < bar->x0) bar->x0 = x0;
                if (y0 < bar->y0) bar->y0 = y0;
                if (x1 > bar->x1) bar->x1 = x1;
                if (y1 > bar->y1) bar->y1 = y1;
            }
            g_original_draw_rect(texture, x, y, w, h, z, r, g, b, a, flag);
        }

        // Replaces "call [vtable+0x10]; add esp, 8", so it pops both.
        void __stdcall selection_bar_draw(void* item, void* info)
        {
            SelectionBar bar = { item, 1.0e9f, 1.0e9f, -1.0e9f, -1.0e9f };
            SelectionBar* const outer = g_bar_recording;
            g_bar_recording = &bar;
            using PFN_ItemDraw = void(__cdecl*)(void*, void*);
            const uintptr_t table = *reinterpret_cast<const uintptr_t*>(
                static_cast<const unsigned char*>(item) + 4);
            const unsigned rounded = g_rounded_drawn;
            (*reinterpret_cast<PFN_ItemDraw*>(table + 0x10))(item, info);
            if (g_rounded_drawn != rounded && g_rounded_w > 0.0f &&
                g_rounded_h > 0.0f)
                bar = { item, g_rounded_x, g_rounded_y,
                        g_rounded_x + g_rounded_w,
                        g_rounded_y + g_rounded_h };
            g_bar_recording = outer;
            const bool drawn = bar.x1 > bar.x0 && bar.y1 > bar.y0;
            SelectionBar* slot = nullptr;
            for (SelectionBar& b : g_bars)
                if (b.item == item)
                    slot = &b;
            if (!slot)
            {
                slot = &g_bars[g_bar_next++ % 8];
                static unsigned reports = 0;
                if (reports++ < 16)
                {
                    if (drawn)
                        log("ui: menu highlight bar %p: x %.3f..%.3f, y "
                            "%.3f..%.3f", item, bar.x0, bar.x1, bar.y0,
                            bar.y1);
                    else
                        log("ui: menu highlight bar %p (drawn by 0x%08X) "
                            "draws no rectangle -- its rows stay clickable "
                            "on the text only", item, *reinterpret_cast<
                                const unsigned*>(table + 0x10));
                }
            }
            *slot = bar;
        }

        // The game opens the main menu (screen 1001) for a new title scene
        // from one place, after closing a single screen. When a save is
        // loaded the old main menu can still be under that one: the same
        // screen was then on the stack twice, and closing one freed the
        // state the other still drew with (crash at 0x004E8BF3, user
        // 2026-12-24). The old ones are closed first here, as the game
        // does itself in the usual case.
        constexpr uintptr_t kOpenMainMenuCall = 0x005BD3A3;
        constexpr unsigned char kOpenMainMenuSignature[12] =
            { 0x6A, 0x00, 0x68, 0xE9, 0x03, 0x00, 0x00,
              0xE8, 0x88, 0xA9, 0xF3, 0xFF };
        using PFN_OpenScreen = bool(__cdecl*)(int, int);
        using PFN_CloseScreen = void(__cdecl*)();

        bool __cdecl open_main_menu(int screen, int instant)
        {
            const auto index = reinterpret_cast<volatile const int*>(
                kScreenStackIndex);
            bool open = false;
            for (int k = 0; k <= *index && k < 6; ++k)
                open = open || read_screen_id_at(k) == screen;
            if (open)
            {
                static unsigned reports = 0;
                if (reports++ < 20)
                    log("ui: the old main menu is still open (%d screens) -- "
                        "closed before the new one", *index + 1);
                for (int k = 0; k < 6 && *index >= 0; ++k)
                    reinterpret_cast<PFN_CloseScreen>(0x004F7500)();
            }
            return reinterpret_cast<PFN_OpenScreen>(0x004F7D30)(screen,
                                                                instant);
        }

        // UIMenu::Draw reads the menu's state (+0x14) without looking; a
        // closed menu has none. Nothing to draw then.
        constexpr uintptr_t kMenuDraw = 0x004F4820;
        constexpr unsigned char kMenuDrawSignature[12] =
            { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8,
              0x81, 0xEC, 0xEC, 0x00, 0x00, 0x00 };
        using PFN_MenuDraw = void(__fastcall*)(void*, void*, void*);
        PFN_MenuDraw g_original_menu_draw = nullptr;

        void __fastcall menu_draw_detour(void* menu, void* edx, void* info)
        {
            if (menu && !*reinterpret_cast<void* const*>(
                            static_cast<const unsigned char*>(menu) + 0x14))
            {
                static unsigned reports = 0;
                if (reports++ < 20)
                    log("ui: closed menu %p still on the stack (index %d) -- "
                        "not drawn", menu, *reinterpret_cast<
                            volatile const int*>(kScreenStackIndex));
                return;
            }
            g_original_menu_draw(menu, edx, info);
        }

        void menu_stack_init()
        {
            void* trampoline = nullptr;
            if (hook_install((void*)kMenuDraw, (void*)&menu_draw_detour,
                             &trampoline, kMenuDrawSignature,
                             sizeof(kMenuDrawSignature),
                             "UIMenu::Draw (closed menu guard)"))
                g_original_menu_draw =
                    reinterpret_cast<PFN_MenuDraw>(trampoline);
            unsigned char* site =
                reinterpret_cast<unsigned char*>(kOpenMainMenuCall);
            DWORD old = 0;
            if (memcmp(site - 7, kOpenMainMenuSignature,
                       sizeof(kOpenMainMenuSignature)) != 0 ||
                !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old))
            {
                log("ui: main menu open call not as expected -- left alone");
                return;
            }
            const int relative =
                (int)((uintptr_t)&open_main_menu - (kOpenMainMenuCall + 5));
            memcpy(site + 1, &relative, 4);
            VirtualProtect(site, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), site, 5);
        }

        void selection_bar_init()
        {
            void* trampoline = nullptr;
            if (!hook_install_or_chain((void*)kDrawRect2D,
                                       (void*)&draw_rect_detour, &trampoline,
                                       kDrawRect2DSignature,
                                       sizeof(kDrawRect2DSignature),
                                       "DrawRect2D (menu highlight bar)"))
                return;
            g_original_draw_rect =
                reinterpret_cast<PFN_DrawRect2D>(trampoline);
            unsigned char* site =
                reinterpret_cast<unsigned char*>(kSelectionBarCall);
            if (memcmp(site, kSelectionBarCallSignature,
                       sizeof(kSelectionBarCallSignature)) != 0)
            {
                log("ui: menu highlight bar call not as expected -- rows stay "
                    "clickable on the text only");
                return;
            }
            DWORD old = 0;
            if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old))
                return;
            const int relative = (int)((uintptr_t)&selection_bar_draw -
                                       (kSelectionBarCall + 5));
            site[0] = 0xE8;
            memcpy(site + 1, &relative, 4);
            site[5] = 0x90;
            VirtualProtect(site, 6, old, &old);
            FlushInstructionCache(GetCurrentProcess(), site, 6);

            site = reinterpret_cast<unsigned char*>(kRoundedRect);
            if (memcmp(site, kRoundedRectSignature,
                       sizeof(kRoundedRectSignature)) != 0)
            {
                log("ui: rounded rectangle draw not as expected -- rows stay "
                    "clickable on the text only");
                return;
            }
            if (!VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &old))
                return;
            const int jump = (int)((uintptr_t)&rounded_rect_stub -
                                   (kRoundedRect + 5));
            site[0] = 0xE9;
            memcpy(site + 1, &jump, 4);
            site[5] = site[6] = site[7] = 0x90;
            VirtualProtect(site, 8, old, &old);
            FlushInstructionCache(GetCurrentProcess(), site, 8);
            g_rounded_hooked = true;
        }

        short screen_id_at(int slot)
        {
            if (slot == 0 && g_menu_snapshot.depth > 0)
                return g_menu_snapshot.root;
            return read_screen_id_at(slot);
        }

        bool pause_screen_active()
        {
            return menu_screen_active() && screen_id_at(0) == kPauseRootScreen;
        }

        void __cdecl screen_wipes_detour()
        {
            // Retail draws these 2D quads directly, outside HUDDrawable.
            // Keep the tag for their synchronous DrawQuads2D calls only.
            if (camera_first_person_active())
            {
                static DWORD last_report = 0;
                const DWORD now = GetTickCount();
                if (!last_report || now - last_report >= 5000)
                {
                    last_report = now;
                    const unsigned state =
                        *reinterpret_cast<volatile const unsigned char*>(
                            0x010E5453);
                    log("ui: first-person screen-wipe pass, retail state %u",
                        state);
                }
            }
            const bool outer = g_drawing_screen_wipe;
            if (!outer)
            {
                g_wipe_drawable_count = 0;
                g_wipe_presents = 0;
            }
            g_drawing_screen_wipe = true;
            g_original_screen_wipes();
            g_drawing_screen_wipe = outer;
        }

        bool is_wipe_drawable(void* self)
        {
            for (unsigned i = 0; i < g_wipe_drawable_count; ++i)
                if (g_wipe_drawables[i] == self)
                    return true;
            return false;
        }

        // During a screen wipe, each quad call gets a drawable of its own:
        // the current batch is closed before (so the quads are not appended
        // to a menu batch) and after (so later menu quads are not appended
        // to the wipe's), and the drawable it made is remembered.
        void __cdecl draw_quads_detour(uintptr_t a, uintptr_t b, uintptr_t c,
                                       uintptr_t d)
        {
            if (!g_drawing_screen_wipe)
            {
                g_original_draw_quads(a, b, c, d);
                return;
            }
            void* volatile* batch =
                reinterpret_cast<void* volatile*>(kCurrentBatchDrawable);
            const bool deferred_list =
                *reinterpret_cast<volatile const int*>(kDeferred2DList) != 0;
            *batch = nullptr;
            g_original_draw_quads(a, b, c, d);
            void* made = *batch;
            *batch = nullptr;

            static bool reported_batch = false;
            static bool reported_list = false;
            static bool reported_none = false;
            if (made)
            {
                if (!is_wipe_drawable(made) && g_wipe_drawable_count < 8)
                    g_wipe_drawables[g_wipe_drawable_count++] = made;
                if (!reported_batch)
                {
                    reported_batch = true;
                    log("ui: screen-wipe quads batched into their own drawable "
                        "%p (vtable %X)", made, (unsigned)object_vtable(made));
                }
            }
            else if (deferred_list && !reported_list)
            {
                reported_list = true;
                log("ui: screen-wipe quads went to the deferred 2D list -- "
                    "not tagged, the fade may show in the menu");
            }
            else if (!deferred_list && !reported_none)
            {
                reported_none = true;
                log("ui: screen-wipe quad call made no batch drawable");
            }
        }

        void __fastcall draw_detour(void* self, void*, unsigned pass, void* previous)
        {
            PerfCpuScope perf_scope(PerfUiDraw);
            if (g_wipe_drawable_count && is_wipe_drawable(self))
            {
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("ui: screen-wipe drawable %p drawn as a fullscreen "
                        "overlay", self);
                }
                const bool outer_wipe = g_drawing_screen_wipe;
                const bool outer_hud = g_drawing_hud;
                const bool outer_world_locked = g_world_locked_hud;
                const bool outer_marker = g_drawing_world_marker;
                g_drawing_screen_wipe = true;
                g_drawing_hud = false;
                g_world_locked_hud = false;
                g_drawing_world_marker = false;
                g_original(self, pass, previous);
                g_drawing_screen_wipe = outer_wipe;
                g_drawing_hud = outer_hud;
                g_world_locked_hud = outer_world_locked;
                g_drawing_world_marker = outer_marker;
                return;
            }
            const uintptr_t vtable = object_vtable(self);
            const bool hud = g_classification_ready &&
                             vtable == kHudDrawableVtable;

            uintptr_t texture_page = 0;
            unsigned indices = 0;
            const bool have_fields = basic_fields(self, &texture_page, &indices);
            const bool prompt = g_classification_ready && have_fields &&
                                vtable == kSimpleDrawableVtable &&
                                texture_page == kLooseLedgePromptTexturePage &&
                                indices == 6;
            const bool bars = g_classification_ready && have_fields && hud &&
                              texture_page == kCinematicBarsTexturePage &&
                              indices == 12;

            if (bars)
                return;

            const bool outer_hud = g_drawing_hud;
            const bool outer_world_locked = g_world_locked_hud;
            g_drawing_hud = hud || prompt;
            // Only HUDDrawables under an open menu: the gameplay HUD draws
            // with no menu on the stack. The pause menu has its own setting.
            g_world_locked_hud = hud && menu_screen_active() &&
                                 (pause_screen_active()
                                      ? config().pause_world_locked
                                      : config().menu_world_locked);
            const int previous_hand = camera_first_person_gpu_hand_draw(
                camera_first_person_drawable_hand(self));
            if (have_fields)
                hud_capture_set_drawable(texture_page, indices, hud ? 1 : 0);
            const bool outer_marker = g_drawing_world_marker;
            const int sprite_type = g_classification_ready && have_fields &&
                (hud || vtable == kSimpleDrawableVtable)
                ? world_sprite_type(texture_page) : -1;
            if (sprite_type >= 0 && !world_marker_page(texture_page))
            {
                bool seen = false;
                for (unsigned i = 0; i < g_sprite_pages_reported_count; ++i)
                    seen = seen || g_sprite_pages_reported[i] == texture_page;
                if (!seen && g_sprite_pages_reported_count < 16)
                {
                    g_sprite_pages_reported[
                        g_sprite_pages_reported_count++] = texture_page;
                    log("ui: world sprite type %d (page 0x%X, %u indices, "
                        "%s) drawn as a world marker", sprite_type,
                        (unsigned)texture_page, indices,
                        hud ? "HUDDrawable" : "SimpleDrawable");
                }
            }
            if (sprite_type >= 0)
                g_drawing_hud = true;
            g_drawing_world_marker = (hud || prompt || sprite_type >= 0) &&
                                     have_fields &&
                                     (world_marker_page(texture_page) ||
                                      sprite_type >= 0);
            // hide_gameplay_hud: the head-locked HUD is not drawn at all.
            // World markers (sprite types), menus and the binocular view
            // keep drawing.
            // The mounted gun's reticle (sprite type 26) is head-locked
            // and not where it fires (user 2026-12-13); first person draws
            // the 3D crosshair along the barrel instead.
            const bool hidden = (config().hide_gameplay_hud && hud &&
                                 sprite_type < 0 && !menu_screen_active() &&
                                 !hud_binocular_view_active()) ||
                                (sprite_type == 26 && camera_on_turret() &&
                                 camera_first_person_active());
            if (!hidden)
                g_original(self, pass, previous);
            g_drawing_world_marker = outer_marker;
            hud_capture_set_drawable(0, 0, -1);
            camera_first_person_gpu_hand_draw_end(previous_hand);
            g_drawing_hud = outer_hud;
            g_world_locked_hud = outer_world_locked;
        }
    }

    UiStateScope::UiStateScope()
    {
        if (g_menu_snapshot.depth++ == 0)
        {
            g_menu_snapshot.index = read_menu_screen_index();
            g_menu_snapshot.root = read_screen_id_at(0);
        }
    }

    UiStateScope::~UiStateScope()
    {
        --g_menu_snapshot.depth;
    }

    bool ui_drawing_world_marker()
    {
        return g_drawing_world_marker;
    }

    bool ui_drawing_interface()
    {
        return g_drawing_hud || g_drawing_screen_wipe;
    }

    bool ui_interface_world_locked()
    {
        return g_world_locked_hud && !g_drawing_screen_wipe;
    }

    bool ui_drawing_screen_wipe()
    {
        return g_drawing_screen_wipe;
    }

    bool ui_menu_active()
    {
        return menu_screen_active();
    }

    short ui_root_screen_id()
    {
        return menu_screen_active() ? screen_id_at(0) : (short)-1;
    }

    bool ui_loading_screen_active()
    {
        const short root = ui_root_screen_id();
        return root >= 2000 && root < 3000;
    }

    bool ui_mission_prep_active()
    {
        // Root 3001: Mission Prep (outfit / difficulty before a level), a
        // close menu shot of Lara in the manor library behind the menu.
        const short root = ui_root_screen_id();
        return root >= 3000 && root < 4000;
    }

    bool ui_pda_active()
    {
        // Root 6 from the 2026-10-06 log (Objectives 12, Data 10, Gear 9
        // open on top of it).
        return ui_root_screen_id() == 6;
    }

    bool ui_pause_menu_active()
    {
        return pause_screen_active();
    }

    void ui_menu_widen_rows(float x, float y)
    {
        struct Region
        {
            float x0, y0, x1, y1;
            int type;                   // 1 = a menu entry
            unsigned char* menu;
            void* item;
            unsigned char rest[0x40 - 0x1C];
        };
        static_assert(sizeof(Region) == 0x40, "UIMouse region");
        __try
        {
            Region* regions = reinterpret_cast<Region*>(kMouseRegions);
            const int count =
                *reinterpret_cast<volatile const int*>(kMouseRegionCount);
            // The array ends where the count sits (0x2004 bytes on).
            if (count <= 0 || count > 128)
                return;
            // On a slider, arrow or list: only that control should react.
            const float margin = 0.01f;
            for (int i = 0; i < count; ++i)
                if (regions[i].type > 1 &&
                    x >= regions[i].x0 - margin &&
                    x <= regions[i].x1 + margin &&
                    y >= regions[i].y0 - margin && y <= regions[i].y1 + margin)
                    return;
            bool done[128] = {};
            for (int i = 0; i < count; ++i)
            {
                if (done[i] || regions[i].type != 1 || !regions[i].menu)
                    continue;
                unsigned char* const menu = regions[i].menu;
                MenuRow rows[64];
                int from[64], used = 0;
                for (int k = i; k < count; ++k)
                    if (regions[k].type == 1 && regions[k].menu == menu)
                    {
                        done[k] = true;
                        if (used < 64)
                        {
                            from[used] = k;
                            rows[used++] = { regions[k].x0, regions[k].y0,
                                             regions[k].x1, regions[k].y1,
                                             regions[k].item };
                        }
                    }
                const void* const item =
                    *reinterpret_cast<void* const*>(menu + 0x18);
                for (const SelectionBar& bar : g_bars)
                {
                    if (!item || bar.item != item || bar.x1 <= bar.x0)
                        continue;
                    menu_rows_widen(rows, used, bar.x0, bar.x1,
                                    bar.y1 - bar.y0);
                    for (int k = 0; k < used; ++k)
                    {
                        Region& r = regions[from[k]];
                        r.x0 = rows[k].x0;
                        r.y0 = rows[k].y0;
                        r.x1 = rows[k].x1;
                        r.y1 = rows[k].y1;
                    }
                    break;
                }
            }
        }
        __except(EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    void ui_space_init()
    {
        if (!validate_vtables())
        {
            log("ui: HUD classification disabled -- executable signature mismatch");
            return;
        }

        void* trampoline = nullptr;
        if (hook_install((void*)kBasicDrawableDraw, (void*)&draw_detour,
                         &trampoline, kDrawSignature, sizeof(kDrawSignature),
                         "BasicDrawable::Draw (HUD classifier)"))
        {
            g_original = reinterpret_cast<PFN_Draw>(trampoline);
            g_classification_ready = true;
            log("ui: production HUD/menu/prompt classifier enabled");
        }
        selection_bar_init();
        menu_stack_init();
        menu_shapes_init();
        trampoline = nullptr;
        // TR7-Menu-Hook.asi hooks this function too and loads first (log
        // 2026-11-09: found E9 ..., so fades went unrecognised and were drawn
        // as two menu-sized squares).
        if (hook_install_or_chain((void*)kHandleScreenWipes,
                         (void*)&screen_wipes_detour, &trampoline,
                         kScreenWipeSignature, sizeof(kScreenWipeSignature),
                         "GAMELOOP_HandleScreenWipes (VR overlay)"))
        {
            g_original_screen_wipes =
                reinterpret_cast<PFN_ScreenWipes>(trampoline);
            log("ui: retail screen wipes tagged as fullscreen VR overlays");
            trampoline = nullptr;
            if (hook_install((void*)kDrawQuads2D, (void*)&draw_quads_detour,
                             &trampoline, kDrawQuads2DSignature,
                             sizeof(kDrawQuads2DSignature),
                             "DrawQuads2D (screen-wipe batches)"))
                g_original_draw_quads =
                    reinterpret_cast<PFN_DrawQuads2D>(trampoline);
        }
    }

    int ui_menu_backdrops(MenuBackdrop* out, int capacity)
    {
        const bool now = g_backdrop_count > 0;
        const int count = now ? g_backdrop_count : g_last_backdrop_count;
        int n = 0;
        for (; out && n < count && n < capacity; ++n)
            out[n] = now ? g_backdrops[n] : g_last_backdrops[n];
        return out ? n : count;
    }

    int ui_main_menu_box(float* x0, float* y1)
    {
        if (!config().menu_style || !g_original_quads || !g_rounded_hooked)
            return -1;
        if (GetTickCount64() - g_main_box_at > 100)
            return 0;
        *x0 = g_main_box_x;
        *y1 = g_main_box_y;
        return 1;
    }

    void ui_space_frame()
    {
        memcpy(g_last_backdrops, g_backdrops, sizeof(g_backdrops));
        g_last_backdrop_count = g_backdrop_count;
        g_backdrop_count = 0;
        // The wipe list survives one Present (in case the drawables are
        // rendered after the next frame's wipe pass) and is dropped at the
        // second without a wipe pass, before the pool reuses the addresses.
        if (g_wipe_drawable_count && ++g_wipe_presents >= 2)
            g_wipe_drawable_count = 0;
    }
}
