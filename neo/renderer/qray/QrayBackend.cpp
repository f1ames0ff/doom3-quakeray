#include "sys/platform.h"
#include "sys/sys_public.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/Session.h"
#include "renderer/tr_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/Image.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayGpuContext.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayConsole.h"
#include "renderer/qray/QrayDecals.h"
#include "renderer/qray/QrayScene.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayEffects.h"
#include "renderer/qray/QrayGameplayFxInternal.h"
#include "renderer/qray/QrayLights.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayProfiler.h"
#include "renderer/qray/D3Culling.h"
#include "renderer/qray/D3DynamicWinding.h"
#include "renderer/qray/D3EditorAdapter.h"
#include "renderer/qray/D3ImageDecoder.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/D3ScreenEffects.h"
#include "renderer/qray/D3SpatialHelpers.h"
#include "renderer/qray/D3WorkerPool.h"
#include "sys/sys_imgui.h"
#include "sys/qray_surface_x11.h"

#include <qray/qray.h>
#include <qray/profiler.h>
#include <EditorDtalPipeline.h>
#include <EditorSceneRuntime.h>
#include <EditorSettings.h>
#include <EditorSpatial.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include "sys/posix/posix_public.h"
#endif

idCVar r_backend("r_backend", "qray", CVAR_RENDERER | CVAR_ARCHIVE,
                 "rendering backend: qray (Vulkan path tracer) or opengl");
idCVar r_qrayNoTextures("r_qrayNoTextures", "0", CVAR_RENDERER,
                        "render QuakeRay lighting with flat white albedo (gray mode)");
idCVar r_qrayLegacyCopyRender("r_qrayLegacyCopyRender", "0", CVAR_RENDERER | CVAR_ARCHIVE,
                              "allow legacy RC_COPY_RENDER framebuffer readbacks (0=disabled, use native RT post-effects)");
idCVar r_qrayPresentMode("r_qrayPresentMode", "-1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
                         "QuakeRay present mode: -1=auto from r_swapInterval, 0=mailbox, 1=vsync, 2=adaptive, 3=immediate",
                         -1, 3);

namespace
{

bool g_useQuakeRay = true;
QrInstance g_instance = nullptr;
QrMaterial g_whiteMaterial = QR_NULL_HANDLE;
bool g_frameStarted = false;
bool g_main3DViewUploadedThisFrame = false;
std::array<float, 3> g_smokeWindDir = kD3DefaultSmokeWindDir;
bool g_presentFallbackLogged = false;
bool g_cmdRegistered = false;
bool g_inExecuteBackEnd = false;
D3SingleSlotWorker g_acquireWorker;
D3ParallelWorkerPool g_uploadWorkerPool;

struct ScopedBackEndGuard
{
    explicit ScopedBackEndGuard(bool &flag) : m_flag(flag) { m_flag = true; }
    ~ScopedBackEndGuard() { m_flag = false; }
    bool &m_flag;
};

struct Main3DViewSnapshot
{
    bool active = false;
    bool hasPose = false;
    float origin[3] = {};
    float forward[3] = { 1.0f, 0.0f, 0.0f };
    float right[3] = { 0.0f, -1.0f, 0.0f };
    float up[3] = { 0.0f, 0.0f, 1.0f };
    float fovXDeg = 90.0f;
    float fovYDeg = 73.74f;
    float floatTime = 0.0f;
    bool cramZNear = false;
};

Main3DViewSnapshot g_main3DView;

EditorFrameParams g_frameParams;
D3QrayScreenPostState g_screenEffects;
QrPostEffectsGameplayFeedback g_frameGameplayFeedback{};
QrPostEffectColorTint g_frameColorTint{};
QrPostEffectWaves g_frameWaves{};
float g_prevFrameTime = -1.0f;
int g_prevViewId = -1;

// Persistent host readback buffer kept alive strictly longer than QrInstance (Pitfall 27).
std::vector<uint8_t> g_readbackPixels;
bool g_readbackPendingRequest = false;
bool g_readbackInFlight = false;
uint64_t g_readbackRequestId = 0;
uint32_t g_readbackW = 0;
uint32_t g_readbackH = 0;
uint32_t g_readbackPitch = 0;

struct CpuBackEndStageTimings
{
    double sceneMs = 0.0;
    double dynMs = 0.0;
    double physMs = 0.0;
    double lightsMs = 0.0;
    double fxMs = 0.0;
    double audioMs = 0.0;
    double drawMs = 0.0;
};

CpuBackEndStageTimings g_cpuStageTimings;
D3CullingStats g_lastCullingStats{};

double ElapsedMs(std::chrono::steady_clock::time_point start,
                 std::chrono::steady_clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

void Cmd_QrayStats_f(const idCmdArgs &args)
{
    if (!common)
    {
        return;
    }
    if (!g_instance)
    {
        common->Printf("QuakeRay: instance not initialized (r_backend=%s)\n", r_backend.GetString());
        return;
    }

    if (args.Argc() >= 2)
    {
        QrayProfiler_SetOverlayEnabled(atoi(args.Argv(1)) != 0);
    }
    else
    {
        QrayProfiler_ToggleOverlay();
    }
    common->Printf("QuakeRay profiler overlay: %s (tab %d)\n",
                   QrayProfiler_IsOverlayEnabled() ? "on" : "off", QrayProfiler_GetTab());

    const bool hasFsr4Up =
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR4) == QR_TRUE;
    const bool hasFsr3Up =
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR3) == QR_TRUE;
    const bool hasDlss =
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_NVIDIA_DLSS) == QR_TRUE;

    common->Printf("QuakeRay ABI=%s SDK=%s upscalers=[FSR4=%d FSR3=%d DLSS=%d] FG4=Not supported on Linux\n",
                   QR_API_VERSION, QR_SDK_VERSION, hasFsr4Up ? 1 : 0, hasFsr3Up ? 1 : 0,
                   hasDlss ? 1 : 0);

    QrFrameStats fs{};
    if (qrGetFrameStatsEx(g_instance, &fs) == QR_SUCCESS)
    {
        common->Printf("  Frame: fps=%.1f gpu=%.2fms rays=%u api(geom=%u,rast=%u,lights=%u) dynBlas=%u\n",
                       static_cast<float>(fs.fpsX10) * 0.1f, fs.gpuFrameMs, fs.raysTotal,
                       fs.apiCallsGeometry, fs.apiCallsRasterized, fs.apiCallsLights,
                       fs.dynamicBlasBuilds);
    }

    QrLightGridStats lg{};
    if (qrGetLightGridStats(g_instance, &lg) == QR_SUCCESS)
    {
        common->Printf("  LightGrid: enabled=%u sources=%u occupied=%u/%u fast=%u tail=%u build=%.2fms\n",
                       lg.enabled, lg.sources, lg.occupiedCells, lg.cells, lg.fastEntries,
                       lg.tailEntries, static_cast<double>(lg.buildMs));
    }

    QrIdTech8GpuTimings t8{};
    if (qrGetIdTech8GpuTimings(g_instance, &t8) == QR_SUCCESS && t8.valid)
    {
        common->Printf("  GPU(idTech8): total=%.2fms async=%u debugFlags=0x%x fbMB=%.1f\n",
                       static_cast<double>(t8.frameTotalMs),
                       static_cast<unsigned>(t8.asyncComputeActive),
                       static_cast<unsigned>(QrayConsole_GetDebugDrawFlags()),
                       static_cast<double>(t8.framebufferAllocatedBytes) / (1024.0 * 1024.0));
        common->Printf("    LG=%.2fms LV(trace=%.2f shade=%.2f integ=%.2f) WRC=%.2fms FG=%.2fms GIDen=%.2fms GIUp=%.2fms\n",
                       static_cast<double>(t8.lightGridMs),
                       static_cast<double>(t8.lightVolumeTraceMs),
                       static_cast<double>(t8.lightVolumeShadeMs),
                       static_cast<double>(t8.lightVolumeIntegrateMs),
                       static_cast<double>(t8.wrcWarmupMs),
                       static_cast<double>(t8.finalGatherMs),
                       static_cast<double>(t8.giDenoiseMs),
                       static_cast<double>(t8.giUpscaleMs));
        common->Printf("    IndSpec(hiz=%.2f trace=%.2f up=%.2f) SSDO(trace=%.2f den=%.2f) Frox=%.2fms Direct=%.2fms Compose=%.2fms\n",
                       static_cast<double>(t8.indSpecHiZMs),
                       static_cast<double>(t8.indSpecTraceMs),
                       static_cast<double>(t8.indSpecUpscaleMs),
                       static_cast<double>(t8.ssdoTraceMs),
                       static_cast<double>(t8.ssdoDenoiseMs),
                       static_cast<double>(t8.froxelsMs),
                       static_cast<double>(t8.directRestirMs),
                       static_cast<double>(t8.streamlinedComposeMs));
    }

    if (fs.gpuTimingValid)
    {
        common->Printf("  GPU(passes):");
        for (uint32_t i = 0; i < QR_GPU_PASS_COUNT; ++i)
        {
            const char *passName = qrGetGpuPassName(i);
            common->Printf(" %s=%.2fms", (passName && passName[0]) ? passName : "?", fs.gpuPassMs[i]);
        }
        common->Printf("\n");
    }

    QrComposePostGpuTimings cp{};
    if (qrGetComposePostGpuTimings(g_instance, &cp) == QR_SUCCESS && cp.valid)
    {
        common->Printf("  GPU(Compose): temp=%.2fms atrous=%.2fms overlay=%.2fms optical=%.2fms post=%.2fms copy=%.2fms\n",
                       cp.composeTemporalMs, cp.composeAtrousMs, cp.composeOverlayMs,
                       cp.composeOpticalMs, cp.postFinishMs, cp.postCopyMs);
    }

    if (fs.cpuTimingValid)
    {
        common->Printf("  CPU(sdk):");
        for (uint32_t i = 0; i < QR_CPU_PASS_COUNT; ++i)
        {
            const char *passName = qrGetCpuPassName(i);
            common->Printf(" %s=%.2fms", (passName && passName[0]) ? passName : "?", fs.cpuPassMs[i]);
        }
        common->Printf("\n");
    }

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    uint64_t ignoreFpvLightId = 0ull;
    QrayLights_GetIgnoreFpvShadowLightId(&ignoreFpvLightId);
    common->Printf("  Scene: staticSurfs=%zu overlays=%zu bakedStatic=%zu lastDynSurfs=%u rigidHits=%u instanced=%u rigidCache=%u fpvSurfs=%u lastFx=%u staticAreaLights=%zu dynAreaLights=%zu authoredLights=%zu lastLights=%u fogVols=%u skyCubemap=%d ignoreFpvLight=%llu worldReady=%d tonemap=%s minLum=%.3f skyType=%d\n",
                   rt.scene.surfaces.size(), rt.scene.overlaySurfaces.size(),
                   QrayScene_GetBakedStaticEntityCount(),
                   QrayDynamics_GetLastUploadedSurfaces(),
                   QrayDynamics_GetLastRigidCachedSurfaces(),
                   QrayDynamics_GetLastInstancedSurfaces(),
                   QrayDynamics_GetCachedRigidMeshCount(),
                   QrayDynamics_GetLastUploadedFpvSurfaces(),
                   QrayEffects_GetLastUploadedEffects(), rt.emissiveLights.size(),
                   QrayDynamics_GetEmissiveLights().size(),
                   rt.scene.lights.size() + rt.customLights.size(),
                   QrayLights_GetLastUploadedLights(),
                   QrayLights_GetLastUploadedFogVolumes(),
                   QrayScene_HasSkyCubemap() ? 1 : 0,
                   static_cast<unsigned long long>(ignoreFpvLightId),
                   QrayScene_HasLoadedWorld() ? 1 : 0,
                   QrayScene_GetTonemapName(), QrayScene_GetMinLuminance(), rt.settings.skyType);
    common->Printf("  CPU(bk): scene=%.2fms dyn=%.2fms phys=%.2fms lights=%.2fms fx=%.2fms audio=%.2fms draw=%.2fms\n",
                   g_cpuStageTimings.sceneMs, g_cpuStageTimings.dynMs,
                   g_cpuStageTimings.physMs, g_cpuStageTimings.lightsMs,
                   g_cpuStageTimings.fxMs, g_cpuStageTimings.audioMs,
                   g_cpuStageTimings.drawMs);
    common->Printf("  Cull: stDtal=%u/%u dynDtal=%u/%u authL=%u/%u d3L=%u/%u ov=%u/%u dyn=%u/%u offSkinSkip=%u fx=%u/%u\n",
                   g_lastCullingStats.keptStaticDtal, g_lastCullingStats.totalStaticDtal,
                   g_lastCullingStats.keptDynDtal, g_lastCullingStats.totalDynDtal,
                   g_lastCullingStats.keptAuthoredLights, g_lastCullingStats.totalAuthoredLights,
                   g_lastCullingStats.keptD3Lights, g_lastCullingStats.totalD3Lights,
                   g_lastCullingStats.keptStaticOverlays, g_lastCullingStats.totalStaticOverlays,
                   g_lastCullingStats.keptDynEntities, g_lastCullingStats.totalDynEntities,
                   g_lastCullingStats.skippedOffscreenSkin,
                   g_lastCullingStats.keptFx, g_lastCullingStats.totalFx);
    common->Printf("  Profiler: overlay=%d tab=%d record=%d scopes=%u counters=%u\n",
                   QrayProfiler_IsOverlayEnabled() ? 1 : 0, QrayProfiler_GetTab(),
                   qrProfilerRecordActive() == QR_TRUE ? 1 : 0,
                   qrProfilerGetScopeCount(), qrProfilerGetCounterCount());
    QrayGpuContext_PrintSummary();
}

