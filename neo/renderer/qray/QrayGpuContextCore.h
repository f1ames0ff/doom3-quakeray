#ifndef __QRAY_GPU_CONTEXT_CORE_H__
#define __QRAY_GPU_CONTEXT_CORE_H__

#include <qray/gpu_context.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace d3gpu
{

struct D3GpuRequirementsConfig
{
    uint32_t minFramesInFlight = 2;
    bool requireDedicatedCompute = false;
    bool requireDedicatedTransfer = false;
    uint32_t extraGraphicsQueues = 0;
    uint32_t extraComputeQueues = 0;
    uint32_t extraTransferQueues = 0;
    uint32_t minMaxImageDimension2D = 4096;
    uint64_t minMaxStorageBufferRange = 64ull * 1024ull * 1024ull;
    std::string preferredDeviceSubstring;
    VkPhysicalDevice preferredPhysicalDevice = VK_NULL_HANDLE;
    qray::PFN_qrayGetVulkanFeatureChain customFeatureChainCallback = nullptr;
    void *customFeatureChainUserData = nullptr;
};

struct D3GpuRequirementsStorage
{
    std::vector<const char *> instanceExtensions;
    std::vector<const char *> deviceExtensions;
    std::vector<nvrhi::Feature> nvrhiFeatures;
    std::vector<qray::QrayGpuFormatRequirement> formats;
    qray::QrayGpuRequirements descriptor = {};
    D3GpuRequirementsConfig activeConfig = {};
    qray::PFN_qrayGetVulkanFeatureChain customFeatureChainCallback = nullptr;
    void *customFeatureChainUserData = nullptr;
};

struct D3HostGpuFrameMetadata
{
    uint32_t phaseTag = 0;
    uint32_t frameIndex = 0;
    uint32_t framesInFlight = 0;
    uint32_t flags = 0;
    uint64_t frameSequence = 0;
    uint64_t timestamp = 0;
    uint64_t reserved[4] = {};
};
static_assert(sizeof(D3HostGpuFrameMetadata) == 64, "D3HostGpuFrameMetadata must stay 64-byte aligned");

struct D3GpuMemorySummary
{
    uint64_t deviceLocalBytes = 0;
    uint64_t hostVisibleBytes = 0;
    uint32_t deviceLocalHeapCount = 0;
    uint32_t hostVisibleHeapCount = 0;
    uint32_t totalHeapCount = 0;
    uint32_t memoryTypeCount = 0;
};

struct D3CaptureRequest
{
    std::string imageName;
    uint32_t width = 0;
    uint32_t height = 0;
    bool flipVertical = false;
};

struct D3CaptureSink
{
    void (*pfnWrite)(void *pUserData, const D3CaptureRequest &request, const std::vector<uint8_t> &rgba) = nullptr;
    void *pUserData = nullptr;
};

struct D3CapturedSurfaceView
{
    nvrhi::Format format = nvrhi::Format::UNKNOWN;
    uint32_t width = 0;
    uint32_t height = 0;
    size_t rowPitch = 0;
    const uint8_t *data = nullptr;
    bool flipVertical = false;
};

struct D3TargetExtent
{
    int width = 0;
    int height = 0;
};

struct D3FrameHookListener
{
    uint64_t id = 0;
    qray::PFN_qrayGpuFrameCallback pfnCallback = nullptr;
    void *pUserData = nullptr;
};

bool CheckD3GpuContractCompatibility(const qray::QrayGpuContractInfo **outInfo,
                                     std::string &outError);

bool BuildD3GpuRequirements(const D3GpuRequirementsConfig &cfg,
                            const qray::QrayGpuContractInfo &contractInfo,
                            D3GpuRequirementsStorage &outStorage,
                            qray::QrayContractDiagnostic *outDiag,
                            std::string &outError);

bool ValidateD3PhysicalDeviceProperties(const VkPhysicalDeviceProperties &props,
                                        const D3GpuRequirementsConfig &cfg,
                                        uint32_t minApiVersion,
                                        std::string *outReason = nullptr);

QrResult QRCONV D3ValidatePhysicalDeviceCallback(VkPhysicalDevice device, void *pUserData);

QrResult QRCONV D3GetVulkanFeatureChainCallback(VkPhysicalDevice device,
                                               VkBaseOutStructure **ppChain,
                                               void *pUserData);

QrResult CreateD3InstanceWithGpuRequirements(const QrInstanceCreateInfo &instanceInfo,
                                             const D3GpuRequirementsConfig &cfg,
                                             QrInstance *outInstance,
                                             bool *outFellBackFromDedicatedQueues,
                                             std::string &outDiagnostic);

bool AcquireAndValidateD3GpuContext(QrInstance instance,
                                    qray::QrayGpuContext &outContext,
                                    std::string &outError);

VkQueue QueryD3SecondaryQueue(const qray::QrayGpuContext &ctx,
                              uint32_t familyIndex,
                              uint32_t queueIndex,
                              uint32_t reportedCount);

D3GpuMemorySummary SummarizeD3GpuMemory(const VkPhysicalDeviceMemoryProperties &memProps);

const char *ResolveVulkanVendorName(uint32_t vendorId);
std::string FormatVulkanApiVersion(uint32_t apiVersion);
std::string FormatBytesCompact(uint64_t bytes);

bool DecodeNvrhiTextureRowToRgba8(nvrhi::Format format,
                                  uint32_t width,
                                  const uint8_t *srcRow,
                                  size_t srcRowBytes,
                                  uint8_t *dstRgbaRow);

bool ConvertCapturedSurfaceToRgba8(const D3CapturedSurfaceView &src,
                                   D3TargetExtent target,
                                   std::vector<uint8_t> &outRgba);

class D3SharedGpuContextController
{
public:
    using FrameCallbackFn = std::function<void(const qray::QrayGpuFrameCallbackInfo *, void *)>;
    using CaptureSinkFn = std::function<void(const D3CaptureRequest &, const std::vector<uint8_t> &)>;

    D3SharedGpuContextController() = default;
    ~D3SharedGpuContextController() noexcept;

    D3SharedGpuContextController(const D3SharedGpuContextController &) = delete;
    D3SharedGpuContextController &operator=(const D3SharedGpuContextController &) = delete;

    bool Init(const qray::QrayGpuContext &context,
              bool createHostNvrhiResources,
              std::string &outError);

    void Shutdown(QrInstance instance);

    bool IsInitialized() const { return m_initialized; }
    bool IsHooked() const { return m_hooked; }
    const qray::QrayGpuContext &GetContext() const { return m_context; }
    uint32_t GetFramesInFlight() const { return static_cast<uint32_t>(m_slots.size()); }

    bool SyncFrameHooksOutsideFrame(QrInstance instance,
                                    bool frameActive,
                                    bool wantHooks,
                                    std::string *outReason = nullptr);

    void PrepareForCommandBatch(QrInstance instance,
                                bool frameActive,
                                bool batchHasCopyRender,
                                bool forceAlwaysOn,
                                bool startupSelfTestPending);

    void QueueCopyRender(const std::string &imageName, uint32_t width, uint32_t height);
    uint32_t PendingCaptureRequestCount() const { return static_cast<uint32_t>(m_pendingCaptureRequests.size()); }

    void SyncFrameHooksAfterFrame(QrInstance instance, bool forceAlwaysOn);
    bool HasListeners() const { return !m_listeners.empty(); }
    bool HasPendingSlotCaptures() const;

    void DrainCompletedCaptures(const CaptureSinkFn &sink, bool allowQueueCompletionWait);

    uint64_t AddFrameHookListener(qray::PFN_qrayGpuFrameCallback callback, void *userData);
    bool RemoveFrameHookListener(uint64_t id);

    void InvokeCallbacksForTest(const qray::QrayGpuFrameCallbackInfo &info) noexcept;

    void SetStartupSelfTestPending(bool pending) { m_startupSelfTestPending = pending; }
    bool IsStartupSelfTestComplete() const { return m_startupSelfTestComplete; }

    uint64_t BeforeRendererCalls() const { return m_beforeRendererCalls.load(std::memory_order_relaxed); }
    uint64_t BeforePresentCalls() const { return m_beforePresentCalls.load(std::memory_order_relaxed); }
    uint64_t NullOutputColorCalls() const { return m_nullOutputColorCalls.load(std::memory_order_relaxed); }
    uint64_t CaptureRecordedCount() const { return m_captureRecordedCount.load(std::memory_order_relaxed); }
    uint64_t CaptureDrainedCount() const { return m_captureDrainedCount.load(std::memory_order_relaxed); }
    uint64_t HookSyncRejectCount() const { return m_hookSyncRejectCount.load(std::memory_order_relaxed); }
    uint64_t CallbackExceptionCount() const { return m_callbackExceptionCount.load(std::memory_order_relaxed); }
    bool LastStartedFrameHadCapture() const { return m_lastFrameHadCapture; }
    uint64_t LastObservedFrameIndex() const { return m_lastObservedFrameIndex.load(std::memory_order_relaxed); }
    bool HasCrashSafeInvalidHandles() const;

private:
    struct SlotState
    {
        nvrhi::BufferHandle frameMetadataBuffer;
        nvrhi::StagingTextureHandle stagingTexture;
        uint32_t stagedWidth = 0;
        uint32_t stagedHeight = 0;
        nvrhi::Format stagedFormat = nvrhi::Format::UNKNOWN;
        bool inFlightCapture = false;
        bool needsCpuDrain = false;
        std::vector<D3CaptureRequest> slotRequests;
    };

    struct QueuedCaptureBatch
    {
        std::vector<D3CaptureRequest> requests;
        bool claimNextPresent = true;
    };

    bool EnsureHostResources(std::string &outError);
    void ReleaseHostResources(bool waitForIdle);
    bool EnsureSlotStagingTexture(SlotState &slot, const nvrhi::TextureDesc &desc);

    static void QRCONV FrameCallback(const qray::QrayGpuFrameCallbackInfo *pInfo, void *pUserData) noexcept;
    void HandleFrameCallback(const qray::QrayGpuFrameCallbackInfo *pInfo) noexcept;
    bool IsValidFrameCallbackInfo(const qray::QrayGpuFrameCallbackInfo *pInfo) const noexcept;
    void DispatchFrameHookListeners(const qray::QrayGpuFrameCallbackInfo *pInfo) noexcept;
    void HandleBeforeRenderer(const qray::QrayGpuFrameCallbackInfo *pInfo, uint32_t frameIndex, SlotState &slot) noexcept;
    void HandleBeforePresent(const qray::QrayGpuFrameCallbackInfo *pInfo, uint32_t frameIndex, SlotState &slot) noexcept;
    void RecordSlotCaptureCopy(nvrhi::ICommandList *pCommandList,
                               nvrhi::ITexture *pOutputColor,
                               SlotState &slot) noexcept;
    void ResetState() noexcept;

    bool m_initialized = false;
    bool m_hooked = false;
    bool m_hasHostNvrhiResources = false;
    bool m_startupSelfTestPending = true;
    bool m_startupSelfTestComplete = false;
    bool m_lastFrameHadCapture = false;
    std::thread::id m_ownerThreadId = {};
    qray::QrayGpuContext m_context = {};
    std::vector<SlotState> m_slots;
    std::vector<QueuedCaptureBatch> m_pendingCaptureBatches;
    std::vector<D3CaptureRequest> m_pendingCaptureRequests;
    std::vector<D3FrameHookListener> m_listeners;
    uint64_t m_nextListenerId = 1;

    std::atomic<uint64_t> m_frameSequence{ 0 };
    std::atomic<uint64_t> m_beforeRendererCalls{ 0 };
    std::atomic<uint64_t> m_beforePresentCalls{ 0 };
    std::atomic<uint64_t> m_nullOutputColorCalls{ 0 };
    std::atomic<uint64_t> m_captureRecordedCount{ 0 };
    std::atomic<uint64_t> m_captureDrainedCount{ 0 };
    std::atomic<uint64_t> m_hookSyncRejectCount{ 0 };
    std::atomic<uint64_t> m_callbackExceptionCount{ 0 };
    std::atomic<uint64_t> m_lastObservedFrameIndex{ 0 };
};

} // namespace d3gpu

#endif // __QRAY_GPU_CONTEXT_CORE_H__
