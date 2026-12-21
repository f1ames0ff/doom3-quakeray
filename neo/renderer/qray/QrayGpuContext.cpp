#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/tr_local.h"
#include "renderer/Image.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayGpuContext.h"
#include "renderer/qray/QrayGpuContextCore.h"

#include <qray/gpu_context.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

idCVar r_qrayGpuDevice("r_qrayGpuDevice", "", CVAR_RENDERER | CVAR_ARCHIVE,
                       "Optional Vulkan physical device name filter (substring, empty = any valid RT GPU)");
idCVar r_qrayGpuMinFramesInFlight("r_qrayGpuMinFramesInFlight", "2",
                                  CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
                                  "Minimum frames in flight requested from the shared GPU context (clamped to SDK maximum)",
                                  1, 4);
idCVar r_qrayGpuDedicatedCompute("r_qrayGpuDedicatedCompute", "0",
                                 CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                                 "Require a dedicated non-graphics compute queue family (falls back if unavailable)");
idCVar r_qrayGpuDedicatedTransfer("r_qrayGpuDedicatedTransfer", "0",
                                  CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                                  "Require a dedicated non-graphics/non-compute transfer queue family (falls back if unavailable)");
idCVar r_qrayGpuFrameHooks("r_qrayGpuFrameHooks", "0",
                           CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
                           "GPU frame hook mode: 0=auto on-demand (preserves parallel RT recording), 1=always active",
                           0, 1);

