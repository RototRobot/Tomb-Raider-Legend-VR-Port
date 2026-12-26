// Ambient occlusion (src/vr/ambient_occlusion_math.h): the way back from a
// clip matrix to depth and place.
static void test_ambient_occlusion()
{
    // A turned and moved camera, 0.9 / 1.1 wide lens off centre, near 4 far
    // 131088, all of clip scaled by 0.5.
    const float yaw = 0.7f, cs = cosf(yaw), sn = sinf(yaw);
    const float right[3] = { cs, sn, 0 }, up[3] = { 0, 0, 1 }, ahead[3] = { -sn, cs, 0 };
    const float eye[3] = { 120.0f, -340.0f, 55.0f };
    const float n = 4.0f, f = 131088.0f, sx = 0.9f, sy = 1.1f, ox = -0.2f, oy = 0.05f, k = 0.5f;
    const float a = f / (f - n), b = -n * f / (f - n);
    float m[4][4];
    for (int r = 0; r < 4; ++r)
    {
        const auto along = [&](const float* v) {
            return r < 3 ? v[r] : -(v[0] * eye[0] + v[1] * eye[1] + v[2] * eye[2]); };
        const float w = along(ahead);
        m[r][0] = k * (sx * along(right) + ox * w);
        m[r][1] = k * (sy * along(up) + oy * w);
        m[r][2] = k * (a * w + (r == 3 ? b : 0.0f));
        m[r][3] = k * w;
    }
    AoView v;
    CHECK(ao_view_from_clip(m, &v));
    // A point 700 units ahead, 150 right, 90 up.
    float p[3], c[4];
    for (int i = 0; i < 3; ++i)
        p[i] = eye[i] + 700.0f * ahead[i] + 150.0f * right[i] + 90.0f * up[i];
    for (int i = 0; i < 4; ++i)
        c[i] = p[0] * m[0][i] + p[1] * m[1][i] + p[2] * m[2][i] + m[3][i];
    const float depth = v.b / (c[2] / c[3] - v.a);
    CHECK(fabsf(depth - 700.0f) < 5.0f);
    CHECK(fabsf((c[0] / c[3] - v.ox) * v.tx * 700.0f - 150.0f) < 0.1f);
    CHECK(fabsf((c[1] / c[3] - v.oy) * v.ty * 700.0f - 90.0f) < 0.1f);
    // A flat (orthographic) picture has no depth to work with.
    const float flat[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
    CHECK(!ao_view_from_clip(flat, &v));
}
