// Screen space ambient occlusion ([vr] ambient_occlusion). See the header.
//
// 1. the scene's depth, anti-aliased or not, is copied into a texture (the
//    RESZ request, which our DXVK build takes on every graphics card);
// 2. half resolution: depth in metres;
// 3. half resolution: how much of the space round each point is filled;
// 4. a 4-pixel blur across and down that stops at depth edges. It is exactly
//    as wide as the sampling pattern repeats, so no noise is left to differ
//    between the eyes;
// 5. full resolution: multiplied onto the picture, the half-size result
//    picked by depth so it does not leak over edges.

#include "ambient_occlusion.h"
#include "ambient_occlusion_math.h"

#include "../common/log.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <cstring>

namespace trlvr
{
    namespace
    {
        const D3DFORMAT kIntz = (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z');
        const D3DFORMAT kResz = (D3DFORMAT)MAKEFOURCC('R', 'E', 'S', 'Z');
        const DWORD kReszRequest = 0x7FA05000;

        // c0: one texel of the source (x, y); of the half-size picture (z, w)
        // c1: this eye's u range in half-size texel centres (x, y), its left
        //     edge (z), front sliver limit (w)
        // c2: viewport min z, 1 / range, a, b (metres)
        // c3: tx, ty, ox, oy
        // c4: radius (m), fade start (m), 1 / fade length, strength
        // c5: blur step (x, y)
        const char kCommon[] =
            "sampler2D s0 : register(s0);\n"
            "sampler2D s1 : register(s1);\n"
            "float4 c0 : register(c0);\n"
            "float4 c1 : register(c1);\n"
            "float4 c2 : register(c2);\n"
            "float4 c3 : register(c3);\n"
            "float4 c4 : register(c4);\n"
            "float4 c5 : register(c5);\n"
            // 0 = the hands' front sliver of depth: no shading there.
            "float metres(float d)\n"
            "{\n"
            "    float z = (d - c2.x) * c2.y;\n"
            "    float w = c2.w / min(z - c2.z, -1e-7);\n"
            "    return d < c1.w ? 0.0 : clamp(w, 0.001, 10000.0);\n"
            "}\n";

        const char kLinear[] =
            "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
            "{\n"
            "    float d = tex2Dlod(s0, float4(uv + 0.5 * c0.xy, 0, 0)).x;\n"
            "    return float4(metres(d), 0, 0, 1);\n"
            "}\n";

        const char kOcclusion[] =
            "float tap(float2 uv) { return tex2Dlod(s0, float4(uv, 0, 0)).x; }\n"
            "float3 place(float2 uv, float d)\n"
            "{\n"
            "    float2 ndc = float2((uv.x - c1.z) * 4.0 - 1.0,\n"
            "                        1.0 - uv.y * 2.0);\n"
            "    return float3((ndc - c3.zw) * c3.xy * d, d);\n"
            "}\n"
            "float3 near_side(float3 a, float3 p, float3 b)\n"
            "{\n"
            "    return abs(b.z - p.z) < abs(p.z - a.z) ? b - p : p - a;\n"
            "}\n"
            "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
            "{\n"
            "    float d = tap(uv);\n"
            "    float fade = saturate(1.0 - (d - c4.y) * c4.z);\n"
            "    float3 p = place(uv, d);\n"
            "    float2 ul = float2(max(uv.x - c0.z, c1.x), uv.y);\n"
            "    float2 ur = float2(min(uv.x + c0.z, c1.y), uv.y);\n"
            "    float2 uu = float2(uv.x, max(uv.y - c0.w, 0.5 * c0.w));\n"
            "    float2 ud = float2(uv.x, min(uv.y + c0.w, 1 - 0.5 * c0.w));\n"
            "    float3 dx = near_side(place(ul, tap(ul)), p,\n"
            "                          place(ur, tap(ur)));\n"
            "    float3 dy = near_side(place(uu, tap(uu)), p,\n"
            "                          place(ud, tap(ud)));\n"
            "    float3 n = cross(dx, dy);\n"
            "    n *= rsqrt(max(dot(n, n), 1e-20));\n"
            "    n = dot(n, p) > 0.0 ? -n : n;\n"
            // The circle on screen, at most an eighth of the eye across.
            "    float2 reach = c4.x / (max(d, 0.001) * c3.xy);\n"
            "    reach *= min(1.0, 0.25 / max(reach.x, reach.y));\n"
            "    reach *= float2(0.25, -0.5);\n"
            // Sixteen turns, one for each pixel of a 4 x 4 block.
            "    float2 cell = floor(float2(uv.x - c1.z, uv.y) / c0.zw);\n"
            "    cell -= 4.0 * floor(cell / 4.0);\n"
            "    float id = (cell.x * 4.0 + cell.y) * 7.0;\n"
            "    id = (id - 16.0 * floor(id / 16.0)) / 16.0;\n"
            "    float2 dir;\n"
            "    sincos(id * 6.2831853, dir.y, dir.x);\n"
            "    float sum = 0.0;\n"
            "    [unroll] for (int i = 0; i < 12; ++i)\n"
            "    {\n"
            "        dir = float2(dir.x * -0.737369 - dir.y * 0.675490,\n"
            "                     dir.x * 0.675490 + dir.y * -0.737369);\n"
            "        float2 at = uv + dir * reach * ((i + 0.5 + id) / 12.5);\n"
            "        at = (floor(at / c0.zw) + 0.5) * c0.zw;\n"
            "        float s = tap(at);\n"
            "        float3 v = place(at, s) - p;\n"
            "        float vv = dot(v, v);\n"
            "        float fall = saturate(1.0 - vv / (c4.x * c4.x));\n"
            "        float up = dot(v, n) * rsqrt(vv + 1e-8) - 0.12;\n"
            "        float ok = (at.x >= c1.x - 1e-6 && at.x <= c1.y + 1e-6\n"
            "            && at.y > 0.0 && at.y < 1.0 && s > 0.0) ? 1.0 : 0.0;\n"
            "        sum += max(up, 0.0) * fall * ok;\n"
            "    }\n"
            "    float open = 1.0 - saturate(sum * (3.0 / 12.0)) * fade;\n"
            "    return float4(d > 0.0 ? open : 1.0, d, 0, 1);\n"
            "}\n";

        const char kBlur[] =
            "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
            "{\n"
            "    float2 mid = tex2Dlod(s0, float4(uv, 0, 0)).xy;\n"
            "    float slack = 1.0 / (0.05 + 0.03 * mid.y);\n"
            "    float sum = mid.x, total = 1.0;\n"
            "    [unroll] for (int i = -2; i <= 2; ++i)\n"
            "    {\n"
            "        if (i != 0)\n"
            "        {\n"
            "            float2 at = uv + c5.xy * i;\n"
            "            at.x = clamp(at.x, c1.x, c1.y);\n"
            "            float2 t = tex2Dlod(s0, float4(at, 0, 0)).xy;\n"
            "            float w = (abs(i) == 2 ? 0.5 : 1.0) *\n"
            "                saturate(1.0 - abs(t.y - mid.y) * slack);\n"
            "            sum += t.x * w;\n"
            "            total += w;\n"
            "        }\n"
            "    }\n"
            "    return float4(sum / total, mid.y, 0, 1);\n"
            "}\n";

        const char kApply[] =
            "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
            "{\n"
            "    float d = metres(tex2Dlod(s1, float4(uv, 0, 0)).x);\n"
            "    float slack = 1.0 / (0.05 + 0.03 * d);\n"
            "    float2 at = uv / c0.zw - 0.5;\n"
            "    float2 base = floor(at);\n"
            "    float2 f = at - base;\n"
            "    float sum = 0.0, total = 0.0;\n"
            "    [unroll] for (int y = 0; y < 2; ++y)\n"
            "    [unroll] for (int x = 0; x < 2; ++x)\n"
            "    {\n"
            "        float2 q = (base + float2(x, y) + 0.5) * c0.zw;\n"
            "        q.x = clamp(q.x, c1.x, c1.y);\n"
            "        float2 t = tex2Dlod(s0, float4(q, 0, 0)).xy;\n"
            "        float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);\n"
            "        w = (w + 0.01) *\n"
            "            (saturate(1.0 - abs(t.y - d) * slack) + 0.0001);\n"
            "        sum += t.x * w;\n"
            "        total += w;\n"
            "    }\n"
            "    float open = d > 0.0 ? sum / total : 1.0;\n"
            "    open = 1.0 - (1.0 - open) * c4.w;\n"
            "    return float4(open, open, open, 1);\n"
            "}\n";

        enum Pass { Linear, Occlusion, Blur, Apply, PassCount };

        IDirect3DDevice9* g_owner = nullptr;
        IDirect3DPixelShader9* g_shaders[PassCount]{};
        IDirect3DTexture9* g_depth = nullptr;   // full size, INTZ
        IDirect3DTexture9* g_metres = nullptr;  // half size, R32F
        IDirect3DTexture9* g_work[2]{};         // half size, G16R16F
        UINT g_w = 0, g_h = 0;
        bool g_failed = false;

        // Graphics card time of the whole effect, one frame at a time.
        IDirect3DQuery9* g_stamp[2]{};
        IDirect3DQuery9* g_disjoint = nullptr;
        IDirect3DQuery9* g_frequency = nullptr;
        bool g_queries_tried = false, g_waiting = false;
        double g_ms_sum = 0.0, g_ms_worst = 0.0;
        unsigned g_ms_count = 0, g_reports = 0;
        ULONGLONG g_report_at = 0;

        template <class T> void drop(T*& p)
        {
            if (p)
                p->Release();
            p = nullptr;
        }

        void drop_textures()
        {
            drop(g_depth);
            drop(g_metres);
            drop(g_work[0]);
            drop(g_work[1]);
            g_w = g_h = 0;
        }

        bool fail(const char* what, HRESULT hr)
        {
            g_failed = true;
            log("ao: off -- %s (0x%08lX)", what, hr);
            return false;
        }

        bool shaders_ready(IDirect3DDevice9* device)
        {
            if (g_shaders[Apply])
                return true;
            HMODULE lib = LoadLibraryW(L"d3dcompiler_47.dll");
            const auto compile = lib
                ? (decltype(&D3DCompile))GetProcAddress(lib, "D3DCompile")
                : nullptr;
            if (!compile)
                return fail("d3dcompiler_47.dll not available", 0);
            const char* const source[PassCount] = { kLinear, kOcclusion,
                                                    kBlur, kApply };
            for (int i = 0; i < PassCount; ++i)
            {
                char text[8192];
                strcpy_s(text, kCommon);
                strcat_s(text, source[i]);
                ID3DBlob* code = nullptr;
                ID3DBlob* errors = nullptr;
                HRESULT hr = compile(text, strlen(text), "ao", nullptr,
                    nullptr, "main", "ps_3_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                    0, &code, &errors);
                if (SUCCEEDED(hr) && code)
                    hr = device->CreatePixelShader(
                        (const DWORD*)code->GetBufferPointer(),
                        &g_shaders[i]);
                else
                    log("ao: shader %d: %s", i, errors
                        ? (const char*)errors->GetBufferPointer() : "?");
                drop(errors);
                drop(code);
                if (FAILED(hr) || !g_shaders[i])
                    return fail("a shader could not be made", hr);
            }
            return true;
        }

        bool textures_ready(IDirect3DDevice9* device, UINT w, UINT h)
        {
            if (g_depth && g_w == w && g_h == h)
                return true;
            drop_textures();
            IDirect3D9* d3d = nullptr;
            D3DDEVICE_CREATION_PARAMETERS made{};
            D3DDISPLAYMODE mode{};
            if (FAILED(device->GetDirect3D(&d3d)) || !d3d)
                return fail("no Direct3D object", 0);
            device->GetCreationParameters(&made);
            d3d->GetAdapterDisplayMode(made.AdapterOrdinal, &mode);
            const HRESULT resz = d3d->CheckDeviceFormat(made.AdapterOrdinal,
                made.DeviceType, mode.Format, D3DUSAGE_RENDERTARGET,
                D3DRTYPE_SURFACE, kResz);
            d3d->Release();
            if (FAILED(resz))
                return fail("this d3d9_dxvk.dll cannot copy the depth buffer; "
                            "install the one that came with this version",
                            resz);
            HRESULT hr = device->CreateTexture(w, h, 1, D3DUSAGE_DEPTHSTENCIL,
                kIntz, D3DPOOL_DEFAULT, &g_depth, nullptr);
            if (SUCCEEDED(hr))
                hr = device->CreateTexture(w / 2, h / 2, 1,
                    D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT,
                    &g_metres, nullptr);
            for (IDirect3DTexture9*& t : g_work)
                if (SUCCEEDED(hr))
                    hr = device->CreateTexture(w / 2, h / 2, 1,
                        D3DUSAGE_RENDERTARGET, D3DFMT_G16R16F,
                        D3DPOOL_DEFAULT, &t, nullptr);
            if (FAILED(hr))
            {
                drop_textures();
                return fail("its textures could not be made", hr);
            }
            g_w = w;
            g_h = h;
            log("ao: ready, %ux%u per eye, worked out at half size", w / 2, h);
            return true;
        }

        // True: time this frame.
        bool timer_begin(IDirect3DDevice9* device)
        {
            if (!g_queries_tried)
            {
                g_queries_tried = true;
                if (FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP,
                                               &g_stamp[0])) ||
                    FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP,
                                               &g_stamp[1])) ||
                    FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT,
                                               &g_disjoint)) ||
                    FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ,
                                               &g_frequency)))
                {
                    drop(g_stamp[0]);
                    drop(g_stamp[1]);
                    drop(g_disjoint);
                    drop(g_frequency);
                }
            }
            if (!g_frequency)
                return false;
            if (g_waiting)
            {
                UINT64 t0 = 0, t1 = 0, frequency = 0;
                BOOL disjoint = TRUE;
                // Never waits: not there yet, look again next frame.
                if (g_stamp[1]->GetData(&t1, sizeof(t1), 0) != S_OK ||
                    g_stamp[0]->GetData(&t0, sizeof(t0), 0) != S_OK ||
                    g_disjoint->GetData(&disjoint, sizeof(disjoint), 0) !=
                        S_OK ||
                    g_frequency->GetData(&frequency, sizeof(frequency), 0) !=
                        S_OK)
                    return false;
                g_waiting = false;
                if (!disjoint && frequency && t1 >= t0)
                {
                    const double ms = 1000.0 * (double)(t1 - t0) /
                                      (double)frequency;
                    g_ms_sum += ms;
                    if (ms > g_ms_worst)
                        g_ms_worst = ms;
                    ++g_ms_count;
                }
                const ULONGLONG now = GetTickCount64();
                if (g_ms_count && now - g_report_at > 10000 && g_reports < 60)
                {
                    log("ao: %.2f ms of graphics card time a frame (worst "
                        "%.2f, %u frames)", g_ms_sum / g_ms_count, g_ms_worst,
                        g_ms_count);
                    g_report_at = now;
                    ++g_reports;
                    g_ms_sum = g_ms_worst = 0.0;
                    g_ms_count = 0;
                }
            }
            g_disjoint->Issue(D3DISSUE_BEGIN);
            g_stamp[0]->Issue(D3DISSUE_END);
            return true;
        }

        void timer_end()
        {
            g_stamp[1]->Issue(D3DISSUE_END);
            g_disjoint->Issue(D3DISSUE_END);
            g_frequency->Issue(D3DISSUE_END);
            g_waiting = true;
        }

        struct Vertex
        {
            float x, y, z, rhw, u, v;
        };
    }

    void ao_release()
    {
        drop_textures();
        for (IDirect3DPixelShader9*& s : g_shaders)
            drop(s);
        drop(g_stamp[0]);
        drop(g_stamp[1]);
        drop(g_disjoint);
        drop(g_frequency);
        g_queries_tried = g_waiting = g_failed = false;
        g_owner = nullptr;
    }

    bool ao_draw(IDirect3DDevice9* device, const float clip[2][4][4],
                 float min_z, float max_z, float units,
                 const AoSettings& settings)
    {
        if (!device || !(max_z > min_z) || !(units > 0.0f))
            return false;
        if (g_owner && g_owner != device)
            ao_release();
        g_owner = device;
        AoView view[2];
        if (g_failed || !ao_view_from_clip(clip[0], &view[0]) ||
            !ao_view_from_clip(clip[1], &view[1]))
            return false;

        IDirect3DSurface9* target = nullptr;
        IDirect3DSurface9* depth = nullptr;
        D3DSURFACE_DESC d{}, z{};
        const bool usable =
            SUCCEEDED(device->GetRenderTarget(0, &target)) && target &&
            SUCCEEDED(device->GetDepthStencilSurface(&depth)) && depth &&
            SUCCEEDED(target->GetDesc(&d)) && SUCCEEDED(depth->GetDesc(&z)) &&
            d.Width == z.Width && d.Height == z.Height && d.Width >= 256 &&
            d.Height >= 128;
        IDirect3DStateBlock9* state = nullptr;
        if (!usable || !shaders_ready(device) ||
            !textures_ready(device, d.Width, d.Height) ||
            FAILED(device->CreateStateBlock(D3DSBT_ALL, &state)) || !state)
        {
            drop(target);
            drop(depth);
            return false;
        }
        state->Capture();
        D3DVIEWPORT9 old_viewport{};
        device->GetViewport(&old_viewport);
        const bool timed = timer_begin(device);

        // The depth copy: from the bound depth buffer to texture 0.
        device->SetTexture(0, g_depth);
        device->SetRenderState(D3DRS_POINTSIZE, 0);
        device->SetRenderState(D3DRS_POINTSIZE, kReszRequest);
        device->SetRenderState(D3DRS_POINTSIZE, 0);

        const bool began = SUCCEEDED(device->BeginScene());
        for (DWORD s = 0; s < 8; ++s)
            device->SetTexture(s, nullptr);
        device->SetVertexShader(nullptr);
        device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        const struct { D3DRENDERSTATETYPE name; DWORD value; } states[] = {
            { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE },
            { D3DRS_STENCILENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE },
            { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
            { D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE },
            { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 },
            { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FOGENABLE, FALSE },
            { D3DRS_FILLMODE, D3DFILL_SOLID },
            { D3DRS_COLORWRITEENABLE, 0x0F } };
        for (const auto& s : states)
            device->SetRenderState(s.name, s.value);
        for (DWORD s = 0; s < 2; ++s)
        {
            const struct { D3DSAMPLERSTATETYPE name; DWORD value; } sampler[] =
            {
                { D3DSAMP_MINFILTER, D3DTEXF_POINT },
                { D3DSAMP_MAGFILTER, D3DTEXF_POINT },
                { D3DSAMP_MIPFILTER, D3DTEXF_NONE },
                { D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP },
                { D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP },
                { D3DSAMP_MIPMAPLODBIAS, 0 }, { D3DSAMP_MAXMIPLEVEL, 0 },
                { D3DSAMP_SRGBTEXTURE, FALSE } };
            for (const auto& v : sampler)
                device->SetSamplerState(s, v.name, v.value);
        }

        const float half_w = (float)(d.Width / 2), half_h = (float)(d.Height / 2);
        HRESULT worst = D3D_OK;
        const auto note = [&](HRESULT hr) { if (FAILED(hr)) worst = hr; };
        const auto run = [&](Pass pass, IDirect3DSurface9* to, float w, float h)
        {
            note(device->SetRenderTarget(0, to));
            const D3DVIEWPORT9 whole = { 0, 0, (DWORD)w, (DWORD)h, 0.0f, 1.0f };
            device->SetViewport(&whole);
            device->SetPixelShader(g_shaders[pass]);
            for (int e = 0; e < 2; ++e)
            {
                const float u0 = 0.5f * e, u1 = u0 + 0.5f;
                const AoView& v = view[e];
                const float c[5][4] = {
                    { 1.0f / d.Width, 1.0f / d.Height, 1.0f / half_w,
                      1.0f / half_h },
                    // Lara's front hands are drawn in the first 0.02 of depth.
                    { u0 + 0.5f / half_w, u1 - 0.5f / half_w, u0, 0.0201f },
                    { min_z, 1.0f / (max_z - min_z), v.a, v.b / units },
                    { v.tx, v.ty, v.ox, v.oy },
                    { settings.radius, 15.0f, 1.0f / 15.0f,
                      settings.strength } };
                device->SetPixelShaderConstantF(0, c[0], 5);
                const float x0 = u0 * w - 0.5f, x1 = u1 * w - 0.5f;
                const float y0 = -0.5f, y1 = h - 0.5f;
                const Vertex quad[6] = {
                    { x0, y0, 0, 1, u0, 0 }, { x1, y0, 0, 1, u1, 0 },
                    { x0, y1, 0, 1, u0, 1 }, { x1, y0, 0, 1, u1, 0 },
                    { x1, y1, 0, 1, u1, 1 }, { x0, y1, 0, 1, u0, 1 } };
                note(device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, quad,
                                             sizeof(Vertex)));
            }
        };

        IDirect3DSurface9* metres = nullptr;
        IDirect3DSurface9* work[2]{};
        note(g_metres->GetSurfaceLevel(0, &metres));
        note(g_work[0]->GetSurfaceLevel(0, &work[0]));
        note(g_work[1]->GetSurfaceLevel(0, &work[1]));
        if (SUCCEEDED(worst))
        {
            device->SetDepthStencilSurface(nullptr);
            device->SetTexture(0, g_depth);
            run(Linear, metres, half_w, half_h);
            device->SetTexture(0, g_metres);
            run(Occlusion, work[0], half_w, half_h);
            const float across[4] = { 1.0f / half_w, 0, 0, 0 };
            const float down[4] = { 0, 1.0f / half_h, 0, 0 };
            device->SetPixelShaderConstantF(5, across, 1);
            device->SetTexture(0, g_work[0]);
            run(Blur, work[1], half_w, half_h);
            device->SetPixelShaderConstantF(5, down, 1);
            device->SetTexture(0, nullptr);
            device->SetRenderTarget(0, work[0]);
            device->SetTexture(0, g_work[1]);
            run(Blur, work[0], half_w, half_h);
            // Onto the picture: picture x openness.
            device->SetTexture(0, nullptr);
            device->SetRenderTarget(0, target);
            device->SetTexture(0, g_work[0]);
            device->SetTexture(1, g_depth);
            device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x07);
            if (!settings.show_only)
            {
                device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
                device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
            }
            run(Apply, target, (float)d.Width, (float)d.Height);
        }
        drop(metres);
        drop(work[0]);
        drop(work[1]);
        device->SetTexture(0, nullptr);
        device->SetTexture(1, nullptr);
        if (began)
            device->EndScene();
        device->SetRenderTarget(0, target);
        device->SetDepthStencilSurface(depth);
        if (timed)
            timer_end();
        state->Apply();
        state->Release();
        device->SetViewport(&old_viewport);

        static bool told = false;
        if (!told || (FAILED(worst) && !g_failed))
        {
            told = true;
            log("ao: drawn (0x%08lX), scene %ux%u type %d, depth format %d "
                "range %.3f..%.3f, near %.2f units, lens %.2f x %.2f",
                worst, d.Width, d.Height, (int)d.MultiSampleType,
                (int)z.Format, min_z, max_z, view[0].b / -view[0].a,
                view[0].tx, view[0].ty);
        }
        drop(target);
        drop(depth);
        if (FAILED(worst))
            return fail("a drawing step failed", worst);
        return true;
    }
}