namespace
{

d3gpu::D3SharedGpuContextController g_controller;
bool g_available = false;
bool g_fellBackDedicatedQueues = false;
uint32_t g_contractVersion = 0;
uint32_t g_minVulkanApiVersion = VK_API_VERSION_1_3;
uint32_t g_maxFramesInFlightLimit = 0;
uint32_t g_maxQueuesPerFamily = 0;
char g_rendererString[320] = {};
char g_versionString[128] = {};
char g_extensionsString[256] = {};

void PopulateStaticStrings(void)
{
    const qray::QrayGpuContext &ctx = g_controller.GetContext();
    const VkPhysicalDeviceProperties &props = ctx.nativeVulkan.properties;
    const std::string apiStr = d3gpu::FormatVulkanApiVersion(ctx.capabilities.vulkanApiVersion);

    std::snprintf(g_rendererString, sizeof(g_rendererString), "%s (%s, Vulkan %s)",
                  props.deviceName[0] != '\0' ? props.deviceName : "Unknown GPU",
                  d3gpu::ResolveVulkanVendorName(props.vendorID), apiStr.c_str());
    std::snprintf(g_versionString, sizeof(g_versionString), "%s (Vulkan %s, GPU contract %u.%u)",
                  QR_SDK_VERSION, apiStr.c_str(),
                  (g_contractVersion >> 16) & 0xFFFFu, g_contractVersion & 0xFFFFu);
    std::snprintf(g_extensionsString, sizeof(g_extensionsString),
                  "SharedNVRHI=%u NativeVulkan=%u TimelineSemaphore=%u AdditionalQueues=%u",
                  (ctx.capabilities.flags & qray::QRAY_GPU_CAP_SHARED_NVRHI_DEVICE) ? 1u : 0u,
                  (ctx.capabilities.flags & qray::QRAY_GPU_CAP_NATIVE_VULKAN) ? 1u : 0u,
                  (ctx.capabilities.flags & qray::QRAY_GPU_CAP_TIMELINE_SEMAPHORE) ? 1u : 0u,
                  (ctx.capabilities.flags & qray::QRAY_GPU_CAP_ADDITIONAL_QUEUES) ? 1u : 0u);
}

void ServeCaptureSink(const d3gpu::D3CaptureRequest &request, const std::vector<uint8_t> &rgba)
{
    if (!globalImages || request.imageName.empty() || request.width == 0u || request.height == 0u)
    {
        return;
    }
    const size_t expected = static_cast<size_t>(request.width) * static_cast<size_t>(request.height) * 4u;
    if (rgba.size() != expected)
    {
        return;
    }
    idImage *img = globalImages->GetImage(request.imageName.c_str());
    if (!img)
    {
        return;
    }
    QrayBackend_CreateOrUpdateImage(img, rgba.data(),
                                    static_cast<int>(request.width),
                                    static_cast<int>(request.height),
                                    true);
}

bool LoadGpuContractInfo(void)
{
    const qray::QrayGpuContractInfo *contractInfo = nullptr;
    std::string compatError;
    if (!d3gpu::CheckD3GpuContractCompatibility(&contractInfo, compatError))
    {
        if (common)
        {
            common->Warning("QuakeRay GPU context compatibility error: %s\n", compatError.c_str());
        }
        return false;
    }
    g_contractVersion = contractInfo->contractVersion;
    g_minVulkanApiVersion = contractInfo->minimumVulkanApiVersion;
    g_maxFramesInFlightLimit = contractInfo->maximumFramesInFlight;
    g_maxQueuesPerFamily = contractInfo->maximumQueuesPerFamily;
    return true;
}

d3gpu::D3GpuRequirementsConfig BuildRequirementsConfigFromCvars(void)
{
    d3gpu::D3GpuRequirementsConfig cfg;
    cfg.minFramesInFlight = static_cast<uint32_t>(std::max(1, r_qrayGpuMinFramesInFlight.GetInteger()));
    cfg.requireDedicatedCompute = r_qrayGpuDedicatedCompute.GetBool();
    cfg.requireDedicatedTransfer = r_qrayGpuDedicatedTransfer.GetBool();
    cfg.preferredDeviceSubstring = r_qrayGpuDevice.GetString();
    return cfg;
}

bool AcquireValidatedGpuContext(QrInstance instance, qray::QrayGpuContext &gpuContext)
{
    std::string contextError;
    if (d3gpu::AcquireAndValidateD3GpuContext(instance, gpuContext, contextError))
    {
        return true;
    }
    if (common)
    {
        common->Warning("QuakeRay GPU context: %s\n", contextError.c_str());
    }
    return false;
}

void LogGpuContextReady(const qray::QrayGpuContext &gpuContext)
{
    if (!common)
    {
        return;
    }
    const d3gpu::D3GpuMemorySummary mem =
        d3gpu::SummarizeD3GpuMemory(gpuContext.nativeVulkan.memoryProperties);
    common->Printf("QuakeRay GPU context ready: %s (Vulkan %s, contract %u.%u, framesInFlight=%u, queues G/C/T=%u/%u/%u, VRAM=%s)\n",
                   gpuContext.nativeVulkan.properties.deviceName,
                   d3gpu::FormatVulkanApiVersion(gpuContext.capabilities.vulkanApiVersion).c_str(),
                   (g_contractVersion >> 16) & 0xFFFFu, g_contractVersion & 0xFFFFu,
                   gpuContext.capabilities.framesInFlight,
                   gpuContext.capabilities.graphicsQueueCount,
                   gpuContext.capabilities.computeQueueCount,
                   gpuContext.capabilities.transferQueueCount,
                   d3gpu::FormatBytesCompact(mem.deviceLocalBytes).c_str());
}

} // namespace

