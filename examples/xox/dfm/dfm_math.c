#include "dfm_math.h"

#define DFM_PI 3.14159265358979323846f
#define DFM_TWO_PI 6.28318530717958647692f

static float dfm_float_bits_to_float(uint32_t bits)
{
    union {
        uint32_t bits;
        float value;
    } raw;

    raw.bits = bits;
    return raw.value;
}

static uint32_t dfm_float_to_bits(float value)
{
    union {
        uint32_t bits;
        float value;
    } raw;

    raw.value = value;
    return raw.bits;
}

int dfm_isfinite(float value)
{
    return (dfm_float_to_bits(value) & 0x7f800000U) != 0x7f800000U;
}

float dfm_fabsf(float value)
{
    return dfm_float_bits_to_float(dfm_float_to_bits(value) & 0x7fffffffU);
}

float dfm_clampf(float value, float minimum, float maximum)
{
    if (!(value == value))
        return minimum;
    if (value < minimum)
        return minimum;
    if (value > maximum)
        return maximum;
    return value;
}

float dfm_sqrtf(float value)
{
    float guess;
    int index;

    if (!(value > 0.0f))
        return 0.0f;
    guess = value > 1.0f ? value * 0.5f : 1.0f;
    for (index = 0; index < 16; ++index)
        guess = 0.5f * (guess + value / guess);
    return guess;
}

float dfm_sinf(float value)
{
    float result;
    float square;
    long long turns;

    if (!dfm_isfinite(value))
        return 0.0f;
    turns = (long long)(value / DFM_TWO_PI);
    value = value - (float)turns * DFM_TWO_PI;
    if (value > DFM_PI)
        value -= DFM_TWO_PI;
    if (value < -DFM_PI)
        value += DFM_TWO_PI;
    square = value * value;
    result = value * (1.0f - square *
        (1.0f / 6.0f - square *
         (1.0f / 120.0f - square *
          (1.0f / 5040.0f - square * (1.0f / 362880.0f)))));
    return result;
}

float dfm_cosf(float value)
{
    return dfm_sinf(value + DFM_PI * 0.5f);
}

float dfm_tanf(float value)
{
    float cosine = dfm_cosf(value);

    if (dfm_fabsf(cosine) < 1.0e-6f)
        return 0.0f;
    return dfm_sinf(value) / cosine;
}

static float dfm_atanf(float value)
{
    int negative = value < 0.0f;
    float square;
    float result;

    if (negative)
        value = -value;
    if (value > 1.0f)
        value = 1.0f;
    square = value * value;
    result = value * (0.9998660f + square *
        (-0.3302995f + square *
         (0.1801410f + square *
          (-0.0851330f + square * 0.0208351f))));
    return negative ? -result : result;
}

float dfm_atan2f(float y, float x)
{
    float ax = dfm_fabsf(x);
    float ay = dfm_fabsf(y);
    float ratio;
    float result;

    if (!(ax > 0.0f) && !(ay > 0.0f))
        return 0.0f;
    if (ay <= ax) {
        ratio = dfm_atanf(y / x);
        result = x < 0.0f ? (y >= 0.0f ? ratio + DFM_PI : ratio - DFM_PI)
                          : ratio;
        return result;
    }
    ratio = ax / ay;
    result = 1.5707963267948966f - dfm_atanf(ratio);
    if (y < 0.0f)
        result = -result;
    else if (x < 0.0f)
        result = DFM_PI - result;
    return result;
}

float dfm_wrap_degrees(float value)
{
    while (value > 180.0f)
        value -= 360.0f;
    while (value < -180.0f)
        value += 360.0f;
    return value;
}

void dfm_rotator_axes(const struct dfm_rotator *rotation,
                      struct dfm_vec3 *axis_x, struct dfm_vec3 *axis_y,
                      struct dfm_vec3 *axis_z)
{
    float pitch = rotation->pitch * (DFM_PI / 180.0f);
    float yaw = rotation->yaw * (DFM_PI / 180.0f);
    float roll = rotation->roll * (DFM_PI / 180.0f);
    float sp = dfm_sinf(pitch);
    float cp = dfm_cosf(pitch);
    float sy = dfm_sinf(yaw);
    float cy = dfm_cosf(yaw);
    float sr = dfm_sinf(roll);
    float cr = dfm_cosf(roll);

    axis_x->x = cp * cy;
    axis_x->y = cp * sy;
    axis_x->z = sp;

    axis_y->x = sr * sp * cy - cr * sy;
    axis_y->y = sr * sp * sy + cr * cy;
    axis_y->z = -sr * cp;

    axis_z->x = -(cr * sp * cy + sr * sy);
    axis_z->y = cy * sr - cr * sp * sy;
    axis_z->z = cr * cp;
}

int dfm_world_to_screen(const struct dfm_view *view, struct dfm_vec3 world,
                        float *screen_x, float *screen_y, float *depth)
{
    struct dfm_vec3 ax_x, ax_y, ax_z;
    float dx, dy, dz;
    float tx, ty, tz;
    float half_w, half_h, tan_half_fov, focal;

    if (!view || !screen_x || !screen_y || !depth)
        return 0;
    if (view->screen_w <= 1 || view->screen_h <= 1)
        return 0;
    if (!(view->fov > 1.0f) || !(view->fov < 179.0f))
        return 0;
    if (!dfm_isfinite(world.x) || !dfm_isfinite(world.y) ||
        !dfm_isfinite(world.z))
        return 0;
    dfm_rotator_axes(&view->rotation, &ax_x, &ax_y, &ax_z);
    dx = world.x - view->location.x;
    dy = world.y - view->location.y;
    dz = world.z - view->location.z;
    tx = dx * ax_y.x + dy * ax_y.y + dz * ax_y.z;
    ty = dx * ax_z.x + dy * ax_z.y + dz * ax_z.z;
    tz = dx * ax_x.x + dy * ax_x.y + dz * ax_x.z;
    if (!dfm_isfinite(tx) || !dfm_isfinite(ty) || !dfm_isfinite(tz) ||
        tz <= 1.0f)
        return 0;
    half_w = (float)view->screen_w * 0.5f;
    half_h = (float)view->screen_h * 0.5f;
    tan_half_fov = dfm_tanf(view->fov * (DFM_PI / 360.0f));
    if (!(tan_half_fov > 0.0001f))
        return 0;
    focal = half_w / tan_half_fov;
    *screen_x = half_w + tx * focal / tz;
    *screen_y = half_h - ty * focal / tz;
    *depth = tz;
    return dfm_isfinite(*screen_x) && dfm_isfinite(*screen_y);
}

float dfm_distance3(const struct dfm_vec3 *a, const struct dfm_vec3 *b)
{
    float dx = a->x - b->x;
    float dy = a->y - b->y;
    float dz = a->z - b->z;

    return dfm_sqrtf(dx * dx + dy * dy + dz * dz);
}
