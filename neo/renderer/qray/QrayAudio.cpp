#include "sys/platform.h"
#include "cm/CollisionModel.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/Material.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/D3WorkerPool.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayAudioClassify.h"
#include "renderer/qray/QrayAudioCore.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <EditorSpatial.h>
#include <qray/audio_acoustics.h>
#include <qray/audio_device.h>
#include <qray/audio_efx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <shared_mutex>

#ifndef AL_SOURCE_SPATIALIZE_SOFT
#define AL_SOURCE_SPATIALIZE_SOFT 0x1214
#endif
#ifndef AL_AUTO_SOFT
#define AL_AUTO_SOFT 0x0002
#endif

idCVar s_qrayAudio("s_qrayAudio", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                   "enable QuakeRay neutral HRTF, BSinc24 resampler, and acoustic EFX");
idCVar s_qrayHrtfProfile("s_qrayHrtfProfile", "neutral", CVAR_SOUND | CVAR_ARCHIVE,
                         "QuakeRay HRTF profile: neutral, kemar, or custom specifier");
idCVar s_qrayAcousticsMode("s_qrayAcousticsMode", "2", CVAR_SOUND | CVAR_ARCHIVE | CVAR_INTEGER,
                           "QuakeRay ray-probed EFX reverb mode: 0=off, 1=subtle, 2=normal",
                           0, 2);
idCVar s_qrayAcousticsOverride("s_qrayAcousticsOverride", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                               "override native Doom 3 .efx files with QuakeRay procedural EFX on all maps");
idCVar s_qrayReverbGain("s_qrayReverbGain", "0.35", CVAR_SOUND | CVAR_ARCHIVE | CVAR_FLOAT,
                        "QuakeRay procedural EFX wet reverb gain scalar (0..1; 0.35 = nominal)",
                        0.0f, 1.0f);
idCVar s_qrayOcclusion("s_qrayOcclusion", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_FLOAT,
                       "QuakeRay wall/portal occlusion strength (0=off, 1=full)", 0.0f, 1.0f);
idCVar s_qrayUnderwater("s_qrayUnderwater", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                        "enable QuakeRay underwater & air-water low-pass filtering");
idCVar s_qrayLoudnessNorm("s_qrayLoudnessNorm", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                          "normalize per-sample PCM loudness (-10 dBFS) for consistent volume");

