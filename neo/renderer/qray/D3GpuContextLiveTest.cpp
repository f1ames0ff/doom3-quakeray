#include <qray/qray.h>
#include <qray/gpu_context.h>

#include "QrayGpuContextCore.h"

#ifdef _WIN32
    #include <windows.h>
#else
    #include <X11/Xlib.h>
    #undef None
    #undef Success
    #undef Always
    #undef Bool
    #undef Status
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace
{

constexpr uint32_t kWidth = 640;
constexpr uint32_t kHeight = 360;

struct FileBlob
{
    std::vector<uint8_t> bytes;
};

void OpenFile(const char *path, void *, const void **data, uint32_t *size, void **fileHandle)
{
    *data = nullptr;
    *size = 0;
    *fileHandle = nullptr;
    if (path == nullptr)
    {
        return;
    }

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
    {
        return;
    }
    const std::streamsize length = file.tellg();
    if (length <= 0)
    {
        return;
    }

    auto *blob = new FileBlob();
    blob->bytes.resize(static_cast<size_t>(length));
    file.seekg(0);
    file.read(reinterpret_cast<char *>(blob->bytes.data()), length);
    if (!file)
    {
        delete blob;
        return;
    }

    *data = blob->bytes.data();
    *size = static_cast<uint32_t>(blob->bytes.size());
    *fileHandle = blob;
}

void CloseFile(void *fileHandle, void *)
{
    delete static_cast<FileBlob *>(fileHandle);
}

bool IsValidationErrorMessage(const char *message)
{
    if (message == nullptr)
    {
        return false;
    }
    static constexpr const char *kErrorTags[] = {
        "Vulkan::ERROR",
        "NVRHI::ERROR",
        "Validation Error",
        "VUID-",
        "VK_ERROR",
    };
    for (const char *tag : kErrorTags)
    {
        if (std::strstr(message, tag) != nullptr)
        {
            return true;
        }
    }
    return false;
}

void PrintMessage(const char *message, void *userData)
{
    if (message == nullptr)
    {
        return;
    }
    if (userData != nullptr && IsValidationErrorMessage(message))
    {
        static_cast<std::atomic<uint32_t> *>(userData)->fetch_add(1u, std::memory_order_relaxed);
    }
    std::fprintf(stderr, "%s\n", message);
}

bool IsVulkanValidationLayerAvailable()
{
    uint32_t count = 0u;
    if (vkEnumerateInstanceLayerProperties(&count, nullptr) != VK_SUCCESS || count == 0u)
    {
        return false;
    }
    std::vector<VkLayerProperties> layers(count);
    if (vkEnumerateInstanceLayerProperties(&count, layers.data()) != VK_SUCCESS)
    {
        return false;
    }
    for (const VkLayerProperties &layer : layers)
    {
        if (std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0)
        {
            return true;
        }
    }
    return false;
}

class ScopedVulkanValidationConfig
{
public:
    explicit ScopedVulkanValidationConfig(const char *tag)
    {
        if (!IsVulkanValidationLayerAvailable())
        {
            return;
        }
        static std::atomic<uint64_t> s_seq{ 0u };
        const uint64_t seq = s_seq.fetch_add(1u, std::memory_order_relaxed);
        const uint64_t stamp = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::filesystem::path filePath =
            dir / ("qray_d3_validation_" + std::string(tag) + "_" +
                   std::to_string(stamp) + "_" + std::to_string(seq) + ".txt");
        std::ofstream out(filePath, std::ios::out | std::ios::trunc);
        if (!out.is_open())
        {
            return;
        }
        out << "vulkanvalidation\n";
        out.close();
        if (!out.good())
        {
            std::error_code ec;
            std::filesystem::remove(filePath, ec);
            return;
        }
        m_path = filePath.string();
        m_active = true;
    }

    ~ScopedVulkanValidationConfig()
    {
        if (!m_path.empty())
        {
            std::error_code ec;
            std::filesystem::remove(m_path, ec);
        }
    }

    bool IsActive() const { return m_active; }
    const char *ConfigPath() const { return m_active ? m_path.c_str() : nullptr; }

private:
    std::string m_path;
    bool m_active = false;
};

struct TestWindow
{
#ifdef _WIN32
    HWND handle = nullptr;
#else
    Display *display = nullptr;
    ::Window handle = 0;
#endif

    ~TestWindow() { Destroy(); }

    bool Create()
    {
#ifdef _WIN32
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"QuakeRayD3GpuContextTest";
        RegisterClassExW(&wc);
        handle = CreateWindowExW(0, wc.lpszClassName, L"QuakeRay D3 GPU Test",
                                 WS_OVERLAPPEDWINDOW, 0, 0, kWidth, kHeight,
                                 nullptr, nullptr, wc.hInstance, nullptr);
        return handle != nullptr;
#else
        display = XOpenDisplay(nullptr);
        if (display == nullptr)
        {
            return false;
        }
        XSetWindowAttributes attrs = {};
        attrs.override_redirect = True;
        handle = XCreateWindow(display, DefaultRootWindow(display),
                               -32000, -32000, kWidth, kHeight, 0,
                               CopyFromParent, InputOutput, CopyFromParent,
                               CWOverrideRedirect, &attrs);
        if (handle == 0)
        {
            Destroy();
            return false;
        }
        XStoreName(display, handle, "QuakeRay D3 GPU Test");
        XMapWindow(display, handle);
        XSync(display, False);
        return true;
#endif
    }

    void Destroy()
    {
#ifdef _WIN32
        if (handle != nullptr)
        {
            DestroyWindow(handle);
            handle = nullptr;
        }
#else
        if (display != nullptr)
        {
            if (handle != 0)
            {
                XDestroyWindow(display, handle);
                handle = 0;
            }
            XCloseDisplay(display);
            display = nullptr;
        }
#endif
    }
};

bool Check(QrResult result, const char *what)
{
    if (result != QR_SUCCESS)
    {
        std::fprintf(stderr, "[FAIL] %s: %s\n", what, qrGetResultDescription(result));
        return false;
    }
    return true;
}

bool CheckCond(bool cond, const char *what)
{
    if (!cond)
    {
        std::fprintf(stderr, "[FAIL] %s\n", what);
        return false;
    }
    std::printf("[PASS] %s\n", what);
    return true;
}

void MakeIdentityTransform(QrTransform &transform)
{
    transform = QrTransform{};
    transform.matrix[0][0] = 1.0f;
    transform.matrix[1][1] = 1.0f;
    transform.matrix[2][2] = 1.0f;
}

struct CaptureRecord
{
    std::string name;
    uint32_t width = 0;
    uint32_t height = 0;
    bool hasNonZeroPixel = false;
};

struct LiveTestConfig
{
    std::string shaderDir;
    std::string blueNoisePath;
    std::string waterNormalPath;
};

struct LiveTestRuntime
{
    TestWindow window;
    std::unique_ptr<ScopedVulkanValidationConfig> validationCfg;
#ifdef _WIN32
    QrWin32SurfaceCreateInfo surface = {};
#else
    QrXlibSurfaceCreateInfo surface = {};
#endif
    QrInstanceCreateInfo info = {};
    QrInstance instance = nullptr;
    qray::QrayGpuContext gpuCtx = {};
    d3gpu::D3SharedGpuContextController controller;

    ~LiveTestRuntime()
    {
        if (controller.IsInitialized() && instance != nullptr)
        {
            controller.Shutdown(instance);
        }
        if (instance != nullptr)
        {
            qray::qrSetGpuFrameHooks(instance, nullptr);
            qrDestroyInstance(instance);
            instance = nullptr;
        }
    }
};

struct LiveDrawSetup
{
    QrDrawFrameRenderResolutionParams resolution = {};
    QrDrawFrameSkyParams sky = {};
    QrDrawFrameTonemappingParams tonemap = {};
    QrDrawFrameIlluminationParams illum = {};
    QrDrawFrameInfo draw = {};
    bool resolutionSized = false;

    LiveDrawSetup()
    {
        resolution.upscaleTechnique = QR_RENDER_UPSCALE_TECHNIQUE_NEAREST;
        resolution.sharpenTechnique = QR_RENDER_SHARPEN_TECHNIQUE_NONE;
        resolution.resolutionMode = QR_RENDER_RESOLUTION_MODE_CUSTOM;

        const float view[16] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 0.0f, -1.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, -3.0f, 1.0f,
        };
        std::memcpy(draw.view, view, sizeof(view));
        draw.worldUpVector = { { 1.0f, 0.0f, 0.0f } };
        draw.fovYRadians = 1.04719755f;
        draw.cameraNear = 0.05f;
        draw.cameraFar = 250.0f;
        draw.rayLength = 250.0f;
        draw.rayCullMaskWorld = QR_DRAW_FRAME_RAY_CULL_WORLD_0_BIT | QR_DRAW_FRAME_RAY_CULL_SKY_BIT;
        draw.currentTime = 1.0;
        draw.disableEyeAdaptation = QR_TRUE;
        draw.forceAntiFirefly = QR_TRUE;

        sky.skyType = QR_SKY_TYPE_COLOR;
        sky.skyColorDefault = { 0.05f, 0.07f, 0.1f };
        sky.skyColorMultiplier = 1.0f;

        tonemap.minLogLuminance = -8.0f;
        tonemap.maxLogLuminance = 4.0f;
        tonemap.luminanceWhitePoint = 1.0f;
        tonemap.minAdaptedLuminance = 0.18f;
        tonemap.maxAdaptedLuminance = 0.18f;

        illum.idTech8Configured = QR_TRUE;
        illum.lightGridEnabled = 1u;

        draw.pRenderResolutionParams = &resolution;
        draw.pSkyParams = &sky;
        draw.pTonemappingParams = &tonemap;
        draw.pIlluminationParams = &illum;
    }

    void TryBindReadbackResolution(QrInstance instance)
    {
        if (resolutionSized)
        {
            return;
        }
        uint32_t rbW = 0;
        uint32_t rbH = 0;
        uint32_t rowPitch = 0;
        uint64_t bufSize = 0;
        if (qrGetFrameReadbackRequirements(instance, QR_FRAME_READBACK_FORMAT_RGBA8_UNORM, QR_TRUE,
                                           &rbW, &rbH, &rowPitch, &bufSize) == QR_SUCCESS &&
            rbW > 0 && rbH > 0)
        {
            resolution.customRenderSize = { rbW, rbH };
            resolutionSized = true;
        }
    }
};

