#include "sharpen.h"

#include "../common/log.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <vector>

namespace trlvr
{
    namespace
    {
        // CAS, sharpen only, after AMD FidelityFX CAS (MIT; see
        // THIRD_PARTY_NOTICES.md). A 3x3 neighbourhood: the more contrast it
        // already has, the less the centre is pushed away from its four
        // neighbours, so edges get little and soft areas more -- less halo
        // and less added shimmer than a plain unsharp mask.
        // c0: texel size (x, y), peak (z: -1 / lerp(8, 5, strength)).
        // c1: the eye's u range in texel centres (x min, y max).
        const char kShader[] =
            "sampler2D src : register(s0);\n"
            "float4 c0 : register(c0);\n"
            "float4 c1 : register(c1);\n"
            "float3 tap(float2 uv, float2 o)\n"
            "{\n"
            "    float2 p = uv + o * c0.xy;\n"
            "    p.x = clamp(p.x, c1.x, c1.y);\n"
            "    return tex2Dlod(src, float4(p, 0, 0)).rgb;\n"
            "}\n"
            "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
            "{\n"
            "    float3 a = tap(uv, float2(-1, -1));\n"
            "    float3 b = tap(uv, float2( 0, -1));\n"
            "    float3 c = tap(uv, float2( 1, -1));\n"
            "    float3 d = tap(uv, float2(-1,  0));\n"
            "    float3 e = tap(uv, float2( 0,  0));\n"
            "    float3 f = tap(uv, float2( 1,  0));\n"
            "    float3 g = tap(uv, float2(-1,  1));\n"
            "    float3 h = tap(uv, float2( 0,  1));\n"
            "    float3 i = tap(uv, float2( 1,  1));\n"
            "    float3 mn = min(min(min(d, e), min(f, b)), h);\n"
            "    float3 mn2 = min(mn, min(min(a, c), min(g, i)));\n"
            "    mn += mn2;\n"
            "    float3 mx = max(max(max(d, e), max(f, b)), h);\n"
            "    float3 mx2 = max(mx, max(max(a, c), max(g, i)));\n"
            "    mx += mx2;\n"
            "    float3 amp = saturate(min(mn, 2.0 - mx) / max(mx, 1e-5));\n"
            "    amp = sqrt(amp);\n"
            "    float3 w = amp * c0.z;\n"
            "    float3 rcpw = 1.0 / (1.0 + 4.0 * w);\n"
            "    return float4(saturate((b * w + d * w + f * w + h * w + e)"
            " * rcpw), 1.0);\n"
            "}\n";