namespace
{

std::mutex g_efxMutex;
std::atomic<bool> g_efxAvailable{false};
std::atomic<bool> g_efxActive{false};
std::mutex g_statusMutex;
QrAudioEfxStatus g_efxStatusCache{};

QrAudioEfx g_efx{};
int g_maxSourceSlots = 256;
int g_bestResampler = -1;
int g_defaultResampler = -1;
char g_resamplerName[128] = "default";
bool g_hasDirectChannels = false;
bool g_hasDirectChannelsRemix = false;
bool g_hasSourceSpatialize = false;
bool g_cmdRegistered = false;
ALCdevice *g_activeDevice = nullptr;

std::mutex g_probeMutex;
std::shared_mutex g_traceMutex;
QrAudioRoomProbe g_latestProbe{};
bool g_hasLastProbe = false;
float g_lastProbePos[3] = {};
float g_lastProbeTime = -1000.0f;

std::mutex g_probeRequestMutex;
float g_pendingProbeOrigin[3] = {};
D3LatestJobWorker g_audioProbeWorker;
std::atomic<bool> g_pendingEfxReset{false};
std::atomic<bool> g_pendingDeviceReset{false};

// Cached BVH acceleration over static EditorScene::surfaces. Built once under exclusive lock;
// read-only probes from the background room worker and occlusion queries share a read lock.
D3SceneRayAccelerator g_audioAccel;
int g_occlusionBudget = 0;
bool g_listenerUnderwaterFrame = false;

bool EnsureAudioRayAccelerator(const EditorSceneRuntime &rt)
{
    {
        std::shared_lock<std::shared_mutex> readLock(g_traceMutex);
        if (g_audioAccel.built &&
            g_audioAccel.surfacesPtr == rt.scene.surfaces.data() &&
            g_audioAccel.surfaceCount == rt.scene.surfaces.size())
        {
            return true;
        }
    }
    {
        std::unique_lock<std::shared_mutex> writeLock(g_traceMutex);
        if (!g_audioAccel.built ||
            g_audioAccel.surfacesPtr != rt.scene.surfaces.data() ||
            g_audioAccel.surfaceCount != rt.scene.surfaces.size())
        {
            BuildD3SceneRayAccelerator(rt.scene, g_audioAccel);
        }
    }
    return g_audioAccel.built &&
           g_audioAccel.surfacesPtr == rt.scene.surfaces.data() &&
           g_audioAccel.surfaceCount == rt.scene.surfaces.size();
}

// Audio-thread only: steady clock for real EFX smoothing dt.
std::chrono::steady_clock::time_point g_lastEfxTick;
bool g_hasLastEfxTick = false;

void LogHrtfStatus(ALCdevice *device)
{
    if (!common || !device)
    {
        return;
    }
    if (alcIsExtensionPresent(device, "ALC_SOFT_HRTF") == ALC_TRUE)
    {
        ALCint hStatus = 0;
        alcGetIntegerv(device, ALC_HRTF_STATUS_SOFT, 1, &hStatus);
        const ALCchar *spec = alcGetString(device, ALC_HRTF_SPECIFIER_SOFT);
        common->Printf("OpenAL: qray HRTF status='%s' specifier='%s'\n",
                       qrAudioHrtfStatusName(hStatus), spec ? spec : "none");
    }
}

void RefreshOpenAlState(void)
{
    g_hasDirectChannelsRemix = (alIsExtensionPresent("AL_SOFT_direct_channels_remix") == AL_TRUE);
    g_hasDirectChannels = (alIsExtensionPresent("AL_SOFT_direct_channels") == AL_TRUE);
    g_hasSourceSpatialize = (alIsExtensionPresent("AL_SOFT_source_spatialize") == AL_TRUE);
    g_defaultResampler = -1;
    if (alIsExtensionPresent("AL_SOFT_source_resampler") == AL_TRUE)
    {
        g_defaultResampler = static_cast<int>(alGetInteger(AL_DEFAULT_RESAMPLER_SOFT));
    }
    g_bestResampler = qrAudioSelectBestResampler(g_resamplerName, sizeof(g_resamplerName));
}

void StoreEfxStatusCacheLocked(void)
{
    QrAudioEfxStatus st{};
    qrAudioEfxGetStatus(&g_efx, &st);
    g_efxActive.store(g_efx.active != 0, std::memory_order_release);
    std::lock_guard<std::mutex> slock(g_statusMutex);
    g_efxStatusCache = st;
}

bool IsPointInLiquidInternal(const float posQu[3])
{
    if (!posQu || !QrayScene_HasLoadedWorld())
    {
        return false;
    }
    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    for (const EditorResolvedMediumVolume &vol : rt.resolvedMediumVolumes)
    {
        if (vol.kind != EditorParticleMediumType::Water &&
            vol.kind != EditorParticleMediumType::Slime &&
            vol.kind != EditorParticleMediumType::Lava)
        {
            continue;
        }
        if (posQu[0] >= vol.boundsMinUnits[0] && posQu[0] <= vol.boundsMaxUnits[0] &&
            posQu[1] >= vol.boundsMinUnits[1] && posQu[1] <= vol.boundsMaxUnits[1] &&
            posQu[2] >= vol.boundsMinUnits[2] && posQu[2] <= vol.boundsMaxUnits[2])
        {
            return true;
        }
    }
    if (collisionModelManager != nullptr)
    {
        const idVec3 p(posQu[0], posQu[1], posQu[2]);
        const int contents = collisionModelManager->Contents(
            p, nullptr, mat3_identity, CONTENTS_WATER, 0, vec3_origin, mat3_identity);
        if ((contents & CONTENTS_WATER) != 0)
        {
            return true;
        }
    }
    return false;
}

void RunRoomProbeJob(uint64_t generation)
{
    if (!s_qrayAudio.GetBool() || s_qrayAcousticsMode.GetInteger() <= 0 ||
        !QrayScene_HasLoadedWorld())
    {
        return;
    }

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        return;
    }