void ApplyDefaultAssetPaths(LiveTestConfig &cfg)
{
#ifdef D3_QUAKERAY_SHADER_DIR
    cfg.shaderDir = D3_QUAKERAY_SHADER_DIR;
#endif
#ifdef D3_QUAKERAY_BLUENOISE_PATH
    cfg.blueNoisePath = D3_QUAKERAY_BLUENOISE_PATH;
#endif
#ifdef D3_QUAKERAY_WATERNORMAL_PATH
    cfg.waterNormalPath = D3_QUAKERAY_WATERNORMAL_PATH;
#endif
}

void ApplyCliAssetPaths(int argc, char **argv, LiveTestConfig &cfg)
{
    if (argc >= 2 && argv[1] && argv[1][0] != '\0')
    {
        cfg.shaderDir = argv[1];
    }
    if (argc >= 3 && argv[2] && argv[2][0] != '\0')
    {
        cfg.blueNoisePath = argv[2];
    }
    if (argc >= 4 && argv[3] && argv[3][0] != '\0')
    {
        cfg.waterNormalPath = argv[3];
    }
}

bool ValidateAssetPaths(LiveTestConfig &cfg)
{
    if (cfg.shaderDir.empty() || !std::filesystem::exists(cfg.shaderDir))
    {
        std::fprintf(stderr, "[FAIL] shader folder not found: '%s'\n", cfg.shaderDir.c_str());
        return false;
    }
    if (cfg.shaderDir.back() != '/' && cfg.shaderDir.back() != '\\')
    {
        cfg.shaderDir.push_back('/');
    }
    if (cfg.blueNoisePath.empty() || !std::filesystem::exists(cfg.blueNoisePath))
    {
        std::fprintf(stderr, "[FAIL] blue noise file not found: '%s'\n", cfg.blueNoisePath.c_str());
        return false;
    }
    if (cfg.waterNormalPath.empty() || !std::filesystem::exists(cfg.waterNormalPath))
    {
        std::fprintf(stderr, "[FAIL] water normal texture not found: '%s'\n", cfg.waterNormalPath.c_str());
        return false;
    }
    return true;
}