void Cmd_QrayGpuInfo_f(const idCmdArgs &)
{
    QrayGpuContext_PrintSummary();
}

void Cmd_QrayProbe_f(const idCmdArgs &)
{
    if (!common)
    {
        return;
    }
    if (!g_main3DView.hasPose || !QrayScene_HasLoadedWorld())
    {
        common->Printf("qray_probe: no active 3D QuakeRay view/world\n");
        return;
    }

    D3SceneProbeHit hit;
    const bool ok = ProbeD3EditorSceneRay(QrayScene_GetRuntime().scene, g_main3DView.origin,
                                          g_main3DView.forward, 32768.0f, hit);
    common->Printf("qray_probe: origin=(%.1f,%.1f,%.1f) dir=(%.2f,%.2f,%.2f) camLeaf=%d camCluster=%d\n",
                   g_main3DView.origin[0], g_main3DView.origin[1], g_main3DView.origin[2],
                   g_main3DView.forward[0], g_main3DView.forward[1], g_main3DView.forward[2],
                   hit.camLeaf, hit.camCluster);
    if (!ok)
    {
        common->Printf("  MISS\n");
    }
    else
    {
        common->Printf("  HIT dist=%.1fu (%.2fm) surf=%zu mat='%s' flags=[sky=%d water=%d glass=%d alpha=%d emis=%d] pos=(%.1f,%.1f,%.1f) n=(%.2f,%.2f,%.2f) hitLeaf=%d hitCluster=%d\n",
                       hit.distanceUnits, EditorMetersLength(hit.distanceUnits),
                       hit.surfaceIndex, hit.textureName.c_str(),
                       hit.isSky ? 1 : 0, hit.isWater ? 1 : 0, hit.isGlass ? 1 : 0,
                       hit.isAlphaTested ? 1 : 0, hit.isEmissive ? 1 : 0,
                       hit.hitPoint[0], hit.hitPoint[1], hit.hitPoint[2],
                       hit.hitNormal[0], hit.hitNormal[1], hit.hitNormal[2],
                       hit.hitLeaf, hit.hitCluster);
    }

    if (g_instance)
    {
        QrLightGridStats lg{};
        if (qrGetLightGridStats(g_instance, &lg) == QR_SUCCESS)
        {
            common->Printf("  LightGrid: enabled=%u sources=%u occupied=%u/%u fast=%u tail=%u\n",
                           lg.enabled, lg.sources, lg.occupiedCells, lg.cells,
                           lg.fastEntries, lg.tailEntries);
            if (lg.enabled && lg.cells > 0u && lg.occupiedCells > 0u)
            {
                uint64_t listIds[32] = {};
                uint32_t listCount = 0u;
                uint32_t probeCell = 0u;
                bool foundCell = false;
                const uint32_t scanLimit = std::min<uint32_t>(lg.cells, 4096u);
                for (uint32_t c = 0u; c < scanLimit && !foundCell; ++c)
                {
                    listCount = 0u;
                    if (qrGetLightGridList(g_instance, c, listIds, 32u, &listCount) == QR_SUCCESS &&
                        listCount > 0u)
                    {
                        probeCell = c;
                        foundCell = true;
                    }
                }
                if (!foundCell)
                {
                    listCount = 0u;
                    qrGetLightGridList(g_instance, 0u, listIds, 32u, &listCount);
                    probeCell = 0u;
                }
                QrLightGridTailEntry tailEntries[16] = {};
                float tailBeta = 0.0f;
                uint32_t tailCount = 0u;
                qrGetLightGridTail(g_instance, probeCell, tailEntries, &tailBeta, 16u, &tailCount);
                common->Printf("  LightGridSample: cell=%u fast=%u tail=%u beta=%.4f",
                               probeCell, listCount, tailCount,
                               static_cast<double>(tailBeta));
                if (listCount > 0u)
                {
                    common->Printf(" ids=[");
                    for (uint32_t k = 0u; k < std::min<uint32_t>(listCount, 4u); ++k)
                    {
                        common->Printf("%s0x%llx", k ? "," : "",
                                       static_cast<unsigned long long>(listIds[k]));
                    }
                    common->Printf("]");
                }
                common->Printf("\n");
            }
        }
    }
}

void QrayPrintCallback(const char *pMessage, void *)
{
    if (pMessage && pMessage[0] != '\0')
    {
        // Use Sys_Printf directly so SDK logs cannot re-enter PacifierUpdate/UpdateScreen.
        Sys_Printf("[QuakeRay] %s\n", pMessage);
    }
}

struct QrayOpenedFileHandle
{
    void *fsBuffer = nullptr;
    std::vector<uint8_t> diskBytes;
};

void QrayOpenFileCallback(const char *pFilePath, void *, const void **ppOutData,
                          uint32_t *pOutDataSize, void **ppOutFileUserHandle)
{
    *ppOutData = nullptr;
    *pOutDataSize = 0;
    *ppOutFileUserHandle = nullptr;
    if (!pFilePath || pFilePath[0] == '\0')
    {
        return;
    }

    std::error_code ec;
    if (std::filesystem::is_regular_file(pFilePath, ec))
    {
        std::ifstream f(pFilePath, std::ios::binary | std::ios::ate);
        if (f)
        {
            const std::streamsize sz = f.tellg();
            if (sz > 0)
            {
                auto *handle = new QrayOpenedFileHandle();
                handle->diskBytes.resize(static_cast<size_t>(sz));
                f.seekg(0, std::ios::beg);
                if (f.read(reinterpret_cast<char *>(handle->diskBytes.data()), sz))
                {
                    *ppOutData = handle->diskBytes.data();
                    *pOutDataSize = static_cast<uint32_t>(handle->diskBytes.size());
                    *ppOutFileUserHandle = handle;
                    return;
                }
                delete handle;
            }
        }
    }

    if (fileSystem)
    {
        void *buf = nullptr;
        const int len = fileSystem->ReadFile(pFilePath, &buf, nullptr);
        if (buf && len > 0)
        {
            auto *handle = new QrayOpenedFileHandle();
            handle->fsBuffer = buf;
            *ppOutData = buf;
            *pOutDataSize = static_cast<uint32_t>(len);
            *ppOutFileUserHandle = handle;
        }
    }
}

void QrayCloseFileCallback(void *pFileUserHandle, void *)
{
    auto *handle = static_cast<QrayOpenedFileHandle *>(pFileUserHandle);
    if (!handle)
    {
        return;
    }
    if (handle->fsBuffer && fileSystem)
    {
        fileSystem->FreeFile(handle->fsBuffer);
    }
    delete handle;
}

QrSamplerFilter MapD3Filter(textureFilter_t filter)
{
    return (filter == TF_NEAREST) ? QR_SAMPLER_FILTER_NEAREST : QR_SAMPLER_FILTER_LINEAR;
}