    float originQu[3]{};
    {
        std::lock_guard<std::mutex> lock(g_probeRequestMutex);
        std::memcpy(originQu, g_pendingProbeOrigin, sizeof(originQu));
    }

    if (!EnsureAudioRayAccelerator(rt))
    {
        return;
    }

    QrAudioRoomProbe probe{};
    {
        std::shared_lock<std::shared_mutex> traceLock(g_traceMutex);
        if (!g_audioAccel.built ||
            g_audioAccel.surfacesPtr != rt.scene.surfaces.data() ||
            g_audioAccel.surfaceCount != rt.scene.surfaces.size())
        {
            return;
        }
        const int underwater = IsPointInLiquidInternal(originQu) ? 1 : 0;
        probe = QrayAudioCore::ProbeRoom(rt.scene, g_audioAccel, originQu, underwater);
    }

    if (generation != g_audioProbeWorker.CurrentGeneration())
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_probeMutex);
    g_latestProbe = probe;
}

void EnsureAudioProbeWorkerStarted()
{
    if (!g_audioProbeWorker.IsRunning())
    {
        g_audioProbeWorker.Start([](uint64_t gen) { RunRoomProbeJob(gen); });
    }
}

void Cmd_QrayAudioStatus_f(const idCmdArgs &)
{
    if (!common)
    {
        return;
    }

    QrAudioRoomProbe probeCopy{};
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        probeCopy = g_latestProbe;
    }

    QrAudioEfxStatus st{};
    QrayAudio_GetStatus(&st);

    const char *hrtfStatus = "unknown";
    const char *hrtfSpec = "none";
    if (g_activeDevice && alcIsExtensionPresent(g_activeDevice, "ALC_SOFT_HRTF") == ALC_TRUE)
    {
        ALCint hStatus = 0;
        alcGetIntegerv(g_activeDevice, ALC_HRTF_STATUS_SOFT, 1, &hStatus);
        hrtfStatus = qrAudioHrtfStatusName(hStatus);
        if (const ALCchar *s = alcGetString(g_activeDevice, ALC_HRTF_SPECIFIER_SOFT))
        {
            hrtfSpec = s;
        }
    }

    common->Printf("QuakeRay Audio: enabled=%d hrtfProfile='%s' status='%s' specifier='%s' resampler='%s' (idx=%d)\n",
                   s_qrayAudio.GetBool() ? 1 : 0, s_qrayHrtfProfile.GetString(),
                   hrtfStatus, hrtfSpec, g_resamplerName, g_bestResampler);
    common->Printf("  EFX: available=%d active=%d mode=%d reverbGain=%.2f roomSize=%.2fm skyFrac=%.2f decay=%.2fs wetGain=%.2f underwater=%d\n",
                   st.available, st.active, st.mode, s_qrayReverbGain.GetFloat(),
                   st.room_size_m, st.sky_fraction, st.decay_time, st.wet_gain, st.underwater);
    common->Printf("  Probe: valid=%d mean=%.2fm median=%.2fm skyFrac=%.2f overrideNativeEfx=%d occlusion=%.2f acrossWaterFilter=%d loudnessNorm=%d\n",
                   probeCopy.valid, probeCopy.mean_dist_m, probeCopy.median_dist_m,
                   probeCopy.sky_fraction, s_qrayAcousticsOverride.GetBool() ? 1 : 0,
                   s_qrayOcclusion.GetFloat(), s_qrayUnderwater.GetBool() ? 1 : 0,
                   s_qrayLoudnessNorm.GetBool() ? 1 : 0);
}

void EnsureCommandsRegistered(void)
{
    if (!g_cmdRegistered && cmdSystem)
    {
        cmdSystem->AddCommand("qray_audio_status", Cmd_QrayAudioStatus_f, CMD_FL_SOUND,
                              "print QuakeRay spatial audio, HRTF, and EFX status");
        cmdSystem->AddCommand("qray_audio", Cmd_QrayAudioStatus_f, CMD_FL_SOUND,
                              "alias for qray_audio_status");
        g_cmdRegistered = true;
    }
}