        // Colour grade (2026-12-18; more controls 2026-12-22). Fake HDR =
        // local tone mapping -- the brightness of the surroundings (a
        // two-ring blur, ~1.5% and ~0.7% of the eye's width) is pulled toward
        // mid tones (shadows lifted, highlights rolled off) while the pixel's
        // own detail against it is boosted. It runs first, on the image as
        // the game drew it, so the blur and the pixel agree. Then white
        // balance, lift / gamma / gain, a 3D LUT (ReShade's strip layout:
        // N slices of N x N side by side, blue choosing the slice),
        // saturation, vibrance and posterize.
        // c0: texel size (x, y); c1: the eye's u range (x min, y max);
        // c2: blur radius in texels, fake HDR, saturation, vibrance;
        // c3: temperature, tint, posterize levels;
        // c4: lift, gamma, gain, LUT strength; c5: LUT size (0 = none).
        const char kGradeShader[] =
            "sampler2D src : register(s0);\n"
            "sampler2D lut : register(s1);\n"
            "float4 c0 : register(c0);\n"
            "float4 c1 : register(c1);\n"
            "float4 c2 : register(c2);\n"
            "float4 c3 : register(c3);\n"
            "float4 c4 : register(c4);\n"
            "float4 c5 : register(c5);\n"
            "static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);\n"
            "float luma_at(float2 uv, float2 o)\n"
            "{\n"
            "    float2 p = uv + o * c0.xy;\n"
            "    p.x = clamp(p.x, c1.x, c1.y);\n"
            "    return dot(tex2Dlod(src, float4(p, 0, 0)).rgb, kLuma);\n"
            "}\n"
            "float3 lut_at(float3 col)\n"
            "{\n"
            "    float n = c5.x;\n"
            "    float3 x = saturate(col) * (n - 1.0);\n"
            "    float slice = min(floor(x.b), n - 2.0);\n"
            "    float f = x.b - slice;\n"
            "    float2 p = float2((x.r + 0.5) / (n * n) + slice / n,\n"
            "                      (x.g + 0.5) / n);\n"
            "    float3 a = tex2Dlod(lut, float4(p, 0, 0)).rgb;\n"
            "    float3 b = tex2Dlod(lut, float4(p.x + 1.0 / n, p.y, 0, 0)).rgb;\n"
            "    return lerp(a, b, f);\n"
            "}\n"
            "float4 main(float2 uv : TEXCOORD0) : COLOR0\n"
            "{\n"
            "    float3 e = tex2Dlod(src, float4(uv, 0, 0)).rgb;\n"
            "    float3 o = e;\n"
            "    if (c2.y > 0.001)\n"
            "    {\n"
            "        float L = dot(e, kLuma);\n"
            "        float r = c2.x;\n"
            "        float b = L;\n"
            "        [unroll] for (int i = 0; i < 12; ++i)\n"
            "        {\n"
            "            float a = i * 0.5235988;\n"
            "            float2 d = float2(cos(a), sin(a));\n"
            "            b += luma_at(uv, d * r);\n"
            "            b += luma_at(uv, d * r * 0.45 + float2(-d.y, d.x) * r * 0.12);\n"
            "        }\n"
            "        b /= 25.0;\n"
            "        float k = c2.y;\n"
            "        float base = lerp(b, b * 1.8 / (b + 0.8), k);\n"
            "        float L2 = max(base + (L - b) * (1.0 + 1.6 * k), 0.0);\n"
            "        float3 scaled = e * min(L2 / max(L, 0.02), 4.0);\n"
            "        float3 added = e + (L2 - L);\n"
            "        o = lerp(added, scaled, saturate(L * 12.0));\n"
            "    }\n"
            "    if (c3.x != 0.0 || c3.y != 0.0)\n"
            "    {\n"
            "        float3 m = float3(1.0 + 0.2 * c3.x, 1.0 - 0.15 * c3.y,\n"
            "                          1.0 - 0.25 * c3.x);\n"
            "        o *= m / dot(m, kLuma);\n"
            "    }\n"
            "    if (c4.x != 0.0 || c4.y != 1.0 || c4.z != 1.0)\n"
            "    {\n"
            "        o = c4.z * (o + c4.x * (1.0 - saturate(o)));\n"
            "        o = pow(max(o, 0.0), 1.0 / c4.y);\n"
            "    }\n"
            "    if (c5.x > 1.0 && c4.w > 0.0)\n"
            "        o = lerp(o, lut_at(o), c4.w);\n"
            "    float l = dot(o, kLuma);\n"
            "    o = lerp(float3(l, l, l), o, c2.z);\n"
            "    if (c2.w != 0.0)\n"
            "    {\n"
            "        float s = max(o.r, max(o.g, o.b)) - min(o.r, min(o.g, o.b));\n"
            "        float l2 = dot(o, kLuma);\n"
            "        float amount = c2.w > 0.0 ? c2.w * (1.0 - saturate(s * 1.5))\n"
            "                                  : c2.w;\n"
            "        o = lerp(float3(l2, l2, l2), o, 1.0 + amount);\n"
            "    }\n"
            "    o = saturate(o);\n"
            "    if (c3.z >= 2.0)\n"
            "        o = floor(o * (c3.z - 1.0) + 0.5) / (c3.z - 1.0);\n"
            "    return float4(o, 1.0);\n"
            "}\n";