QrSamplerAddressMode MapD3AddressMode(textureRepeat_t repeat)
{
    switch (repeat)
    {
    case TR_REPEAT:
        return QR_SAMPLER_ADDRESS_MODE_REPEAT;
    case TR_CLAMP_TO_BORDER:
        return QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case TR_CLAMP_TO_ZERO:
    case TR_CLAMP_TO_ZERO_ALPHA:
    case TR_CLAMP:
    default:
        return QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

std::string EnsureTrailingSlash(std::string s)
{
    if (!s.empty() && s.back() != '/' && s.back() != '\\')
    {
        s.push_back('/');
    }
    return s;
}

void RebindFrameParamPointers(const EditorRenderSettings &settings)
{
    g_frameParams.postEffects.pChromaticAberration = &g_frameParams.chromaticAberration;
    g_frameParams.postEffects.pBloom = &g_frameParams.bloomEffect;
    g_frameParams.postEffects.pSharpen = &g_frameParams.sharpen;
    g_frameParams.postEffects.pVignette = &g_frameParams.vignette;
    g_frameParams.postEffects.pFilmGrain = &g_frameParams.filmGrain;
    g_frameParams.postEffects.pColorGrading = &g_frameParams.colorGrading;
    g_frameParams.postEffects.pDistortion = &g_frameParams.distortion;
    g_frameParams.postEffects.pMotionBlur = &g_frameParams.motionBlur;
    g_frameParams.postEffects.pWaterDrops = &g_frameParams.waterDrops;
    g_frameParams.postEffects.pBloodDrops = &g_frameParams.waterDrops;
    g_frameParams.postEffects.pAcidDrops = &g_frameParams.waterDrops;
    g_frameParams.postEffects.pUnderwater = &g_frameParams.underwater;
    g_frameParams.postEffects.localExposure = settings.localExposure;
}

bool BeginQrayFrame()
{
    if (!g_instance)
    {
        return false;
    }
    if (g_frameStarted)
    {
        return true;
    }
    if (qrIsSuspended(g_instance) == QR_TRUE || glConfig.vidWidth <= 0 || glConfig.vidHeight <= 0)
    {
        return false;
    }

    // Ensure no prior frame's async acquire is still running before qrStartFrame resets the gate.
    {
        const double waitStart = QrayProfiler_BeginWait();
        g_acquireWorker.WaitIdle();
        QrayProfiler_EndWait(waitStart);
    }

    QrStartFrameInfo startInfo{};
    const int explicitMode = r_qrayPresentMode.GetInteger();
    if (explicitMode >= 0)
    {
        switch (explicitMode)
        {
        case 0:
            startInfo.presentMode = QR_PRESENT_MODE_MAILBOX;
            break;
        case 1:
            startInfo.presentMode = QR_PRESENT_MODE_VSYNC;
            break;
        case 2:
            startInfo.presentMode = QR_PRESENT_MODE_ADAPTIVE;
            break;
        default:
            startInfo.presentMode = QR_PRESENT_MODE_IMMEDIATE;
            break;
        }
    }
    else
    {
        const int swapInterval = r_swapInterval.GetInteger();
        if (swapInterval > 0)
        {
            startInfo.presentMode = QR_PRESENT_MODE_VSYNC;
        }
        else if (swapInterval < 0)
        {
            startInfo.presentMode = QR_PRESENT_MODE_MAILBOX;
        }
        else
        {
            startInfo.presentMode = QR_PRESENT_MODE_IMMEDIATE;
        }
    }
    startInfo.maxFrameLatency = (startInfo.presentMode == QR_PRESENT_MODE_VSYNC) ? 1u : 0u;
    startInfo.requestShaderReload = QR_FALSE;
    startInfo.wantFullscreenExclusive = QR_FALSE;
    startInfo.hasFocus = QR_TRUE;

    const QrPresentMode requestedMode = startInfo.presentMode;
    const double waitToken = QrayProfiler_BeginWait();
    QrResult res = qrStartFrame(g_instance, &startInfo);
    if (res == QR_FEATURE_UNAVAILABLE &&
        (startInfo.presentMode == QR_PRESENT_MODE_MAILBOX ||
         startInfo.presentMode == QR_PRESENT_MODE_ADAPTIVE))
    {
        startInfo.presentMode = QR_PRESENT_MODE_IMMEDIATE;
        startInfo.maxFrameLatency = 0u;
        res = qrStartFrame(g_instance, &startInfo);
    }
    if (res == QR_FEATURE_UNAVAILABLE && startInfo.presentMode != QR_PRESENT_MODE_VSYNC)
    {
        startInfo.presentMode = QR_PRESENT_MODE_VSYNC;
        startInfo.maxFrameLatency = 1u;
        res = qrStartFrame(g_instance, &startInfo);
    }
    QrayProfiler_EndWait(waitToken);
    if (res == QR_SUCCESS && startInfo.presentMode != requestedMode && !g_presentFallbackLogged)
    {
        common->Warning("QuakeRay: presentMode=%d unavailable, falling back to %d\n",
                        static_cast<int>(requestedMode), static_cast<int>(startInfo.presentMode));
        g_presentFallbackLogged = true;
    }

    if (res != QR_SUCCESS)
    {
        if (res != QR_FRAME_NOT_READY)
        {
            common->Warning("QuakeRay: qrStartFrame returned %d\n", static_cast<int>(res));
        }
        return false;
    }

    g_frameStarted = true;
    QrInstance const inst = g_instance;
    g_acquireWorker.Dispatch([inst]() {
        const QrResult acqRes = qrAcquireFrame(inst);
        if (acqRes != QR_SUCCESS && acqRes != QR_FRAME_NOT_READY)
        {
            Sys_Printf("[QuakeRay] qrAcquireFrame returned %d\n", static_cast<int>(acqRes));
        }
    });
    return true;
}

void TryIssuePendingReadback()
{
    if (!g_readbackPendingRequest || !g_instance)
    {
        return;
    }

    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t pitch = 0;
    uint64_t bufSize = 0;
    if (qrGetFrameReadbackRequirements(g_instance, QR_FRAME_READBACK_FORMAT_RGBA8_UNORM, QR_TRUE,
                                       &w, &h, &pitch, &bufSize) != QR_SUCCESS ||
        w == 0 || h == 0 || pitch < w * 4u || bufSize == 0)
    {
        return;
    }

    if (g_readbackPixels.size() < static_cast<size_t>(bufSize))
    {
        g_readbackPixels.resize(static_cast<size_t>(bufSize), 0u);
    }

    QrFrameReadbackInfo info{};
    info.width = w;
    info.height = h;
    info.rowPitch = pitch;
    info.bufferSize = bufSize;
    info.format = QR_FRAME_READBACK_FORMAT_RGBA8_UNORM;
    info.includeUi = QR_TRUE;
    info.pDst = g_readbackPixels.data();
    info.frameId = QR_FRAME_ID_LATEST;

    uint64_t reqId = 0;
    const QrResult reqRes = qrRequestFrameReadback(g_instance, &info, &reqId);
    if (reqRes == QR_SUCCESS)
    {
        g_readbackRequestId = reqId;
        g_readbackW = w;
        g_readbackH = h;
        g_readbackPitch = pitch;
        g_readbackInFlight = true;
        g_readbackPendingRequest = false;
    }
    else if (reqRes == QR_READBACK_BUSY || reqRes == QR_FRAME_NOT_READY)
    {
        g_readbackPendingRequest = true;
    }
    else
    {
        common->Warning("QuakeRay: qrRequestFrameReadback returned %d\n", static_cast<int>(reqRes));
        g_readbackPendingRequest = false;
    }
}

void EndQrayFrameUiOnly()
{
    if (!g_instance || !g_frameStarted)
    {
        return;
    }

    static const float kIdentityView[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    const float sunDir[3] = { 0.0f, 0.0f, 1.0f };
    const float moonDir[3] = { 0.0f, 0.0f, -1.0f };
    const float viewerPos[3] = { 0.0f, 0.0f, 0.0f };

    if (!QrayScene_IsUploading())
    {
        QrayScene_SyncSettings();
    }
    const EditorRenderSettings &uiSettings = QrayScene_GetRuntime().settings;

    BuildEditorFrameParams(uiSettings, sunDir, moonDir, 0.0f, 0.0f, viewerPos, nullptr,
                           g_frameParams);
    RebindFrameParamPointers(uiSettings);
    float customMinLum = 0.0f;
    if (QrayScene_HasCustomMinLuminance(&customMinLum))
    {
        g_frameParams.tonemap.minAdaptedLuminance = customMinLum;
    }

    const uint32_t evenWidth = static_cast<uint32_t>(std::max(2, glConfig.vidWidth & ~1));
    const uint32_t height = static_cast<uint32_t>(std::max(1, glConfig.vidHeight));
    ApplyEditorResolutionParams(g_instance, uiSettings, evenWidth, height,
                                g_frameParams.resolution);

    QrDrawFrameInfo drawInfo{};
    std::memcpy(drawInfo.view, kIdentityView, sizeof(kIdentityView));
    drawInfo.worldUpVector = { { 0.0f, 0.0f, 1.0f } };
    drawInfo.fovYRadians = 1.04719755f;
    // Supply Quake-unit distances because EditorDrawFrame converts once at 40 u/m -> 0.05/250/250 m.
    drawInfo.cameraNear = 2.0f;
    drawInfo.cameraFar = 10000.0f;
    drawInfo.rayLength = 10000.0f;
    drawInfo.rayCullMaskWorld = QR_DRAW_FRAME_RAY_CULL_WORLD_0_BIT |
                                QR_DRAW_FRAME_RAY_CULL_WORLD_1_BIT |
                                QR_DRAW_FRAME_RAY_CULL_SKY_BIT;
    drawInfo.disableRayTracedGeometry = QR_FALSE;
    drawInfo.disableRasterization = QR_FALSE;
    drawInfo.currentTime = (com_renderTimeSec > 0.0)
                               ? com_renderTimeSec
                               : static_cast<double>(Sys_Milliseconds()) * 0.001;
    drawInfo.disableEyeAdaptation = g_frameParams.disableEyeAdaptation;
    drawInfo.forceAntiFirefly = g_frameParams.antifirefly;
    drawInfo.pRenderResolutionParams = &g_frameParams.resolution;
    g_frameParams.illumination.lightUniqueIdIgnoreFirstPersonViewerShadows = nullptr;
    drawInfo.pIlluminationParams = &g_frameParams.illumination;
    drawInfo.pVolumetricParams = &g_frameParams.volume;
    drawInfo.pTonemappingParams = &g_frameParams.tonemap;
    drawInfo.pBloomParams = &g_frameParams.bloom;
    drawInfo.pReflectRefractParams = &g_frameParams.reflectRefract;
    drawInfo.pSkyParams = &g_frameParams.sky;
    drawInfo.pTexturesParams = &g_frameParams.textures;
    drawInfo.pLevelFogParams = &g_frameParams.fog;
    drawInfo.postEffectParams = g_frameParams.postEffects;
    drawInfo.renderUiOnly = QR_TRUE;
    drawInfo.enableCpuProfiling = QrayProfiler_IsFrameCaptured() ? QR_TRUE : QR_FALSE;

    TryIssuePendingReadback();

    const double drawStart = QrayProfiler_BeginDrawFrame();
    const QrResult res = EditorDrawFrame(g_instance, &drawInfo);
    QrayProfiler_EndDrawFrame(drawStart);
    QrayProfiler_RecordFrameStats();
    {
        const double waitStart = QrayProfiler_BeginWait();
        g_acquireWorker.WaitIdle();
        QrayProfiler_EndWait(waitStart);
    }
    if (res != QR_SUCCESS)
    {
        common->Warning("QuakeRay: EditorDrawFrame(renderUiOnly) returned %d\n", static_cast<int>(res));
    }
    g_frameStarted = false;
    g_main3DViewUploadedThisFrame = false;
    QrayGpuContext_DrainCompletedCaptures();
    QrayGpuContext_SyncHooksAfterFrame(g_instance);
}

static_assert(static_cast<uint32_t>(RC_DRAW_VIEW) == QrayBackend_kDrawViewCommandId,
              "RC_DRAW_VIEW command id mismatch");
static_assert(static_cast<uint32_t>(RC_COPY_RENDER) == QrayBackend_kCopyRenderCommandId,
              "RC_COPY_RENDER command id mismatch");
static_assert(static_cast<uint32_t>(RC_SWAP_BUFFERS) == QrayBackend_kSwapBuffersCommandId,
              "RC_SWAP_BUFFERS command id mismatch");

const drawSurfsCommand_t *FindLastPrimaryWorldView(const void *rawCmds,
                                                   const emptyCommand_t *stopBefore)
{
    std::vector<uint32_t> ids;
    std::vector<uint8_t> eligible;
    std::vector<const drawSurfsCommand_t *> views;
    for (const emptyCommand_t *c = static_cast<const emptyCommand_t *>(rawCmds);
         c && c != stopBefore; c = reinterpret_cast<const emptyCommand_t *>(c->next))
    {
        ids.push_back(static_cast<uint32_t>(c->commandId));
        if (c->commandId == RC_DRAW_VIEW)
        {
            const drawSurfsCommand_t *drawCmd = reinterpret_cast<const drawSurfsCommand_t *>(c);
            const viewDef_t *vd = drawCmd->viewDef;
            const bool ok = vd && vd->viewEntitys != nullptr && !vd->isSubview &&
                            vd->superView == nullptr && !vd->isMirror && !vd->isXraySubview;
            eligible.push_back(ok ? 1u : 0u);
            views.push_back(ok ? drawCmd : nullptr);
        }
        else
        {
            eligible.push_back(0u);
            views.push_back(nullptr);
        }
    }
    const int idx = QrayBackend_SelectPrimaryWorldViewIndex(ids.data(), eligible.data(), ids.size());
    if (idx < 0 || static_cast<size_t>(idx) >= views.size())
    {
        return nullptr;
    }
    return views[static_cast<size_t>(idx)];
}

void ApplyHostSkyAndFogFrameOverrides(EditorSceneRuntime &runtime, QrDrawFrameInfo &drawInfo)
{
    QrDrawFrameSkyParams &sky = g_frameParams.sky;
    const EditorRenderSettings &settings = runtime.settings;

    // Native Vulkan cubemap sky (qrCreateCubemap) replaces the downscaled raster skybox pass.
    // Note: skyCubemapRotationTransform is a rotation for CUBEMAP and is NEVER a cloud block
    // outside QR_SKY_TYPE_PROCEDURAL.
    if (settings.skyType == QR_SKY_TYPE_CUBEMAP && QrayScene_HasSkyCubemap())
    {
        const float visibleSkyScale = std::max(
            0.0f, settings.skyScale * settings.skyBrightness * settings.brightness);
        sky.skyType = QR_SKY_TYPE_CUBEMAP;
        sky.skyCubemap = QrayScene_GetSkyCubemap();
        std::memset(&sky.skyCubemapRotationTransform, 0, sizeof(sky.skyCubemapRotationTransform));
        sky.skyCubemapRotationTransform.matrix[0][0] = 1.0f;
        sky.skyCubemapRotationTransform.matrix[1][1] = 1.0f;
        sky.skyCubemapRotationTransform.matrix[2][2] = 1.0f;
        // PopulateDrawFrame already emitted the RASTERIZED_GEOMETRY calibration multiplier
        // (lumNorm * kSkyRadianceScale / skyBrightness); multiply by visibleSkyScale to get
        // identical radiance for unscaled native cubemap faces.
        sky.skyColorMultiplier *= visibleSkyScale;
    }

    // Sync procedural sun with a Doom 3 parallel light when no authored/editor sun is active.
    if (sky.skyType == QR_SKY_TYPE_PROCEDURAL && !QrayScene_HasActiveSun())
    {
        float toSun[3] = { 0.0f, 0.0f, 1.0f };
        float sunRgb[3] = { 1.0f, 1.0f, 1.0f };
        if (QrayLights_GetUploadedParallelSun(toSun, sunRgb))
        {
            const float maxCh = std::max({ sunRgb[0], sunRgb[1], sunRgb[2], 1e-4f });
            sky.proceduralAtmosphereConfigured = QR_TRUE;
            sky.proceduralSunEnabled = QR_TRUE;
            sky.proceduralSunDirection = { { toSun[0], toSun[1], toSun[2] } };
            sky.proceduralSunTint = { {
                std::clamp(sunRgb[0] / maxCh, 0.0f, 1.0f),
                std::clamp(sunRgb[1] / maxCh, 0.0f, 1.0f),
                std::clamp(sunRgb[2] / maxCh, 0.0f, 1.0f),
            } };
            sky.proceduralSunStrength =
                std::clamp(maxCh * 0.25f, 0.25f, 8.0f);
        }
    }

    // Raster-sky bright-point god rays when no directional light source exists.
    if (sky.skyType == QR_SKY_TYPE_RASTERIZED_GEOMETRY && sky.godRaysEnabled != 0 &&
        !QrayScene_HasActiveSun() && !QrayLights_HasUploadedParallelSun())
    {
        float skyDir[3] = { 0.0f, 0.0f, 1.0f };
        float skyCol[3] = { 0.0f, 0.0f, 0.0f };
        if (QrayScene_GetSkyBrightPoint(settings.godRaysSkyThreshold, skyDir, skyCol))
        {
            sky.godRaysFromSkyTexture = QR_TRUE;
            sky.godRaysSkyDirection = { { skyDir[0], skyDir[1], skyDir[2] } };
            sky.godRaysSkyColor = { { skyCol[0], skyCol[1], skyCol[2] } };
        }
    }

    // Level distance fog: linearize color and omit the block entirely when density is zero.
    if (g_frameParams.fog.density <= 0.0f)
    {
        drawInfo.pLevelFogParams = nullptr;
    }
    else
    {
        for (int c = 0; c < 3; ++c)
        {
            g_frameParams.fog.color.data[c] =
                D3SrgbToLinear(std::clamp(g_frameParams.fog.color.data[c], 0.0f, 1.0f));
        }
    }

    // Auto-gate idle lightShafts/froxel volume dispatches in indoor corridors when there is
    // no global scene fog, no active DTAL lightShaft emitter, no nearby fog volume, and no
    // volumetric smoke puff uploaded this frame.
    if (g_frameParams.volume.enable != 0 && settings.volumeType == 0 &&
        runtime.levelEffects.empty() &&
        !QrayScene_LastFrameHasActiveLightShafts() &&
        QrayLights_GetLastUploadedFogVolumes() == 0u &&
        QrayEffects_GetLastUploadedSmokePuffs() == 0u)
    {
        g_frameParams.volume.enable = 0;
    }
}

void EndQrayFrameWorld3D()
{
    if (!g_instance || !g_frameStarted || !g_main3DView.active)
    {
        return;
    }

    const uint32_t evenWidth = static_cast<uint32_t>(std::max(2, glConfig.vidWidth & ~1));
    const uint32_t height = static_cast<uint32_t>(std::max(1, glConfig.vidHeight));

    const float *e = g_main3DView.origin;
    const float *f = g_main3DView.forward;
    const float *r = g_main3DView.right;
    const float *u = g_main3DView.up;

    QrDrawFrameInfo drawInfo{};
    drawInfo.view[0] = r[0];
    drawInfo.view[1] = u[0];
    drawInfo.view[2] = -f[0];
    drawInfo.view[3] = 0.0f;

    drawInfo.view[4] = r[1];
    drawInfo.view[5] = u[1];
    drawInfo.view[6] = -f[1];
    drawInfo.view[7] = 0.0f;

    drawInfo.view[8] = r[2];
    drawInfo.view[9] = u[2];
    drawInfo.view[10] = -f[2];
    drawInfo.view[11] = 0.0f;

    drawInfo.view[12] = -(r[0] * e[0] + r[1] * e[1] + r[2] * e[2]);
    drawInfo.view[13] = -(u[0] * e[0] + u[1] * e[1] + u[2] * e[2]);
    drawInfo.view[14] = (f[0] * e[0] + f[1] * e[1] + f[2] * e[2]);
    drawInfo.view[15] = 1.0f;

    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    const bool hasSceneBounds =
        !runtime.scene.surfaces.empty() &&
        runtime.scene.boundsMin[0] <= runtime.scene.boundsMax[0] &&
        runtime.scene.boundsMin[1] <= runtime.scene.boundsMax[1] &&
        runtime.scene.boundsMin[2] <= runtime.scene.boundsMax[2];
    const float rayEnvelopeQu = ComputeD3SceneRayEnvelopeUnits(
        runtime.scene.boundsMin, runtime.scene.boundsMax, hasSceneBounds,
        g_main3DView.origin, kEditorUnitsPerMeter);

    drawInfo.worldUpVector = { { 0.0f, 0.0f, 1.0f } };
    drawInfo.fovYRadians = g_main3DView.fovYDeg * (3.14159265358979323846f / 180.0f);
    drawInfo.cameraNear = g_main3DView.cramZNear ? 1.0f : 2.5f;
    drawInfo.cameraFar = rayEnvelopeQu;
    drawInfo.rayLength = rayEnvelopeQu;
    drawInfo.rayCullMaskWorld = QR_DRAW_FRAME_RAY_CULL_WORLD_0_BIT |
                                QR_DRAW_FRAME_RAY_CULL_WORLD_1_BIT |
                                QR_DRAW_FRAME_RAY_CULL_SKY_BIT;
    drawInfo.disableRayTracedGeometry = QR_FALSE;
    drawInfo.disableRasterization = QR_FALSE;
    drawInfo.currentTime = (com_renderTimeSec > 0.0)
                               ? com_renderTimeSec
                               : static_cast<double>(g_main3DView.floatTime);
    drawInfo.renderUiOnly = QR_FALSE;
    drawInfo.enableCpuProfiling = QrayProfiler_IsFrameCaptured() ? QR_TRUE : QR_FALSE;

    runtime.PopulateDrawFrame(g_instance, g_main3DView.origin, evenWidth, height, g_frameParams,
                              drawInfo);
    ApplyHostSkyAndFogFrameOverrides(runtime, drawInfo);
    ApplyD3ScreenEffectsToPostParams(g_screenEffects, g_frameGameplayFeedback,
                                     g_frameColorTint, g_frameWaves,
                                     &g_frameParams.chromaticAberration,
                                     g_frameParams.postEffects);
    g_frameParams.reflectRefract.glassParticles =
        QrayEffects_GetGlassParticlesEnabled() ? 1u : 0u;
    float customMinLum = 0.0f;
    if (QrayScene_HasCustomMinLuminance(&customMinLum))
    {
        g_frameParams.tonemap.minAdaptedLuminance = customMinLum;
    }
    const int32_t secondBounceOverride = QrayConsole_GetSecondBounceOverride();
    if (secondBounceOverride >= 0)
    {
        g_frameParams.illumination.enableSecondBounceForIndirect =
            (secondBounceOverride != 0) ? QR_TRUE : QR_FALSE;
    }

    QrDrawFrameDebugParams debugParams{};
    const uint32_t debugDrawFlags = QrayConsole_GetDebugDrawFlags();
    if (debugDrawFlags != 0u)
    {
        debugParams.drawFlags = debugDrawFlags;
        drawInfo.pDebugParams = &debugParams;
    }

    uint64_t ignoreFpvShadowLightId = 0ull;
    const bool hasIgnoreFpvShadowLight =
        QrayLights_GetIgnoreFpvShadowLightId(&ignoreFpvShadowLightId);
    g_frameParams.illumination.lightUniqueIdIgnoreFirstPersonViewerShadows =
        hasIgnoreFpvShadowLight ? &ignoreFpvShadowLightId : nullptr;

    TryIssuePendingReadback();

    const double drawStart = QrayProfiler_BeginDrawFrame();
    const QrResult res = EditorDrawFrame(g_instance, &drawInfo);
    QrayProfiler_EndDrawFrame(drawStart);
    QrayProfiler_RecordFrameStats();
    {
        const double waitStart = QrayProfiler_BeginWait();
        g_acquireWorker.WaitIdle();
        QrayProfiler_EndWait(waitStart);
    }
    g_frameParams.illumination.lightUniqueIdIgnoreFirstPersonViewerShadows = nullptr;
    if (res != QR_SUCCESS)
    {
        common->Warning("QuakeRay: EditorDrawFrame(3D) returned %d\n", static_cast<int>(res));
    }
    g_frameStarted = false;
    g_main3DViewUploadedThisFrame = false;
    g_main3DView.active = false;
    g_screenEffects = D3QrayScreenPostState{};
    QrayGpuContext_DrainCompletedCaptures();
    QrayGpuContext_SyncHooksAfterFrame(g_instance);
}

bool WaitAndCopyReadbackRgba8(int dstW, int dstH, std::vector<uint8_t> &outRgba)
{
    if (!g_instance || dstW <= 0 || dstH <= 0)
    {
        g_readbackPendingRequest = false;
        g_readbackInFlight = false;
        return false;
    }

    QrBool32 done = QR_FALSE;
    for (int pump = 0; pump < 24; ++pump)
    {
        if (g_readbackInFlight &&
            qrGetFrameReadbackStatus(g_instance, g_readbackRequestId, &done) == QR_SUCCESS &&
            done == QR_TRUE)
        {
            break;
        }
        if (BeginQrayFrame())
        {
            EndQrayFrameUiOnly();
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    if (g_readbackInFlight && done != QR_TRUE)
    {
        qrGetFrameReadbackStatus(g_instance, g_readbackRequestId, &done);
    }

    g_readbackPendingRequest = false;
    if (!g_readbackInFlight || done != QR_TRUE || g_readbackW == 0 || g_readbackH == 0)
    {
        g_readbackInFlight = false;
        return false;
    }

    const size_t srcW = static_cast<size_t>(g_readbackW);
    const size_t srcH = static_cast<size_t>(g_readbackH);
    const size_t srcPitch = static_cast<size_t>(g_readbackPitch);
    std::vector<uint8_t> tight(srcW * srcH * 4u, 0u);
    for (size_t y = 0; y < srcH; ++y)
    {
        std::memcpy(tight.data() + y * srcW * 4u,
                    g_readbackPixels.data() + y * srcPitch,
                    srcW * 4u);
    }
    g_readbackInFlight = false;

    if (dstW != static_cast<int>(srcW) || dstH != static_cast<int>(srcH))
    {
        ResampleD3Rgba8(tight, static_cast<int>(srcW), static_cast<int>(srcH),
                        dstW, dstH, outRgba);
    }
    else
    {
        outRgba = std::move(tight);
    }
    return outRgba.size() == static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4u;
}

void UploadImageToQrayGpu(idImage *img, bool updateExisting)
{
    if (!g_instance || !img || !img->qrayPixels || img->qrayTexWidth <= 0 || img->qrayTexHeight <= 0)
    {
        return;
    }

    const uint32_t width = static_cast<uint32_t>(img->qrayTexWidth);
    const uint32_t height = static_cast<uint32_t>(img->qrayTexHeight);

    if (updateExisting && img->qrayMaterial != QR_NULL_HANDLE &&
        qrCanUpdateMaterialContents(g_instance, img->qrayMaterial, { width, height }) == QR_SUCCESS)
    {
        QrMaterialUpdateInfo updateInfo{};
        updateInfo.target = img->qrayMaterial;
        updateInfo.textures.pDataAlbedoAlpha = img->qrayPixels;
        if (qrUpdateMaterialContents(g_instance, &updateInfo) == QR_SUCCESS)
        {
            return;
        }
    }

    if (img->qrayMaterial != QR_NULL_HANDLE)
    {
        qrDestroyMaterial(g_instance, img->qrayMaterial);
        img->qrayMaterial = QR_NULL_HANDLE;
    }

    QrMaterialCreateInfo createInfo{};
    createInfo.flags = QR_MATERIAL_CREATE_UPDATEABLE_BIT | QR_MATERIAL_CREATE_DYNAMIC_SAMPLER_FILTER_BIT;
    createInfo.size = { width, height };
    createInfo.textures.pDataAlbedoAlpha = img->qrayPixels;
    createInfo.pRelativePath = img->imgName.c_str();
    createInfo.filter = MapD3Filter(img->filter);
    createInfo.addressModeU = MapD3AddressMode(img->repeat);
    createInfo.addressModeV = createInfo.addressModeU;

    QrMaterial mat = QR_NULL_HANDLE;
    if (qrCreateMaterial(g_instance, &createInfo, &mat) == QR_SUCCESS)
    {
        img->qrayMaterial = mat;
    }
}

void ConfigureDynamicBlasControls(QrInstance inst)
{
    if (!inst)
    {
        return;
    }
    auto check = [](const char *label, QrResult r) {
        if (r != QR_SUCCESS)
        {
            common->Warning("QuakeRay: %s failed (%d)\n", label, static_cast<int>(r));
        }
    };
    check("qrSetDynamicShapeSortedReuse", qrSetDynamicShapeSortedReuse(inst, QR_TRUE));
    check("qrSetDynamicShapeHeadroom", qrSetDynamicShapeHeadroom(inst, 25u));
    check("qrSetDynamicShapeRefit", qrSetDynamicShapeRefit(inst, QR_TRUE));
    check("qrSetMovableBlasRefit", qrSetMovableBlasRefit(inst, QR_TRUE));
    common->Printf("QuakeRay: dynamic BLAS refit/sorted-reuse enabled (headroom=25%%), async frame acquire ready\n");
}

bool BatchHasCopyRender(const emptyCommand_t *cmds)
{
    if (!r_qrayLegacyCopyRender.GetBool())
    {
        return false;
    }
    for (const emptyCommand_t *scout = cmds; scout;
         scout = reinterpret_cast<const emptyCommand_t *>(scout->next))
    {
        if (scout->commandId == RC_COPY_RENDER)
        {
            const copyRenderCommand_t *copyCmd = reinterpret_cast<const copyRenderCommand_t *>(scout);
            if (copyCmd->image && !ShouldIgnoreQrayCopyRenderTarget(copyCmd->image->imgName.c_str()))
            {
                return true;
            }
        }
    }
    return false;
}

void HandleCopyRenderCommand(const void *rawCmd)
{
    if (!r_qrayLegacyCopyRender.GetBool())
    {
        return;
    }
    const copyRenderCommand_t *copyCmd = static_cast<const copyRenderCommand_t *>(rawCmd);
    if (!copyCmd->image || copyCmd->imageWidth <= 0 || copyCmd->imageHeight <= 0 ||
        ShouldIgnoreQrayCopyRenderTarget(copyCmd->image->imgName.c_str()))
    {
        return;
    }
    QrayGpuContext_QueueCopyRender(copyCmd->image->imgName.c_str(),
                                   copyCmd->imageWidth, copyCmd->imageHeight);
    if (!g_frameStarted && BeginQrayFrame())
    {
        EndQrayFrameUiOnly();
    }
}

bool CreateQrayInstanceWithGpuContext(const QrInstanceCreateInfo &info, QrInstance &outInstance)
{
    common->Printf("QuakeRay: creating instance with GPU requirements (ABI %s, SDK %s)\n",
                   QR_API_VERSION, QR_SDK_VERSION);
    common->Printf("QuakeRay: shaders=%s\n",
                   info.pShaderFolderPath ? info.pShaderFolderPath : "");
    const QrResult createRes = QrayGpuContext_CreateInstanceAndInit(info, &outInstance);
    if (createRes != QR_SUCCESS || !outInstance)
    {
        if (createRes != QR_SUCCESS)
        {
            common->Warning("QuakeRay: GPU context creation failed (%d: %s)\n",
                            static_cast<int>(createRes), qrGetResultDescription(createRes));
        }
        outInstance = nullptr;
        return false;
    }
    QrayGpuContext_PopulateGlConfig();
    return true;
}

} // namespace

void QrayBackend_LatchFromCvar(void)
{
    r_backend.ClearModified();
    g_useQuakeRay = (idStr::Icmp(r_backend.GetString(), "opengl") != 0);
}

bool R_UseQuakeRay(void)
{
    return g_useQuakeRay;
}

bool QrayBackend_Init(void)
{
    if (g_instance)
    {
        return true;
    }

    RegisterD3EditorFormatAdapter();
    g_frameStarted = false;
    g_presentFallbackLogged = false;

    SDL_Window *sdlWin = Sys_GetQraySdlWindow();
    void *xDisplay = nullptr;
    unsigned long xWindow = 0;
    if (!Sys_GetQrayXlibSurface(sdlWin, &xDisplay, &xWindow))
    {
        common->Warning("QuakeRayBackend_Init: failed to acquire X11 window handle (SDL_VIDEODRIVER must be x11)\n");
        return false;
    }

    const std::string exeDir = EnsureTrailingSlash(Sys_GetQrayExeDir());
    const std::string shaderDir = exeDir + "shaders/";
    const std::string blueNoisePath = exeDir + "textures/BlueNoise_LDR_RGBA_128.png";
    const std::string waterNormalPath = exeDir + "textures/WaterNormal_n.png";

    std::string configPath = exeDir + "qray.cfg";
#if defined(__linux__)
    if (const char *saveDir = Posix_GetSavePath(); saveDir && saveDir[0] != '\0')
    {
        std::error_code ec;
        std::filesystem::create_directories(saveDir, ec);
        configPath = EnsureTrailingSlash(saveDir) + "qray.cfg";
    }
#endif

    QrXlibSurfaceCreateInfo xlibSurface{};
    xlibSurface.dpy = xDisplay;
    xlibSurface.window = xWindow;

    QrInstanceCreateInfo info{};
    info.pAppName = "d3qray";
    info.pAppGUID = "{5D4E65C3-7A7B-4D4B-94B0-7E311579F4D3}";
    info.pXlibSurfaceCreateInfo = &xlibSurface;
    info.pConfigPath = configPath.c_str();
    info.pfnPrint = &QrayPrintCallback;
    info.pShaderFolderPath = shaderDir.c_str();
    info.pBlueNoiseFilePath = blueNoisePath.c_str();
    info.pfnOpenFile = &QrayOpenFileCallback;
    info.pfnCloseFile = &QrayCloseFileCallback;
    info.primaryRaysMaxAlbedoLayers = 1;
    info.indirectIlluminationMaxAlbedoLayers = 1;
    info.rayCullBackFacingTriangles = QR_TRUE;
    info.allowGeometryWithSkyFlag = QR_TRUE;
    info.rasterizedMaxVertexCount = 1u << 18;
    info.rasterizedMaxIndexCount = 1u << 19;
    info.rasterizedVertexColorGamma = QR_TRUE;
    info.rasterizedSkyCubemapSize = 512;
    info.maxTextureCount = 4096;
    info.textureSamplerForceMinificationFilterLinear = QR_TRUE;
    info.textureSamplerForceNormalMapFilterLinear = QR_TRUE;
    info.originalAlbedoAlphaTextureIsSRGB = QR_TRUE;
    info.originalRoughnessMetallicEmissionTextureIsSRGB = QR_FALSE;
    info.originalNormalTextureIsSRGB = QR_FALSE;
    info.overridenAlbedoAlphaTextureIsSRGB = QR_TRUE;
    info.overridenRoughnessMetallicEmissionTextureIsSRGB = QR_FALSE;
    info.overridenNormalTextureIsSRGB = QR_FALSE;
    info.pWaterNormalTexturePath = std::filesystem::exists(waterNormalPath)
                                       ? waterNormalPath.c_str()
                                       : nullptr;
    info.pbrTextureSwizzling = QR_TEXTURE_SWIZZLING_ROUGHNESS_METALLIC_EMISSIVE;
    info.effectWipeIsUsed = QR_FALSE;
    // Note: RHI consumes per-frame QrDrawFrameSkyParams::godRaysQuality; this create-time value
    // is not used for step scaling, kept at the documented default (2).
    info.godRaysQuality = 2;

    if (!CreateQrayInstanceWithGpuContext(info, g_instance))
    {
        g_acquireWorker.Stop();
        return false;
    }

    const QrSpatialConvention conv = MakeD3SpatialConvention();
    const QrResult spatialRes = qrSetSpatialConvention(g_instance, &conv);
    if (spatialRes != QR_SUCCESS)
    {
        common->Warning("QuakeRay: qrSetSpatialConvention failed (%d)\n", static_cast<int>(spatialRes));
        qrDestroyInstance(g_instance);
        g_instance = nullptr;
        return false;
    }
    QrSpatialConvention readback = MakeD3SpatialConventionReadbackBuffer();
    const QrResult readbackRes = qrGetSpatialConvention(g_instance, &readback);
    if (readbackRes != QR_SUCCESS || !ValidateD3SpatialConventionReadback(conv, readback))
    {
        common->Warning("QuakeRay: qrGetSpatialConvention verification failed (%d)\n",
                        static_cast<int>(readbackRes));
        qrDestroyInstance(g_instance);
        g_instance = nullptr;
        return false;
    }

    QrFloat3D windDir{};
    SanitizeD3SmokeWindDirection(g_smokeWindDir.data(), windDir);
    const QrResult windRes = qrSetSmokeWindDirection(g_instance, &windDir);
    if (windRes != QR_SUCCESS)
    {
        common->Warning("QuakeRay: qrSetSmokeWindDirection failed (%d)\n",
                        static_cast<int>(windRes));
    }
    else
    {
        QrFloat3D windReadback{};
        const QrResult windGetRes = qrGetSmokeWindDirection(g_instance, &windReadback);
        const float windLenSq =
            windReadback.data[0] * windReadback.data[0] +
            windReadback.data[1] * windReadback.data[1] +
            windReadback.data[2] * windReadback.data[2];
        if (windGetRes != QR_SUCCESS || !std::isfinite(windLenSq) || windLenSq <= 1e-6f)
        {
            common->Warning("QuakeRay: qrGetSmokeWindDirection verification failed (%d)\n",
                            static_cast<int>(windGetRes));
        }
    }

    ConfigureDynamicBlasControls(g_instance);
    QrayProfiler_Init();
    g_acquireWorker.Start();
    g_uploadWorkerPool.Start();

    const bool hasFsr4Up =
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR4) == QR_TRUE;
    const bool hasFsr3Up =
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR3) == QR_TRUE;
    const bool hasDlss =
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_NVIDIA_DLSS) == QR_TRUE;
    const bool hasFsr4Fg =
        qrIsFrameGenerationAvailable(g_instance, QR_FRAME_GENERATION_MODE_FSR4) == QR_TRUE;
    const bool hasFsr3Fg =
        qrIsFrameGenerationAvailable(g_instance, QR_FRAME_GENERATION_MODE_FSR3) == QR_TRUE;

    common->Printf("QuakeRay: upscalers [FSR4=%d FSR3=%d DLSS=%d] framegen [FSR4=%d FSR3=%d]\n",
                   hasFsr4Up ? 1 : 0, hasFsr3Up ? 1 : 0, hasDlss ? 1 : 0,
                   hasFsr4Fg ? 1 : 0, hasFsr3Fg ? 1 : 0);

    static const uint8_t kWhitePixel[4] = { 255, 255, 255, 255 };
    QrMaterialCreateInfo whiteInfo{};
    whiteInfo.flags = QR_MATERIAL_CREATE_DONT_GENERATE_MIPMAPS_BIT;
    whiteInfo.size = { 1, 1 };
    whiteInfo.textures.pDataAlbedoAlpha = kWhitePixel;
    whiteInfo.pRelativePath = "_qray_white";
    whiteInfo.filter = QR_SAMPLER_FILTER_LINEAR;
    whiteInfo.addressModeU = QR_SAMPLER_ADDRESS_MODE_REPEAT;
    whiteInfo.addressModeV = QR_SAMPLER_ADDRESS_MODE_REPEAT;
    if (qrCreateMaterial(g_instance, &whiteInfo, &g_whiteMaterial) != QR_SUCCESS)
    {
        g_whiteMaterial = QR_NULL_HANDLE;
    }

    if (!g_cmdRegistered && cmdSystem)
    {
        cmdSystem->AddCommand("qray_stats", Cmd_QrayStats_f, CMD_FL_RENDERER,
                              "toggle QuakeRay profiler overlay (0|1) and print stats");
        cmdSystem->AddCommand("qray_gpu_info", Cmd_QrayGpuInfo_f, CMD_FL_RENDERER,
                              "print QuakeRay shared GPU context, Vulkan device, queues and hook stats");
        cmdSystem->AddCommand("qray_probe", Cmd_QrayProbe_f, CMD_FL_RENDERER,
                              "raycast view center against static QuakeRay scene geometry");
        g_cmdRegistered = true;
    }

    QrayPhysics_Init();
    QrayConsole_Init();

    return true;
}

void QrayBackend_Shutdown(void)
{
    g_main3DView.active = false;
    g_main3DView.hasPose = false;
    g_prevFrameTime = -1.0f;
    g_prevViewId = -1;
    QrayPhysics_Shutdown();
    if (!g_instance)
    {
        g_uploadWorkerPool.Stop();
        g_acquireWorker.Stop();
        QrayGpuContext_Shutdown(nullptr);
        QrayScene_DestroyGpuResources();
        QrayUi_DestroyGpuResources();
        QrayProfiler_Shutdown();
        return;
    }

    if (g_frameStarted)
    {
        EndQrayFrameUiOnly();
    }

    g_uploadWorkerPool.Stop();
    g_acquireWorker.Stop();
    // Release host NVRHI resources, remove GPU frame hooks and invalidate the borrowed context
    // before destroying SDK resources and the QrInstance.
    QrayGpuContext_Shutdown(g_instance);
    QrayScene_DestroyGpuResources();
    QrayUi_DestroyGpuResources();

    if (globalImages)
    {
        globalImages->PurgeAllImages();
    }

    if (g_whiteMaterial != QR_NULL_HANDLE)
    {
        qrDestroyMaterial(g_instance, g_whiteMaterial);
        g_whiteMaterial = QR_NULL_HANDLE;
    }

    qrDestroyInstance(g_instance);
    g_instance = nullptr;
    g_frameStarted = false;
    g_main3DViewUploadedThisFrame = false;
    QrayProfiler_Shutdown();

    // Release host readback buffer only after qrDestroyInstance (Pitfall 27).
    g_readbackPendingRequest = false;
    g_readbackInFlight = false;
    g_readbackRequestId = 0;
    g_readbackW = 0;
    g_readbackH = 0;
    g_readbackPitch = 0;
    std::vector<uint8_t>().swap(g_readbackPixels);
}

bool QrayBackend_IsInitialized(void)
{
    return g_instance != nullptr;
}

QrInstance QrayBackend_GetInstance(void)
{
    return g_instance;
}

void QrayBackend_QueryMenuCapabilities(bool *hasFsr4, bool *hasFsr3, bool *hasDlss,
                                       bool *hasFgFsr4, bool *hasFgFsr3)
{
    const bool availFsr4 = g_instance &&
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR4) == QR_TRUE;
    const bool availFsr3 = g_instance &&
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR3) == QR_TRUE;
    const bool availDlss = g_instance &&
        qrIsRenderUpscaleTechniqueAvailable(g_instance, QR_RENDER_UPSCALE_TECHNIQUE_NVIDIA_DLSS) == QR_TRUE;
    const bool availFgFsr4 = g_instance &&
        qrIsFrameGenerationAvailable(g_instance, QR_FRAME_GENERATION_MODE_FSR4) == QR_TRUE;
    const bool availFgFsr3 = g_instance &&
        qrIsFrameGenerationAvailable(g_instance, QR_FRAME_GENERATION_MODE_FSR3) == QR_TRUE;

    if (hasFsr4) { *hasFsr4 = availFsr4; }
    if (hasFsr3) { *hasFsr3 = availFsr3; }
    if (hasDlss) { *hasDlss = availDlss; }
    if (hasFgFsr4) { *hasFgFsr4 = availFgFsr4; }
    if (hasFgFsr3) { *hasFgFsr3 = availFgFsr3; }
}

