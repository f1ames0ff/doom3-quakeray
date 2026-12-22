#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/D3WorkerPool.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <EditorSpatial.h>
#include <qray/audio_acoustics.h>
#include <qray/audio_device.h>
#include <qray/audio_efx.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <shared_mutex>

idCVar s_qrayAudio("s_qrayAudio", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                   "enable QuakeRay neutral HRTF, BSinc24 resampler, and acoustic EFX");
idCVar s_qrayHrtfProfile("s_qrayHrtfProfile", "neutral", CVAR_SOUND | CVAR_ARCHIVE,
                         "QuakeRay HRTF profile: neutral, kemar, or custom specifier");
idCVar s_qrayAcousticsMode("s_qrayAcousticsMode", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_INTEGER,
                           "QuakeRay ray-probed EFX reverb mode: 0=off, 1=subtle, 2=normal",
                           0, 2);
idCVar s_qrayAcousticsOverride("s_qrayAcousticsOverride", "0", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                               "override native Doom 3 .efx files with QuakeRay procedural EFX on all maps");

namespace
{

QrAudioEfx g_efx{};
int g_bestResampler = -1;
char g_resamplerName[128] = "default";
bool g_hasDirectChannels = false;
bool g_hasDirectChannelsRemix = false;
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

// Cached BVH acceleration over static EditorScene::surfaces. Built once under exclusive lock;
// read-only probes from the background room worker and occlusion queries share a read lock.
D3SceneRayAccelerator g_audioAccel;

constexpr int kAudioOcclusionCacheSlots = 256;
struct AudioOcclusionCacheEntry
{
    bool valid = false;
    float listenerPos[3] = {};
    float sourcePos[3] = {};
    int64_t timeMs = 0;
    float occlusion = 0.0f;
    int acrossWater = 0;
};
std::mutex g_occlusionCacheMutex;
AudioOcclusionCacheEntry g_occlusionCache[kAudioOcclusionCacheSlots];

bool EnsureAudioRayAccelerator(const EditorSceneRuntime &rt)
{
    {
        std::shared_lock<std::shared_mutex> readLock(g_traceMutex);
        if (g_audioAccel.surfacesPtr == rt.scene.surfaces.data() &&
            g_audioAccel.surfaceCount == rt.scene.surfaces.size())
        {
            return true;
        }
    }
    {
        std::unique_lock<std::shared_mutex> writeLock(g_traceMutex);
        if (g_audioAccel.surfacesPtr != rt.scene.surfaces.data() ||
            g_audioAccel.surfaceCount != rt.scene.surfaces.size())
        {
            BuildD3SceneRayAccelerator(rt.scene, g_audioAccel);
        }
    }
    return g_audioAccel.surfacesPtr == rt.scene.surfaces.data() &&
           g_audioAccel.surfaceCount == rt.scene.surfaces.size();
}

void ClearAudioOcclusionCache()
{
    std::lock_guard<std::mutex> lock(g_occlusionCacheMutex);
    for (AudioOcclusionCacheEntry &entry : g_occlusionCache)
    {
        entry.valid = false;
    }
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

    float distsM[QR_AUDIO_PROBE_RAYS]{};
    int   isSky[QR_AUDIO_PROBE_RAYS]{};
    constexpr float kProbeMaxDistQu = 26.0f * kEditorUnitsPerMeter; // 1040 Quake units (>24m clamp)

    if (!EnsureAudioRayAccelerator(rt))
    {
        return;
    }
    {
        std::shared_lock<std::shared_mutex> traceLock(g_traceMutex);
        if (g_audioAccel.surfacesPtr != rt.scene.surfaces.data() ||
            g_audioAccel.surfaceCount != rt.scene.surfaces.size())
        {
            return;
        }
        for (int i = 0; i < QR_AUDIO_PROBE_RAYS; ++i)
        {
            float dir[3]{};
            qrAudioGetProbeRayDir(i, dir);
            D3SceneProbeHit hit;
            if (ProbeD3EditorSceneRayFast(rt.scene, g_audioAccel, originQu, dir,
                                          kProbeMaxDistQu, hit, true))
            {
                distsM[i] = hit.distanceUnits / kEditorUnitsPerMeter;
                isSky[i] = (hit.isSky || qrAudioGetProbeSkyWeight(i) > 0.0f) ? 1 : 0;
            }
            else
            {
                distsM[i] = 24.0f;
                isSky[i] = (qrAudioGetProbeSkyWeight(i) > 0.0f) ? 1 : 0;
            }
        }
    }

    const int mediaType = QrayScene_QueryCameraMediaType(originQu);
    QrAudioRoomProbe probe{};
    qrAudioCombineRoomHits(distsM, isSky, QR_AUDIO_PROBE_RAYS, &probe);
    probe.underwater = (mediaType != static_cast<int>(QR_MEDIA_TYPE_VACUUM)) ? 1 : 0;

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
    qrAudioEfxGetStatus(&g_efx, &st);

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
    common->Printf("  EFX: available=%d active=%d mode=%d roomSize=%.2fm skyFrac=%.2f decay=%.2fs wetGain=%.2f underwater=%d\n",
                   st.available, st.active, st.mode, st.room_size_m, st.sky_fraction,
                   st.decay_time, st.wet_gain, st.underwater);
    common->Printf("  Probe: valid=%d mean=%.2fm median=%.2fm skyFrac=%.2f underwater=%d overrideNativeEfx=%d\n",
                   probeCopy.valid, probeCopy.mean_dist_m, probeCopy.median_dist_m,
                   probeCopy.sky_fraction, probeCopy.underwater,
                   s_qrayAcousticsOverride.GetBool() ? 1 : 0);
}

QrAudioEfxConfig BuildCurrentEfxConfig()
{
    QrAudioEfxConfig cfg{};
    cfg.mode = std::clamp(s_qrayAcousticsMode.GetInteger(), 0, 2);
    cfg.reverb_gain = 1.0f;
    cfg.enable_occlusion = 1;
    cfg.enable_underwater = 1;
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

    if (notice[0] != '\0' && common)
    {
        common->Printf("%s\n", notice);
    }
    return n;
}

void QrayAudio_InitContext(ALCdevice *device, int maxSources)
{
    g_activeDevice = device;
    if (!device)
    {
        return;
    }

    if (g_efx.available)
    {
        qrAudioEfxShutdown(&g_efx);
        std::memset(&g_efx, 0, sizeof(g_efx));
    }

    g_hasDirectChannelsRemix = (alIsExtensionPresent("AL_SOFT_direct_channels_remix") == AL_TRUE);
    g_hasDirectChannels = (alIsExtensionPresent("AL_SOFT_direct_channels") == AL_TRUE);
    g_bestResampler = qrAudioSelectBestResampler(g_resamplerName, sizeof(g_resamplerName));

    if (alcIsExtensionPresent(device, "ALC_SOFT_HRTF") == ALC_TRUE)
    {
        ALCint hStatus = 0;
        alcGetIntegerv(device, ALC_HRTF_STATUS_SOFT, 1, &hStatus);
        const ALCchar *spec = alcGetString(device, ALC_HRTF_SPECIFIER_SOFT);
        if (common)
        {
            common->Printf("OpenAL: qray HRTF status='%s' specifier='%s'\n",
                           qrAudioHrtfStatusName(hStatus), spec ? spec : "none");
        }
    }
    if (common)
    {
        common->Printf("OpenAL: qray resampler='%s' (idx=%d)\n", g_resamplerName, g_bestResampler);
    }

    if (qrAudioEfxInit(&g_efx, device, maxSources) != 0)
    {
        // Doom 3 already scales listener/source positions by DOOM_TO_METERS (0.0254).
        alListenerf(AL_METERS_PER_UNIT, 1.0f);
    }

    if (!g_cmdRegistered && cmdSystem)
    {
        cmdSystem->AddCommand("qray_audio_status", Cmd_QrayAudioStatus_f, CMD_FL_SOUND,
                              "print QuakeRay spatial audio, HRTF, and EFX status");
        g_cmdRegistered = true;
    }

    QrayAudio_ClearResetModified();
}

void QrayAudio_Shutdown(void)
{
    g_audioProbeWorker.Stop();
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe = QrAudioRoomProbe{};
        g_hasLastProbe = false;
    }
    ClearAudioOcclusionCache();
    {
        std::unique_lock<std::shared_mutex> traceLock(g_traceMutex);
        g_audioAccel = D3SceneRayAccelerator{};
    }
    if (g_efx.available)
    {
        qrAudioEfxShutdown(&g_efx);
    }
    std::memset(&g_efx, 0, sizeof(g_efx));
    g_activeDevice = nullptr;
    g_bestResampler = -1;
}

