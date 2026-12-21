#include "QrayGpuContextCore.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace d3gpu
{

namespace
{

bool ContainsIgnoreCaseAscii(const char *haystack, const std::string &needle)
{
    if (!haystack || needle.empty())
    {
        return true;
    }
    const size_t hayLen = std::strlen(haystack);
    const size_t needleLen = needle.size();
    if (needleLen > hayLen)
    {
        return false;
    }
    for (size_t i = 0; i + needleLen <= hayLen; ++i)
    {
        bool match = true;
        for (size_t j = 0; j < needleLen; ++j)
        {
            const unsigned char hc = static_cast<unsigned char>(haystack[i + j]);
            const unsigned char nc = static_cast<unsigned char>(needle[j]);
            if (std::tolower(hc) != std::tolower(nc))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            return true;
        }
    }
    return false;
}

uint32_t ReadU32Unaligned(const uint8_t *p)
{
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint16_t ReadU16Unaligned(const uint8_t *p)
{
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

float ReadF32Unaligned(const uint8_t *p)
{
    float v = 0.0f;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

float DecodeHalfFloat(uint16_t h)
{
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    const float signScale = (h & 0x8000u) != 0 ? -1.0f : 1.0f;
    if (exp == 0u)
    {
        return mant == 0u ? 0.0f : signScale * std::ldexp(float(mant), -24);
    }
    if (exp == 31u)
    {
        return 0.0f;
    }
    return signScale * std::ldexp(float(mant | 0x0400u), int(exp) - 25);
}

float DecodeUnsignedFloat(uint32_t bits, uint32_t mantissaBits)
{
    const uint32_t exp = (bits >> mantissaBits) & 0x1Fu;
    const uint32_t mant = bits & ((1u << mantissaBits) - 1u);
    if (exp == 0u)
    {
        if (mant == 0u)
        {
            return 0.0f;
        }
        return std::ldexp(float(mant), 1 - 15 - int(mantissaBits));
    }
    if (exp == 31u)
    {
        return 0.0f;
    }
    return std::ldexp(float(mant | (1u << mantissaBits)), int(exp) - 15 - int(mantissaBits));
}

void DecodeR11G11B10Channels(uint32_t packed, float &r, float &g, float &b)
{
    r = DecodeUnsignedFloat(packed & 0x7FFu, 6u);
    g = DecodeUnsignedFloat((packed >> 11) & 0x7FFu, 6u);
    b = DecodeUnsignedFloat((packed >> 22) & 0x3FFu, 5u);
}

float PqToLinearNits(float v)
{
    constexpr float kM1 = 2610.0f / 16384.0f;
    constexpr float kM2 = 2523.0f / 32.0f;
    constexpr float kC1 = 3424.0f / 4096.0f;
    constexpr float kC2 = 2413.0f / 128.0f;
    constexpr float kC3 = 2392.0f / 128.0f;
    const float p = std::pow(std::clamp(v, 0.0f, 1.0f), 1.0f / kM2);
    const float num = std::max(p - kC1, 0.0f);
    const float den = std::max(kC2 - kC3 * p, 1e-6f);
    return 10000.0f * std::pow(num / den, 1.0f / kM1);
}

uint8_t LinearToSrgbByte(float c)
{
    const float x = std::clamp(c, 0.0f, 1.0f);
    const float s = (x <= 0.0031308f) ? (x * 12.92f) : (1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::clamp(s * 255.0f + 0.5f, 0.0f, 255.0f));
}

uint8_t ClampByte(float v)
{
    if (!std::isfinite(v) || v <= 0.0f)
    {
        return 0u;
    }
    if (v >= 1.0f)
    {
        return 255u;
    }
    return static_cast<uint8_t>(std::lround(v * 255.0f));
}

void StoreCompressedHdrPixelSrgb8(float r, float g, float b, float a, uint8_t *dst)
{
    r = (std::isfinite(r) && r > 0.0f) ? r : 0.0f;
    g = (std::isfinite(g) && g > 0.0f) ? g : 0.0f;
    b = (std::isfinite(b) && b > 0.0f) ? b : 0.0f;
    const float peak = std::max({ r, g, b });
    const float scale = peak > 0.8f ? (0.8f + (peak - 0.8f) / (1.0f + (peak - 0.8f))) / peak : 1.0f;
    dst[0] = LinearToSrgbByte(r * scale);
    dst[1] = LinearToSrgbByte(g * scale);
    dst[2] = LinearToSrgbByte(b * scale);
    dst[3] = ClampByte(std::isfinite(a) ? a : 1.0f);
}

size_t NvrhiFormatBytesPerPixel(nvrhi::Format format)
{
    switch (format)
    {
    case nvrhi::Format::RGBA16_FLOAT:
        return 8u;
    case nvrhi::Format::RGBA32_FLOAT:
        return 16u;
    case nvrhi::Format::RGBA16_UNORM:
    case nvrhi::Format::RGBA16_SNORM:
        return 8u;
    case nvrhi::Format::RGBA8_UNORM:
    case nvrhi::Format::RGBA8_SNORM:
    case nvrhi::Format::BGRA8_UNORM:
    case nvrhi::Format::BGRX8_UNORM:
    case nvrhi::Format::SRGBA8_UNORM:
    case nvrhi::Format::SBGRA8_UNORM:
    case nvrhi::Format::SBGRX8_UNORM:
    case nvrhi::Format::R10G10B10A2_UNORM:
    case nvrhi::Format::R11G11B10_FLOAT:
        return 4u;
    default:
        return 0u;
    }
}

const char *DescribeCreateErrorHint(QrResult res) noexcept
{
    switch (res)
    {
    case QR_GRAPHICS_API_ERROR:
        return " (required Vulkan instance extension or graphics API initialization failed)";
    case QR_CANT_FIND_PHYSICAL_DEVICE:
        return " (no physical GPU matched API 1.3+/extensions/formats/queues/host validation requirements)";
    case QR_FEATURE_UNAVAILABLE:
        return " (required NVRHI feature is unavailable on the selected device)";
    case QR_WRONG_ARGUMENT:
        return " (invalid instance or GPU requirements argument)";
    default:
        return "";
    }
}

QrResult TryCreateWithRelaxedQueues(const QrInstanceCreateInfo &instanceInfo,
                                    const D3GpuRequirementsConfig &cfg,
                                    const qray::QrayGpuContractInfo &contractInfo,
                                    QrInstance *outInstance,
                                    bool &outFellBack)
{
    D3GpuRequirementsConfig relaxed = cfg;
    relaxed.requireDedicatedCompute = false;
    relaxed.requireDedicatedTransfer = false;
    D3GpuRequirementsStorage relaxedStorage;
    std::string relaxedError;
    if (!BuildD3GpuRequirements(relaxed, contractInfo, relaxedStorage, nullptr, relaxedError))
    {
        return QR_WRONG_ARGUMENT;
    }
    const QrResult res = qray::qrCreateInstanceWithGpuRequirements(
        &instanceInfo, &relaxedStorage.descriptor, outInstance);
    outFellBack = (res == QR_SUCCESS);
    return res;
}

} // namespace

bool CheckD3GpuContractCompatibility(const qray::QrayGpuContractInfo **outInfo,
                                     std::string &outError)
{
    outError.clear();
    const qray::QrayGpuContractInfo *info = qray::qrayGetGpuContractInfo();
    const uint32_t runtimeVersion = qray::qrayGetGpuContextContractVersion();
    if (info == nullptr)
    {
        outError = "qrayGetGpuContractInfo() returned null";
        return false;
    }
    if (info->header.size < sizeof(qray::QrayGpuContractInfo))
    {
        outError = "QrayGpuContractInfo header size is too small";
        return false;
    }
    if ((runtimeVersion >> 16) != qray::kGpuContextContractMajor)
    {
        outError = "qrayGetGpuContextContractVersion() major version mismatch";
        return false;
    }
    if ((info->header.version >> 16) != qray::kGpuContextContractMajor ||
        (info->contractVersion >> 16) != qray::kGpuContextContractMajor)
    {
        outError = "QrayGpuContractInfo major version mismatch";
        return false;
    }
    if (info->header.version != runtimeVersion || info->contractVersion != runtimeVersion)
    {
        outError = "QrayGpuContractInfo version disagrees with qrayGetGpuContextContractVersion()";
        return false;
    }
    if (info->minimumVulkanApiVersion < VK_API_VERSION_1_3)
    {
        outError = "QrayGpuContractInfo minimumVulkanApiVersion is below VK_API_VERSION_1_3";
        return false;
    }
    if (info->maximumFramesInFlight == 0)
    {
        outError = "QrayGpuContractInfo maximumFramesInFlight is 0";
        return false;
    }
    if (info->requiredGraphicsQueues == 0)
    {
        outError = "QrayGpuContractInfo requiredGraphicsQueues is 0";
        return false;
    }
    if (info->maximumQueuesPerFamily < info->requiredGraphicsQueues)
    {
        outError = "QrayGpuContractInfo maximumQueuesPerFamily is below requiredGraphicsQueues";
        return false;
    }

    if (outInfo != nullptr)
    {
        *outInfo = info;
    }
    return true;
}

bool BuildD3GpuRequirements(const D3GpuRequirementsConfig &cfg,
                            const qray::QrayGpuContractInfo &contractInfo,
                            D3GpuRequirementsStorage &outStorage,
                            qray::QrayContractDiagnostic *outDiag,
                            std::string &outError)
{
    outError.clear();
    outStorage = D3GpuRequirementsStorage{};

    const uint32_t maxFrames = std::max(1u, contractInfo.maximumFramesInFlight);
    const uint32_t minFrames = cfg.minFramesInFlight == 0u
                                   ? maxFrames
                                   : std::clamp(cfg.minFramesInFlight, 1u, maxFrames);
    const uint32_t maxQueuesPerFamily = std::max(1u, contractInfo.maximumQueuesPerFamily);
    const uint32_t baseRequiredGraphics = std::max(1u, contractInfo.requiredGraphicsQueues);

    D3GpuRequirementsConfig active = cfg;
    active.minFramesInFlight = minFrames;
    active.extraGraphicsQueues = std::min(active.extraGraphicsQueues, maxQueuesPerFamily - 1u);
    active.extraComputeQueues = std::min(active.extraComputeQueues, maxQueuesPerFamily - 1u);
    active.extraTransferQueues = std::min(active.extraTransferQueues, maxQueuesPerFamily - 1u);
    outStorage.activeConfig = active;
    outStorage.customFeatureChainCallback = active.customFeatureChainCallback;
    outStorage.customFeatureChainUserData = active.customFeatureChainUserData;

    outStorage.instanceExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#if defined(QR_USE_SURFACE_XLIB)
#if defined(VK_KHR_XLIB_SURFACE_EXTENSION_NAME)
    outStorage.instanceExtensions.push_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
#else
    outStorage.instanceExtensions.push_back("VK_KHR_xlib_surface");
#endif
#elif defined(QR_USE_SURFACE_WIN32)
#if defined(VK_KHR_WIN32_SURFACE_EXTENSION_NAME)
    outStorage.instanceExtensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#else
    outStorage.instanceExtensions.push_back("VK_KHR_win32_surface");
#endif
#endif

    outStorage.deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

    outStorage.nvrhiFeatures = {
        nvrhi::Feature::RayTracingAccelStruct,
        nvrhi::Feature::RayTracingPipeline,
        nvrhi::Feature::RayQuery,
        nvrhi::Feature::ComputeQueue,
        nvrhi::Feature::CopyQueue,
    };

    auto makeFormatRequirement = [](VkFormat fmt) {
        qray::QrayGpuFormatRequirement req = {};
        req.format = fmt;
        req.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        req.tiling = VK_IMAGE_TILING_OPTIMAL;
        req.imageFlags = 0;
        req.samples = VK_SAMPLE_COUNT_1_BIT;
        req.requiredFormatFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        return req;
    };
    outStorage.formats.push_back(makeFormatRequirement(VK_FORMAT_R8G8B8A8_UNORM));
    outStorage.formats.push_back(makeFormatRequirement(VK_FORMAT_R16G16B16A16_SFLOAT));

    qray::QrayGpuRequirements &req = outStorage.descriptor;
    req = {};
    req.header = { sizeof(qray::QrayGpuRequirements), qray::kGpuContextContractVersion };
    req.minVulkanApiVersion = std::max<uint32_t>(VK_API_VERSION_1_3, contractInfo.minimumVulkanApiVersion);
    req.minimumFramesInFlight = minFrames;
    req.requiredInstanceExtensions = {
        outStorage.instanceExtensions.data(),
        static_cast<uint32_t>(outStorage.instanceExtensions.size()),
    };
    req.requiredDeviceExtensions = {
        outStorage.deviceExtensions.data(),
        static_cast<uint32_t>(outStorage.deviceExtensions.size()),
    };
    req.requiredNvrhiFeatures = {
        outStorage.nvrhiFeatures.data(),
        static_cast<uint32_t>(outStorage.nvrhiFeatures.size()),
    };
    req.requiredFormats = {
        outStorage.formats.data(),
        static_cast<uint32_t>(outStorage.formats.size()),
    };

    req.queues = {};
    const uint32_t requestedGraphics = std::max(baseRequiredGraphics, 1u + active.extraGraphicsQueues);
    req.queues.graphicsQueueCount = std::clamp(requestedGraphics, 1u, maxQueuesPerFamily);
    req.queues.computeQueueCount = std::clamp(1u + active.extraComputeQueues, 1u, maxQueuesPerFamily);
    req.queues.transferQueueCount = std::clamp(1u + active.extraTransferQueues, 1u, maxQueuesPerFamily);
    req.queues.flags = 0;
    if (active.requireDedicatedCompute)
    {
        req.queues.flags |= qray::QRAY_GPU_QUEUE_REQUIRE_DEDICATED_COMPUTE;
    }
    if (active.requireDedicatedTransfer)
    {
        req.queues.flags |= qray::QRAY_GPU_QUEUE_REQUIRE_DEDICATED_TRANSFER;
    }
    req.queues.reserved = 0;

    req.preferredPhysicalDevice = active.preferredPhysicalDevice;
    req.pfnValidateDevice = &D3ValidatePhysicalDeviceCallback;
    req.pfnGetVulkanFeatureChain = &D3GetVulkanFeatureChainCallback;
    req.pUserData = &outStorage;

    qray::QrayContractDiagnostic localDiag = {};
    const QrResult validateRes = qray::qrayValidateGpuRequirements(
        &req, outDiag != nullptr ? outDiag : &localDiag);
    if (validateRes != QR_SUCCESS)
    {
        char buf[160] = {};
        std::snprintf(buf, sizeof(buf),
                      "qrayValidateGpuRequirements failed: %s (code=%u index=%u)",
                      qrGetResultDescription(validateRes),
                      static_cast<unsigned>(localDiag.code),
                      static_cast<unsigned>(localDiag.index));
        outError = buf;
        return false;
    }

    return true;
}

bool ValidateD3PhysicalDeviceProperties(const VkPhysicalDeviceProperties &props,
                                        const D3GpuRequirementsConfig &cfg,
                                        uint32_t minApiVersion,
                                        std::string *outReason)
{
    const uint32_t requiredApi = std::max<uint32_t>(VK_API_VERSION_1_3, minApiVersion);
    if (props.apiVersion < requiredApi)
    {
        if (outReason)
        {
            *outReason = "Vulkan API version below required minimum";
        }
        return false;
    }
    if (cfg.minMaxImageDimension2D > 0u && props.limits.maxImageDimension2D < cfg.minMaxImageDimension2D)
    {
        if (outReason)
        {
            *outReason = "maxImageDimension2D below required minimum";
        }
        return false;
    }
    if (cfg.minMaxStorageBufferRange > 0ull && props.limits.maxStorageBufferRange < cfg.minMaxStorageBufferRange)
    {
        if (outReason)
        {
            *outReason = "maxStorageBufferRange below required minimum";
        }
        return false;
    }
    if (!cfg.preferredDeviceSubstring.empty() &&
        !ContainsIgnoreCaseAscii(props.deviceName, cfg.preferredDeviceSubstring))
    {
        if (outReason)
        {
            *outReason = "deviceName does not match r_qrayGpuDevice filter";
        }
        return false;
    }
    return true;
}

QrResult QRCONV D3ValidatePhysicalDeviceCallback(VkPhysicalDevice device, void *pUserData)
{
    if (device == VK_NULL_HANDLE || pUserData == nullptr)
    {
        return QR_WRONG_ARGUMENT;
    }

    const auto *storage = static_cast<const D3GpuRequirementsStorage *>(pUserData);
    VkPhysicalDeviceProperties props = {};
    vkGetPhysicalDeviceProperties(device, &props);

    return ValidateD3PhysicalDeviceProperties(
               props,
               storage->activeConfig,
               storage->descriptor.minVulkanApiVersion,
               nullptr)
               ? QR_SUCCESS
               : QR_FEATURE_UNAVAILABLE;
}

QrResult QRCONV D3GetVulkanFeatureChainCallback(VkPhysicalDevice device,
                                               VkBaseOutStructure **ppChain,
                                               void *pUserData)
{
    if (ppChain == nullptr)
    {
        return QR_WRONG_ARGUMENT;
    }
    *ppChain = nullptr;

    if (pUserData == nullptr)
    {
        return QR_WRONG_ARGUMENT;
    }

    auto *storage = static_cast<D3GpuRequirementsStorage *>(pUserData);
    if (storage->customFeatureChainCallback != nullptr)
    {
        VkBaseOutStructure *customChain = nullptr;
        const QrResult customResult =
            storage->customFeatureChainCallback(device, &customChain,
                                                storage->customFeatureChainUserData);
        if (customResult != QR_SUCCESS)
        {
            *ppChain = nullptr;
            return customResult;
        }
        *ppChain = customChain;
    }

    return QR_SUCCESS;
}

QrResult CreateD3InstanceWithGpuRequirements(const QrInstanceCreateInfo &instanceInfo,
                                             const D3GpuRequirementsConfig &cfg,
                                             QrInstance *outInstance,
                                             bool *outFellBackFromDedicatedQueues,
                                             std::string &outDiagnostic)
{
    outDiagnostic.clear();
    if (outFellBackFromDedicatedQueues != nullptr)
    {
        *outFellBackFromDedicatedQueues = false;
    }
    if (outInstance == nullptr)
    {
        outDiagnostic = "null output QrInstance pointer";
        return QR_WRONG_ARGUMENT;
    }
    *outInstance = nullptr;

    const qray::QrayGpuContractInfo *contractInfo = nullptr;
    if (!CheckD3GpuContractCompatibility(&contractInfo, outDiagnostic))
    {
        return QR_FEATURE_UNAVAILABLE;
    }

    D3GpuRequirementsStorage storage;
    if (!BuildD3GpuRequirements(cfg, *contractInfo, storage, nullptr, outDiagnostic))
    {
        return QR_WRONG_ARGUMENT;
    }

    QrResult createRes = qray::qrCreateInstanceWithGpuRequirements(
        &instanceInfo, &storage.descriptor, outInstance);
    bool fellBackDedicated = false;
    if (createRes == QR_CANT_FIND_PHYSICAL_DEVICE &&
        (storage.activeConfig.requireDedicatedCompute || storage.activeConfig.requireDedicatedTransfer))
    {
        createRes = TryCreateWithRelaxedQueues(
            instanceInfo, cfg, *contractInfo, outInstance, fellBackDedicated);
    }

    if (createRes != QR_SUCCESS)
    {
        char buf[384] = {};
        std::snprintf(buf, sizeof(buf), "qrCreateInstanceWithGpuRequirements failed: %s%s",
                      qrGetResultDescription(createRes), DescribeCreateErrorHint(createRes));
        outDiagnostic = buf;
        *outInstance = nullptr;
        return createRes;
    }

    if (outFellBackFromDedicatedQueues != nullptr)
    {
        *outFellBackFromDedicatedQueues = fellBackDedicated;
    }
    return QR_SUCCESS;
}

bool AcquireAndValidateD3GpuContext(QrInstance instance,
                                    qray::QrayGpuContext &outContext,
                                    std::string &outError)
{
    outError.clear();
    outContext = {};
    outContext.header = { sizeof(qray::QrayGpuContext), qray::kGpuContextContractVersion };
    if (instance == nullptr)
    {
        outError = "qrGetGpuContext called with null instance";
        return false;
    }

    const QrResult res = qray::qrGetGpuContext(instance, &outContext);
    if (res != QR_SUCCESS)
    {
        char buf[256] = {};
        std::snprintf(buf, sizeof(buf), "qrGetGpuContext failed: %s", qrGetResultDescription(res));
        outError = buf;
        return false;
    }

    if (outContext.pDevice == nullptr || outContext.pVulkanDevice == nullptr)
    {
        outError = "QrayGpuContext is missing borrowed NVRHI or Vulkan device pointer";
        return false;
    }
    if (outContext.nativeVulkan.instance == VK_NULL_HANDLE ||
        outContext.nativeVulkan.physicalDevice == VK_NULL_HANDLE ||
        outContext.nativeVulkan.device == VK_NULL_HANDLE ||
        outContext.nativeVulkan.graphicsQueue == VK_NULL_HANDLE)
    {
        outError = "QrayGpuContext native Vulkan handles are incomplete";
        return false;
    }
    if (outContext.nativeVulkan.graphicsQueueCount == 0 ||
        outContext.capabilities.framesInFlight == 0 ||
        outContext.capabilities.graphicsQueueCount == 0)
    {
        outError = "QrayGpuContext capabilities/queue counts are zero";
        return false;
    }
    if ((outContext.capabilities.flags & qray::QRAY_GPU_CAP_SHARED_NVRHI_DEVICE) == 0 ||
        (outContext.capabilities.flags & qray::QRAY_GPU_CAP_NATIVE_VULKAN) == 0)
    {
        outError = "QrayGpuContext missing shared NVRHI or native Vulkan capability flags";
        return false;
    }

    return true;
}

VkQueue QueryD3SecondaryQueue(const qray::QrayGpuContext &ctx,
                              uint32_t familyIndex,
                              uint32_t queueIndex,
                              uint32_t reportedCount)
{
    if (ctx.nativeVulkan.device == VK_NULL_HANDLE || reportedCount <= 1u || queueIndex >= reportedCount)
    {
        return VK_NULL_HANDLE;
    }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(ctx.nativeVulkan.device, familyIndex, queueIndex, &queue);
    return queue;
}

D3GpuMemorySummary SummarizeD3GpuMemory(const VkPhysicalDeviceMemoryProperties &memProps)
{
    D3GpuMemorySummary summary = {};
    summary.memoryTypeCount = memProps.memoryTypeCount;
    summary.totalHeapCount = memProps.memoryHeapCount;

    for (uint32_t i = 0; i < memProps.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i)
    {
        const VkMemoryHeap &heap = memProps.memoryHeaps[i];
        if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
        {
            summary.deviceLocalBytes += heap.size;
            summary.deviceLocalHeapCount++;
        }
        else
        {
            summary.hostVisibleBytes += heap.size;
            summary.hostVisibleHeapCount++;
        }
    }

    for (uint32_t i = 0; i < memProps.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i)
    {
        const VkMemoryType &type = memProps.memoryTypes[i];
        if ((type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 &&
            type.heapIndex < memProps.memoryHeapCount)
        {
            const VkMemoryHeap &heap = memProps.memoryHeaps[type.heapIndex];
            if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0 && summary.hostVisibleBytes == 0)
            {
                summary.hostVisibleBytes += heap.size;
                summary.hostVisibleHeapCount++;
            }
        }
    }

    return summary;
}

const char *ResolveVulkanVendorName(uint32_t vendorId)
{
    switch (vendorId)
    {
    case 0x10DEu:
        return "NVIDIA";
    case 0x1002u:
    case 0x1022u:
        return "AMD";
    case 0x8086u:
        return "Intel";
    case 0x5143u:
        return "Qualcomm";
    case 0x13B5u:
        return "ARM";
    case 0x1010u:
        return "Imagination";
    case 0x10005u:
        return "Mesa Software / llvmpipe";
    default:
        return "Unknown";
    }
}

std::string FormatVulkanApiVersion(uint32_t apiVersion)
{
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u",
                  VK_API_VERSION_MAJOR(apiVersion),
                  VK_API_VERSION_MINOR(apiVersion),
                  VK_API_VERSION_PATCH(apiVersion));
    return buf;
}

std::string FormatBytesCompact(uint64_t bytes)
{
    char buf[48] = {};
    const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mib >= 1024.0)
    {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", mib / 1024.0);
    }
    else
    {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", mib);
    }
    return buf;
}

namespace
{

bool DecodeRowRgba8(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    std::memcpy(dstRgbaRow, srcRow, size_t(width) * 4u);
    return true;
}

bool DecodeRowBgra8(bool forceOpaque, uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint8_t *s = srcRow + size_t(x) * 4u;
        uint8_t *d = dstRgbaRow + size_t(x) * 4u;
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = forceOpaque ? 255u : s[3];
    }
    return true;
}

bool DecodeRowBgra8Alpha(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    return DecodeRowBgra8(false, width, srcRow, dstRgbaRow);
}

bool DecodeRowBgra8Opaque(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    return DecodeRowBgra8(true, width, srcRow, dstRgbaRow);
}

bool DecodeRowRgba8Snorm(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    for (uint32_t x = 0; x < width; ++x)
    {
        const int8_t *s = reinterpret_cast<const int8_t *>(srcRow + size_t(x) * 4u);
        uint8_t *d = dstRgbaRow + size_t(x) * 4u;
        for (int c = 0; c < 4; ++c)
        {
            d[c] = static_cast<uint8_t>(std::clamp(int(s[c]) + 128, 0, 255));
        }
    }
    return true;
}

bool DecodeRowRgba16Unorm(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint8_t *s = srcRow + size_t(x) * 8u;
        uint8_t *d = dstRgbaRow + size_t(x) * 4u;
        for (int c = 0; c < 4; ++c)
        {
            const uint16_t v = ReadU16Unaligned(s + size_t(c) * 2u);
            d[c] = static_cast<uint8_t>((uint32_t(v) * 255u + 32767u) / 65535u);
        }
    }
    return true;
}

bool DecodeRowRgba16Snorm(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint8_t *s = srcRow + size_t(x) * 8u;
        uint8_t *d = dstRgbaRow + size_t(x) * 4u;
        for (int c = 0; c < 4; ++c)
        {
            const int16_t v = static_cast<int16_t>(ReadU16Unaligned(s + size_t(c) * 2u));
            const float n = std::clamp(float(v) / 32767.0f, -1.0f, 1.0f);
            d[c] = ClampByte(n * 0.5f + 0.5f);
        }
    }
    return true;
}