bool ResolveLiveTestConfig(int argc, char **argv, LiveTestConfig &cfg)
{
    ApplyDefaultAssetPaths(cfg);
    ApplyCliAssetPaths(argc, argv, cfg);
    return ValidateAssetPaths(cfg);
}

void FillInstanceInfo(LiveTestRuntime &rt,
                      const LiveTestConfig &cfg,
                      std::atomic<uint32_t> &validationErrors)
{
    rt.info = {};
    rt.info.pAppName = "dhewm3-D3GpuContextTest";
    rt.info.pAppGUID = "{5D4E65C3-7A7B-4D4B-94B0-7E311579F4D3}";
    rt.info.pConfigPath = rt.validationCfg->ConfigPath();
    rt.info.pfnPrint = &PrintMessage;
    rt.info.pUserPrintData = &validationErrors;
    rt.info.pfnOpenFile = &OpenFile;
    rt.info.pfnCloseFile = &CloseFile;
    rt.info.pShaderFolderPath = cfg.shaderDir.c_str();
    rt.info.pBlueNoiseFilePath = cfg.blueNoisePath.c_str();
    rt.info.pWaterNormalTexturePath = cfg.waterNormalPath.c_str();
    rt.info.primaryRaysMaxAlbedoLayers = 1;
    rt.info.indirectIlluminationMaxAlbedoLayers = 1;
    rt.info.rayCullBackFacingTriangles = QR_TRUE;
    rt.info.allowGeometryWithSkyFlag = QR_TRUE;
    rt.info.rasterizedMaxVertexCount = 1u << 18;
    rt.info.rasterizedMaxIndexCount = 1u << 19;
    rt.info.rasterizedVertexColorGamma = QR_TRUE;
    rt.info.rasterizedSkyCubemapSize = 64;
    rt.info.maxTextureCount = 256;
    rt.info.textureSamplerForceMinificationFilterLinear = QR_TRUE;
    rt.info.textureSamplerForceNormalMapFilterLinear = QR_TRUE;
    rt.info.originalAlbedoAlphaTextureIsSRGB = QR_TRUE;
    rt.info.originalRoughnessMetallicEmissionTextureIsSRGB = QR_FALSE;
    rt.info.originalNormalTextureIsSRGB = QR_FALSE;
    rt.info.overridenAlbedoAlphaTextureIsSRGB = QR_TRUE;
    rt.info.overridenRoughnessMetallicEmissionTextureIsSRGB = QR_FALSE;
    rt.info.overridenNormalTextureIsSRGB = QR_FALSE;
#ifdef _WIN32
    rt.surface.hinstance = GetModuleHandleW(nullptr);
    rt.surface.hwnd = rt.window.handle;
    rt.info.pWin32SurfaceInfo = &rt.surface;
#else
    rt.surface.dpy = rt.window.display;
    rt.surface.window = rt.window.handle;
    rt.info.pXlibSurfaceCreateInfo = &rt.surface;
#endif
}