        typedef HRESULT(WINAPI* PFN_Compile)(LPCVOID, SIZE_T, LPCSTR,
            const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
            ID3DBlob**, ID3DBlob**);

        IDirect3DDevice9* g_owner = nullptr;
        IDirect3DPixelShader9* g_shader = nullptr;
        bool g_shader_failed = false;
        IDirect3DPixelShader9* g_grade = nullptr;
        bool g_grade_failed = false;
        IDirect3DTexture9* g_copy = nullptr;
        UINT g_copy_w = 0, g_copy_h = 0;
        D3DFORMAT g_copy_format = D3DFMT_UNKNOWN;
        bool g_reported = false;

        // The colour-grading LUT (trlvr_luts\<name>): loaded when the name
        // changes; a file that fails is not retried until the name changes.
        IDirect3DTexture9* g_lut = nullptr;
        UINT g_lut_size = 0;
        wchar_t g_lut_name[MAX_PATH] = L"";
        bool g_lut_tried = false;

        void lut_release()
        {
            if (g_lut)
                g_lut->Release();
            g_lut = nullptr;
            g_lut_size = 0;
        }

        // Decodes the image with WIC (part of Windows) into 32-bit BGRA.
        bool lut_decode(const wchar_t* path, UINT* w, UINT* h,
                        std::vector<unsigned char>* pixels)
        {
            const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IWICImagingFactory* factory = nullptr;
            IWICBitmapDecoder* decoder = nullptr;
            IWICBitmapFrameDecode* frame = nullptr;
            IWICFormatConverter* converter = nullptr;
            bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory,
                nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
            ok = ok && SUCCEEDED(factory->CreateDecoderFromFilename(path,
                nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                &decoder));
            ok = ok && SUCCEEDED(decoder->GetFrame(0, &frame));
            ok = ok && SUCCEEDED(factory->CreateFormatConverter(&converter));
            ok = ok && SUCCEEDED(converter->Initialize(frame,
                GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                nullptr, 0.0, WICBitmapPaletteTypeCustom));
            ok = ok && SUCCEEDED(converter->GetSize(w, h)) && *w && *h &&
                 *w <= 8192 && *h <= 8192;
            if (ok)
            {
                pixels->resize((size_t)*w * *h * 4);
                ok = SUCCEEDED(converter->CopyPixels(nullptr, *w * 4,
                    (UINT)pixels->size(), pixels->data()));
            }
            if (converter) converter->Release();
            if (frame) frame->Release();
            if (decoder) decoder->Release();
            if (factory) factory->Release();
            if (SUCCEEDED(init))
                CoUninitialize();
            return ok;
        }

        // The LUT texture for `name`, or null (none, or it failed).
        IDirect3DTexture9* lut_for(IDirect3DDevice9* device,
                                   const wchar_t* name)
        {
            if (!name)
                name = L"";
            if (wcscmp(name, g_lut_name) != 0)
            {
                lut_release();
                wcsncpy_s(g_lut_name, name, _TRUNCATE);
                g_lut_tried = false;
            }
            if (g_lut || g_lut_tried || !g_lut_name[0])
                return g_lut;
            g_lut_tried = true;
            wchar_t path[MAX_PATH]{};
            swprintf(path, MAX_PATH, L"%ls\\trlvr_luts\\%ls", exe_dir(),
                     g_lut_name);
            UINT w = 0, h = 0;
            std::vector<unsigned char> pixels;
            if (!lut_decode(path, &w, &h, &pixels))
            {
                log("grade: could not read the LUT %S", path);
                return nullptr;
            }
            // N slices of N x N side by side (ReShade's layout).
            if (h < 2 || h > 64 || w != h * h)
            {
                log("grade: LUT %S is %ux%u -- expected N*N wide and N high "
                    "(e.g. 1024x32 or 4096x64)", g_lut_name, w, h);
                return nullptr;
            }
            IDirect3DTexture9* texture = nullptr;
            if (FAILED(device->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8,
                                             D3DPOOL_MANAGED, &texture,
                                             nullptr)) || !texture)
            {
                log("grade: could not make the %ux%u LUT texture", w, h);
                return nullptr;
            }
            D3DLOCKED_RECT locked{};
            if (FAILED(texture->LockRect(0, &locked, nullptr, 0)))
            {
                texture->Release();
                return nullptr;
            }
            for (UINT y = 0; y < h; ++y)
                memcpy((unsigned char*)locked.pBits + (size_t)y * locked.Pitch,
                       pixels.data() + (size_t)y * w * 4, (size_t)w * 4);
            texture->UnlockRect(0);
            g_lut = texture;
            g_lut_size = h;
            log("grade: LUT %S loaded (%u^3)", g_lut_name, h);
            return g_lut;
        }