bool DecodeRowRgba16Float(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    constexpr float kScrgbScale = 80.0f / 200.0f;
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint8_t *s = srcRow + size_t(x) * 8u;
        const float r = DecodeHalfFloat(ReadU16Unaligned(s + 0u)) * kScrgbScale;
        const float g = DecodeHalfFloat(ReadU16Unaligned(s + 2u)) * kScrgbScale;
        const float b = DecodeHalfFloat(ReadU16Unaligned(s + 4u)) * kScrgbScale;
        const float a = DecodeHalfFloat(ReadU16Unaligned(s + 6u));
        StoreCompressedHdrPixelSrgb8(r, g, b, a, dstRgbaRow + size_t(x) * 4u);
    }
    return true;
}

bool DecodeRowRgba32Float(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    constexpr float kScrgbScale = 80.0f / 200.0f;
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint8_t *s = srcRow + size_t(x) * 16u;
        const float r = ReadF32Unaligned(s + 0u) * kScrgbScale;
        const float g = ReadF32Unaligned(s + 4u) * kScrgbScale;
        const float b = ReadF32Unaligned(s + 8u) * kScrgbScale;
        const float a = ReadF32Unaligned(s + 12u);
        StoreCompressedHdrPixelSrgb8(r, g, b, a, dstRgbaRow + size_t(x) * 4u);
    }
    return true;
}