bool CheckLiveContextContract(LiveTestRuntime &rt,
                              const qray::QrayGpuContractInfo *&contractInfo,
                              bool &fellBackDedicated)
{
    std::string compatError;
    if (!CheckCond(d3gpu::CheckD3GpuContractCompatibility(&contractInfo, compatError),
                   "CheckD3GpuContractCompatibility on host production path"))
    {
        return false;
    }

    d3gpu::D3GpuRequirementsConfig reqCfg;
    reqCfg.minFramesInFlight = 2;
    std::string createDiag;
    const QrResult createRes = d3gpu::CreateD3InstanceWithGpuRequirements(
        rt.info, reqCfg, &rt.instance, &fellBackDedicated, createDiag);
    if (!CheckCond(createRes == QR_SUCCESS && rt.instance != nullptr,
                   "CreateD3InstanceWithGpuRequirements creates shared-device instance"))
    {
        if (!createDiag.empty())
        {
            std::fprintf(stderr, "  diagnostic: %s\n", createDiag.c_str());
        }
        return false;
    }

    std::string contextError;
    if (!CheckCond(d3gpu::AcquireAndValidateD3GpuContext(rt.instance, rt.gpuCtx, contextError),
                   "AcquireAndValidateD3GpuContext retrieves borrowed NVRHI/Vulkan handles"))
    {
        if (!contextError.empty())
        {
            std::fprintf(stderr, "  context error: %s\n", contextError.c_str());
        }
        return false;
    }
    return true;
}