uint32_t QrayBackend_GetWhiteMaterial(void)
{
    return g_whiteMaterial;
}

D3ParallelWorkerPool &QrayBackend_GetUploadWorkerPool(void)
{
    return g_uploadWorkerPool;
}

void QrayBackend_ClearViewPose(void)
{
    g_main3DView.active = false;
    g_main3DView.hasPose = false;
    g_main3DViewUploadedThisFrame = false;
    g_screenEffects = D3QrayScreenPostState{};
    g_prevFrameTime = -1.0f;
    g_prevViewId = -1;
}

void QrayBackend_SetScreenEffects(float damageIntensity, float chromaticAberration,
                                  float tintIntensity, const float tintColor[3],
                                  float suitIntensity, float waveIntensity)
{
    g_screenEffects.damageIntensity = damageIntensity;
    g_screenEffects.chromaticAberration = chromaticAberration;
    g_screenEffects.tintIntensity = tintIntensity;
    if (tintColor)
    {
        g_screenEffects.tintColor[0] = tintColor[0];
        g_screenEffects.tintColor[1] = tintColor[1];
        g_screenEffects.tintColor[2] = tintColor[2];
    }
    else
    {
        g_screenEffects.tintColor[0] = 1.0f;
        g_screenEffects.tintColor[1] = 1.0f;
        g_screenEffects.tintColor[2] = 1.0f;
    }
    g_screenEffects.suitIntensity = suitIntensity;
    g_screenEffects.waveIntensity = waveIntensity;
}