void QrayAudio_OnMapUnload(void)
{
    g_audioProbeWorker.InvalidateAndWait();
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe = QrAudioRoomProbe{};
    }
    g_hasLastProbe = false;
    g_lastProbeTime = -1000.0f;
    ClearAudioOcclusionCache();
    {
        std::unique_lock<std::shared_mutex> traceLock(g_traceMutex);
        g_audioAccel = D3SceneRayAccelerator{};
    }
    if (g_efx.available)
    {
        qrAudioEfxReset(&g_efx);
    }
}

void QrayAudio_ConfigureSource(ALuint source)
{
    if (!source)
    {
        return;
    }
    if (g_efx.available)
    {
        qrAudioEfxConfigureSourceDefaults(&g_efx, source);
    }
    if (g_bestResampler >= 0)
    {
        alSourcei(source, AL_SOURCE_RESAMPLER_SOFT, g_bestResampler);
    }
}

void QrayAudio_DetachSource(ALuint source)
{
    if (source && g_efx.available)
    {
        qrAudioEfxDetachSource(&g_efx, source);
    }
}

void QrayAudio_UpdateRoomProbeMainThread(const float listenerOriginQu[3], float floatTimeSec)
{
    if (!listenerOriginQu || !s_qrayAudio.GetBool() ||
        s_qrayAcousticsMode.GetInteger() <= 0 || !QrayScene_HasLoadedWorld())
    {
        g_audioProbeWorker.InvalidateAndWait();
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.valid = 0;
        g_latestProbe.underwater = 0;
        g_hasLastProbe = false;
        return;
    }

    const int mediaType = QrayScene_QueryCameraMediaType(listenerOriginQu);
    const int underwaterNow =
        (mediaType != static_cast<int>(QR_MEDIA_TYPE_VACUUM)) ? 1 : 0;
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.underwater = underwaterNow;
    }

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        g_audioProbeWorker.InvalidateAndWait();
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.valid = 0;
        g_hasLastProbe = false;
        return;
    }

    const float dx = listenerOriginQu[0] - g_lastProbePos[0];
    const float dy = listenerOriginQu[1] - g_lastProbePos[1];
    const float dz = listenerOriginQu[2] - g_lastProbePos[2];
    const float movedSq = dx * dx + dy * dy + dz * dz;
    if (g_hasLastProbe && movedSq < 16.0f * 16.0f &&
        std::fabs(floatTimeSec - g_lastProbeTime) < 0.125f)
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

