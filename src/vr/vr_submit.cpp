#include "vr_submit.h"
#include "../proxy/imgui_overlay.h"
#include "lang.h"
#include "perf_cpu.h"
#include "vr_session.h"
#include "stereo.h"
#include "tune.h"
#include "camera_head.h"
#include "vr_input.h"
#include "hud_capture.h"
#include "ui_space.h"
#include "menu_theme.h"
#include "menu_panel.h"
#include "photo.h"
#include "sharpen.h"
#include "ambient_occlusion.h"
#include "../proxy/overlay.h"

#include "../common/config.h"
#include "../common/log.h"

#include <windows.h>
#include <cmath>
#include <d2d1.h>
#include <dwrite.h>
#include <cwchar>
#include <cstdio>
#include <vector>

#include "xr_runtime.h"
#include "vr_backend.h"
#include "d3d9_vr.h"

namespace trlvr
{
    namespace
    {
        typedef HRESULT(__stdcall* PFN_Direct3DCreateVR9)(IDirect3DDevice9*, IDirect3DVR9**);

        IDirect3DVR9* g_vr = nullptr;
        IDirect3DVR9_1* g_vr_stereo = nullptr;     // stereo draws, if offered

        // Frame end off the game's thread (config().xr_async_end,
        // experimental, 2026-11-22). The hand-off used to drain DXVK's CS
        // thread on the game's thread before xrEndFrame (about 2 ms a frame
        // at the Bolivia waterfall, 13.6% of the game thread), so the CS
        // thread and the game never overlapped. Now the game records the
        // copy, flushes and goes on; this thread waits for DXVK to reach the
        // copy, releases the image and ends the frame. The next frame's
        // xrBeginFrame waits for it (oxr_frame_begin_deferred), and so does
        // everything that takes the queue lock: end_join() first, always, or
        // the end thread and the lock holder deadlock.
        IDirect3DVR9_1* g_vr_async = nullptr;
        HANDLE g_end_thread = nullptr;
        HANDLE g_end_go = nullptr;     // auto-reset: a frame end to do
        HANDLE g_end_done = nullptr;   // manual-reset: set while idle
        UINT64 g_end_seq = 0;
        bool g_end_pending = false;    // game's thread only
        volatile LONG g_end_quit = 0;
        double g_end_join_ms = 0.0;    // game's thread blocked in end_join
        // Where the end thread is, for the log when a join takes too long.
        const char* volatile g_end_stage = "idle";

        DWORD WINAPI end_thread_main(void*)
        {
            for (;;)
            {
                WaitForSingleObject(g_end_go, INFINITE);
                if (g_end_quit)
                    return 0;
                g_end_stage = "waiting for DXVK to reach the copy";
                g_vr_async->LockSubmissionQueueAfter(g_end_seq);
                g_end_stage = "xrReleaseSwapchainImage / xrEndFrame";
                oxr_frame_end_pending();
                g_vr->UnlockSubmissionQueue();
                g_end_stage = "idle";
                SetEvent(g_end_done);
            }
        }

        void end_join()
        {
            if (!g_end_pending)
                return;
            LARGE_INTEGER frequency{}, before{}, after{};
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&before);
            // The runtime may talk to a window this thread owns from inside
            // xrEndFrame (the simulator builds its DXGI preview there, which
            // sends the window messages; it hung on the first frame,
            // 2026-11-22). Sent messages are handled while waiting; posted
            // ones stay queued for the game.
            static bool slow_reported = false;
            for (;;)
            {
                const DWORD r = MsgWaitForMultipleObjects(1, &g_end_done, FALSE,
                                                          1000, QS_SENDMESSAGE);
                if (r == WAIT_OBJECT_0)
                    break;
                if (r == WAIT_OBJECT_0 + 1)
                {
                    MSG msg;
                    PeekMessageW(&msg, nullptr, 0, 0,
                                 PM_NOREMOVE | PM_QS_SENDMESSAGE);
                    continue;
                }
                if (r == WAIT_TIMEOUT && !slow_reported)
                {
                    slow_reported = true;
                    log("submit: the game's thread has waited over 1 s for the "
                        "last frame's end; the end thread is at: %s",
                        (const char*)g_end_stage);
                }
                if (r == WAIT_FAILED)
                {
                    WaitForSingleObject(g_end_done, INFINITE);
                    break;
                }
            }
            QueryPerformanceCounter(&after);
            g_end_join_ms += double(after.QuadPart - before.QuadPart) *
                             1000.0 / double(frequency.QuadPart);
            g_end_pending = false;
        }

        void end_post(UINT64 sequence)
        {
            g_end_seq = sequence;
            g_end_pending = true;
            ResetEvent(g_end_done);
            SetEvent(g_end_go);
        }

        void end_thread_close_handles()
        {
            if (g_end_thread)
                CloseHandle(g_end_thread);
            if (g_end_go)
                CloseHandle(g_end_go);
            if (g_end_done)
                CloseHandle(g_end_done);
            g_end_thread = g_end_go = g_end_done = nullptr;
        }

        void end_thread_start()
        {
            if (g_end_thread || !g_vr_async)
                return;
            g_end_quit = 0;
            g_end_pending = false;
            g_end_go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            g_end_done = CreateEventW(nullptr, TRUE, TRUE, nullptr);
            if (g_end_go && g_end_done)
                g_end_thread = CreateThread(nullptr, 0, end_thread_main,
                                            nullptr, 0, nullptr);
            if (!g_end_thread)
            {
                end_thread_close_handles();
                log("submit: no end thread -- frames end on the game's thread");
                return;
            }
            SetThreadPriority(g_end_thread, THREAD_PRIORITY_ABOVE_NORMAL);
            oxr_set_end_join(end_join);
            log("submit: async frame end on (xr_async_end = 1)");
        }

        void end_thread_stop()
        {
            if (!g_end_thread)
                return;
            end_join();
            oxr_set_end_join(nullptr);
            InterlockedExchange(&g_end_quit, 1);
            SetEvent(g_end_go);
            WaitForSingleObject(g_end_thread, 2000);
            end_thread_close_handles();
        }
        IDirect3DDevice9* g_device = nullptr;

        // One image per eye. In alternating mode only one is redrawn each
        // frame; the other is last frame's, which is what makes this cheap and
        // also what makes the eyes a frame out of step.
        IDirect3DSurface9* g_eye[2] = { nullptr, nullptr };
        unsigned g_eye_w = 0, g_eye_h = 0;
        bool g_eye_ready[2] = { false, false };
        unsigned g_drawn_count[2] = { 0, 0 };

        struct DebugLineVertex
        {
            float x, y, z, rhw;
            DWORD colour;
        };