void QrayBackend_PrewarmCommonUiMaterials(void)
{
    if (!g_instance || !declManager)
    {
        return;
    }
    static const char *const kCommonUiMaterials[] = {
        "genericDamage",
        "leftSlash",
        "rightSlash",
        "toxinDamage",
        "textures/decals/tunnel",
        "textures/decals/berserk",
        "textures/decals/bloodspray",
        "armorViewEffect",
    };
    for (const char *matName : kCommonUiMaterials)
    {
        const idMaterial *mat = declManager->FindMaterial(matName, false);
        if (!mat)
        {
            continue;
        }
        const int numStages = mat->GetNumStages();
        for (int s = 0; s < numStages; ++s)
        {
            const shaderStage_t *st = mat->GetStage(s);
            if (!st || st->texture.cinematic || !st->texture.image)
            {
                continue;
            }
            const idImage *img = st->texture.image;
            if (img->type == TT_CUBIC || img == globalImages->scratchImage ||
                img == globalImages->scratchImage2 || img == globalImages->currentRenderImage ||
                img == globalImages->currentDepthImage)
            {
                continue;
            }
            QrayBackend_EnsureImageMaterial(st->texture.image);
        }
    }
}

void QrayBackend_SetSmokeWindDirection(const float dir[3])
{
    if (dir && std::isfinite(dir[0]) && std::isfinite(dir[1]) && std::isfinite(dir[2]) &&
        (dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]) > 1e-8f)
    {
        g_smokeWindDir[0] = dir[0];
        g_smokeWindDir[1] = dir[1];
        g_smokeWindDir[2] = dir[2];
    }
    else
    {
        g_smokeWindDir = kD3DefaultSmokeWindDir;
    }

    if (g_instance)
    {
        QrFloat3D sanitized{};
        SanitizeD3SmokeWindDirection(g_smokeWindDir.data(), sanitized);
        const QrResult res = qrSetSmokeWindDirection(g_instance, &sanitized);
        if (res != QR_SUCCESS && common)
        {
            common->Warning("QuakeRay: qrSetSmokeWindDirection failed (%d)\n",
                            static_cast<int>(res));
        }
    }
}

