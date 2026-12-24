#pragma once

#include "gyro_aim.h"

// A PlayStation pad (DualShock 4, DualSense) read straight from its HID
// device, for its gyro ([controls] gyro_aim). Over Bluetooth a pad that sends
// its motion no longer sends the plain reports DirectInput (and so the game)
// reads, so while it is read here the game is given it as an Xbox pad.

namespace trlvr
{
    // From DllMain, with gyro_aim on: the game's XInput start-up is redirected.
    void gyro_pad_patch();
    // Looks for a pad now and starts reading it; false if none is connected
    // (keep_looking: then goes on looking).
    bool gyro_pad_start(bool keep_looking = false);
    bool gyro_pad_connected();
    // Its buttons and sticks. False while it is not connected.
    bool gyro_pad_state(PadReport* out);
    // The turn since the last call, radians, left and up positive.
    void gyro_pad_take_motion(float* yaw, float* pitch);
    // Its two motors, 0..1 (DualShock 4 only).
    void gyro_pad_rumble(float big, float small_one);
    // The settings panel has the pad: the game sees it untouched until it is
    // closed and every button is let go.
    void gyro_pad_hold_from_game(bool hold);
    // For the log and the probe: the drift learned, how often.
    void gyro_pad_fusion(GyroFusion* out);
}