        // Screenshots of the left eye (user 2026-12-13: the Steam overlay's
        // capture does not reach the separate exe). F11, or every N seconds
        // with [developer] screenshot_every=N in trlvr.ini (read live), to
        // trlvr_screenshots\ next to the game, half size, as .bmp.
        void screenshot_maybe(IDirect3DSurface9* eye)
        {
            static DWORD next_read = 0, last_shot = 0;
            static int every = 0;
            static bool key_was = false;
            static int shots = 0;
            const DWORD now = GetTickCount();
            if (!next_read || now >= next_read)
            {
                next_read = now + 1000;
                wchar_t path[MAX_PATH]{};
                swprintf_s(path, L"%strlvr.ini", exe_dir());
                every = GetPrivateProfileIntW(L"developer", L"screenshot_every",
                                              0, path);
            }
            // Developer only (user 2026-12-13: turned off after the mounted
            // gun): F11 needs [developer] screenshot_key=1.
            static int key_on = 0;
            if (next_read == now + 1000)
            {
                wchar_t path[MAX_PATH]{};
                swprintf_s(path, L"%strlvr.ini", exe_dir());
                key_on = GetPrivateProfileIntW(L"developer", L"screenshot_key",
                                               0, path);
            }
            const bool key = key_on &&
                             (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            const bool pressed = key && !key_was;
            key_was = key;
            const bool timed = every > 0 &&
                               now - last_shot >= (DWORD)every * 1000u;
            if ((!pressed && !timed) || !eye || !g_device || shots >= 500)
                return;
            last_shot = now;
            D3DSURFACE_DESC desc{};
            if (FAILED(eye->GetDesc(&desc)))
                return;
            const UINT w = desc.Width / 2, h = desc.Height / 2;
            IDirect3DSurface9* rt = nullptr;
            IDirect3DSurface9* cpu = nullptr;
            if (FAILED(g_device->CreateRenderTarget(w, h, D3DFMT_X8R8G8B8,
                    D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr)) ||
                FAILED(g_device->CreateOffscreenPlainSurface(w, h,
                    D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &cpu, nullptr)))
            {
                if (rt) rt->Release();
                if (cpu) cpu->Release();
                log("screenshot: could not make the capture surfaces");
                return;
            }
            D3DLOCKED_RECT lr{};
            if (SUCCEEDED(g_device->StretchRect(eye, nullptr, rt, nullptr,
                                                D3DTEXF_LINEAR)) &&
                SUCCEEDED(g_device->GetRenderTargetData(rt, cpu)) &&
                SUCCEEDED(cpu->LockRect(&lr, nullptr, D3DLOCK_READONLY)))
            {
                wchar_t dir[MAX_PATH]{}, file[MAX_PATH]{};
                swprintf_s(dir, L"%strlvr_screenshots", exe_dir());
                CreateDirectoryW(dir, nullptr);
                SYSTEMTIME t{};
                GetLocalTime(&t);
                swprintf_s(file, L"%s\\shot_%04d%02d%02d_%02d%02d%02d_%03d.bmp",
                           dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                           t.wSecond, t.wMilliseconds);
                FILE* f = _wfopen(file, L"wb");
                if (f)
                {
                    const DWORD row = w * 3, pad = (4 - row % 4) % 4;
                    const DWORD image = (row + pad) * h;
                    BITMAPFILEHEADER fh{};
                    BITMAPINFOHEADER ih{};
                    fh.bfType = 0x4D42;
                    fh.bfOffBits = sizeof(fh) + sizeof(ih);
                    fh.bfSize = fh.bfOffBits + image;
                    ih.biSize = sizeof(ih);
                    ih.biWidth = (LONG)w;
                    ih.biHeight = (LONG)h;     // bottom-up
                    ih.biPlanes = 1;
                    ih.biBitCount = 24;
                    ih.biSizeImage = image;
                    fwrite(&fh, sizeof(fh), 1, f);
                    fwrite(&ih, sizeof(ih), 1, f);
                    std::vector<unsigned char> line(row + pad, 0);
                    for (int y = (int)h - 1; y >= 0; --y)
                    {
                        const unsigned char* src =
                            static_cast<const unsigned char*>(lr.pBits) +
                            y * lr.Pitch;
                        for (UINT x = 0; x < w; ++x)
                            memcpy(&line[x * 3], src + x * 4, 3);
                        fwrite(line.data(), 1, line.size(), f);
                    }
                    fclose(f);
                    ++shots;
                    log("screenshot: saved %ls (%ux%u)", file, w, h);
                }
                cpu->UnlockRect();
            }
            else
                log("screenshot: capture failed");
            rt->Release();
            cpu->Release();
        }

        // Clip a segment (eye texture u, v) to its own eye's half of the
        // side-by-side target, u in 0..1. Overlay lines accept points a
        // little outside the view so edges stay drawn; a point close to the
        // eye projects far outside, and the line then reached into the
        // other eye's half as a warped mirror copy (user 2026-10-12: the
        // crosshair and the medipack outline near the face).
        bool clip_eye_segment(float a[2], float b[2])
        {
            float t0 = 0.0f, t1 = 1.0f;
            const float du = b[0] - a[0];
            const float p[2] = { -du, du };
            const float q[2] = { a[0] - 0.0f, 1.0f - a[0] };
            for (int i = 0; i < 2; ++i)
            {
                if (fabsf(p[i]) < 1.0e-9f)
                {
                    if (q[i] < 0.0f)
                        return false;
                    continue;
                }
                const float r = q[i] / p[i];
                if (p[i] < 0.0f)
                    t0 = fmaxf(t0, r);
                else
                    t1 = fminf(t1, r);
                if (t0 > t1)
                    return false;
            }
            const float a0 = a[0], a1 = a[1];
            const float dv = b[1] - a[1];
            a[0] = a0 + du * t0;  a[1] = a1 + dv * t0;
            b[0] = a0 + du * t1;  b[1] = a1 + dv * t1;
            return true;
        }

        void draw_hand_lines(IDirect3DSurface9* back,
                             const D3DSURFACE_DESC& desc,
                             const DebugLineVertex* lines, unsigned used,
                             bool blend = false)
        {
            if (!used || !g_device)
                return;
            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, blend);
                if (blend)
                {
                    g_device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,
                                             FALSE);
                    g_device->SetRenderState(D3DRS_SRCBLEND,
                                             D3DBLEND_SRCALPHA);
                    g_device->SetRenderState(D3DRS_DESTBLEND,
                                             D3DBLEND_INVSRCALPHA);
                    g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                }
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    g_device->DrawPrimitiveUP(D3DPT_LINELIST, used / 2,
                                             lines, sizeof(DebugLineVertex));
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        void draw_holster_debug(IDirect3DSurface9* back)
        {
            const VrHolsterZone& zone = tune_holster_zone();
            if (!zone.debug_draw || !config().gesture_controls ||
                !camera_first_person_active() || !stereo_same_frame_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float eye_width = desc.Width * 0.5f;
            DebugLineVertex lines[2 * 2 * 3 * 32 * 2]{};
            unsigned used = 0;
            const DWORD colours[4] = {
                0xFF40E8FFu, // ready: cyan
                0xFFFFD54Au, // hand inside: yellow
                0xFF5AFF66u, // reserved
                0xFFFF50E0u  // gun drawn: magenta
            };
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                for (int hand = 0; hand < 2; ++hand)
                {
                    const int state = vr_input_holster_visual_state(hand == 0);
                    const DWORD colour = colours[state >= 0 && state < 4
                        ? state : 0];
                    const float centre_x = hand == 0 ? zone.left_x :
                                                     zone.right_x;
                    const float centre_y = hand == 0 ? zone.left_y :
                                                     zone.right_y;
                    const float centre_z = hand == 0 ? zone.left_z :
                                                     zone.right_z;
                    // Three great-circle outlines show the exact ellipsoid
                    // tested by the gesture classifier, in metres.
                    for (int plane = 0; plane < 3; ++plane)
                        for (int step = 0; step < 32; ++step)
                        {
                            float points[2][3]{};
                            for (int end = 0; end < 2; ++end)
                            {
                                const float angle = 6.28318530718f *
                                    static_cast<float>(step + end) / 32.0f;
                                const float cs = cosf(angle), sn = sinf(angle);
                                points[end][0] = centre_x +
                                    (plane == 2 ? 0.0f : zone.radius_x * cs);
                                points[end][1] = centre_y +
                                    (plane == 0 ? 0.0f : zone.radius_y *
                                     (plane == 1 ? sn : cs));
                                points[end][2] = centre_z +
                                    (plane == 1 ? 0.0f : zone.radius_z * sn);
                            }
                            float uv[2][2]{};
                            if (!vr_project_body_point(eye, points[0][0],
                                    points[0][1], points[0][2], &uv[0][0],
                                    &uv[0][1]) ||
                                !vr_project_body_point(eye, points[1][0],
                                    points[1][1], points[1][2], &uv[1][0],
                                    &uv[1][1]))
                                continue;
                            for (int end = 0; end < 2; ++end)
                                lines[used++] = {
                                    eye_width * (eye_index + uv[end][0]),
                                    desc.Height * uv[end][1], 0.0f, 1.0f,
                                    colour
                                };
                        }
                }
            }
            if (!used)
                return;

            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    g_device->DrawPrimitiveUP(D3DPT_LINELIST, used / 2,
                                             lines, sizeof(DebugLineVertex));
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        void draw_hand_tuning_debug(IDirect3DSurface9* back)
        {
            if (!tune_hand_debug_enabled() ||
                !config().first_person_tracked_hands ||
                !camera_first_person_active() || !stereo_same_frame_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float eye_width = desc.Width * 0.5f;
            DebugLineVertex lines[128]{};
            unsigned used = 0;
            const auto line = [&](float x0, float y0, float x1, float y1,
                                  DWORD colour)
            {
                if (used + 2 > _countof(lines))
                    return;
                lines[used++] = { x0, y0, 0.0f, 1.0f, colour };
                lines[used++] = { x1, y1, 0.0f, 1.0f, colour };
            };
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                for (int hand = 0; hand < 2; ++hand)
                {
                    float right = 0.0f, up = 0.0f, forward = 0.0f;
                    if (!vr_controller_body_position(hand == 0,
                            &right, &up, &forward))
                        continue;
                    float u = 0.0f, v = 0.0f;
                    if (!vr_project_body_point(eye, right, up, forward,
                                               &u, &v) ||
                        u < 0.04f || u > 0.96f || v < 0.04f || v > 0.96f)
                        continue;
                    const float x = eye_width * (eye_index + u);
                    const float y = desc.Height * v;
                    const bool selected = (hand == 0) ==
                        tune_hand_debug_selected_left();
                    const DWORD colour = hand == 0 ? 0xFF55DFFFu : 0xFFFFB25Au;
                    const float arm = selected ? 15.0f : 10.0f;
                    line(x - arm, y, x + arm, y, colour);
                    line(x, y - arm, x, y + arm, colour);
                    if (!selected)
                        continue;
                    const float box = 22.0f;
                    const DWORD highlight = tune_hand_debug_rotation_mode()
                        ? 0xFFFF50E0u : 0xFFFFFF55u;
                    line(x - box, y - box, x + box, y - box, highlight);
                    line(x + box, y - box, x + box, y + box, highlight);
                    line(x + box, y + box, x - box, y + box, highlight);
                    line(x - box, y + box, x - box, y - box, highlight);
                    if (!tune_hand_debug_rotation_mode())
                        continue;
                    const DWORD axes[3] = {
                        0xFFFF5555u, 0xFF66FF66u, 0xFF6688FFu
                    };
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        float endpoint[3]{};
                        if (!vr_controller_body_axis_endpoint(hand == 0,
                                axis, 0.06f, &endpoint[0], &endpoint[1],
                                &endpoint[2]))
                            continue;
                        float au = 0.0f, av = 0.0f;
                        if (!vr_project_body_point(eye, endpoint[0],
                                endpoint[1], endpoint[2], &au, &av) ||
                            au < 0.0f || au > 1.0f ||
                            av < 0.0f || av > 1.0f)
                            continue;
                        line(x, y, eye_width * (eye_index + au),
                             desc.Height * av, axes[axis]);
                    }
                }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        void draw_handhold_debug(IDirect3DSurface9* back)
        {
            if (!tune_ledge_grab_debug_draw() ||
                !config().gesture_controls ||
                !camera_first_person_active() || !stereo_same_frame_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float eye_width = desc.Width * 0.5f;
            DebugLineVertex lines[2 * 12 * 2]{};
            unsigned used = 0;
            float corners[8][3]{};
            int state = 0;
            if (!camera_first_person_grab_box(corners, &state))
                return;
            const DWORD colour = state == 2 ? 0xFFFF50E0u :
                state == 1 ? 0xFFFFFF55u : 0xFF40E8FFu;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                float uv[8][2]{};
                bool visible[8]{};
                for (int corner = 0; corner < 8; ++corner)
                {
                    visible[corner] = vr_project_head_point(eye,
                        corners[corner][0], corners[corner][1],
                        corners[corner][2], &uv[corner][0],
                        &uv[corner][1]) && uv[corner][0] >= 0.0f &&
                        uv[corner][0] <= 1.0f &&
                        uv[corner][1] >= 0.0f &&
                        uv[corner][1] <= 1.0f;
                }
                // Corners differ by one bit along each box axis. Emit each
                // of the twelve edges once, in both stereo eye halves.
                for (int corner = 0; corner < 8; ++corner)
                    for (int bit = 1; bit <= 4; bit *= 2)
                    {
                        if (corner & bit)
                            continue;
                        const int other = corner | bit;
                        if (!visible[corner] || !visible[other])
                            continue;
                        lines[used++] = {
                            eye_width * (eye_index + uv[corner][0]),
                            desc.Height * uv[corner][1], 0.0f, 1.0f,
                            colour
                        };
                        lines[used++] = {
                            eye_width * (eye_index + uv[other][0]),
                            desc.Height * uv[other][1], 0.0f, 1.0f,
                            colour
                        };
                    }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        struct VignetteVertex
        {
            float x, y, z, rhw;
            DWORD colour;
        };

        // Comfort vignette: per eye, a soft black ring around the lens
        // centre (the projection of a far point straight ahead), clear
        // inside, fading over a band, opaque beyond. Strength 0..1 narrows
        // the clear area from beyond the view edge to ~45% of it.
        void draw_comfort_vignette(IDirect3DSurface9* back, float strength)
        {
            static unsigned reports = 0;
            static float peak = 0.0f;
            if (strength > peak + 0.25f && reports < 6)
            {
                ++reports;
                log("vignette: strength %.2f", strength);
            }
            peak = strength > peak ? strength : peak * 0.999f;
            if (strength < 0.01f || !g_device)
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const int kSteps = 48;
            static VignetteVertex tris[2 * kSteps * 12];
            unsigned used = 0;
            const float eye_w = desc.Width * 0.5f;
            const float eye_h = (float)desc.Height;
            const float s = fminf(1.0f, strength);
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                float uv[2] = { 0.5f, 0.5f };
                if (!vr_project_head_point(eye_index ? EyeRight : EyeLeft,
                                           0.0f, 0.0f, 100000.0f,
                                           &uv[0], &uv[1]))
                    uv[0] = uv[1] = 0.5f;
                const float cx = eye_w * (eye_index + uv[0]);
                const float cy = eye_h * uv[1];
                // Radii in eye-image heights. The lens shows roughly a disc
                // of radius 0.5 around the centre; the first build's radii
                // (0.95 - 0.5s) sat almost wholly outside it and were not
                // visible (headset test). Clear radius 0.50 -> 0.17 at full
                // strength, fading to black over 0.14.
                const float inner = (0.50f - 0.33f * s) * eye_h;
                const float outer = inner + 0.14f * eye_h;
                const float far_r = 2.0f * (eye_w > eye_h ? eye_w : eye_h);
                const DWORD clear = 0x00000000u;
                const DWORD black = (DWORD)(255.0f * fminf(1.0f, 0.4f + s))
                                    << 24;
                for (int i = 0; i < kSteps; ++i)
                {
                    const float a0 = 6.28318531f * i / kSteps;
                    const float a1 = 6.28318531f * (i + 1) / kSteps;
                    const float c0 = cosf(a0), s0 = sinf(a0);
                    const float c1 = cosf(a1), s1 = sinf(a1);
                    auto v = [&](float r, float c, float sn, DWORD col) {
                        return VignetteVertex{ cx + r * c, cy + r * sn, 0.0f,
                                               1.0f, col };
                    };
                    // Fade band.
                    tris[used++] = v(inner, c0, s0, clear);
                    tris[used++] = v(outer, c0, s0, black);
                    tris[used++] = v(outer, c1, s1, black);
                    tris[used++] = v(inner, c0, s0, clear);
                    tris[used++] = v(outer, c1, s1, black);
                    tris[used++] = v(inner, c1, s1, clear);
                    // Opaque outside, clipped to this eye by the scissor.
                    tris[used++] = v(outer, c0, s0, black);
                    tris[used++] = v(far_r, c0, s0, black);
                    tris[used++] = v(far_r, c1, s1, black);
                    tris[used++] = v(outer, c0, s0, black);
                    tris[used++] = v(far_r, c1, s1, black);
                    tris[used++] = v(outer, c1, s1, black);
                }
            }
            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    const unsigned per_eye = used / 2;
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        const RECT scissor = {
                            (LONG)(eye_w * eye_index), 0,
                            (LONG)(eye_w * (eye_index + 1)),
                            (LONG)desc.Height };
                        g_device->SetScissorRect(&scissor);
                        g_device->DrawPrimitiveUP(
                            D3DPT_TRIANGLELIST, per_eye / 3,
                            tris + per_eye * eye_index,
                            sizeof(VignetteVertex));
                    }
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        // Picture: brightness and contrast on the finished frame (user
        // 2026-10-14: "a little washed out"). The game's own sliders work
        // through the device gamma ramp, which Windows only applies to a
        // fullscreen display -- never to a window, and never to the image
        // that goes to the headset -- so the ramp it sets is caught
        // (vr_submit_set_game_ramp) and applied here, with [vr]
        // picture_brightness / picture_contrast on top.
        //
        // No shader: out = c * (in - 0.5) + 0.5 + b is c * in + k, done
        // with two full-screen quads and fixed-function blending -- a
        // multiply (src = c/2 and dest*src + src*dest, so up to 2x) and an
        // add or subtract of k. The order avoids clipping highlights: a
        // brightening contrast subtracts first and then multiplies.
        float g_ramp_c = 1.0f, g_ramp_k = 0.0f;
        bool g_ramp_seen = false;

        void picture_pass(D3DBLENDOP op, D3DBLEND src, D3DBLEND dest,
                          float value, UINT width, UINT height)
        {
            const float v = value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
            const DWORD level = (DWORD)(v * 255.0f + 0.5f);
            const DWORD colour = 0xFF000000u | (level << 16) | (level << 8) |
                                 level;
            const float w = (float)width, h = (float)height;
            const VignetteVertex quad[4] = {
                { -0.5f, -0.5f, 0.0f, 1.0f, colour },
                { w - 0.5f, -0.5f, 0.0f, 1.0f, colour },
                { -0.5f, h - 0.5f, 0.0f, 1.0f, colour },
                { w - 0.5f, h - 0.5f, 0.0f, 1.0f, colour } };
            g_device->SetRenderState(D3DRS_BLENDOP, op);
            g_device->SetRenderState(D3DRS_SRCBLEND, src);
            g_device->SetRenderState(D3DRS_DESTBLEND, dest);
            g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad,
                                      sizeof(VignetteVertex));
        }

        void draw_picture_adjust(IDirect3DSurface9* back)
        {
            if (!g_device || !back)
                return;
            // The game's ramp first, then the mod's settings.
            const bool game = config().picture_follow_game && g_ramp_seen;
            const float cg = game ? g_ramp_c : 1.0f;
            const float kg = game ? g_ramp_k : 0.0f;
            const float cu = config().picture_contrast;
            const float bu = config().picture_brightness;
            float c = cu * cg;
            const float k = cu * (kg - 0.5f) + 0.5f + bu;
            if (!(c > 0.0f) || !std::isfinite(c) || !std::isfinite(k))
                return;
            c = fminf(c, 2.0f);
            if (fabsf(c - 1.0f) < 0.004f && fabsf(k) < 0.002f)
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || !desc.Width || !desc.Height)
                return;
            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,
                                         FALSE);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_FLAT);
                // Colour only; whatever is in alpha is left alone.
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE,
                    D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                    D3DCOLORWRITEENABLE_BLUE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    const auto multiply = [&](float factor)
                    {
                        if (fabsf(factor - 1.0f) >= 0.004f)
                            picture_pass(D3DBLENDOP_ADD, D3DBLEND_DESTCOLOR,
                                         D3DBLEND_SRCCOLOR, 0.5f * factor,
                                         desc.Width, desc.Height);
                    };
                    const auto offset = [&](float amount)
                    {
                        if (amount >= 0.002f)
                            picture_pass(D3DBLENDOP_ADD, D3DBLEND_ONE,
                                         D3DBLEND_ONE, amount, desc.Width,
                                         desc.Height);
                        else if (amount <= -0.002f)
                            picture_pass(D3DBLENDOP_REVSUBTRACT,
                                         D3DBLEND_ONE, D3DBLEND_ONE, -amount,
                                         desc.Width, desc.Height);
                    };
                    if (k < 0.0f)
                    {
                        offset(k / c);      // (in + k/c) * c
                        multiply(c);
                    }
                    else
                    {
                        multiply(c);
                        offset(k);
                    }
                    g_device->EndScene();
                }
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("picture: contrast %.2f, offset %+.3f (game ramp %s, "
                        "trlvr.ini brightness %+.2f contrast %.2f)", c, k,
                        game ? "used" : g_ramp_seen ? "ignored" : "not set",
                        bu, cu);
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        // Secure-grip badge: a solid yellow disc with a fist emoji, drawn
        // once into a texture with Direct2D/DirectWrite (colour glyphs; both
        // DLLs loaded at runtime, nothing linked).
        IDirect3DTexture9* g_badge = nullptr;
        bool g_badge_tried = false;
        const UINT kBadgeSize = 128;

        // A round icon: a filled disc with a rim and a glyph (colour emoji
        // where the font has one, else drawn in the ink colour).
        IDirect3DTexture9* make_icon_texture(const wchar_t* glyph,
                                             D2D1_COLOR_F fill_colour,
                                             D2D1_COLOR_F rim_colour,
                                             D2D1_COLOR_F ink_colour,
                                             const char* what)
        {
            if (!g_device || !glyph)
                return nullptr;
            typedef HRESULT(WINAPI* PFN_D2D1CreateFactory)(
                D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*,
                void**);
            typedef HRESULT(WINAPI* PFN_DWriteCreateFactory)(
                DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
            HMODULE d2d = LoadLibraryW(L"d2d1.dll");
            HMODULE dw = LoadLibraryW(L"dwrite.dll");
            HMODULE gdi = LoadLibraryW(L"gdi32.dll");
            auto create_d2d = d2d ? reinterpret_cast<PFN_D2D1CreateFactory>(
                GetProcAddress(d2d, "D2D1CreateFactory")) : nullptr;
            auto create_dw = dw ? reinterpret_cast<PFN_DWriteCreateFactory>(
                GetProcAddress(dw, "DWriteCreateFactory")) : nullptr;
            typedef HBITMAP(WINAPI* PFN_CreateDIBSection)(HDC,
                const BITMAPINFO*, UINT, void**, HANDLE, DWORD);
            typedef HDC(WINAPI* PFN_CreateCompatibleDC)(HDC);
            typedef HGDIOBJ(WINAPI* PFN_SelectObject)(HDC, HGDIOBJ);
            typedef BOOL(WINAPI* PFN_DeleteObject)(HGDIOBJ);
            typedef BOOL(WINAPI* PFN_DeleteDC)(HDC);
            auto create_dib = gdi ? reinterpret_cast<PFN_CreateDIBSection>(
                GetProcAddress(gdi, "CreateDIBSection")) : nullptr;
            auto create_dc = gdi ? reinterpret_cast<PFN_CreateCompatibleDC>(
                GetProcAddress(gdi, "CreateCompatibleDC")) : nullptr;
            auto select = gdi ? reinterpret_cast<PFN_SelectObject>(
                GetProcAddress(gdi, "SelectObject")) : nullptr;
            auto delete_object = gdi ? reinterpret_cast<PFN_DeleteObject>(
                GetProcAddress(gdi, "DeleteObject")) : nullptr;
            auto delete_dc = gdi ? reinterpret_cast<PFN_DeleteDC>(
                GetProcAddress(gdi, "DeleteDC")) : nullptr;
            if (!create_d2d || !create_dw || !create_dib || !create_dc ||
                !select || !delete_object || !delete_dc)
            {
                log("icons: Direct2D/DirectWrite unavailable (%s)", what);
                return nullptr;
            }
            const UINT n = kBadgeSize;
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = (LONG)n;
            info.bmiHeader.biHeight = -(LONG)n; // top-down
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HDC dc = create_dc(nullptr);
            HBITMAP dib = dc ? create_dib(dc, &info, DIB_RGB_COLORS, &bits,
                                          nullptr, 0) : nullptr;
            HGDIOBJ old = dib ? select(dc, dib) : nullptr;
            ID2D1Factory* factory = nullptr;
            IDWriteFactory* write = nullptr;
            ID2D1DCRenderTarget* target = nullptr;
            IDWriteTextFormat* format = nullptr;
            ID2D1SolidColorBrush* yellow = nullptr;
            ID2D1SolidColorBrush* rim = nullptr;
            ID2D1SolidColorBrush* ink = nullptr;
            bool drawn = false;
            if (bits &&
                SUCCEEDED(create_d2d(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                    __uuidof(ID2D1Factory), nullptr,
                    reinterpret_cast<void**>(&factory))) &&
                SUCCEEDED(create_dw(DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(&write))))
            {
                const D2D1_RENDER_TARGET_PROPERTIES props =
                    D2D1::RenderTargetProperties(
                        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                          D2D1_ALPHA_MODE_PREMULTIPLIED));
                const RECT rect = { 0, 0, (LONG)n, (LONG)n };
                if (SUCCEEDED(factory->CreateDCRenderTarget(&props,
                                                            &target)) &&
                    SUCCEEDED(target->BindDC(dc, &rect)) &&
                    SUCCEEDED(write->CreateTextFormat(L"Segoe UI Emoji",
                        nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                        n * 0.50f, L"", &format)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        fill_colour, &yellow)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        rim_colour, &rim)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        ink_colour, &ink)))
                {
                    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    format->SetParagraphAlignment(
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    const float c = n * 0.5f;
                    target->BeginDraw();
                    target->Clear(D2D1::ColorF(0, 0, 0, 0));
                    if (wcscmp(glyph, L"GRIP") == 0)
                    {
                        // A yellow pill with GRIP in dark letters across
                        // the middle of the square texture.
                        const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                            D2D1::RectF(6.0f, c - n * 0.19f, n - 6.0f,
                                        c + n * 0.19f),
                            n * 0.19f, n * 0.19f);
                        target->FillRoundedRectangle(pill, yellow);
                        target->DrawRoundedRectangle(pill, rim, 5.0f);
                        target->SetTransform(D2D1::Matrix3x2F::Scale(
                            0.52f, 0.52f, D2D1::Point2F(c, c)));
                        target->DrawText(glyph, 4, format,
                            D2D1::RectF(-(float)n, 0.0f, 2.0f * n,
                                        (float)n), ink);
                        target->SetTransform(D2D1::Matrix3x2F::Identity());
                    }
                    else if (glyph[0] == L' ' && !glyph[1])
                    {
                        const D2D1_ROUNDED_RECT tile = D2D1::RoundedRect(
                            D2D1::RectF(6.0f, 6.0f, n - 6.0f, n - 6.0f),
                            n * 0.16f, n * 0.16f);
                        target->FillRoundedRectangle(tile, yellow);
                        target->DrawRoundedRectangle(tile, rim, 5.0f);
                    }
                    else if (!glyph[0])
                    {
                        // A handle: three rounded horizontal bars, outlined.
                        for (int bar = -1; bar <= 1; ++bar)
                        {
                            const float y = c + bar * n * 0.24f;
                            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                                D2D1::RectF(n * 0.14f, y - n * 0.07f,
                                            n * 0.86f, y + n * 0.07f),
                                n * 0.06f, n * 0.06f);
                            target->FillRoundedRectangle(rr, ink);
                            target->DrawRoundedRectangle(rr, rim, 4.0f);
                        }
                    }
                    else
                    {
                        const D2D1_ELLIPSE disc = D2D1::Ellipse(
                            D2D1::Point2F(c, c), c - 4.0f, c - 4.0f);
                        target->FillEllipse(disc, yellow);
                        target->DrawEllipse(disc, rim, 5.0f);
                        // Colour glyph where supported (Windows 8.1+);
                        // the ink brush is the monochrome fallback.
                        target->DrawText(glyph, (UINT32)wcslen(glyph),
                            format, D2D1::RectF(0.0f, n * 0.04f, (float)n,
                                                (float)n),
                            ink, static_cast<D2D1_DRAW_TEXT_OPTIONS>(4));
                    }
                    drawn = SUCCEEDED(target->EndDraw());
                }
            }
            if (ink) ink->Release();
            if (rim) rim->Release();
            if (yellow) yellow->Release();
            if (format) format->Release();
            if (target) target->Release();
            if (write) write->Release();
            if (factory) factory->Release();
            IDirect3DTexture9* texture = nullptr;
            if (drawn && SUCCEEDED(g_device->CreateTexture(n, n, 1, 0,
                    D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
            {
                D3DLOCKED_RECT locked{};
                if (SUCCEEDED(texture->LockRect(0, &locked, nullptr, 0)))
                {
                    for (UINT y = 0; y < n; ++y)
                        memcpy(static_cast<unsigned char*>(locked.pBits) +
                                   y * locked.Pitch,
                               static_cast<unsigned char*>(bits) + y * n * 4,
                               n * 4);
                    texture->UnlockRect(0);
                }
                else
                {
                    texture->Release();
                    texture = nullptr;
                }
            }
            if (old)
                select(dc, old);
            if (dib)
                delete_object(dib);
            if (dc)
                delete_dc(dc);
            log("icons: %s texture %s", what, texture ? "ready" : "failed");
            return texture;
        }

        IDirect3DTexture9* grab_badge_texture()
        {
            if (g_badge || g_badge_tried || !g_device)
                return g_badge;
            g_badge_tried = true;
            g_badge = make_icon_texture(L"GRIP",
                D2D1::ColorF(1.0f, 0.82f, 0.10f),
                D2D1::ColorF(0.55f, 0.36f, 0.0f),
                D2D1::ColorF(0.12f, 0.08f, 0.0f), "grip pill");
            return g_badge;
        }

        inline float eye_width_px(float eye_w, int eye_index, float u)
        {
            return eye_w * (eye_index + u);
        }

        struct BadgeVertex
        {
            float x, y, z, rhw;
            DWORD colour;
            float u, v;
        };

        // While a precarious one-hand catch waits for a grab: a yellow
        // GRIP pill, replacing the retail prompt (hidden in camera_head).
        // It used to sit on the grab zone, which moves a lot in that
        // moment; now it is fixed in the view (user 2026-10-06): 60% up the
        // screen for a ledge, 85% for a swing bar, 1 m ahead.
        void draw_secure_grab_badge(IDirect3DSurface9* back)
        {
            float zone[3]{};
            if (!g_device || !stereo_same_frame_active() ||
                !camera_first_person_secure_grab_point(zone))
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale();
            if (!(metre > 0.0f))
                return;
            static LARGE_INTEGER frequency{};
            if (!frequency.QuadPart)
                QueryPerformanceFrequency(&frequency);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double t = frequency.QuadPart
                ? (double)now.QuadPart / (double)frequency.QuadPart : 0.0;
            // 1.6 pulses a second in brightness only (alpha 0.7..1); the
            // pill is about 17 cm wide at 1 m.
            const float wave = 0.5f + 0.5f * (float)sin(t * 6.2831853 * 1.6);
            const float radius = 0.09f * metre;
            const DWORD alpha = (DWORD)(255.0f * (0.70f + 0.30f * wave));
            // Fraction of the view height from the top: 0.40 is 60% up.
            const float from_top =
                camera_first_person_bar_hanging() ? 0.15f : 0.40f;
            const EyeInfo& lens = vr_eye(EyeLeft);
            // OpenVR's raw "bottom" is the up edge (vr_math notes); engine
            // head space is y-down.
            const float up_tangent = lens.tan_bottom -
                from_top * (lens.tan_bottom - lens.tan_top);
            const float depth = 1.0f * metre;
            const float centre[3] = { 0.0f, -up_tangent * depth, depth };
            IDirect3DTexture9* texture = grab_badge_texture();
            // Premultiplied: the diffuse scales colour and alpha together.
            const DWORD shade = texture
                ? (alpha << 24) | (alpha << 16) | (alpha << 8) | alpha
                : (alpha << 24) | ((DWORD)(alpha * 1.0f) << 16) |
                  ((DWORD)(alpha * 0.82f) << 8) | (DWORD)(alpha * 0.10f);
            const float eye_w = desc.Width * 0.5f;
            BadgeVertex quads[2][4]{};
            bool visible[2]{};
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                // Billboard in the head frame: corners offset along X
                // (right) and Y (down) at the zone's depth.
                const float corner[4][2] = {
                    { -1.0f, -1.0f }, { 1.0f, -1.0f },
                    { -1.0f, 1.0f }, { 1.0f, 1.0f } };
                bool ok = true;
                for (int k = 0; k < 4 && ok; ++k)
                {
                    float u = 0.0f, v = 0.0f;
                    ok = vr_project_head_point(eye,
                        centre[0] + corner[k][0] * radius,
                        centre[1] + corner[k][1] * radius, centre[2],
                        &u, &v) && u > -1.0f && u < 2.0f && v > -1.0f &&
                        v < 2.0f;
                    quads[eye_index][k] = { eye_w * (eye_index + u),
                        desc.Height * v, 0.0f, 1.0f, shade,
                        corner[k][0] > 0.0f ? 1.0f : 0.0f,
                        corner[k][1] > 0.0f ? 1.0f : 0.0f };
                }
                visible[eye_index] = ok;
            }
            if (!visible[0] && !visible[1])
                return;
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("grab badge: GRIP pill shown %.0f%% up the view",
                    100.0f * (1.0f - from_top));
            }
            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, texture);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE |
                                 D3DFVF_TEX1);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
                g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MAGFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MIPFILTER,
                                          D3DTEXF_NONE);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSU,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSV,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
                const DWORD op = texture ? D3DTOP_MODULATE
                                         : D3DTOP_SELECTARG2;
                g_device->SetTextureStageState(0, D3DTSS_COLOROP, op);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP, op);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
                g_device->SetTextureStageState(0,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        if (!visible[eye_index])
                            continue;
                        const RECT scissor = {
                            (LONG)(eye_w * eye_index), 0,
                            (LONG)(eye_w * (eye_index + 1)),
                            (LONG)desc.Height };
                        g_device->SetScissorRect(&scissor);
                        g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2,
                            quads[eye_index], sizeof(BadgeVertex));
                    }
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        // Third-person gear cross: four round icons in a d-pad layout,
        // fixed to the body in front of the waist (vr_input owns the layout
        // and the grabbing). Head-facing billboards in each eye, joined by
        // thin spokes to the centre.
        IDirect3DTexture9* g_gear_icons[4] = {};
        IDirect3DTexture9* g_gear_handle = nullptr;
        // Rounded tile behind a game icon (the retail cross shows white
        // icons on rounded squares).
        IDirect3DTexture9* g_gear_tile = nullptr;
        // Cross item -> hud_gear_icon index (up medipack, right binoculars,
        // down weapon switch, left flashlight).
        const int kGearGameIcon[4] = { 0, 1, 2, 3 };

        // Personal light charge 0..1 from the retail HUD's game value 0x44
        // (Hud::draw 0x00454559: GEAR_Query(PlayerData+0x428, 0x12B); the
        // game warns at <= 10, so 100 is taken as full). -1 when Lara has
        // no light.
        float personal_light_charge()
        {
            __try
            {
                const unsigned char* player =
                    *reinterpret_cast<unsigned char* const*>(0x0111713C);
                if (!player ||
                    !*reinterpret_cast<void* const*>(player + 0x428))
                    return -1.0f;
                const float v = *reinterpret_cast<const float*>(
                    0x00F147D0 + 0x44 * 8);
                if (!std::isfinite(v))
                    return -1.0f;
                static float reported = -1000.0f;
                if (fabsf(v - reported) >= 10.0f)
                {
                    reported = v;
                    log("gear cross: personal light charge value %.1f", v);
                }
                return v <= 0.0f ? 0.0f : v >= 100.0f ? 1.0f : v / 100.0f;
            }
            __except(EXCEPTION_EXECUTE_HANDLER)
            {
                return -1.0f;
            }
        }
        bool g_gear_icons_tried = false;

        // Cutscene theatre: the black box round the player with the window
        // cut out (vr_theatre_surround), drawn once per frame with the
        // fixed-function pipeline so it is clipped properly in 3D -- it
        // surrounds the player, so parts are always behind the eye. Into
        // the scene target as it stands (target null) or the back buffer.
        bool g_theatre_drawn = false;

        struct SurroundVertex
        {
            float x, y, z;
            DWORD colour;
        };

        void draw_theatre_surround(IDirect3DSurface9* target)
        {
            if (g_theatre_drawn || !g_device || !stereo_same_frame_active())
                return;
            static float points[96][3];
            static unsigned colours[96];
            float alpha = 1.0f;
            const unsigned count = vr_theatre_surround(points, colours, 96,
                                                       &alpha);
            if (!count)
                return;
            g_theatre_drawn = true;
            IDirect3DSurface9* surface = target;
            if (!surface &&
                (FAILED(g_device->GetRenderTarget(0, &surface)) || !surface))
                return;
            D3DSURFACE_DESC desc{};
            const bool sized = SUCCEEDED(surface->GetDesc(&desc)) &&
                desc.Width >= 2 && desc.Height &&
                (!stereo_eye_width() ||
                 (desc.Width == 2 * stereo_eye_width() &&
                  desc.Height == stereo_eye_height()));
            if (!sized)
            {
                if (!target)
                    surface->Release();
                g_theatre_drawn = false;   // try again at Present
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("theatre: surround waited for the eye target "
                        "(%ux%u)", desc.Width, desc.Height);
                }
                return;
            }
            static SurroundVertex vertices[64];
            const DWORD fade = (DWORD)(alpha * 255.0f) << 24;
            for (unsigned i = 0; i < count; ++i)
                vertices[i] = { points[i][0], points[i][1], points[i][2],
                                fade | (colours[i] & 0xFFFFFFu) };
            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (SUCCEEDED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) &&
                state)
            {
                state->Capture();
                g_device->GetViewport(&old_viewport);
                if (target)
                {
                    g_device->GetRenderTarget(0, &old_target);
                    g_device->SetRenderTarget(0, target);
                }
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, nullptr);
                g_device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
                // In the frame (the scene's depth-stencil still bound): the
                // dark room skips the pixels the controller hands marked
                // (proxy_device, kTheatreHandStencil), so they show over it
                // (user 2026-10-10: hands vanished in the black).
                IDirect3DSurface9* depth_surface = nullptr;
                D3DSURFACE_DESC depth_desc{};
                const bool hand_stencil = !target &&
                    SUCCEEDED(g_device->GetDepthStencilSurface(
                        &depth_surface)) && depth_surface &&
                    SUCCEEDED(depth_surface->GetDesc(&depth_desc)) &&
                    (depth_desc.Format == D3DFMT_D24S8 ||
                     depth_desc.Format == D3DFMT_D24FS8 ||
                     depth_desc.Format == D3DFMT_D24X4S4 ||
                     depth_desc.Format == D3DFMT_D15S1);
                if (depth_surface)
                    depth_surface->Release();
                static bool stencil_reported = false;
                if (!stencil_reported && !target)
                {
                    stencil_reported = true;
                    log("theatre: depth buffer format %d -- %s",
                        (int)depth_desc.Format, hand_stencil
                        ? "hands kept over the dark room by stencil"
                        : "no stencil, hands stay inside the window");
                }
                // In the frame the dark room also seals the depth buffer:
                // it writes the nearest depth, so world geometry drawn after
                // it (late effects, user screenshot 2026-10-10: rock and
                // spray below the window) fails its own depth test there.
                // The HUD draws without depth and stays on top.
                const bool depth_seal = !target && depth_desc.Width > 0;
                g_device->SetRenderState(D3DRS_ZENABLE,
                                         depth_seal ? TRUE : FALSE);
                g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE,
                                         depth_seal ? TRUE : FALSE);
                g_device->SetRenderState(D3DRS_STENCILENABLE,
                                         hand_stencil ? TRUE : FALSE);
                g_device->SetRenderState(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF,
                                         kTheatreHandStencil);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
                g_device->SetRenderState(D3DRS_STENCILPASS,
                                         D3DSTENCILOP_KEEP);
                g_device->SetRenderState(D3DRS_STENCILFAIL,
                                         D3DSTENCILOP_KEEP);
                g_device->SetRenderState(D3DRS_STENCILZFAIL,
                                         D3DSTENCILOP_KEEP);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
                g_device->SetRenderState(D3DRS_CLIPPING, TRUE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0F);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                D3DMATRIX identity{};
                identity._11 = identity._22 = identity._33 =
                    identity._44 = 1.0f;
                g_device->SetTransform(D3DTS_WORLD, &identity);
                g_device->SetTransform(D3DTS_VIEW, &identity);
                const bool began = SUCCEEDED(g_device->BeginScene());
                const DWORD eye_width = desc.Width / 2;
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    D3DMATRIX clip{};
                    if (!vr_head_clip_matrix(eye_index ? EyeRight : EyeLeft,
                                             clip.m))
                        continue;
                    const D3DVIEWPORT9 viewport = {
                        eye_width * eye_index, 0, eye_width, desc.Height,
                        0.0f, depth_seal ? 0.0f : 1.0f };
                    g_device->SetViewport(&viewport);
                    g_device->SetTransform(D3DTS_PROJECTION, &clip);
                    g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, count / 3,
                                              vertices,
                                              sizeof(SurroundVertex));
                }
                // The hand mark is cleared again (only its bit) for the
                // next frame: a full-target quad, no colour, stencil only.
                if (hand_stencil)
                {
                    struct ClearVertex { float x, y, z, rhw; };
                    const float w = (float)desc.Width, h = (float)desc.Height;
                    const ClearVertex quad[4] = {
                        { -0.5f, -0.5f, 0.0f, 1.0f },
                        { w - 0.5f, -0.5f, 0.0f, 1.0f },
                        { -0.5f, h - 0.5f, 0.0f, 1.0f },
                        { w - 0.5f, h - 0.5f, 0.0f, 1.0f } };
                    const D3DVIEWPORT9 whole = { 0, 0, desc.Width,
                                                 desc.Height, 0.0f, 1.0f };
                    g_device->SetViewport(&whole);
                    g_device->SetFVF(D3DFVF_XYZRHW);
                    g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                    g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                    g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
                    g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
                    // Only the pixels holding exactly the hand value go
                    // back to zero; the game's own stencil is left alone.
                    g_device->SetRenderState(D3DRS_STENCILFUNC,
                                             D3DCMP_EQUAL);
                    g_device->SetRenderState(D3DRS_STENCILREF,
                                             kTheatreHandStencil);
                    g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                    g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
                    g_device->SetRenderState(D3DRS_STENCILPASS,
                                             D3DSTENCILOP_ZERO);
                    g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad,
                                              sizeof(ClearVertex));
                }
                if (began)
                    g_device->EndScene();
                if (old_target)
                {
                    g_device->SetRenderTarget(0, old_target);
                    old_target->Release();
                }
                state->Apply();
                g_device->SetViewport(&old_viewport);
                state->Release();
            }
            if (!target)
                surface->Release();
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("theatre: surround drawn (%u triangles, %s)", count / 3,
                    target ? "at Present" : "before the interface");
            }
        }

        // Board-mode diorama: the box's facing openings are marked in the
        // stencil (kTheatreHandStencil + 1, never over a hand's mark), then
        // a full-target dark quad covers everything but the marks (eye
        // outside the box) or only the marks (eye inside: the openings look
        // back out at the room). It seals the depth like the theatre's dark
        // room, then the marks are cleared. Needs the scene's stencil; once
        // per frame, before the interface.
        bool g_diorama_drawn = false;

        // The round table's base plate (from Anniversary; the user's own
        // Meshy model "Ancient Adventurer's Tray"): the fourth model beside
        // the pouch items, its centre disc radius 1 and top at 0, z up
        // (tools\base_plate_convert.py); lit once from above into the
        // vertex colour. base_plate_ready binds its buffers and texture.
        struct PlateVertex
        {
            float x, y, z;
            DWORD colour;
            float u, v;
        };
        bool base_plate_ready(unsigned* vertex_count, unsigned* triangles);
        // Binds its buffers; again before every draw, as any *UP draw in
        // between leaves stream 0 and the indices unset (Anniversary
        // 2026-12-15: the plate covered no pixels at all).
        void base_plate_bind();
        // The hole's mask (alpha 0 inside a circle of radius 0.25 about
        // the texture's centre) and a top-facing triangle of the plate
        // (model space) to tell which way its front faces wind on screen.
        IDirect3DTexture9* base_plate_mask();
        // A handle's glow mask: alpha where 1.25..1.65 disc radii out and
        // within 35 degrees of +u (the texture spans +-2 disc radii).
        IDirect3DTexture9* base_plate_glow_mask();
        const float (*base_plate_top())[3];
        // A stencil value that the dark's test (kRoundBase, mask 0x83)
        // shares but the world inside (base +-1) and the hands do not.
        const unsigned kRoundPlate = 0x82;

        // The main menu's floor (user 2026-12-24): the ruins platform under
        // the player, over the finished title scene and under the menu,
        // once per frame before the first interface draw.
        bool g_platform_drawn = false;
        bool platform_ready(unsigned* vertex_count, unsigned* triangles);
        void platform_bind();
        void platform_release();

        // The surfaces the preview Lara was marked on this frame.
        IDirect3DSurface9* g_model_marked_target = nullptr;
        IDirect3DSurface9* g_model_marked_depth = nullptr;
        void menu_model_marks_release()
        {
            if (g_model_marked_target)
                g_model_marked_target->Release();
            if (g_model_marked_depth)
                g_model_marked_depth->Release();
            g_model_marked_target = g_model_marked_depth = nullptr;
        }

        // End of the frame, the menu is drawn: the marks are wiped.
        void menu_model_marks_clear()
        {
            if (!g_model_marked_depth)
                return;
            IDirect3DSurface9* target = nullptr;
            IDirect3DSurface9* depth = nullptr;
            D3DVIEWPORT9 viewport{};
            D3DSURFACE_DESC desc{};
            g_device->GetViewport(&viewport);
            g_device->GetRenderTarget(0, &target);
            g_device->GetDepthStencilSurface(&depth);
            if (target &&
                SUCCEEDED(g_model_marked_target->GetDesc(&desc)) &&
                SUCCEEDED(g_device->SetRenderTarget(0, g_model_marked_target)))
            {
                g_device->SetDepthStencilSurface(g_model_marked_depth);
                const D3DVIEWPORT9 whole = { 0, 0, desc.Width, desc.Height,
                                             0.0f, 1.0f };
                g_device->SetViewport(&whole);
                DWORD scissor = FALSE;
                g_device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                const HRESULT hr = g_device->Clear(0, nullptr,
                    D3DCLEAR_STENCIL, 0, 1.0f, 0);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor);
                g_device->SetRenderTarget(0, target);
                g_device->SetDepthStencilSurface(depth);
                g_device->SetViewport(&viewport);
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("menu: preview model kept in front of the menu "
                        "(%ux%u, marks cleared 0x%08lX)", desc.Width,
                        desc.Height, hr);
                }
            }
            if (target)
                target->Release();
            if (depth)
                depth->Release();
            menu_model_marks_release();
        }

        void draw_menu_platform()
        {
            if (g_platform_drawn || !g_device || !stereo_same_frame_active() ||
                !vr_menu_platform_active())
                return;
            IDirect3DSurface9* surface = nullptr;
            if (FAILED(g_device->GetRenderTarget(0, &surface)) || !surface)
                return;
            D3DSURFACE_DESC desc{};
            const bool sized = SUCCEEDED(surface->GetDesc(&desc)) &&
                desc.Width >= 2 && desc.Height &&
                (!stereo_eye_width() ||
                 (desc.Width == 2 * stereo_eye_width() &&
                  desc.Height == stereo_eye_height()));
            surface->Release();
            IDirect3DSurface9* depth = nullptr;
            D3DSURFACE_DESC depth_desc{};
            const bool has_depth =
                SUCCEEDED(g_device->GetDepthStencilSurface(&depth)) && depth &&
                SUCCEEDED(depth->GetDesc(&depth_desc));
            const bool stencil = depth_desc.Format == D3DFMT_D24S8 ||
                                 depth_desc.Format == D3DFMT_D24FS8 ||
                                 depth_desc.Format == D3DFMT_D24X4S4 ||
                                 depth_desc.Format == D3DFMT_D15S1;
            if (depth)
                depth->Release();
            if (!sized || !has_depth)
            {
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("menu: platform waiting for the eye target with a "
                        "depth buffer (%ux%u)", desc.Width, desc.Height);
                }
                return;
            }
            g_platform_drawn = true;
            D3DMATRIX clip[2]{};
            unsigned vertices = 0, triangles = 0;
            if (!vr_menu_platform_clip(EyeLeft, clip[0].m) ||
                !vr_menu_platform_clip(EyeRight, clip[1].m) ||
                !platform_ready(&vertices, &triangles))
                return;
            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            D3DVIEWPORT9 old_viewport{};
            g_device->GetViewport(&old_viewport);
            const bool began = SUCCEEDED(g_device->BeginScene());
            float min_z = 0.0f, max_z = 1.0f;
            if (!vr_world_viewport_depth(&min_z, &max_z) || !(max_z > min_z))
            {
                min_z = 0.0f;
                max_z = 1.0f;
            }
            g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            if (!config().menu_platform_scenery)
            {
                // Over the scenery: only its own parts hide each other.
                const D3DVIEWPORT9 whole = { 0, 0, desc.Width, desc.Height,
                                             0.0f, 1.0f };
                g_device->SetViewport(&whole);
                g_device->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
            }
            D3DMATRIX identity{};
            identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
            g_device->SetVertexShader(nullptr);
            g_device->SetPixelShader(nullptr);
            g_device->SetTransform(D3DTS_WORLD, &identity);
            g_device->SetTransform(D3DTS_VIEW, &identity);
            const struct { D3DRENDERSTATETYPE name; DWORD value; } states[] = {
                { D3DRS_LIGHTING, FALSE }, { D3DRS_FOGENABLE, FALSE },
                { D3DRS_ALPHATESTENABLE, FALSE },
                { D3DRS_ALPHABLENDENABLE, FALSE },
                { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_CLIPPING, TRUE },
                { D3DRS_CULLMODE, D3DCULL_NONE },
                { D3DRS_SRGBWRITEENABLE, FALSE },
                // Never over Lara, whose pixels proxy_device marked.
                { D3DRS_STENCILENABLE, DWORD(stencil ? TRUE : FALSE) },
                { D3DRS_TWOSIDEDSTENCILMODE, FALSE },
                { D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL },
                { D3DRS_STENCILREF, kTheatreHandStencil },
                // Nor over the preview's (kMenuModelStencil).
                { D3DRS_STENCILMASK, 0x7F }, { D3DRS_STENCILWRITEMASK, 0 },
                { D3DRS_DEPTHBIAS, 0 }, { D3DRS_SLOPESCALEDEPTHBIAS, 0 },
                { D3DRS_COLORWRITEENABLE, 0x0F },
                { D3DRS_FILLMODE, D3DFILL_SOLID },
                { D3DRS_SHADEMODE, D3DSHADE_GOURAUD },
                { D3DRS_ZENABLE, TRUE }, { D3DRS_ZWRITEENABLE, TRUE },
                { D3DRS_ZFUNC, D3DCMP_LESSEQUAL } };
            for (const auto& s : states)
                g_device->SetRenderState(s.name, s.value);
            const struct { D3DTEXTURESTAGESTATETYPE name; DWORD value; }
                stage[] = {
                { D3DTSS_COLOROP, D3DTOP_MODULATE },
                { D3DTSS_COLORARG1, D3DTA_TEXTURE },
                { D3DTSS_COLORARG2, D3DTA_DIFFUSE },
                { D3DTSS_ALPHAOP, D3DTOP_SELECTARG2 },
                { D3DTSS_ALPHAARG2, D3DTA_DIFFUSE },
                { D3DTSS_TEXCOORDINDEX, 0 },
                { D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE } };
            for (const auto& s : stage)
                g_device->SetTextureStageState(0, s.name, s.value);
            g_device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            g_device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                      D3DTEXF_ANISOTROPIC);
            g_device->SetSamplerState(0, D3DSAMP_MAXANISOTROPY, 8);
            g_device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            g_device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            g_device->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
            g_device->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
            g_device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            g_device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            g_device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            platform_bind();
            HRESULT hr = D3D_OK;
            const DWORD eye_width = desc.Width / 2;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const D3DVIEWPORT9 viewport = { eye_width * eye_index, 0,
                                                eye_width, desc.Height, min_z,
                                                max_z };
                g_device->SetViewport(&viewport);
                g_device->SetTransform(D3DTS_PROJECTION, &clip[eye_index]);
                const HRESULT drawn = g_device->DrawIndexedPrimitive(
                    D3DPT_TRIANGLELIST, 0, 0, vertices, 0, triangles);
                if (FAILED(drawn))
                    hr = drawn;
            }
            if (stencil && !g_model_marked_depth)
            {
                // Her marks must not last into the next frame.
                const D3DVIEWPORT9 whole = { 0, 0, desc.Width, desc.Height,
                                             0.0f, 1.0f };
                g_device->SetViewport(&whole);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
                g_device->Clear(0, nullptr, D3DCLEAR_STENCIL, 0, 1.0f, 0);
            }
            if (began)
                g_device->EndScene();
            state->Apply();
            state->Release();
            g_device->SetViewport(&old_viewport);
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("menu: platform drawn (%u triangles, 0x%08lX), %s the "
                    "scenery, Lara %s", triangles, hr,
                    config().menu_platform_scenery
                    ? "depth tested against" : "over",
                    stencil ? "in front" : "not kept in front (no stencil)");
            }
        }

        // The scene behind the menu's dark panels, blurred ([vr] menu_blur):
        // each eye's finished picture is halved again and again, then
        // doubled back up to a quarter, which leaves it soft; then it is
        // drawn in the panels' shape, right under them, before the first
        // menu draw. One set of textures serves both eyes in turn, so one
        // eye's picture never runs into the other's.
        const int kBlurLevels = 6;
        const int kBlurShown = 1;               // index 1: a quarter
        IDirect3DTexture9* g_blur[kBlurLevels]{};
        UINT g_blur_w = 0, g_blur_h = 0;
        D3DFORMAT g_blur_format = D3DFMT_UNKNOWN;
        ULONGLONG g_blur_at = 0;
        bool g_blur_drawn = false;
        IDirect3DSurface9* resolved_back_buffer(IDirect3DSurface9* back);

        void blur_release()
        {
            for (IDirect3DTexture9*& t : g_blur)
            {
                if (t)
                    t->Release();
                t = nullptr;
            }
            g_blur_at = 0;
        }

        bool blur_ready(UINT width, UINT height, D3DFORMAT format)
        {
            if (g_blur[0] && g_blur_w == width && g_blur_h == height &&
                g_blur_format == format)
                return true;
            blur_release();
            for (int i = 0; i < kBlurLevels; ++i)
            {
                const UINT w = width >> (i + 1), h = height >> (i + 1);
                const HRESULT hr = g_device->CreateTexture(w ? w : 1,
                    h ? h : 1, 1, D3DUSAGE_RENDERTARGET, format,
                    D3DPOOL_DEFAULT, &g_blur[i], nullptr);
                if (FAILED(hr) || !g_blur[i])
                {
                    g_blur[i] = nullptr;
                    blur_release();
                    static bool reported = false;
                    if (!reported)
                    {
                        reported = true;
                        log("menu: no textures for the blur (%ux%u format %d, "
                            "0x%08lX); panels stay plain", w, h, (int)format,
                            hr);
                    }
                    return false;
                }
            }
            g_blur_w = width;
            g_blur_h = height;
            g_blur_format = format;
            return true;
        }

        // One eye's part of the picture into g_blur[kBlurShown].
        bool blur_eye(IDirect3DSurface9* picture, const RECT& part)
        {
            // The softest level is about 70 pixels wide at any resolution.
            int deepest = 0;
            while (deepest + 1 < kBlurLevels &&
                   (g_blur_w >> (deepest + 2)) >= 60)
                ++deepest;
            if (deepest < kBlurShown)
                deepest = kBlurShown;
            IDirect3DSurface9* level[kBlurLevels]{};
            bool ok = true;
            for (int i = 0; i <= deepest; ++i)
                ok = ok && SUCCEEDED(g_blur[i]->GetSurfaceLevel(0, &level[i]));
            ok = ok && SUCCEEDED(g_device->StretchRect(picture, &part,
                level[0], nullptr, D3DTEXF_LINEAR));
            for (int i = 1; ok && i <= deepest; ++i)
                ok = SUCCEEDED(g_device->StretchRect(level[i - 1], nullptr,
                    level[i], nullptr, D3DTEXF_LINEAR));
            for (int i = deepest; ok && i > kBlurShown; --i)
                ok = SUCCEEDED(g_device->StretchRect(level[i], nullptr,
                    level[i - 1], nullptr, D3DTEXF_LINEAR));
            for (IDirect3DSurface9* s : level)
                if (s)
                    s->Release();
            return ok;
        }

        void draw_menu_blur()
        {
            IDirect3DSurface9* surface = nullptr;
            if (!g_device ||
                FAILED(g_device->GetRenderTarget(0, &surface)) || !surface)
                return;
            D3DSURFACE_DESC desc{};
            const bool sized = SUCCEEDED(surface->GetDesc(&desc)) &&
                desc.Width >= 256 && desc.Height >= 128 &&
                (!stereo_eye_width() ||
                 (desc.Width == 2 * stereo_eye_width() &&
                  desc.Height == stereo_eye_height()));
            float clip[2][4][4];
            MenuBackdrop boxes[8]{};
            const int count = ui_menu_backdrops(boxes, 8);
            if (!sized || count <= 0 ||
                !vr_menu_panel_clip(EyeLeft, clip[0]) ||
                !vr_menu_panel_clip(EyeRight, clip[1]))
            {
                surface->Release();
                return;
            }
            g_blur_drawn = true;
            const UINT eye_width = desc.Width / 2;
            IDirect3DSurface9* picture = resolved_back_buffer(surface);
            if (!picture || !blur_ready(eye_width, desc.Height, desc.Format))
            {
                surface->Release();
                return;
            }
            g_blur_at = GetTickCount64();
            // Both eyes' shapes first: pixels, with the same place in the
            // blurred picture.
            struct BlurVertex
            {
                float x, y, z, rhw;
                DWORD colour;
                float u, v;
            };
            static BlurVertex shape[2][8 * 24 * 6];
            int corners[2] = {};
            for (int b = 0; b < count; ++b)
            {
                MenuThemeVertex mesh[96];
                const MenuBackdrop& box = boxes[b];
                const int n = menu_box_mesh(MenuBoxBackdrop, box.x0, box.y0,
                                            box.x1, box.y1,
                                            vr_menu_panel_aspect(), box.fade,
                                            1.0f, mesh, 96);
                for (int e = 0; e < 2; ++e)
                {
                    BlurVertex at[96];
                    bool ahead = n > 0;
                    for (int i = 0; i < n && ahead; ++i)
                    {
                        float c[4];
                        for (int k = 0; k < 4; ++k)
                            c[k] = mesh[i].x * clip[e][0][k] +
                                   mesh[i].y * clip[e][1][k] + clip[e][3][k];
                        ahead = c[3] > 0.05f;
                        if (!ahead)
                            break;
                        const float u = 0.5f + 0.5f * c[0] / c[3];
                        const float v = 0.5f - 0.5f * c[1] / c[3];
                        const unsigned alpha = (mesh[i].color >> 24) * 255 /
                                               128;
                        at[i] = { eye_width * (u + e) - 0.5f,
                                  desc.Height * v - 0.5f, 0.0f, 1.0f,
                                  D3DCOLOR_ARGB(alpha, 255, 255, 255), u, v };
                    }
                    if (!ahead)
                        continue;
                    static const int order[6] = { 0, 1, 2, 3, 2, 1 };
                    for (int i = 0; i + 3 < n; i += 4)
                        for (int k : order)
                            shape[e][corners[e]++] = at[i + k];
                }
            }
            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
            {
                surface->Release();
                return;
            }
            state->Capture();
            D3DVIEWPORT9 old_viewport{};
            g_device->GetViewport(&old_viewport);
            const bool began = SUCCEEDED(g_device->BeginScene());
            g_device->SetVertexShader(nullptr);
            g_device->SetPixelShader(nullptr);
            const struct { D3DRENDERSTATETYPE name; DWORD value; } states[] = {
                { D3DRS_LIGHTING, FALSE }, { D3DRS_FOGENABLE, FALSE },
                { D3DRS_ALPHATESTENABLE, FALSE },
                { D3DRS_ALPHABLENDENABLE, TRUE },
                { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
                { D3DRS_BLENDOP, D3DBLENDOP_ADD },
                { D3DRS_SRCBLEND, D3DBLEND_SRCALPHA },
                { D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA },
                { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_CLIPPING, TRUE },
                { D3DRS_CULLMODE, D3DCULL_NONE },
                { D3DRS_SRGBWRITEENABLE, FALSE },
                { D3DRS_STENCILENABLE, FALSE },
                { D3DRS_SCISSORTESTENABLE, FALSE },
                { D3DRS_COLORWRITEENABLE, 0x07 },
                { D3DRS_FILLMODE, D3DFILL_SOLID },
                { D3DRS_SHADEMODE, D3DSHADE_GOURAUD },
                { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE } };
            for (const auto& s : states)
                g_device->SetRenderState(s.name, s.value);
            if (g_model_marked_depth)
            {
                // Round the outfit screen's preview Lara, not over her.
                const struct { D3DRENDERSTATETYPE name; DWORD value; }
                    round_her[] = {
                    { D3DRS_STENCILENABLE, TRUE },
                    { D3DRS_TWOSIDEDSTENCILMODE, FALSE },
                    { D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL },
                    { D3DRS_STENCILREF, kMenuModelStencil },
                    { D3DRS_STENCILMASK, 0xFF },
                    { D3DRS_STENCILWRITEMASK, 0 } };
                for (const auto& s : round_her)
                    g_device->SetRenderState(s.name, s.value);
            }
            const struct { D3DTEXTURESTAGESTATETYPE name; DWORD value; }
                stage[] = {
                { D3DTSS_COLOROP, D3DTOP_SELECTARG1 },
                { D3DTSS_COLORARG1, D3DTA_TEXTURE },
                { D3DTSS_ALPHAOP, D3DTOP_SELECTARG2 },
                { D3DTSS_ALPHAARG2, D3DTA_DIFFUSE },
                { D3DTSS_TEXCOORDINDEX, 0 },
                { D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE } };
            for (const auto& s : stage)
                g_device->SetTextureStageState(0, s.name, s.value);
            g_device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            g_device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            const struct { D3DSAMPLERSTATETYPE name; DWORD value; }
                sampler[] = {
                { D3DSAMP_MINFILTER, D3DTEXF_LINEAR },
                { D3DSAMP_MAGFILTER, D3DTEXF_LINEAR },
                { D3DSAMP_MIPFILTER, D3DTEXF_NONE },
                { D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP },
                { D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP },
                { D3DSAMP_SRGBTEXTURE, FALSE } };
            for (const auto& s : sampler)
                g_device->SetSamplerState(0, s.name, s.value);
            g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            bool blurred = true;
            HRESULT hr = D3D_OK;
            for (int e = 0; e < 2; ++e)
            {
                const RECT part = { LONG(eye_width * e), 0,
                                    LONG(eye_width * (e + 1)),
                                    LONG(desc.Height) };
                g_device->SetTexture(0, nullptr);
                if (corners[e] < 3 || !blur_eye(picture, part))
                {
                    blurred = blurred && corners[e] < 3;
                    continue;
                }
                const D3DVIEWPORT9 viewport = { eye_width * e, 0, eye_width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetTexture(0, g_blur[kBlurShown]);
                const HRESULT drawn = g_device->DrawPrimitiveUP(
                    D3DPT_TRIANGLELIST, corners[e] / 3, shape[e],
                    sizeof(BlurVertex));
                if (FAILED(drawn))
                    hr = drawn;
            }
            g_device->SetTexture(0, nullptr);
            if (began)
                g_device->EndScene();
            state->Apply();
            state->Release();
            g_device->SetViewport(&old_viewport);
            surface->Release();
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("menu: scene blurred behind %d panels (%ux%u per eye, %s, "
                    "0x%08lX)", count, eye_width, desc.Height,
                    blurred ? "copied" : "NOT copied", hr);
            }
        }

        // Ambient occlusion on the finished scene, once a frame, before the
        // interface, the table's dark room and the menu platform.
        bool g_ao_drawn = false;
        void draw_ambient_occlusion()
        {
            const Config& c = config();
            if (g_ao_drawn || !g_device || !stereo_same_frame_active() ||
                c.ambient_occlusion <= 0.0f || ui_loading_screen_active())
                return;
            IDirect3DSurface9* surface = nullptr;
            if (FAILED(g_device->GetRenderTarget(0, &surface)) || !surface)
                return;
            D3DSURFACE_DESC desc{};
            const bool sized = SUCCEEDED(surface->GetDesc(&desc)) &&
                stereo_eye_width() && desc.Width == 2 * stereo_eye_width() &&
                desc.Height == stereo_eye_height();
            surface->Release();
            if (!sized)
                return;
            g_ao_drawn = true;
            float clip[2][4][4];
            float min_z = 0.0f, max_z = 1.0f;
            // No world drawn this frame: a movie or a flat screen.
            if (!vr_world_viewport_depth(&min_z, &max_z) ||
                !vr_world_clip_matrix(EyeLeft, clip[0]) ||
                !vr_world_clip_matrix(EyeRight, clip[1]))
                return;
            AoSettings s;
            s.strength = c.ambient_occlusion;
            s.radius = c.ambient_occlusion_radius;
            s.show_only = c.ambient_occlusion_show;
            // Lara's own scale, whatever size the world is shown at.
            ao_draw(g_device, clip, min_z, max_z, 291.0f, s);
        }

        void draw_diorama(IDirect3DSurface9* target)
        {
            if (g_diorama_drawn || target || !g_device ||
                !stereo_same_frame_active() || !vr_diorama_active())
                return;
            static float points[16][3];
            bool inside = false;
            const unsigned count = vr_diorama_openings(points, 16, &inside);
            g_diorama_drawn = true;
            IDirect3DSurface9* surface = nullptr;
            if (FAILED(g_device->GetRenderTarget(0, &surface)) || !surface)
                return;
            D3DSURFACE_DESC desc{};
            IDirect3DSurface9* depth = nullptr;
            D3DSURFACE_DESC depth_desc{};
            const bool ok = SUCCEEDED(surface->GetDesc(&desc)) &&
                desc.Width >= 2 && desc.Height &&
                (!stereo_eye_width() ||
                 (desc.Width == 2 * stereo_eye_width() &&
                  desc.Height == stereo_eye_height())) &&
                SUCCEEDED(g_device->GetDepthStencilSurface(&depth)) &&
                depth && SUCCEEDED(depth->GetDesc(&depth_desc)) &&
                (depth_desc.Format == D3DFMT_D24S8 ||
                 depth_desc.Format == D3DFMT_D24FS8 ||
                 depth_desc.Format == D3DFMT_D24X4S4 ||
                 depth_desc.Format == D3DFMT_D15S1);
            if (depth)
                depth->Release();
            surface->Release();
            if (!ok)
            {
                g_diorama_drawn = false;
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("diorama: waiting for the eye target with a stencil "
                        "(%ux%u, depth format %d)", desc.Width, desc.Height,
                        (int)depth_desc.Format);
                }
                return;
            }
            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            D3DVIEWPORT9 old_viewport{};
            g_device->GetViewport(&old_viewport);
            g_device->SetVertexShader(nullptr);
            g_device->SetPixelShader(nullptr);
            g_device->SetTexture(0, nullptr);
            g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
            g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
            g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            g_device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
            g_device->SetRenderState(D3DRS_CLIPPING, TRUE);
            g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
            g_device->SetRenderState(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
            g_device->SetRenderState(D3DRS_STENCILENABLE, TRUE);
            g_device->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
            g_device->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
            g_device->SetRenderState(D3DRS_DEPTHBIAS, 0);
            g_device->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);
            g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                           D3DTOP_SELECTARG2);
            g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                           D3DTA_DIFFUSE);
            g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                           D3DTOP_SELECTARG2);
            g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                           D3DTA_DIFFUSE);
            g_device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            g_device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            const bool began = SUCCEEDED(g_device->BeginScene());
            const unsigned mark = kTheatreHandStencil + 1;
            // Round table (from Anniversary): the world is kept only where
            // the scene's own depth lies inside a closed cylinder -- the
            // stencil-volume count (z-fail, so it holds with the eye inside
            // too): every pixel but a hand's is set to kRoundBase, then the
            // cylinder's faces of one winding add 1 where the scene is in
            // front of them and the other winding's subtract 1. Inside ends
            // at base +-1, outside (and sky) at base, which goes dark. The
            // cylinder is drawn with the world draws' own projection and
            // viewport depth range, so its depth matches the depth buffer.
            const unsigned kRoundBase = 0xDA;   // 0x5A | 0x80
            static float cylinder[600][3];
            unsigned cylinder_count = 0;
            D3DMATRIX world_clip[2]{};
            const bool world_chain = vr_diorama_round() &&
                vr_world_clip_matrix(EyeLeft, world_clip[0].m) &&
                vr_world_clip_matrix(EyeRight, world_clip[1].m);
            if (world_chain)
                cylinder_count = vr_diorama_cylinder(cylinder, 600);
            float world_min_z = 0.0f, world_max_z = 1.0f;
            if (world_chain && (!vr_world_viewport_depth(&world_min_z,
                                                        &world_max_z) ||
                                !(world_max_z > world_min_z)))
            {
                world_min_z = 0.0f;
                world_max_z = 1.0f;
            }
            const bool round = cylinder_count >= 3;
            {
                static int round_reported = -1;
                if (vr_diorama_round() && round_reported != int(round))
                {
                    round_reported = int(round);
                    if (round)
                        log("diorama: round table on the board's centre, cut "
                            "against the scene depth in the world draws' own "
                            "projection (%u triangles)", cylinder_count / 3);
                    else
                        log("diorama: round table waiting -- %s; the box is "
                            "drawn meanwhile", !world_chain
                            ? "no recent world draw to project with"
                            : "no cylinder (Lara's position or the size)");
                }
            }
            struct FlatVertex { float x, y, z, rhw; DWORD colour; };
            const float w = (float)desc.Width, h = (float)desc.Height;
            // A full-target quad as two listed triangles: drawn as a strip,
            // only the first triangle reached the target in some sessions
            // (Anniversary round probes, 2026-12-15).
            const auto draw_full = [](const FlatVertex* c)
            {
                const FlatVertex list[6] = { c[0], c[1], c[2],
                                             c[1], c[3], c[2] };
                g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, list,
                                          sizeof(FlatVertex));
            };
            if (round)
            {
                const FlatVertex all[4] = {
                    { -0.5f, -0.5f, 0.0f, 1.0f, 0u },
                    { w - 0.5f, -0.5f, 0.0f, 1.0f, 0u },
                    { -0.5f, h - 0.5f, 0.0f, 1.0f, 0u },
                    { w - 0.5f, h - 0.5f, 0.0f, 1.0f, 0u } };
                // A. Base everywhere but the hands (compared on the low
                //    seven bits, written whole).
                const D3DVIEWPORT9 whole = { 0, 0, desc.Width, desc.Height,
                                             0.0f, 1.0f };
                g_device->SetViewport(&whole);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF, kRoundBase);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0x7F);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILPASS,
                                         D3DSTENCILOP_REPLACE);
                draw_full(all);
                // B. The count, per eye, depth-tested against the scene.
                static SurroundVertex vertices[600];
                for (unsigned i = 0; i < cylinder_count; ++i)
                    vertices[i] = { cylinder[i][0], cylinder[i][1],
                                    cylinder[i][2], 0xFFFFFFFFu };
                g_device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, TRUE);
                g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF,
                                         kTheatreHandStencil);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILPASS,
                                         D3DSTENCILOP_KEEP);
                D3DMATRIX identity{};
                identity._11 = identity._22 = identity._33 =
                    identity._44 = 1.0f;
                g_device->SetTransform(D3DTS_WORLD, &identity);
                g_device->SetTransform(D3DTS_VIEW, &identity);
                const DWORD eye_width = desc.Width / 2;
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const D3DVIEWPORT9 viewport = {
                        eye_width * eye_index, 0, eye_width, desc.Height,
                        world_min_z, world_max_z };
                    g_device->SetViewport(&viewport);
                    g_device->SetTransform(D3DTS_PROJECTION,
                                           &world_clip[eye_index]);
                    for (int pass = 0; pass < 2; ++pass)
                    {
                        g_device->SetRenderState(D3DRS_CULLMODE,
                            pass ? D3DCULL_CW : D3DCULL_CCW);
                        g_device->SetRenderState(D3DRS_STENCILZFAIL,
                            pass ? D3DSTENCILOP_DECRSAT
                                 : D3DSTENCILOP_INCRSAT);
                        g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST,
                            cylinder_count / 3, vertices,
                            sizeof(SurroundVertex));
                    }
                }
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_STENCILZFAIL,
                                         D3DSTENCILOP_KEEP);
            }
            // 1. The openings: stencil only, never over a hand's mark.
            if (count && !round)
            {
                static SurroundVertex vertices[16];
                for (unsigned i = 0; i < count; ++i)
                    vertices[i] = { points[i][0], points[i][1], points[i][2],
                                    0xFFFFFFFFu };
                g_device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF, mark);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFE);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILPASS,
                                         D3DSTENCILOP_REPLACE);
                D3DMATRIX identity{};
                identity._11 = identity._22 = identity._33 =
                    identity._44 = 1.0f;
                g_device->SetTransform(D3DTS_WORLD, &identity);
                g_device->SetTransform(D3DTS_VIEW, &identity);
                const DWORD eye_width = desc.Width / 2;
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    D3DMATRIX clip{};
                    if (!vr_head_clip_matrix(eye_index ? EyeRight : EyeLeft,
                                             clip.m))
                        continue;
                    const D3DVIEWPORT9 viewport = {
                        eye_width * eye_index, 0, eye_width, desc.Height,
                        0.0f, 1.0f };
                    g_device->SetViewport(&viewport);
                    g_device->SetTransform(D3DTS_PROJECTION, &clip);
                    g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, count / 3,
                                              vertices,
                                              sizeof(SurroundVertex));
                }
            }
            // 2. The dark room: full target, depth sealed at 0.
            const DWORD dark = 0xFF000000u |
                               (config().theatre_backdrop & 0xFFFFFFu);
            const FlatVertex quad[4] = {
                { -0.5f, -0.5f, 0.0f, 1.0f, dark },
                { w - 0.5f, -0.5f, 0.0f, 1.0f, dark },
                { -0.5f, h - 0.5f, 0.0f, 1.0f, dark },
                { w - 0.5f, h - 0.5f, 0.0f, 1.0f, dark } };
            const D3DVIEWPORT9 whole = { 0, 0, desc.Width, desc.Height,
                                         0.0f, 1.0f };
            g_device->SetViewport(&whole);
            g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
            g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0F);
            g_device->SetRenderState(D3DRS_ZENABLE, TRUE);
            g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
            g_device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
            g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
            g_device->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
            if (round)
            {
                // Round table: dark where the count stayed at the base.
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF, kRoundBase);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
            }
            else if (inside)
            {
                // Inside the box: dark only through the openings.
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF, mark);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
            }
            else
            {
                // Outside: dark but for the openings and the hands.
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF,
                                         kTheatreHandStencil);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFE);
            }
            draw_full(quad);
            // Round table: the base plate under the slice, depth tested
            // against the world inside the table (the dark is first set to
            // the far depth, so it shows there), marked kRoundPlate.
            bool plate_drawn = false;
            unsigned plate_vertices = 0, plate_triangles = 0;
            float plate_centre[3], plate_radius = 0.0f, plate_units = 0.0f;
            if (round && config().board_round_base &&
                vr_round_table_place(plate_centre, &plate_radius,
                                     &plate_units) &&
                base_plate_ready(&plate_vertices, &plate_triangles))
            {
                // Just inside the far edge: at exactly 1 the quad lay on
                // the far clip boundary and was dropped (user 2026-12-15:
                // plate logged as drawn, never seen).
                const FlatVertex far_quad[4] = {
                    { -0.5f, -0.5f, 0.9999f, 1.0f, 0 },
                    { w - 0.5f, -0.5f, 0.9999f, 1.0f, 0 },
                    { -0.5f, h - 0.5f, 0.9999f, 1.0f, 0 },
                    { w - 0.5f, h - 0.5f, 0.9999f, 1.0f, 0 } };
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF, kRoundBase);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
                draw_full(far_quad);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0F);

                const float s = plate_radius * config().board_round_base_size;
                D3DMATRIX place{};
                place._11 = place._22 = place._33 = s;
                place._44 = 1.0f;
                place._41 = plate_centre[0];
                place._42 = plate_centre[1];
                // Its top at Lara's floor whatever the depth below it
                // (user 2026-12-15): that only lets the slice show deeper
                // through the hole.
                place._43 = plate_centre[2];
                D3DMATRIX identity{};
                identity._11 = identity._22 = identity._33 =
                    identity._44 = 1.0f;
                g_device->SetTransform(D3DTS_WORLD, &place);
                g_device->SetTransform(D3DTS_VIEW, &identity);
                g_device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
                g_device->SetRenderState(D3DRS_ZENABLE, TRUE);
                g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
                g_device->SetRenderState(D3DRS_STENCILREF, kRoundPlate);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILPASS,
                                         D3DSTENCILOP_REPLACE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_MODULATE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
                g_device->SetTextureStageState(0,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MAGFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MIPFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSU,
                                          D3DTADDRESS_WRAP);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSV,
                                          D3DTADDRESS_WRAP);
                g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
                // The hole (user 2026-12-15: "a hole cut out in it with the
                // game content [in] the blue circle"): stage 1 reads a
                // circle mask at the pixel's own world x, y (camera-space
                // position, the view being identity), alpha-tested away
                // inside the table's radius -- exact per pixel.
                IDirect3DTexture9* mask = base_plate_mask();
                if (mask)
                {
                    const float k = 1.0f / (4.0f * plate_radius);
                    D3DMATRIX to_mask{};
                    to_mask._11 = k;
                    to_mask._22 = k;
                    to_mask._41 = 0.5f - plate_centre[0] * k;
                    to_mask._42 = 0.5f - plate_centre[1] * k;
                    to_mask._33 = to_mask._44 = 1.0f;
                    g_device->SetTexture(1, mask);
                    g_device->SetTransform(D3DTS_TEXTURE1, &to_mask);
                    g_device->SetTextureStageState(1, D3DTSS_TEXCOORDINDEX,
                        D3DTSS_TCI_CAMERASPACEPOSITION);
                    g_device->SetTextureStageState(1,
                        D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
                    g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                                   D3DTOP_SELECTARG1);
                    g_device->SetTextureStageState(1, D3DTSS_COLORARG1,
                                                   D3DTA_CURRENT);
                    g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                                   D3DTOP_SELECTARG1);
                    g_device->SetTextureStageState(1, D3DTSS_ALPHAARG1,
                                                   D3DTA_TEXTURE);
                    g_device->SetTextureStageState(2, D3DTSS_COLOROP,
                                                   D3DTOP_DISABLE);
                    g_device->SetTextureStageState(2, D3DTSS_ALPHAOP,
                                                   D3DTOP_DISABLE);
                    g_device->SetSamplerState(1, D3DSAMP_MINFILTER,
                                              D3DTEXF_LINEAR);
                    g_device->SetSamplerState(1, D3DSAMP_MAGFILTER,
                                              D3DTEXF_LINEAR);
                    g_device->SetSamplerState(1, D3DSAMP_MIPFILTER,
                                              D3DTEXF_NONE);
                    g_device->SetSamplerState(1, D3DSAMP_ADDRESSU,
                                              D3DTADDRESS_CLAMP);
                    g_device->SetSamplerState(1, D3DSAMP_ADDRESSV,
                                              D3DTADDRESS_CLAMP);
                    g_device->SetSamplerState(1, D3DSAMP_SRGBTEXTURE, FALSE);
                    g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                                   D3DTOP_SELECTARG2);
                    g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                                   D3DTA_DIFFUSE);
                    g_device->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
                    g_device->SetRenderState(D3DRS_ALPHAREF, 0x80);
                    g_device->SetRenderState(D3DRS_ALPHAFUNC,
                                             D3DCMP_GREATEREQUAL);
                }
                // Which way the plate's front faces wind on screen: a top
                // face (the head is above the table) through the left eye.
                D3DCULL cull_back = D3DCULL_NONE, cull_front = D3DCULL_NONE;
                {
                    const float (*top)[3] = base_plate_top();
                    float sx[3], sy[3];
                    bool ok_winding = top != nullptr;
                    for (int v = 0; ok_winding && v < 3; ++v)
                    {
                        const float p[4] = { top[v][0] * s + place._41,
                                             top[v][1] * s + place._42,
                                             top[v][2] * s + place._43,
                                             1.0f };
                        float c[4];
                        for (int j = 0; j < 4; ++j)
                            c[j] = p[0] * world_clip[0].m[0][j] +
                                   p[1] * world_clip[0].m[1][j] +
                                   p[2] * world_clip[0].m[2][j] +
                                   p[3] * world_clip[0].m[3][j];
                        if (!(c[3] > 1e-4f))
                            ok_winding = false;
                        else
                        {
                            sx[v] = c[0] / c[3];
                            sy[v] = -c[1] / c[3];
                        }
                    }
                    if (ok_winding)
                    {
                        const float cross = (sx[1] - sx[0]) * (sy[2] - sy[0]) -
                                            (sy[1] - sy[0]) * (sx[2] - sx[0]);
                        // Positive: clockwise on screen (y down).
                        cull_front = cross > 0.0f ? D3DCULL_CCW : D3DCULL_CW;
                        cull_back = cross > 0.0f ? D3DCULL_CW : D3DCULL_CCW;
                    }
                }
                const DWORD eye_width = desc.Width / 2;
                base_plate_bind();
                // The plinth's inside, seen through the hole, black (its
                // back faces); then its outside, textured.
                for (int pass = cull_back == D3DCULL_NONE ? 1 : 0; pass < 2;
                     ++pass)
                {
                    g_device->SetRenderState(D3DRS_CULLMODE,
                                             pass ? cull_front : cull_back);
                    if (pass == 0)
                    {
                        g_device->SetRenderState(D3DRS_TEXTUREFACTOR,
                                                 0xFF000000u);
                        g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                                       D3DTOP_SELECTARG1);
                        g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                                       D3DTA_TFACTOR);
                    }
                    else
                    {
                        g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                                       D3DTOP_MODULATE);
                        g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                                       D3DTA_TEXTURE);
                    }
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        const D3DVIEWPORT9 viewport = {
                            eye_width * eye_index, 0, eye_width,
                            desc.Height, world_min_z, world_max_z };
                        g_device->SetViewport(&viewport);
                        g_device->SetTransform(D3DTS_PROJECTION,
                                               &world_clip[eye_index]);
                        g_device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST,
                            0, 0, plate_vertices, 0, plate_triangles);
                    }
                }
                // The handle a hand is on, lit (user 2026-12-16: "just
                // the handle glow"): its front faces again, doubled, only
                // where a second mask -- a sector round that handle's
                // bearing beyond the tray's rim -- lets them through.
                const int glow = vr_round_tray_glow();
                IDirect3DTexture9* glow_mask = base_plate_glow_mask();
                if (glow >= 0 && glow < 4 && glow_mask && mask &&
                    cull_front != D3DCULL_NONE)
                {
                    const float bearing[4] = { 0.0f, 3.14159265f,
                                               1.57079633f, -1.57079633f };
                    const float c = cosf(bearing[glow]);
                    const float n = sinf(bearing[glow]);
                    const float k = 1.0f / (4.0f * s);
                    D3DMATRIX to_glow{};
                    to_glow._11 = c * k;
                    to_glow._21 = n * k;
                    to_glow._41 = 0.5f - (c * place._41 + n * place._42) * k;
                    to_glow._12 = -n * k;
                    to_glow._22 = c * k;
                    to_glow._42 = 0.5f - (-n * place._41 + c * place._42) * k;
                    to_glow._33 = to_glow._44 = 1.0f;
                    g_device->SetTexture(1, glow_mask);
                    g_device->SetTransform(D3DTS_TEXTURE1, &to_glow);
                    g_device->SetRenderState(D3DRS_CULLMODE, cull_front);
                    g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                    g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                                   D3DTOP_MODULATE2X);
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        const D3DVIEWPORT9 viewport = {
                            eye_width * eye_index, 0, eye_width,
                            desc.Height, world_min_z, world_max_z };
                        g_device->SetViewport(&viewport);
                        g_device->SetTransform(D3DTS_PROJECTION,
                                               &world_clip[eye_index]);
                        g_device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST,
                            0, 0, plate_vertices, 0, plate_triangles);
                    }
                    g_device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
                }
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetTexture(1, nullptr);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
                g_device->SetTextureStageState(1,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTexture(0, nullptr);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTransform(D3DTS_WORLD, &identity);
                g_device->SetRenderState(D3DRS_STENCILPASS,
                                         D3DSTENCILOP_KEEP);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
                g_device->SetViewport(&whole);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
                plate_drawn = true;
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("diorama: base plate drawn under the round table "
                        "(%u vertices, %u triangles, %.0f units across)",
                        plate_vertices, plate_triangles, 2.0f * s);
                }
            }
            // Round table: its rim, a thin light band at the edge, drawn
            // only where it is dark (never over the world or a hand) -- or
            // over the plate, depth tested, when there is one.
            if (round)
            {
                static float rim[600][3];
                const unsigned rim_count = vr_diorama_rim(rim, 600);
                if (rim_count >= 3)
                {
                    static SurroundVertex rim_vertices[600];
                    for (unsigned i = 0; i < rim_count; ++i)
                        rim_vertices[i] = { rim[i][0], rim[i][1], rim[i][2],
                                            0xFF66D9FFu };
                    g_device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
                    g_device->SetRenderState(D3DRS_ZENABLE,
                                             plate_drawn ? TRUE : FALSE);
                    g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
                    g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                    g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                    g_device->SetRenderState(D3DRS_STENCILFUNC,
                                             D3DCMP_EQUAL);
                    g_device->SetRenderState(D3DRS_STENCILREF, kRoundBase);
                    g_device->SetRenderState(D3DRS_STENCILMASK,
                                             plate_drawn ? 0x83 : 0xFF);
                    g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
                    // It lies on the plate's top: nudged nearer so the two
                    // do not fight.
                    {
                        const float bias = plate_drawn ? -0.0002f : 0.0f;
                        DWORD bits = 0;
                        memcpy(&bits, &bias, sizeof(bits));
                        g_device->SetRenderState(D3DRS_DEPTHBIAS, bits);
                    }
                    D3DMATRIX identity{};
                    identity._11 = identity._22 = identity._33 =
                        identity._44 = 1.0f;
                    g_device->SetTransform(D3DTS_WORLD, &identity);
                    g_device->SetTransform(D3DTS_VIEW, &identity);
                    const DWORD eye_width = desc.Width / 2;
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        const D3DVIEWPORT9 viewport = {
                            eye_width * eye_index, 0, eye_width,
                            desc.Height, world_min_z, world_max_z };
                        g_device->SetViewport(&viewport);
                        g_device->SetTransform(D3DTS_PROJECTION,
                                               &world_clip[eye_index]);
                        g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST,
                            rim_count / 3, rim_vertices,
                            sizeof(SurroundVertex));
                    }
                    g_device->SetViewport(&whole);
                    g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                    g_device->SetRenderState(D3DRS_ZENABLE, TRUE);
                    g_device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
                    g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
                    g_device->SetRenderState(D3DRS_DEPTHBIAS, 0);
                }
            }
            // The dark the plate did not cover sealed at depth 0 again.
            if (plate_drawn)
            {
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
                g_device->SetRenderState(D3DRS_ZENABLE, TRUE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
                g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
                g_device->SetRenderState(D3DRS_STENCILREF, kRoundBase);
                g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
                draw_full(quad);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0F);
            }
            if (vr_diorama_round())
                vr_world_depth_kinds_reset();
            // The handle bar, drawn exactly like the dark room (same states,
            // screen-space vertices at depth 0), its corners projected per
            // eye here: drawn as a 3D triangle list it never showed (user
            // 2026-10-10, three builds, though the log saw it drawn mid-view).
            {
                static float bar[30][3];
                static unsigned bar_colours[30];
                const unsigned bar_count = vr_diorama_handle(bar, 30,
                                                             bar_colours);
                if (bar_count >= 6)
                {
                    const float eye_w = 0.5f * w;
                    unsigned drawn = 0;
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        FlatVertex flat[30];
                        unsigned kept = 0;
                        // Whole triangles that project in this eye.
                        for (unsigned tri = 0; tri + 3 <= bar_count; tri += 3)
                        {
                            FlatVertex v3[3];
                            bool corner_ok = true;
                            for (unsigned c = 0; c < 3 && corner_ok; ++c)
                            {
                                const unsigned i = tri + c;
                                float u = 0.0f, v = 0.0f;
                                corner_ok = vr_project_head_point(
                                    eye_index ? EyeRight : EyeLeft, bar[i][0],
                                    bar[i][1], bar[i][2], &u, &v);
                                v3[c] = { eye_w * eye_index + u * eye_w - 0.5f,
                                          v * h - 0.5f, 0.0f, 1.0f,
                                          0xFF000000u |
                                              (bar_colours[i] & 0xFFFFFFu) };
                            }
                            if (!corner_ok)
                                continue;
                            for (unsigned c = 0; c < 3; ++c)
                                flat[kept++] = v3[c];
                        }
                        if (!kept)
                            continue;
                        // Everywhere but the hands' mark, so a hand on the
                        // bar shows over it as in the theatre (user
                        // 2026-10-10); not the openings' test, since from
                        // inside the box the dark room only covers those.
                        g_device->SetRenderState(D3DRS_STENCILFUNC,
                                                 D3DCMP_NOTEQUAL);
                        g_device->SetRenderState(D3DRS_STENCILREF,
                                                 kTheatreHandStencil);
                        g_device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                        // Its own eye's half only (user 2026-10-12: a
                        // handle near one eye drew a warped copy into the
                        // other, as the crosshair had).
                        const RECT half = {
                            (LONG)(eye_w * eye_index), 0,
                            (LONG)(eye_w * (eye_index + 1)), (LONG)h };
                        g_device->SetScissorRect(&half);
                        g_device->SetRenderState(D3DRS_SCISSORTESTENABLE,
                                                 TRUE);
                        g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST,
                                                  kept / 3, flat,
                                                  sizeof(FlatVertex));
                        g_device->SetRenderState(D3DRS_SCISSORTESTENABLE,
                                                 FALSE);
                        ++drawn;
                    }
                    static bool bar_reported = false;
                    if (!bar_reported && drawn)
                    {
                        bar_reported = true;
                        float u = -1.0f, v = -1.0f;
                        vr_project_head_point(EyeLeft,
                            0.5f * (bar[0][0] + bar[2][0]),
                            0.5f * (bar[0][1] + bar[2][1]),
                            0.5f * (bar[0][2] + bar[2][2]), &u, &v);
                        log("diorama: handle bar drawn in screen space "
                            "(%u eyes) -- left-eye view position (%.2f, "
                            "%.2f)", drawn, u, v);
                    }
                }
            }
            // 3. Clear the hand and opening marks for the next frame.
            g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
            g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
            g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
            g_device->SetRenderState(D3DRS_STENCILREF, kTheatreHandStencil);
            g_device->SetRenderState(D3DRS_STENCILMASK, 0xFE);
            g_device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
            g_device->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_ZERO);
            if (round)
                // Every value the count left (the base already replaced
                // the game's own marks).
                g_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
            draw_full(quad);
            if (began)
                g_device->EndScene();
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("diorama: drawn (%u opening triangles, eye %s the box)",
                    count / 3, inside ? "inside" : "outside");
            }
        }

        // gear_cross_debug: wire spheres for each icon's and the handle's
        // grab zone, and a small sphere at each hand's tested point --
        // green on Lara's palm, red on a controller origin (no hand
        // model) -- yellow while that hand is on something. A small grey
        // one marks the controller's own origin, for comparison.
        void draw_gear_cross_debug(IDirect3DSurface9* back,
                                   const VrGearCross& cross)
        {
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale() * tune_move_scale();
            if (!(metre > 0.0f))
                return;
            const float eye_width = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * 2 * 600];
            unsigned used = 0;
            const auto segment = [&](const float a[3], const float b[3],
                                     DWORD colour)
            {
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    float ua = 0, va = 0, ub = 0, vb = 0;
                    if (used + 2 > _countof(lines) ||
                        !vr_project_head_point(eye, a[0], a[1], a[2],
                                               &ua, &va) ||
                        !vr_project_head_point(eye, b[0], b[1], b[2],
                                               &ub, &vb) ||
                        ua < 0.0f || ua > 1.0f || ub < 0.0f || ub > 1.0f ||
                        va < 0.0f || va > 1.0f || vb < 0.0f || vb > 1.0f)
                        continue;
                    lines[used++] = { eye_width * (eye_index + ua),
                                      desc.Height * va, 0.0f, 1.0f, colour };
                    lines[used++] = { eye_width * (eye_index + ub),
                                      desc.Height * vb, 0.0f, 1.0f, colour };
                }
            };
            // Three great circles of a sphere at a head-space centre.
            const auto sphere = [&](const float c[3], float radius_m,
                                    DWORD colour)
            {
                const float r = radius_m * metre;
                for (int plane = 0; plane < 3; ++plane)
                    for (int i = 0; i < 16; ++i)
                    {
                        const float a0 = 6.2831853f * i / 16.0f;
                        const float a1 = 6.2831853f * (i + 1) / 16.0f;
                        float p0[3] = { c[0], c[1], c[2] };
                        float p1[3] = { c[0], c[1], c[2] };
                        const int u = plane == 2 ? 1 : 0;
                        const int v = plane == 0 ? 1 : 2;
                        p0[u] += r * cosf(a0); p0[v] += r * sinf(a0);
                        p1[u] += r * cosf(a1); p1[v] += r * sinf(a1);
                        segment(p0, p1, colour);
                    }
            };
            for (int item = 0; item < 4; ++item)
            {
                float c[3];
                if (vr_body_point_head_position(cross.items[item][0],
                        cross.items[item][1], cross.items[item][2], c))
                    sphere(c, cross.item_radius,
                           (cross.hover[0] == item || cross.hover[1] == item)
                               ? 0xFFFFFF55u : 0xFF55DFFFu);
            }
            float handle[3];
            if (vr_body_point_head_position(cross.centre[0], cross.centre[1],
                                            cross.centre[2], handle))
                sphere(handle, cross.handle_radius,
                       cross.handle_hover ? 0xFFFFFF55u : 0xFFFFB25Au);
            for (int hand = 0; hand < 2; ++hand)
            {
                Mat4 device;
                if (vr_controller_head_pose(hand == 0, &device))
                    sphere(device.m[3], 0.008f, 0xFF909090u);
                float point[3];
                if (!cross.hand_point_valid[hand] ||
                    !vr_body_point_head_position(cross.hand_point[hand][0],
                        cross.hand_point[hand][1], cross.hand_point[hand][2],
                        point))
                    continue;
                sphere(point, 0.015f, cross.hover[hand] >= 0
                    ? 0xFFFFFF55u
                    : cross.hand_point_palm[hand] ? 0xFF55FF66u
                                                  : 0xFFFF5555u);
            }
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("gear cross debug: drawing %u line ends", used);
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // [developer] finger_debug: SteamVR's hand skeleton at each
        // controller (thumb red, index orange, middle yellow, ring green,
        // pinky blue, wrist white) and above the hand five bars, one per
        // finger in the same colours: how curled the mod reads it (grey =
        // fully curled; dark red frames = no finger data).
        void draw_finger_debug(IDirect3DSurface9* back)
        {
            if (!g_device || !tune_finger_debug() ||
                !stereo_same_frame_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale() * tune_move_scale();
            if (!(metre > 0.0f))
                return;
            const float eye_width = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * 2 * 160];
            unsigned used = 0;
            const auto segment = [&](const float a[3], const float b[3],
                                     DWORD colour)
            {
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    float ua = 0, va = 0, ub = 0, vb = 0;
                    if (used + 2 > _countof(lines) ||
                        !vr_project_head_point(eye, a[0], a[1], a[2],
                                               &ua, &va) ||
                        !vr_project_head_point(eye, b[0], b[1], b[2],
                                               &ub, &vb) ||
                        ua < 0.0f || ua > 1.0f || ub < 0.0f || ub > 1.0f ||
                        va < 0.0f || va > 1.0f || vb < 0.0f || vb > 1.0f)
                        continue;
                    lines[used++] = { eye_width * (eye_index + ua),
                                      desc.Height * va, 0.0f, 1.0f, colour };
                    lines[used++] = { eye_width * (eye_index + ub),
                                      desc.Height * vb, 0.0f, 1.0f, colour };
                }
            };
            static const DWORD finger_colour[5] = {
                0xFFFF5050u, 0xFFFFA040u, 0xFFFFFF50u, 0xFF60FF60u,
                0xFF60A0FFu };
            // OpenVR hand skeleton: parents of bones 1..25.
            static const int parent[26] = {
                -1, 0, 1, 2, 3, 4, 1, 6, 7, 8, 9, 1, 11, 12, 13, 14,
                1, 16, 17, 18, 19, 1, 21, 22, 23, 24 };
            for (int hand = 0; hand < 2; ++hand)
            {
                Mat4 device;
                if (!vr_controller_head_pose(hand == 0, &device))
                    continue;
                float axis[3][3];
                bool ok = true;
                for (int r = 0; r < 3; ++r)
                {
                    const float len = sqrtf(device.m[r][0] * device.m[r][0] +
                                            device.m[r][1] * device.m[r][1] +
                                            device.m[r][2] * device.m[r][2]);
                    ok = ok && len > 1e-6f;
                    for (int k = 0; k < 3; ++k)
                        axis[r][k] = len > 1e-6f ? device.m[r][k] / len : 0.0f;
                }
                if (!ok)
                    continue;
                // Controller-local OpenVR metres -> head space (engine axes:
                // y and z flipped, game units).
                const auto to_head = [&](const float p[3], float out[3])
                {
                    const float local[3] = { p[0] * metre, -p[1] * metre,
                                             -p[2] * metre };
                    for (int k = 0; k < 3; ++k)
                        out[k] = device.m[3][k] + local[0] * axis[0][k] +
                                 local[1] * axis[1][k] +
                                 local[2] * axis[2][k];
                };
                static float bones[31][3];
                if (vr_input_finger_bones(hand == 0, bones))
                {
                    float head[26][3];
                    for (int b = 0; b < 26; ++b)
                        to_head(bones[b], head[b]);
                    for (int b = 1; b < 26; ++b)
                    {
                        const int finger = b < 2 ? -1 : (b - 2) / 5;
                        segment(head[parent[b]], head[b], finger < 0
                            ? 0xFFFFFFFFu : finger_colour[finger]);
                    }
                }
                float curl[5]{}, splay[4]{};
                const bool have = vr_input_finger_pose(hand == 0, curl,
                                                       splay);
                for (int i = 0; i < 5; ++i)
                {
                    const float x = (i - 2) * 0.012f * (hand == 0 ? -1.0f
                                                                  : 1.0f);
                    const float base[3] = { x, 0.05f, 0.06f };
                    const float top[3] = { x, 0.10f, 0.06f };
                    float a[3], b[3];
                    to_head(base, a);
                    to_head(top, b);
                    segment(a, b, have ? 0xFF707070u : 0xFF801010u);
                    if (!have || curl[i] < 0.01f)
                        continue;
                    const float bar[3] = { x, 0.05f + 0.05f * curl[i],
                                           0.06f };
                    to_head(bar, b);
                    segment(a, b, finger_colour[i]);
                }
            }
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("finger debug: drawing %u line ends", used);
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // Untextured head-space triangles, alpha-blended, projected into
        // each eye (a triangle with a corner off-screen is skipped).
        void draw_head_triangles(IDirect3DSurface9* back,
                                 const D3DSURFACE_DESC& desc,
                                 const float (*points)[3],
                                 const DWORD* colours, unsigned count)
        {
            if (!count || !g_device)
                return;
            // Both eyes' worth: the palm sliders send up to 1200 points.
            static DebugLineVertex verts[2 * 1200];
            unsigned used = 0;
            const float eye_w = desc.Width * 0.5f;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                for (unsigned t = 0; t + 2 < count && used + 3 <=
                     _countof(verts); t += 3)
                {
                    DebugLineVertex tri[3];
                    bool ok = true;
                    for (int k = 0; k < 3 && ok; ++k)
                    {
                        float u = 0.0f, v = 0.0f;
                        const float* p = points[t + k];
                        ok = vr_project_head_point(eye, p[0], p[1], p[2], &u,
                                                   &v) &&
                             u > -1.0f && u < 2.0f && v > -1.0f && v < 2.0f;
                        tri[k] = { eye_w * (eye_index + u), desc.Height * v,
                                   0.0f, 1.0f, colours[t + k] };
                    }
                    if (!ok)
                        continue;
                    for (int k = 0; k < 3; ++k)
                        verts[used++] = tri[k];
                }
            }
            if (!used)
                return;
            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    g_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, used / 3,
                                              verts, sizeof(DebugLineVertex));
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        // The third-person scale / zoom sliders (vr_input_tp_sliders):
        // translucent blue bars, white knobs (yellow under the hand, bright
        // while dragged), and a small icon left of each -- a figure for
        // scale, a magnifier for zoom -- drawn as simple shapes so no
        // language is needed.
        void draw_tp_sliders(IDirect3DSurface9* back)
        {
            VrTpSliders s{};
            if (!g_device || !stereo_same_frame_active() ||
                !vr_input_tp_sliders(&s))
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            static float pts[1200][3];
            static DWORD cols[1200];
            unsigned n = 0;
            const auto alpha = [&](DWORD rgb, float a)
            {
                const DWORD aa = (DWORD)(fminf(1.0f, a * s.opacity) * 255.0f);
                return (aa << 24) | (rgb & 0xFFFFFFu);
            };
            const auto head = [&](const float body[3], float dr, float du,
                                  float out[3])
            {
                return vr_body_point_head_position(body[0] + dr, body[1] + du,
                                                   body[2] - 0.002f, out);
            };
            // A flat quad in the body's right / up plane.
            const auto quad = [&](const float c[3], float r0, float u0,
                                  float r1, float u1, DWORD colour)
            {
                if (n + 6 > 1200)
                    return;
                float a[3], b[3], d[3], e[3];
                if (!head(c, r0, u0, a) || !head(c, r1, u0, b) ||
                    !head(c, r1, u1, d) || !head(c, r0, u1, e))
                    return;
                const float* order[6] = { a, b, d, a, d, e };
                for (const float* p : order)
                {
                    memcpy(pts[n], p, sizeof(pts[n]));
                    cols[n++] = colour;
                }
            };
            const auto disc = [&](const float c[3], float radius,
                                  DWORD colour)
            {
                float centre[3];
                if (!head(c, 0.0f, 0.0f, centre))
                    return;
                for (int i = 0; i < 16 && n + 3 <= 1200; ++i)
                {
                    const float a0 = 6.2831853f * i / 16.0f;
                    const float a1 = 6.2831853f * (i + 1) / 16.0f;
                    float p0[3], p1[3];
                    if (!head(c, radius * cosf(a0), radius * sinf(a0), p0) ||
                        !head(c, radius * cosf(a1), radius * sinf(a1), p1))
                        return;
                    memcpy(pts[n], centre, sizeof(pts[n]));
                    cols[n++] = colour;
                    memcpy(pts[n], p0, sizeof(pts[n]));
                    cols[n++] = colour;
                    memcpy(pts[n], p1, sizeof(pts[n]));
                    cols[n++] = colour;
                }
            };
            const auto ring = [&](const float c[3], float r_in, float r_out,
                                  DWORD colour)
            {
                for (int i = 0; i < 16 && n + 6 <= 1200; ++i)
                {
                    const float a0 = 6.2831853f * i / 16.0f;
                    const float a1 = 6.2831853f * (i + 1) / 16.0f;
                    float p[4][3];
                    if (!head(c, r_in * cosf(a0), r_in * sinf(a0), p[0]) ||
                        !head(c, r_out * cosf(a0), r_out * sinf(a0), p[1]) ||
                        !head(c, r_out * cosf(a1), r_out * sinf(a1), p[2]) ||
                        !head(c, r_in * cosf(a1), r_in * sinf(a1), p[3]))
                        return;
                    const int order[6] = { 0, 1, 2, 0, 2, 3 };
                    for (int k : order)
                    {
                        memcpy(pts[n], p[k], sizeof(pts[n]));
                        cols[n++] = colour;
                    }
                }
            };
            for (int i = 0; i < 3; ++i)
            {
                float mid[3];
                for (int k = 0; k < 3; ++k)
                    mid[k] = 0.5f * (s.start[i][k] + s.end[i][k]);
                const float half = 0.5f * (s.end[i][0] - s.start[i][0]);
                // Bar: translucent blue, a lighter filled part to the knob.
                quad(mid, -half, -0.006f, half, 0.006f,
                     alpha(0x3A7BD5u, 0.45f));
                // Notches: the preset's default (and centre on the side
                // bar), where the knob sticks.
                for (int k = 0; k < s.notches[i]; ++k)
                    quad(mid, s.notch[i][k] - mid[0] - 0.0012f, -0.010f,
                         s.notch[i][k] - mid[0] + 0.0012f, 0.010f,
                         alpha(0xBFD8FFu, 0.8f));
                const float fill = s.knob[i][0] - mid[0];
                if (i < 2)
                    quad(mid, -half, -0.006f, fill, 0.006f,
                         alpha(0x6FB2FFu, 0.55f));
                else
                {
                    // Side: filled from the centre (behind her).
                    quad(mid, fminf(0.0f, fill), -0.006f, fmaxf(0.0f, fill),
                         0.006f, alpha(0x6FB2FFu, 0.55f));
                }
                // Knob.
                const DWORD knob = s.held[i] ? 0xFFFFFFu
                                 : s.hover[i] ? 0xFFE25Au : 0xF0F0F0u;
                disc(s.knob[i], s.held[i] ? 0.016f : 0.013f,
                     alpha(knob, 0.95f));
                // Icon.
                const DWORD ink = alpha(0xFFFFFFu, 0.85f);
                if (i == 0)
                {
                    // A little figure: head and body.
                    float h[3] = { s.icon[i][0], s.icon[i][1] + 0.009f,
                                   s.icon[i][2] };
                    disc(h, 0.0045f, ink);
                    quad(s.icon[i], -0.004f, -0.012f, 0.004f, 0.004f, ink);
                }
                else if (i == 1)
                {
                    // A magnifier: ring and handle.
                    float g[3] = { s.icon[i][0] - 0.002f,
                                   s.icon[i][1] + 0.003f, s.icon[i][2] };
                    ring(g, 0.0055f, 0.0085f, ink);
                    float hd[3] = { s.icon[i][0] + 0.007f,
                                    s.icon[i][1] - 0.007f, s.icon[i][2] };
                    disc(hd, 0.0035f, ink);
                }
                else
                {
                    // A left-right arrow: a bar with a head at each end.
                    quad(s.icon[i], -0.009f, -0.0015f, 0.009f, 0.0015f, ink);
                    for (int e = -1; e <= 1; e += 2)
                    {
                        float tipc[3] = { s.icon[i][0] + e * 0.009f,
                                          s.icon[i][1], s.icon[i][2] };
                        disc(tipc, 0.0035f, ink);
                    }
                }
            }
            if (s.debug)
            {
                // The grab sphere's outline round each knob (green, yellow
                // when a test point is inside), then the test points: cyan
                // palm, magenta index tip.
                for (int i = 0; i < 3; ++i)
                {
                    bool inside = false;
                    for (int p = 0; p < 2; ++p)
                    {
                        if (!s.probe_ok[p])
                            continue;
                        float d = 0.0f;
                        for (int k = 0; k < 3; ++k)
                            d += (s.probe[p][k] - s.knob[i][k]) *
                                 (s.probe[p][k] - s.knob[i][k]);
                        inside = inside || d < s.reach * s.reach;
                    }
                    ring(s.knob[i], s.reach - 0.002f, s.reach,
                         alpha(inside ? 0xFFE25Au : 0x40FF60u, 0.9f));
                }
                if (s.probe_ok[0])
                    disc(s.probe[0], 0.008f, alpha(0x30E0FFu, 1.0f));
                if (s.probe_ok[1])
                    disc(s.probe[1], 0.008f, alpha(0xFF40FFu, 1.0f));
            }
            draw_head_triangles(back, desc, pts, cols, n);
        }

        void draw_gear_cross_debug_pass(IDirect3DSurface9* back)
        {
            VrGearCross cross{};
            if (!g_device || !tune_gear_cross_debug() ||
                !stereo_same_frame_active() ||
                camera_first_person_active() ||
                !vr_input_gear_cross(&cross) || !cross.visible)
                return;
            draw_gear_cross_debug(back, cross);
        }

        void draw_gear_cross(IDirect3DSurface9* back)
        {
            VrGearCross cross{};
            if (!g_device || !stereo_same_frame_active() ||
                camera_first_person_active() ||
                !vr_input_gear_cross(&cross) || !cross.visible)
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale();
            if (!(metre > 0.0f))
                return;
            if (!g_gear_icons_tried)
            {
                g_gear_icons_tried = true;
                const D2D1_COLOR_F slate = D2D1::ColorF(0.16f, 0.18f, 0.22f);
                const D2D1_COLOR_F rim = D2D1::ColorF(0.85f, 0.85f, 0.85f);
                // Order matches vr_input: up, right, down, left. Emoji
                // stand-ins until the game's own icons are captured (F9).
                g_gear_icons[0] = make_icon_texture(L"\u271A",
                    D2D1::ColorF(0.95f, 0.95f, 0.95f),
                    D2D1::ColorF(0.75f, 0.1f, 0.1f),
                    D2D1::ColorF(0.85f, 0.08f, 0.08f), "gear medipack");
                g_gear_icons[1] = make_icon_texture(L"\U0001F52D", slate, rim,
                    D2D1::ColorF(0.8f, 0.8f, 0.9f), "gear binoculars");
                g_gear_icons[2] = make_icon_texture(L"\U0001F52B", slate, rim,
                    D2D1::ColorF(0.8f, 0.8f, 0.8f), "gear weapon switch");
                g_gear_icons[3] = make_icon_texture(L"\U0001F526", slate, rim,
                    D2D1::ColorF(1.0f, 0.9f, 0.4f), "gear flashlight");
                // A rounded navy tile with a white rim for the game icons.
                g_gear_tile = make_icon_texture(L" ",
                    D2D1::ColorF(0.10f, 0.16f, 0.27f, 0.80f),
                    D2D1::ColorF(0.92f, 0.92f, 0.92f),
                    D2D1::ColorF(0, 0, 0, 0), "gear tile");
                // Handle: three horizontal bars, no disc.
                g_gear_handle = make_icon_texture(L"",
                    D2D1::ColorF(0, 0, 0, 0), D2D1::ColorF(0.1f, 0.1f, 0.1f),
                    D2D1::ColorF(0.92f, 0.92f, 0.92f), "gear handle");
            }
            const float eye_w = desc.Width * 0.5f;
            const float charge = personal_light_charge();
            // Opacity (user, 2026-10-02): 20% at rest, up to 60% as the
            // gaze centres on the cross (sliding between 35 and 8 degrees
            // off the view axis), and the remaining 40% from a hand's
            // nearness. Spokes, icons, handle and charge bar all use it.
            float opacity = 0.2f + 0.4f * cross.nearness;
            {
                float hub_head[3]{};
                if (vr_body_point_head_position(cross.centre[0],
                        cross.centre[1], cross.centre[2], hub_head))
                {
                    const float length = sqrtf(hub_head[0] * hub_head[0] +
                        hub_head[1] * hub_head[1] + hub_head[2] * hub_head[2]);
                    const float cosine = length > 1e-4f
                        ? hub_head[2] / length : 0.0f;
                    const float wide = 0.81915204f;   // cos 35 deg
                    const float narrow = 0.99026807f; // cos 8 deg
                    float gaze = (cosine - wide) / (narrow - wide);
                    gaze = gaze < 0.0f ? 0.0f : gaze > 1.0f ? 1.0f : gaze;
                    gaze = gaze * gaze * (3.0f - 2.0f * gaze);
                    opacity += 0.4f * gaze;
                }
                opacity = opacity > 1.0f ? 1.0f : opacity;
            }
            // Spokes from the centre to each icon (behind the icons).
            {
                static DebugLineVertex lines[2 * 4 * 2];
                unsigned used = 0;
                float hub[3]{};
                if (vr_body_point_head_position(cross.centre[0],
                        cross.centre[1], cross.centre[2], hub))
                {
                    // Lines draw opaque: dim the colour instead.
                    const DWORD grey = 0xFF000000u |
                        ((DWORD)(0x9A * opacity) << 16) |
                        ((DWORD)(0xA0 * opacity) << 8) |
                        (DWORD)(0xA8 * opacity);
                    for (int item = 0; item < 4; ++item)
                    {
                        float tip[3]{};
                        if (!vr_body_point_head_position(cross.items[item][0],
                                cross.items[item][1], cross.items[item][2],
                                tip))
                            continue;
                        for (int eye_index = 0; eye_index < 2; ++eye_index)
                        {
                            const Eye eye = eye_index ? EyeRight : EyeLeft;
                            float a[2], b[2];
                            if (!vr_project_head_point(eye, hub[0], hub[1],
                                    hub[2], &a[0], &a[1]) ||
                                !vr_project_head_point(eye, tip[0], tip[1],
                                    tip[2], &b[0], &b[1]))
                                continue;
                            lines[used++] = { eye_width_px(eye_w, eye_index,
                                a[0]), desc.Height * a[1], 0.0f, 1.0f, grey };
                            lines[used++] = { eye_width_px(eye_w, eye_index,
                                b[0]), desc.Height * b[1], 0.0f, 1.0f, grey };
                        }
                    }
                }
                draw_hand_lines(back, desc, lines, used);
            }
            IDirect3DStateBlock9* state = nullptr;
            IDirect3DSurface9* old_target = nullptr;
            D3DVIEWPORT9 old_viewport{};
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE |
                                 D3DFVF_TEX1);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
                g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MAGFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MIPFILTER,
                                          D3DTEXF_NONE);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSU,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSV,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
                g_device->SetTextureStageState(0,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    for (int item = 0; item < 5; ++item)
                    {
                        // 0..3 the gear icons, 4 the middle handle.
                        const float* body = item < 4 ? cross.items[item]
                                                     : cross.centre;
                        float centre[3]{};
                        if (!vr_body_point_head_position(body[0], body[1],
                                                         body[2], centre))
                            continue;
                        const bool hovered = item < 4
                            ? cross.hover[0] == item || cross.hover[1] == item
                            : cross.handle_hover || cross.dragging;
                        const bool flash = cross.flash_item == item &&
                                           cross.flash > 0.0f;
                        float radius = (item < 4 ? 0.04f : 0.03f) * metre *
                            (hovered ? 1.3f : 1.0f) *
                            (1.0f + 0.25f * (flash ? cross.flash : 0.0f));
                        // The cross is drawn over the finished frame, so a
                        // hand in front of it did not hide it (user,
                        // 2026-10-04). Fade an icon behind a hand: the hand
                        // as a 9 cm disc about its grip, nearer the eye
                        // by 2 cm or more; by how much the discs overlap.
                        float covered = 1.0f;
                        {
                            const float ic = sqrtf(centre[0] * centre[0] +
                                centre[1] * centre[1] + centre[2] * centre[2]);
                            for (int h = 0; h < 2 && ic > 1e-3f; ++h)
                            {
                                Mat4 pose;
                                if (!vr_controller_head_pose(h == 0, &pose))
                                    continue;
                                const float* p = pose.m[3];
                                const float hc = sqrtf(p[0] * p[0] +
                                    p[1] * p[1] + p[2] * p[2]);
                                if (hc < 1e-3f || hc > ic - 0.02f * metre)
                                    continue;
                                float cosine = (p[0] * centre[0] +
                                    p[1] * centre[1] + p[2] * centre[2]) /
                                    (hc * ic);
                                cosine = cosine > 1.0f ? 1.0f
                                       : cosine < -1.0f ? -1.0f : cosine;
                                const float apart = acosf(cosine);
                                const float icon_r = atanf(radius / ic);
                                const float hand_r =
                                    atanf(0.09f * metre / hc);
                                const float outer = icon_r + hand_r;
                                const float inner =
                                    fmaxf(hand_r - icon_r, 0.0f);
                                float t = outer > inner
                                    ? (apart - inner) / (outer - inner)
                                    : 1.0f;
                                t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
                                covered = fminf(covered, 0.08f + 0.92f * t);
                            }
                            if (hovered)
                                covered = fmaxf(covered, 0.35f);
                        }
                        const float a = (flash ? 1.0f : opacity) * covered;
                        const DWORD alpha = (DWORD)(255.0f * a);
                        IDirect3DTexture9* game_icon = item < 4
                            ? hud_gear_icon(g_device, kGearGameIcon[item])
                            : nullptr;
                        IDirect3DTexture9* texture = item < 4
                            ? (game_icon && g_gear_tile ? g_gear_tile
                                                        : g_gear_icons[item])
                            : g_gear_handle;
                        // Premultiplied texture: scale all four channels;
                        // without a texture, a plain grey disc quad.
                        const DWORD shade = texture
                            ? (alpha << 24) | (alpha << 16) | (alpha << 8) |
                              alpha
                            : (alpha << 24) | ((alpha * 6 / 10) << 16) |
                              ((alpha * 6 / 10) << 8) | (alpha * 6 / 10);
                        const DWORD op = texture ? D3DTOP_MODULATE
                                                 : D3DTOP_SELECTARG2;
                        g_device->SetTexture(0, texture);
                        g_device->SetTextureStageState(0, D3DTSS_COLOROP, op);
                        g_device->SetTextureStageState(0, D3DTSS_ALPHAOP, op);
                        const float corner[4][2] = {
                            { -1.0f, -1.0f }, { 1.0f, -1.0f },
                            { -1.0f, 1.0f }, { 1.0f, 1.0f } };
                        for (int eye_index = 0; eye_index < 2; ++eye_index)
                        {
                            const Eye eye = eye_index ? EyeRight : EyeLeft;
                            BadgeVertex quad[4]{};
                            bool ok = true;
                            for (int k = 0; k < 4 && ok; ++k)
                            {
                                float u = 0.0f, v = 0.0f;
                                ok = vr_project_head_point(eye,
                                    centre[0] + corner[k][0] * radius,
                                    centre[1] + corner[k][1] * radius,
                                    centre[2], &u, &v) && u > -1.0f &&
                                    u < 2.0f && v > -1.0f && v < 2.0f;
                                quad[k] = { eye_width_px(eye_w, eye_index, u),
                                    desc.Height * v, 0.0f, 1.0f, shade,
                                    corner[k][0] > 0.0f ? 1.0f : 0.0f,
                                    corner[k][1] > 0.0f ? 1.0f : 0.0f };
                            }
                            if (!ok)
                                continue;
                            const RECT scissor = {
                                (LONG)(eye_w * eye_index), 0,
                                (LONG)(eye_w * (eye_index + 1)),
                                (LONG)desc.Height };
                            g_device->SetScissorRect(&scissor);
                            g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2,
                                quad, sizeof(BadgeVertex));
                            if (game_icon && g_gear_tile)
                            {
                                // The game's white icon on the tile, inset.
                                g_device->SetTexture(0, game_icon);
                                BadgeVertex inner[4];
                                for (int k = 0; k < 4; ++k)
                                {
                                    inner[k] = quad[k];
                                    const float cx = 0.25f * (quad[0].x +
                                        quad[1].x + quad[2].x + quad[3].x);
                                    const float cy = 0.25f * (quad[0].y +
                                        quad[1].y + quad[2].y + quad[3].y);
                                    inner[k].x = cx + (quad[k].x - cx) * 0.72f;
                                    inner[k].y = cy + (quad[k].y - cy) * 0.72f;
                                }
                                g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,
                                    2, inner, sizeof(BadgeVertex));
                                g_device->SetTexture(0, texture);
                            }
                            // Flashlight: the retail yellow charge bar
                            // under the icon.
                            if (item == 3 && charge >= 0.0f)
                            {
                                const float left_x = quad[2].x;
                                const float right_x = quad[3].x;
                                const float top = quad[2].y +
                                    (quad[2].y - quad[0].y) * 0.08f;
                                const float height =
                                    (quad[2].y - quad[0].y) * 0.14f;
                                const float split = left_x +
                                    (right_x - left_x) * charge;
                                const DWORD back_colour =
                                    ((alpha * 7 / 10) << 24) |
                                    ((alpha * 2 / 10) << 16) |
                                    ((alpha * 2 / 10) << 8) |
                                    (alpha * 2 / 10);
                                const DWORD yellow_colour = (alpha << 24) |
                                    (alpha << 16) | ((alpha * 82 / 100) << 8) |
                                    (alpha * 10 / 100);
                                auto bar = [&](float x0, float x1, DWORD c) {
                                    if (x1 <= x0)
                                        return;
                                    BadgeVertex b[4] = {
                                        { x0, top, 0, 1, c, 0, 0 },
                                        { x1, top, 0, 1, c, 0, 0 },
                                        { x0, top + height, 0, 1, c, 0, 0 },
                                        { x1, top + height, 0, 1, c, 0, 0 } };
                                    g_device->DrawPrimitiveUP(
                                        D3DPT_TRIANGLESTRIP, 2, b,
                                        sizeof(BadgeVertex));
                                };
                                g_device->SetTexture(0, nullptr);
                                g_device->SetTextureStageState(0,
                                    D3DTSS_COLOROP, D3DTOP_SELECTARG2);
                                g_device->SetTextureStageState(0,
                                    D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
                                bar(left_x, right_x, back_colour);
                                bar(left_x, split, yellow_colour);
                                g_device->SetTexture(0, texture);
                                g_device->SetTextureStageState(0,
                                    D3DTSS_COLOROP, op);
                                g_device->SetTextureStageState(0,
                                    D3DTSS_ALPHAOP, op);
                            }
                        }
                    }
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            g_device->SetViewport(&old_viewport);
            state->Release();
        }

        // Board-mode pick-up ring: yellow around Lara when a hand can take
        // her, green on the floor where she will land, red when there is
        // no floor below.
        void draw_pluck_ring(IDirect3DSurface9* back)
        {
            float points[24][3]{};
            const int state = stereo_same_frame_active()
                ? camera_board_pluck_ring(points) : 0;
            if (!state)
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const DWORD colour = state == 1 ? 0xFFFFD54Au
                               : state == 2 ? 0xFF5AFF66u : 0xFFFF4040u;
            const float eye_w = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * 24 * 2];
            unsigned used = 0;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                float uv[24][2]{};
                bool ok[24]{};
                for (int i = 0; i < 24; ++i)
                    ok[i] = vr_project_head_point(eye, points[i][0],
                        points[i][1], points[i][2], &uv[i][0], &uv[i][1]) &&
                        uv[i][0] > -0.5f && uv[i][0] < 1.5f &&
                        uv[i][1] > -0.5f && uv[i][1] < 1.5f;
                for (int i = 0; i < 24; ++i)
                {
                    const int j = (i + 1) % 24;
                    if (!ok[i] || !ok[j])
                        continue;
                    float ca[2] = { uv[i][0], uv[i][1] };
                    float cb[2] = { uv[j][0], uv[j][1] };
                    if (!clip_eye_segment(ca, cb))
                        continue;
                    lines[used++] = { eye_w * (eye_index + ca[0]),
                        desc.Height * ca[1], 0.0f, 1.0f, colour };
                    lines[used++] = { eye_w * (eye_index + cb[0]),
                        desc.Height * cb[1], 0.0f, 1.0f, colour };
                }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // body_rear_debug: the rear soft body's regions as wireframes.
        void draw_rear_debug(IDirect3DSurface9* back)
        {
            constexpr int kMax = 1900;      // rear ~483, grab zones 640, interact 600
            static float seg[kMax][6];
            static unsigned colours[kMax];
            int count = 0;
            if (stereo_same_frame_active())
            {
                count = camera_rear_debug_lines(seg, colours, kMax);
                // god_zone_debug: the grab zones, drawn the same way.
                count += camera_zone_debug_lines(seg + count, colours + count,
                                                 kMax - count);
                // interact_debug: levers / buttons and the grab zone.
                count += camera_interact_debug_lines(seg + count,
                    colours + count, kMax - count);
            }
            if (count <= 0)
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float eye_w = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * kMax * 2];
            unsigned used = 0;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                for (int i = 0; i < count; ++i)
                {
                    float uv[2][2]{};
                    bool ok = true;
                    for (int e = 0; e < 2 && ok; ++e)
                        ok = vr_project_head_point(eye, seg[i][e * 3],
                            seg[i][e * 3 + 1], seg[i][e * 3 + 2],
                            &uv[e][0], &uv[e][1]) &&
                            uv[e][0] > -0.5f && uv[e][0] < 1.5f &&
                            uv[e][1] > -0.5f && uv[e][1] < 1.5f;
                    if (!ok)
                        continue;
                    float ca[2] = { uv[0][0], uv[0][1] };
                    float cb[2] = { uv[1][0], uv[1][1] };
                    if (!clip_eye_segment(ca, cb))
                        continue;
                    lines[used++] = { eye_w * (eye_index + ca[0]),
                        desc.Height * ca[1], 0.0f, 1.0f, colours[i] };
                    lines[used++] = { eye_w * (eye_index + cb[0]),
                        desc.Height * cb[1], 0.0f, 1.0f, colours[i] };
                }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // Pouch items as outlines: the medipack (white box, red cross) on the
        // chest and the grenade/flare (olive canister) on the belt, or in
        // the hand that holds one. Axis-aligned to the head frame (X right,
        // Y down, Z forward, game units), projected into each eye.
        // A text panel texture (white text on a dark rounded panel), drawn
        // with Direct2D like the icons. w x h pixels; the first line is a
        // larger title.
        IDirect3DTexture9* make_text_texture(const wchar_t* title,
                                             const wchar_t* body, UINT w,
                                             UINT h)
        {
            if (!g_device || !title || !body)
                return nullptr;
            typedef HRESULT(WINAPI* PFN_D2D1CreateFactory)(
                D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*,
                void**);
            typedef HRESULT(WINAPI* PFN_DWriteCreateFactory)(
                DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
            HMODULE d2d = LoadLibraryW(L"d2d1.dll");
            HMODULE dw = LoadLibraryW(L"dwrite.dll");
            auto create_d2d = d2d ? reinterpret_cast<PFN_D2D1CreateFactory>(
                GetProcAddress(d2d, "D2D1CreateFactory")) : nullptr;
            auto create_dw = dw ? reinterpret_cast<PFN_DWriteCreateFactory>(
                GetProcAddress(dw, "DWriteCreateFactory")) : nullptr;
            // gdi32 is not linked; resolve it as make_icon_texture does.
            HMODULE gdi = LoadLibraryW(L"gdi32.dll");
            typedef HBITMAP(WINAPI* PFN_CreateDIBSection)(HDC,
                const BITMAPINFO*, UINT, void**, HANDLE, DWORD);
            typedef HDC(WINAPI* PFN_CreateCompatibleDC)(HDC);
            typedef HGDIOBJ(WINAPI* PFN_SelectObject)(HDC, HGDIOBJ);
            typedef BOOL(WINAPI* PFN_DeleteObject)(HGDIOBJ);
            typedef BOOL(WINAPI* PFN_DeleteDC)(HDC);
            auto create_dib = gdi ? reinterpret_cast<PFN_CreateDIBSection>(
                GetProcAddress(gdi, "CreateDIBSection")) : nullptr;
            auto create_dc = gdi ? reinterpret_cast<PFN_CreateCompatibleDC>(
                GetProcAddress(gdi, "CreateCompatibleDC")) : nullptr;
            auto select = gdi ? reinterpret_cast<PFN_SelectObject>(
                GetProcAddress(gdi, "SelectObject")) : nullptr;
            auto delete_object = gdi ? reinterpret_cast<PFN_DeleteObject>(
                GetProcAddress(gdi, "DeleteObject")) : nullptr;
            auto delete_dc = gdi ? reinterpret_cast<PFN_DeleteDC>(
                GetProcAddress(gdi, "DeleteDC")) : nullptr;
            if (!create_d2d || !create_dw || !create_dib || !create_dc ||
                !select || !delete_object || !delete_dc)
                return nullptr;
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = (LONG)w;
            info.bmiHeader.biHeight = -(LONG)h;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HDC dc = create_dc(nullptr);
            HBITMAP dib = dc ? create_dib(dc, &info, DIB_RGB_COLORS, &bits,
                                          nullptr, 0) : nullptr;
            HGDIOBJ old = dib ? select(dc, dib) : nullptr;
            ID2D1Factory* factory = nullptr;
            IDWriteFactory* write = nullptr;
            ID2D1DCRenderTarget* target = nullptr;
            IDWriteTextFormat* head = nullptr;
            IDWriteTextFormat* text = nullptr;
            ID2D1SolidColorBrush* panel = nullptr;
            ID2D1SolidColorBrush* rim = nullptr;
            ID2D1SolidColorBrush* ink = nullptr;
            ID2D1SolidColorBrush* gold = nullptr;
            bool drawn = false;
            if (bits &&
                SUCCEEDED(create_d2d(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                    __uuidof(ID2D1Factory), nullptr,
                    reinterpret_cast<void**>(&factory))) &&
                SUCCEEDED(create_dw(DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(&write))))
            {
                const D2D1_RENDER_TARGET_PROPERTIES props =
                    D2D1::RenderTargetProperties(
                        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                          D2D1_ALPHA_MODE_PREMULTIPLIED));
                const RECT rect = { 0, 0, (LONG)w, (LONG)h };
                if (SUCCEEDED(factory->CreateDCRenderTarget(&props,
                                                            &target)) &&
                    SUCCEEDED(target->BindDC(dc, &rect)) &&
                    SUCCEEDED(write->CreateTextFormat(L"Segoe UI", nullptr,
                        DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_FONT_STRETCH_NORMAL, h * 0.11f, L"",
                        &head)) &&
                    SUCCEEDED(write->CreateTextFormat(L"Segoe UI", nullptr,
                        DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_FONT_STRETCH_NORMAL, h * 0.072f, L"",
                        &text)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        D2D1::ColorF(0.06f, 0.09f, 0.15f, 0.88f), &panel)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        D2D1::ColorF(0.92f, 0.92f, 0.92f), &rim)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        D2D1::ColorF(0.95f, 0.95f, 0.95f), &ink)) &&
                    SUCCEEDED(target->CreateSolidColorBrush(
                        D2D1::ColorF(1.0f, 0.82f, 0.25f), &gold)))
                {
                    head->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    text->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    text->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                    target->BeginDraw();
                    target->Clear(D2D1::ColorF(0, 0, 0, 0));
                    const D2D1_ROUNDED_RECT tile = D2D1::RoundedRect(
                        D2D1::RectF(6.0f, 6.0f, w - 6.0f, h - 6.0f),
                        h * 0.06f, h * 0.06f);
                    target->FillRoundedRectangle(tile, panel);
                    target->DrawRoundedRectangle(tile, rim, 4.0f);
                    target->DrawText(title, (UINT32)wcslen(title), head,
                        D2D1::RectF(20.0f, h * 0.05f, w - 20.0f, h * 0.20f),
                        gold);
                    target->DrawText(body, (UINT32)wcslen(body), text,
                        D2D1::RectF(30.0f, h * 0.22f, w - 30.0f, h - 20.0f),
                        ink);
                    drawn = SUCCEEDED(target->EndDraw());
                }
            }
            if (gold) gold->Release();
            if (ink) ink->Release();
            if (rim) rim->Release();
            if (panel) panel->Release();
            if (text) text->Release();
            if (head) head->Release();
            if (target) target->Release();
            if (write) write->Release();
            if (factory) factory->Release();
            IDirect3DTexture9* texture = nullptr;
            if (drawn && SUCCEEDED(g_device->CreateTexture(w, h, 1, 0,
                    D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
            {
                D3DLOCKED_RECT locked{};
                if (SUCCEEDED(texture->LockRect(0, &locked, nullptr, 0)))
                {
                    for (UINT y = 0; y < h; ++y)
                        memcpy(static_cast<unsigned char*>(locked.pBits) +
                                   y * locked.Pitch,
                               static_cast<unsigned char*>(bits) + y * w * 4,
                               w * 4);
                    texture->UnlockRect(0);
                }
                else
                {
                    texture->Release();
                    texture = nullptr;
                }
            }
            if (old)
                select(dc, old);
            if (dib)
                delete_object(dib);
            if (dc)
                delete_dc(dc);
            return texture;
        }

        // Holster setup instructions (user, 2026-10-04): a panel floating
        // 0.6 m in front (yaw-only body frame), saying what each hand holds
        // and how to place it. Rebuilt when the text changes.
        IDirect3DTexture9* g_tuning_panel = nullptr;
        wchar_t g_tuning_panel_text[1024] = {};

        // A text panel floating in front of the player (yaw-only body frame),
        // drawn over the finished frame in both eyes.
        void draw_world_panel_at(IDirect3DSurface9* back,
                                 const D3DSURFACE_DESC& desc,
                                 IDirect3DTexture9* texture,
                                 const float centre[3], float half_w,
                                 float half_h);

        void draw_world_panel(IDirect3DSurface9* back,
                              const D3DSURFACE_DESC& desc,
                              IDirect3DTexture9* texture, float up,
                              float forward, float half_w_metres,
                              float half_h_metres)
        {
            const float metre = tune_world_scale();
            float centre[3]{};
            if (!texture || !(metre > 0.0f) ||
                !vr_body_point_head_position(0.0f, up, forward, centre))
                return;
            draw_world_panel_at(back, desc, texture, centre,
                                half_w_metres * metre, half_h_metres * metre);
        }

        // A head-facing textured quad at a head-frame point (game units).
        void draw_world_panel_at(IDirect3DSurface9* back,
                                 const D3DSURFACE_DESC& desc,
                                 IDirect3DTexture9* texture,
                                 const float centre[3], float half_w,
                                 float half_h)
        {
            if (!texture)
                return;
            const float eye_w = desc.Width * 0.5f;
            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            IDirect3DSurface9* old_target = nullptr;
            g_device->GetRenderTarget(0, &old_target);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE |
                                 D3DFVF_TEX1);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
                g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MAGFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MIPFILTER,
                                          D3DTEXF_NONE);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSU,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSV,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_MODULATE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_MODULATE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
                g_device->SetTextureStageState(0,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                g_device->SetTexture(0, texture);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    const float corner[4][2] = {
                        { -1.0f, -1.0f }, { 1.0f, -1.0f },
                        { -1.0f, 1.0f }, { 1.0f, 1.0f } };
                    for (int eye_index = 0; eye_index < 2; ++eye_index)
                    {
                        const Eye eye = eye_index ? EyeRight : EyeLeft;
                        BadgeVertex quad[4]{};
                        bool ok = true;
                        for (int k = 0; k < 4 && ok; ++k)
                        {
                            float u = 0.0f, v = 0.0f;
                            ok = vr_project_head_point(eye,
                                centre[0] + corner[k][0] * half_w,
                                centre[1] + corner[k][1] * half_h,
                                centre[2], &u, &v) && u > -1.0f &&
                                u < 2.0f && v > -1.0f && v < 2.0f;
                            quad[k] = { eye_width_px(eye_w, eye_index, u),
                                desc.Height * v, 0.0f, 1.0f, 0xFFFFFFFFu,
                                corner[k][0] > 0.0f ? 1.0f : 0.0f,
                                corner[k][1] > 0.0f ? 1.0f : 0.0f };
                        }
                        if (!ok)
                            continue;
                        const RECT scissor = {
                            (LONG)(eye_w * eye_index), 0,
                            (LONG)(eye_w * (eye_index + 1)),
                            (LONG)desc.Height };
                        g_device->SetScissorRect(&scissor);
                        g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2,
                            quad, sizeof(BadgeVertex));
                    }
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            state->Apply();
            state->Release();
        }

        // The settings overlay (proxy/overlay.cpp) in the headset: a square
        // panel world-locked in the room, placed in front of the head (from
        // [vr] overlay_vr_*) when it opens, at a recentre, or when one of
        // those settings changes (so a slider shows its effect where you
        // look), and left there so it can be read by leaning and looking
        // round. Drawn over everything, both eyes, perspective-correct.
        struct SettingsPanel
        {
            bool placed = false;
            unsigned open_count = 0;
            unsigned recentre = 0;
            float distance = 0.0f, yaw = 0.0f, pitch = 0.0f;
            MenuPanelPose pose{};
        };
        SettingsPanel g_settings_panel;

        // eye_count 2: side by side, one half each; 1: the whole surface
        // seen through the left eye's projection (mono).
        // eye_count 2: side by side; 1: the whole surface is first_eye's
        // (mono uses the left; the alternating path the eye just drawn).
        void draw_settings_panel(IDirect3DSurface9* back, int eye_count,
                                 int first_eye = 0)
        {
            if (!g_device || !back || !overlay_open())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            SettingsPanel& panel = g_settings_panel;
            const Config& c = config();
            float head[3]{}, fx = 0.0f, fz = 0.0f;
            if (vr_head_tracking_level(head, &fx, &fz) &&
                (!panel.placed || panel.open_count != overlay_open_count() ||
                 panel.recentre != vr_recenter_generation() ||
                 panel.distance != c.overlay_vr_distance ||
                 panel.yaw != c.overlay_vr_yaw_degrees ||
                 panel.pitch != c.overlay_vr_pitch_degrees))
            {
                if (menu_panel_place(head, fx, fz, c.overlay_vr_distance,
                                     c.overlay_vr_yaw_degrees,
                                     c.overlay_vr_pitch_degrees, &panel.pose))
                {
                    panel.placed = true;
                    panel.open_count = overlay_open_count();
                    panel.recentre = vr_recenter_generation();
                    panel.distance = c.overlay_vr_distance;
                    panel.yaw = c.overlay_vr_yaw_degrees;
                    panel.pitch = c.overlay_vr_pitch_degrees;
                }
            }
            if (!panel.placed)
                return;
            float corner[4][3];
            const float half = menu_panel_half_size(c.overlay_vr_distance,
                                                    c.overlay_vr_width_degrees);
            menu_panel_corners(panel.pose, half, corner);

            // The pointer (1.1.0): the main hand's forward ray (-z of its
            // pose) onto the panel's plane; the hit goes to the overlay as
            // its mouse, the trigger as its button.
            const bool main_left = config().left_handed;
            float ray_from[3]{}, ray_to[3]{};
            bool ray = false, hit = false;
            {
                float pos[3], rot[9];
                if (vr_pointer_tracking_pose(main_left, pos, rot))
                {
                    const float d[3] = { -rot[2], -rot[5], -rot[8] };
                    const float* r = panel.pose.right;
                    const float* u = panel.pose.up;
                    const float n[3] = { r[1] * u[2] - r[2] * u[1],
                                         r[2] * u[0] - r[0] * u[2],
                                         r[0] * u[1] - r[1] * u[0] };
                    const float denom = d[0] * n[0] + d[1] * n[1] + d[2] * n[2];
                    for (int k = 0; k < 3; ++k)
                    {
                        ray_from[k] = pos[k];
                        ray_to[k] = pos[k] + d[k] * 0.6f;
                    }
                    ray = true;
                    if (fabsf(denom) > 1e-4f)
                    {
                        const float* ctr = panel.pose.centre;
                        const float t = ((ctr[0] - pos[0]) * n[0] +
                                         (ctr[1] - pos[1]) * n[1] +
                                         (ctr[2] - pos[2]) * n[2]) / denom;
                        if (t > 0.0f)
                        {
                            float p[3], l[3];
                            for (int k = 0; k < 3; ++k)
                            {
                                p[k] = pos[k] + d[k] * t;
                                l[k] = p[k] - ctr[k];
                            }
                            const float pu = 0.5f + (l[0] * r[0] + l[1] * r[1] +
                                                     l[2] * r[2]) / (2.0f * half);
                            const float pv = 0.5f - (l[0] * u[0] + l[1] * u[1] +
                                                     l[2] * u[2]) / (2.0f * half);
                            if (pu >= 0.0f && pu <= 1.0f && pv >= 0.0f &&
                                pv <= 1.0f)
                            {
                                hit = true;
                                for (int k = 0; k < 3; ++k)
                                    ray_to[k] = p[k];
                                OverlayPointer pointer{};
                                pointer.u = pu;
                                pointer.v = pv;
                                pointer.down = xr_input_trigger(main_left ? 0 : 1) > 0.6f;
                                overlay_set_pointer(pointer);
                            }
                        }
                    }
                }
            }

            IDirect3DTexture9* texture = overlay_vr_texture();
            if (!texture)
                return;

            const float eye_w = (float)desc.Width / (float)eye_count;
            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
                return;
            state->Capture();
            IDirect3DSurface9* old_target = nullptr;
            IDirect3DSurface9* old_depth = nullptr;
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetDepthStencilSurface(&old_depth);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                g_device->SetDepthStencilSurface(nullptr);
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE |
                                 D3DFVF_TEX1);
                g_device->SetRenderState(D3DRS_ZENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,
                                         FALSE);
                // The panel is premultiplied (overlay.cpp render_to).
                g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
                g_device->SetRenderState(D3DRS_DESTBLEND,
                                         D3DBLEND_INVSRCALPHA);
                g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x7);
                g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MAGFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MIPFILTER,
                                          D3DTEXF_NONE);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSU,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSV,
                                          D3DTADDRESS_CLAMP);
                g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_SELECTARG1);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG1);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
                g_device->SetTextureStageState(0,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                g_device->SetTexture(0, texture);
                for (DWORD s = 1; s < 8; ++s)
                    g_device->SetTexture(s, nullptr);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    const float tex[4][2] = {
                        { 0.0f, 0.0f }, { 1.0f, 0.0f },
                        { 0.0f, 1.0f }, { 1.0f, 1.0f } };
                    for (int eye_index = 0; eye_index < eye_count;
                         ++eye_index)
                    {
                        const Eye eye = (eye_index + first_eye) ? EyeRight
                                                                : EyeLeft;
                        BadgeVertex quad[4]{};
                        bool ok = true;
                        for (int k = 0; k < 4 && ok; ++k)
                        {
                            float u = 0.0f, v = 0.0f, depth = 0.0f;
                            // Pre-transformed vertices are not clipped at
                            // the near plane: a corner behind the eye would
                            // fold the quad over, so that eye goes without.
                            ok = vr_project_tracking_point(eye, corner[k],
                                     &u, &v, &depth) && depth > 0.05f;
                            // rhw = 1 / depth: perspective-correct texture
                            // across a panel seen at an angle.
                            quad[k] = { eye_width_px(eye_w, eye_index, u),
                                desc.Height * v, 0.0f, 1.0f / depth,
                                0xFFFFFFFFu, tex[k][0], tex[k][1] };
                        }
                        if (!ok)
                            continue;
                        const RECT scissor = {
                            (LONG)(eye_w * eye_index), 0,
                            (LONG)(eye_w * (eye_index + 1)),
                            (LONG)desc.Height };
                        g_device->SetScissorRect(&scissor);
                        g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2,
                            quad, sizeof(BadgeVertex));
                    }
                    g_device->EndScene();
                }
            }
            if (old_target)
            {
                g_device->SetRenderTarget(0, old_target);
                old_target->Release();
            }
            g_device->SetDepthStencilSurface(old_depth);
            if (old_depth)
                old_depth->Release();
            state->Apply();
            state->Release();
            // The laser, from the main hand to the panel (or 0.6 m out).
            if (ray)
            {
                static DebugLineVertex lines[2 * 2 * 2];
                unsigned used = 0;
                const DWORD colour = hit ? 0xFF60E0FFu : 0xFF6080A0u;
                for (int eye_index = 0; eye_index < eye_count; ++eye_index)
                {
                    const Eye eye = (eye_index + first_eye) ? EyeRight : EyeLeft;
                    float uv[2][2], depth = 0.0f;
                    if (!vr_project_tracking_point(eye, ray_from, &uv[0][0],
                                                   &uv[0][1], &depth) ||
                        depth <= 0.05f ||
                        !vr_project_tracking_point(eye, ray_to, &uv[1][0],
                                                   &uv[1][1], &depth) ||
                        depth <= 0.05f || !clip_eye_segment(uv[0], uv[1]))
                        continue;
                    for (int offset = 0; offset < 2; ++offset)
                    {
                        lines[used++] = { eye_width_px(eye_w, eye_index, uv[0][0]) +
                                          offset, desc.Height * uv[0][1], 0.0f,
                                          1.0f, colour };
                        lines[used++] = { eye_width_px(eye_w, eye_index, uv[1][0]) +
                                          offset, desc.Height * uv[1][1], 0.0f,
                                          1.0f, colour };
                    }
                }
                if (used)
                    draw_hand_lines(back, desc, lines, used);
            }
        }

        // The ray at the game's own menus, and a dot where it lands.
        void draw_menu_pointer(IDirect3DSurface9* back)
        {
            MenuPointer ray{};
            const float fade = vr_input_menu_pointer_fade();
            if (!g_device || fade <= 0.01f || overlay_open() ||
                vr_submit_imgui_pointing() ||
                !vr_menu_pointer(vr_input_menu_pointer_left(), &ray))
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 || !desc.Height)
                return;
            static DebugLineVertex lines[2 * (3 + 7) * 2];
            unsigned used = 0;
            const float eye_w = desc.Width * 0.5f;
            const DWORD alpha = (DWORD)(fade * 255.0f + 0.5f) << 24;
            const DWORD colour = alpha | (ray.hit ? 0xFFD890u : 0x806C48u);
            const DWORD dot = alpha | 0xFFFFFFu;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                float uv[2][2], end[2], depth = 0.0f;
                if (!vr_project_tracking_point(eye, ray.from, &uv[0][0],
                                               &uv[0][1], &depth) ||
                    depth <= 0.05f ||
                    !vr_project_tracking_point(eye, ray.to, &uv[1][0],
                                               &uv[1][1], &depth) ||
                    depth <= 0.05f)
                    continue;
                end[0] = uv[1][0];
                end[1] = uv[1][1];
                if (clip_eye_segment(uv[0], uv[1]))
                    for (int offset = -1; offset <= 1; ++offset)
                    {
                        lines[used++] = { eye_w * (eye_index + uv[0][0]) +
                                          offset, desc.Height * uv[0][1],
                                          0.0f, 1.0f, colour };
                        lines[used++] = { eye_w * (eye_index + uv[1][0]) +
                                          offset, desc.Height * uv[1][1],
                                          0.0f, 1.0f, colour };
                    }
                if (!ray.hit)
                    continue;
                for (int row = -3; row <= 3; ++row)
                {
                    const float half = sqrtf(12.5f - (float)(row * row));
                    float a[2] = { end[0] - half / eye_w,
                                   end[1] + (float)row / desc.Height };
                    float b[2] = { end[0] + half / eye_w, a[1] };
                    if (!clip_eye_segment(a, b))
                        continue;
                    lines[used++] = { eye_w * (eye_index + a[0]),
                                      desc.Height * a[1], 0.0f, 1.0f,
                                      dot };
                    lines[used++] = { eye_w * (eye_index + b[0]),
                                      desc.Height * b[1], 0.0f, 1.0f,
                                      dot };
                }
            }
            if (used)
                draw_hand_lines(back, desc, lines, used, fade < 1.0f);
        }

        void draw_gear_tuning_panel(IDirect3DSurface9* back)
        {
            if (!g_device || !stereo_same_frame_active() ||
                !tune_gear_tuning_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale();
            if (!(metre > 0.0f))
                return;
            // In the game's language (lang.cpp).
            wchar_t hands[2][192]{};
            for (int hand = 0; hand < 2; ++hand)
            {
                const int gear = tune_gear_tuning_slot(hand);
                if (gear < 0)
                    wcscpy_s(hands[hand], trw(hand
                        ? L"Right hand: nothing this step"
                        : L"Left hand: nothing this step"));
                else
                {
                    wchar_t item[128]{};
                    MultiByteToWideChar(CP_UTF8, 0,
                                        tr(tune_gear_name(gear)), -1, item,
                                        (int)_countof(item));
                    swprintf_s(hands[hand], trw(hand ? L"Right hand: %s"
                                                     : L"Left hand: %s"),
                               item);
                    if (tune_gear_tuning_placed(gear))
                        wcscat_s(hands[hand], trw(L"  (placed)"));
                }
            }
            wchar_t step[96]{};
            swprintf_s(step, trw(L"Step %d of %d"),
                       tune_gear_tuning_step() + 1,
                       tune_gear_tuning_step_count());
            wchar_t body[1024]{};
            swprintf_s(body, L"%s\n%s\n%s\n\n%s\n%s", step, hands[0],
                hands[1],
                trw(L"Move each item to where it feels comfortable on your "
                    L"body and pull that hand's trigger to place it. Pull "
                    L"again to pick it back up."),
                trw(L"The last item saves. Press the menu button (left "
                    L"stick) to cancel."));
            if (!g_tuning_panel || wcscmp(body, g_tuning_panel_text) != 0)
            {
                if (g_tuning_panel)
                {
                    g_tuning_panel->Release();
                    g_tuning_panel = nullptr;
                }
                wcscpy_s(g_tuning_panel_text, body);
                g_tuning_panel = make_text_texture(trw(L"VR Holster Setup"),
                                                   body,
                                                   1024, 640);
                if (!g_tuning_panel)
                {
                    static bool reported = false;
                    if (!reported)
                    {
                        reported = true;
                        log("submit: holster setup panel could not be built "
                            "(Direct2D text); placement still works");
                    }
                    return;
                }
            }
            draw_world_panel(back, desc, g_tuning_panel, -0.05f, 0.60f,
                             0.25f, 0.156f);
        }

        // Pistol aim target (calibration step 2): concentric rings and a
        // cross 4 m ahead, fixed in the room, drawn over everything.
        void draw_calibration_target(IDirect3DSurface9* back)
        {
            float centre[3];
            if (!vr_hand_calibration_target(centre))
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale() * tune_move_scale();
            if (!(metre > 0.0f))
                return;
            // Billboard axes facing the eye: right and up across the view
            // ray (engine head space: y down).
            const float distance = sqrtf(centre[0] * centre[0] +
                centre[1] * centre[1] + centre[2] * centre[2]);
            if (distance < 1.0f)
                return;
            const float view[3] = { centre[0] / distance,
                centre[1] / distance, centre[2] / distance };
            float right[3] = { view[2], 0.0f, -view[0] };
            const float rl = sqrtf(right[0] * right[0] + right[2] * right[2]);
            if (rl < 1.0e-4f)
                return;
            right[0] /= rl;
            right[2] /= rl;
            const float up[3] = {
                view[1] * right[2] - view[2] * right[1],
                view[2] * right[0] - view[0] * right[2],
                view[0] * right[1] - view[1] * right[0] };
            const float eye_width = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * 2 * 120];
            unsigned used = 0;
            const auto point = [&](float x, float y, float out[3]) {
                for (int k = 0; k < 3; ++k)
                    out[k] = centre[k] + (right[k] * x + up[k] * y) * metre;
            };
            const auto segment = [&](const float a[3], const float b[3],
                                     DWORD colour)
            {
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    float ua = 0, va = 0, ub = 0, vb = 0;
                    if (used + 2 > _countof(lines) ||
                        !vr_project_head_point(eye, a[0], a[1], a[2],
                                               &ua, &va) ||
                        !vr_project_head_point(eye, b[0], b[1], b[2],
                                               &ub, &vb) ||
                        ua < 0.0f || ua > 1.0f || ub < 0.0f || ub > 1.0f ||
                        va < 0.0f || va > 1.0f || vb < 0.0f || vb > 1.0f)
                        continue;
                    lines[used++] = { eye_width * (eye_index + ua),
                                      desc.Height * va, 0.0f, 1.0f, colour };
                    lines[used++] = { eye_width * (eye_index + ub),
                                      desc.Height * vb, 0.0f, 1.0f, colour };
                }
            };
            const float radii[3] = { 0.03f, 0.12f, 0.24f };
            const DWORD ring_colour[3] = {
                0xFFFF3030u, 0xFFFFFFFFu, 0xFFFFB25Au };
            for (int r = 0; r < 3; ++r)
                for (int i = 0; i < 24; ++i)
                {
                    const float a0 = 6.2831853f * i / 24.0f;
                    const float a1 = 6.2831853f * (i + 1) / 24.0f;
                    float p0[3], p1[3];
                    point(radii[r] * cosf(a0), radii[r] * sinf(a0), p0);
                    point(radii[r] * cosf(a1), radii[r] * sinf(a1), p1);
                    segment(p0, p1, ring_colour[r]);
                }
            float p0[3], p1[3];
            point(-0.30f, 0.0f, p0);
            point(0.30f, 0.0f, p1);
            segment(p0, p1, 0xFFFFFFFFu);
            point(0.0f, -0.30f, p0);
            point(0.0f, 0.30f, p1);
            segment(p0, p1, 0xFFFFFFFFu);
            draw_hand_lines(back, desc, lines, used);
        }

        // Hand calibration guide (user test 2026-10-06: without one it was
        // hard to see what was being lined up). Each unlocked controller is
        // drawn as a wire box where it really is: centred on the palm (the
        // SteamVR grip origin), turned with the controller itself, with a
        // long arrow where it points and a short one for its top.
        void draw_hand_calibration_controllers(IDirect3DSurface9* back)
        {
            if (!stereo_same_frame_active() || !vr_hand_calibration_active())
                return;
            if (vr_hand_calibration_step() == 1)
            {
                draw_calibration_target(back);
                return;
            }
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale() * tune_move_scale();
            if (!(metre > 0.0f))
                return;
            const float eye_width = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * 2 * 24 * 2];
            unsigned used = 0;
            for (int hand = 0; hand < 2; ++hand)
            {
                const bool left = hand == 0;
                Mat4 grip, device;
                if (vr_hand_calibration_locked(left) ||
                    !vr_controller_grip_uncorrected_head_pose(left, &grip) ||
                    !vr_controller_head_pose(left, &device))
                    continue;
                // Controller axes in head space (engine: x right, y down,
                // z forward); the box sits at the palm.
                float axis[3][3]{};
                for (int a = 0; a < 3; ++a)
                {
                    float length = 0.0f;
                    for (int k = 0; k < 3; ++k)
                        length += device.m[a][k] * device.m[a][k];
                    length = sqrtf(length);
                    if (length < 1.0e-6f)
                        break;
                    for (int k = 0; k < 3; ++k)
                        axis[a][k] = device.m[a][k] / length;
                }
                const float* centre = grip.m[3];
                // (right, down, forward) metres -> head-space point.
                const auto point = [&](float x, float y, float z, float out[3])
                {
                    for (int k = 0; k < 3; ++k)
                        out[k] = centre[k] + (x * axis[0][k] +
                                 y * axis[1][k] + z * axis[2][k]) * metre;
                };
                const DWORD colour = left ? 0xFF55DFFFu : 0xFFFFB25Au;
                const DWORD pointer = 0xFFFFFF55u;
                const DWORD top = 0xFF66FF66u;
                // Segments in controller metres: box edges, then arrows.
                const float hx = 0.022f, hy = 0.025f, hz = 0.06f;
                float seg[24][2][3]{};
                int n = 0;
                const auto add = [&](float x0, float y0, float z0,
                                     float x1, float y1, float z1)
                {
                    if (n >= 24)
                        return;
                    seg[n][0][0] = x0; seg[n][0][1] = y0; seg[n][0][2] = z0;
                    seg[n][1][0] = x1; seg[n][1][1] = y1; seg[n][1][2] = z1;
                    ++n;
                };
                for (int s = -1; s <= 1; s += 2)
                    for (int t = -1; t <= 1; t += 2)
                    {
                        add(-hx, s * hy, t * hz, hx, s * hy, t * hz);
                        add(s * hx, -hy, t * hz, s * hx, hy, t * hz);
                        add(s * hx, t * hy, -hz, s * hx, t * hy, hz);
                    }
                const int box_edges = n;
                add(0, 0, 0, 0, 0, 0.22f);                  // points
                add(0, 0, 0.22f, -0.018f, 0, 0.19f);
                add(0, 0, 0.22f, 0.018f, 0, 0.19f);
                const int pointer_end = n;
                add(0, 0, 0, 0, -0.09f, 0);                 // top
                add(0, -0.09f, 0, 0, -0.07f, -0.015f);
                add(0, -0.09f, 0, 0, -0.07f, 0.015f);
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    for (int i = 0; i < n; ++i)
                    {
                        float a[3], b[3], ua = 0, va = 0, ub = 0, vb = 0;
                        point(seg[i][0][0], seg[i][0][1], seg[i][0][2], a);
                        point(seg[i][1][0], seg[i][1][1], seg[i][1][2], b);
                        if (!vr_project_head_point(eye, a[0], a[1], a[2],
                                                   &ua, &va) ||
                            !vr_project_head_point(eye, b[0], b[1], b[2],
                                                   &ub, &vb) ||
                            ua < 0.0f || ua > 1.0f || ub < 0.0f ||
                            ub > 1.0f || va < 0.0f || va > 1.0f ||
                            vb < 0.0f || vb > 1.0f ||
                            used + 2 > _countof(lines))
                            continue;
                        const DWORD c = i < box_edges ? colour
                                      : i < pointer_end ? pointer : top;
                        lines[used++] = { eye_width * (eye_index + ua),
                                          desc.Height * va, 0.0f, 1.0f, c };
                        lines[used++] = { eye_width * (eye_index + ub),
                                          desc.Height * vb, 0.0f, 1.0f, c };
                    }
                }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // vr_submit_notice: shown for kNoticeMs, rebuilt when it changes.
        IDirect3DTexture9* g_notice_panel = nullptr;
        wchar_t g_notice_title[64] = {};
        wchar_t g_notice_body[768] = {};
        bool g_notice_dirty = false;
        ULONGLONG g_notice_at = 0;
        const ULONGLONG kNoticeMs = 6000;

        void draw_notice_panel(IDirect3DSurface9* back)
        {
            if (!g_device || !g_notice_at || !stereo_same_frame_active())
                return;
            if (GetTickCount64() - g_notice_at > kNoticeMs)
            {
                g_notice_at = 0;
                return;
            }
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            if (g_notice_dirty || !g_notice_panel)
            {
                g_notice_dirty = false;
                if (g_notice_panel)
                {
                    g_notice_panel->Release();
                    g_notice_panel = nullptr;
                }
                g_notice_panel = make_text_texture(g_notice_title,
                                                   g_notice_body, 1024, 400);
                if (!g_notice_panel)
                {
                    g_notice_at = 0;
                    log("submit: notice panel could not be built (Direct2D "
                        "text)");
                    return;
                }
            }
            draw_world_panel(back, desc, g_notice_panel, 0.0f, 0.75f,
                             0.25f, 0.0977f);
        }

        // Hand ruler ([developer] hand_ruler): the left controller's true
        // grip (palm) pose as a box with axes, a crosshair at the right
        // controller's tracked origin (its tip), the line between them with
        // centimetre ticks, and a panel reading the distance in real cm --
        // total and along the left controller's right / up / forward axes.
        // Real units throughout (head space / world_scale x move_scale), so
        // classic and board read the same for the same physical layout.
        IDirect3DTexture9* g_ruler_panel = nullptr;
        wchar_t g_ruler_text[256] = {};

        void draw_hand_ruler(IDirect3DSurface9* back)
        {
            if (!g_device || !stereo_same_frame_active() ||
                !tune_hand_ruler_enabled())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale() * tune_move_scale();
            Mat4 grip, left_device, right_device;
            if (!(metre > 0.0f) ||
                !vr_controller_grip_uncorrected_head_pose(true, &grip) ||
                !vr_controller_head_pose(true, &left_device) ||
                !vr_controller_head_pose(false, &right_device))
                return;
            float axis[3][3]{};
            for (int a = 0; a < 3; ++a)
            {
                float length = 0.0f;
                for (int k = 0; k < 3; ++k)
                    length += left_device.m[a][k] * left_device.m[a][k];
                length = sqrtf(length);
                if (length < 1.0e-6f)
                    return;
                for (int k = 0; k < 3; ++k)
                    axis[a][k] = left_device.m[a][k] / length;
            }
            const float* origin = grip.m[3];
            const float* tip = right_device.m[3];
            float d[3];
            for (int k = 0; k < 3; ++k)
                d[k] = (tip[k] - origin[k]) / metre;
            const float total = sqrtf(d[0] * d[0] + d[1] * d[1] +
                                      d[2] * d[2]);
            // Along the left controller: right (+x), up (-y), forward (+z).
            const float along[3] = {
                d[0] * axis[0][0] + d[1] * axis[0][1] + d[2] * axis[0][2],
                -(d[0] * axis[1][0] + d[1] * axis[1][1] + d[2] * axis[1][2]),
                d[0] * axis[2][0] + d[1] * axis[2][1] + d[2] * axis[2][2] };

            const float eye_width = desc.Width * 0.5f;
            static DebugLineVertex lines[2 * 2 * 160];
            unsigned used = 0;
            const auto segment = [&](const float a[3], const float b[3],
                                     DWORD colour)
            {
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    float ua = 0, va = 0, ub = 0, vb = 0;
                    if (used + 2 > _countof(lines) ||
                        !vr_project_head_point(eye, a[0], a[1], a[2],
                                               &ua, &va) ||
                        !vr_project_head_point(eye, b[0], b[1], b[2],
                                               &ub, &vb) ||
                        ua < 0.0f || ua > 1.0f || ub < 0.0f || ub > 1.0f ||
                        va < 0.0f || va > 1.0f || vb < 0.0f || vb > 1.0f)
                        continue;
                    lines[used++] = { eye_width * (eye_index + ua),
                                      desc.Height * va, 0.0f, 1.0f, colour };
                    lines[used++] = { eye_width * (eye_index + ub),
                                      desc.Height * vb, 0.0f, 1.0f, colour };
                }
            };
            // Left palm: axes 4 cm (red right, green up, blue forward).
            const DWORD axis_colour[3] = {
                0xFFFF5555u, 0xFF66FF66u, 0xFF6688FFu };
            for (int a = 0; a < 3; ++a)
            {
                float end[3];
                const float sign = a == 1 ? -1.0f : 1.0f;
                for (int k = 0; k < 3; ++k)
                    end[k] = origin[k] + sign * axis[a][k] * 0.04f * metre;
                segment(origin, end, axis_colour[a]);
            }
            // Right tip: a 2 cm crosshair.
            for (int a = 0; a < 3; ++a)
            {
                float p0[3], p1[3];
                for (int k = 0; k < 3; ++k)
                {
                    p0[k] = tip[k] - axis[a][k] * 0.01f * metre;
                    p1[k] = tip[k] + axis[a][k] * 0.01f * metre;
                }
                segment(p0, p1, 0xFFFFFF55u);
            }
            // The ruler, with ticks across it every cm (5 cm longer).
            segment(origin, tip, 0xFFF0F0F0u);
            if (total > 0.005f)
            {
                float dir[3], side[3];
                for (int k = 0; k < 3; ++k)
                    dir[k] = d[k] / total;
                // Across the ruler, roughly in the left controller's up.
                const float* up = axis[1];
                const float dot = up[0] * dir[0] + up[1] * dir[1] +
                                  up[2] * dir[2];
                float len = 0.0f;
                for (int k = 0; k < 3; ++k)
                {
                    side[k] = up[k] - dot * dir[k];
                    len += side[k] * side[k];
                }
                len = sqrtf(len);
                if (len > 1.0e-4f)
                {
                    for (float& s : side)
                        s /= len;
                    const int ticks = (int)(total * 100.0f);
                    for (int i = 1; i <= ticks && i <= 100; ++i)
                    {
                        const float half = (i % 5 == 0 ? 0.008f : 0.004f) *
                                           metre;
                        float centre[3], p0[3], p1[3];
                        for (int k = 0; k < 3; ++k)
                        {
                            centre[k] = origin[k] + dir[k] * 0.01f * i *
                                                    metre;
                            p0[k] = centre[k] - side[k] * half;
                            p1[k] = centre[k] + side[k] * half;
                        }
                        segment(p0, p1, i % 5 == 0 ? 0xFFFFB25Au
                                                   : 0xFFC0C0C0u);
                    }
                }
            }
            draw_hand_lines(back, desc, lines, used);

            // Readout, rounded to 0.5 cm so the panel is not rebuilt every
            // frame; logged when it changes.
            const auto half_cm = [](float metres) {
                return floorf(metres * 200.0f + 0.5f) / 2.0f;
            };
            wchar_t text[256]{};
            swprintf_s(text,
                L"Left palm (box) to right controller tip (yellow):\n"
                L"%.1f cm\n\nforward %+.1f   up %+.1f   right %+.1f cm\n"
                L"(along the left controller; view %S)",
                half_cm(total), half_cm(along[2]), half_cm(along[1]),
                half_cm(along[0]),
                camera_first_person_active() ? "first person"
                : camera_third_person_mode() == 2 ? "board"
                : camera_third_person_mode() == 1 ? "shoulder" : "classic");
            if (!g_ruler_panel || wcscmp(text, g_ruler_text) != 0)
            {
                if (g_ruler_panel)
                {
                    g_ruler_panel->Release();
                    g_ruler_panel = nullptr;
                }
                wcscpy_s(g_ruler_text, text);
                g_ruler_panel = make_text_texture(L"Hand Ruler", text,
                                                  1024, 400);
                static DWORD last_log = 0;
                if (GetTickCount() - last_log > 500)
                {
                    last_log = GetTickCount();
                    log("ruler: %.1f cm (forward %+.1f, up %+.1f, right "
                        "%+.1f) view %s", total * 100.0f, along[2] * 100.0f,
                        along[1] * 100.0f, along[0] * 100.0f,
                        camera_first_person_active() ? "first person"
                        : camera_third_person_mode() == 2 ? "board"
                        : camera_third_person_mode() == 1 ? "shoulder"
                                                          : "classic");
                }
            }
            draw_world_panel(back, desc, g_ruler_panel, 0.22f, 0.85f,
                             0.25f, 0.0977f);
        }

        // Hand calibration instructions, above the held-out hands.
        IDirect3DTexture9* g_calibration_panel = nullptr;
        wchar_t g_calibration_panel_text[1024] = {};

        void draw_hand_calibration_panel(IDirect3DSurface9* back)
        {
            if (!g_device || !stereo_same_frame_active() ||
                !vr_hand_calibration_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            // In the game's language (lang.cpp).
            wchar_t body[1024]{};
            if (vr_hand_calibration_step() == 1)
            {
                wchar_t aim[512]{};
                swprintf_s(aim, trw(L"Point your %s pistol at the target "
                    L"ahead, lining up its sights the way you would aim, "
                    L"then pull that trigger. Your aim is saved for both "
                    L"hands."),
                    trw(config().left_handed ? L"left" : L"right"));
                swprintf_s(body, L"%s\n%s\n\n%s\n%s",
                    trw(L"Step 2: pistol aim"), aim,
                    trw(L"A: skip (keep your current aim)"),
                    trw(L"Menu button: stop here"));
            }
            else
            {
                wchar_t state[256]{};
                swprintf_s(state, trw(L"Left hand: %s     Right hand: %s"),
                    trw(vr_hand_calibration_locked(true) ? L"locked"
                                                         : L"squeeze grip"),
                    trw(vr_hand_calibration_locked(false) ? L"locked"
                                                          : L"squeeze grip"));
                swprintf_s(body, L"%s\n%s\n%s\n\n%s\n%s",
                    trw(L"Step 1: hand alignment"),
                    trw(L"The boxes are your controllers: yellow arrow where "
                        L"it points, green arrow its top. Move each one to "
                        L"where it should sit in Lara's hand, then squeeze "
                        L"its grip to lock it."),
                    state,
                    trw(L"A: skip (keep your current alignment)"),
                    trw(L"Menu button: stop here"));
            }
            if (!g_calibration_panel ||
                wcscmp(body, g_calibration_panel_text) != 0)
            {
                if (g_calibration_panel)
                {
                    g_calibration_panel->Release();
                    g_calibration_panel = nullptr;
                }
                wcscpy_s(g_calibration_panel_text, body);
                g_calibration_panel = make_text_texture(
                    trw(L"VR Hand Calibration"), body, 1024, 640);
            }
            // Higher during the aim step, clear of the target below it.
            draw_world_panel(back, desc, g_calibration_panel,
                             vr_hand_calibration_step() == 1 ? 0.26f : 0.14f,
                             0.80f, 0.25f, 0.156f);
        }

        // Motorbike handlebar grab points (user 2026-10-11): a small ring
        // pair where Lara's hand holds each bar -- yellow, green in reach;
        // hidden while held.
        void draw_bike_bars(IDirect3DSurface9* back)
        {
            if (!config().bike_handlebar_markers ||
                !stereo_same_frame_active() || !camera_first_person_active())
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale();
            if (!(metre > 0.0f))
                return;
            static DebugLineVertex lines[2 * 2 * 2 * 48];
            unsigned used = 0;
            const float eye_width = desc.Width * 0.5f;
            for (int hand = 0; hand < 2; ++hand)
            {
                float centre[3]{};
                int state = 0;
                if (!camera_bike_bar_zone(hand, centre, &state) || state == 2)
                    continue;
                const DWORD colour = state == 1 ? 0xFF40FF60u : 0xFFFFD040u;
                const float r = 0.05f * metre;
                for (int ring = 0; ring < 2; ++ring)
                    for (int i = 0; i < 24; ++i)
                    {
                        const float a0 = 6.2831853f * i / 24.0f;
                        const float a1 = 6.2831853f * (i + 1) / 24.0f;
                        float p[2][3];
                        for (int e = 0; e < 2; ++e)
                        {
                            const float a = e ? a1 : a0;
                            // Head frame: x right, y down, z forward.
                            p[e][0] = centre[0] + (ring ? 0.0f : r * cosf(a));
                            p[e][1] = centre[1] + r * sinf(a);
                            p[e][2] = centre[2] + (ring ? r * cosf(a) : 0.0f);
                        }
                        for (int eye_index = 0; eye_index < 2; ++eye_index)
                        {
                            const Eye eye = eye_index ? EyeRight : EyeLeft;
                            float uv[2][2];
                            bool ok = true;
                            for (int e = 0; e < 2 && ok; ++e)
                                ok = vr_project_head_point(eye, p[e][0], p[e][1],
                                                           p[e][2], &uv[e][0],
                                                           &uv[e][1]) &&
                                     uv[e][0] > -0.5f && uv[e][0] < 1.5f &&
                                     uv[e][1] > -0.5f && uv[e][1] < 1.5f;
                            if (!ok ||
                                used + 2 > sizeof(lines) / sizeof(lines[0]) ||
                                !clip_eye_segment(uv[0], uv[1]))
                                continue;
                            lines[used++] = { eye_width * (eye_index + uv[0][0]),
                                              desc.Height * uv[0][1], 0.0f,
                                              1.0f, colour };
                            lines[used++] = { eye_width * (eye_index + uv[1][0]),
                                              desc.Height * uv[1][1], 0.0f,
                                              1.0f, colour };
                        }
                    }
            }
            if (used)
                draw_hand_lines(back, desc, lines, used);
        }

        // Another mod's ImGui menu (imgui_overlay.h), user 2026-10-18:
        // held over the off hand like a tablet and worked with a pointer
        // from the main hand.
        //  * The panel shows what ImGui actually drew: a quarter-size copy
        //    of its drawn area is read back four times a second and the
        //    non-transparent pixels bound it (its menu bar spans the whole
        //    window, 3844 px, with a few items at its left).
        //  * 12 cm above the off hand's palm, facing the eye, 0.9 mm a
        //    window pixel (at most 0.5 x 0.5 m).
        //  * The main hand's forward ray: a laser to the panel; where it
        //    hits, the real mouse is moved there (SendInput -- the menu
        //    hook blocks SetCursorPos while its menu is open) and the main
        //    trigger clicks. While pointing, the game does not see that
        //    trigger (vr_submit_imgui_pointing).
        IDirect3DTexture9* g_imgui_panel = nullptr;
        UINT g_imgui_panel_w = 0, g_imgui_panel_h = 0;
        IDirect3DTexture9* g_imgui_probe = nullptr;      // quarter size
        IDirect3DSurface9* g_imgui_probe_cpu = nullptr;
        UINT g_imgui_probe_w = 0, g_imgui_probe_h = 0;
        RECT g_imgui_content{};
        bool g_imgui_content_valid = false;
        ULONGLONG g_imgui_probe_at = 0;
        ULONGLONG g_imgui_pointing_at = 0;
        bool g_imgui_trigger_was = false;

        void imgui_release()
        {
            if (g_imgui_panel) g_imgui_panel->Release();
            if (g_imgui_probe) g_imgui_probe->Release();
            if (g_imgui_probe_cpu) g_imgui_probe_cpu->Release();
            g_imgui_panel = g_imgui_probe = nullptr;
            g_imgui_probe_cpu = nullptr;
            g_imgui_panel_w = g_imgui_panel_h = 0;
            g_imgui_probe_w = g_imgui_probe_h = 0;
            g_imgui_content_valid = false;
        }

        // The drawn pixels' bounds inside `area` (overlay pixels).
        void imgui_probe(IDirect3DSurface9* overlay, const RECT& area)
        {
            const UINT w = (UINT)((area.right - area.left + 3) / 4);
            const UINT h = (UINT)((area.bottom - area.top + 3) / 4);
            if (!w || !h || w > 2048 || h > 2048)
                return;
            if (!g_imgui_probe || g_imgui_probe_w != w || g_imgui_probe_h != h)
            {
                if (g_imgui_probe) g_imgui_probe->Release();
                if (g_imgui_probe_cpu) g_imgui_probe_cpu->Release();
                g_imgui_probe = nullptr;
                g_imgui_probe_cpu = nullptr;
                if (FAILED(g_device->CreateTexture(w, h, 1,
                        D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                        D3DPOOL_DEFAULT, &g_imgui_probe, nullptr)) ||
                    FAILED(g_device->CreateOffscreenPlainSurface(w, h,
                        D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                        &g_imgui_probe_cpu, nullptr)))
                {
                    if (g_imgui_probe) g_imgui_probe->Release();
                    g_imgui_probe = nullptr;
                    g_imgui_probe_cpu = nullptr;
                    return;
                }
                g_imgui_probe_w = w;
                g_imgui_probe_h = h;
            }
            IDirect3DSurface9* probe_surface = nullptr;
            if (FAILED(g_imgui_probe->GetSurfaceLevel(0, &probe_surface)) || !probe_surface)
                return;
            const bool copied =
                SUCCEEDED(g_device->StretchRect(overlay, &area, probe_surface,
                                                nullptr, D3DTEXF_LINEAR)) &&
                SUCCEEDED(g_device->GetRenderTargetData(probe_surface,
                                                        g_imgui_probe_cpu));
            probe_surface->Release();
            D3DLOCKED_RECT locked{};
            if (!copied || FAILED(g_imgui_probe_cpu->LockRect(&locked, nullptr,
                                                              D3DLOCK_READONLY)))
            {
                static bool failed = false;
                if (!failed)
                {
                    failed = true;
                    log("imgui: content probe read-back failed");
                }
                return;
            }
            LONG x0 = (LONG)w, y0 = (LONG)h, x1 = -1, y1 = -1;
            for (UINT y = 0; y < h; ++y)
            {
                const DWORD* row = reinterpret_cast<const DWORD*>(
                    static_cast<const unsigned char*>(locked.pBits) +
                    y * locked.Pitch);
                // The row's background: its right-most pixel (user
                // 2026-10-18: the menu bar's own fill spans the whole
                // window, so only what differs from it counts -- its items
                // at the left; rows that end transparent count any pixel).
                const DWORD back_px = row[w - 1];
                const bool filled = (back_px >> 24) > 8;
                for (UINT x = 0; x < w; ++x)
                {
                    const DWORD px = row[x];
                    if ((px >> 24) <= 8)
                        continue;
                    if (filled)
                    {
                        int diff = 0;
                        for (int sh = 0; sh < 32; sh += 8)
                        {
                            const int d = (int)((px >> sh) & 0xFF) -
                                          (int)((back_px >> sh) & 0xFF);
                            diff = d < 0 ? (-d > diff ? -d : diff)
                                         : (d > diff ? d : diff);
                        }
                        if (diff <= 24)
                            continue;
                    }
                    if ((LONG)x < x0) x0 = (LONG)x;
                    if ((LONG)x > x1) x1 = (LONG)x;
                    if ((LONG)y < y0) y0 = (LONG)y;
                    if ((LONG)y > y1) y1 = (LONG)y;
                }
            }
            g_imgui_probe_cpu->UnlockRect();
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("imgui: content probe %ux%u -> %ld,%ld-%ld,%ld (quarter "
                    "pixels)", w, h, x0, y0, x1, y1);
            }
            if (x1 < 0)
            {
                g_imgui_content_valid = false;
                return;
            }
            g_imgui_content = { area.left + x0 * 4 - 6, area.top + y0 * 4 - 6,
                                area.left + x1 * 4 + 10,
                                area.top + y1 * 4 + 10 };
            g_imgui_content_valid = true;
        }

        void imgui_mouse(const POINT& client, bool click, bool release)
        {
            D3DDEVICE_CREATION_PARAMETERS cp{};
            if (FAILED(g_device->GetCreationParameters(&cp)) ||
                !cp.hFocusWindow)
                return;
            POINT screen = client;
            if (!ClientToScreen(cp.hFocusWindow, &screen))
                return;
            const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            if (vw < 2 || vh < 2)
                return;
            INPUT in[2]{};
            int n = 0;
            in[n].type = INPUT_MOUSE;
            in[n].mi.dx = (LONG)((screen.x - vx) * 65535LL / (vw - 1));
            in[n].mi.dy = (LONG)((screen.y - vy) * 65535LL / (vh - 1));
            in[n].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE |
                               MOUSEEVENTF_VIRTUALDESK;
            ++n;
            if (click || release)
            {
                in[n].type = INPUT_MOUSE;
                in[n].mi.dwFlags = click ? MOUSEEVENTF_LEFTDOWN
                                         : MOUSEEVENTF_LEFTUP;
                ++n;
            }
            SendInput(n, in, sizeof(INPUT));
        }

        void draw_imgui_panel(IDirect3DSurface9* back)
        {
            IDirect3DSurface9* overlay = nullptr;
            RECT drawn{};
            if (!imgui_overlay_take(&overlay, &drawn))
            {
                g_imgui_content_valid = false;
                if (g_imgui_trigger_was)
                {
                    g_imgui_trigger_was = false;
                    POINT p{};
                    imgui_mouse(p, false, true);
                }
                return;
            }
            D3DSURFACE_DESC desc{}, odesc{};
            if (FAILED(back->GetDesc(&desc)) || FAILED(overlay->GetDesc(&odesc)))
            {
                overlay->Release();
                return;
            }
            const ULONGLONG now = GetTickCount64();
            if (now - g_imgui_probe_at >= 250)
            {
                g_imgui_probe_at = now;
                imgui_probe(overlay, drawn);
            }
            RECT src = g_imgui_content_valid ? g_imgui_content : drawn;
            if (src.left < 0) src.left = 0;
            if (src.top < 0) src.top = 0;
            if (src.right > (LONG)odesc.Width) src.right = (LONG)odesc.Width;
            if (src.bottom > (LONG)odesc.Height) src.bottom = (LONG)odesc.Height;
            const UINT w = (UINT)(src.right - src.left);
            const UINT h = (UINT)(src.bottom - src.top);
            if (w < 8 || h < 8)
            {
                overlay->Release();
                return;
            }
            const float shrink = fminf(1.0f, 2048.0f / (float)(w > h ? w : h));
            const UINT pw = (UINT)(w * shrink), ph = (UINT)(h * shrink);
            if (!g_imgui_panel || g_imgui_panel_w != pw || g_imgui_panel_h != ph)
            {
                if (g_imgui_panel)
                    g_imgui_panel->Release();
                g_imgui_panel = nullptr;
                if (FAILED(g_device->CreateTexture(pw, ph, 1,
                        D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                        D3DPOOL_DEFAULT, &g_imgui_panel, nullptr)))
                {
                    g_imgui_panel = nullptr;
                    overlay->Release();
                    return;
                }
                g_imgui_panel_w = pw;
                g_imgui_panel_h = ph;
            }
            IDirect3DSurface9* panel = nullptr;
            if (FAILED(g_imgui_panel->GetSurfaceLevel(0, &panel)) || !panel)
            {
                overlay->Release();
                return;
            }
            g_device->StretchRect(overlay, &src, panel, nullptr,
                                  D3DTEXF_LINEAR);
            overlay->Release();
            // The settings overlay open: its own pointer is in use, so no
            // hand panel meanwhile (TR7-Menu-Hook's options are in it).
            if (overlay_open())
            {
                if (g_imgui_trigger_was)
                {
                    g_imgui_trigger_was = false;
                    POINT p{};
                    GetCursorPos(&p);
                    D3DDEVICE_CREATION_PARAMETERS cp{};
                    if (SUCCEEDED(g_device->GetCreationParameters(&cp)) &&
                        cp.hFocusWindow)
                        ScreenToClient(cp.hFocusWindow, &p);
                    imgui_mouse(p, false, true);
                }
                panel->Release();
                return;
            }

            // Where: over the off hand, facing the eye.
            const float metre = tune_world_scale();
            const bool off_left = !config().left_handed;
            float centre[3];
            bool placed = vr_hand_palm_head_position(off_left, centre);
            if (!placed)
            {
                Mat4 pose;
                placed = vr_controller_head_pose(off_left, &pose);
                for (int k = 0; k < 3 && placed; ++k)
                    centre[k] = pose.m[3][k];
            }
            float metre_per_px = 0.001f / shrink;
            metre_per_px = fminf(metre_per_px, fminf(0.6f / pw, 0.6f / ph));
            const float half_w = 0.5f * pw * metre_per_px * metre;
            const float half_h = 0.5f * ph * metre_per_px * metre;
            if (!placed || !(metre > 0.0f))
            {
                panel->Release();
                return;
            }
            // Head frame: y is down -- the panel's lower edge 12 cm above
            // the palm.
            centre[1] -= 0.12f * metre + half_h;

            // The pointer: the main hand's forward ray onto the panel's
            // plane (parallel to the view, through its centre).
            bool hit = false;
            float hit_u = 0.0f, hit_v = 0.0f;
            float origin[3]{}, end[3]{};
            Mat4 ray;
            if (vr_pointer_head_pose(!off_left, &ray))
            {
                float d[3] = { ray.m[2][0], ray.m[2][1], ray.m[2][2] };
                for (int k = 0; k < 3; ++k)
                    origin[k] = ray.m[3][k];
                const float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                if (len > 1e-6f && fabsf(d[2]) > 1e-4f)
                {
                    for (float& c : d)
                        c /= len;
                    const float t = (centre[2] - origin[2]) / d[2];
                    if (t > 0.0f)
                    {
                        for (int k = 0; k < 3; ++k)
                            end[k] = origin[k] + d[k] * t;
                        hit_u = (end[0] - (centre[0] - half_w)) / (2.0f * half_w);
                        hit_v = (end[1] - (centre[1] - half_h)) / (2.0f * half_h);
                        hit = hit_u >= 0.0f && hit_u <= 1.0f &&
                              hit_v >= 0.0f && hit_v <= 1.0f;
                    }
                }
            }
            const bool trigger = hit && vr_input_trigger_held(!off_left);
            if (hit)
            {
                g_imgui_pointing_at = now;
                const POINT client = {
                    (LONG)(src.left + hit_u * w), (LONG)(src.top + hit_v * h) };
                imgui_mouse(client, trigger && !g_imgui_trigger_was,
                            !trigger && g_imgui_trigger_was);
                // The pointer's dot on the panel.
                const LONG x = (LONG)(hit_u * pw), y = (LONG)(hit_v * ph);
                RECT outer = { x - 5, y - 5, x + 6, y + 6 };
                RECT inner = { x - 3, y - 3, x + 4, y + 4 };
                const auto clip = [&](RECT& r) {
                    if (r.left < 0) r.left = 0;
                    if (r.top < 0) r.top = 0;
                    if (r.right > (LONG)pw) r.right = (LONG)pw;
                    if (r.bottom > (LONG)ph) r.bottom = (LONG)ph;
                    return r.right > r.left && r.bottom > r.top;
                };
                if (clip(outer))
                    g_device->ColorFill(panel, &outer, 0xFF000000u);
                if (clip(inner))
                    g_device->ColorFill(panel, &inner,
                                        trigger ? 0xFF40FF60u : 0xFFFFFFFFu);
            }
            else if (g_imgui_trigger_was)
            {
                POINT p{};
                GetCursorPos(&p);
                D3DDEVICE_CREATION_PARAMETERS cp{};
                if (SUCCEEDED(g_device->GetCreationParameters(&cp)) &&
                    cp.hFocusWindow)
                    ScreenToClient(cp.hFocusWindow, &p);
                imgui_mouse(p, false, true);
            }
            g_imgui_trigger_was = trigger;
            panel->Release();
            draw_world_panel_at(back, desc, g_imgui_panel, centre, half_w,
                                half_h);

            // The laser: from the main hand to the panel (or 1 m out).
            {
                if (!hit && (origin[0] != 0.0f || origin[2] != 0.0f))
                {
                    float d[3] = { ray.m[2][0], ray.m[2][1], ray.m[2][2] };
                    const float len = sqrtf(d[0] * d[0] + d[1] * d[1] +
                                            d[2] * d[2]);
                    for (int k = 0; k < 3; ++k)
                        end[k] = origin[k] + (len > 1e-6f ? d[k] / len : 0.0f) *
                                 0.6f * metre;
                }
                static DebugLineVertex lines[2 * 2 * 2];
                unsigned used = 0;
                const float eye_width = desc.Width * 0.5f;
                const DWORD colour = hit ? 0xFF60E0FFu : 0xFF6080A0u;
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    float uv[2][2];
                    if (!vr_project_head_point(eye, origin[0], origin[1],
                                               origin[2], &uv[0][0], &uv[0][1]) ||
                        !vr_project_head_point(eye, end[0], end[1], end[2],
                                               &uv[1][0], &uv[1][1]) ||
                        !clip_eye_segment(uv[0], uv[1]))
                        continue;
                    for (int offset = 0; offset < 2; ++offset)
                    {
                        lines[used++] = { eye_width * (eye_index + uv[0][0]) +
                                          offset, desc.Height * uv[0][1],
                                          0.0f, 1.0f, colour };
                        lines[used++] = { eye_width * (eye_index + uv[1][0]) +
                                          offset, desc.Height * uv[1][1],
                                          0.0f, 1.0f, colour };
                    }
                }
                if (used)
                    draw_hand_lines(back, desc, lines, used);
            }

            static RECT last{};
            static unsigned reports = 0;
            if ((src.left != last.left || src.top != last.top ||
                 src.right != last.right || src.bottom != last.bottom) &&
                reports < 20)
            {
                ++reports;
                last = src;
                log("imgui: menu panel %ld,%ld-%ld,%ld (%ux%u window pixels, "
                    "%.2f x %.2f m, over the %s hand)", src.left, src.top,
                    src.right, src.bottom, w, h, pw * metre_per_px,
                    ph * metre_per_px, off_left ? "left" : "right");
            }
        }

        // Pouch item models (user 2026-12-10): textured meshes the player
        // made, converted by tools\pouch_model_convert.py into
        // trlvr_models\grenade.travrmesh, medipack.travrmesh and
        // flare.travrmesh beside the game (ported from the Anniversary
        // port 2026-12-12; the flare pouch is Legend's own). Drawn over
        // the scene like the wire outlines they replace (the outlines stay
        // as the fallback when a file is missing). The game's
        // own pickups are not used: in Legend they carried the world item's
        // properties (infinite medipacks).
        struct PouchMesh
        {
            bool tried = false;
            bool ok = false;
            unsigned vertex_count = 0;
            std::vector<float> vertices;           // x y z nx ny nz u v
            std::vector<WORD> indices;
            std::vector<unsigned char> pixels;     // B G R A, or DXT1
            bool dxt1 = false;
            UINT texture_size = 0;
            IDirect3DTexture9* texture = nullptr;
        };
        PouchMesh g_pouch_mesh[5];  // grenade, medipack, flare, base plate,
                                    // main menu platform
        IDirect3DVertexBuffer9* g_platform_vb = nullptr;
        IDirect3DIndexBuffer9* g_platform_ib = nullptr;
        ULONGLONG g_platform_at = 0;    // last drawn
        IDirect3DVertexBuffer9* g_plate_vb = nullptr;
        IDirect3DIndexBuffer9* g_plate_ib = nullptr;
        IDirect3DTexture9* g_plate_mask = nullptr;
        IDirect3DTexture9* g_plate_glow = nullptr;
        float g_plate_top[3][3]{};
        bool g_plate_top_valid = false;
        IDirect3DSurface9* g_pouch_depth = nullptr;
        UINT g_pouch_depth_w = 0, g_pouch_depth_h = 0;

        struct PouchVertex
        {
            float x, y, z, rhw;
            DWORD colour;
            float u, v;
        };

        // The platform is big (a 2048 texture) and only seen on the main
        // menu: everything goes when it is not, and is read again.
        MenuPlatformKind g_platform_kind = MenuPlatformRuins;
        const wchar_t* const kPlatformNames[MenuPlatformKinds] = {
            L"menu_platform.travrmesh", L"menu_platform_rooftop.travrmesh",
            L"menu_platform_jungle.travrmesh", L"menu_platform_snow.travrmesh",
            L"menu_platform_temple.travrmesh" };

        void platform_release()
        {
            if (g_platform_vb)
                g_platform_vb->Release();
            if (g_platform_ib)
                g_platform_ib->Release();
            g_platform_vb = nullptr;
            g_platform_ib = nullptr;
            if (g_pouch_mesh[4].texture)
                g_pouch_mesh[4].texture->Release();
            g_pouch_mesh[4] = PouchMesh{};
            g_platform_at = 0;
        }

        void pouch_meshes_release()
        {
            platform_release();
            for (PouchMesh& mesh : g_pouch_mesh)
                if (mesh.texture)
                {
                    mesh.texture->Release();
                    mesh.texture = nullptr;
                }
            if (g_plate_vb)
            {
                g_plate_vb->Release();
                g_plate_vb = nullptr;
            }
            if (g_plate_ib)
            {
                g_plate_ib->Release();
                g_plate_ib = nullptr;
            }
            if (g_plate_mask)
            {
                g_plate_mask->Release();
                g_plate_mask = nullptr;
            }
            if (g_plate_glow)
            {
                g_plate_glow->Release();
                g_plate_glow = nullptr;
            }
            if (g_pouch_depth)
            {
                g_pouch_depth->Release();
                g_pouch_depth = nullptr;
            }
            g_pouch_depth_w = g_pouch_depth_h = 0;
        }

        bool pouch_mesh_ready(int item)
        {
            PouchMesh& mesh = g_pouch_mesh[item];
            if (!mesh.tried)
            {
                mesh.tried = true;
                const wchar_t* const kNames[5] = {
                    L"grenade.travrmesh", L"medipack.travrmesh",
                    L"flare.travrmesh", L"round_table_base.travrmesh",
                    kPlatformNames[g_platform_kind] };
                wchar_t path[MAX_PATH];
                swprintf(path, MAX_PATH, L"%ls\\trlvr_models\\%ls", exe_dir(),
                         kNames[item]);
                FILE* f = _wfopen(path, L"rb");
                if (!f)
                {
                    log("pouch: no model %ls -- the wire outline is drawn",
                        kNames[item]);
                    return false;
                }
                char magic[4]{};
                unsigned head[3]{};
                // "TVM2" (tools\menu_platform_pack.py): the texture is DXT1
                // blocks of every size instead of B G R A rows.
                bool good = fread(magic, 1, 4, f) == 4 &&
                    (memcmp(magic, "TVM1", 4) == 0 ||
                     memcmp(magic, "TVM2", 4) == 0) &&
                    fread(head, 4, 3, f) == 3 && head[0] && head[0] < 65536 &&
                    head[1] && head[1] % 3 == 0 && head[1] < 600000 &&
                    head[2] >= 4 && head[2] <= 4096 &&
                    (head[2] & (head[2] - 1)) == 0;
                if (good)
                {
                    mesh.vertex_count = head[0];
                    mesh.vertices.resize(size_t(head[0]) * 8);
                    mesh.indices.resize(head[1]);
                    mesh.dxt1 = magic[3] == '2';
                    size_t bytes = size_t(head[2]) * head[2] * 4;
                    if (mesh.dxt1)
                    {
                        bytes = 0;
                        for (unsigned n = head[2]; n; n /= 2)
                            bytes += size_t((n + 3) / 4) * ((n + 3) / 4) * 8;
                    }
                    mesh.pixels.resize(bytes);
                    mesh.texture_size = head[2];
                    good = fread(mesh.vertices.data(), 32, head[0], f) ==
                               head[0] &&
                           fread(mesh.indices.data(), 2, head[1], f) ==
                               head[1] &&
                           fread(mesh.pixels.data(), 1, mesh.pixels.size(),
                                 f) == mesh.pixels.size();
                    for (WORD i : mesh.indices)
                        if (i >= head[0])
                            good = false;
                }
                fclose(f);
                if (!good)
                {
                    log("pouch: model %ls is not a valid .travrmesh -- the "
                        "wire outline is drawn", kNames[item]);
                    mesh.vertices.clear();
                    mesh.indices.clear();
                    mesh.pixels.clear();
                    return false;
                }
                mesh.ok = true;
                log("pouch: model %ls loaded (%u vertices, %u triangles, "
                    "texture %u)", kNames[item], head[0], head[1] / 3,
                    head[2]);
            }
            if (!mesh.ok || !g_device)
                return false;
            if (!mesh.texture)
            {
                const UINT n = mesh.texture_size;
                if (FAILED(g_device->CreateTexture(n, n, 0,
                        mesh.dxt1 ? 0 : D3DUSAGE_AUTOGENMIPMAP,
                        mesh.dxt1 ? D3DFMT_DXT1 : D3DFMT_A8R8G8B8,
                        D3DPOOL_MANAGED, &mesh.texture, nullptr)) ||
                    !mesh.texture)
                {
                    mesh.texture = nullptr;
                    mesh.ok = false;
                    log("pouch: could not create a model texture -- the wire "
                        "outline is drawn");
                    return false;
                }
                D3DLOCKED_RECT locked{};
                if (mesh.dxt1)
                {
                    const unsigned char* from = mesh.pixels.data();
                    UINT level = 0;
                    for (UINT size = n; size; size /= 2, ++level)
                    {
                        const UINT rows = (size + 3) / 4;
                        if (SUCCEEDED(mesh.texture->LockRect(level, &locked,
                                                             nullptr, 0)))
                        {
                            for (UINT row = 0; row < rows; ++row)
                                memcpy(static_cast<unsigned char*>(
                                           locked.pBits) +
                                           size_t(row) * locked.Pitch,
                                       from + size_t(row) * rows * 8,
                                       size_t(rows) * 8);
                            mesh.texture->UnlockRect(level);
                        }
                        from += size_t(rows) * rows * 8;
                    }
                    return true;
                }
                if (SUCCEEDED(mesh.texture->LockRect(0, &locked, nullptr, 0)))
                {
                    for (UINT row = 0; row < n; ++row)
                        memcpy(static_cast<unsigned char*>(locked.pBits) +
                                   size_t(row) * locked.Pitch,
                               mesh.pixels.data() + size_t(row) * n * 4,
                               size_t(n) * 4);
                    mesh.texture->UnlockRect(0);
                }
                mesh.texture->GenerateMipSubLevels();
            }
            return true;
        }

        // One model at centre (head frame, game units); axes[k] is the head
        // vector of the model's k axis (X right, Y down, Z forward, unit
        // length). Both eyes, depth tested against itself only.
        IDirect3DTexture9* base_plate_mask()
        {
            if (g_plate_mask || !g_device)
                return g_plate_mask;
            const UINT n = 256;
            if (FAILED(g_device->CreateTexture(n, n, 1, 0, D3DFMT_A8R8G8B8,
                    D3DPOOL_MANAGED, &g_plate_mask, nullptr)) ||
                !g_plate_mask)
            {
                g_plate_mask = nullptr;
                log("diorama: could not make the base plate's hole mask");
                return nullptr;
            }
            D3DLOCKED_RECT locked{};
            if (SUCCEEDED(g_plate_mask->LockRect(0, &locked, nullptr, 0)))
            {
                for (UINT row = 0; row < n; ++row)
                {
                    DWORD* line = reinterpret_cast<DWORD*>(
                        static_cast<unsigned char*>(locked.pBits) +
                        size_t(row) * locked.Pitch);
                    for (UINT col = 0; col < n; ++col)
                    {
                        const float u = (col + 0.5f) / n - 0.5f;
                        const float v = (row + 0.5f) / n - 0.5f;
                        line[col] = sqrtf(u * u + v * v) < 0.25f
                            ? 0x00FFFFFFu : 0xFFFFFFFFu;
                    }
                }
                g_plate_mask->UnlockRect(0);
            }
            return g_plate_mask;
        }

        IDirect3DTexture9* base_plate_glow_mask()
        {
            if (g_plate_glow || !g_device)
                return g_plate_glow;
            const UINT n = 256;
            if (FAILED(g_device->CreateTexture(n, n, 1, 0, D3DFMT_A8R8G8B8,
                    D3DPOOL_MANAGED, &g_plate_glow, nullptr)) ||
                !g_plate_glow)
            {
                g_plate_glow = nullptr;
                return nullptr;
            }
            D3DLOCKED_RECT locked{};
            if (SUCCEEDED(g_plate_glow->LockRect(0, &locked, nullptr, 0)))
            {
                for (UINT row = 0; row < n; ++row)
                {
                    DWORD* line = reinterpret_cast<DWORD*>(
                        static_cast<unsigned char*>(locked.pBits) +
                        size_t(row) * locked.Pitch);
                    for (UINT col = 0; col < n; ++col)
                    {
                        // Disc radii from the tray's centre.
                        const float x = ((col + 0.5f) / n - 0.5f) * 4.0f;
                        const float y = ((row + 0.5f) / n - 0.5f) * 4.0f;
                        const float r = sqrtf(x * x + y * y);
                        const bool in = r > 1.25f && r < 1.65f &&
                            fabsf(atan2f(y, x)) < 0.61f;
                        line[col] = in ? 0xFFFFFFFFu : 0x00FFFFFFu;
                    }
                }
                g_plate_glow->UnlockRect(0);
            }
            return g_plate_glow;
        }

        const float (*base_plate_top())[3]
        {
            return g_plate_top_valid ? g_plate_top : nullptr;
        }

        bool platform_ready(unsigned* vertex_count, unsigned* triangles)
        {
            // The title scene follows the last level played.
            static char scene[17] = "?";
            char now[17];
            vr_menu_scene_name(now);
            if (strcmp(now, scene) != 0)
            {
                memcpy(scene, now, sizeof(scene));
                const MenuPlatformKind kind = menu_platform_for_scene(scene);
                log("menu: title scene \"%s\" -> %ls", scene,
                    kPlatformNames[kind]);
                if (kind != g_platform_kind)
                    platform_release();
                g_platform_kind = kind;
            }
            if (!pouch_mesh_ready(4))
            {
                if (g_platform_kind == MenuPlatformRuins)
                    return false;
                log("menu: %ls missing or broken -- the ruins platform "
                    "instead", kPlatformNames[g_platform_kind]);
                platform_release();
                g_platform_kind = MenuPlatformRuins;
                if (!pouch_mesh_ready(4))
                    return false;
            }
            PouchMesh& mesh = g_pouch_mesh[4];
            if (!g_platform_vb || !g_platform_ib)
            {
                const UINT vbytes = mesh.vertex_count * sizeof(PlateVertex);
                const UINT ibytes = (UINT)mesh.indices.size() * sizeof(WORD);
                void* vdata = nullptr;
                void* idata = nullptr;
                if (FAILED(g_device->CreateVertexBuffer(vbytes,
                        D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED,
                        &g_platform_vb, nullptr)) || !g_platform_vb ||
                    FAILED(g_device->CreateIndexBuffer(ibytes,
                        D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED,
                        &g_platform_ib, nullptr)) || !g_platform_ib ||
                    FAILED(g_platform_vb->Lock(0, 0, &vdata, 0)) || !vdata)
                {
                    platform_release();
                    g_pouch_mesh[4].tried = true;       // not again
                    log("menu: could not make the platform's buffers");
                    return false;
                }
                // Lit once: daylight from ahead, above and a little to the
                // right of the open corner (model axes, Y down). Its cold
                // grey tinted to the title scene's warm rock (user
                // 2026-12-24), measured on a headset picture: floor 108,
                // 103, 84 against rock 95, 84, 62.
                // The others keep their own colours; the snow a little
                // darker, so it does not glare.
                static const float kTints[MenuPlatformKinds][3] = {
                    { 0.88f, 0.815f, 0.74f }, { 1.0f, 1.0f, 1.0f },
                    { 1.0f, 1.0f, 1.0f }, { 0.82f, 0.84f, 0.88f },
                    // Bolivia Redux is a night scene (user 2026-12-24).
                    { 0.42f, 0.44f, 0.54f } };
                const float* const tint = kTints[g_platform_kind];
                const float light[3] = { 0.20f, -0.80f, -0.56f };
                PlateVertex* out = static_cast<PlateVertex*>(vdata);
                for (unsigned i = 0; i < mesh.vertex_count; ++i)
                {
                    const float* v = &mesh.vertices[size_t(i) * 8];
                    const float lit = 0.45f + 0.55f * fmaxf(0.0f,
                        v[3] * light[0] + v[4] * light[1] + v[5] * light[2]);
                    DWORD colour = 0xFFu;
                    for (int k = 0; k < 3; ++k)
                        colour = (colour << 8) |
                            (DWORD)(fminf(1.0f, lit) * tint[k] * 255.0f);
                    out[i] = { v[0], v[1], v[2], colour, v[6], v[7] };
                }
                g_platform_vb->Unlock();
                if (FAILED(g_platform_ib->Lock(0, 0, &idata, 0)) || !idata)
                {
                    platform_release();
                    g_pouch_mesh[4].tried = true;
                    return false;
                }
                memcpy(idata, mesh.indices.data(), ibytes);
                g_platform_ib->Unlock();
                // The device has its own copies now.
                std::vector<unsigned char>().swap(mesh.pixels);
                std::vector<float>().swap(mesh.vertices);
            }
            *vertex_count = mesh.vertex_count;
            *triangles = (unsigned)mesh.indices.size() / 3;
            return true;
        }

        void base_plate_bind()
        {
            g_device->SetStreamSource(0, g_plate_vb, 0, sizeof(PlateVertex));
            g_device->SetIndices(g_plate_ib);
        }

        void platform_bind()
        {
            g_device->SetStreamSource(0, g_platform_vb, 0,
                                      sizeof(PlateVertex));
            g_device->SetIndices(g_platform_ib);
            g_device->SetTexture(0, g_pouch_mesh[4].texture);
            g_platform_at = GetTickCount64();
        }

        bool base_plate_ready(unsigned* vertex_count, unsigned* triangles)
        {
            if (!pouch_mesh_ready(3) || !vertex_count || !triangles)
                return false;
            PouchMesh& mesh = g_pouch_mesh[3];
            if (!g_plate_vb || !g_plate_ib)
            {
                const UINT vbytes = mesh.vertex_count * sizeof(PlateVertex);
                const UINT ibytes = (UINT)mesh.indices.size() * sizeof(WORD);
                void* data = nullptr;
                if (FAILED(g_device->CreateVertexBuffer(vbytes,
                        D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_plate_vb,
                        nullptr)) || !g_plate_vb ||
                    FAILED(g_device->CreateIndexBuffer(ibytes,
                        D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED,
                        &g_plate_ib, nullptr)) || !g_plate_ib)
                {
                    pouch_meshes_release();
                    mesh.ok = false;
                    log("diorama: could not make the base plate's buffers");
                    return false;
                }
                // Lit once: a soft light from above and a little to one
                // side, over a fair ambient (the texture has its own shade).
                const float lx = 0.35f, ly = -0.45f, lz = 0.82f;
                if (SUCCEEDED(g_plate_vb->Lock(0, 0, &data, 0)) && data)
                {
                    PlateVertex* out = static_cast<PlateVertex*>(data);
                    for (unsigned i = 0; i < mesh.vertex_count; ++i)
                    {
                        const float* v = &mesh.vertices[size_t(i) * 8];
                        const float lit = 0.45f + 0.55f *
                            fmaxf(0.0f, v[3] * lx + v[4] * ly + v[5] * lz);
                        const DWORD g = (DWORD)(fminf(1.0f, lit) * 255.0f);
                        out[i] = { v[0], v[1], v[2],
                                   0xFF000000u | (g << 16) | (g << 8) | g,
                                   v[6], v[7] };
                    }
                    g_plate_vb->Unlock();
                }
                // The largest top-facing triangle near the middle.
                {
                    float best = 0.0f;
                    g_plate_top_valid = false;
                    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3)
                    {
                        const float* a = &mesh.vertices[size_t(mesh.indices[t]) * 8];
                        const float* b = &mesh.vertices[size_t(mesh.indices[t + 1]) * 8];
                        const float* c = &mesh.vertices[size_t(mesh.indices[t + 2]) * 8];
                        if (a[5] < 0.95f || b[5] < 0.95f || c[5] < 0.95f)
                            continue;
                        const float mx = (a[0] + b[0] + c[0]) / 3.0f;
                        const float my = (a[1] + b[1] + c[1]) / 3.0f;
                        if (mx * mx + my * my > 0.8f * 0.8f)
                            continue;
                        const float ux = b[0] - a[0], uy = b[1] - a[1];
                        const float vx = c[0] - a[0], vy = c[1] - a[1];
                        const float area = fabsf(ux * vy - uy * vx);
                        if (area > best)
                        {
                            best = area;
                            for (int k = 0; k < 3; ++k)
                            {
                                g_plate_top[0][k] = a[k];
                                g_plate_top[1][k] = b[k];
                                g_plate_top[2][k] = c[k];
                            }
                            g_plate_top_valid = true;
                        }
                    }
                    log("diorama: base plate %s a top face to tell its "
                        "winding", g_plate_top_valid ? "found" : "has no");
                }
                data = nullptr;
                if (SUCCEEDED(g_plate_ib->Lock(0, 0, &data, 0)) && data)
                {
                    memcpy(data, mesh.indices.data(), ibytes);
                    g_plate_ib->Unlock();
                }
            }
            base_plate_bind();
            g_device->SetTexture(0, mesh.texture);
            *vertex_count = mesh.vertex_count;
            *triangles = (unsigned)mesh.indices.size() / 3;
            return true;
        }

        // One model at centre (head frame, game units); axes[k] is the head
        // vector of the model's k axis (X right, Y down, Z forward, unit
        // length). Both eyes, depth tested against itself only.
        void draw_pouch_model(IDirect3DSurface9* back,
                              const D3DSURFACE_DESC& desc, int item,
                              const float centre[3], const float axes[3][3],
                              float metre)
        {
            PouchMesh& mesh = g_pouch_mesh[item];
            if (!mesh.texture)
                return;
            // The scene's own depth buffer, when it still matches the
            // side-by-side frame: then Lara's hands and the world hide the
            // model where they are nearer (user 2026-12-10). Otherwise our
            // own depth, cleared: the model is drawn over the scene.
            IDirect3DSurface9* scene_depth = nullptr;
            float scene_near = 0.0f, scene_far = 0.0f, scene_scale = 0.0f;
            {
                IDirect3DSurface9* ds = nullptr;
                D3DSURFACE_DESC dd{};
                const bool range = vr_scene_depth_range(&scene_near,
                    &scene_far, &scene_scale);
                if (SUCCEEDED(g_device->GetDepthStencilSurface(&ds)) && ds &&
                    SUCCEEDED(ds->GetDesc(&dd)))
                {
                    const bool fits = range && dd.Width == desc.Width &&
                        dd.Height == desc.Height &&
                        dd.MultiSampleType == desc.MultiSampleType &&
                        dd.MultiSampleQuality == desc.MultiSampleQuality;
                    static int reported = -1;
                    if (reported != int(fits))
                    {
                        reported = int(fits);
                        log("pouch: scene depth %ux%u (ms %u) vs frame %ux%u "
                            "(ms %u), range %s -- models %s", dd.Width,
                            dd.Height, unsigned(dd.MultiSampleType),
                            desc.Width, desc.Height,
                            unsigned(desc.MultiSampleType),
                            range ? "known" : "unknown", fits
                            ? "depth-tested against the scene (hands can be "
                              "in front)"
                            : "drawn over the scene");
                    }
                    if (fits)
                        scene_depth = ds;
                    else
                        ds->Release();
                }
                else if (ds)
                    ds->Release();
            }
            if (!scene_depth && (!g_pouch_depth ||
                g_pouch_depth_w != desc.Width ||
                g_pouch_depth_h != desc.Height))
            {
                if (g_pouch_depth)
                    g_pouch_depth->Release();
                g_pouch_depth = nullptr;
                if (FAILED(g_device->CreateDepthStencilSurface(desc.Width,
                        desc.Height, D3DFMT_D24S8, desc.MultiSampleType,
                        desc.MultiSampleQuality, TRUE, &g_pouch_depth,
                        nullptr)) || !g_pouch_depth)
                {
                    g_pouch_depth = nullptr;
                    return;
                }
                g_pouch_depth_w = desc.Width;
                g_pouch_depth_h = desc.Height;
            }
            const unsigned nv = mesh.vertex_count;
            static std::vector<PouchVertex> out;
            static std::vector<unsigned char> valid;
            static std::vector<WORD> tris_eye[2];
            out.resize(size_t(nv) * 2);
            valid.resize(size_t(nv) * 2);
            const float eye_width = desc.Width * 0.5f;
            // Light from above and slightly toward the viewer (head frame,
            // Y down).
            const float light[3] = { 0.30f, -0.80f, -0.52f };
            const float kNear = 0.005f;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                std::vector<WORD>& tris = tris_eye[eye_index];
                tris.clear();
                for (unsigned i = 0; i < nv; ++i)
                {
                    const float* v = &mesh.vertices[size_t(i) * 8];
                    float p[3], n[3];
                    for (int c = 0; c < 3; ++c)
                    {
                        p[c] = centre[c] + (v[0] * axes[0][c] +
                               v[1] * axes[1][c] + v[2] * axes[2][c]) * metre;
                        n[c] = v[3] * axes[0][c] + v[4] * axes[1][c] +
                               v[5] * axes[2][c];
                    }
                    float u = 0.0f, w = 0.0f, depth = 0.0f;
                    PouchVertex& o = out[size_t(eye_index) * nv + i];
                    const bool ok = vr_project_head_point_depth(eye, p[0], p[1],
                        p[2], &u, &w, &depth) && u > -1.0f && u < 2.0f &&
                        w > -1.0f && w < 2.0f;
                    valid[size_t(eye_index) * nv + i] = ok;
                    if (!ok)
                        continue;
                    float lit = n[0] * light[0] + n[1] * light[1] +
                                n[2] * light[2];
                    lit = 0.55f + 0.5f * (lit > 0.0f ? lit : 0.0f);
                    const int g = lit >= 1.0f ? 255 : int(lit * 255.0f);
                    o.x = eye_width * (eye_index + u);
                    o.y = desc.Height * w;
                    if (scene_depth)
                    {
                        // D3D projection depth: q (1 - near / z), q =
                        // far / (far - near), z in game units.
                        const float zg = depth * scene_scale;
                        const float q = scene_far / (scene_far - scene_near);
                        float zb = q * (1.0f - scene_near / zg);
                        o.z = zb < 0.0f ? 0.0f : zb;
                    }
                    else
                        o.z = 1.0f - kNear / depth;
                    o.rhw = 1.0f / depth;
                    o.colour = 0xFF000000u | (g << 16) | (g << 8) | g;
                    o.u = v[6];
                    o.v = v[7];
                }
                const WORD base = WORD(eye_index * nv);
                for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3)
                {
                    const WORD a = mesh.indices[t], b = mesh.indices[t + 1],
                               c = mesh.indices[t + 2];
                    if (valid[base + a] && valid[base + b] && valid[base + c])
                    {
                        tris.push_back(WORD(base + a));
                        tris.push_back(WORD(base + b));
                        tris.push_back(WORD(base + c));
                    }
                }
            }
            if ((tris_eye[0].empty() && tris_eye[1].empty()) ||
                nv * 2 > 65535)
            {
                if (scene_depth)
                    scene_depth->Release();
                return;
            }

            IDirect3DStateBlock9* state = nullptr;
            if (FAILED(g_device->CreateStateBlock(D3DSBT_ALL, &state)) ||
                !state)
            {
                if (scene_depth)
                    scene_depth->Release();
                return;
            }
            state->Capture();
            IDirect3DSurface9* old_target = nullptr;
            IDirect3DSurface9* old_depth = nullptr;
            D3DVIEWPORT9 old_viewport{};
            g_device->GetRenderTarget(0, &old_target);
            g_device->GetDepthStencilSurface(&old_depth);
            g_device->GetViewport(&old_viewport);
            if (SUCCEEDED(g_device->SetRenderTarget(0, back)))
            {
                const D3DVIEWPORT9 viewport = { 0, 0, desc.Width,
                                                desc.Height, 0.0f, 1.0f };
                g_device->SetViewport(&viewport);
                if (scene_depth)
                    g_device->SetDepthStencilSurface(scene_depth);
                else
                {
                    g_device->SetDepthStencilSurface(g_pouch_depth);
                    g_device->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f,
                                    0);
                }
                g_device->SetVertexShader(nullptr);
                g_device->SetPixelShader(nullptr);
                g_device->SetTexture(0, mesh.texture);
                g_device->SetTexture(1, nullptr);
                g_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE |
                                 D3DFVF_TEX1);
                g_device->SetRenderState(D3DRS_ZENABLE, TRUE);
                g_device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
                g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
                g_device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
                g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
                g_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                // Each eye scissored to its half: a vertex past an eye's
                // edge would otherwise draw into the other eye (user
                // 2026-12-10: a second copy in the other eye up close).
                g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
                g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                g_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0F);
                g_device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
                g_device->SetSamplerState(0, D3DSAMP_MINFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MAGFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_MIPFILTER,
                                          D3DTEXF_LINEAR);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSU,
                                          D3DTADDRESS_WRAP);
                g_device->SetSamplerState(0, D3DSAMP_ADDRESSV,
                                          D3DTADDRESS_WRAP);
                g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
                g_device->SetTextureStageState(0, D3DTSS_COLOROP,
                                               D3DTOP_MODULATE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG1,
                                               D3DTA_TEXTURE);
                g_device->SetTextureStageState(0, D3DTSS_COLORARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                               D3DTOP_SELECTARG2);
                g_device->SetTextureStageState(0, D3DTSS_ALPHAARG2,
                                               D3DTA_DIFFUSE);
                g_device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
                g_device->SetTextureStageState(0,
                    D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_COLOROP,
                                               D3DTOP_DISABLE);
                g_device->SetTextureStageState(1, D3DTSS_ALPHAOP,
                                               D3DTOP_DISABLE);
                if (SUCCEEDED(g_device->BeginScene()))
                {
                    for (int e = 0; e < 2; ++e)
                    {
                        if (tris_eye[e].empty())
                            continue;
                        const RECT half = { LONG(e * eye_width), 0,
                            LONG((e + 1) * eye_width), LONG(desc.Height) };
                        g_device->SetScissorRect(&half);
                        g_device->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST,
                            0, nv * 2, UINT(tris_eye[e].size() / 3),
                            tris_eye[e].data(), D3DFMT_INDEX16, out.data(),
                            sizeof(PouchVertex));
                    }
                    g_device->EndScene();
                }
            }
            g_device->SetRenderTarget(0, old_target);
            g_device->SetDepthStencilSurface(old_depth);
            g_device->SetViewport(&old_viewport);
            if (old_target)
                old_target->Release();
            if (old_depth)
                old_depth->Release();
            if (scene_depth)
                scene_depth->Release();
            state->Apply();
            state->Release();
            static bool reported[2] = { false, false };
            if (!reported[item])
            {
                reported[item] = true;
                log("pouch: %s model drawn (%u of %u triangles in view)",
                    item ? "medipack" : "grenade",
                    unsigned((tris_eye[0].size() + tris_eye[1].size()) / 3),
                    unsigned(mesh.indices.size() / 3) * 2);
            }
        }

        // The head-frame direction of a body-frame axis (metres in the body
        // frame -> head units), unit length.
        bool body_axis_in_head(const float origin[3], const float body[3],
                               int axis, float sign, float out[3])
        {
            float p[3] = { body[0], body[1], body[2] };
            p[axis] += 0.1f * sign;
            float q[3]{};
            if (!vr_body_point_head_position(p[0], p[1], p[2], q))
                return false;
            float len = 0.0f;
            for (int c = 0; c < 3; ++c)
            {
                out[c] = q[c] - origin[c];
                len += out[c] * out[c];
            }
            len = sqrtf(len);
            if (!(len > 1e-6f))
                return false;
            for (int c = 0; c < 3; ++c)
                out[c] /= len;
            return true;
        }

        void draw_pouch_items(IDirect3DSurface9* back)
        {
            if (!stereo_same_frame_active() || !camera_first_person_active() ||
                !config().gesture_controls)
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float metre = tune_world_scale();
            if (!(metre > 0.0f))
                return;
            static DebugLineVertex lines[2 * 2 * 3 * 64];
            unsigned used = 0;
            const float eye_width = desc.Width * 0.5f;
            for (int item = 0; item < 3; ++item)
            {
                float body[3]{};
                int held = -1;
                if (camera_pouch_model_shown(item) ||
                    !vr_input_pouch_item(item, body, &held))
                    continue;
                float centre[3]{};
                if (held >= 0)
                {
                    // In Lara's palm, like the game's own gear (user
                    // 2026-10-10, Quest: it floated off the hand at the raw
                    // controller point); that point without a hand model.
                    if (!vr_hand_palm_head_position(held == 0, centre))
                    {
                        Mat4 pose;
                        if (!vr_controller_head_pose(held == 0, &pose))
                            continue;
                        for (int k = 0; k < 3; ++k)
                            centre[k] = pose.m[3][k];
                    }
                }
                else if (!vr_body_point_head_position(body[0], body[1],
                                                      body[2], centre))
                    continue;
                if (pouch_mesh_ready(item))
                {
                    // Model axes (X right, Y down, Z forward): in the hand,
                    // the grip's; on the body, the body's (its front, -Z,
                    // toward the player).
                    float axes[3][3] = { { 1, 0, 0 }, { 0, 1, 0 },
                                         { 0, 0, 1 } };
                    Mat4 grip;
                    if (held >= 0)
                    {
                        if (vr_controller_grip_head_pose(held == 0, &grip))
                        {
                            for (int k = 0; k < 3; ++k)
                            {
                                float len = 0.0f;
                                for (int c = 0; c < 3; ++c)
                                    len += grip.m[k][c] * grip.m[k][c];
                                len = sqrtf(len);
                                for (int c = 0; c < 3; ++c)
                                    axes[k][c] = len > 1e-6f
                                        ? grip.m[k][c] / len : axes[k][c];
                            }
                            // Where the controller sits in her closed hand
                            // (the grip origin), not at the hand model's
                            // palm point: the fingers close round it
                            // (user 2026-12-10: at the palm, and 4.5 cm off
                            // it by grip X, it stayed behind the hand).
                            for (int c = 0; c < 3; ++c)
                                centre[c] = grip.m[3][c];
                        }
                    }
                    else
                    {
                        float r[3], d[3], f[3];
                        if (body_axis_in_head(centre, body, 0, 1.0f, r) &&
                            body_axis_in_head(centre, body, 1, -1.0f, d) &&
                            body_axis_in_head(centre, body, 2, 1.0f, f))
                            for (int c = 0; c < 3; ++c)
                            {
                                axes[0][c] = r[c];
                                axes[1][c] = d[c];
                                axes[2][c] = f[c];
                                // The flare's length is its Z: upright in
                                // the pouch (user 2026-12-12: it stuck out
                                // level), a quarter turn about the right.
                                if (item == 2)
                                {
                                    axes[1][c] = -f[c];
                                    axes[2][c] = d[c];
                                }
                            }
                    }
                    draw_pouch_model(back, desc, item, centre, axes, metre);
                    continue;
                }
                // Segments in metres relative to the centre.
                float seg[64][2][3];
                DWORD colour[64];
                int n = 0;
                auto add = [&](float x0, float y0, float z0, float x1,
                               float y1, float z1, DWORD c) {
                    if (n >= 64)
                        return;
                    seg[n][0][0] = x0; seg[n][0][1] = y0; seg[n][0][2] = z0;
                    seg[n][1][0] = x1; seg[n][1][1] = y1; seg[n][1][2] = z1;
                    colour[n++] = c;
                };
                if (item == 2)
                {
                    // Flare: a red stick 3 cm across, 18 cm long, with a
                    // grey cap (the outline when flare.travrmesh is missing).
                    const DWORD red = 0xFFE03020u, grey = 0xFFC0C0C0u;
                    const float r = 0.015f, hy = 0.09f;
                    for (int i = 0; i < 6; ++i)
                    {
                        const float a0 = 1.047198f * i;
                        const float a1 = 1.047198f * (i + 1);
                        const float x0 = r * cosf(a0), z0 = r * sinf(a0);
                        const float x1 = r * cosf(a1), z1 = r * sinf(a1);
                        add(x0, -hy, z0, x1, -hy, z1, grey);
                        add(x0, hy, z0, x1, hy, z1, red);
                        add(x0, -hy, z0, x0, hy, z0, red);
                    }
                }
                else if (item == 1)
                {
                    // Medipack 8 x 5 x 3 cm, red cross on the front face.
                    const float hx = 0.04f, hy = 0.025f, hz = 0.015f;
                    const DWORD white = 0xFFF0F0F0u, red = 0xFFFF2020u;
                    for (int a = 0; a < 2; ++a)
                    {
                        const float z = a ? hz : -hz;
                        add(-hx, -hy, z, hx, -hy, z, white);
                        add(hx, -hy, z, hx, hy, z, white);
                        add(hx, hy, z, -hx, hy, z, white);
                        add(-hx, hy, z, -hx, -hy, z, white);
                    }
                    add(-hx, -hy, -hz, -hx, -hy, hz, white);
                    add(hx, -hy, -hz, hx, -hy, hz, white);
                    add(hx, hy, -hz, hx, hy, hz, white);
                    add(-hx, hy, -hz, -hx, hy, hz, white);
                    for (int t = -1; t <= 1; ++t)
                    {
                        const float o = 0.002f * t;
                        add(-0.018f, o, -hz - 0.001f, 0.018f, o,
                            -hz - 0.001f, red);
                        add(o, -0.018f, -hz - 0.001f, o, 0.018f,
                            -hz - 0.001f, red);
                    }
                }
                else
                {
                    // Grenade: octagonal canister 5 cm across, 7 cm tall,
                    // with a lever on top.
                    const DWORD olive = 0xFF7FA040u, grey = 0xFFC0C0C0u;
                    const float r = 0.025f, hy = 0.035f;
                    for (int i = 0; i < 8; ++i)
                    {
                        const float a0 = 0.785398f * i;
                        const float a1 = 0.785398f * (i + 1);
                        const float x0 = r * cosf(a0), z0 = r * sinf(a0);
                        const float x1 = r * cosf(a1), z1 = r * sinf(a1);
                        add(x0, -hy, z0, x1, -hy, z1, olive);
                        add(x0, hy, z0, x1, hy, z1, olive);
                        if (i % 2 == 0)
                            add(x0, -hy, z0, x0, hy, z0, olive);
                    }
                    add(0.0f, -hy, 0.0f, 0.0f, -hy - 0.015f, 0.0f, grey);
                    add(0.0f, -hy - 0.015f, 0.0f, 0.02f, -hy - 0.01f,
                        -0.01f, grey);
                }
                for (int eye_index = 0; eye_index < 2; ++eye_index)
                {
                    const Eye eye = eye_index ? EyeRight : EyeLeft;
                    for (int s = 0; s < n; ++s)
                    {
                        float uv[2][2];
                        bool ok = true;
                        for (int e = 0; e < 2 && ok; ++e)
                        {
                            const float p[3] = {
                                centre[0] + seg[s][e][0] * metre,
                                centre[1] + seg[s][e][1] * metre,
                                centre[2] + seg[s][e][2] * metre
                            };
                            ok = vr_project_head_point(eye, p[0], p[1], p[2],
                                                       &uv[e][0], &uv[e][1]) &&
                                 uv[e][0] > -0.5f && uv[e][0] < 1.5f &&
                                 uv[e][1] > -0.5f && uv[e][1] < 1.5f;
                        }
                        if (!ok || used + 2 > sizeof(lines) / sizeof(lines[0]) ||
                            !clip_eye_segment(uv[0], uv[1]))
                            continue;
                        lines[used++] = { eye_width * (eye_index + uv[0][0]),
                                          desc.Height * uv[0][1], 0.0f, 1.0f,
                                          colour[s] };
                        lines[used++] = { eye_width * (eye_index + uv[1][0]),
                                          desc.Height * uv[1][1], 0.0f, 1.0f,
                                          colour[s] };
                    }
                }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // The VR crosshair: a ring and centre cross at the actual impact
        // point, projected separately into each eye so it converges at the
        // surface the shot will hit. Fixed angular size keeps it readable at
        // any range; it is drawn over the scene like the other overlays.
        void draw_aim_crosshair(IDirect3DSurface9* back)
        {
            float point[3]{};
            int style = 0;
            if (!stereo_same_frame_active() ||
                !camera_aim_crosshair(point, &style))
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;

            const float distance = sqrtf(point[0] * point[0] +
                                         point[1] * point[1] +
                                         point[2] * point[2]);
            if (!std::isfinite(distance) || distance < 1.0f)
                return;
            // Two unit vectors perpendicular to the view ray to the point.
            const float view[3] = { point[0] / distance, point[1] / distance,
                                    point[2] / distance };
            float a[3] = { view[2], 0.0f, -view[0] }; // view x (0,1,0)
            float length = sqrtf(a[0] * a[0] + a[2] * a[2]);
            if (length < 1.0e-4f)
                return;
            a[0] /= length;
            a[2] /= length;
            const float b[3] = {
                view[1] * a[2] - view[2] * a[1],
                view[2] * a[0] - view[0] * a[2],
                view[0] * a[1] - view[1] * a[0]
            };

            // White, red when the ray meets an enemy (the retail reticle's own
            // target classification); accurate aim is slightly larger.
            const DWORD colour = (style & 4) ? 0xFFFF3030u : 0xFFF0F0F0u;
            const float ring = (style & 1) ? 0.0192f : 0.0157f;  // ~1.1/0.9 deg
            const float tick = 0.0045f;
            const float eye_width = desc.Width * 0.5f;
            DebugLineVertex lines[2 * (3 * 24 + 2) * 2]{};
            unsigned used = 0;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                auto project = [&](float u_offset, float v_offset,
                                   float* uv) -> bool
                {
                    float p[3]{};
                    for (int i = 0; i < 3; ++i)
                        p[i] = point[i] + distance *
                               (u_offset * a[i] + v_offset * b[i]);
                    return vr_project_head_point(eye, p[0], p[1], p[2],
                                                 &uv[0], &uv[1]) &&
                           uv[0] > -0.5f && uv[0] < 1.5f &&
                           uv[1] > -0.5f && uv[1] < 1.5f;
                };
                auto emit = [&](const float* from_in, const float* to_in)
                {
                    float from[2] = { from_in[0], from_in[1] };
                    float to[2] = { to_in[0], to_in[1] };
                    if (!clip_eye_segment(from, to))
                        return;
                    lines[used++] = { eye_width * (eye_index + from[0]),
                                      desc.Height * from[1], 0.0f, 1.0f,
                                      colour };
                    lines[used++] = { eye_width * (eye_index + to[0]),
                                      desc.Height * to[1], 0.0f, 1.0f,
                                      colour };
                };
                // Three concentric rings give the line some weight at the
                // headset's resolution.
                for (int band = 0; band < 3; ++band)
                {
                    const float radius = ring * (1.0f + 0.04f * band);
                    for (int step = 0; step < 24; ++step)
                    {
                        const float t0 = 6.28318531f * step / 24.0f;
                        const float t1 = 6.28318531f * (step + 1) / 24.0f;
                        float p0[2]{}, p1[2]{};
                        if (project(radius * cosf(t0), radius * sinf(t0),
                                    p0) &&
                            project(radius * cosf(t1), radius * sinf(t1),
                                    p1))
                            emit(p0, p1);
                    }
                }
                float p0[2]{}, p1[2]{};
                if (project(-tick, 0.0f, p0) && project(tick, 0.0f, p1))
                    emit(p0, p1);
                if (project(0.0f, -tick, p0) && project(0.0f, tick, p1))
                    emit(p0, p1);
            }
            draw_hand_lines(back, desc, lines, used);
        }

        // Aim tuning: a laser along the actual controller aim ray, so it can
        // be rotated onto the gun barrel. Samples are packed near the hand,
        // where the barrel comparison is made, and segments whose ends do not
        // both project (behind the eye or far outside view) are skipped.
        void draw_aim_debug_laser(IDirect3DSurface9* back)
        {
            float origin[3]{}, end[3]{};
            bool hit = false;
            if (!stereo_same_frame_active() ||
                !camera_aim_debug_ray(origin, end, &hit))
                return;
            D3DSURFACE_DESC desc{};
            if (FAILED(back->GetDesc(&desc)) || desc.Width < 2 ||
                !desc.Height)
                return;
            const float eye_width = desc.Width * 0.5f;
            const DWORD colour = hit ? 0xFFFF9A30u : 0xFFFFE040u;
            const int kSegments = 48;
            DebugLineVertex lines[2 * kSegments * 2 * 2]{};
            unsigned used = 0;
            for (int eye_index = 0; eye_index < 2; ++eye_index)
            {
                const Eye eye = eye_index ? EyeRight : EyeLeft;
                float previous[2]{};
                bool have_previous = false;
                for (int step = 0; step <= kSegments; ++step)
                {
                    const float s = static_cast<float>(step) / kSegments;
                    const float t = s * s;
                    float uv[2]{};
                    const bool ok = vr_project_head_point(eye,
                        origin[0] + (end[0] - origin[0]) * t,
                        origin[1] + (end[1] - origin[1]) * t,
                        origin[2] + (end[2] - origin[2]) * t,
                        &uv[0], &uv[1]) &&
                        uv[0] > -0.5f && uv[0] < 1.5f &&
                        uv[1] > -0.5f && uv[1] < 1.5f;
                    float ca[2] = { previous[0], previous[1] };
                    float cb[2] = { uv[0], uv[1] };
                    if (ok && have_previous && clip_eye_segment(ca, cb))
                        for (int offset = 0; offset < 2; ++offset)
                        {
                            lines[used++] = {
                                eye_width * (eye_index + ca[0]) +
                                    offset, desc.Height * ca[1],
                                0.0f, 1.0f, colour };
                            lines[used++] = {
                                eye_width * (eye_index + cb[0]) + offset,
                                desc.Height * cb[1], 0.0f, 1.0f, colour };
                        }
                    have_previous = ok;
                    previous[0] = uv[0];
                    previous[1] = uv[1];
                }
            }
            draw_hand_lines(back, desc, lines, used);
        }

        bool ensure_eye_targets(IDirect3DSurface9* like)
        {
            D3DSURFACE_DESC d{};
            if (!like || FAILED(like->GetDesc(&d)))
                return false;

            if (g_eye[0] && g_eye_w == d.Width && g_eye_h == d.Height)
                return true;

            for (int i = 0; i < 2; ++i)
            {
                if (g_eye[i])
                {
                    g_eye[i]->Release();
                    g_eye[i] = nullptr;
                }
                g_eye_ready[i] = false;
            }

            for (int i = 0; i < 2; ++i)
            {
                // Lockable = FALSE: these never go back to the CPU, they go
                // straight to the compositor as VkImages.
                const HRESULT hr = g_device->CreateRenderTarget(
                    d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0,
                    FALSE, &g_eye[i], nullptr);
                if (FAILED(hr) || !g_eye[i])
                {
                    log("submit: could not create the %s eye target %ux%u (0x%08lX)",
                        i == 0 ? "left" : "right", d.Width, d.Height, hr);
                    return false;
                }
            }

            g_eye_w = d.Width;
            g_eye_h = d.Height;
            log("submit: eye targets %ux%u created", d.Width, d.Height);
            return true;
        }

        // OpenXR swapchain images belong to the runtime, so a finished frame
        // is copied into one rather than handed over in place. The copy is
        // recorded by DXVK itself (CopySurfaceToImage), in order with the
        // frame it reads.
        //
        // The locking rule is the one this file has always had: DXVK's own
        // submit thread needs the submission queue to push work to the GPU,
        // so nothing may wait for the GPU while holding it. That deadlock is
        // not hypothetical -- it hung on the first stereo frame, every
        // thread waiting, when the two halves were briefly one function.
        //
        // So the queue is held only round the OpenXR calls that may use the
        // VkQueue themselves (swapchain creation, acquire, release and
        // xrEndFrame), and the copy, which may wait, happens between them
        // with the queue free.
        //
        // Set when there was no frame to submit into: the session is not
        // running (headset off, still starting), which is not a failure.
        bool g_no_frame = false;

        bool surface_size(IDirect3DSurface9* surface, UINT* w, UINT* h)
        {
            D3DSURFACE_DESC d{};
            if (!surface || FAILED(surface->GetDesc(&d)) || !d.Width ||
                !d.Height)
                return false;
            *w = d.Width;
            *h = d.Height;
            return true;
        }

        // OpenVR (1.1.0 fallback backend): the surface goes to the SteamVR
        // compositor in place, as 1.0.0 did. TransferSurface flushes and
        // waits for the GPU, so it must not run under the submission queue
        // lock (DXVK's submit thread needs it -- this deadlocked once); only
        // the Submit calls are locked.
        bool prepare_openvr(IDirect3DSurface9* surface, OvrImage* out)
        {
            if (!surface)
                return false;
            log_set_activity("DXVK TransferSurface");
            const bool transferred = SUCCEEDED(g_vr->TransferSurface(surface, TRUE));
            log_set_activity(nullptr);
            if (!transferred)
                return false;
            D3D9_TEXTURE_VR_DESC desc{};
            log_set_activity("DXVK GetVRDesc");
            const bool described = SUCCEEDED(g_vr->GetVRDesc(surface, &desc));
            log_set_activity(nullptr);
            // Never hand the compositor an incomplete description (SiN VR
            // 1.0.1 lesson): every handle set, a real size, one sample.
            if (!described || !desc.Image || !desc.Device ||
                !desc.PhysicalDevice || !desc.Instance || !desc.Queue ||
                !desc.Width || !desc.Height || !desc.Format ||
                desc.SampleCount != 1)
            {
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("submit: incomplete surface description (image %llX, "
                        "%ux%u, format %u, samples %u) -- frame skipped",
                        (unsigned long long)desc.Image, desc.Width,
                        desc.Height, (unsigned)desc.Format, desc.SampleCount);
                }
                return false;
            }
            out->image = desc.Image;
            out->instance = desc.Instance;
            out->physical_device = desc.PhysicalDevice;
            out->device = desc.Device;
            out->queue = desc.Queue;
            out->queue_family = desc.QueueFamilyIndex;
            out->width = desc.Width;
            out->height = desc.Height;
            out->format = (uint32_t)desc.Format;
            out->samples = desc.SampleCount;
            return true;
        }

        bool submit_openvr(IDirect3DSurface9* first, IDirect3DSurface9* second,
                           bool side_by_side)
        {
            g_no_frame = !xr_frame_begun();
            if (g_no_frame)
                return false;
            OvrImage l{}, r{};
            bool ok = prepare_openvr(first, &l);
            if (ok)
            {
                if (second)
                    ok = prepare_openvr(second, &r);
                else
                    r = l;
            }
            float lb[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
            float rb[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
            if (side_by_side && !second)
            {
                lb[2] = 0.5f;
                rb[0] = 0.5f;
                if (tune_swap_eyes())
                {
                    lb[0] = 0.5f; lb[2] = 1.0f;
                    rb[0] = 0.0f; rb[2] = 0.5f;
                }
            }
            g_vr->LockSubmissionQueue();
            if (ok)
                ok = ovr_submit(l, lb, r, rb);
            xr_frame_end(nullptr, nullptr);
            g_vr->UnlockSubmissionQueue();
            return ok;
        }

        // One surface holding both eyes side by side, one surface shown to
        // both eyes (mono), or a surface per eye (second != null).
        bool submit_surfaces(IDirect3DSurface9* first, IDirect3DSurface9* second,
                             bool side_by_side)
        {
            if (vr_backend() == VrBackendOpenVr)
                return submit_openvr(first, second, side_by_side);
            g_no_frame = !xr_frame_begun();
            if (g_no_frame)
                return false;

            // Async frame end: the last frame's end first, then this frame's
            // xrBeginFrame, which xr_frame_wait left until now.
            const bool async_end = g_end_thread != nullptr;
            if (async_end)
            {
                end_join();
                // Under the queue lock: Virtual Desktop's xrBeginFrame submits
                // GPU timer work on the game's VkQueue, and DXVK's submit
                // thread is busy with this frame by now (unlocked, it lost
                // the device on the headset, 2026-11-22). No drain needed.
                g_vr_async->LockSubmissionQueueAfter(0);
                const bool begun = oxr_frame_begin_deferred();
                g_vr->UnlockSubmissionQueue();
                if (!begun)
                {
                    g_no_frame = true;
                    return false;
                }
            }

            UINT w = 0, h = 0;
            bool ok = surface_size(first, &w, &h) && xr_frame_should_render();
            const unsigned total_w = second ? w * 2 : w;

            if (ok && !xr_swapchain_matches(total_w, h))
            {
                // DXVK's wrappers for the old images go first, and wait for
                // the GPU, so not under the queue lock.
                log_set_activity("DXVK ReleaseExternalImages");
                g_vr->ReleaseExternalImages();
                log_set_activity(nullptr);
                g_vr->LockSubmissionQueue();
                ok = xr_swapchain_create(total_w, h);
                g_vr->UnlockSubmissionQueue();
            }

            uint64_t image = 0;
            bool acquired = false;
            if (ok)
            {
                // The acquire needs the queue to itself, not DXVK drained;
                // with the async end the drain is skipped here too.
                if (async_end)
                    g_vr_async->LockSubmissionQueueAfter(0);
                else
                    g_vr->LockSubmissionQueue();
                acquired = ok = xr_swapchain_acquire(&image);
                g_vr->UnlockSubmissionQueue();
            }

            if (ok)
            {
                D3D9_VR_EXTERNAL_IMAGE dst{};
                dst.Image = image;
                dst.Format = (VkFormat)xr_swapchain_format();
                dst.Width = total_w;
                dst.Height = h;
                const BOOL wait = config().xr_copy_wait ? TRUE : FALSE;
                log_set_activity("DXVK CopySurfaceToImage");
                ok = SUCCEEDED(g_vr->CopySurfaceToImage(first, &dst, 0, 0,
                                                        second ? FALSE : wait));
                if (ok && second)
                    ok = SUCCEEDED(g_vr->CopySurfaceToImage(second, &dst,
                                                            (INT)w, 0, wait));
                log_set_activity(nullptr);
                if (!ok)
                {
                    static bool reported = false;
                    if (!reported)
                    {
                        reported = true;
                        log("submit: DXVK could not copy the %ux%u frame into "
                            "the %ux%u swapchain image (multisampled, or the "
                            "wrong size)", w, h, total_w, h);
                    }
                }
            }

            // Each eye is a rectangle of the one image.
            XrRect left{ 0, 0, (int)total_w, (int)h };
            XrRect right = left;
            if (second || side_by_side)
            {
                left.width = right.width = (int)(total_w / 2);
                right.x = left.width;
                // Inverted stereo is hard to put into words and instant to
                // recognise, so it is a key rather than a rebuild. A pair of
                // surfaces is already swapped by the caller.
                if (side_by_side && tune_swap_eyes())
                {
                    const XrRect t = left;
                    left = right;
                    right = t;
                }
            }

            if (async_end && ok && acquired)
            {
                UINT64 sequence = 0;
                if (SUCCEEDED(g_vr_async->FlushForSubmit(&sequence)))
                {
                    const bool layer = oxr_frame_end_async(&left, &right, true);
                    end_post(sequence);
                    return layer;
                }
            }

            // The frame is always ended, with no layer if anything above
            // failed: a frame begun and never ended stalls the session.
            g_vr->LockSubmissionQueue();
            if (acquired)
                xr_swapchain_release();
            const bool ended = xr_frame_end(ok ? &left : nullptr,
                                            ok ? &right : nullptr);
            g_vr->UnlockSubmissionQueue();
            return ok && ended;
        }

        // Both eyes from one double-wide surface.
        bool submit_side_by_side(IDirect3DSurface9* surface)
        {
            return submit_surfaces(surface, nullptr, true);
        }

        bool submit_pair(IDirect3DSurface9* left, IDirect3DSurface9* right)
        {
            return submit_surfaces(left, right == left ? nullptr : right, false);
        }
        // The game's FSAA (launcher "EnableFSAA", 2026-10-04) makes the back
        // buffer multisampled, which the compositor cannot take. It is
        // resolved into this single-sample copy first (StretchRect).
        IDirect3DSurface9* g_resolve = nullptr;
        UINT g_resolve_w = 0, g_resolve_h = 0;

        IDirect3DSurface9* resolved_back_buffer(IDirect3DSurface9* back)
        {
            D3DSURFACE_DESC d{};
            if (!back || FAILED(back->GetDesc(&d)) ||
                d.MultiSampleType == D3DMULTISAMPLE_NONE)
                return back;
            if (g_resolve && (g_resolve_w != d.Width || g_resolve_h != d.Height))
            {
                g_resolve->Release();
                g_resolve = nullptr;
            }
            if (!g_resolve)
            {
                const HRESULT hr = g_device->CreateRenderTarget(d.Width,
                    d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE,
                    &g_resolve, nullptr);
                if (FAILED(hr) || !g_resolve)
                {
                    g_resolve = nullptr;
                    static bool reported = false;
                    if (!reported)
                    {
                        reported = true;
                        log("submit: could not make the FSAA resolve target "
                            "%ux%u (0x%08lX)", d.Width, d.Height, hr);
                    }
                    return nullptr;
                }
                g_resolve_w = d.Width;
                g_resolve_h = d.Height;
                log("submit: back buffer is multisampled (type %d, quality "
                    "%lu); resolving into a %ux%u copy for the compositor",
                    (int)d.MultiSampleType, d.MultiSampleQuality, d.Width,
                    d.Height);
            }
            if (FAILED(g_device->StretchRect(back, nullptr, g_resolve,
                                             nullptr, D3DTEXF_NONE)))
                return nullptr;
            return g_resolve;
        }

        bool g_ready = false;
        unsigned g_frames = 0;
        unsigned g_failures = 0;

        // Reported once rather than every frame; a per-frame failure would
        // otherwise fill the log faster than anything useful could be read.
        void report_once(const char* what, HRESULT hr)
        {
            if (g_failures++ == 0)
                log("submit: %s failed (0x%08lX) -- reporting once", what, hr);
        }
    }

    namespace
    {
        // A wide flat photo: counts down, keeps the last normal image, has
        // the next frame drawn as the photo and shows the kept image in the
        // headset meanwhile.
        enum PhotoPhase { PhotoIdle, PhotoCountdown, PhotoArmed };
        PhotoPhase g_photo_phase = PhotoIdle;
        ULONGLONG g_photo_due = 0;
        int g_photo_shown = 0;
        IDirect3DSurface9* g_photo_keep = nullptr;

        void photo_release()
        {
            if (g_photo_keep)
                g_photo_keep->Release();
            g_photo_keep = nullptr;
        }

        void photo_failed(const char* why, HRESULT hr)
        {
            log("photo: %s (0x%08lX)", why, hr);
            vr_submit_notice(trw(L"Photo"),
                             trw(L"The photo could not be saved."));
        }

        // Once a frame, before the notices are drawn.
        void photo_countdown()
        {
            wchar_t name[64]{};
            if (photo_save_result(name, 64))
            {
                wchar_t body[160]{};
                _snwprintf_s(body, _TRUNCATE, L"%ls\n%ls",
                             trw(name[0] ? L"Saved in the photos folder:"
                                         : L"The photo could not be saved."),
                             name);
                vr_submit_notice(trw(L"Photo"), body);
            }
            if (g_photo_phase != PhotoCountdown)
                return;
            const ULONGLONG now = GetTickCount64();
            const int left = now >= g_photo_due ? 0
                : (int)((g_photo_due - now + 999) / 1000);
            if (left > 0 && left != g_photo_shown)
            {
                wchar_t body[160]{};
                _snwprintf_s(body, _TRUNCATE, L"%ls\n%d",
                             trw(L"Look at the middle of the picture."),
                             left);
                vr_submit_notice(trw(L"Photo"), body);
                g_photo_shown = left;
            }
        }

        // The finished normal image, just before it is submitted.
        void photo_arm(IDirect3DSurface9* image)
        {
            if (g_photo_phase != PhotoCountdown ||
                GetTickCount64() < g_photo_due)
                return;
            g_photo_phase = PhotoIdle;
            photo_release();
            D3DSURFACE_DESC d{};
            HRESULT hr = image->GetDesc(&d);
            if (SUCCEEDED(hr))
                hr = g_device->CreateRenderTarget(d.Width, d.Height, d.Format,
                    D3DMULTISAMPLE_NONE, 0, FALSE, &g_photo_keep, nullptr);
            if (SUCCEEDED(hr))
                hr = g_device->StretchRect(image, nullptr, g_photo_keep,
                                           nullptr, D3DTEXF_NONE);
            if (FAILED(hr))
            {
                photo_release();
                photo_failed("no copy of the last image", hr);
                return;
            }
            g_photo_phase = PhotoArmed;
        }

        void photo_capture(IDirect3DSurface9* image)
        {
            D3DSURFACE_DESC d{};
            HRESULT hr = image->GetDesc(&d);
            const bool ten = d.Format == D3DFMT_A2R10G10B10;
            if (SUCCEEDED(hr) && !ten && d.Format != D3DFMT_A8R8G8B8 &&
                d.Format != D3DFMT_X8R8G8B8)
                hr = E_NOTIMPL;
            IDirect3DSurface9* memory = nullptr;
            if (SUCCEEDED(hr))
                hr = g_device->CreateOffscreenPlainSurface(d.Width, d.Height,
                    d.Format, D3DPOOL_SYSTEMMEM, &memory, nullptr);
            if (SUCCEEDED(hr))
                hr = g_device->GetRenderTargetData(image, memory);
            D3DLOCKED_RECT lock{};
            if (SUCCEEDED(hr))
                hr = memory->LockRect(&lock, nullptr, D3DLOCK_READONLY);
            if (SUCCEEDED(hr))
            {
                const size_t row = (size_t)d.Width * 4;
                unsigned char* pixels =
                    static_cast<unsigned char*>(malloc(row * d.Height));
                if (!pixels)
                    hr = E_OUTOFMEMORY;
                for (UINT y = 0; pixels && y < d.Height; ++y)
                {
                    const unsigned char* from =
                        static_cast<const unsigned char*>(lock.pBits) +
                        (size_t)y * lock.Pitch;
                    memcpy(pixels + row * y, from, row);
                    if (!ten)
                        continue;
                    DWORD* p = reinterpret_cast<DWORD*>(pixels + row * y);
                    for (UINT x = 0; x < d.Width; ++x)
                        p[x] = ((p[x] >> 22 & 255) << 16) |
                               ((p[x] >> 12 & 255) << 8) | (p[x] >> 2 & 255);
                }
                memory->UnlockRect();
                if (pixels && !photo_save_async(pixels, d.Width, d.Height))
                    hr = E_FAIL;
            }
            if (memory)
                memory->Release();
            if (FAILED(hr))
                photo_failed("could not read the image back", hr);
        }
    }

    void vr_submit_take_photo()
    {
        if (g_photo_phase != PhotoIdle || vr_photo_frame())
            return;
        g_photo_phase = PhotoCountdown;
        g_photo_due = GetTickCount64() + 3000;
        g_photo_shown = 0;
    }

    bool vr_submit_ready()
    {
        return g_ready;
    }

    void vr_submit_release_targets()
    {
        menu_model_marks_release();
        photo_release();
        g_photo_phase = PhotoIdle;
        vr_photo_end();
        imgui_release();
        sharpen_release();
        ao_release();
        pouch_meshes_release();
        blur_release();
        if (g_resolve)
        {
            g_resolve->Release();
            g_resolve = nullptr;
        }
    }

    bool vr_submit_init(IDirect3DDevice9* real_device)
    {
        // The in-game anti-aliasing toggle makes the game release its
        // device and create a new one (log 2026-10-04: a second CreateDevice,
        // then a crash). Everything made on the old device -- the interop,
        // the resolve target, the icon and panel textures -- goes, and the
        // interop is rebuilt on the new device.
        if (g_ready && real_device && real_device != g_device)
        {
            log("submit: the game created a new device; rebinding the VR "
                "submit path to it");
            vr_submit_release_targets();
            IDirect3DTexture9** owned[] = { &g_badge, &g_gear_icons[0],
                &g_gear_icons[1], &g_gear_icons[2], &g_gear_icons[3],
                &g_gear_handle, &g_gear_tile, &g_tuning_panel };
            for (IDirect3DTexture9** texture : owned)
                if (*texture)
                {
                    (*texture)->Release();
                    *texture = nullptr;
                }
            g_badge_tried = false;
            g_gear_icons_tried = false;
            g_tuning_panel_text[0] = 0;
            hud_capture_device_changed();
            vr_submit_shutdown();
        }
        if (g_ready)
            return true;
        if (!real_device || !vr_ready() || !config().vr_submit)
            return false;

        // Direct3DCreateVR9 only exists in our DXVK fork. On stock DXVK or on
        // Windows' d3d9 it is simply absent, and we stay mono-on-screen.
        HMODULE backend = GetModuleHandleW(L"d3d9_dxvk.dll");
        if (!backend)
        {
            log("submit: d3d9_dxvk.dll is not loaded -- set backend = dxvk");
            return false;
        }

        PFN_Direct3DCreateVR9 create =
            (PFN_Direct3DCreateVR9)GetProcAddress(backend, "Direct3DCreateVR9");
        if (!create)
        {
            log("submit: this DXVK has no Direct3DCreateVR9 -- it is not our fork. "
                "Run build_dxvk.bat and install.bat dxvk.");
            return false;
        }

        IDirect3DVR9* created = nullptr;
        const HRESULT hr = create(real_device, &created);
        if (FAILED(hr) || !created)
        {
            log("submit: Direct3DCreateVR9 failed (0x%08lX)", hr);
            return false;
        }
        // The interface grew for OpenXR and its IID changed with it, so a
        // d3d9_dxvk.dll from an older release is refused here rather than
        // called through a vtable it does not have.
        IDirect3DVR9* checked = nullptr;
        if (FAILED(created->QueryInterface(__uuidof(IDirect3DVR9),
                                           (void**)&checked)) || !checked)
        {
            created->Release();
            log("submit: d3d9_dxvk.dll is from an older release (no OpenXR "
                "interop) -- install the one built with this d3d9.dll");
            return false;
        }
        checked->Release();

        D3D9_VR_DEVICE_DESC desc{};
        if (FAILED(created->GetDeviceDesc(&desc)) || !desc.Instance ||
            !desc.PhysicalDevice || !desc.Device)
        {
            created->Release();
            log("submit: DXVK did not describe its Vulkan device");
            return false;
        }

        XrVulkanHandles vk{};
        vk.instance = desc.Instance;
        vk.physical_device = desc.PhysicalDevice;
        vk.device = desc.Device;
        vk.queue_family = desc.QueueFamilyIndex;
        vk.queue_index = desc.QueueIndex;
        // The runtime may use the queue while it sets the session up.
        created->LockSubmissionQueue();
        const bool session = xr_session_create(vk);
        created->UnlockSubmissionQueue();
        if (!session)
        {
            created->Release();
            log("submit: no OpenXR session -- the game runs flat");
            return false;
        }

        if (config().stereo_dxvk)
        {
            if (SUCCEEDED(created->QueryInterface(__uuidof(IDirect3DVR9_1),
                                                  (void**)&g_vr_stereo)) &&
                g_vr_stereo)
                log("submit: stereo draws in DXVK on (stereo_dxvk = 1): "
                    "each scene draw is handed over once, with both eyes");
            else
            {
                g_vr_stereo = nullptr;
                log("submit: stereo_dxvk = 1 but this d3d9_dxvk.dll has no "
                    "stereo draws -- each eye is drawn the old way");
            }
        }
        g_device = real_device;
        if (config().xr_async_end && vr_backend() == VrBackendOpenXr)
        {
            if (FAILED(created->QueryInterface(__uuidof(IDirect3DVR9_1),
                                               (void**)&g_vr_async)))
                g_vr_async = nullptr;
            if (!g_vr_async)
                log("submit: xr_async_end = 1 but this d3d9_dxvk.dll cannot "
                    "end frames off the game's thread -- left off");
        }
        g_vr = created;
        g_ready = true;
        log("submit: Vulkan interop and VR session up");
        end_thread_start();
        return true;
    }

    void vr_submit_device_closing(IDirect3DDevice9* real_device)
    {
        // The session and its swapchain live on this device's VkDevice, so
        // they go while it is still there.
        if (!g_vr || real_device != g_device || !xr_session_exists())
            return;
        log("submit: the device is being released; ending the VR session");
        end_thread_stop();
        g_vr->ReleaseExternalImages();
        g_vr->LockSubmissionQueue();
        xr_session_destroy();
        g_vr->UnlockSubmissionQueue();
    }

    void vr_submit_shutdown()
    {
        end_thread_stop();
        if (g_vr_async)
        {
            g_vr_async->Release();
            g_vr_async = nullptr;
        }
        for (int i = 0; i < 2; ++i)
        {
            if (g_eye[i])
            {
                g_eye[i]->Release();
                g_eye[i] = nullptr;
            }
        }
        if (g_vr_stereo)
        {
            g_vr_stereo->Release();
            g_vr_stereo = nullptr;
        }
        if (g_vr)
        {
            g_vr->Release();
            g_vr = nullptr;
        }
        g_device = nullptr;
        g_ready = false;
    }

    // Performance line every 5 s (user, 2026-10-05: the water area ran at
    // about 30 against 55 elsewhere): the time between frames, how long
    // xrWaitFrame blocked (long = waiting for the headset, so the game was
    // fast enough), how many frames the runtime asked not to be drawn, and
    // the game's draw calls per frame. OpenXR has no frame-timing query, so
    // the GPU and reprojection figures SteamVR used to give are gone.
    namespace
    {
        volatile LONG g_perf_draws = 0;
        LARGE_INTEGER g_perf_qpf{}, g_perf_last_frame{}, g_perf_window{};
        unsigned g_perf_frames = 0, g_perf_not_rendered = 0;
        double g_perf_wait_ms = 0.0, g_perf_frame_ms_max = 0.0;
        LONG g_perf_draw_total = 0;

        double perf_ms(const LARGE_INTEGER& a, const LARGE_INTEGER& b)
        {
            return g_perf_qpf.QuadPart
                ? double(b.QuadPart - a.QuadPart) * 1000.0 /
                  double(g_perf_qpf.QuadPart) : 0.0;
        }

        void perf_frame(const LARGE_INTEGER& after)
        {
            if (!g_perf_qpf.QuadPart)
            {
                QueryPerformanceFrequency(&g_perf_qpf);
                g_perf_window = after;
                g_perf_last_frame = after;
                return;
            }
            const double frame = perf_ms(g_perf_last_frame, after);
            g_perf_last_frame = after;
            if (frame > g_perf_frame_ms_max && frame < 1000.0)
                g_perf_frame_ms_max = frame;
            ++g_perf_frames;
            g_perf_wait_ms += xr_frame_wait_ms();
            if (!xr_frame_should_render())
                ++g_perf_not_rendered;
            g_perf_draw_total += InterlockedExchange(&g_perf_draws, 0);

            const double window = perf_ms(g_perf_window, after);
            if (window >= 5000.0 && g_perf_frames)
            {
                const double n = g_perf_frames;
                log("perf: %.0f fps (frame %.1f ms avg, %.0f worst; "
                    "xrWaitFrame %.1f ms), %u frames not drawn at the "
                    "runtime's request, %.0f draws/frame",
                    n * 1000.0 / window, window / n, g_perf_frame_ms_max,
                    g_perf_wait_ms / n, g_perf_not_rendered,
                    g_perf_draw_total / n);
                perf_cpu_report(g_perf_frames);
                if (g_end_thread)
                    log("perf async frame end: the game's thread waited "
                        "%.2f ms/frame for the last frame's end",
                        g_end_join_ms / n);
                g_end_join_ms = 0.0;
                camera_perf_instance_report(g_perf_frames);
                g_perf_window = after;
                g_perf_frames = g_perf_not_rendered = 0;
                g_perf_wait_ms = g_perf_frame_ms_max = 0.0;
                g_perf_draw_total = 0;
            }
        }
    }

    void vr_submit_set_game_ramp(const void* ramp_data)
    {
        const D3DGAMMARAMP* ramp = static_cast<const D3DGAMMARAMP*>(ramp_data);
        if (!ramp)
            return;
        // The best straight line through it (least squares on the mean of
        // the three channels): brightness and contrast are what the game's
        // sliders make of a ramp, so a line is all it holds.
        double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            const double x = i / 255.0;
            const double y = (ramp->red[i] + ramp->green[i] + ramp->blue[i]) /
                             (3.0 * 65535.0);
            sx += x;
            sy += y;
            sxx += x * x;
            sxy += x * y;
        }
        const double n = 256.0;
        const double var = sxx - sx * sx / n;
        if (!(var > 1e-9))
            return;
        const double c = (sxy - sx * sy / n) / var;
        const double k = (sy - c * sx) / n;
        if (!std::isfinite(c) || !std::isfinite(k) || c <= 0.05)
            return;
        const bool changed = !g_ramp_seen || fabs(c - g_ramp_c) > 0.01 ||
                             fabs(k - g_ramp_k) > 0.005;
        g_ramp_c = (float)c;
        g_ramp_k = (float)k;
        g_ramp_seen = true;
        if (changed)
            log("picture: the game set its gamma ramp -- contrast %.2f, "
                "offset %+.3f%s", c, k, config().picture_follow_game
                ? "; applied to the headset"
                : " (ignored: picture_follow_game = 0)");
    }

    void vr_submit_notice(const wchar_t* title, const wchar_t* body)
    {
        if (!title || !body)
            return;
        wcsncpy_s(g_notice_title, title, _TRUNCATE);
        wcsncpy_s(g_notice_body, body, _TRUNCATE);
        g_notice_dirty = true;
        g_notice_at = GetTickCount64();
    }

    void vr_submit_note_draw()
    {
        InterlockedIncrement(&g_perf_draws);
        if (!g_ao_drawn && config().ambient_occlusion > 0.0f &&
            ui_drawing_interface() && !ui_drawing_world_marker())
            draw_ambient_occlusion();
        // Theatre: the surround goes in before the first interface draw,
        // when both eyes' scene is finished, so subtitles and menus stay
        // on top of it.
        if (vr_theatre_active() && ui_drawing_interface() &&
            !ui_drawing_world_marker())
            draw_theatre_surround(nullptr);
        if (vr_diorama_active() && ui_drawing_interface() &&
            !ui_drawing_world_marker())
            draw_diorama(nullptr);
        if (ui_drawing_interface() && vr_menu_platform_active())
            draw_menu_platform();
        if (vr_submit_wants_menu_blur())
            draw_menu_blur();
    }

    void vr_submit_note_menu_model(IDirect3DDevice9* device)
    {
        if (g_model_marked_depth || !device || device != g_device)
            return;
        if (FAILED(device->GetRenderTarget(0, &g_model_marked_target)) ||
            FAILED(device->GetDepthStencilSurface(&g_model_marked_depth)))
            menu_model_marks_release();
    }

    bool vr_submit_menu_model_marked()
    {
        return g_model_marked_depth != nullptr;
    }

    bool vr_submit_wants_menu_blur()
    {
        return !g_blur_drawn && config().menu_blur && config().menu_style &&
               ui_interface_world_locked() && stereo_same_frame_active() &&
               ui_menu_backdrops(nullptr, 0) > 0;
    }

    bool vr_submit_imgui_pointing()
    {
        return g_imgui_pointing_at &&
               GetTickCount64() - g_imgui_pointing_at < 150;
    }

    void vr_submit_wait()
    {
        if (!g_ready)
            return;

        log_install_crash_handler();
        // A frame the submit path did not end (no back buffer, an early
        // return) is ended empty before the next one is begun.
        if (xr_frame_begun())
        {
            end_join();
            g_vr->LockSubmissionQueue();
            xr_frame_end(nullptr, nullptr);
            g_vr->UnlockSubmissionQueue();
        }

        XrFrame frame{};
        if (!xr_frame_wait(&frame))
            return;
        LARGE_INTEGER after{};
        QueryPerformanceCounter(&after);
        if (frame.eyes_valid)
            vr_set_eye_views(frame.eyes);
        vr_set_render_poses(frame.poses, kPoseCount);
        if (g_photo_phase == PhotoArmed)
        {
            // No wider than the game has scenery for.
            const float widest = tune_cull_fov() - 4.0f;
            const float degrees = fminf(config().photo_fov,
                                        fmaxf(60.0f, widest));
            g_photo_phase = PhotoIdle;
            if (vr_photo_begin(degrees))
                log("photo: this frame is a photo, %.0f degrees wide",
                    degrees);
            else
                photo_failed("no head pose", E_FAIL);
        }
        perf_frame(after);
    }

    void vr_submit_frame(IDirect3DSurface9* back_buffer)
    {
        PerfCpuScope perf_scope(PerfSubmit);
        imgui_state_reset();
        hud_capture_frame();
        ui_space_frame();
        camera_core_position_restore();
        menu_model_marks_clear();
        if (!g_ready || !back_buffer)
            return;

        // Mono: one image, both eyes, no copy.
        if (!config().stereo)
        {
            draw_settings_panel(back_buffer, 1);
            draw_picture_adjust(back_buffer);
            const bool ok = submit_pair(back_buffer, back_buffer);

            if (!ok)
            {
                if (!g_no_frame && g_failures++ == 0)
                    log("submit: the compositor would not take the frame -- reporting once");
                return;
            }
            if (++g_frames == 1)
                log("submit: first frame accepted (mono)");
            return;
        }

        // Same-frame stereo has already drawn both eyes into this surface,
        // side by side. No eye targets, no StretchRect, and both halves are
        // from the same instant.
        if (stereo_same_frame_active())
        {
            // No interface draw this frame: these go on here.
            draw_ambient_occlusion();
            g_ao_drawn = false;
            if (config().ambient_occlusion <= 0.0f)
                ao_release();
            // Counted afresh each frame: a level's old near plane must not
            // outvote the one in use.
            vr_world_depth_kinds_reset();
            draw_theatre_surround(back_buffer);
            g_theatre_drawn = false;
            g_diorama_drawn = false;
            g_platform_drawn = false;
            g_blur_drawn = false;
            if (g_blur_at && GetTickCount64() - g_blur_at > 3000)
                blur_release();
            // The headset shows the last normal image while a photo is drawn, so
            // the mod's own overlays stay out of it.
            const bool photo = vr_photo_frame();
            if (!photo)
            {
            photo_countdown();
            vr_menu_layout_frame();
            if (g_platform_at && GetTickCount64() - g_platform_at > 3000)
                platform_release();
            draw_holster_debug(back_buffer);
            draw_hand_tuning_debug(back_buffer);
            draw_handhold_debug(back_buffer);
            draw_aim_debug_laser(back_buffer);
            draw_pouch_items(back_buffer);
            draw_bike_bars(back_buffer);
            draw_imgui_panel(back_buffer);
            draw_gear_tuning_panel(back_buffer);
            draw_hand_calibration_panel(back_buffer);
            draw_notice_panel(back_buffer);
            draw_hand_calibration_controllers(back_buffer);
            draw_hand_ruler(back_buffer);
            draw_secure_grab_badge(back_buffer);
            draw_gear_cross(back_buffer);
            draw_gear_cross_debug_pass(back_buffer);
            draw_finger_debug(back_buffer);
            draw_tp_sliders(back_buffer);
            draw_pluck_ring(back_buffer);
            draw_rear_debug(back_buffer);
            draw_comfort_vignette(back_buffer, camera_comfort_vignette());
            draw_aim_crosshair(back_buffer);
            draw_menu_pointer(back_buffer);
            // The settings overlay, over the game and the mod's own drawing.
            draw_settings_panel(back_buffer, 2);
            }
            else
                draw_pouch_items(back_buffer);
            // Nothing flips the eye on this path, so anything that misses the
            // per-pass substitution would otherwise keep whichever eye happened
            // to be current when the mode started. Centre is the honest answer
            // for a draw with no eye of its own.
            vr_set_current_eye(EyeCenter);
            // Last, so it covers the game, its HUD and the mod's own drawing.
            draw_picture_adjust(back_buffer);

            IDirect3DSurface9* submitted = resolved_back_buffer(back_buffer);
            // Sharpening (CAS) on the finished image, each eye in its half.
            // Colour grade first (Anniversary's full grade; nothing at the
            // defaults), then sharpening on the graded image.
            if (submitted)
            {
                const Config& c = config();
                GradeSettings grade;
                grade.fake_hdr = c.picture_fake_hdr;
                grade.temperature = c.picture_temperature;
                grade.tint = c.picture_tint;
                grade.lift = c.picture_lift;
                grade.gamma = c.picture_gamma;
                grade.gain = c.picture_gain;
                grade.lut = c.picture_lut;
                grade.lut_strength = c.picture_lut_strength;
                grade.saturation = c.picture_saturation;
                grade.vibrance = c.picture_vibrance;
                grade.posterize = c.picture_posterize;
                grade_apply(g_device, submitted, photo ? 1 : 2, grade);
            }
            if (submitted && config().sharpening > 0.0f)
                sharpen_apply(g_device, submitted, photo ? 1 : 2,
                              config().sharpening);
            if (photo)
            {
                if (submitted)
                    photo_capture(submitted);
                submitted = g_photo_keep;
                vr_photo_end();
            }
            else if (submitted)
                photo_arm(submitted);
            if (!submitted || !submit_side_by_side(submitted))
            {
                if (!g_no_frame && g_failures++ == 0)
                    log("submit: the compositor would not take the side-by-side "
                        "frame -- reporting once");
                return;
            }
            if (++g_frames == 1)
                log("submit: first side-by-side frame accepted");
            return;
        }

        if (!ensure_eye_targets(back_buffer))
            return;

        // The frame just drawn belongs to whichever eye was current while it
        // was being drawn. Keep it, so the other eye still has something to
        // show while it waits its turn.
        const int drawn = (vr_current_eye() == EyeRight) ? 1 : 0;
        draw_settings_panel(back_buffer, 1, drawn);
        draw_picture_adjust(back_buffer);
        HRESULT hr = g_device->StretchRect(back_buffer, nullptr,
                                           g_eye[drawn], nullptr, D3DTEXF_NONE);
        if (FAILED(hr))
        {
            report_once("StretchRect into the eye target", hr);
            return;
        }
        g_eye_ready[drawn] = true;
        if (drawn == 0)
            screenshot_maybe(g_eye[0]);

        // Until both eyes have been drawn once, show the fresh one in both --
        // otherwise the first frames have one blank eye, which is unpleasant.
        IDirect3DSurface9* left  = g_eye_ready[0] ? g_eye[0] : g_eye[drawn];
        IDirect3DSurface9* right = g_eye_ready[1] ? g_eye[1] : g_eye[drawn];

        // Inverted stereo is hard to put into words and instant to recognise,
        // so it is a key rather than a rebuild.
        if (tune_swap_eyes())
        {
            IDirect3DSurface9* t = left;
            left = right;
            right = t;
        }

        const bool ok = submit_pair(left, right);

        // Flip first, and unconditionally. Returning early on a failed submit
        // would leave the eye stuck on whichever one it was, so a single bad
        // frame would wedge it into drawing the same eye for ever -- which
        // looks exactly like stereo quietly not working.
        vr_set_current_eye(drawn == 0 ? EyeRight : EyeLeft);
        g_drawn_count[drawn]++;

        if (!ok)
        {
            if (!g_no_frame && g_failures++ == 0)
                log("submit: the compositor would not take the frame -- reporting once");
            return;
        }

        if (++g_frames == 1)
            log("submit: first stereo pair accepted (%ux%u per eye, alternating)",
                g_eye_w, g_eye_h);

        // Proof that the eyes really are alternating, rather than one of them
        // silently getting every frame.
        if ((g_frames % 900u) == 0u)
            log("submit: %u frames drawn for the left eye, %u for the right",
                g_drawn_count[0], g_drawn_count[1]);
    }

    bool vr_submit_stereo_draw_ready()
    {
        return g_ready && g_vr_stereo != nullptr;
    }

    HRESULT vr_submit_draw_stereo(bool indexed, D3DPRIMITIVETYPE type,
                                  INT base_vertex, UINT min_vertex,
                                  UINT num_vertices, UINT start,
                                  UINT primitives,
                                  const D3DVIEWPORT9 viewport[2],
                                  const float c0[2][16])
    {
        if (!g_vr_stereo)
            return S_FALSE;
        D3D9_VR_STEREO_DRAW stereo;
        stereo.Viewport[0] = viewport[0];
        stereo.Viewport[1] = viewport[1];
        memcpy(stereo.VsC0, c0, sizeof(stereo.VsC0));
        // The round table's cut planes, each eye's own (stereo_fill_eyes).
        stereo.ClipPlaneFirst = 0;
        stereo.ClipPlaneCount = 0;
        unsigned cut = 0;
        if (stereo_take_cut(&cut, stereo.ClipPlanes))
            stereo.ClipPlaneCount = cut;
        return indexed
            ? g_vr_stereo->DrawIndexedPrimitiveStereo(type, base_vertex,
                min_vertex, num_vertices, start, primitives, &stereo)
            : g_vr_stereo->DrawPrimitiveStereo(type, start, primitives,
                                               &stereo);
    }
}