        // Compiled at first use with the system's d3dcompiler_47.dll (in
        // every Windows 10/11), so nothing extra ships with the mod.
        bool make_shader(IDirect3DDevice9* device, const char* source,
                         size_t size, const char* what,
                         IDirect3DPixelShader9*& g_shader,
                         bool& g_shader_failed)
        {
            if (g_shader)
                return true;
            if (g_shader_failed)
                return false;
            g_shader_failed = true;
            HMODULE lib = LoadLibraryW(L"d3dcompiler_47.dll");
            const auto compile = lib ? (PFN_Compile)GetProcAddress(lib,
                                           "D3DCompile") : nullptr;
            if (!compile)
            {
                log("sharpen: d3dcompiler_47.dll not available -- sharpening "
                    "off");
                return false;
            }
            ID3DBlob* code = nullptr;
            ID3DBlob* errors = nullptr;
            const HRESULT hr = compile(source, size, what,
                nullptr, nullptr, "main", "ps_3_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(hr) || !code)
            {
                log("sharpen: the %s shader did not compile (0x%08lX) %s",
                    what, hr, errors ? (const char*)errors->GetBufferPointer() : "");
                if (errors)
                    errors->Release();
                if (code)
                    code->Release();
                return false;
            }
            if (errors)
                errors->Release();
            const HRESULT made = device->CreatePixelShader(
                (const DWORD*)code->GetBufferPointer(), &g_shader);
            code->Release();
            if (FAILED(made) || !g_shader)
            {
                g_shader = nullptr;
                log("sharpen: CreatePixelShader failed (0x%08lX)", made);
                return false;
            }
            g_shader_failed = false;
            log("sharpen: %s shader ready", what);
            return true;
        }

        bool make_copy(IDirect3DDevice9* device, const D3DSURFACE_DESC& d)
        {
            if (g_copy && g_copy_w == d.Width && g_copy_h == d.Height &&
                g_copy_format == d.Format)
                return true;
            if (g_copy)
            {
                g_copy->Release();
                g_copy = nullptr;
            }
            const HRESULT hr = device->CreateTexture(d.Width, d.Height, 1,
                D3DUSAGE_RENDERTARGET, d.Format, D3DPOOL_DEFAULT, &g_copy,
                nullptr);
            if (FAILED(hr) || !g_copy)
            {
                g_copy = nullptr;
                if (!g_reported)
                {
                    g_reported = true;
                    log("sharpen: could not make the %ux%u copy (0x%08lX)",
                        d.Width, d.Height, hr);
                }
                return false;
            }
            g_copy_w = d.Width;
            g_copy_h = d.Height;
            g_copy_format = d.Format;
            return true;
        }

        struct Vertex
        {
            float x, y, z, rhw;
            float u, v;
        };
    }

    void sharpen_release()
    {
        if (g_copy)
            g_copy->Release();
        g_copy = nullptr;
        if (g_shader)
            g_shader->Release();
        g_shader = nullptr;
        g_shader_failed = false;
        if (g_grade)
            g_grade->Release();
        g_grade = nullptr;
        g_grade_failed = false;
        lut_release();
        g_lut_tried = false;
        g_owner = nullptr;
    }