QrAudioEfxConfig BuildCurrentEfxConfig()
{
    QrAudioEfxConfig cfg{};
    cfg.mode = std::clamp(s_qrayAcousticsMode.GetInteger(), 0, 2);
    cfg.reverb_gain = std::clamp(s_qrayReverbGain.GetFloat(), 0.0f, 1.0f);
    cfg.enable_occlusion = (s_qrayOcclusion.GetFloat() > 0.001f) ? 1 : 0;
    cfg.enable_underwater = s_qrayUnderwater.GetBool() ? 1 : 0;
    return cfg;
}

} // namespace

void QrayAudio_ConfigureLocalHrtfPath(void)
{
    qrAudioConfigureLocalHrtfPath();
}

bool QrayAudio_IsEnabled(void)
{
    return s_qrayAudio.GetBool();
}

bool QrayAudio_ShouldOverrideNativeEfx(void)
{
    return s_qrayAcousticsOverride.GetBool();
}

int QrayAudio_BuildContextAttrs(ALCdevice *device, int hrtfCvar, int limiterCvar,
                                ALCint *outAttrs, int maxAttrs)
{
    if (!device || !outAttrs || maxAttrs < 4 || !s_qrayAudio.GetBool())
    {
        return -1;
    }

    QrAudioContextConfig cfg{};
    cfg.hrtf_mode = (hrtfCvar < 0) ? 2 : ((hrtfCvar > 0) ? 1 : 0);
    cfg.hrtf_profile = s_qrayHrtfProfile.GetString();
    cfg.sample_rate = 0;
    cfg.request_efx = 1;
    cfg.max_aux_sends = 2;
    cfg.enable_limiter = (limiterCvar == 0) ? 0 : 1;

    char notice[256] = {};
    int n = qrAudioBuildContextAttrs(device, &cfg, outAttrs, maxAttrs, notice, sizeof(notice));
    if (notice[0] != '\0' && common)
    {
        common->Printf("%s\n", notice);
    }
    if (n < 0)
    {
        return -1;
    }

    if (limiterCvar == 0 &&
        alcIsExtensionPresent(device, "ALC_SOFT_output_limiter") == ALC_TRUE &&
        n + 3 <= maxAttrs)
    {
        outAttrs[n++] = ALC_OUTPUT_LIMITER_SOFT;
        outAttrs[n++] = ALC_FALSE;
        outAttrs[n] = 0;
    }
    if (n + 1 < maxAttrs)
    {
        outAttrs[n + 1] = 0;
    }
    return n;
}

void QrayAudio_InitContext(ALCdevice *device, int maxSources)
{
    g_activeDevice = device;
    g_maxSourceSlots = (maxSources > 0) ? maxSources : 256;
    if (!device)
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_efxMutex);
        if (g_efx.available)
        {
            qrAudioEfxShutdown(&g_efx);
            std::memset(&g_efx, 0, sizeof(g_efx));
        }
        g_efxAvailable.store(false, std::memory_order_release);
        g_efxActive.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> slock(g_statusMutex);
            g_efxStatusCache = QrAudioEfxStatus{};
        }
    }

    RefreshOpenAlState();
    LogHrtfStatus(device);
    if (common)
    {
        common->Printf("OpenAL: qray resampler='%s' (idx=%d)\n", g_resamplerName, g_bestResampler);
    }

    {
        std::lock_guard<std::mutex> lock(g_efxMutex);
        qrAudioEfxInit(&g_efx, device, g_maxSourceSlots);
        g_efxAvailable.store(g_efx.available != 0, std::memory_order_release);
        StoreEfxStatusCacheLocked();
    }

    // Doom 3 already scales listener/source positions by DOOM_TO_METERS (0.0254).
    // Set unconditionally: qrAudioEfxInit may have written 1/32 even on partial init failure.
    alListenerf(AL_METERS_PER_UNIT, 1.0f);
    alDopplerFactor(0.0f);

    EnsureCommandsRegistered();

    QrayAudio_ClearResetModified();
}