bool DecodeRowR11G11B10(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    constexpr float kScrgbScale = 80.0f / 200.0f;
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint32_t packed = ReadU32Unaligned(srcRow + size_t(x) * 4u);
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
        DecodeR11G11B10Channels(packed, r, g, b);
        StoreCompressedHdrPixelSrgb8(r * kScrgbScale, g * kScrgbScale, b * kScrgbScale, 1.0f,
                                     dstRgbaRow + size_t(x) * 4u);
    }
    return true;
}

bool DecodeRowR10G10B10A2(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow)
{
    constexpr float kSafeWhite = 200.0f;
    for (uint32_t x = 0; x < width; ++x)
    {
        const uint32_t px = ReadU32Unaligned(srcRow + size_t(x) * 4u);
        const float nitsR = PqToLinearNits(float(px & 0x3FFu) / 1023.0f);
        const float nitsG = PqToLinearNits(float((px >> 10) & 0x3FFu) / 1023.0f);
        const float nitsB = PqToLinearNits(float((px >> 20) & 0x3FFu) / 1023.0f);
        const float r = (1.6605f * nitsR - 0.5876f * nitsG - 0.0728f * nitsB) / kSafeWhite;
        const float g = (-0.1246f * nitsR + 1.1329f * nitsG - 0.0083f * nitsB) / kSafeWhite;
        const float b = (-0.0182f * nitsR - 0.1006f * nitsG + 1.1187f * nitsB) / kSafeWhite;
        const float a = float((px >> 30) & 0x3u) / 3.0f;
        StoreCompressedHdrPixelSrgb8(r, g, b, a, dstRgbaRow + size_t(x) * 4u);
    }
    return true;
}