    namespace
    {
    // One full-screen pass of `grade` (false: CAS) over each eye half.
    bool run_pass(IDirect3DDevice9* device, IDirect3DSurface9* target,
                  int halves, bool grade, float strength, const float* c2,
                  int c2_count = 1, IDirect3DTexture9* lut = nullptr)
    {
        if (!device || !target)
            return false;
        if (g_owner && g_owner != device)
            sharpen_release();
        g_owner = device;
        D3DSURFACE_DESC d{};
        const HRESULT described = target->GetDesc(&d);
        if (FAILED(described) || !d.Width || !d.Height ||
            d.MultiSampleType != D3DMULTISAMPLE_NONE)
        {
            static bool told = false;
            if (!told)
            {
                told = true;
                log("sharpen: skipped -- target not usable (0x%08lX, %ux%u, "
                    "multisample %d)", described, d.Width, d.Height,
                    (int)d.MultiSampleType);
            }
            return false;
        }
        IDirect3DPixelShader9* shader = nullptr;
        if (grade ? make_shader(device, kGradeShader, sizeof(kGradeShader) - 1,
                                "grade", g_grade, g_grade_failed)
                  : make_shader(device, kShader, sizeof(kShader) - 1, "CAS",
                                g_shader, g_shader_failed))
            shader = grade ? g_grade : g_shader;
        if (!shader || !make_copy(device, d))
            return false;

        IDirect3DSurface9* copy = nullptr;
        if (FAILED(g_copy->GetSurfaceLevel(0, &copy)) || !copy)
            return false;
        const HRESULT copied = device->StretchRect(target, nullptr, copy,
                                                   nullptr, D3DTEXF_NONE);
        copy->Release();
        if (FAILED(copied))
            return false;

        IDirect3DStateBlock9* state = nullptr;
        if (FAILED(device->CreateStateBlock(D3DSBT_ALL, &state)) || !state)
            return false;
        state->Capture();
        IDirect3DSurface9* old_target = nullptr;
        D3DVIEWPORT9 old_viewport{};
        device->GetRenderTarget(0, &old_target);
        device->GetViewport(&old_viewport);

        bool ok = false;
        if (SUCCEEDED(device->SetRenderTarget(0, target)))
        {
            const D3DVIEWPORT9 viewport = { 0, 0, d.Width, d.Height, 0.0f,
                                            1.0f };
            device->SetViewport(&viewport);
            device->SetVertexShader(nullptr);
            device->SetPixelShader(shader);
            device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
            device->SetTexture(0, g_copy);
            for (DWORD s = 1; s < 8; ++s)
                device->SetTexture(s, nullptr);
            device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            device->SetRenderState(D3DRS_ZENABLE, FALSE);
            device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
            device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
            device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
            device->SetRenderState(D3DRS_FOGENABLE, FALSE);
            // Colour only; whatever is in alpha is left alone.
            device->SetRenderState(D3DRS_COLORWRITEENABLE,
                D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                D3DCOLORWRITEENABLE_BLUE);

            const float s = strength > 1.0f ? 1.0f : strength;
            const float tw = 1.0f / (float)d.Width;
            const float th = 1.0f / (float)d.Height;
            const float c0[4] = { tw, th, -1.0f / (8.0f + (5.0f - 8.0f) * s),
                                  0.0f };
            device->SetPixelShaderConstantF(0, c0, 1);
            if (c2)
                device->SetPixelShaderConstantF(2, c2, c2_count);
            if (lut)
            {
                device->SetTexture(1, lut);
                device->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                device->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                device->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                device->SetSamplerState(1, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                device->SetSamplerState(1, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                device->SetSamplerState(1, D3DSAMP_SRGBTEXTURE, FALSE);
            }

            const int n = halves == 2 ? 2 : 1;
            ok = SUCCEEDED(device->BeginScene());
            if (ok)
            {
                for (int i = 0; i < n; ++i)
                {
                    const float u0 = (float)i / n;
                    const float u1 = (float)(i + 1) / n;
                    const float x0 = u0 * d.Width - 0.5f;
                    const float x1 = u1 * d.Width - 0.5f;
                    const float y1 = (float)d.Height - 0.5f;
                    const float c1[4] = { u0 + 0.5f * tw, u1 - 0.5f * tw,
                                          0.0f, 0.0f };
                    device->SetPixelShaderConstantF(1, c1, 1);
                    const Vertex quad[4] = {
                        { x0, -0.5f, 0.0f, 1.0f, u0, 0.0f },
                        { x1, -0.5f, 0.0f, 1.0f, u1, 0.0f },
                        { x0, y1, 0.0f, 1.0f, u0, 1.0f },
                        { x1, y1, 0.0f, 1.0f, u1, 1.0f } };
                    ok = SUCCEEDED(device->DrawPrimitiveUP(
                        D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex))) && ok;
                }
                device->EndScene();
            }
        }
        if (old_target)
        {
            device->SetRenderTarget(0, old_target);
            old_target->Release();
        }
        device->SetViewport(&old_viewport);
        state->Apply();
        state->Release();
        static bool first[2] = { true, true };
        if (first[grade] && ok)
        {
            first[grade] = false;
            if (grade)
                log("sharpen: grade on the headset image, fake HDR %.2f, "
                    "saturation %.2f, vibrance %.2f, temperature %.2f, tint "
                    "%.2f, lift %.2f, gamma %.2f, gain %.2f, LUT %s, "
                    "posterize %.0f, blur %.1f texels, %ux%u",
                    c2[1], c2[2], c2[3], c2[4], c2[5], c2[8], c2[9], c2[10],
                    lut ? "on" : "off", c2[6],
                    c2[0], d.Width, d.Height);
            else
                log("sharpen: CAS on the headset image, strength %.2f, %d "
                    "eye half(s) of %ux%u", strength, halves == 2 ? 2 : 1,
                    d.Width, d.Height);
        }
        return ok;
    }
    }

