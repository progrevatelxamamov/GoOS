/* Kernel math.h: just enough of the standard API for vendored libraries. */
#ifndef GOOS_MATH_H
#define GOOS_MATH_H

#include <base.h>
#include <math_impl.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M_PI 3.14159265358979323846

double sin(double x);
double cos(double x);
double tan(double x);
double sqrt(double x);
double pow(double x, double y);
double exp(double x);
double log(double x);
double floor(double x);
double ceil(double x);
double fabs(double x);
double atan2(double y, double x);
double fmod(double x, double y);
double acos(double x);

float sinf(float x);
float cosf(float x);
float sqrtf(float x);
float floorf(float x);
float ceilf(float x);
float fabsf(float x);
float goos_fabsf(float x);
float goos_acosf(float x);
double goos_sqrt(double x);
double goos_pow(double x, double y);
double goos_fmod(double x, double y);
double goos_floor(double x);
double goos_ceil(double x);
double goos_cos(double x);
double goos_fabs(double x);
float goos_fabsf(float x);
double goos_acos(double x);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_MATH_H */