void QrayBackend_GetSmokeWindDirection(float outDir[3])
{
    if (!outDir)
    {
        return;
    }
    outDir[0] = g_smokeWindDir[0];
    outDir[1] = g_smokeWindDir[1];
    outDir[2] = g_smokeWindDir[2];
}

void QrayBackend_CreateOrUpdateImage(idImage *img, const unsigned char *rgba, int width, int height,
                                     bool updateExisting)
{
    if (!img || !rgba || width <= 0 || height <= 0)
    {
        return;
    }

    const size_t byteSize = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (!img->qrayPixels || img->qrayTexWidth != width || img->qrayTexHeight != height)
    {
        if (img->qrayPixels)
        {
            R_StaticFree(img->qrayPixels);
            img->qrayPixels = nullptr;
        }
        img->qrayPixels = static_cast<byte *>(R_StaticAlloc(static_cast<int>(byteSize)));
        img->qrayTexWidth = width;
        img->qrayTexHeight = height;
    }
    std::memcpy(img->qrayPixels, rgba, byteSize);
    img->uploadWidth = width;
    img->uploadHeight = height;
    img->texnum = 1;

    // Defer GPU material allocation to QrayBackend_EnsureImageMaterial so image_preload
    // does not exhaust QuakeRaySDK's 4,096-slot texture table with unused maps.
    // Still push updates immediately when the image already has an active GPU handle
    // (e.g. scratch/video SubImageUpload).
    if (img->qrayMaterial != QR_NULL_HANDLE)
    {
        UploadImageToQrayGpu(img, updateExisting);
    }
}

