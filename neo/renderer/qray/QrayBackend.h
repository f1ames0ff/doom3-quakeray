#ifndef __QRAY_BACKEND_H__
#define __QRAY_BACKEND_H__

#include <stddef.h>
#include <stdint.h>

class idCVar;
class idImage;
class D3ParallelWorkerPool;
struct SDL_Window;
struct ImDrawData;
struct renderView_s;
typedef struct QrInstance_T *QrInstance;

constexpr uint32_t QrayBackend_kDrawViewCommandId = 1u;
constexpr uint32_t QrayBackend_kCopyRenderCommandId = 3u;
constexpr uint32_t QrayBackend_kSwapBuffersCommandId = 4u;

// Picks the last eligible primary 3D RC_DRAW_VIEW in a command segment (before
// RC_SWAP_BUFFERS), or -1. d3xp portalSky maps emit an auxiliary portalView followed by
// RC_COPY_RENDER and the primary player view; selecting only the last primary 3D view
// prevents duplicate per-frame uploads.
inline int QrayBackend_SelectPrimaryWorldViewIndex(const uint32_t *commandIds,
                                                   const uint8_t *eligiblePrimary3D,
                                                   size_t commandCount)
{
    if (!commandIds || !eligiblePrimary3D)
    {
        return -1;
    }
    for (size_t i = commandCount; i > 0; --i)
    {
        const size_t idx = i - 1u;
        if (commandIds[idx] == QrayBackend_kDrawViewCommandId && eligiblePrimary3D[idx])
        {
            return static_cast<int>(idx);
        }
    }
    return -1;
}

extern idCVar r_backend;

// Latched backend selector initialized in R_InitOpenGL() from r_backend ("qray" default vs "opengl").
#ifdef D3_QUAKERAY
bool R_UseQuakeRay(void);
#else
inline bool R_UseQuakeRay(void)
{
    return false;
}
#endif
void QrayBackend_LatchFromCvar(void);

// Implemented in sys/linux/main.cpp and sys/glimp.cpp
const char *Sys_GetQrayExeDir(void);
SDL_Window *Sys_GetQraySdlWindow(void);

// Core QuakeRay instance lifecycle (called before GLimp_Shutdown on teardown / vid_restart).
bool QrayBackend_Init(void);
void QrayBackend_Shutdown(void);
bool QrayBackend_IsInitialized(void);
QrInstance QrayBackend_GetInstance(void);
void QrayBackend_QueryMenuCapabilities(bool *hasFsr4, bool *hasFsr3, bool *hasDlss,
                                       bool *hasFgFsr4, bool *hasFgFsr3);
uint32_t QrayBackend_GetWhiteMaterial(void);
D3ParallelWorkerPool &QrayBackend_GetUploadWorkerPool(void);
void QrayBackend_ClearViewPose(void);
void QrayBackend_SetSmokeWindDirection(const float dir[3]);
void QrayBackend_GetSmokeWindDirection(float outDir[3]);
void QrayBackend_SetScreenEffects(float damageIntensity, float chromaticAberration,
                                  float tintIntensity, const float tintColor[3],
                                  float suitIntensity, float waveIntensity);
void QrayBackend_PrewarmCommonUiMaterials(void);

// Backend render command execution replacement for RB_ExecuteBackEndCommands.
void QrayBackend_ExecuteBackEndCommands(const void *cmds);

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