using RowDecoderFn = bool (*)(uint32_t width, const uint8_t *srcRow, uint8_t *dstRgbaRow);

struct FormatRowDecoder
{
    nvrhi::Format format;
    RowDecoderFn decode;
};

constexpr FormatRowDecoder kFormatRowDecoders[] = {
    { nvrhi::Format::RGBA8_UNORM, &DecodeRowRgba8 },
    { nvrhi::Format::SRGBA8_UNORM, &DecodeRowRgba8 },
    { nvrhi::Format::BGRA8_UNORM, &DecodeRowBgra8Alpha },
    { nvrhi::Format::SBGRA8_UNORM, &DecodeRowBgra8Alpha },
    { nvrhi::Format::BGRX8_UNORM, &DecodeRowBgra8Opaque },
    { nvrhi::Format::SBGRX8_UNORM, &DecodeRowBgra8Opaque },
    { nvrhi::Format::RGBA8_SNORM, &DecodeRowRgba8Snorm },
    { nvrhi::Format::RGBA16_UNORM, &DecodeRowRgba16Unorm },
    { nvrhi::Format::RGBA16_SNORM, &DecodeRowRgba16Snorm },
    { nvrhi::Format::RGBA16_FLOAT, &DecodeRowRgba16Float },
    { nvrhi::Format::RGBA32_FLOAT, &DecodeRowRgba32Float },
    { nvrhi::Format::R11G11B10_FLOAT, &DecodeRowR11G11B10 },
    { nvrhi::Format::R10G10B10A2_UNORM, &DecodeRowR10G10B10A2 },
};

} // namespace