void QrayAudio_SyncDeviceState(ALCdevice *device, const ALuint *sources, int count)
{
    if (device)
    {
        g_activeDevice = device;
    }

    RefreshOpenAlState();
    LogHrtfStatus(g_activeDevice);
    EnsureCommandsRegistered();

    std::lock_guard<std::mutex> lock(g_efxMutex);
    if (QrayAudio_IsEnabled())
    {
        if (!g_efx.available && g_activeDevice)
        {
            qrAudioEfxInit(&g_efx, g_activeDevice, g_maxSourceSlots);
        }
        g_efxAvailable.store(g_efx.available != 0, std::memory_order_release);
        alListenerf(AL_METERS_PER_UNIT, 1.0f);
        alDopplerFactor(0.0f);
        for (int i = 0; i < count; ++i)
        {
            const ALuint src = sources ? sources[i] : 0;
            if (!src)
            {
                continue;
            }
            if (g_efx.available)
            {
                qrAudioEfxConfigureSourceDefaults(&g_efx, src);
            }
            if (g_bestResampler >= 0)
            {
                alSourcei(src, AL_SOURCE_RESAMPLER_SOFT, g_bestResampler);
            }
        }
        StoreEfxStatusCacheLocked();
    }
    else
    {
        for (int i = 0; i < count; ++i)
        {
            const ALuint src = sources ? sources[i] : 0;
            if (!src)
            {
                continue;
            }
            if (g_efx.available)
            {
                qrAudioEfxDetachSource(&g_efx, src);
            }
            if (g_hasDirectChannels || g_hasDirectChannelsRemix)
            {
                alSourcei(src, AL_DIRECT_CHANNELS_SOFT, AL_FALSE);
            }
            if (g_hasSourceSpatialize)
            {
                alSourcei(src, AL_SOURCE_SPATIALIZE_SOFT, AL_AUTO_SOFT);
            }
            if (g_defaultResampler >= 0)
            {
                alSourcei(src, AL_SOURCE_RESAMPLER_SOFT, g_defaultResampler);
            }
        }
        if (g_efx.available)
        {
            qrAudioEfxShutdown(&g_efx);
            std::memset(&g_efx, 0, sizeof(g_efx));
        }
        g_efxAvailable.store(false, std::memory_order_release);
        g_efxActive.store(false, std::memory_order_release);
        g_pendingEfxReset.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> slock(g_statusMutex);
            g_efxStatusCache = QrAudioEfxStatus{};
        }
    }
}

void QrayAudio_Shutdown(void)
{
    g_audioProbeWorker.Stop();
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe = QrAudioRoomProbe{};
        g_hasLastProbe = false;
        g_lastProbeTime = -1000.0f;
        std::memset(g_lastProbePos, 0, sizeof(g_lastProbePos));
    }
    {
        std::unique_lock<std::shared_mutex> traceLock(g_traceMutex);
        g_audioAccel = D3SceneRayAccelerator{};
    }
    g_occlusionBudget = 0;
    g_listenerUnderwaterFrame = false;
    g_pendingEfxReset.store(false, std::memory_order_release);
    g_pendingDeviceReset.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(g_efxMutex);
        if (g_efx.available)
        {
            qrAudioEfxShutdown(&g_efx);
        }
        std::memset(&g_efx, 0, sizeof(g_efx));
        g_efxAvailable.store(false, std::memory_order_release);
        g_efxActive.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> slock(g_statusMutex);
            g_efxStatusCache = QrAudioEfxStatus{};
        }
    }
    g_activeDevice = nullptr;
    g_bestResampler = -1;
}

void QrayAudio_OnMapUnload(void)
{
    g_audioProbeWorker.InvalidateAndWait();
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe = QrAudioRoomProbe{};
        g_hasLastProbe = false;
        g_lastProbeTime = -1000.0f;
        std::memset(g_lastProbePos, 0, sizeof(g_lastProbePos));
    }
    {
        std::unique_lock<std::shared_mutex> traceLock(g_traceMutex);
        g_audioAccel = D3SceneRayAccelerator{};
    }
    g_occlusionBudget = 0;
    g_listenerUnderwaterFrame = false;
    g_pendingEfxReset.store(true, std::memory_order_release);
}

void QrayAudio_ConfigureSource(ALuint source)
{
    if (!source || !QrayAudio_IsEnabled())
    {
        return;
    }
    if (g_efxAvailable.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> lock(g_efxMutex);
        if (g_efx.available)
        {
            qrAudioEfxConfigureSourceDefaults(&g_efx, source);
        }
    }
    if (g_bestResampler >= 0)
    {
        alSourcei(source, AL_SOURCE_RESAMPLER_SOFT, g_bestResampler);
    }
    alSourcef(source, AL_MAX_GAIN, 4.0f);
}