void QrayBackend_DestroyImage(idImage *img)
{
    if (!img)
    {
        return;
    }
    if (g_instance && img->qrayMaterial != QR_NULL_HANDLE)
    {
        qrDestroyMaterial(g_instance, img->qrayMaterial);
    }
    img->qrayMaterial = QR_NULL_HANDLE;
    if (img->qrayPixels)
    {
        R_StaticFree(img->qrayPixels);
        img->qrayPixels = nullptr;
    }
    img->qrayTexWidth = 0;
    img->qrayTexHeight = 0;
    img->texnum = idImage::TEXTURE_NOT_LOADED;
}

uint32_t QrayBackend_EnsureImageMaterial(idImage *img)
{
    if (!img)
    {
        return g_whiteMaterial;
    }
    if (img->texnum == idImage::TEXTURE_NOT_LOADED)
    {
        img->ActuallyLoadImage(true, true);
    }
    if (img->qrayMaterial == QR_NULL_HANDLE && g_instance && img->qrayPixels &&
        img->qrayTexWidth > 0 && img->qrayTexHeight > 0)
    {
        UploadImageToQrayGpu(img, false);
    }
    return img->qrayMaterial != QR_NULL_HANDLE ? img->qrayMaterial : g_whiteMaterial;
}

void QrayBackend_ExecuteBackEndCommands(const void *rawCmds)
{
    if (g_inExecuteBackEnd || QrayScene_IsUploading())
    {
        return;
    }

    const emptyCommand_t *cmds = static_cast<const emptyCommand_t *>(rawCmds);
    if (!cmds || (cmds->commandId == RC_NOP && !cmds->next))
    {
        return;
    }

    ScopedBackEndGuard backEndGuard(g_inExecuteBackEnd);
    const int startTime = Sys_Milliseconds();

    if (globalImages)
    {
        globalImages->CompleteBackgroundImageLoads();
    }

    if (!g_frameStarted)
    {
        QrayScene_EnsureGpuUploaded();
    }

    QrayGpuContext_PrepareForCommandBatch(g_instance, g_frameStarted, BatchHasCopyRender(cmds));

    auto isEligibleMain3DView = [](const viewDef_t *vd) -> bool {
        return vd && vd->viewEntitys != nullptr && !vd->isSubview && vd->superView == nullptr &&
               !vd->isMirror && !vd->isXraySubview && QrayScene_IsWorldReady(vd->renderWorld);
    };

    // Pre-scan the command list so d3xp portalSky/CamShot pre-passes never trigger a second 3D upload.
    std::vector<D3ViewCandidate> viewCandidates;
    {
        int scanOrd = 0;
        for (const emptyCommand_t *scan = cmds; scan;
             scan = reinterpret_cast<const emptyCommand_t *>(scan->next), ++scanOrd)
        {
            if (scan->commandId == RC_COPY_RENDER)
            {
                if (!viewCandidates.empty())
                {
                    viewCandidates.back().followedByCopyRender = true;
                }
                continue;
            }
            if (scan->commandId == RC_SWAP_BUFFERS)
            {
                break;
            }
            if (scan->commandId != RC_DRAW_VIEW)
            {
                continue;
            }
            const drawSurfsCommand_t *drawCmd = reinterpret_cast<const drawSurfsCommand_t *>(scan);
            const viewDef_t *vd = drawCmd->viewDef;
            if (!isEligibleMain3DView(vd))
            {
                continue;
            }
            const int64_t vpW = std::max<int64_t>(1, vd->viewport.x2 + 1 - vd->viewport.x1);
            const int64_t vpH = std::max<int64_t>(1, vd->viewport.y2 + 1 - vd->viewport.y1);
            viewCandidates.push_back(D3ViewCandidate{ scanOrd, vpW * vpH, false });
        }
    }
    const int primary3DOrd = SelectD3Primary3DViewIndex(viewCandidates);

    int cmdOrd = 0;
    for (; cmds; cmds = reinterpret_cast<const emptyCommand_t *>(cmds->next), ++cmdOrd)
    {
        switch (cmds->commandId)
        {
        case RC_NOP:
        case RC_SET_BUFFER:
            break;
        case RC_COPY_RENDER:
            HandleCopyRenderCommand(cmds);
            break;

        case RC_DRAW_VIEW:
        {
            const drawSurfsCommand_t *drawCmd = reinterpret_cast<const drawSurfsCommand_t *>(cmds);
            const viewDef_t *vd = drawCmd->viewDef;
            if (!vd)
            {
                break;
            }
            if (vd->viewEntitys == nullptr)
            {
                if (BeginQrayFrame())
                {
                    QrayUi_SubmitViewDef(vd);
                }
            }
            else if (isEligibleMain3DView(vd) && cmdOrd == primary3DOrd &&
                     !g_main3DViewUploadedThisFrame)
            {
                // On d3xp portalSky maps, the command list contains an auxiliary portalView,
                // RC_COPY_RENDER, and then the primary player view before RC_SWAP_BUFFERS.
                // Only the last primary 3D view owns per-frame scene/light/clock uploads so
                // nothing uploads twice or resets dynamic IDs/light clocks.
                const emptyCommand_t *segmentEnd = nullptr;
                for (const emptyCommand_t *peek = cmds; peek;
                     peek = reinterpret_cast<const emptyCommand_t *>(peek->next))
                {
                    if (peek->commandId == RC_SWAP_BUFFERS)
                    {
                        segmentEnd = peek;
                        break;
                    }
                }
                if (drawCmd != FindLastPrimaryWorldView(cmds, segmentEnd))
                {
                    break;
                }
                if (BeginQrayFrame())
                {
                    g_main3DViewUploadedThisFrame = true;
                    const renderView_t &rv = vd->renderView;
                    g_main3DView.origin[0] = rv.vieworg.x;
                    g_main3DView.origin[1] = rv.vieworg.y;
                    g_main3DView.origin[2] = rv.vieworg.z;
                    g_main3DView.forward[0] = rv.viewaxis[0].x;
                    g_main3DView.forward[1] = rv.viewaxis[0].y;
                    g_main3DView.forward[2] = rv.viewaxis[0].z;
                    g_main3DView.right[0] = -rv.viewaxis[1].x;
                    g_main3DView.right[1] = -rv.viewaxis[1].y;
                    g_main3DView.right[2] = -rv.viewaxis[1].z;
                    g_main3DView.up[0] = rv.viewaxis[2].x;
                    g_main3DView.up[1] = rv.viewaxis[2].y;
                    g_main3DView.up[2] = rv.viewaxis[2].z;
                    g_main3DView.fovXDeg = rv.fov_x;
                    g_main3DView.fovYDeg = rv.fov_y;
                    g_main3DView.floatTime = vd->floatTime;
                    g_main3DView.cramZNear = rv.cramZNear;
                    g_main3DView.active = true;
                    g_main3DView.hasPose = true;

                    QrayScene_SyncSettings();

                    const uint32_t evenWidth = static_cast<uint32_t>(std::max(2, glConfig.vidWidth & ~1));
                    const uint32_t height = static_cast<uint32_t>(std::max(1, glConfig.vidHeight));
                    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

                    EditorCameraBasis cam{};
                    std::memcpy(cam.origin, g_main3DView.origin, sizeof(cam.origin));
                    std::memcpy(cam.forward, g_main3DView.forward, sizeof(cam.forward));
                    std::memcpy(cam.right, g_main3DView.right, sizeof(cam.right));
                    std::memcpy(cam.up, g_main3DView.up, sizeof(cam.up));
                    cam.viewportWidth = static_cast<float>(evenWidth);
                    cam.viewportHeight = static_cast<float>(height);
                    cam.tanHalfFovX = std::tan(0.5f * g_main3DView.fovXDeg * kDegToRad);
                    cam.tanHalfFovY = std::tan(0.5f * g_main3DView.fovYDeg * kDegToRad);

                    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
                    EditorAssetSource &assets = QrayScene_GetAssets();
                    const bool hasSceneBounds =
                        !runtime.scene.surfaces.empty() &&
                        runtime.scene.boundsMin[0] <= runtime.scene.boundsMax[0] &&
                        runtime.scene.boundsMin[1] <= runtime.scene.boundsMax[1] &&
                        runtime.scene.boundsMin[2] <= runtime.scene.boundsMax[2];
                    const float rayEnvelopeQu = ComputeD3SceneRayEnvelopeUnits(
                        runtime.scene.boundsMin, runtime.scene.boundsMax, hasSceneBounds,
                        g_main3DView.origin, kEditorUnitsPerMeter);
                    const bool unlockedActive = Com_IsUnlockedFPSActive();
                    const int currentViewId = vd->renderView.viewID;
                    const bool viewIdChanged = (currentViewId != g_prevViewId);
                    const float frameDt = unlockedActive
                        ? (com_renderPaused
                               ? 0.0f
                               : static_cast<float>(std::clamp(com_renderDtSec, 0.0001, 0.05)))
                        : ((!viewIdChanged && g_prevFrameTime >= 0.0f && vd->floatTime >= g_prevFrameTime)
                               ? std::clamp(vd->floatTime - g_prevFrameTime, 0.001f, 0.05f)
                               : (1.0f / 60.0f));
                    g_prevFrameTime = vd->floatTime;
                    g_prevViewId = currentViewId;

                    static std::vector<uint64_t> s_reachIds;
                    static std::vector<float> s_reachMeters;
                    s_reachIds.clear();
                    s_reachMeters.clear();
                    g_lastCullingStats = D3CullingStats{};

                    const auto t0 = std::chrono::steady_clock::now();
                    const bool nativeCubemapActive =
                        runtime.settings.skyType == QR_SKY_TYPE_CUBEMAP &&
                        QrayScene_HasSkyCubemap();
                    runtime.AdvanceCelestialClock(frameDt);
                    if (!nativeCubemapActive)
                    {
                        runtime.UploadSky(g_instance, g_main3DView.origin, vd->floatTime, rayEnvelopeQu);
                    }
                    runtime.UploadSun(g_instance);
                    QrayScene_UploadAuthoredLights(g_instance, vd, vd->floatTime, true,
                                                   s_reachIds, s_reachMeters, &g_lastCullingStats);
                    runtime.UploadDynamicDecorations(g_instance, assets, cam, vd->floatTime,
                                                     QrayBackend_GetWhiteMaterial());
                    const auto t1 = std::chrono::steady_clock::now();

                    QrayPhysics_StepAndUpload(frameDt, unlockedActive && com_renderPaused);
                    const auto t2 = std::chrono::steady_clock::now();

                    QrayDynamics_UploadView(vd, &g_lastCullingStats);
                    const auto tDynEnd = std::chrono::steady_clock::now();
                    const std::vector<EditorEmissiveLight> &dynEmissiveLights =
                        QrayDynamics_GetEmissiveLights();
                    QrayScene_UploadEmissiveLights(
                        g_instance, vd, vd->floatTime,
                        dynEmissiveLights.empty() ? nullptr : &dynEmissiveLights,
                        s_reachIds, s_reachMeters, &g_lastCullingStats);

                    QrayLights_UploadView(vd, &s_reachIds, &s_reachMeters, &g_lastCullingStats);
                    const auto t4 = std::chrono::steady_clock::now();

                    // Strict Section 2 FX upload order (particles-fx-and-decals.md):
                    // 1. Surface decals FIRST (PBR decals, world overlays, clipped raster decals)
                    QrayDecals_UploadView(vd);
                    QrayScene_UploadWorldOverlays(g_instance, vd, cam, vd->floatTime,
                                                  &g_lastCullingStats);
                    QrayEffects_BeginViewAndUploadDecals(vd, &g_lastCullingStats);
                    // 2. World translucent FX / beams / additive shells
                    QrayEffects_UploadWorldFxPass(vd);
                    // 3. Lit raster particles
                    QrayEffects_UploadParticlesPass(vd);
                    // 4. Volumetric / legacy smoke quads + authored runtime smoke
                    QrayEffects_UploadSmokePass(vd);
                    runtime.levelEffectsRuntime.SubmitSmoke(g_instance);
                    // 5. Single merged GPU particles / vector fields / medium volumes / bursts
                    QrayGameplayFx_UploadAndStep(g_instance, runtime, assets, vd, frameDt,
                                                 vd->floatTime);
                    // 6. Distortions (heat haze / shockwaves)
                    QrayEffects_UploadDistortionsPass();
                    const auto t5 = std::chrono::steady_clock::now();

                    QrayAudio_UpdateRoomProbeMainThread(g_main3DView.origin, vd->floatTime);
                    const auto t6 = std::chrono::steady_clock::now();

                    g_cpuStageTimings.sceneMs = ElapsedMs(t0, t1);
                    g_cpuStageTimings.physMs = ElapsedMs(t1, t2);
                    g_cpuStageTimings.dynMs = ElapsedMs(t2, tDynEnd);
                    g_cpuStageTimings.lightsMs = ElapsedMs(tDynEnd, t4);
                    g_cpuStageTimings.fxMs = ElapsedMs(t4, t5);
                    g_cpuStageTimings.audioMs = ElapsedMs(t5, t6);
                    QrayProfiler_SampleHostStage(QrayHostProfileStage::Scene,
                                                 g_cpuStageTimings.sceneMs);
                    QrayProfiler_SampleHostStage(QrayHostProfileStage::Dynamics,
                                                 g_cpuStageTimings.dynMs);
                    QrayProfiler_SampleHostStage(QrayHostProfileStage::Physics,
                                                 g_cpuStageTimings.physMs);
                    QrayProfiler_SampleHostStage(QrayHostProfileStage::Lights,
                                                 g_cpuStageTimings.lightsMs);
                    QrayProfiler_SampleHostStage(QrayHostProfileStage::Effects,
                                                 g_cpuStageTimings.fxMs);
                    QrayProfiler_SampleHostStage(QrayHostProfileStage::Audio,
                                                 g_cpuStageTimings.audioMs);
                }
            }
            break;
        }

        case RC_SWAP_BUFFERS:
        {
            if (BeginQrayFrame())
            {
                D3::ImGuiHooks::EndFrame();
                if (g_main3DView.active)
                {
                    const auto tDraw0 = std::chrono::steady_clock::now();
                    EndQrayFrameWorld3D();
                    const auto tDraw1 = std::chrono::steady_clock::now();
                    g_cpuStageTimings.drawMs = ElapsedMs(tDraw0, tDraw1);
                }
                else
                {
                    EndQrayFrameUiOnly();
                }
            }
            break;
        }

        default:
            common->Error("QrayBackend_ExecuteBackEndCommands: bad commandId %d", cmds->commandId);
            break;
        }
    }

    backEnd.pc.msec = Sys_Milliseconds() - startTime;
}