bool DecodeNvrhiTextureRowToRgba8(nvrhi::Format format,
                                  uint32_t width,
                                  const uint8_t *srcRow,
                                  size_t srcRowBytes,
                                  uint8_t *dstRgbaRow)
{
    if (width == 0u || srcRow == nullptr || dstRgbaRow == nullptr)
    {
        return false;
    }
    const size_t bpp = NvrhiFormatBytesPerPixel(format);
    if (bpp == 0u || srcRowBytes < size_t(width) * bpp)
    {
        return false;
    }

    for (const FormatRowDecoder &entry : kFormatRowDecoders)
    {
        if (entry.format == format)
        {
            return entry.decode(width, srcRow, dstRgbaRow);
        }
    }
    return false;
}

namespace
{

struct DecodedRowCache
{
    const D3CapturedSurfaceView *src = nullptr;
    std::vector<uint8_t> row0;
    std::vector<uint8_t> row1;
    int cachedY0 = -1;
    int cachedY1 = -1;

    const uint8_t *GetRow(int y)
    {
        if (y == cachedY0)
        {
            return row0.data();
        }
        if (y == cachedY1)
        {
            return row1.data();
        }

        const bool replaceFirst = (cachedY0 <= cachedY1);
        std::vector<uint8_t> &target = replaceFirst ? row0 : row1;
        const uint32_t srcH = src->height;
        const uint32_t srcY = src->flipVertical ? (srcH - 1u - static_cast<uint32_t>(y))
                                                : static_cast<uint32_t>(y);
        const uint8_t *srcRow = src->data + size_t(srcY) * src->rowPitch;
        if (!DecodeNvrhiTextureRowToRgba8(src->format, src->width, srcRow, src->rowPitch, target.data()))
        {
            return nullptr;
        }
        if (replaceFirst)
        {
            cachedY0 = y;
        }
        else
        {
            cachedY1 = y;
        }
        return target.data();
    }
};

void WriteBilinearRowRgba8(const uint8_t *row0,
                           const uint8_t *row1,
                           int srcW,
                           int outW,
                           float fy,
                           uint8_t *dstRow)
{
    const float invFy = 1.0f - fy;
    const float scaleX = static_cast<float>(srcW) / static_cast<float>(outW);
    for (int x = 0; x < outW; ++x)
    {
        const float sx = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
        const int x0 = std::clamp<int>(static_cast<int>(std::floor(sx)), 0, srcW - 1);
        const int x1 = std::clamp<int>(x0 + 1, 0, srcW - 1);
        const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);
        const float invFx = 1.0f - fx;

        const size_t i0 = size_t(x0) * 4u;
        const size_t i1 = size_t(x1) * 4u;
        uint8_t *dst = dstRow + size_t(x) * 4u;
        for (int c = 0; c < 4; ++c)
        {
            const float top = static_cast<float>(row0[i0 + c]) * invFx +
                              static_cast<float>(row0[i1 + c]) * fx;
            const float bot = static_cast<float>(row1[i0 + c]) * invFx +
                              static_cast<float>(row1[i1 + c]) * fx;
            const float v = top * invFy + bot * fy;
            dst[c] = static_cast<uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
        }
    }
}

bool ResampleCapturedSurfaceRgba8(const D3CapturedSurfaceView &src,
                                   D3TargetExtent target,
                                   std::vector<uint8_t> &outRgba)
{
    const int srcW = static_cast<int>(src.width);
    const int srcH = static_cast<int>(src.height);
    const size_t srcRowRgbaBytes = size_t(src.width) * 4u;
    const size_t dstRowRgbaBytes = size_t(target.width) * 4u;

    DecodedRowCache cache;
    cache.src = &src;
    cache.row0.resize(srcRowRgbaBytes);
    cache.row1.resize(srcRowRgbaBytes);

    outRgba.resize(dstRowRgbaBytes * size_t(target.height));
    const float scaleY = static_cast<float>(srcH) / static_cast<float>(target.height);
    for (int y = 0; y < target.height; ++y)
    {
        const float sy = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        const int y0 = std::clamp<int>(static_cast<int>(std::floor(sy)), 0, srcH - 1);
        const int y1 = std::clamp<int>(y0 + 1, 0, srcH - 1);
        const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);

        const uint8_t *r0 = cache.GetRow(y0);
        const uint8_t *r1 = (y1 == y0) ? r0 : cache.GetRow(y1);
        if (r0 == nullptr || r1 == nullptr)
        {
            return false;
        }
        WriteBilinearRowRgba8(r0, r1, srcW, target.width, fy, outRgba.data() + size_t(y) * dstRowRgbaBytes);
    }
    return true;
}

} // namespace