bool CheckLiveContractRejections(const LiveTestRuntime &rt)
{
    qray::QrayGpuContext badHeaderCtx = {};
    badHeaderCtx.header = { 0, qray::kGpuContextContractVersion };
    const bool badHeaderRejected =
        (qray::qrGetGpuContext(rt.instance, &badHeaderCtx) == QR_WRONG_ARGUMENT);
    qray::QrayGpuFrameHooks badHooks = {};
    badHooks.header = { sizeof(qray::QrayGpuFrameHooks), qray::kGpuContextContractVersion };
    badHooks.reserved = 1;
    const bool badHooksRejected =
        (qray::qrSetGpuFrameHooks(rt.instance, &badHooks) == QR_WRONG_ARGUMENT);
    if (!CheckCond(badHeaderRejected && badHooksRejected,
                   "qrGetGpuContext and qrSetGpuFrameHooks reject malformed headers on live instance"))
    {
        return false;
    }

    const VkQueue extraQueue = d3gpu::QueryD3SecondaryQueue(
        rt.gpuCtx, rt.gpuCtx.nativeVulkan.graphicsQueueFamily,
        rt.gpuCtx.nativeVulkan.graphicsQueueCount + 4u, rt.gpuCtx.nativeVulkan.graphicsQueueCount);
    return CheckCond(extraQueue == VK_NULL_HANDLE,
                     "QueryD3SecondaryQueue returns VK_NULL_HANDLE for out-of-range index");
}

bool CreateLiveTestInstance(LiveTestRuntime &rt,
                            const LiveTestConfig &cfg,
                            const char *tag,
                            std::atomic<uint32_t> &validationErrors)
{
    if (!CheckCond(rt.window.Create(), "create hidden X11/Win32 test window"))
    {
        return false;
    }

    rt.validationCfg = std::make_unique<ScopedVulkanValidationConfig>(tag);
    if (!rt.validationCfg->IsActive())
    {
        std::fprintf(stderr, "[FAIL] VK_LAYER_KHRONOS_validation must be available and enabled\n");
        return false;
    }

    FillInstanceInfo(rt, cfg, validationErrors);

    const qray::QrayGpuContractInfo *contractInfo = nullptr;
    bool fellBackDedicated = false;
    if (!CheckLiveContextContract(rt, contractInfo, fellBackDedicated))
    {
        return false;
    }
    if (!CheckLiveContractRejections(rt))
    {
        return false;
    }

    std::string ctrlError;
    if (!CheckCond(rt.controller.Init(rt.gpuCtx, true, ctrlError),
                   "D3SharedGpuContextController allocates host NVRHI buffers on context.pDevice"))
    {
        if (!ctrlError.empty())
        {
            std::fprintf(stderr, "  controller error: %s\n", ctrlError.c_str());
        }
        return false;
    }
    return true;
}