bool ContainsIgnoreCase(const char *haystack, const char *needle)
{
    if (!haystack || !needle || needle[0] == '\0')
    {
        return false;
    }
    const size_t nLen = std::strlen(needle);
    for (const char *p = haystack; *p; ++p)
    {
        size_t i = 0;
        while (i < nLen && p[i] &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
                   std::tolower(static_cast<unsigned char>(needle[i])))
        {
            ++i;
        }
        if (i == nLen)
        {
            return true;
        }
    }
    return false;
}

int QrayAudio_ClassifyShaderName(const char *shaderName)
{
    if (!shaderName || shaderName[0] == '\0')
    {
        return static_cast<int>(QR_AUDIO_CLASS_DEFAULT);
    }
    if (ContainsIgnoreCase(shaderName, "explosion") ||
        ContainsIgnoreCase(shaderName, "grenade") ||
        ContainsIgnoreCase(shaderName, "bfg") ||
        ContainsIgnoreCase(shaderName, "rocket_explode") ||
        ContainsIgnoreCase(shaderName, "barrel") ||
        ContainsIgnoreCase(shaderName, "impulse"))
    {
        return static_cast<int>(QR_AUDIO_CLASS_EXPLOSION);
    }
    if (ContainsIgnoreCase(shaderName, "chaingun") ||
        ContainsIgnoreCase(shaderName, "plasmagun") ||
        ContainsIgnoreCase(shaderName, "shotgun") ||
        ContainsIgnoreCase(shaderName, "machinegun") ||
        ContainsIgnoreCase(shaderName, "rocketlauncher") ||
        ContainsIgnoreCase(shaderName, "heavymetal") ||
        ContainsIgnoreCase(shaderName, "heavy"))
    {
        return static_cast<int>(QR_AUDIO_CLASS_HEAVY_WEAPON);
    }
    return static_cast<int>(QR_AUDIO_CLASS_DEFAULT);
}