void QrayAudio_DetachSource(ALuint source)
{
    if (!source)
    {
        return;
    }
    if (g_efxAvailable.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> lock(g_efxMutex);
        if (g_efx.available)
        {
            qrAudioEfxDetachSource(&g_efx, source);
        }
    }
}

void QrayAudio_BeginOcclusionFrame(const float listenerOriginQu[3])
{
    g_occlusionBudget = QrayAudioCore::kOcclusionRayBudgetPerFrame;
    g_listenerUnderwaterFrame = listenerOriginQu ? IsPointInLiquidInternal(listenerOriginQu) : false;
}

bool QrayAudio_IsListenerUnderwaterFrame(void)
{
    return g_listenerUnderwaterFrame;
}

bool QrayAudio_PointInLiquid(const float posQu[3])
{
    return IsPointInLiquidInternal(posQu);
}

bool QrayAudio_IsAcousticsActive(bool mapHasNativeEfx, bool enviroSuit)
{
    if (!s_qrayAudio.GetBool() || enviroSuit)
    {
        return false;
    }
    if (std::clamp(s_qrayAcousticsMode.GetInteger(), 0, 2) <= 0)
    {
        return false;
    }
    if (mapHasNativeEfx && !s_qrayAcousticsOverride.GetBool())
    {
        return false;
    }
    if (!g_efxAvailable.load(std::memory_order_acquire) ||
        !g_efxActive.load(std::memory_order_acquire))
    {
        return false;
    }
    return true;
}

bool QrayAudio_ShouldComputeOcclusion(bool mapHasNativeEfx, bool enviroSuit)
{
    if (s_qrayOcclusion.GetFloat() <= 0.001f)
    {
        return false;
    }
    return QrayAudio_IsAcousticsActive(mapHasNativeEfx, enviroSuit);
}

float QrayAudio_ComputeOcclusion(const float listenerOriginQu[3], const float sourceOriginQu[3],
                                 int portalBlockers, bool forceEval)
{
    if (!listenerOriginQu || !sourceOriginQu || !s_qrayAudio.GetBool() ||
        s_qrayOcclusion.GetFloat() <= 0.001f || !QrayScene_HasLoadedWorld())
    {
        return 0.0f;
    }
    if (!forceEval)
    {
        if (g_occlusionBudget <= 0)
        {
            return -1.0f;
        }
        --g_occlusionBudget;
    }
    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        return 0.0f;
    }
    if (!EnsureAudioRayAccelerator(rt))
    {
        return 0.0f;
    }
    std::shared_lock<std::shared_mutex> traceLock(g_traceMutex);
    if (!g_audioAccel.built ||
        g_audioAccel.surfacesPtr != rt.scene.surfaces.data() ||
        g_audioAccel.surfaceCount != rt.scene.surfaces.size())
    {
        return 0.0f;
    }
    return QrayAudioCore::TraceWallOcclusion(rt.scene, g_audioAccel, listenerOriginQu,
                                             sourceOriginQu, portalBlockers);
}