bool UploadLiveTestScene(QrInstance instance, QrMaterial &outMaterial)
{
    QrSpatialConvention conv = {};
    conv.size = sizeof(QrSpatialConvention);
    conv.version = QR_SPATIAL_CONVENTION_VERSION;
    conv.sceneXAxis = QR_AXIS_POSITIVE_X;
    conv.sceneYAxis = QR_AXIS_POSITIVE_Y;
    conv.sceneZAxis = QR_AXIS_POSITIVE_Z;
    conv.hostIsRightHanded = QR_TRUE;
    if (!CheckCond(qrSetSpatialConvention(instance, &conv) == QR_SUCCESS,
                   "qrSetSpatialConvention succeeds through live GPU context instance"))
    {
        return false;
    }

    const uint8_t albedo[16] = {
        220, 190, 150, 255, 90, 80, 70, 255,
        90, 80, 70, 255, 220, 190, 150, 255,
    };
    QrMaterialCreateInfo matInfo = {};
    matInfo.size = { 2, 2 };
    matInfo.textures.pDataAlbedoAlpha = albedo;
    matInfo.filter = QR_SAMPLER_FILTER_NEAREST;
    matInfo.addressModeU = QR_SAMPLER_ADDRESS_MODE_REPEAT;
    matInfo.addressModeV = QR_SAMPLER_ADDRESS_MODE_REPEAT;
    if (!CheckCond(qrCreateMaterial(instance, &matInfo, &outMaterial) == QR_SUCCESS,
                   "qrCreateMaterial succeeds"))
    {
        return false;
    }

    QrVertex quad[4] = {};
    const float quadPos[4][3] = {
        { -2.0f, 0.0f, -1.5f },
        { 2.0f, 0.0f, -1.5f },
        { 2.0f, 0.0f, 1.5f },
        { -2.0f, 0.0f, 1.5f },
    };
    for (int i = 0; i < 4; ++i)
    {
        quad[i] = {};
        quad[i].position[0] = quadPos[i][0];
        quad[i].position[1] = quadPos[i][1];
        quad[i].position[2] = quadPos[i][2];
        quad[i].normal[2] = 1.0f;
        quad[i].texCoord[0] = (i == 1 || i == 2) ? 1.0f : 0.0f;
        quad[i].texCoord[1] = (i == 2 || i == 3) ? 1.0f : 0.0f;
        quad[i].packedColor = 0xFFFFFFFFu;
    }
    const uint32_t quadIdx[6] = { 0, 1, 2, 0, 2, 3 };

    QrTransform identity = {};
    MakeIdentityTransform(identity);
    QrGeometryUploadInfo geom = {};
    geom.uniqueID = 1;
    geom.flags = QR_GEOMETRY_UPLOAD_GENERATE_NORMALS_BIT;
    geom.geomType = QR_GEOMETRY_TYPE_STATIC;
    geom.passThroughType = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    geom.visibilityType = QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0;
    geom.vertexCount = 4;
    geom.pVertices = quad;
    geom.indexCount = 6;
    geom.pIndices = quadIdx;
    geom.layerColors[0] = { 1.0f, 1.0f, 1.0f, 1.0f };
    geom.layerBlendingTypes[0] = QR_GEOMETRY_MATERIAL_BLEND_TYPE_OPAQUE;
    geom.geomMaterial.layerMaterials[0] = outMaterial;
    geom.defaultRoughness = 0.8f;
    geom.transform = identity;

    QrDirectionalLightUploadInfo sun = {};
    sun.uniqueID = 10;
    sun.color = { 3.0f, 3.0f, 3.0f };
    sun.direction = { 0.3f, 0.4f, 0.8f };
    sun.angularDiameterDegrees = 0.5f;

    return CheckCond(qrBeginStaticGeometries(instance) == QR_SUCCESS &&
                         qrUploadGeometry(instance, &geom) == QR_SUCCESS &&
                         qrUploadDirectionalLight(instance, &sun) == QR_SUCCESS &&
                         qrSubmitStaticGeometries(instance) == QR_SUCCESS,
                     "upload static geometry and directional light");
}

