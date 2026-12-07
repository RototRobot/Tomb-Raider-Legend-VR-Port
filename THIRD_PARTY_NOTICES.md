# Third-party notices

## DXVK (`dxvk-trlvr/`)

A fork of [DXVK](https://github.com/doitsujin/dxvk) 3.1 with a D3D9 VR
interop extension (`src/d3d9/d3d9_vr.*`) and a profile for `trl_vr.exe`.
zlib/libpng licence; see `dxvk-trlvr/LICENSE`. Its bundled headers and
subprojects (Vulkan-Headers, SPIRV-Headers, mingw-directx-headers,
dxbc-spirv, libdisplay-info) keep their own licences in their folders.

## OpenVR (`third_party/openvr/`)

`openvr.h` (SDK 2.12.14, so that older SteamVR versions work too) and the
32-bit `openvr_api.dll` from Valve's
[OpenVR SDK](https://github.com/ValveSoftware/openvr).
BSD 3-Clause licence; see `third_party/openvr/LICENSE`. Used when OpenXR is
not available.

## OpenXR SDK (`third_party/openxr/`)

The OpenXR headers and the 32-bit OpenXR loader (`openxr_loader.dll`, built
unmodified) from the Khronos
[OpenXR-SDK-Source](https://github.com/KhronosGroup/OpenXR-SDK-Source),
release 1.1.63. Apache 2.0 licence (the loader bundles jsoncpp, MIT / public
domain); see `third_party/openxr/LICENSE` and `third_party/openxr/COPYING.adoc`.
`third_party/openxr/README.md` says how it was built.

## Dear ImGui (`third_party/imgui/`)

[Dear ImGui](https://github.com/ocornut/imgui) 1.91.8 by Omar Cornut, with
its Direct3D 9 and Win32 backends, unmodified. Draws the in-game settings
panel. MIT licence; see `third_party/imgui/LICENSE.txt`.

## AMD FidelityFX CAS (`src/vr/sharpen.cpp`)

The sharpening pass follows AMD's FidelityFX Contrast Adaptive Sharpening
(sharpen only), rewritten as a Direct3D 9 pixel shader.

MIT License

Copyright (c) 2019 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

## TRAWindowed

The D3D9 proxy wrapper in `src/proxy/` started from
[TRAWindowed](https://github.com/chreden/trawindowed) by chreden.

MIT License

Copyright (c) 2018 chreden

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
