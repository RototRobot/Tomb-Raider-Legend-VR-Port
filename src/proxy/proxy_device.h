#pragma once
// IDirect3DDevice9 wrapper.
//
// Forked from TRAWindowed (MIT, (c) 2018 chreden), which already proved this
// shape of shim works on this exact game. Almost every method is a plain
// forward; the few that are not are in proxy_device.cpp and are where the mod
// actually does something.

#include "../vr/ui_space.h"
#include "../vr/vr_session.h"
#include "../vr/stereo.h"
#include "../vr/camera_head.h"
#include "../vr/hud_capture.h"
#include "../vr/tune.h"
#include "../vr/vr_submit.h"
#include "imgui_overlay.h"
#include "../vr/reflection_stereo.h"
#include "../vr/water_waves.h"
#include "../vr/env_reflect.h"
#include "msaa_cap.h"
#include "gpu_profile.h"
#include "overlay.h"
#include "../vr/perf_cpu.h"
#include "../common/log.h"
#include <cstring>
#include <intrin.h>
#include <d3d9.h>
#include <windows.h>

namespace trlvr
{
    struct ProxyDevice : IDirect3DDevice9
    {
        IDirect3DDevice9* _device;
        IDirect3D9* _parent;
        volatile LONG _ref;

        ProxyDevice(IDirect3DDevice9* device, IDirect3D9* parent)
            : _device(device), _parent(parent), _ref(1)
        {
            gpu_profile_set_device(device);
        }

        ~ProxyDevice()
        {
            stereo_restore_game_state(_device);
            reflection_stereo_release();
            vr_submit_device_closing(_device);
            overlay_device_closing(_device);
            if (_device)
                _device->Release();
            // CreateDevice took a reference on the wrapper that made us.
            if (_parent)
                _parent->Release();
        }

        /*** IUnknown ***/
        // Unlike a plain forward, this hands back the wrapper for the device
        // interfaces. Forwarding would leak the real device to the caller and
        // every call made through it would bypass us.
        STDMETHOD(QueryInterface)(THIS_ REFIID riid, void** ppvObj);

        STDMETHOD_(ULONG, AddRef)(THIS)
        {
            return (ULONG)InterlockedIncrement(&_ref);
        }

        STDMETHOD_(ULONG, Release)(THIS)
        {
            const LONG count = InterlockedDecrement(&_ref);
            if (count == 0)
                delete this;
            return (ULONG)count;
        }

        /*** instrumented ***/
        STDMETHOD(Present)(THIS_ CONST RECT* pSourceRect, CONST RECT* pDestRect, HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion);
        STDMETHOD(Reset)(THIS_ D3DPRESENT_PARAMETERS* pPresentationParameters);
        STDMETHOD(SetVertexShaderConstantF)(THIS_ UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount);
        STDMETHOD(SetTexture)(THIS_ DWORD Stage, IDirect3DBaseTexture9* pTexture) { reflection_stereo_note_texture(Stage, pTexture); return _device->SetTexture(Stage, pTexture); }

        /*** forwarded ***/
        STDMETHOD(TestCooperativeLevel)(THIS) { return _device->TestCooperativeLevel(); }
        STDMETHOD_(UINT, GetAvailableTextureMem)(THIS) { return _device->GetAvailableTextureMem(); }
        STDMETHOD(EvictManagedResources)(THIS) { return _device->EvictManagedResources(); }

        STDMETHOD(GetDirect3D)(THIS_ IDirect3D9** ppD3D9)
        {
            // Hand back the wrapper we were created from, for the same reason
            // QueryInterface does.
            if (!ppD3D9)
                return D3DERR_INVALIDCALL;
            if (_parent)
            {
                _parent->AddRef();
                *ppD3D9 = _parent;
                return D3D_OK;
            }
            return _device->GetDirect3D(ppD3D9);
        }