QrResult QrayGpuContext_CreateInstanceAndInit(const QrInstanceCreateInfo &info, QrInstance *outInstance)
{
    if (!outInstance)
    {
        return QR_WRONG_ARGUMENT;
    }
    *outInstance = nullptr;

    if (g_available)
    {
        QrayGpuContext_Shutdown(nullptr);
    }
    if (!LoadGpuContractInfo())
    {
        return QR_FEATURE_UNAVAILABLE;
    }

    std::string diagnostic;
    bool fellBackDedicated = false;
    const QrResult createRes = d3gpu::CreateD3InstanceWithGpuRequirements(
        info, BuildRequirementsConfigFromCvars(), outInstance, &fellBackDedicated, diagnostic);
    if (createRes != QR_SUCCESS || *outInstance == nullptr)
    {
        if (common)
        {
            common->Warning("QuakeRay GPU context: %s\n", diagnostic.c_str());
        }
        *outInstance = nullptr;
        return createRes != QR_SUCCESS ? createRes : QR_GRAPHICS_API_ERROR;
    }

    if (fellBackDedicated && common)
    {
        common->Printf("QuakeRay GPU context: dedicated queue family requirement unavailable, retried with shared queue families\n");
    }

    qray::QrayGpuContext gpuContext = {};
    if (!AcquireValidatedGpuContext(*outInstance, gpuContext))
    {
        qrDestroyInstance(*outInstance);
        *outInstance = nullptr;
        return QR_GRAPHICS_API_ERROR;
    }

    std::string controllerError;
    if (!g_controller.Init(gpuContext, true, controllerError))
    {
        if (common)
        {
            common->Warning("QuakeRay GPU context controller init failed: %s\n", controllerError.c_str());
        }
        qray::qrSetGpuFrameHooks(*outInstance, nullptr);
        qrDestroyInstance(*outInstance);
        *outInstance = nullptr;
        return QR_GRAPHICS_API_ERROR;
    }

    g_available = true;
    g_fellBackDedicatedQueues = fellBackDedicated;
    PopulateStaticStrings();
    LogGpuContextReady(gpuContext);
    return QR_SUCCESS;
}

void QrayGpuContext_Shutdown(QrInstance instance)
{
    g_controller.Shutdown(instance);
    g_available = false;
    g_fellBackDedicatedQueues = false;
}

void QrayGpuContext_PopulateGlConfig(void)
{
    if (!g_available)
    {
        return;
    }
    PopulateStaticStrings();
    const qray::QrayGpuContext &ctx = g_controller.GetContext();
    const VkPhysicalDeviceProperties &props = ctx.nativeVulkan.properties;

    glConfig.vendor_string = d3gpu::ResolveVulkanVendorName(props.vendorID);
    glConfig.renderer_string = g_rendererString;
    glConfig.version_string = g_versionString;
    glConfig.extensions_string = g_extensionsString;

    const uint32_t maxDim = props.limits.maxImageDimension2D > 0u
                                ? std::min<uint32_t>(props.limits.maxImageDimension2D, 16384u)
                                : 4096u;
    glConfig.maxTextureSize = static_cast<int>(maxDim);
}

void QrayGpuContext_PrepareForCommandBatch(QrInstance instance, bool frameActive, bool batchHasCopyRender)
{
    if (!g_available)
    {
        return;
    }
    const bool forceAlwaysOn = r_qrayGpuFrameHooks.GetInteger() > 0;
    g_controller.PrepareForCommandBatch(instance, frameActive, batchHasCopyRender, forceAlwaysOn, true);
}

void QrayGpuContext_QueueCopyRender(const char *imageName, int width, int height)
{
    if (!g_available || !imageName || imageName[0] == '\0' || width <= 0 || height <= 0)
    {
        return;
    }
    g_controller.QueueCopyRender(imageName,
                                 static_cast<uint32_t>(width),
                                 static_cast<uint32_t>(height));
}

void QrayGpuContext_DrainCompletedCaptures(void)
{
    if (!g_available)
    {
        return;
    }
    // Only drain captures whose slot fence was already retired in BeforeRenderer.
    // Never block or wait on NVRHI queues in the normal frame path.
    g_controller.DrainCompletedCaptures(&ServeCaptureSink, false);
}

void QrayGpuContext_SyncHooksAfterFrame(QrInstance instance)
{
    if (!g_available)
    {
        return;
    }
    const bool forceAlwaysOn = r_qrayGpuFrameHooks.GetInteger() > 0;
    g_controller.SyncFrameHooksAfterFrame(instance, forceAlwaysOn);
}

