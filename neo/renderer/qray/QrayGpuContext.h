#ifndef __QRAY_GPU_CONTEXT_H__
#define __QRAY_GPU_CONTEXT_H__

#include <qray/qray.h>
#include <stdint.h>

// Engine-side owner of the shared QuakeRay GPU context contract (docs/gpu-context.md).
// Declared with C++98-compatible types so RenderSystem_init.cpp and Image_load.cpp can include it.

// Creates the single SDK-owned QrInstance through qray::qrCreateInstanceWithGpuRequirements,
// retrieves and validates the shared context via qray::qrGetGpuContext, and prepares host
// NVRHI resources and frame-hook state.
QrResult QrayGpuContext_CreateInstanceAndInit(const QrInstanceCreateInfo &info, QrInstance *outInstance);

// Releases host-created NVRHI resources, removes GPU frame hooks and invalidates the borrowed
// QrayGpuContext. Must be called before qrDestroyInstance.
void QrayGpuContext_Shutdown(QrInstance instance);

// Populates glConfig vendor/renderer/version/maxTextureSize from the real Vulkan properties.
void QrayGpuContext_PopulateGlConfig(void);

// Synchronizes frame hook installation before qrStartFrame (must be called outside an active frame).
void QrayGpuContext_PrepareForCommandBatch(QrInstance instance, bool frameActive, bool batchHasCopyRender);

// Queues an RC_COPY_RENDER / idImage::CopyFramebuffer target capture through the shared context.
void QrayGpuContext_QueueCopyRender(const char *imageName, int width, int height);

// Drains completed host NVRHI staging captures into idImage pixels after qrDrawFrame returns.
void QrayGpuContext_DrainCompletedCaptures(void);

// Removes or retains GPU frame hooks after a frame ends (auto mode preserves parallel RT recording).
void QrayGpuContext_SyncHooksAfterFrame(QrInstance instance);

// Prints acquired GPU context telemetry (called by qray_gpu_info, qray_stats and gfxInfo).
void QrayGpuContext_PrintSummary(void);

// Returns true if the shared GPU context is currently acquired and valid.
bool QrayGpuContext_IsAvailable(void);

#endif // __QRAY_GPU_CONTEXT_H__
