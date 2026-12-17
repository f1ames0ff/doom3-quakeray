#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <EditorSpatial.h>
#include <qray/audio_acoustics.h>
#include <qray/audio_device.h>
#include <qray/audio_efx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

idCVar s_qrayAudio("s_qrayAudio", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                   "enable QuakeRay neutral HRTF, BSinc24 resampler, and acoustic EFX");
idCVar s_qrayHrtfProfile("s_qrayHrtfProfile", "neutral", CVAR_SOUND | CVAR_ARCHIVE,
                         "QuakeRay HRTF profile: neutral, kemar, or custom specifier");
idCVar s_qrayAcousticsMode("s_qrayAcousticsMode", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_INTEGER,
                           "QuakeRay ray-probed EFX reverb mode: 0=off, 1=subtle, 2=normal",
                           0, 2);
idCVar s_qrayAcousticsOverride("s_qrayAcousticsOverride", "0", CVAR_SOUND | CVAR_ARCHIVE | CVAR_BOOL,
                               "override native Doom 3 .efx files with QuakeRay procedural EFX on all maps");
idCVar s_qrayOcclusion("s_qrayOcclusion", "1", CVAR_SOUND | CVAR_ARCHIVE | CVAR_FLOAT,
                       "QuakeRay wall/portal occlusion strength (0=off, 1=full)", 0.0f, 1.0f);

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
QrAudioRoomProbe g_latestProbe{};
bool g_hasLastProbe = false;
float g_lastProbePos[3] = {};
float g_lastProbeTime = -1000.0f;
std::atomic<bool> g_underwater{false};

// Main-thread only: cached AABB acceleration over static EditorScene::surfaces.
std::mutex g_sceneMutex;
D3SceneRayAccelerator g_audioAccel;

constexpr float kDoomUnitsToMeters = 0.0254f;

void EnsureAudioAcceleratorLocked(const EditorScene &scene)
{
    if (g_audioAccel.surfacesPtr != scene.surfaces.data() ||
        g_audioAccel.surfaceCount != scene.surfaces.size())
    {
        BuildD3SceneRayAccelerator(scene, g_audioAccel);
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
    common->Printf("  Probe: valid=%d mean=%.2fm median=%.2fm skyFrac=%.2f overrideNativeEfx=%d occlusion=%.2f\n",
                   probeCopy.valid, probeCopy.mean_dist_m, probeCopy.median_dist_m,
                   probeCopy.sky_fraction, s_qrayAcousticsOverride.GetBool() ? 1 : 0,
                   s_qrayOcclusion.GetFloat());
}

QrAudioEfxConfig BuildCurrentEfxConfig()
{
    QrAudioEfxConfig cfg{};
    cfg.mode = std::clamp(s_qrayAcousticsMode.GetInteger(), 0, 2);
    cfg.reverb_gain = 1.0f;
    cfg.enable_occlusion = (s_qrayOcclusion.GetFloat() > 0.001f) ? 1 : 0;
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

    qrAudioEfxInit(&g_efx, device, maxSources);
    // Doom 3 already scales listener/source positions by DOOM_TO_METERS (0.0254).
    alListenerf(AL_METERS_PER_UNIT, 1.0f);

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
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe = QrAudioRoomProbe{};
        g_hasLastProbe = false;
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
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe = QrAudioRoomProbe{};
        g_hasLastProbe = false;
        g_lastProbeTime = -1000.0f;
    }
    g_underwater.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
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

void QrayAudio_SetUnderwater(bool underwater)
{
    g_underwater.store(underwater, std::memory_order_relaxed);
}

bool QrayAudio_ShouldComputeOcclusion(bool mapHasNativeEfx)
{
    if (!s_qrayAudio.GetBool() || s_qrayOcclusion.GetFloat() <= 0.001f ||
        s_qrayAcousticsMode.GetInteger() <= 0 || !g_efx.available || !g_efx.active)
    {
        return false;
    }
    if (mapHasNativeEfx && !s_qrayAcousticsOverride.GetBool())
    {
        return false;
    }
    return true;
}

float QrayAudio_ComputeOcclusion(const float listenerOriginQu[3], const float sourceOriginQu[3])
{
    if (!listenerOriginQu || !sourceOriginQu || !s_qrayAudio.GetBool() ||
        s_qrayOcclusion.GetFloat() <= 0.001f || !QrayScene_HasLoadedWorld())
    {
        return 0.0f;
    }

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        return 0.0f;
    }

    const float dx = sourceOriginQu[0] - listenerOriginQu[0];
    const float dy = sourceOriginQu[1] - listenerOriginQu[1];
    const float dz = sourceOriginQu[2] - listenerOriginQu[2];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dist < 1.0f || !std::isfinite(dist))
    {
        return 0.0f;
    }

    const float dir[3] = { dx / dist, dy / dist, dz / dist };
    // Ignore hits right at the source position (embedded in a surface, sprite, etc.).
    const float maxDist = dist - std::min(8.0f, dist * 0.1f);
    if (maxDist <= 0.0f)
    {
        return 0.0f;
    }

    D3SceneProbeHit hit;
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        EnsureAudioAcceleratorLocked(rt.scene);
        if (!ProbeD3EditorSceneRayFast(rt.scene, g_audioAccel, listenerOriginQu, dir,
                                       maxDist, hit, true))
        {
            return 0.0f;
        }
    }

    if (hit.isSky || hit.isWater)
    {
        return 0.0f;
    }
    if (hit.isAlphaTested)
    {
        return 0.35f;
    }
    if (hit.isGlass)
    {
        return 0.55f;
    }
    return 1.0f;
}

