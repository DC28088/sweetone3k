/* Minimal freestanding <math.h>: what the TONE3000 A2 engines use (fmaxf only), as compiler builtins. */
#pragma once
static inline float fmaxf(float a, float b) { return __builtin_fmaxf(a, b); }
static inline float fabsf(float a) { return __builtin_fabsf(a); }
static inline double fabs(double a) { return __builtin_fabs(a); }