bool QrayBackend_SanitizeScreenshotPath(const char *rawPath, char *outSafePath, int outSize)
{
    if (!rawPath || !outSafePath || outSize <= 1)
    {
        if (outSafePath && outSize > 0)
        {
            outSafePath[0] = '\0';
        }
        return false;
    }

    std::string safe;
    if (!SanitizeD3ScreenshotPath(rawPath, safe) ||
        safe.size() >= static_cast<size_t>(outSize))
    {
        outSafePath[0] = '\0';
        return false;
    }
    std::memcpy(outSafePath, safe.c_str(), safe.size() + 1u);
    return true;
}

bool QrayBackend_CaptureCurrentRenderRgba8(int dstW, int dstH, unsigned char *outRgba)
{
    if (!g_instance || !outRgba || dstW <= 0 || dstH <= 0)
    {
        return false;
    }

    g_readbackPendingRequest = true;
    g_readbackInFlight = false;

    if (g_frameStarted)
    {
        if (g_main3DView.active)
        {
            EndQrayFrameWorld3D();
        }
        else
        {
            EndQrayFrameUiOnly();
        }
    }
    else if (BeginQrayFrame())
    {
        EndQrayFrameUiOnly();
    }

    std::vector<uint8_t> rgba;
    if (!WaitAndCopyReadbackRgba8(dstW, dstH, rgba))
    {
        return false;
    }

    std::memcpy(outRgba, rgba.data(), rgba.size());
    return true;
}

bool QrayBackend_TakeScreenshotRgb8(int dstW, int dstH, struct renderView_s *ref,
                                    unsigned char *outRgb)
{
    if (!g_instance || !outRgb || dstW <= 0 || dstH <= 0)
    {
        return false;
    }

    g_readbackPendingRequest = true;
    g_readbackInFlight = false;

    if (ref != nullptr && tr.primaryWorld != nullptr)
    {
        tr.BeginFrame(glConfig.vidWidth, glConfig.vidHeight);
        tr.primaryWorld->RenderScene(ref);
        tr.EndFrame(nullptr, nullptr);
    }
    else if (session)
    {
        session->UpdateScreen(false);
    }

    if (!g_readbackInFlight && BeginQrayFrame())
    {
        EndQrayFrameUiOnly();
    }

    std::vector<uint8_t> rgba;
    if (!WaitAndCopyReadbackRgba8(dstW, dstH, rgba))
    {
        return false;
    }

    const size_t totalPixels = static_cast<size_t>(dstW) * static_cast<size_t>(dstH);
    for (size_t i = 0; i < totalPixels; ++i)
    {
        outRgb[i * 3u + 0u] = rgba[i * 4u + 0u];
        outRgb[i * 3u + 1u] = rgba[i * 4u + 1u];
        outRgb[i * 3u + 2u] = rgba[i * 4u + 2u];
    }
    return true;
}