void QrayGpuContext_PrintSummary(void)
{
    if (!common)
    {
        return;
    }
    if (!g_available || !g_controller.IsInitialized())
    {
        common->Printf("  GPU context: unavailable (r_backend may be opengl or init failed)\n");
        return;
    }

    const qray::QrayGpuContext &ctx = g_controller.GetContext();
    const qray::QrayGpuCapabilities &cap = ctx.capabilities;
    const qray::QrayNativeVulkanInfo &native = ctx.nativeVulkan;
    const d3gpu::D3GpuMemorySummary mem = d3gpu::SummarizeD3GpuMemory(native.memoryProperties);
    const uint64_t capsFlags = cap.flags;

    common->Printf("  GPU context: contract=%u.%u (maxFramesInFlight=%u, maxQueuesPerFamily=%u, minApi=%s) hooks=%s mode=%d fellBackDedicated=%d\n",
                   (g_contractVersion >> 16) & 0xFFFFu, g_contractVersion & 0xFFFFu,
                   g_maxFramesInFlightLimit, g_maxQueuesPerFamily,
                   d3gpu::FormatVulkanApiVersion(g_minVulkanApiVersion).c_str(),
                   g_controller.IsHooked() ? "active" : "idle",
                   r_qrayGpuFrameHooks.GetInteger(),
                   g_fellBackDedicatedQueues ? 1 : 0);
    common->Printf("  GPU device: %s [%s vendor=0x%04x] api=%s driver=0x%x caps=[sharedNvrhi=%d nativeVk=%d timelineSem=%d extraQueues=%d] framesInFlight=%u\n",
                   native.properties.deviceName,
                   d3gpu::ResolveVulkanVendorName(native.properties.vendorID),
                   static_cast<unsigned>(native.properties.vendorID),
                   d3gpu::FormatVulkanApiVersion(cap.vulkanApiVersion).c_str(),
                   static_cast<unsigned>(native.properties.driverVersion),
                   (capsFlags & qray::QRAY_GPU_CAP_SHARED_NVRHI_DEVICE) ? 1 : 0,
                   (capsFlags & qray::QRAY_GPU_CAP_NATIVE_VULKAN) ? 1 : 0,
                   (capsFlags & qray::QRAY_GPU_CAP_TIMELINE_SEMAPHORE) ? 1 : 0,
                   (capsFlags & qray::QRAY_GPU_CAP_ADDITIONAL_QUEUES) ? 1 : 0,
                   cap.framesInFlight);
    common->Printf("  GPU queues: graphics(family=%u idx=%u count=%u) compute(family=%u idx=%u count=%u) transfer(family=%u idx=%u count=%u)\n",
                   native.graphicsQueueFamily, native.graphicsQueueIndex, native.graphicsQueueCount,
                   native.computeQueueFamily, native.computeQueueIndex, native.computeQueueCount,
                   native.transferQueueFamily, native.transferQueueIndex, native.transferQueueCount);
    common->Printf("  GPU memory: deviceLocal=%s (%u heaps) hostVisible=%s (%u heaps) types=%u\n",
                   d3gpu::FormatBytesCompact(mem.deviceLocalBytes).c_str(), mem.deviceLocalHeapCount,
                   d3gpu::FormatBytesCompact(mem.hostVisibleBytes).c_str(), mem.hostVisibleHeapCount,
                   mem.memoryTypeCount);
    common->Printf("  GPU frame hooks: beforeRenderer=%llu beforePresent=%llu nullOutputColor=%llu capturesRecorded=%llu capturesDrained=%llu rejectedSyncs=%llu\n",
                   static_cast<unsigned long long>(g_controller.BeforeRendererCalls()),
                   static_cast<unsigned long long>(g_controller.BeforePresentCalls()),
                   static_cast<unsigned long long>(g_controller.NullOutputColorCalls()),
                   static_cast<unsigned long long>(g_controller.CaptureRecordedCount()),
                   static_cast<unsigned long long>(g_controller.CaptureDrainedCount()),
                   static_cast<unsigned long long>(g_controller.HookSyncRejectCount()));
}

bool QrayGpuContext_IsAvailable(void)
{
    return g_available && g_controller.IsInitialized();
}