float QrayAudio_QueryWallOcclusion(const float listenerPosQu[3], const float sourcePosQu[3],
                                   int &outAcrossWater)
{
    outAcrossWater = 0;
    if (!listenerPosQu || !sourcePosQu)
    {
        return 0.0f;
    }

    const int listenerMedia = QrayScene_QueryCameraMediaType(listenerPosQu);
    const int sourceMedia = QrayScene_QueryCameraMediaType(sourcePosQu);
    const bool listenerWet = (listenerMedia != static_cast<int>(QR_MEDIA_TYPE_VACUUM));
    const bool sourceWet = (sourceMedia != static_cast<int>(QR_MEDIA_TYPE_VACUUM));
    if (listenerWet != sourceWet)
    {
        outAcrossWater = 1;
    }

    const float dx = sourcePosQu[0] - listenerPosQu[0];
    const float dy = sourcePosQu[1] - listenerPosQu[1];
    const float dz = sourcePosQu[2] - listenerPosQu[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (distSq < 8.0f * 8.0f || !QrayScene_HasLoadedWorld())
    {
        return 0.0f;
    }
    const float dist = std::sqrt(distSq);
    const float dirFwd[3] = { dx / dist, dy / dist, dz / dist };
    const float dirRev[3] = { -dirFwd[0], -dirFwd[1], -dirFwd[2] };

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        return 0.0f;
    }

    if (!EnsureAudioRayAccelerator(rt))
    {
        return 0.0f;
    }

    float clearanceQu = 0.0f;
    {
        std::shared_lock<std::shared_mutex> traceLock(g_traceMutex);
        if (g_audioAccel.surfacesPtr != rt.scene.surfaces.data() ||
            g_audioAccel.surfaceCount != rt.scene.surfaces.size())
        {
            return 0.0f;
        }
        D3SceneProbeHit hitFwd;
        D3SceneProbeHit hitRev;
        const bool hasFwd = ProbeD3EditorSceneRayFast(rt.scene, g_audioAccel, listenerPosQu,
                                                      dirFwd, dist, hitFwd, true);
        const bool hasRev = ProbeD3EditorSceneRayFast(rt.scene, g_audioAccel, sourcePosQu,
                                                      dirRev, dist, hitRev, true);
        if (hasFwd && hasRev && !hitFwd.isSky && !hitRev.isSky)
        {
            const float sum = hitFwd.distanceUnits + hitRev.distanceUnits;
            clearanceQu = dist - sum;
        }
    }
    if (clearanceQu <= 0.0f)
    {
        return 0.0f;
    }
    const float thicknessM = clearanceQu / kEditorUnitsPerMeter;
    return std::clamp(thicknessM / (thicknessM + 0.35f), 0.0f, 1.0f);
}

