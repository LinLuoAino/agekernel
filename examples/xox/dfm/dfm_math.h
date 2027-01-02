#ifndef DFM_MATH_H
#define DFM_MATH_H

#include "dfm_types.h"

float dfm_sqrtf(float value);
float dfm_sinf(float value);
float dfm_cosf(float value);
float dfm_tanf(float value);
float dfm_atan2f(float y, float x);
float dfm_fabsf(float value);
float dfm_clampf(float value, float minimum, float maximum);
int dfm_isfinite(float value);

void dfm_rotator_axes(const struct dfm_rotator *rotation,
                      struct dfm_vec3 *axis_x, struct dfm_vec3 *axis_y,
                      struct dfm_vec3 *axis_z);
int dfm_world_to_screen(const struct dfm_view *view, struct dfm_vec3 world,
                        float *screen_x, float *screen_y, float *depth);
float dfm_distance3(const struct dfm_vec3 *a, const struct dfm_vec3 *b);
float dfm_wrap_degrees(float value);

#endif