void QrayAudio_UpdateRoomProbeMainThread(const float listenerOriginQu[3], float floatTimeSec)
{
    if (!listenerOriginQu || !s_qrayAudio.GetBool() ||
        s_qrayAcousticsMode.GetInteger() <= 0 || !QrayScene_HasLoadedWorld())
    {
        g_audioProbeWorker.InvalidateAndWait();
        {
            std::lock_guard<std::mutex> lock(g_probeMutex);
            g_latestProbe.valid = 0;
            g_latestProbe.underwater = 0;
        }
        g_hasLastProbe = false;
        return;
    }

    const int underwaterNow = IsPointInLiquidInternal(listenerOriginQu) ? 1 : 0;
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.underwater = underwaterNow;
    }

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        g_audioProbeWorker.InvalidateAndWait();
        {
            std::lock_guard<std::mutex> lock(g_probeMutex);
            g_latestProbe.valid = 0;
        }
        g_hasLastProbe = false;
        return;
    }

    const float dx = listenerOriginQu[0] - g_lastProbePos[0];
    const float dy = listenerOriginQu[1] - g_lastProbePos[1];
    const float dz = listenerOriginQu[2] - g_lastProbePos[2];
    const float movedSq = dx * dx + dy * dy + dz * dz;
    if (g_hasLastProbe &&
        movedSq < QrayAudioCore::kProbeMoveThresholdUnits * QrayAudioCore::kProbeMoveThresholdUnits &&
        std::fabs(floatTimeSec - g_lastProbeTime) < QrayAudioCore::kProbeRetraceIntervalSec)
    {
        return;
    }

    std::memcpy(g_lastProbePos, listenerOriginQu, sizeof(g_lastProbePos));
    g_lastProbeTime = floatTimeSec;
    g_hasLastProbe = true;

    {
        std::lock_guard<std::mutex> lock(g_probeRequestMutex);
        std::memcpy(g_pendingProbeOrigin, listenerOriginQu, sizeof(g_pendingProbeOrigin));
    }
    EnsureAudioProbeWorkerStarted();
    g_audioProbeWorker.Request();
}

void QrayAudio_TickEfxAudioThread(void)
{
    const auto now = std::chrono::steady_clock::now();
    float dt = 0.0f;
    if (g_hasLastEfxTick)
    {
        dt = std::chrono::duration<float>(now - g_lastEfxTick).count();
    }
    g_lastEfxTick = now;
    g_hasLastEfxTick = true;
    dt = std::clamp(dt, 0.0f, 0.1f);

    if (g_pendingEfxReset.exchange(false, std::memory_order_acq_rel))
    {
        std::lock_guard<std::mutex> lock(g_efxMutex);
        if (g_efx.available)
        {
            qrAudioEfxReset(&g_efx);
        }
        g_hasLastEfxTick = false;
        StoreEfxStatusCacheLocked();
    }

    if (!s_qrayAudio.GetBool())
    {
        return;
    }

    QrAudioRoomProbe probe{};
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        probe = g_latestProbe;
    }
    const QrAudioEfxConfig cfg = BuildCurrentEfxConfig();

    std::lock_guard<std::mutex> lock(g_efxMutex);
    if (!g_efx.available)
    {
        return;
    }
    if (cfg.mode <= QR_AUDIO_EFX_OFF || !probe.valid)
    {
        if (g_efx.active)
        {
            qrAudioEfxUpdateRoom(&g_efx, &probe, &cfg, dt);
        }
    }
    else
    {
        qrAudioEfxUpdateRoom(&g_efx, &probe, &cfg, dt);
    }
    StoreEfxStatusCacheLocked();
}

void QrayAudio_GetStatus(struct QrAudioEfxStatus *out)
{
    if (!out)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_statusMutex);
    *out = g_efxStatusCache;
}

float QrayAudio_ComputeDryAttenuation(float distMeters, float minDistMeters, float maxDistMeters,
                                      int sourceClass)
{
    return QrayAudioCore::ComputeDryAttenuation(distMeters, minDistMeters, maxDistMeters, sourceClass);
}

float QrayAudio_ComputeExtendedMaxDistance(float minDistMeters, float maxDistMeters,
                                           int sourceClass)
{
    return QrayAudioCore::ComputeExtendedMaxDistance(minDistMeters, maxDistMeters, sourceClass);
}