void QrayAudio_UpdateRoomProbeMainThread(const float listenerOriginQu[3], float floatTimeSec)
{
    if (!listenerOriginQu || !s_qrayAudio.GetBool() ||
        s_qrayAcousticsMode.GetInteger() <= 0 || !QrayScene_HasLoadedWorld())
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.valid = 0;
        return;
    }

    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    if (rt.scene.surfaces.empty())
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.valid = 0;
        return;
    }

    const float dx = listenerOriginQu[0] - g_lastProbePos[0];
    const float dy = listenerOriginQu[1] - g_lastProbePos[1];
    const float dz = listenerOriginQu[2] - g_lastProbePos[2];
    const float movedSq = dx * dx + dy * dy + dz * dz;
    if (g_hasLastProbe && movedSq < 16.0f * 16.0f &&
        std::fabs(floatTimeSec - g_lastProbeTime) < 0.125f)
    {
        const int underwater = g_underwater.load(std::memory_order_relaxed) ? 1 : 0;
        std::lock_guard<std::mutex> lock(g_probeMutex);
        g_latestProbe.underwater = underwater;
        return;
    }

    float distsM[QR_AUDIO_PROBE_RAYS]{};
    int   isSky[QR_AUDIO_PROBE_RAYS]{};
    constexpr float kProbeMaxDistQu = 26.0f / kDoomUnitsToMeters; // >24m clamp

    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        EnsureAudioAcceleratorLocked(rt.scene);
        for (int i = 0; i < QR_AUDIO_PROBE_RAYS; ++i)
        {
            float dir[3]{};
            qrAudioGetProbeRayDir(i, dir);
            D3SceneProbeHit hit;
            if (ProbeD3EditorSceneRayFast(rt.scene, g_audioAccel, listenerOriginQu, dir,
                                          kProbeMaxDistQu, hit, true))
            {
                distsM[i] = hit.distanceUnits * kDoomUnitsToMeters;
                isSky[i] = hit.isSky ? 1 : 0;
            }
            else
            {
                distsM[i] = 24.0f;
                isSky[i] = 0;
            }
        }
    }

    QrAudioRoomProbe probe{};
    qrAudioCombineRoomHits(distsM, isSky, QR_AUDIO_PROBE_RAYS, &probe);
    probe.underwater = g_underwater.load(std::memory_order_relaxed) ? 1 : 0;

    std::memcpy(g_lastProbePos, listenerOriginQu, sizeof(g_lastProbePos));
    g_lastProbeTime = floatTimeSec;
    g_hasLastProbe = true;

    std::lock_guard<std::mutex> lock(g_probeMutex);
    g_latestProbe = probe;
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
                                  bool mapHasNativeEfx, float distMeters, float maxDistMeters,
                                  bool enviroSuit, float occlusion, int sourceClass)
{
    if (!source || !s_qrayAudio.GetBool())
    {
        return false;
    }

    if (g_hasDirectChannelsRemix || g_hasDirectChannels)
    {
        if (isGlobalOrOmni && isStereo)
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

    const int cls = std::clamp(sourceClass, 0, 2);
    const QrAudioSourceClass sourceQrayClass = static_cast<QrAudioSourceClass>(cls);
    const float occlScale = std::clamp(s_qrayOcclusion.GetFloat(), 0.0f, 1.0f);

    QrAudioSourceAcoustic ac{};
    ac.is_first_person = isGlobalOrOmni ? 1 : 0;
    ac.is_ui = (isGlobalOrOmni && isStereo) ? 1 : 0;
    ac.is_explosive = (sourceQrayClass == QR_AUDIO_CLASS_EXPLOSION) ? 1 : 0;
    // Doom 3 already applies its own distance envelope to AL_GAIN, so keep the SDK
    // dry attenuation neutral and only apply the relative class attenuation boost.
    ac.dry_atten = 1.0f;
    ac.occlusion = std::clamp(occlusion, 0.0f, 1.0f) * occlScale;
    ac.reverb_weight = qrAudioClassReverbWeight(sourceQrayClass);

    ALfloat currentGain = 1.0f;
    alGetSourcef(source, AL_GAIN, &currentGain);
    float baseGain = std::max(0.0f, currentGain);
    if (!isGlobalOrOmni && maxDistMeters > 0.01f && distMeters > 0.0f)
    {
        const float distNorm = std::clamp(distMeters / maxDistMeters, 0.0f, 1.0f);
        const float attDefault = qrAudioDistanceAttenuation(distNorm);
        const float attClass = qrAudioDistanceAttenuation(
            std::min(1.0f, distNorm * qrAudioClassAttenuationScale(sourceQrayClass)));
        float classAttenBoost = 1.0f;
        if (attDefault > 1e-4f && attClass > attDefault)
        {
            classAttenBoost = std::min(3.0f, attClass / attDefault);
        }
        baseGain = std::clamp(baseGain * classAttenBoost * qrAudioClassGainBoost(sourceQrayClass),
                              0.0f, 4.0f);
    }

    float dryScale = 1.0f;
    float wetScale = 1.0f;
    const float finalGain = qrAudioEfxComputeSourceGain(&g_efx, &ac, &cfg, baseGain,
                                                        &dryScale, &wetScale);
    ac.dry_scale = dryScale;
    ac.wet_scale = wetScale;
    alSourcef(source, AL_GAIN, std::min(1.0f, std::max(0.0f, finalGain)));

    qrAudioEfxApplySource(&g_efx, slotIndex, source, &ac, &cfg);
    return true;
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