bool ConvertCapturedSurfaceToRgba8(const D3CapturedSurfaceView &src,
                                   D3TargetExtent target,
                                   std::vector<uint8_t> &outRgba)
{
    if (src.width == 0u || src.height == 0u || src.data == nullptr ||
        target.width <= 0 || target.height <= 0)
    {
        return false;
    }

    if (target.width == static_cast<int>(src.width) &&
        target.height == static_cast<int>(src.height))
    {
        const size_t rowRgbaBytes = size_t(src.width) * 4u;
        outRgba.resize(rowRgbaBytes * size_t(src.height));
        for (uint32_t y = 0; y < src.height; ++y)
        {
            const uint32_t srcY = src.flipVertical ? (src.height - 1u - y) : y;
            const uint8_t *srcRow = src.data + size_t(srcY) * src.rowPitch;
            uint8_t *dstRow = outRgba.data() + size_t(y) * rowRgbaBytes;
            if (!DecodeNvrhiTextureRowToRgba8(src.format, src.width, srcRow, src.rowPitch, dstRow))
            {
                return false;
            }
        }
        return true;
    }

    return ResampleCapturedSurfaceRgba8(src, target, outRgba);
}

D3SharedGpuContextController::~D3SharedGpuContextController() noexcept
{
    try
    {
        Shutdown(nullptr);
    }
    catch (...)
    {
        m_initialized = false;
    }
}

bool D3SharedGpuContextController::Init(const qray::QrayGpuContext &context,
                                        bool createHostNvrhiResources,
                                        std::string &outError)
{
    outError.clear();
    if (m_initialized)
    {
        Shutdown(nullptr);
    }

    if (context.capabilities.framesInFlight == 0u)
    {
        outError = "QrayGpuContext capabilities.framesInFlight is 0";
        return false;
    }
    if ((context.capabilities.flags & qray::QRAY_GPU_CAP_SHARED_NVRHI_DEVICE) == 0 &&
        createHostNvrhiResources)
    {
        outError = "QrayGpuContext lacks shared NVRHI device capability";
        return false;
    }

    m_context = context;
    m_ownerThreadId = std::this_thread::get_id();
    m_hasHostNvrhiResources = createHostNvrhiResources && context.pDevice != nullptr;
    m_slots.assign(context.capabilities.framesInFlight, SlotState{});
    m_pendingCaptureBatches.clear();
    m_pendingCaptureRequests.clear();
    m_listeners.clear();
    m_hooked = false;
    m_startupSelfTestPending = true;
    m_startupSelfTestComplete = false;
    m_lastFrameHadCapture = false;
    m_frameSequence.store(0, std::memory_order_relaxed);
    m_beforeRendererCalls.store(0, std::memory_order_relaxed);
    m_beforePresentCalls.store(0, std::memory_order_relaxed);
    m_nullOutputColorCalls.store(0, std::memory_order_relaxed);
    m_captureRecordedCount.store(0, std::memory_order_relaxed);
    m_captureDrainedCount.store(0, std::memory_order_relaxed);
    m_hookSyncRejectCount.store(0, std::memory_order_relaxed);
    m_callbackExceptionCount.store(0, std::memory_order_relaxed);
    m_lastObservedFrameIndex.store(0, std::memory_order_relaxed);

    m_initialized = true;
    if (m_hasHostNvrhiResources)
    {
        if (!EnsureHostResources(outError))
        {
            ReleaseHostResources(true);
            m_initialized = false;
            return false;
        }
    }

    return true;
}

bool D3SharedGpuContextController::EnsureHostResources(std::string &outError)
{
    if (m_context.pDevice == nullptr)
    {
        outError = "Cannot create host NVRHI resources: context.pDevice is null";
        return false;
    }

    for (size_t i = 0; i < m_slots.size(); ++i)
    {
        SlotState &slot = m_slots[i];
        if (slot.frameMetadataBuffer != nullptr)
        {
            continue;
        }
        nvrhi::BufferDesc desc;
        desc.byteSize = sizeof(D3HostGpuFrameMetadata);
        desc.initialState = nvrhi::ResourceStates::CopyDest;
        desc.keepInitialState = true;
        desc.debugName = "D3HostGpuFrameMetadata";
        slot.frameMetadataBuffer = m_context.pDevice->createBuffer(desc);
        if (slot.frameMetadataBuffer == nullptr)
        {
            char buf[128] = {};
            std::snprintf(buf, sizeof(buf), "Failed to create host NVRHI frame metadata buffer for slot %zu", i);
            outError = buf;
            return false;
        }
    }
    return true;
}

void D3SharedGpuContextController::ReleaseHostResources(bool waitForIdle)
{
    bool hasAnyResources = false;
    for (const SlotState &slot : m_slots)
    {
        if (slot.frameMetadataBuffer != nullptr || slot.stagingTexture != nullptr)
        {
            hasAnyResources = true;
            break;
        }
    }

    if (hasAnyResources && waitForIdle && m_context.pDevice != nullptr)
    {
        m_context.pDevice->waitForIdle();
    }

    for (SlotState &slot : m_slots)
    {
        slot.frameMetadataBuffer = nullptr;
        slot.stagingTexture = nullptr;
        slot.stagedWidth = 0;
        slot.stagedHeight = 0;
        slot.stagedFormat = nvrhi::Format::UNKNOWN;
        slot.inFlightCapture = false;
        slot.needsCpuDrain = false;
        slot.slotRequests.clear();
    }
}

bool D3SharedGpuContextController::EnsureSlotStagingTexture(SlotState &slot, const nvrhi::TextureDesc &desc)
{
    if (m_context.pDevice == nullptr || desc.width == 0u || desc.height == 0u)
    {
        return false;
    }
    if (slot.stagingTexture != nullptr &&
        slot.stagedWidth == desc.width &&
        slot.stagedHeight == desc.height &&
        slot.stagedFormat == desc.format)
    {
        return true;
    }

    nvrhi::TextureDesc stagingDesc = desc;
    stagingDesc.isRenderTarget = false;
    stagingDesc.isUAV = false;
    stagingDesc.debugName = "D3HostGpuOutputCaptureStaging";
    slot.stagingTexture = m_context.pDevice->createStagingTexture(stagingDesc, nvrhi::CpuAccessMode::Read);
    if (slot.stagingTexture == nullptr)
    {
        slot.stagedWidth = 0;
        slot.stagedHeight = 0;
        slot.stagedFormat = nvrhi::Format::UNKNOWN;
        return false;
    }
    slot.stagedWidth = desc.width;
    slot.stagedHeight = desc.height;
    slot.stagedFormat = desc.format;
    return true;
}

void D3SharedGpuContextController::ResetState() noexcept
{
    m_context = {};
    m_slots.clear();
    m_pendingCaptureBatches.clear();
    m_pendingCaptureRequests.clear();
    m_listeners.clear();
    m_hasHostNvrhiResources = false;
    m_initialized = false;
    m_startupSelfTestPending = true;
    m_startupSelfTestComplete = false;
    m_lastFrameHadCapture = false;
    m_ownerThreadId = {};
}

void D3SharedGpuContextController::Shutdown(QrInstance instance)
{
    const bool hadResources = m_hasHostNvrhiResources;
    ReleaseHostResources(hadResources);

    if (instance != nullptr)
    {
        const QrResult unhookRes = qray::qrSetGpuFrameHooks(instance, nullptr);
        (void)unhookRes;
    }
    m_hooked = false;
    ResetState();
}

