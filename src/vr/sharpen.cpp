#include "sharpen.h"

#include "../common/log.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstring>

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

        typedef HRESULT(WINAPI* PFN_Compile)(LPCVOID, SIZE_T, LPCSTR,
            const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
            ID3DBlob**, ID3DBlob**);

        IDirect3DDevice9* g_owner = nullptr;
        IDirect3DPixelShader9* g_shader = nullptr;
        bool g_shader_failed = false;
        IDirect3DTexture9* g_copy = nullptr;
        UINT g_copy_w = 0, g_copy_h = 0;
        D3DFORMAT g_copy_format = D3DFMT_UNKNOWN;
        bool g_reported = false;

        // Compiled at first use with the system's d3dcompiler_47.dll (in
        // every Windows 10/11), so nothing extra ships with the mod.
        bool make_shader(IDirect3DDevice9* device)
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
            const HRESULT hr = compile(kShader, sizeof(kShader) - 1, "cas",
                nullptr, nullptr, "main", "ps_3_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(hr) || !code)
            {
                log("sharpen: the CAS shader did not compile (0x%08lX) %s",
                    hr, errors ? (const char*)errors->GetBufferPointer() : "");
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
            log("sharpen: CAS shader ready");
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
        g_owner = nullptr;
    }

    bool sharpen_apply(IDirect3DDevice9* device, IDirect3DSurface9* target,
                       int halves, float strength)
    {
        if (!device || !target || !(strength > 0.0f))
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
        if (!make_shader(device) || !make_copy(device, d))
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
            device->SetPixelShader(g_shader);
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
        static bool first = true;
        if (first && ok)
        {
            first = false;
            log("sharpen: CAS on the headset image, strength %.2f, %d eye "
                "half(s) of %ux%u", strength, halves == 2 ? 2 : 1, d.Width,
                d.Height);
        }
        return ok;
    }
}