        STDMETHOD(GetDeviceCaps)(THIS_ D3DCAPS9* pCaps) { return _device->GetDeviceCaps(pCaps); }
        STDMETHOD(GetDisplayMode)(THIS_ UINT iSwapChain, D3DDISPLAYMODE* pMode) { return _device->GetDisplayMode(iSwapChain, pMode); }
        STDMETHOD(GetCreationParameters)(THIS_ D3DDEVICE_CREATION_PARAMETERS* pParameters) { return _device->GetCreationParameters(pParameters); }
        STDMETHOD(SetCursorProperties)(THIS_ UINT XHotSpot, UINT YHotSpot, IDirect3DSurface9* pCursorBitmap) { return _device->SetCursorProperties(XHotSpot, YHotSpot, pCursorBitmap); }
        STDMETHOD_(void, SetCursorPosition)(THIS_ int X, int Y, DWORD Flags) { _device->SetCursorPosition(X, Y, Flags); }
        STDMETHOD_(BOOL, ShowCursor)(THIS_ BOOL bShow) { return _device->ShowCursor(bShow); }
        // Both wrapped: the game presents through the swap chain, so an
        // unwrapped one hides every frame boundary from us.
        STDMETHOD(CreateAdditionalSwapChain)(THIS_ D3DPRESENT_PARAMETERS* pPresentationParameters, IDirect3DSwapChain9** pSwapChain);
        STDMETHOD(GetSwapChain)(THIS_ UINT iSwapChain, IDirect3DSwapChain9** pSwapChain);
        STDMETHOD_(UINT, GetNumberOfSwapChains)(THIS) { return _device->GetNumberOfSwapChains(); }
        // Same-frame stereo leaves the last eye's viewport and c0..c3 on the
        // device between draws (stereo_restore_game_state); each wrapper
        // below that reads, depends on or resets that state puts the game's
        // back first.
        STDMETHOD(GetBackBuffer)(THIS_ UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface9** ppBackBuffer) { return _device->GetBackBuffer(iSwapChain, iBackBuffer, Type, ppBackBuffer); }
        STDMETHOD(GetRasterStatus)(THIS_ UINT iSwapChain, D3DRASTER_STATUS* pRasterStatus) { return _device->GetRasterStatus(iSwapChain, pRasterStatus); }
        STDMETHOD(SetDialogBoxMode)(THIS_ BOOL bEnableDialogs) { return _device->SetDialogBoxMode(bEnableDialogs); }
        STDMETHOD_(void, SetGammaRamp)(THIS_ UINT iSwapChain, DWORD Flags, CONST D3DGAMMARAMP* pRamp) { vr_submit_set_game_ramp(pRamp); _device->SetGammaRamp(iSwapChain, Flags, pRamp); }
        STDMETHOD_(void, GetGammaRamp)(THIS_ UINT iSwapChain, D3DGAMMARAMP* pRamp) { _device->GetGammaRamp(iSwapChain, pRamp); }
        STDMETHOD(CreateTexture)(THIS_ UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) { if (Usage & D3DUSAGE_RENDERTARGET) stereo_widen(&Width, Height); return _device->CreateTexture(Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle); }
        STDMETHOD(CreateVolumeTexture)(THIS_ UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture9** ppVolumeTexture, HANDLE* pSharedHandle) { return _device->CreateVolumeTexture(Width, Height, Depth, Levels, Usage, Format, Pool, ppVolumeTexture, pSharedHandle); }
        STDMETHOD(CreateCubeTexture)(THIS_ UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) { return _device->CreateCubeTexture(EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, pSharedHandle); }
        STDMETHOD(CreateVertexBuffer)(THIS_ UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle) { return _device->CreateVertexBuffer(Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle); }
        STDMETHOD(CreateIndexBuffer)(THIS_ UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer, HANDLE* pSharedHandle) { return _device->CreateIndexBuffer(Length, Usage, Format, Pool, ppIndexBuffer, pSharedHandle); }
        STDMETHOD(CreateRenderTarget)(THIS_ UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) { stereo_widen(&Width, Height); msaa_clamp(&MultiSample, &MultisampleQuality); return _device->CreateRenderTarget(Width, Height, Format, MultiSample, MultisampleQuality, Lockable, ppSurface, pSharedHandle); }
        STDMETHOD(CreateDepthStencilSurface)(THIS_ UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) { stereo_widen(&Width, Height); msaa_clamp(&MultiSample, &MultisampleQuality); return _device->CreateDepthStencilSurface(Width, Height, Format, MultiSample, MultisampleQuality, Discard, ppSurface, pSharedHandle); }
        STDMETHOD(UpdateSurface)(THIS_ IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestinationSurface, CONST POINT* pDestPoint) { return _device->UpdateSurface(pSourceSurface, pSourceRect, pDestinationSurface, pDestPoint); }
        STDMETHOD(UpdateTexture)(THIS_ IDirect3DBaseTexture9* pSourceTexture, IDirect3DBaseTexture9* pDestinationTexture) { return _device->UpdateTexture(pSourceTexture, pDestinationTexture); }
        STDMETHOD(GetRenderTargetData)(THIS_ IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface) { return _device->GetRenderTargetData(pRenderTarget, pDestSurface); }
        STDMETHOD(GetFrontBufferData)(THIS_ UINT iSwapChain, IDirect3DSurface9* pDestSurface) { return _device->GetFrontBufferData(iSwapChain, pDestSurface); }
        STDMETHOD(StretchRect)(THIS_ IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter) { stereo_restore_game_state(_device); gpu_profile_event_begin("StretchRect", pSourceSurface, pDestSurface); const HRESULT hr = _device->StretchRect(pSourceSurface, pSourceRect, pDestSurface, pDestRect, Filter); if (SUCCEEDED(hr)) reflection_stereo_note_copy(_device, pDestSurface, pSourceRect, pDestRect); gpu_profile_event_end(); return hr; }
        STDMETHOD(ColorFill)(THIS_ IDirect3DSurface9* pSurface, CONST RECT* pRect, D3DCOLOR color) { stereo_restore_game_state(_device); return _device->ColorFill(pSurface, pRect, color); }
        STDMETHOD(CreateOffscreenPlainSurface)(THIS_ UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) { return _device->CreateOffscreenPlainSurface(Width, Height, Format, Pool, ppSurface, pSharedHandle); }
        STDMETHOD(SetRenderTarget)(THIS_ DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget);
        STDMETHOD(GetRenderTarget)(THIS_ DWORD RenderTargetIndex, IDirect3DSurface9** ppRenderTarget) { return _device->GetRenderTarget(RenderTargetIndex, ppRenderTarget); }
        STDMETHOD(SetDepthStencilSurface)(THIS_ IDirect3DSurface9* pNewZStencil) { stereo_restore_game_state(_device); reflection_stereo_note_depth(pNewZStencil); return _device->SetDepthStencilSurface(pNewZStencil); }
        STDMETHOD(GetDepthStencilSurface)(THIS_ IDirect3DSurface9** ppZStencilSurface) { return _device->GetDepthStencilSurface(ppZStencilSurface); }
        STDMETHOD(BeginScene)(THIS) { stereo_restore_game_state(_device); return _device->BeginScene(); }
        STDMETHOD(EndScene)(THIS) { stereo_restore_game_state(_device); return _device->EndScene(); }
        STDMETHOD(Clear)(THIS_ DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil) { stereo_restore_game_state(_device); IDirect3DSurface9* target = nullptr; if (_device->GetRenderTarget(0, &target) == D3D_OK && target) target->Release(); gpu_profile_event_begin(Flags & D3DCLEAR_TARGET ? "Clear colour+" : "Clear depth", nullptr, target); const HRESULT hr = _device->Clear(Count, pRects, Flags, Color, Z, Stencil); if (SUCCEEDED(hr)) reflection_stereo_after_clear(_device, Count, pRects, Flags, Color, Z, Stencil); gpu_profile_event_end(); return hr; }
        STDMETHOD(SetTransform)(THIS_ D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX* pMatrix);
        STDMETHOD(GetTransform)(THIS_ D3DTRANSFORMSTATETYPE State, D3DMATRIX* pMatrix) { return _device->GetTransform(State, pMatrix); }
        STDMETHOD(MultiplyTransform)(THIS_ D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX* pMatrix) { return _device->MultiplyTransform(State, pMatrix); }
        STDMETHOD(SetViewport)(THIS_ CONST D3DVIEWPORT9* pViewport);
        STDMETHOD(GetViewport)(THIS_ D3DVIEWPORT9* pViewport) { stereo_restore_game_state(_device); return _device->GetViewport(pViewport); }
        STDMETHOD(SetMaterial)(THIS_ CONST D3DMATERIAL9* pMaterial) { return _device->SetMaterial(pMaterial); }
        STDMETHOD(GetMaterial)(THIS_ D3DMATERIAL9* pMaterial) { return _device->GetMaterial(pMaterial); }
        STDMETHOD(SetLight)(THIS_ DWORD Index, CONST D3DLIGHT9* light) { return _device->SetLight(Index, light); }
        STDMETHOD(GetLight)(THIS_ DWORD Index, D3DLIGHT9* light) { return _device->GetLight(Index, light); }
        STDMETHOD(LightEnable)(THIS_ DWORD Index, BOOL Enable) { return _device->LightEnable(Index, Enable); }
        STDMETHOD(GetLightEnable)(THIS_ DWORD Index, BOOL* pEnable) { return _device->GetLightEnable(Index, pEnable); }
        STDMETHOD(SetClipPlane)(THIS_ DWORD Index, CONST float* pPlane) { return _device->SetClipPlane(Index, pPlane); }
        STDMETHOD(GetClipPlane)(THIS_ DWORD Index, float* pPlane) { return _device->GetClipPlane(Index, pPlane); }
        STDMETHOD(SetRenderState)(THIS_ D3DRENDERSTATETYPE State, DWORD Value)
        {
            // Theatre diagnostics: whether the game itself uses the stencil
            // (the dark room's hand mark shares it).
            if (State == D3DRS_STENCILENABLE && Value)
            {
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("render: the game enables the stencil test itself "
                        "(caller %p)", _ReturnAddress());
                }
            }
            return _device->SetRenderState(State, Value);
        }
        STDMETHOD(GetRenderState)(THIS_ D3DRENDERSTATETYPE State, DWORD* pValue) { return _device->GetRenderState(State, pValue); }
        STDMETHOD(CreateStateBlock)(THIS_ D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9** ppSB) { stereo_restore_game_state(_device); return _device->CreateStateBlock(Type, ppSB); }
        STDMETHOD(BeginStateBlock)(THIS) { stereo_restore_game_state(_device); return _device->BeginStateBlock(); }
        STDMETHOD(EndStateBlock)(THIS_ IDirect3DStateBlock9** ppSB) { stereo_restore_game_state(_device); return _device->EndStateBlock(ppSB); }
        STDMETHOD(SetClipStatus)(THIS_ CONST D3DCLIPSTATUS9* pClipStatus) { return _device->SetClipStatus(pClipStatus); }
        STDMETHOD(GetClipStatus)(THIS_ D3DCLIPSTATUS9* pClipStatus) { return _device->GetClipStatus(pClipStatus); }
        STDMETHOD(GetTexture)(THIS_ DWORD Stage, IDirect3DBaseTexture9** ppTexture) { return _device->GetTexture(Stage, ppTexture); }
        STDMETHOD(GetTextureStageState)(THIS_ DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD* pValue) { return _device->GetTextureStageState(Stage, Type, pValue); }
        STDMETHOD(SetTextureStageState)(THIS_ DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value) { return _device->SetTextureStageState(Stage, Type, Value); }
        STDMETHOD(GetSamplerState)(THIS_ DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD* pValue) { return _device->GetSamplerState(Sampler, Type, pValue); }
        STDMETHOD(SetSamplerState)(THIS_ DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) { return _device->SetSamplerState(Sampler, Type, Value); }
        STDMETHOD(ValidateDevice)(THIS_ DWORD* pNumPasses) { return _device->ValidateDevice(pNumPasses); }
        STDMETHOD(SetPaletteEntries)(THIS_ UINT PaletteNumber, CONST PALETTEENTRY* pEntries) { return _device->SetPaletteEntries(PaletteNumber, pEntries); }
        STDMETHOD(GetPaletteEntries)(THIS_ UINT PaletteNumber, PALETTEENTRY* pEntries) { return _device->GetPaletteEntries(PaletteNumber, pEntries); }
        STDMETHOD(SetCurrentTexturePalette)(THIS_ UINT PaletteNumber) { return _device->SetCurrentTexturePalette(PaletteNumber); }
        STDMETHOD(GetCurrentTexturePalette)(THIS_ UINT* PaletteNumber) { return _device->GetCurrentTexturePalette(PaletteNumber); }
        STDMETHOD(SetScissorRect)(THIS_ CONST RECT* pRect) { if (pRect) imgui_state().scissor = *pRect; return _device->SetScissorRect(pRect); }
        STDMETHOD(GetScissorRect)(THIS_ RECT* pRect) { return _device->GetScissorRect(pRect); }
        STDMETHOD(SetSoftwareVertexProcessing)(THIS_ BOOL bSoftware) { return _device->SetSoftwareVertexProcessing(bSoftware); }
        STDMETHOD_(BOOL, GetSoftwareVertexProcessing)(THIS) { return _device->GetSoftwareVertexProcessing(); }
        STDMETHOD(SetNPatchMode)(THIS_ float nSegments) { return _device->SetNPatchMode(nSegments); }
        STDMETHOD_(float, GetNPatchMode)(THIS) { return _device->GetNPatchMode(); }
        // Every draw goes through here.
        //
        // Same-frame stereo issues it twice, once per eye, into the two
        // halves of a double-wide target. Otherwise it goes out once, with a
        // chance to correct the matrix -- the state that identifies a pass
        // is not always set when the constants were uploaded.
        // Draws with no stereo-in-DXVK form (the UP draws) fall back to two
        // passes.
        template <class Issue>
        HRESULT dispatch_draw(Issue issue)
        {
            return dispatch_draw(issue, [](const D3DVIEWPORT9*,
                                           const float (*)[16]) {
                return S_FALSE; });
        }