bool D3SharedGpuContextController::SyncFrameHooksOutsideFrame(QrInstance instance,
                                                              bool frameActive,
                                                              bool wantHooks,
                                                              std::string *outReason)
{
    if (!m_initialized || instance == nullptr)
    {
        return false;
    }
    if (frameActive)
    {
        m_hookSyncRejectCount.fetch_add(1, std::memory_order_relaxed);
        if (outReason)
        {
            *outReason = "qrSetGpuFrameHooks cannot be changed during an active qrStartFrame/qrDrawFrame";
        }
        return false;
    }
    if (std::this_thread::get_id() != m_ownerThreadId)
    {
        m_hookSyncRejectCount.fetch_add(1, std::memory_order_relaxed);
        if (outReason)
        {
            *outReason = "qrSetGpuFrameHooks must be called on the frame owner thread";
        }
        return false;
    }
    if (m_hooked == wantHooks)
    {
        return true;
    }

    if (wantHooks)
    {
        qray::QrayGpuFrameHooks hooks = {};
        hooks.header = { sizeof(qray::QrayGpuFrameHooks), qray::kGpuContextContractVersion };
        hooks.pfnCallback = &D3SharedGpuContextController::FrameCallback;
        hooks.pUserData = this;
        hooks.reserved = 0;
        const QrResult res = qray::qrSetGpuFrameHooks(instance, &hooks);
        if (res != QR_SUCCESS)
        {
            if (outReason)
            {
                char buf[192] = {};
                std::snprintf(buf, sizeof(buf), "qrSetGpuFrameHooks(install) failed: %s",
                              qrGetResultDescription(res));
                *outReason = buf;
            }
            return false;
        }
        m_hooked = true;
    }
    else
    {
        const QrResult res = qray::qrSetGpuFrameHooks(instance, nullptr);
        if (res != QR_SUCCESS)
        {
            if (outReason)
            {
                char buf[192] = {};
                std::snprintf(buf, sizeof(buf), "qrSetGpuFrameHooks(nullptr) failed: %s",
                              qrGetResultDescription(res));
                *outReason = buf;
            }
            return false;
        }
        m_hooked = false;
    }

    return true;
}

void D3SharedGpuContextController::PrepareForCommandBatch(QrInstance instance,
                                                          bool frameActive,
                                                          bool batchHasCopyRender,
                                                          bool forceAlwaysOn,
                                                          bool startupSelfTestPending)
{
    if (!m_initialized || instance == nullptr)
    {
        return;
    }
    if (frameActive)
    {
        return;
    }

    const bool wantHooks =
        forceAlwaysOn ||
        batchHasCopyRender ||
        !m_pendingCaptureRequests.empty() ||
        HasPendingSlotCaptures() ||
        !m_listeners.empty() ||
        (startupSelfTestPending && !m_startupSelfTestComplete);

    SyncFrameHooksOutsideFrame(instance, false, wantHooks, nullptr);
}

void D3SharedGpuContextController::QueueCopyRender(const std::string &imageName,
                                                   uint32_t width,
                                                   uint32_t height)
{
    if (!m_initialized || imageName.empty() || width == 0u || height == 0u)
    {
        return;
    }
    D3CaptureRequest req;
    req.imageName = imageName;
    req.width = width;
    req.height = height;
    req.flipVertical = false; // SDK/Vulkan output rows are top-down, matching idImage layout.
    m_pendingCaptureRequests.push_back(std::move(req));
}

void D3SharedGpuContextController::SyncFrameHooksAfterFrame(QrInstance instance, bool forceAlwaysOn)
{
    if (!m_initialized || instance == nullptr)
    {
        return;
    }
    const bool wantHooks =
        forceAlwaysOn ||
        !m_pendingCaptureRequests.empty() ||
        HasPendingSlotCaptures() ||
        !m_listeners.empty() ||
        (m_startupSelfTestPending && !m_startupSelfTestComplete);
    SyncFrameHooksOutsideFrame(instance, false, wantHooks, nullptr);
}

bool D3SharedGpuContextController::HasPendingSlotCaptures() const
{
    for (const SlotState &slot : m_slots)
    {
        if (slot.inFlightCapture || slot.needsCpuDrain || !slot.slotRequests.empty())
        {
            return true;
        }
    }
    return false;
}

void D3SharedGpuContextController::DrainCompletedCaptures(const CaptureSinkFn &sink,
                                                          bool allowQueueCompletionWait)
{
    if (!m_initialized)
    {
        return;
    }

    for (size_t i = 0; i < m_slots.size(); ++i)
    {
        SlotState &slot = m_slots[i];
        const bool shouldDrain = slot.needsCpuDrain || (allowQueueCompletionWait && slot.inFlightCapture);
        if (!shouldDrain)
        {
            continue;
        }
        if (slot.stagingTexture == nullptr || slot.slotRequests.empty())
        {
            slot.inFlightCapture = false;
            slot.needsCpuDrain = false;
            slot.slotRequests.clear();
            continue;
        }

        if (m_context.pDevice == nullptr)
        {
            slot.inFlightCapture = false;
            slot.needsCpuDrain = false;
            slot.slotRequests.clear();
            continue;
        }

        size_t rowPitch = 0;
        void *mapped = m_context.pDevice->mapStagingTexture(
            slot.stagingTexture, nvrhi::TextureSlice(), nvrhi::CpuAccessMode::Read, &rowPitch);
        if (mapped != nullptr)
        {
            const nvrhi::TextureDesc &desc = slot.stagingTexture->getDesc();
            D3CapturedSurfaceView surfaceView;
            surfaceView.format = desc.format;
            surfaceView.width = desc.width;
            surfaceView.height = desc.height;
            surfaceView.rowPitch = rowPitch;
            surfaceView.data = static_cast<const uint8_t *>(mapped);
            for (const D3CaptureRequest &req : slot.slotRequests)
            {
                surfaceView.flipVertical = req.flipVertical;
                D3TargetExtent target{ static_cast<int>(req.width), static_cast<int>(req.height) };
                std::vector<uint8_t> rgba;
                if (ConvertCapturedSurfaceToRgba8(surfaceView, target, rgba))
                {
                    if (sink)
                    {
                        sink(req, rgba);
                    }
                    m_captureDrainedCount.fetch_add(1, std::memory_order_relaxed);
                }
            }
            m_context.pDevice->unmapStagingTexture(slot.stagingTexture);
        }

        slot.inFlightCapture = false;
        slot.needsCpuDrain = false;
        slot.slotRequests.clear();
    }
}

uint64_t D3SharedGpuContextController::AddFrameHookListener(qray::PFN_qrayGpuFrameCallback callback,
                                                            void *userData)
{
    if (callback == nullptr)
    {
        return 0;
    }
    const uint64_t id = m_nextListenerId++;
    D3FrameHookListener listener;
    listener.id = id;
    listener.pfnCallback = callback;
    listener.pUserData = userData;
    m_listeners.push_back(listener);
    return id;
}

bool D3SharedGpuContextController::RemoveFrameHookListener(uint64_t id)
{
    for (auto it = m_listeners.begin(); it != m_listeners.end(); ++it)
    {
        if (it->id == id)
        {
            m_listeners.erase(it);
            return true;
        }
    }
    return false;
}

