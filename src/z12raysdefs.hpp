// Z12RAYS's portable attribute macros (no system headers: safe to include everywhere)
#pragma once
#ifdef _WIN32
#define Z12RAYS_EXPORT __declspec(dllexport)
#define Z12RAYS_PRINTF(a, b) __attribute__((format(gnu_printf, a, b)))
#else
#define Z12RAYS_EXPORT __attribute__((visibility("default")))
#define Z12RAYS_PRINTF(a, b) __attribute__((format(printf, a, b)))
#endif
