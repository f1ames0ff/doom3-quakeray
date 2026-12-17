#ifndef __QRAY_BACKEND_H__
#define __QRAY_BACKEND_H__

#include <stdint.h>

class idCVar;
class idImage;
struct SDL_Window;
struct ImDrawData;
struct renderView_s;
typedef struct QrInstance_T *QrInstance;

extern idCVar r_backend;

// Latched backend selector initialized in R_InitOpenGL() from r_backend ("qray" default vs "opengl").
bool R_UseQuakeRay(void);
void QrayBackend_LatchFromCvar(void);

// Implemented in sys/linux/main.cpp and sys/glimp.cpp
const char *Sys_GetQrayExeDir(void);
SDL_Window *Sys_GetQraySdlWindow(void);

// Core QuakeRay instance lifecycle (called before GLimp_Shutdown on teardown / vid_restart).
bool QrayBackend_Init(void);
void QrayBackend_Shutdown(void);
bool QrayBackend_IsInitialized(void);
QrInstance QrayBackend_GetInstance(void);
uint32_t QrayBackend_GetWhiteMaterial(void);
void QrayBackend_ClearViewPose(void);

// Backend render command execution replacement for RB_ExecuteBackEndCommands.
void QrayBackend_ExecuteBackEndCommands(const void *cmds);

// Gameplay-driven QuakeRay ScreenLiquids events (queued until the next 3D frame).
void QrayBackend_ScreenLiquidBloodSplash(int count, float sizeScale, float cooldownSec);
void QrayBackend_ResetScreenLiquids(void);

// idImage -> QrMaterial bridge (no GL texture calls when R_UseQuakeRay() is active).
void QrayBackend_CreateOrUpdateImage(idImage *img, const unsigned char *rgba, int width, int height,
                                     bool updateExisting);
void QrayBackend_DestroyImage(idImage *img);
uint32_t QrayBackend_EnsureImageMaterial(idImage *img);

// 2D idGuiModel & Dear ImGui SWAPCHAIN UI helpers (defined in QrayUi.cpp).
void QrayUi_SubmitViewDef(const void *viewDef);
bool QrayUi_ImGuiInit(void);
void QrayUi_ImGuiShutdown(void);
void QrayUi_RenderImGui(ImDrawData *drawData);
void QrayUi_DestroyGpuResources(void);

// Async GPU frame readback & path safety helpers (defined in QrayBackend.cpp).
bool QrayBackend_SanitizeScreenshotPath(const char *rawPath, char *outSafePath, int outSize);
bool QrayBackend_CaptureCurrentRenderRgba8(int dstW, int dstH, unsigned char *outRgba);
bool QrayBackend_TakeScreenshotRgb8(int dstW, int dstH, struct renderView_s *ref, unsigned char *outRgb);

#endif // __QRAY_BACKEND_H__