        template <class Issue, class StereoIssue>
        HRESULT dispatch_draw(Issue issue, StereoIssue stereo_issue)
        {
            perf_cpu_draw();
            PerfCpuScope perf_scope(PerfDrawCalls);
            // The menu stack is read once for the whole draw, both eyes.
            const UiStateScope ui_state;
            // Camera-synced reflections: the game camera's axes without
            // the head's turn, for this draw only (env_reflect.h).
            struct EnvReflectScope
            {
                IDirect3DDevice9* device;
                bool applied;
                ~EnvReflectScope()
                {
                    if (applied)
                        env_reflect_after_draw(device);
                }
            } env_reflect_scope{ _device, env_reflect_before_draw(_device) };
            camera_first_person_note_gpu_draw();
            // The theatre and diorama surrounds are drawn from here on the
            // real device, against the game's viewport and constants; the
            // scene capture reads them back.
            if (vr_dark_room_active() || hud_capture_scene_active() ||
                (ui_drawing_interface() && vr_menu_platform_active()) ||
                vr_submit_wants_menu_blur())
                stereo_restore_game_state(_device);
            vr_submit_note_draw();
            {
                unsigned primitives = 0;
                void* caller = hud_capture_current_call(&primitives);
                gpu_profile_draw(caller, primitives);
            }
            // Third-person immersive: the retail gear cross is not drawn.
            if (hud_capture_note_draw(_device))
                return D3D_OK;

            // World-locked menus are projected as a plane in front of the
            // player, but the game's HUD drawables retain their normal world
            // depth state.  They then fight the already-rendered scene depth,
            // making text and panels disappear in HMD-dependent slices.
            // Treat only this proven menu layer as an overlay.  Gameplay HUD,
            // contextual prompts and all world geometry keep their own depth.
            DWORD saved_z_enable = D3DZB_FALSE;
            DWORD saved_z_write = FALSE;
            DWORD saved_clip_planes = 0;
            bool restore_z_enable = false;
            bool restore_z_write = false;
            bool restore_clip_planes = false;
            const bool menu_overlay = ui_interface_world_locked();
            const int hand_state_mark =
                camera_first_person_hand_render_state_mark();
            const auto sample_hand_projection = [&](Eye eye)
            {
                if (hand_state_mark == -1)
                    return;
                float regs[16]{};
                const float* actual = SUCCEEDED(
                    _device->GetVertexShaderConstantF(0, regs, 4))
                    ? regs : nullptr;
                vr_log_hand_draw_c0_sample(
                    camera_first_person_current_gpu_hand(),
                    hand_state_mark, eye, actual);
            };
            if (menu_overlay)
            {
                const bool have_z_enable = SUCCEEDED(_device->GetRenderState(
                    D3DRS_ZENABLE, &saved_z_enable));
                const bool have_z_write = SUCCEEDED(_device->GetRenderState(
                    D3DRS_ZWRITEENABLE, &saved_z_write));
                const bool have_clip_planes = SUCCEEDED(
                    _device->GetRenderState(D3DRS_CLIPPLANEENABLE,
                                            &saved_clip_planes));
                if (have_z_enable && saved_z_enable != D3DZB_FALSE)
                    restore_z_enable = SUCCEEDED(_device->SetRenderState(
                        D3DRS_ZENABLE, D3DZB_FALSE));
                if (have_z_write && saved_z_write != FALSE)
                    restore_z_write = SUCCEEDED(_device->SetRenderState(
                        D3DRS_ZWRITEENABLE, FALSE));
                if (have_clip_planes && saved_clip_planes != 0)
                    restore_clip_planes = SUCCEEDED(_device->SetRenderState(
                        D3DRS_CLIPPLANEENABLE, 0));
            }
            else if (vr_diorama_active() && ui_drawing_interface() &&
                     !ui_drawing_world_marker())
            {
                // Diorama / round table (from Anniversary): the dark round
                // the box or table is sealed at depth 0 (vr_submit
                // draw_diorama), so the gameplay HUD's depth test failed
                // wherever it lay over the dark. It is drawn over
                // everything instead, in its own order.
                if (SUCCEEDED(_device->GetRenderState(D3DRS_ZENABLE,
                                                      &saved_z_enable)) &&
                    saved_z_enable != D3DZB_FALSE)
                    restore_z_enable = SUCCEEDED(_device->SetRenderState(
                        D3DRS_ZENABLE, D3DZB_FALSE));
            }

            // Theatre (user 2026-10-10): the third-person controller hands
            // mark their pixels in stencil bit kTheatreHandStencil, and the
            // dark room (vr_submit) is drawn everywhere else -- a depth
            // test there also let near world geometry through the black.
            // Only with a stencil in the depth buffer.
            static const D3DRENDERSTATETYPE kStencilStates[9] = {
                D3DRS_STENCILENABLE, D3DRS_STENCILFUNC, D3DRS_STENCILREF,
                D3DRS_STENCILWRITEMASK, D3DRS_STENCILPASS,
                D3DRS_STENCILFAIL, D3DRS_STENCILZFAIL,
                D3DRS_TWOSIDEDSTENCILMODE, D3DRS_STENCILMASK };
            DWORD saved_stencil[9]{};
            bool restore_stencil = false;
            // Diorama: the controller hands are drawn in front of everything
            // (see below), by depth range, not by switching the depth test
            // off.
            bool hands_in_front = false;
            // 5: the main menu's Lara, in front of the platform (camera_head).
            const int gpu_hand = camera_first_person_current_gpu_hand();
            // 6: the outfit screen's preview Lara, in front of the menu.
            if (menu_overlay && ui_drawing_interface() &&
                vr_submit_menu_model_marked())
            {
                // She stands nearer than the menu's panel, which is drawn
                // after her without a depth test: it goes round her.
                for (int s = 0; s < 9; ++s)
                    _device->GetRenderState(kStencilStates[s],
                                            &saved_stencil[s]);
                _device->SetRenderState(D3DRS_STENCILENABLE, TRUE);
                _device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
                _device->SetRenderState(D3DRS_STENCILREF, kMenuModelStencil);
                _device->SetRenderState(D3DRS_STENCILMASK, 0xFF);
                _device->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
                _device->SetRenderState(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
                restore_stencil = true;
            }
            else if ((vr_dark_room_active() || gpu_hand == 6 ||
                 (gpu_hand == 5 && vr_menu_platform_active())) &&
                !camera_first_person_active())
            {
                IDirect3DSurface9* depth = nullptr;
                D3DSURFACE_DESC depth_desc{};
                // 4: Lara carried in the diorama (camera_head).
                const bool stencil = (gpu_hand == 2 || gpu_hand == 3 ||
                                      gpu_hand == 4 || gpu_hand == 5 ||
                                      gpu_hand == 6) &&
                    SUCCEEDED(_device->GetDepthStencilSurface(&depth)) &&
                    depth && SUCCEEDED(depth->GetDesc(&depth_desc)) &&
                    (depth_desc.Format == D3DFMT_D24S8 ||
                     depth_desc.Format == D3DFMT_D24FS8 ||
                     depth_desc.Format == D3DFMT_D24X4S4 ||
                     depth_desc.Format == D3DFMT_D15S1);
                if (depth)
                    depth->Release();
                if (stencil)
                {
                    if (gpu_hand == 6)
                        vr_submit_note_menu_model(_device);
                    for (int s = 0; s < 9; ++s)
                        _device->GetRenderState(kStencilStates[s],
                                                &saved_stencil[s]);
                    _device->SetRenderState(D3DRS_STENCILENABLE, TRUE);
                    _device->SetRenderState(D3DRS_STENCILFUNC,
                                            D3DCMP_ALWAYS);
                    _device->SetRenderState(D3DRS_STENCILREF,
                                            gpu_hand == 6
                                                ? kMenuModelStencil
                                                : kTheatreHandStencil);
                    _device->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
                    _device->SetRenderState(D3DRS_STENCILPASS,
                                            D3DSTENCILOP_REPLACE);
                    _device->SetRenderState(D3DRS_STENCILFAIL,
                                            D3DSTENCILOP_KEEP);
                    _device->SetRenderState(D3DRS_STENCILZFAIL,
                                            D3DSTENCILOP_KEEP);
                    _device->SetRenderState(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
                    restore_stencil = true;
                    // Diorama (user 2026-10-12: hands vanished in the dark
                    // before reaching the handle): the board world outside
                    // the box still holds depth under the dark room, and a
                    // hand behind it was neither drawn nor marked. There the
                    // hands are drawn over everything. That was done with the
                    // depth test off, which also let a hand's far side and
                    // its fingers show through its near side (user
                    // 2026-10-14). They are squeezed into the front sliver of
                    // the depth range instead: nearer than anything else,
                    // and still sorted against themselves and each other.
                    // The main menu's Lara too: a plant of the jungle scene
                    // in front of her new place hid part of her leg (user
                    // 2026-12-24). The platform covers such things.
                    hands_in_front = vr_diorama_active() || gpu_hand == 6 ||
                        (gpu_hand == 5 && !config().menu_platform_scenery);
                }
            }

            const auto restore_scoped_state = [&]()
            {
                stereo_cut_end(_device);
                if (restore_stencil)
                    for (int s = 0; s < 9; ++s)
                        _device->SetRenderState(kStencilStates[s],
                                                saved_stencil[s]);
                if (restore_clip_planes)
                    _device->SetRenderState(D3DRS_CLIPPLANEENABLE,
                                            saved_clip_planes);
                if (restore_z_write)
                    _device->SetRenderState(D3DRS_ZWRITEENABLE, saved_z_write);
                if (restore_z_enable)
                    _device->SetRenderState(D3DRS_ZENABLE, saved_z_enable);
            };

            // The water reflection: the left eye into the game's target, the
            // right eye into its twin, each with that eye's (mirrored) camera.
            if (reflection_stereo_draw_here(_device) && vr_have_game_c0())
            {
                stereo_restore_game_state(_device);
                const int mode = reflection_stereo_reflection_mode();
                if (mode == 2)
                {
                    restore_scoped_state();
                    return D3D_OK;
                }
                if (mode == 1)
                {
                    const HRESULT hr = issue();
                    restore_scoped_state();
                    return hr;
                }
                D3DVIEWPORT9 viewport{};
                _device->GetViewport(&viewport);
                HRESULT hr = D3D_OK;
                for (int p = 0; p < 2; ++p)
                {
                    if (p == 1)
                    {
                        reflection_stereo_bind_twin(_device, true);
                        _device->SetViewport(&viewport);
                    }
                    float regs[16];
                    if (vr_substitute_c0_for_eye(vr_game_c0(), regs,
                                                 p == 0 ? EyeLeft : EyeRight))
                        _device->SetVertexShaderConstantF(0, regs, 4);
                    else
                        reflection_stereo_note_unsubstituted();
                    hr = issue();
                }
                reflection_stereo_bind_twin(_device, false);
                _device->SetViewport(&viewport);
                _device->SetVertexShaderConstantF(0, vr_draw_c0_restore(), 4);
                restore_scoped_state();
                return hr;
            }

            const int passes = stereo_passes();
            reflection_stereo_note_draw(_device, passes > 1);
            if (passes > 1)
            {
                // The game's own c0 (vr_game_c0), not the upload, which the
                // proxy already replaced with the headset's projection.
                int layer_kind = -1;
                const bool screen_layer = reflection_stereo_screen_layer(
                    _device, vr_game_c0(), &layer_kind);
                // Its waves worked out per eye on the water surface.
                WaterLayer waves;
                const bool own_waves = screen_layer &&
                    water_waves_begin_layer(layer_kind, &waves);
                // Plain scene draws: once, both eyes recorded by DXVK
                // (config stereo_dxvk). Anything with per-eye special cases
                // keeps the two passes below.
                if (config().stereo_dxvk && vr_submit_stereo_draw_ready() &&
                    !screen_layer && !own_waves && !hands_in_front &&
                    hand_state_mark == -1 &&
                    !reflection_stereo_draw_samples_per_eye(_device))
                {
                    D3DVIEWPORT9 eye_viewport[2];
                    float eye_c0[2][16];
                    stereo_fill_eyes(_device, eye_viewport, eye_c0);
                    const HRESULT stereo_hr =
                        stereo_issue(eye_viewport, eye_c0);
                    if (stereo_hr != S_FALSE)
                    {
                        restore_scoped_state();
                        return stereo_hr;
                    }
                }
                HRESULT hr = D3D_OK;
                for (int p = 0; p < passes; ++p)
                {
                    stereo_begin_pass(_device, p);
                    if (screen_layer)
                        _device->SetVertexShaderConstantF(
                            0, vr_game_c0(), 4);
                    if (hands_in_front)
                    {
                        // The game's viewport comes back with
                        // stereo_restore_game_state.
                        D3DVIEWPORT9 front{};
                        if (SUCCEEDED(_device->GetViewport(&front)))
                        {
                            front.MinZ = 0.0f;
                            front.MaxZ = 0.02f;
                            _device->SetViewport(&front);
                            stereo_note_viewport_modified();
                        }
                    }
                    // The right eye's water samples its own reflection.
                    reflection_stereo_eye_textures(_device, p);
                    sample_hand_projection(p == 0 ? EyeLeft : EyeRight);
                    if (!own_waves ||
                        !water_waves_draw(_device, waves,
                                          p == 0 ? EyeLeft : EyeRight,
                                          vr_game_c0()))
                        hr = issue();
                }
                reflection_stereo_restore_textures(_device);
                restore_scoped_state();
                return hr;
            }

            // A single draw, with the game's own viewport and constants.
            stereo_restore_game_state(_device);
            float fix[16];
            const bool patched = vr_draw_c0_override(fix);
            if (patched)
                _device->SetVertexShaderConstantF(0, fix, 4);
            sample_hand_projection(vr_current_eye());
            const HRESULT hr = issue();
            if (patched)
                _device->SetVertexShaderConstantF(0, vr_draw_c0_restore(), 4);
            restore_scoped_state();
            return hr;
        }
        STDMETHOD(DrawPrimitive)(THIS_ D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount)
        {
            hud_capture_set_call(_ReturnAddress(), PrimitiveCount);
            return dispatch_draw(
                [&] { return _device->DrawPrimitive(PrimitiveType, StartVertex, PrimitiveCount); },
                [&](const D3DVIEWPORT9* viewport, const float (*c0)[16]) {
                    return vr_submit_draw_stereo(false, PrimitiveType, 0, 0, 0,
                        StartVertex, PrimitiveCount, viewport, c0); });
        }
        STDMETHOD(DrawIndexedPrimitive)(THIS_ D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount)
        {
            // Another mod's ImGui menu: into its own overlay (imgui_overlay.h).
            if (imgui_overlay_matches(imgui_state()))
            {
                stereo_restore_game_state(_device);
                return imgui_overlay_draw(_device, imgui_state(), [&] {
                    return _device->DrawIndexedPrimitive(PrimitiveType,
                        BaseVertexIndex, MinVertexIndex, NumVertices,
                        startIndex, primCount); });
            }
            hud_capture_set_call(_ReturnAddress(), primCount);
            return dispatch_draw(
                [&] { return _device->DrawIndexedPrimitive(
                    PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices,
                    startIndex, primCount); },
                [&](const D3DVIEWPORT9* viewport, const float (*c0)[16]) {
                    return vr_submit_draw_stereo(true, PrimitiveType,
                        BaseVertexIndex, MinVertexIndex, NumVertices,
                        startIndex, primCount, viewport, c0); });
        }
        STDMETHOD(DrawPrimitiveUP)(THIS_ D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) { hud_capture_set_call(_ReturnAddress(), PrimitiveCount); const HRESULT hr = dispatch_draw([&] { return _device->DrawPrimitiveUP(PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride); }); return hr; }
        STDMETHOD(DrawIndexedPrimitiveUP)(THIS_ D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, CONST void* pIndexData, D3DFORMAT IndexDataFormat, CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) { hud_capture_set_call(_ReturnAddress(), PrimitiveCount); const HRESULT hr = dispatch_draw([&] { return _device->DrawIndexedPrimitiveUP(PrimitiveType, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData, IndexDataFormat, pVertexStreamZeroData, VertexStreamZeroStride); }); return hr; }
        STDMETHOD(ProcessVertices)(THIS_ UINT SrcStartIndex, UINT DestIndex, UINT VertexCount, IDirect3DVertexBuffer9* pDestBuffer, IDirect3DVertexDeclaration9* pVertexDecl, DWORD Flags) { return _device->ProcessVertices(SrcStartIndex, DestIndex, VertexCount, pDestBuffer, pVertexDecl, Flags); }
        STDMETHOD(CreateVertexDeclaration)(THIS_ CONST D3DVERTEXELEMENT9* pVertexElements, IDirect3DVertexDeclaration9** ppDecl) { return _device->CreateVertexDeclaration(pVertexElements, ppDecl); }
        STDMETHOD(SetVertexDeclaration)(THIS_ IDirect3DVertexDeclaration9* pDecl) { imgui_state().fvf = 0; return _device->SetVertexDeclaration(pDecl); }
        STDMETHOD(GetVertexDeclaration)(THIS_ IDirect3DVertexDeclaration9** ppDecl) { return _device->GetVertexDeclaration(ppDecl); }
        STDMETHOD(SetFVF)(THIS_ DWORD FVF) { imgui_state().fvf = FVF; return _device->SetFVF(FVF); }
        STDMETHOD(GetFVF)(THIS_ DWORD* pFVF) { return _device->GetFVF(pFVF); }
        STDMETHOD(CreateVertexShader)(THIS_ CONST DWORD* pFunction, IDirect3DVertexShader9** ppShader) { const HRESULT hr = _device->CreateVertexShader(pFunction, ppShader); if (SUCCEEDED(hr) && ppShader) env_reflect_shader_created(*ppShader, pFunction); return hr; }
        STDMETHOD(SetVertexShader)(THIS_ IDirect3DVertexShader9* pShader) { imgui_state().vertex_shader = pShader != nullptr; env_reflect_shader_set(pShader); return _device->SetVertexShader(pShader); }
        STDMETHOD(GetVertexShader)(THIS_ IDirect3DVertexShader9** ppShader) { return _device->GetVertexShader(ppShader); }
        STDMETHOD(GetVertexShaderConstantF)(THIS_ UINT StartRegister, float* pConstantData, UINT Vector4fCount) { stereo_restore_game_state(_device); return _device->GetVertexShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
        STDMETHOD(SetVertexShaderConstantI)(THIS_ UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount) { return _device->SetVertexShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
        STDMETHOD(GetVertexShaderConstantI)(THIS_ UINT StartRegister, int* pConstantData, UINT Vector4iCount) { return _device->GetVertexShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
        STDMETHOD(SetVertexShaderConstantB)(THIS_ UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount) { return _device->SetVertexShaderConstantB(StartRegister, pConstantData, BoolCount); }
        STDMETHOD(GetVertexShaderConstantB)(THIS_ UINT StartRegister, BOOL* pConstantData, UINT BoolCount) { return _device->GetVertexShaderConstantB(StartRegister, pConstantData, BoolCount); }
        STDMETHOD(SetStreamSource)(THIS_ UINT StreamNumber, IDirect3DVertexBuffer9* pStreamData, UINT OffsetInBytes, UINT Stride) { return _device->SetStreamSource(StreamNumber, pStreamData, OffsetInBytes, Stride); }
        STDMETHOD(GetStreamSource)(THIS_ UINT StreamNumber, IDirect3DVertexBuffer9** ppStreamData, UINT* pOffsetInBytes, UINT* pStride) { return _device->GetStreamSource(StreamNumber, ppStreamData, pOffsetInBytes, pStride); }
        STDMETHOD(SetStreamSourceFreq)(THIS_ UINT StreamNumber, UINT Setting) { return _device->SetStreamSourceFreq(StreamNumber, Setting); }
        STDMETHOD(GetStreamSourceFreq)(THIS_ UINT StreamNumber, UINT* pSetting) { return _device->GetStreamSourceFreq(StreamNumber, pSetting); }
        STDMETHOD(SetIndices)(THIS_ IDirect3DIndexBuffer9* pIndexData) { return _device->SetIndices(pIndexData); }
        STDMETHOD(GetIndices)(THIS_ IDirect3DIndexBuffer9** ppIndexData) { return _device->GetIndices(ppIndexData); }
        STDMETHOD(CreatePixelShader)(THIS_ CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader) { return _device->CreatePixelShader(pFunction, ppShader); }
        STDMETHOD(SetPixelShader)(THIS_ IDirect3DPixelShader9* pShader) { return _device->SetPixelShader(pShader); }
        STDMETHOD(GetPixelShader)(THIS_ IDirect3DPixelShader9** ppShader) { return _device->GetPixelShader(ppShader); }
        STDMETHOD(SetPixelShaderConstantF)(THIS_ UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount) { return _device->SetPixelShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
        STDMETHOD(GetPixelShaderConstantF)(THIS_ UINT StartRegister, float* pConstantData, UINT Vector4fCount) { return _device->GetPixelShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
        STDMETHOD(SetPixelShaderConstantI)(THIS_ UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount) { return _device->SetPixelShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
        STDMETHOD(GetPixelShaderConstantI)(THIS_ UINT StartRegister, int* pConstantData, UINT Vector4iCount) { return _device->GetPixelShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
        STDMETHOD(SetPixelShaderConstantB)(THIS_ UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount) { return _device->SetPixelShaderConstantB(StartRegister, pConstantData, BoolCount); }
        STDMETHOD(GetPixelShaderConstantB)(THIS_ UINT StartRegister, BOOL* pConstantData, UINT BoolCount) { return _device->GetPixelShaderConstantB(StartRegister, pConstantData, BoolCount); }
        STDMETHOD(DrawRectPatch)(THIS_ UINT Handle, CONST float* pNumSegs, CONST D3DRECTPATCH_INFO* pRectPatchInfo) { stereo_restore_game_state(_device); return _device->DrawRectPatch(Handle, pNumSegs, pRectPatchInfo); }
        STDMETHOD(DrawTriPatch)(THIS_ UINT Handle, CONST float* pNumSegs, CONST D3DTRIPATCH_INFO* pTriPatchInfo) { stereo_restore_game_state(_device); return _device->DrawTriPatch(Handle, pNumSegs, pTriPatchInfo); }
        STDMETHOD(DeletePatch)(THIS_ UINT Handle) { return _device->DeletePatch(Handle); }
        STDMETHOD(CreateQuery)(THIS_ D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery) { return _device->CreateQuery(Type, ppQuery); }
    };
}