bool D3SharedGpuContextController::HasCrashSafeInvalidHandles() const
{
    return m_context.pDevice == nullptr &&
           m_context.pVulkanDevice == nullptr &&
           m_context.nativeVulkan.device == VK_NULL_HANDLE &&
           m_context.nativeVulkan.instance == VK_NULL_HANDLE &&
           m_context.nativeVulkan.physicalDevice == VK_NULL_HANDLE &&
           m_context.nativeVulkan.graphicsQueue == VK_NULL_HANDLE;
}

void QRCONV D3SharedGpuContextController::FrameCallback(const qray::QrayGpuFrameCallbackInfo *pInfo,
                                                        void *pUserData) noexcept
{
    auto *self = static_cast<D3SharedGpuContextController *>(pUserData);
    if (self == nullptr)
    {
        return;
    }
    self->HandleFrameCallback(pInfo);
}

void D3SharedGpuContextController::InvokeCallbacksForTest(const qray::QrayGpuFrameCallbackInfo &info) noexcept
{
    HandleFrameCallback(&info);
}

bool D3SharedGpuContextController::IsValidFrameCallbackInfo(const qray::QrayGpuFrameCallbackInfo *pInfo) const noexcept
{
    if (!m_initialized || pInfo == nullptr ||
        pInfo->header.size < sizeof(qray::QrayGpuFrameCallbackInfo) ||
        (pInfo->header.version >> 16) != qray::kGpuContextContractMajor)
    {
        return false;
    }
    return pInfo->frameIndex < m_slots.size();
}

void D3SharedGpuContextController::DispatchFrameHookListeners(const qray::QrayGpuFrameCallbackInfo *pInfo) noexcept
{
    const std::vector<D3FrameHookListener> listenersSnapshot = m_listeners;
    for (const D3FrameHookListener &listener : listenersSnapshot)
    {
        if (listener.pfnCallback != nullptr)
        {
            listener.pfnCallback(pInfo, listener.pUserData);
        }
    }
}

void D3SharedGpuContextController::HandleBeforeRenderer(const qray::QrayGpuFrameCallbackInfo *pInfo,
                                                        uint32_t frameIndex,
                                                        SlotState &slot) noexcept
{
    m_beforeRendererCalls.fetch_add(1, std::memory_order_relaxed);
    m_lastFrameHadCapture = false;

    // The SDK waits for this slot's previous fence before invoking BeforeRenderer.
    if (slot.inFlightCapture)
    {
        slot.needsCpuDrain = true;
        slot.inFlightCapture = false;
    }

    if (pInfo->pCommandList != nullptr && slot.frameMetadataBuffer != nullptr)
    {
        D3HostGpuFrameMetadata meta = {};
        meta.phaseTag = 1u;
        meta.frameIndex = frameIndex;
        meta.framesInFlight = static_cast<uint32_t>(m_slots.size());
        meta.flags = m_hooked ? 1u : 0u;
        meta.frameSequence = m_frameSequence.load(std::memory_order_relaxed);
        meta.timestamp = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        pInfo->pCommandList->setBufferState(slot.frameMetadataBuffer.Get(),
                                            nvrhi::ResourceStates::CopyDest);
        pInfo->pCommandList->writeBuffer(slot.frameMetadataBuffer.Get(), &meta, sizeof(meta));
    }

    DispatchFrameHookListeners(pInfo);
}

void D3SharedGpuContextController::RecordSlotCaptureCopy(nvrhi::ICommandList *pCommandList,
                                                         nvrhi::ITexture *pOutputColor,
                                                         SlotState &slot) noexcept
{
    const nvrhi::TextureDesc &outDesc = pOutputColor->getDesc();
    if (!EnsureSlotStagingTexture(slot, outDesc))
    {
        return;
    }
    if (pCommandList->getTextureSubresourceState(pOutputColor, 0u, 0u) ==
        nvrhi::ResourceStates::Unknown)
    {
        pCommandList->beginTrackingTextureState(
            pOutputColor, nvrhi::AllSubresources, nvrhi::ResourceStates::UnorderedAccess);
    }
    pCommandList->copyTexture(slot.stagingTexture,
                              nvrhi::TextureSlice(),
                              pOutputColor,
                              nvrhi::TextureSlice());
    pCommandList->setTextureState(
        pOutputColor, nvrhi::AllSubresources, nvrhi::ResourceStates::UnorderedAccess);

    slot.slotRequests.clear();
    slot.slotRequests.swap(m_pendingCaptureRequests);
    slot.inFlightCapture = true;
    m_lastFrameHadCapture = true;
    m_captureRecordedCount.fetch_add(
        static_cast<uint64_t>(slot.slotRequests.size()), std::memory_order_relaxed);
}

void D3SharedGpuContextController::HandleBeforePresent(const qray::QrayGpuFrameCallbackInfo *pInfo,
                                                       uint32_t,
                                                       SlotState &slot) noexcept
{
    m_beforePresentCalls.fetch_add(1, std::memory_order_relaxed);
    m_frameSequence.fetch_add(1, std::memory_order_relaxed);

    if (pInfo->pOutputColor == nullptr)
    {
        m_nullOutputColorCalls.fetch_add(1, std::memory_order_relaxed);
        DispatchFrameHookListeners(pInfo);
        return;
    }

    const bool hasPendingRequests = !m_pendingCaptureRequests.empty();
    if (hasPendingRequests && pInfo->pCommandList != nullptr && m_context.pDevice != nullptr)
    {
        RecordSlotCaptureCopy(pInfo->pCommandList, pInfo->pOutputColor, slot);
    }
    else if (hasPendingRequests && m_context.pDevice == nullptr && pInfo->pCommandList == nullptr)
    {
        // Unit-test bookkeeping path when no NVRHI device is attached.
        slot.slotRequests.clear();
        slot.slotRequests.swap(m_pendingCaptureRequests);
        slot.inFlightCapture = true;
        m_lastFrameHadCapture = true;
        m_captureRecordedCount.fetch_add(
            static_cast<uint64_t>(slot.slotRequests.size()), std::memory_order_relaxed);
    }

    if (m_startupSelfTestPending && m_beforeRendererCalls.load(std::memory_order_relaxed) > 0u)
    {
        m_startupSelfTestComplete = true;
        m_startupSelfTestPending = false;
    }

    DispatchFrameHookListeners(pInfo);
}

void D3SharedGpuContextController::HandleFrameCallback(const qray::QrayGpuFrameCallbackInfo *pInfo) noexcept
{
    try
    {
        if (!IsValidFrameCallbackInfo(pInfo))
        {
            return;
        }
        const uint32_t frameIndex = pInfo->frameIndex;
        m_lastObservedFrameIndex.store(frameIndex, std::memory_order_relaxed);
        SlotState &slot = m_slots[frameIndex];

        if (pInfo->phase == qray::QrayGpuFramePhase::BeforeRenderer)
        {
            HandleBeforeRenderer(pInfo, frameIndex, slot);
        }
        else if (pInfo->phase == qray::QrayGpuFramePhase::BeforePresent)
        {
            HandleBeforePresent(pInfo, frameIndex, slot);
        }
    }
    catch (...)
    {
        // Record-only callback contract: never let exceptions escape into the SDK frame loop.
        m_callbackExceptionCount.fetch_add(1u, std::memory_order_relaxed);
    }
}

} // namespace d3gpu