    bool sharpen_apply(IDirect3DDevice9* device, IDirect3DSurface9* target,
                       int halves, float strength)
    {
        if (!(strength > 0.0f))
            return false;
        return run_pass(device, target, halves, false, strength, nullptr);
    }

    bool grade_apply(IDirect3DDevice9* device, IDirect3DSurface9* target,
                     int halves, const GradeSettings& g)
    {
        IDirect3DTexture9* lut = (device && g.lut_strength > 0.001f)
            ? lut_for(device, g.lut) : nullptr;
        const bool neutral =
            fabsf(g.saturation - 1.0f) < 0.005f && !(g.fake_hdr > 0.001f) &&
            fabsf(g.temperature) < 0.005f && fabsf(g.tint) < 0.005f &&
            fabsf(g.lift) < 0.002f && fabsf(g.gamma - 1.0f) < 0.005f &&
            fabsf(g.gain - 1.0f) < 0.005f && !lut &&
            fabsf(g.vibrance) < 0.005f && g.posterize < 2.0f;
        if (neutral)
            return false;
        D3DSURFACE_DESC d{};
        if (!target || FAILED(target->GetDesc(&d)) || !d.Width)
            return false;
        const float eye_w = (float)d.Width / (halves == 2 ? 2.0f : 1.0f);
        const float c[16] = {
            fmaxf(2.0f, eye_w * 0.015f), g.fake_hdr, g.saturation, g.vibrance,
            g.temperature, g.tint, g.posterize >= 2.0f ? floorf(g.posterize + 0.5f) : 0.0f,
            0.0f,
            g.lift, g.gamma < 0.1f ? 0.1f : g.gamma, g.gain,
            lut ? g.lut_strength : 0.0f,
            lut ? (float)g_lut_size : 0.0f, 0.0f, 0.0f, 0.0f };
        return run_pass(device, target, halves, true, 0.0f, c, 4, lut);
    }
}
