#pragma once

#include <cstdint>

// Gyro aiming with a PlayStation pad: the pure parts (no device, no game),
// tested in mathtest. The device is gyro_pad.cpp.

namespace trlvr
{
    // One input report of a DualShock 4 or DualSense.
    struct PadReport
    {
        unsigned short buttons = 0;     // XINPUT_GAMEPAD_* bits
        unsigned char lt = 0, rt = 0;
        short lx = 0, ly = 0, rx = 0, ry = 0;   // as XInput: y up
        bool touch_click = false;
        bool motion = false;            // the fields below are there
        short gyro[3]{};                // raw: pitch, yaw, roll
        short accel[3]{};               // raw: right, up, toward the player
        uint32_t clock = 0;             // the pad's own clock
    };

    // Reads a report as Windows gives it (the id in byte 0). dualsense: that
    // pad's layout, else the DualShock 4's. False for other reports.
    bool pad_report_parse(const unsigned char* data, unsigned size,
                          bool dualsense, PadReport* out);

    // Seconds between two clocks of the same pad (0 .. 0.05).
    float pad_clock_seconds(uint32_t from, uint32_t to, bool dualsense);

    // The factory calibration: degrees/second per count, and the rest value.
    struct PadCalibration
    {
        float scale[3] = { 1.0f / 16.384f, 1.0f / 16.384f, 1.0f / 16.384f };
        float bias[3]{};                // counts
    };
    // From the pad's feature report; false (defaults kept) if implausible.
    bool pad_calibration_parse(const unsigned char* data, unsigned size,
                               bool dualsense, bool bluetooth,
                               PadCalibration* out);

    // Turns the pad's motion into aim: left/right about the room's vertical
    // however the pad is held, up/down about its own left-right axis. Learns
    // the gyro's drift whenever the pad lies still.
    struct GyroFusion
    {
        float up[3]{};                  // in the pad's axes
        bool up_known = false;
        float drift[3]{};               // degrees/second
        float window_min[6]{}, window_max[6]{}, window_sum[3]{};
        float window_time = 0.0f;
        int window_count = 0;
        unsigned rests = 0;

        // gyro in degrees/second, accel in g; radians, left and up positive.
        void update(const float gyro[3], const float accel[3], float dt,
                    float* yaw, float* pitch);
    };

    // The aim in the room: yaw to the left of -z, pitch up, radians.
    void aim_from_forward(const float forward[3], float* yaw, float* pitch);
    void aim_to_forward(float yaw, float pitch, float forward[3]);
    // Keeps the aim within limit (radians) of where the head looks: past it,
    // the head drags the aim along.
    void aim_limit(const float head_forward[3], float limit, float* yaw,
                   float* pitch);
    // A pose there, 3x4 rows as OpenVR's: x right, y up, -z forward.
    void aim_pose(float yaw, float pitch, const float position[3],
                  float out[12]);
}