bool StartLiveFrame(QrInstance instance, QrPresentMode preferredMode, const char *label)
{
    QrStartFrameInfo start = {};
    start.presentMode = preferredMode;
    start.maxFrameLatency = 1;
    start.hasFocus = 1;
    QrResult startRes = qrStartFrame(instance, &start);
    if (startRes == QR_FEATURE_UNAVAILABLE)
    {
        start.presentMode = QR_PRESENT_MODE_VSYNC;
        startRes = qrStartFrame(instance, &start);
    }
    return Check(startRes, label);
}

bool RenderVsyncFrame(QrInstance instance, const QrDrawFrameInfo &draw,
                      const char *startLabel, const char *drawLabel)
{
    return StartLiveFrame(instance, QR_PRESENT_MODE_VSYNC, startLabel) &&
           Check(qrDrawFrame(instance, &draw), drawLabel);
}

bool RunCaptureFrames(LiveTestRuntime &rt, LiveDrawSetup &drawSetup,
                      std::vector<CaptureRecord> &captures)
{
    auto sink = [&captures](const d3gpu::D3CaptureRequest &req, const std::vector<uint8_t> &rgba) {
        CaptureRecord rec;
        rec.name = req.imageName;
        rec.width = req.width;
        rec.height = req.height;
        for (size_t i = 0; i + 3 < rgba.size(); i += 4)
        {
            if (rgba[i] != 0 || rgba[i + 1] != 0 || rgba[i + 2] != 0)
            {
                rec.hasNonZeroPixel = true;
                break;
            }
        }
        captures.push_back(rec);
    };

    for (uint32_t frame = 0; frame < 10; ++frame)
    {
        if (!StartLiveFrame(rt.instance, QR_PRESENT_MODE_IMMEDIATE, "qrStartFrame"))
        {
            return false;
        }
        (void)qrAcquireFrame(rt.instance);
        drawSetup.TryBindReadbackResolution(rt.instance);

        if (frame == 1)
        {
            rt.controller.QueueCopyRender("_scratch", 256, 128);
            rt.controller.QueueCopyRender("_accum", 128, 128);
        }

        if (!Check(qrDrawFrame(rt.instance, &drawSetup.draw), "qrDrawFrame"))
        {
            return false;
        }

        if (frame >= 1 && frame <= 5)
        {
            rt.controller.DrainCompletedCaptures(sink, false);
        }
    }
    return true;
}

bool VerifyLiveCaptureRecords(const LiveTestRuntime &rt,
                              const std::vector<CaptureRecord> &captures)
{
    if (!CheckCond(rt.controller.BeforeRendererCalls() >= 10u &&
                       rt.controller.BeforePresentCalls() >= 10u,
                   "both BeforeRenderer and BeforePresent phases fire every rendered frame"))
    {
        return false;
    }
    return CheckCond(captures.size() == 2u &&
                         captures[0].name == "_scratch" && captures[0].width == 256 &&
                         captures[0].height == 128 &&
                         captures[1].name == "_accum" && captures[1].width == 128 &&
                         captures[1].height == 128 &&
                         captures[0].hasNonZeroPixel && captures[1].hasNonZeroPixel,
                     "host NVRHI staging capture drains real non-zero pOutputColor pixels to both _scratch and _accum");
}