float QueryWallOcclusionCached(int slotIndex, const float listenerPosQu[3],
                               const float sourcePosQu[3], int &outAcrossWater)
{
    outAcrossWater = 0;
    if (slotIndex < 0 || slotIndex >= kAudioOcclusionCacheSlots || !listenerPosQu || !sourcePosQu)
    {
        return QrayAudio_QueryWallOcclusion(listenerPosQu, sourcePosQu, outAcrossWater);
    }

    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    {
        std::lock_guard<std::mutex> lock(g_occlusionCacheMutex);
        const AudioOcclusionCacheEntry &entry = g_occlusionCache[slotIndex];
        const int64_t ageMs = nowMs - entry.timeMs;
        if (entry.valid && ageMs >= 0 && ageMs < 100)
        {
            const float dlx = listenerPosQu[0] - entry.listenerPos[0];
            const float dly = listenerPosQu[1] - entry.listenerPos[1];
            const float dlz = listenerPosQu[2] - entry.listenerPos[2];
            const float dsx = sourcePosQu[0] - entry.sourcePos[0];
            const float dsy = sourcePosQu[1] - entry.sourcePos[1];
            const float dsz = sourcePosQu[2] - entry.sourcePos[2];
            if (dlx * dlx + dly * dly + dlz * dlz < 64.0f &&
                dsx * dsx + dsy * dsy + dsz * dsz < 64.0f)
            {
                outAcrossWater = entry.acrossWater;
                return entry.occlusion;
            }
        }
    }

    const float occlusion = QrayAudio_QueryWallOcclusion(listenerPosQu, sourcePosQu, outAcrossWater);
    {
        std::lock_guard<std::mutex> lock(g_occlusionCacheMutex);
        AudioOcclusionCacheEntry &entry = g_occlusionCache[slotIndex];
        entry.valid = true;
        std::memcpy(entry.listenerPos, listenerPosQu, sizeof(entry.listenerPos));
        std::memcpy(entry.sourcePos, sourcePosQu, sizeof(entry.sourcePos));
        entry.timeMs = nowMs;
        entry.occlusion = occlusion;
        entry.acrossWater = outAcrossWater;
    }
    return occlusion;
}

void QrayAudio_TickEfxAudioThread(float dtSec)
{
    if (!g_efx.available || !s_qrayAudio.GetBool())
    {
        return;
    }

    QrAudioRoomProbe probe{};
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        probe = g_latestProbe;
    }
    const QrAudioEfxConfig cfg = BuildCurrentEfxConfig();
    if (cfg.mode <= QR_AUDIO_EFX_OFF || !probe.valid)
    {
        if (g_efx.active)
        {
            qrAudioEfxUpdateRoom(&g_efx, &probe, &cfg, dtSec);
        }
        return;
    }
    qrAudioEfxUpdateRoom(&g_efx, &probe, &cfg, dtSec);
}