bool QrayAudio_ApplyVoiceAcoustic(const QrayAudioVoiceParams &p)
{
    if (!p.source || !s_qrayAudio.GetBool())
    {
        return false;
    }

    const bool directMode = p.isUi || p.isAmbient || p.isFirstPerson;
    if (g_hasDirectChannels || g_hasDirectChannelsRemix)
    {
        if (p.isStereo)
        {
            alSourcei(p.source, AL_DIRECT_CHANNELS_SOFT,
                      g_hasDirectChannelsRemix ? AL_REMIX_UNMATCHED_SOFT : AL_TRUE);
        }
        else
        {
            alSourcei(p.source, AL_DIRECT_CHANNELS_SOFT, AL_FALSE);
        }
    }
    if (g_hasSourceSpatialize)
    {
        const bool nonSpatial = directMode || p.isDirectRelative;
        alSourcei(p.source, AL_SOURCE_SPATIALIZE_SOFT, nonSpatial ? AL_FALSE : AL_AUTO_SOFT);
    }

    const int mode = std::clamp(s_qrayAcousticsMode.GetInteger(), 0, 2);
    if (mode <= QR_AUDIO_EFX_OFF || p.enviroSuit)
    {
        return false;
    }
    if (p.mapHasNativeEfx && !s_qrayAcousticsOverride.GetBool())
    {
        return false;
    }

    const QrAudioEfxConfig cfg = BuildCurrentEfxConfig();
    std::lock_guard<std::mutex> lock(g_efxMutex);
    if (!g_efx.available || !g_efx.active)
    {
        return false;
    }

    const int cls = std::clamp(p.sourceClass, 0, 2);
    const QrAudioSourceClass sourceClass = static_cast<QrAudioSourceClass>(cls);
    const float occlScale = std::clamp(s_qrayOcclusion.GetFloat(), 0.0f, 1.0f);

    QrAudioSourceAcoustic ac{};
    ac.is_ui = p.isUi ? 1 : 0;
    ac.is_ambient = p.isAmbient ? 1 : 0;
    ac.is_first_person = p.isFirstPerson ? 1 : 0;
    ac.is_explosive = (sourceClass == QR_AUDIO_CLASS_EXPLOSION) ? 1 : 0;
    ac.dry_atten = directMode ? 1.0f : std::clamp(p.dryAtten, 0.0f, 1.0f);
    ac.reverb_weight = qrAudioClassReverbWeight(sourceClass);
    ac.occlusion = directMode ? 0.0f : std::clamp(p.occlusion, 0.0f, 1.0f) * occlScale;
    ac.across_water = (directMode || !p.acrossWater) ? 0 : 1;
    ac.dry_scale = 1.0f;
    ac.wet_scale = 1.0f;

    float dryScale = 1.0f;
    float wetScale = 1.0f;
    const float finalGain =
        qrAudioEfxComputeSourceGain(&g_efx, &ac, &cfg, p.baseGain, &dryScale, &wetScale);
    ac.dry_scale = dryScale;
    ac.wet_scale = wetScale;

    alSourcef(p.source, AL_GAIN, std::clamp(finalGain, 0.0f, 4.0f));
    qrAudioEfxApplySource(&g_efx, p.slotIndex, p.source, &ac, &cfg);
    return true;
}

bool QrayAudio_ShouldResetDevice(void)
{
    return g_pendingDeviceReset.load(std::memory_order_acquire) ||
           s_qrayAudio.IsModified() || s_qrayHrtfProfile.IsModified();
}

void QrayAudio_RequestDeviceReset(void)
{
    g_pendingDeviceReset.store(true, std::memory_order_release);
}

void QrayAudio_ClearResetModified(void)
{
    g_pendingDeviceReset.store(false, std::memory_order_release);
    s_qrayAudio.ClearModified();
    s_qrayHrtfProfile.ClearModified();
}

bool QrayAudio_IsLoudnessNormEnabled(void)
{
    return s_qrayLoudnessNorm.GetBool();
}

float QrayAudio_ComputeNormGainInt16(const short *samples, int numFrames, int numChannels, int sampleRate)
{
    return QrayAudioCore::ComputeNormGainInt16(samples, numFrames, numChannels, sampleRate);
}

void *QrayAudio_CreateLoudnessMeter(int sampleRate, int numChannels)
{
    auto *meter = new QrayAudioCore::LoudnessMeter();
    meter->Init(sampleRate, numChannels);
    return meter;
}

void QrayAudio_FeedLoudnessFloat32768(void *meter, const float *samples, int numFrames)
{
    if (!meter)
    {
        return;
    }
    static_cast<QrayAudioCore::LoudnessMeter *>(meter)->FeedFloat32768(samples, numFrames);
}

float QrayAudio_FinishLoudnessMeter(void *meter)
{
    if (!meter)
    {
        return 1.0f;
    }
    auto *m = static_cast<QrayAudioCore::LoudnessMeter *>(meter);
    const float gain = m->FinishNormGain();
    delete m;
    return gain;
}