bool VerifyLiveHookToggle(LiveTestRuntime &rt, const QrDrawFrameInfo &draw)
{
    if (!CheckCond(rt.controller.SyncFrameHooksOutsideFrame(rt.instance, false, false, nullptr),
                   "uninstall qrSetGpuFrameHooks outside frame"))
    {
        return false;
    }
    const uint64_t brBeforeUnhooked = rt.controller.BeforeRendererCalls();
    const uint64_t bpBeforeUnhooked = rt.controller.BeforePresentCalls();
    for (int i = 0; i < 2; ++i)
    {
        if (!RenderVsyncFrame(rt.instance, draw, "qrStartFrame while unhooked",
                              "qrDrawFrame while unhooked"))
        {
            return false;
        }
    }
    if (!CheckCond(rt.controller.BeforeRendererCalls() == brBeforeUnhooked &&
                       rt.controller.BeforePresentCalls() == bpBeforeUnhooked,
                   "unhooked frames do not invoke GPU frame callbacks (parallel RT path preserved)"))
    {
        return false;
    }

    if (!CheckCond(rt.controller.SyncFrameHooksOutsideFrame(rt.instance, false, true, nullptr),
                   "reinstall qrSetGpuFrameHooks outside frame"))
    {
        return false;
    }
    if (!RenderVsyncFrame(rt.instance, draw, "qrStartFrame after rehook",
                          "qrDrawFrame after rehook"))
    {
        return false;
    }
    return CheckCond(rt.controller.BeforeRendererCalls() > brBeforeUnhooked &&
                         rt.controller.BeforePresentCalls() > bpBeforeUnhooked,
                     "reinstalled hooks fire again on subsequent frame");
}

bool TeardownLiveTest(LiveTestRuntime &rt)
{
    rt.controller.Shutdown(rt.instance);
    if (!CheckCond(!rt.controller.IsInitialized() &&
                       rt.controller.HasCrashSafeInvalidHandles() &&
                       !rt.controller.IsHooked(),
                   "Shutdown releases host NVRHI resources, unhooks and invalidates borrowed context before qrDestroyInstance"))
    {
        return false;
    }
    if (!Check(qrDestroyInstance(rt.instance), "qrDestroyInstance"))
    {
        return false;
    }
    rt.instance = nullptr;
    rt.window.Destroy();
    return true;
}

bool RunSingleCycle(const char *tag, const LiveTestConfig &cfg,
                    std::atomic<uint32_t> &validationErrors)
{
    LiveTestRuntime rt;
    if (!CreateLiveTestInstance(rt, cfg, tag, validationErrors))
    {
        return false;
    }

    QrMaterial material = QR_NO_MATERIAL;
    if (!UploadLiveTestScene(rt.instance, material))
    {
        return false;
    }
    if (!CheckCond(rt.controller.SyncFrameHooksOutsideFrame(rt.instance, false, true, nullptr),
                   "install qrSetGpuFrameHooks outside frame on owner thread"))
    {
        return false;
    }

    LiveDrawSetup drawSetup;
    std::vector<CaptureRecord> captures;
    if (!RunCaptureFrames(rt, drawSetup, captures))
    {
        return false;
    }
    if (!VerifyLiveCaptureRecords(rt, captures))
    {
        return false;
    }
    if (!VerifyLiveHookToggle(rt, drawSetup.draw))
    {
        return false;
    }
    return TeardownLiveTest(rt);
}

} // namespace

int main(int argc, char **argv)
{
    LiveTestConfig cfg;
    if (!ResolveLiveTestConfig(argc, argv, cfg))
    {
        return 1;
    }

    std::atomic<uint32_t> validationErrors{ 0u };

    if (!RunSingleCycle("cycle1", cfg, validationErrors))
    {
        std::fprintf(stderr, "D3 GPU CONTEXT LIVE TEST FAILED (cycle1)\n");
        return 1;
    }
    // Second full create -> destroy cycle validates vid_restart / window recreation safety.
    if (!RunSingleCycle("cycle2", cfg, validationErrors))
    {
        std::fprintf(stderr, "D3 GPU CONTEXT LIVE TEST FAILED (cycle2)\n");
        return 1;
    }

    const uint32_t errs = validationErrors.load(std::memory_order_relaxed);
    if (errs != 0u)
    {
        std::fprintf(stderr, "D3 GPU CONTEXT LIVE TEST FAILED: %u Vulkan validation error(s)\n", errs);
        return 1;
    }

    std::printf("\nD3 GPU CONTEXT LIVE TEST PASSED (0 Vulkan validation errors)\n");
    return 0;
}
