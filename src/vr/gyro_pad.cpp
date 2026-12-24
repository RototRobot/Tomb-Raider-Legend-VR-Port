#include "gyro_pad.h"

#include "../common/log.h"

#include <windows.h>
#include <hidsdi.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <xinput.h>
#include <intrin.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace trlvr
{
    namespace
    {
        struct Lock
        {
            static SRWLOCK& get()
            {
                static SRWLOCK lock = SRWLOCK_INIT;
                return lock;
            }
            Lock() { AcquireSRWLockExclusive(&get()); }
            ~Lock() { ReleaseSRWLockExclusive(&get()); }
        };

        // Under the lock.
        PadReport g_report{};
        bool g_connected = false;
        GyroFusion g_fusion{};
        float g_yaw = 0.0f, g_pitch = 0.0f;
        bool g_held_from_game = false;
        unsigned char g_motor_big = 0, g_motor_small = 0;

        // The reader thread's (the first open is before it starts).
        HANDLE g_device = INVALID_HANDLE_VALUE;
        bool g_dualsense = false, g_bluetooth = false;
        unsigned g_output_size = 0;
        PadCalibration g_calibration{};
        bool g_started = false;

        // Steam Input shows the game a made-up Xbox pad and hides the real
        // one: its overlay hooks SetupDiGetClassDevs, HidD_GetAttributes,
        // HidD_GetPreparsedData and HidP_GetCaps (seen 2026-12-24). So the
        // list comes from the configuration manager and the pad is known by
        // its path; none of those four may be used here.
        bool open_path(const wchar_t* path, unsigned product, bool bluetooth)
        {
            const HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    log("gyro: a PlayStation pad would not open (error %lu)",
                        GetLastError());
                }
                return false;
            }
            const bool ds5 = product == 0x0CE6 || product == 0x0DF2;
            g_device = h;
            g_dualsense = ds5;
            g_bluetooth = bluetooth;
            // The DualShock 4's own report sizes.
            g_output_size = ds5 ? 0 : bluetooth ? 547 : 32;
            // Reading the calibration also makes a Bluetooth pad send its
            // full reports, with the motion.
            unsigned char feature[64]{};
            feature[0] = ds5 || g_bluetooth ? 0x05 : 0x02;
            const unsigned size = sizeof(feature);
            const bool read = HidD_GetFeature(h, feature, size) != FALSE;
            g_calibration = PadCalibration{};
            const bool calibrated = read && pad_calibration_parse(feature,
                size, ds5, g_bluetooth, &g_calibration);
            log("gyro: %s over %s, %s (%.4f %.4f %.4f degrees/s per count)",
                ds5 ? "DualSense" : "DualShock 4",
                g_bluetooth ? "Bluetooth" : "USB",
                calibrated ? "factory calibration read"
                           : read ? "calibration not usable, nominal values"
                                  : "calibration not read, nominal values",
                g_calibration.scale[0], g_calibration.scale[1],
                g_calibration.scale[2]);
            return true;
        }

        bool find_and_open()
        {
            GUID hid;
            HidD_GetHidGuid(&hid);
            ULONG length = 0;
            const ULONG present = CM_GET_DEVICE_INTERFACE_LIST_PRESENT;
            if (CM_Get_Device_Interface_List_SizeW(&length, &hid, nullptr,
                                                   present) != CR_SUCCESS ||
                length < 2)
                return false;
            std::vector<wchar_t> list(length + 1);
            if (CM_Get_Device_Interface_ListW(&hid, nullptr, list.data(),
                                              length, present) != CR_SUCCESS)
                return false;
            unsigned devices = 0;
            bool found = false;
            for (const wchar_t* path = list.data(); *path && !found;
                 path += wcslen(path) + 1)
            {
                ++devices;
                std::vector<wchar_t> lower(path, path + wcslen(path) + 1);
                _wcslwr_s(lower.data(), lower.size());
                // hid#vid_054c&pid_09cc... over USB,
                // hid#{00001124-...}_vid&0002054c_pid&09cc... over Bluetooth.
                const wchar_t* vendor = wcsstr(lower.data(), L"054c");
                const wchar_t* pid = vendor ? wcsstr(vendor, L"pid") : nullptr;
                if (!pid || wcslen(pid) < 8)
                    continue;
                const unsigned product = wcstoul(pid + 4, nullptr, 16);
                if (product != 0x05C4 && product != 0x09CC &&
                    product != 0x0BA0 && product != 0x0CE6 &&
                    product != 0x0DF2)
                    continue;
                found = open_path(path, product,
                                  wcsstr(lower.data(), L"{00001124-") !=
                                      nullptr);
            }
            static bool reported = false;
            if (!found && !reported)
            {
                reported = true;
                log("gyro: no PlayStation pad among %u devices", devices);
            }
            return found;
        }

        unsigned crc32(const unsigned char* data, unsigned size, unsigned crc)
        {
            for (unsigned i = 0; i < size; ++i)
            {
                crc ^= data[i];
                for (int k = 0; k < 8; ++k)
                    crc = crc & 1 ? crc >> 1 ^ 0xEDB88320u : crc >> 1;
            }
            return crc;
        }

        void send_motors(unsigned char big, unsigned char small_one)
        {
            if (g_dualsense || g_output_size < 32 || g_output_size > 1024)
                return;
            unsigned char out[1024]{};
            unsigned char* common = out + 1;
            if (g_bluetooth)
            {
                if (g_output_size < 78)
                    return;
                out[0] = 0x11;
                out[1] = 0xC0;
                common = out + 3;
            }
            else
                out[0] = 0x05;
            common[0] = 0x01;       // the motors only; the light stays
            common[3] = small_one;
            common[4] = big;
            if (g_bluetooth)
            {
                const unsigned char head = 0xA2;
                const unsigned crc =
                    ~crc32(out, 74, crc32(&head, 1, 0xFFFFFFFFu));
                memcpy(out + 74, &crc, 4);
            }
            OVERLAPPED o{};
            o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            DWORD done = 0;
            bool ok = WriteFile(g_device, out, g_output_size, nullptr, &o) ||
                      GetLastError() == ERROR_IO_PENDING;
            if (ok)
            {
                if (WaitForSingleObject(o.hEvent, 100) != WAIT_OBJECT_0)
                    CancelIoEx(g_device, &o);
                ok = GetOverlappedResult(g_device, &o, &done, TRUE) != FALSE;
            }
            const DWORD error = ok ? 0 : GetLastError();
            CloseHandle(o.hEvent);
            static bool reported = false;
            if (!reported)
            {
                reported = true;
                log("gyro: rumble report %s (%lu)", ok ? "taken" : "refused",
                    error);
            }
        }

        // Until the pad goes away.
        void read_pad()
        {
            static unsigned char data[1024];
            OVERLAPPED o{};
            const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            uint32_t clock = 0;
            bool have_clock = false;
            unsigned char big = 0, small_one = 0;
            bool said_motion = false;
            unsigned plain = 0;
            for (;;)
            {
                o = OVERLAPPED{};
                o.hEvent = event;
                ResetEvent(event);
                DWORD got = 0;
                if (!ReadFile(g_device, data, sizeof(data), nullptr, &o) &&
                    GetLastError() != ERROR_IO_PENDING)
                    break;
                if (WaitForSingleObject(event, 1000) != WAIT_OBJECT_0)
                {
                    // Silent: asleep or out of reach. Its last buttons must
                    // not stay pressed.
                    CancelIoEx(g_device, &o);
                    if (!GetOverlappedResult(g_device, &o, &got, TRUE) &&
                        GetLastError() != ERROR_OPERATION_ABORTED)
                        break;
                    Lock lock;
                    g_report = PadReport{};
                    have_clock = false;
                    continue;
                }
                if (!GetOverlappedResult(g_device, &o, &got, FALSE))
                    break;
                PadReport r;
                if (!pad_report_parse(data, got, g_dualsense, &r))
                    continue;
                if (r.motion && !said_motion)
                {
                    said_motion = true;
                    log("gyro: the pad sends its motion");
                }
                if (!r.motion && ++plain == 500 && !said_motion)
                    log("gyro: the pad sends no motion, only buttons");
                float yaw = 0.0f, pitch = 0.0f;
                unsigned char want_big, want_small;
                {
                    Lock lock;
                    g_report = r;
                    g_connected = true;
                    if (r.motion)
                    {
                        const float dt = have_clock
                            ? pad_clock_seconds(clock, r.clock, g_dualsense)
                            : 0.0f;
                        float gyro[3], accel[3];
                        for (int i = 0; i < 3; ++i)
                        {
                            gyro[i] = (r.gyro[i] - g_calibration.bias[i]) *
                                      g_calibration.scale[i];
                            accel[i] = r.accel[i] / 8192.0f;
                        }
                        g_fusion.update(gyro, accel, dt, &yaw, &pitch);
                        g_yaw += yaw;
                        g_pitch += pitch;
                        clock = r.clock;
                        have_clock = true;
                    }
                    want_big = g_motor_big;
                    want_small = g_motor_small;
                }
                if (want_big != big || want_small != small_one)
                {
                    big = want_big;
                    small_one = want_small;
                    send_motors(big, small_one);
                }
            }
            CloseHandle(event);
        }

        DWORD WINAPI reader(void*)
        {
            for (;;)
            {
                if (g_device != INVALID_HANDLE_VALUE)
                {
                    read_pad();
                    CloseHandle(g_device);
                    g_device = INVALID_HANDLE_VALUE;
                    {
                        Lock lock;
                        g_connected = false;
                        g_report = PadReport{};
                        g_fusion.up_known = false;
                    }
                    log("gyro: the pad disconnected");
                }
                Sleep(2000);
                if (find_and_open())
                {
                    Lock lock;
                    g_connected = true;
                }
            }
        }

        // The game's own XInput (0x0040FA00 loads it and keeps the two
        // functions): slot 0 becomes the PlayStation pad, or a real Xbox pad
        // there when that was used last.
        using PFN_Get = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
        using PFN_Set = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
        const uintptr_t kLoadXInput = 0x0040FA00;
        const uintptr_t kLoadXInputCall = 0x004128A7;
        const uintptr_t kXInputGet = 0x0100243C;
        const uintptr_t kXInputSet = 0x01002440;
        const uintptr_t kXInputReady = 0x01002444;
        const uintptr_t kPadDevice = 0x01002450;
        const uintptr_t kScanReturn = 0x0041235E;
        const uintptr_t kXInputGuidTail = 0x00EFE350;
        PFN_Get g_real_get = nullptr;
        PFN_Set g_real_set = nullptr;

        bool in_use(const XINPUT_GAMEPAD& g)
        {
            return g.wButtons || g.bLeftTrigger > 40 || g.bRightTrigger > 40 ||
                   abs(g.sThumbLX) > 8000 || abs(g.sThumbLY) > 8000 ||
                   abs(g.sThumbRX) > 8000 || abs(g.sThumbRY) > 8000;
        }

        // A pad saved in the game's options is looked for by its id. Slot
        // 0's stands in for it, or the game would open the silent
        // DirectInput side of this same pad.
        void prefer_slot_0()
        {
            __try
            {
                unsigned char* device =
                    *reinterpret_cast<unsigned char**>(kPadDevice);
                unsigned char* saved = device
                    ? *reinterpret_cast<unsigned char**>(device + 0x14)
                    : nullptr;
                if (saved)
                {
                    memset(saved, 0, 8);
                    memcpy(saved + 8,
                           reinterpret_cast<const void*>(kXInputGuidTail), 8);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }

        DWORD WINAPI game_get_state(DWORD slot, XINPUT_STATE* out)
        {
            if (slot != 0 || !out)
                return g_real_get ? g_real_get(slot, out)
                                  : ERROR_DEVICE_NOT_CONNECTED;
            if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == kScanReturn)
                prefer_slot_0();
            static bool real_last = false;
            static XINPUT_GAMEPAD given{};
            static DWORD packet = 1;
            XINPUT_STATE real{};
            const bool have_real = g_real_get &&
                                   g_real_get(0, &real) == ERROR_SUCCESS;
            XINPUT_GAMEPAD pad{};
            PadReport r;
            if (gyro_pad_state(&r))
                pad = { r.buttons, r.lt, r.rt, r.lx, r.ly, r.rx, r.ry };
            if (in_use(pad))
                real_last = false;
            else if (have_real && in_use(real.Gamepad))
                real_last = true;
            XINPUT_GAMEPAD now = have_real && real_last ? real.Gamepad : pad;
            static bool holding = false;
            {
                Lock lock;
                holding = g_held_from_game || (holding && in_use(now));
            }
            if (holding)
                now = XINPUT_GAMEPAD{};
            if (memcmp(&now, &given, sizeof(given)) != 0)
            {
                given = now;
                ++packet;
            }
            out->dwPacketNumber = packet;
            out->Gamepad = given;
            return ERROR_SUCCESS;
        }

        DWORD WINAPI game_set_state(DWORD slot, XINPUT_VIBRATION* v)
        {
            const DWORD real = g_real_set ? g_real_set(slot, v)
                                          : ERROR_DEVICE_NOT_CONNECTED;
            // The PlayStation pad's own rumble is the mod's (vr_input).
            return slot == 0 ? ERROR_SUCCESS : real;
        }

        void __cdecl load_xinput_detour()
        {
            reinterpret_cast<void(__cdecl*)()>(kLoadXInput)();
            g_real_get = *reinterpret_cast<PFN_Get*>(kXInputGet);
            g_real_set = *reinterpret_cast<PFN_Set*>(kXInputSet);
            // With an Xbox pad there already (Steam Input's, or a real one)
            // the PlayStation pad may also turn up later. Without one the
            // game would be left with an empty Xbox pad.
            XINPUT_STATE state{};
            const bool xbox = g_real_get &&
                              g_real_get(0, &state) == ERROR_SUCCESS;
            const bool found = gyro_pad_start(xbox);
            if (!found && !xbox)
            {
                log("gyro: no pad connected at the start; the game looks for "
                    "its own");
                return;
            }
            *reinterpret_cast<PFN_Get*>(kXInputGet) = game_get_state;
            *reinterpret_cast<PFN_Set*>(kXInputSet) = game_set_state;
            *reinterpret_cast<bool*>(kXInputReady) = true;
            log("gyro: the game gets the pad as an Xbox controller%s%s",
                xbox ? ", beside the one Windows shows (Steam Input?)" : "",
                found ? "" : "; still looking for a PlayStation pad");
        }
    }

    void gyro_pad_patch()
    {
        unsigned char* call =
            reinterpret_cast<unsigned char*>(kLoadXInputCall);
        __try
        {
            int relative = 0;
            memcpy(&relative, call + 1, 4);
            if (call[0] != 0xE8 ||
                kLoadXInputCall + 5 + relative != kLoadXInput)
            {
                log("gyro: the game's gamepad start-up is not where it "
                    "should be; gyro aiming is off");
                return;
            }
            DWORD old = 0;
            if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old))
                return;
            relative = (int)(reinterpret_cast<uintptr_t>(&load_xinput_detour) -
                             (kLoadXInputCall + 5));
            memcpy(call + 1, &relative, 4);
            VirtualProtect(call, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), call, 5);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            log("gyro: could not redirect the game's gamepad start-up");
        }
    }

    bool gyro_pad_start(bool keep_looking)
    {
        if (g_started)
            return gyro_pad_connected();
        const bool found = find_and_open();
        if (!found && !keep_looking)
            return false;
        g_started = true;
        {
            Lock lock;
            g_connected = found;
        }
        const HANDLE thread = CreateThread(nullptr, 0, reader, nullptr, 0,
                                           nullptr);
        if (!thread)
            return false;
        SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(thread);
        return found;
    }

    bool gyro_pad_connected()
    {
        Lock lock;
        return g_connected;
    }

    bool gyro_pad_state(PadReport* out)
    {
        Lock lock;
        if (!g_connected || !out)
            return false;
        *out = g_report;
        return true;
    }

    void gyro_pad_take_motion(float* yaw, float* pitch)
    {
        Lock lock;
        *yaw = g_yaw;
        *pitch = g_pitch;
        g_yaw = g_pitch = 0.0f;
    }

    void gyro_pad_rumble(float big, float small_one)
    {
        const auto level = [](float v)
        {
            return (unsigned char)(v <= 0.0f ? 0.0f
                                   : v >= 1.0f ? 255.0f : v * 255.0f);
        };
        Lock lock;
        g_motor_big = level(big);
        g_motor_small = level(small_one);
    }

    void gyro_pad_hold_from_game(bool hold)
    {
        Lock lock;
        g_held_from_game = hold;
    }

    void gyro_pad_fusion(GyroFusion* out)
    {
        Lock lock;
        *out = g_fusion;
    }
}
