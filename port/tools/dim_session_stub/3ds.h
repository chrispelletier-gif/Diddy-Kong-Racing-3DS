/* Host stand-in for libctru, just what dim_3ds.c uses (port/tools/dim_session_test.c counts gsp::Lcd sessions). */
#ifndef DIM_SESSION_STUB_3DS_H
#define DIM_SESSION_STUB_3DS_H
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t Result;
typedef int LightLock;
#define R_SUCCEEDED(r) ((r) >= 0)
#define R_FAILED(r) ((r) < 0)
#define SYSCLOCK_ARM11 268111856ULL
enum { GSPLCD_SCREEN_TOP = 1, GSPLCD_SCREEN_BOTTOM = 2 };
void LightLock_Lock(LightLock *lock);
void LightLock_Unlock(LightLock *lock);
u64 svcGetSystemTick(void);
void srvSetBlockingPolicy(bool nonBlocking);
Result gspLcdInit(void);
void gspLcdExit(void);
Result GSPLCD_GetBrightness(u32 screen, u32 *brightness);
Result GSPLCD_SetBrightness(u32 screen, u32 brightness);
Result GSPLCD_SetBrightnessRaw(u32 screen, u32 brightness);
Result GSPLCD_PowerOffBacklight(u32 screen);
Result GSPLCD_PowerOnBacklight(u32 screen);
#endif
