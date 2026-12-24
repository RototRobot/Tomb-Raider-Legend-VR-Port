// Gyro aiming (src/vr/gyro_aim.cpp).
static void test_gyro_aim()
{
    // A DualShock 4 report over Bluetooth, as the user's pad sends it.
    unsigned char d[547]{};
    d[0] = 0x11;
    const unsigned char body[] = { 0x80, 0x00, 0xFF, 0x80, 0x22, 0x21, 0x02, 0x10, 0xFF, 0x05, 0x00, 0x0B,
                                   0x03, 0x00, 0xF9, 0xFF, 0xED, 0xFF, 0x1F, 0x02, 0x1C, 0x1F, 0x4C, 0x06 };
    std::memcpy(d + 3, body, sizeof(body));
    PadReport r;
    CHECK(pad_report_parse(d, 547, false, &r) && r.motion && r.touch_click);
    CHECK(r.lx == 128 && r.ly == 32767 && r.rx > 32000 && std::abs(r.ry) < 200);
    CHECK(r.buttons == (0x8 | 0x1000 | 0x0100 | 0x0010) && r.lt == 0x10 && r.rt == 0xFF);
    CHECK(r.gyro[0] == 3 && r.gyro[1] == -7 && r.gyro[2] == -19 && r.accel[1] == 7964 && r.clock == 5);
    // Its short report: buttons only. Garbage: nothing.
    unsigned char s[547] = { 0x01, 0x7D, 0x7D, 0x80, 0x7E, 0x08 };
    CHECK(pad_report_parse(s, 547, false, &r) && !r.motion && r.buttons == 0 && r.lt == 0);
    s[0] = 0x33;
    CHECK(!pad_report_parse(s, 547, false, &r));
    // The same over USB, and a DualSense over USB.
    unsigned char u[64] = { 0x01 };
    std::memcpy(u + 1, body, sizeof(body));
    CHECK(pad_report_parse(u, 64, false, &r) && r.motion && r.accel[1] == 7964);
    unsigned char s5[64] = { 0x01, 0x80, 0x80, 0x80, 0x80, 0x40, 0x50, 0x00, 0x18, 0x01, 0x02 };
    s5[18] = 0x34; s5[19] = 0x12; s5[24] = 0x00; s5[25] = 0x20; s5[28] = 0x07;
    CHECK(pad_report_parse(s5, 64, true, &r) && r.buttons == (0x4000 | 0x0100) && r.touch_click);
    CHECK(r.lt == 0x40 && r.rt == 0x50 && r.gyro[1] == 0x1234 && r.accel[1] == 0x2000 && r.clock == 7);
    // Clocks wrap.
    CHECK(near(pad_clock_seconds(65000, 214, false), 750 * 16.0f / 3.0e6f));
    CHECK(near(pad_clock_seconds(0xFFFFFF00u, 0x500, true), 0x600 / 3.0e6f));

    // Turned 30 degrees left in half a second, lying flat and held upright:
    // 30 degrees of aim either way; and 20 up.
    const float dt = 0.004f;
    for (int upright = 0; upright < 2; ++upright)
    {
        GyroFusion f;
        const float accel[3] = { 0.0f, upright ? 0.0f : 1.0f, upright ? 1.0f : 0.0f };
        const float turn[3] = { 0.0f, upright ? 0.0f : 60.0f, upright ? 60.0f : 0.0f };
        float yaw = 0.0f, pitch = 0.0f, y, p;
        for (int i = 0; i < 125; ++i)
        {
            f.update(turn, accel, dt, &y, &p);
            yaw += y;
            pitch += p;
        }
        CHECK(std::fabs(yaw - 30.0f * 0.01745329f) < 0.01f && std::fabs(pitch) < 0.001f);
    }
    {
        // Nodding turns "up" in the pad's axes the way the accelerometer
        // then shows it.
        GyroFusion f;
        float y, p, pitch = 0.0f;
        const float nod[3] = { 80.0f, 0.0f, 0.0f };
        for (int i = 0; i < 250; ++i)
        {
            const float a = 80.0f * 0.01745329f * dt * i;
            const float accel[3] = { 0.0f, std::cos(a), -std::sin(a) };
            f.update(nod, accel, dt, &y, &p);
            pitch += p;
        }
        CHECK(std::fabs(pitch - 80.0f * 0.01745329f) < 0.01f);
        CHECK(f.up[2] < -0.95f && f.up[1] > 0.1f);
    }
    {
        // Drift learned lying still, then gone from the aim.
        GyroFusion f;
        float y, p, yaw = 0.0f;
        const float rest[3] = { 0.2f, -0.4f, 0.3f }, accel[3] = { 0.0f, 1.0f, 0.0f };
        for (int i = 0; i < 600; ++i)
            f.update(rest, accel, dt, &y, &p);
        CHECK(f.rests >= 1 && near(f.drift[1], -0.4f));
        for (int i = 0; i < 1000; ++i)
        {
            f.update(rest, accel, dt, &y, &p);
            yaw += y;
        }
        CHECK(std::fabs(yaw) < 1.0e-4f);
    }

    // The aim: left is -x, held within the limit of the head, and the pose's
    // -z is the way it points.
    float v[3], yaw, pitch;
    aim_to_forward(0.5f, 0.25f, v);
    CHECK(v[0] < 0.0f && v[1] > 0.0f && v[2] < 0.0f);
    aim_from_forward(v, &yaw, &pitch);
    CHECK(near(yaw, 0.5f) && near(pitch, 0.25f));
    const float head[3] = { 0.0f, 0.0f, -1.0f };
    aim_limit(head, 0.7f, &yaw, &pitch);
    CHECK(near(yaw, 0.5f) && near(pitch, 0.25f));
    yaw = 1.2f;
    pitch = 0.0f;
    aim_limit(head, 0.7f, &yaw, &pitch);
    CHECK(near(yaw, 0.7f) && near(pitch, 0.0f));
    const float at[3] = { 1.0f, 2.0f, 3.0f };
    float m[12];
    aim_pose(0.5f, 0.25f, at, m);
    CHECK(near(-m[2], v[0]) && near(-m[6], v[1]) && near(-m[10], v[2]) && m[7] == 2.0f);
    CHECK(near(m[0] * m[1] + m[4] * m[5] + m[8] * m[9], 0.0f) && m[5] > 0.9f);
}
