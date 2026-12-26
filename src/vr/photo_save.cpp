#include "photo.h"

#include "../common/log.h"

#include <windows.h>
#include <wincodec.h>
#include <cstdlib>
#include <cwchar>

namespace trlvr
{
    bool photo_write_png(const wchar_t* path, unsigned char* pixels,
                         unsigned w, unsigned h, unsigned out_w,
                         unsigned out_h)
    {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IWICImagingFactory* factory = nullptr;
        IWICBitmap* bitmap = nullptr;
        IWICBitmapScaler* scaler = nullptr;
        IWICFormatConverter* converter = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapEncoder* encoder = nullptr;
        IWICBitmapFrameEncode* frame = nullptr;
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr))
            hr = factory->CreateBitmapFromMemory(w, h,
                GUID_WICPixelFormat32bppBGR, w * 4, w * 4 * h, pixels,
                &bitmap);
        if (SUCCEEDED(hr))
            hr = factory->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr))
            hr = scaler->Initialize(bitmap, out_w, out_h,
                                    WICBitmapInterpolationModeFant);
        if (SUCCEEDED(hr))
            hr = factory->CreateFormatConverter(&converter);
        if (SUCCEEDED(hr))
            hr = converter->Initialize(scaler, format,
                WICBitmapDitherTypeNone, nullptr, 0.0,
                WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(hr))
            hr = factory->CreateStream(&stream);
        if (SUCCEEDED(hr))
            hr = stream->InitializeFromFilename(path, GENERIC_WRITE);
        if (SUCCEEDED(hr))
            hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr,
                                        &encoder);
        if (SUCCEEDED(hr))
            hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
        if (SUCCEEDED(hr))
            hr = encoder->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(hr))
            hr = frame->Initialize(nullptr);
        if (SUCCEEDED(hr))
            hr = frame->SetSize(out_w, out_h);
        if (SUCCEEDED(hr))
            hr = frame->SetPixelFormat(&format);
        if (SUCCEEDED(hr))
            hr = frame->WriteSource(converter, nullptr);
        if (SUCCEEDED(hr))
            hr = frame->Commit();
        if (SUCCEEDED(hr))
            hr = encoder->Commit();
        IUnknown* const all[] = { frame, encoder, stream, converter, scaler,
                                  bitmap, factory };
        for (IUnknown* one : all)
            if (one)
                one->Release();
        if (SUCCEEDED(init))
            CoUninitialize();
        if (FAILED(hr))
            log("photo: could not write the PNG (0x%08lX)", hr);
        return SUCCEEDED(hr);
    }

    namespace
    {
        struct Job
        {
            unsigned char* pixels;
            unsigned w, h;
        };
        wchar_t g_name[64]{};
        volatile LONG g_state = 0;      // 0 idle, 1 working, 2 ended

        DWORD WINAPI save_thread(void* param)
        {
            Job* job = static_cast<Job*>(param);
            wchar_t path[MAX_PATH + 80]{};
            _snwprintf_s(path, _TRUNCATE, L"%ls\\photos", exe_dir());
            CreateDirectoryW(path, nullptr);
            SYSTEMTIME t{};
            GetLocalTime(&t);
            wchar_t name[64]{};
            _snwprintf_s(name, _TRUNCATE,
                L"TRL VR %04u-%02u-%02u %02u.%02u.%02u.png", t.wYear,
                t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            _snwprintf_s(path, _TRUNCATE, L"%ls\\photos\\%ls", exe_dir(),
                         name);
            unsigned out_w = 0, out_h = 0;
            photo_size(job->w, &out_w, &out_h);
            const bool ok = photo_write_png(path, job->pixels, job->w,
                                            job->h, out_w, out_h);
            if (ok)
                log("photo: saved photos\\%S (%ux%u)", name, out_w, out_h);
            free(job->pixels);
            delete job;
            wcscpy_s(g_name, ok ? name : L"");
            InterlockedExchange(&g_state, 2);
            return 0;
        }
    }

    bool photo_save_async(unsigned char* pixels, unsigned w, unsigned h)
    {
        if (InterlockedCompareExchange(&g_state, 1, 0) != 0)
        {
            free(pixels);
            return false;
        }
        Job* job = new Job{ pixels, w, h };
        const HANDLE thread = CreateThread(nullptr, 0, save_thread, job, 0,
                                           nullptr);
        if (!thread)
        {
            free(pixels);
            delete job;
            InterlockedExchange(&g_state, 0);
            return false;
        }
        CloseHandle(thread);
        return true;
    }

    bool photo_save_result(wchar_t* name, unsigned capacity)
    {
        if (g_state != 2)
            return false;
        wcsncpy_s(name, capacity, g_name, _TRUNCATE);
        InterlockedExchange(&g_state, 0);
        return true;
    }
}