bool QrayAudio_ApplyVoiceAcoustic(ALuint source, int slotIndex, bool isGlobalOrOmni, bool isStereo,
                                  bool isUi, int sourceClass, bool mapHasNativeEfx,
                                  float distMeters, float maxDistMeters, bool enviroSuit,
                                  float baseGain, const float listenerPosQu[3],
                                  const float sourcePosQu[3])
{
    if (!source || !s_qrayAudio.GetBool())
    {
        return false;
    }

    if (g_hasDirectChannelsRemix || g_hasDirectChannels)
    {
        if (isUi || (isGlobalOrOmni && isStereo))
        {
            alSourcei(source, AL_DIRECT_CHANNELS_SOFT,
                      g_hasDirectChannelsRemix ? AL_REMIX_UNMATCHED_SOFT : AL_TRUE);
        }
        else
        {
            alSourcei(source, AL_DIRECT_CHANNELS_SOFT, AL_FALSE);
        }
    }

    const QrAudioEfxConfig cfg = BuildCurrentEfxConfig();
    if (!g_efx.available || !g_efx.active || cfg.mode <= QR_AUDIO_EFX_OFF || enviroSuit)
    {
        return false;
    }
    if (mapHasNativeEfx && !s_qrayAcousticsOverride.GetBool())
    {
        return false;
    }

    const QrAudioSourceClass cls = static_cast<QrAudioSourceClass>(
        std::clamp(sourceClass, static_cast<int>(QR_AUDIO_CLASS_DEFAULT),
                   static_cast<int>(QR_AUDIO_CLASS_EXPLOSION)));
    const float classScale = qrAudioClassAttenuationScale(cls);
    const float classBoost = qrAudioClassGainBoost(cls);

    QrAudioSourceAcoustic ac{};
    ac.is_first_person = (isGlobalOrOmni && !isUi) ? 1 : 0;
    ac.is_ui = isUi ? 1 : 0;
    ac.is_explosive = (cls == QR_AUDIO_CLASS_EXPLOSION) ? 1 : 0;
    ac.dry_atten = (!isGlobalOrOmni && !isUi && maxDistMeters > 0.01f)
                       ? std::clamp(qrAudioDistanceAttenuation(std::max(0.0f, distMeters) / maxDistMeters) *
                                        classScale,
                                    0.0f, 1.0f)
                       : 1.0f;
    ac.reverb_weight = qrAudioClassReverbWeight(cls);
    ac.occlusion = 0.0f;
    ac.across_water = 0;
    if (!isGlobalOrOmni && !isUi && listenerPosQu && sourcePosQu)
    {
        ac.occlusion = QueryWallOcclusionCached(slotIndex, listenerPosQu, sourcePosQu,
                                                ac.across_water);
    }

    float dryScale = 1.0f;
    float wetScale = 1.0f;
    const float boostedBase = std::clamp(baseGain * classBoost, 0.0f, 1.0f);
    const float sourceGain =
        qrAudioEfxComputeSourceGain(&g_efx, &ac, &cfg, boostedBase, &dryScale, &wetScale);
    ac.dry_scale = dryScale;
    ac.wet_scale = wetScale;
    alSourcef(source, AL_GAIN, std::clamp(sourceGain, 0.0f, 1.0f));

    qrAudioEfxApplySource(&g_efx, slotIndex, source, &ac, &cfg);
    return true;
}

void QrayAudio_GetAudioTelemetry(float *outRoomSizeM, float *outDecayTime, float *outWetGain,
                                 float *outSkyFraction, int *outUnderwater, int *outAvailable,
                                 int *outActive)
{
    QrAudioRoomProbe probe{};
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        probe = g_latestProbe;
    }
    QrAudioEfxStatus st{};
    qrAudioEfxGetStatus(&g_efx, &st);
    if (outRoomSizeM)
    {
        *outRoomSizeM = st.room_size_m;
    }
    if (outDecayTime)
    {
        *outDecayTime = st.decay_time;
    }
    if (outWetGain)
    {
        *outWetGain = st.wet_gain;
    }
    if (outSkyFraction)
    {
        *outSkyFraction = st.sky_fraction;
    }
    if (outUnderwater)
    {
        *outUnderwater = probe.underwater ? 1 : 0;
    }
    if (outAvailable)
    {
        *outAvailable = st.available ? 1 : 0;
    }
    if (outActive)
    {
        *outActive = st.active ? 1 : 0;
    }
}

bool QrayAudio_ShouldResetDevice(void)
{
    return s_qrayAudio.IsModified() || s_qrayHrtfProfile.IsModified();
}

void QrayAudio_ClearResetModified(void)
{
    s_qrayAudio.ClearModified();
    s_qrayHrtfProfile.ClearModified();
}
