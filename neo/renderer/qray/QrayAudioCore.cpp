#include "QrayAudioCore.h"

#include <algorithm>
#include <cmath>

namespace QrayAudioCore
{

void EnsureSceneAccelerator(const EditorScene &scene, D3SceneRayAccelerator &accel)
{
    if (accel.surfacesPtr != scene.surfaces.data() ||
        accel.surfaceCount != scene.surfaces.size())
    {
        BuildD3SceneRayAccelerator(scene, accel);
    }
}

QrAudioRoomProbe ProbeRoom(const EditorScene &scene, D3SceneRayAccelerator &accel,
                           const float listenerOriginQu[3], int underwater)
{
    QrAudioRoomProbe probe{};
    if (!listenerOriginQu || scene.surfaces.empty())
    {
        return probe;
    }

    EnsureSceneAccelerator(scene, accel);

    float distsM[QR_AUDIO_PROBE_RAYS]{};
    int isSky[QR_AUDIO_PROBE_RAYS]{};
    constexpr float kProbeMaxDistQu = kProbeMaxDistMeters * kMetersToDoomUnits;

    for (int i = 0; i < QR_AUDIO_PROBE_RAYS; ++i)
    {
        float dir[3]{};
        qrAudioGetProbeRayDir(i, dir);
        D3SceneProbeHit hit;
        if (ProbeD3EditorSceneRayFast(scene, accel, listenerOriginQu, dir, kProbeMaxDistQu, hit, true,
                                      D3RayFilter_SolidAndSkyOnly))
        {
            if (hit.isSky)
            {
                distsM[i] = kProbeClampMaxMeters;
                isSky[i] = 1;
            }
            else
            {
                distsM[i] = std::clamp(hit.distanceUnits * kDoomUnitsToMeters,
                                       kProbeMinDistMeters, kProbeClampMaxMeters);
                isSky[i] = 0;
            }
        }
        else
        {
            distsM[i] = kProbeClampMaxMeters;
            isSky[i] = (qrAudioGetProbeSkyWeight(i) > 0.0f) ? 1 : 0;
        }
    }

    qrAudioCombineRoomHits(distsM, isSky, QR_AUDIO_PROBE_RAYS, &probe);
    probe.underwater = underwater ? 1 : 0;
    return probe;
}

float CombinePortalOcclusion(float wallOcc, int portalBlockers)
{
    const float wall = std::clamp(wallOcc, 0.0f, 1.0f);
    const float portal =
        (portalBlockers > 0) ? (1.0f - std::exp(-kPortalOcclusionExp * static_cast<float>(portalBlockers)))
                             : 0.0f;
    return std::clamp(std::max(wall, portal), 0.0f, 1.0f);
}

float TraceWallOcclusion(const EditorScene &scene, D3SceneRayAccelerator &accel,
                         const float listenerQu[3], const float sourceQu[3],
                         int portalBlockers)
{
    if (!listenerQu || !sourceQu || scene.surfaces.empty())
    {
        return CombinePortalOcclusion(0.0f, portalBlockers);
    }

    const float dx = sourceQu[0] - listenerQu[0];
    const float dy = sourceQu[1] - listenerQu[1];
    const float dz = sourceQu[2] - listenerQu[2];
    const float distUnits = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(distUnits) || distUnits < 1.0f)
    {
        return CombinePortalOcclusion(0.0f, portalBlockers);
    }

    EnsureSceneAccelerator(scene, accel);

    const float invDist = 1.0f / distUnits;
    const float dirFwd[3] = { dx * invDist, dy * invDist, dz * invDist };

    D3SceneProbeHit fwdHit;
    const bool hitFwd = ProbeD3EditorSceneRayFast(scene, accel, listenerQu, dirFwd, distUnits, fwdHit,
                                                  true, D3RayFilter_OcclusionSolid);
    if (!hitFwd)
    {
        return CombinePortalOcclusion(0.0f, portalBlockers);
    }

    const float dirRev[3] = { -dirFwd[0], -dirFwd[1], -dirFwd[2] };
    D3SceneProbeHit revHit;
    const bool hitRev = ProbeD3EditorSceneRayFast(scene, accel, sourceQu, dirRev, distUnits, revHit,
                                                  true, D3RayFilter_OcclusionSolid);

    float blockedMeters = kOcclusionMaxThicknessMeters;
    if (hitRev)
    {
        const float blockedUnits =
            std::max(0.0f, distUnits - fwdHit.distanceUnits - revHit.distanceUnits);
        blockedMeters = blockedUnits * kDoomUnitsToMeters;
    }

    float wallOcc = std::clamp(kOcclusionThinMin +
                                   (1.0f - kOcclusionThinMin) *
                                       (blockedMeters / kOcclusionMaxThicknessMeters),
                               kOcclusionThinMin, 1.0f);

    if (fwdHit.isAlphaTested || (hitRev && revHit.isAlphaTested))
    {
        wallOcc = std::min(wallOcc, kOcclusionGrateCap);
    }
    else if (fwdHit.isGlass || (hitRev && revHit.isGlass))
    {
        wallOcc = std::min(wallOcc, kOcclusionGlassCap);
    }

    return CombinePortalOcclusion(wallOcc, portalBlockers);
}

float SmoothOcclusion(float current, float target, float dtSec, bool snap)
{
    if (snap || dtSec <= 0.0f)
    {
        return snap ? std::clamp(target, 0.0f, 1.0f) : std::clamp(current, 0.0f, 1.0f);
    }
    const float dt = std::clamp(dtSec, 0.0f, 0.1f);
    const float alpha = 1.0f - std::exp(-dt / kOcclusionSmoothTau);
    return std::clamp(current + (target - current) * alpha, 0.0f, 1.0f);
}

float ComputeDryAttenuation(float distMeters, float minDistMeters, float maxDistMeters, int sourceClass)
{
    const QrAudioSourceClass cls = static_cast<QrAudioSourceClass>(std::clamp(sourceClass, 0, 2));
    const float scale = qrAudioClassAttenuationScale(cls);
    const float mind = std::max(0.0f, minDistMeters);
    const float maxd = std::max(mind, maxDistMeters);
    const float effMax = (scale > 0.01f) ? (mind + (maxd - mind) / scale) : maxd;
    const float dlen = std::max(0.0f, distMeters);
    if (dlen <= mind)
    {
        return 1.0f;
    }
    if (dlen >= effMax)
    {
        return 0.0f;
    }
    const float span = std::max(0.01f, effMax - mind);
    const float frac = std::clamp((dlen - mind) / span, 0.0f, 1.0f);
    const float distNorm = std::pow(frac, 1.55f) * kDistanceNormCutoff;
    return qrAudioDistanceAttenuation(distNorm);
}

float ComputeExtendedMaxDistance(float minDistMeters, float maxDistMeters, int sourceClass)
{
    const QrAudioSourceClass cls = static_cast<QrAudioSourceClass>(std::clamp(sourceClass, 0, 2));
    const float scale = qrAudioClassAttenuationScale(cls);
    const float mind = std::max(0.0f, minDistMeters);
    const float maxd = std::max(mind, maxDistMeters);
    if (scale <= 0.01f || scale >= 0.999f || maxd <= mind)
    {
        return maxd;
    }
    return mind + (maxd - mind) / scale;
}

void LoudnessMeter::Init(int rate, int channels)
{
    *this = LoudnessMeter{};
    sampleRate = std::max(8000, rate);
    numChannels = std::clamp(channels, 1, 2);
    subBlockFrames = std::max(1, sampleRate / 100);
    constexpr float kTwoPi = 6.28318530718f;
    const float rc = 1.0f / (kTwoPi * 80.0f);
    const float dt = 1.0f / static_cast<float>(sampleRate);
    hpfAlpha = rc / (rc + dt);
}

namespace
{

inline void PushFrameEnergy(LoudnessMeter &m, double frameEnergy)
{
    m.curBlockSumSq += frameEnergy;
    m.totalSumSq += frameEnergy;
    ++m.curBlockFrames;
    ++m.totalFrames;

    if (m.curBlockFrames >= m.subBlockFrames)
    {
        const double blockMean = m.curBlockSumSq / static_cast<double>(m.curBlockFrames);
        if (m.ringCount < 10)
        {
            m.blockMeanSq[m.ringIdx] = blockMean;
            m.ringTotalMeanSq += blockMean;
            ++m.ringCount;
            if (m.ringCount == 10)
            {
                m.maxWindowMeanSq = std::max(m.maxWindowMeanSq, m.ringTotalMeanSq / 10.0);
            }
        }
        else
        {
            m.ringTotalMeanSq -= m.blockMeanSq[m.ringIdx];
            m.blockMeanSq[m.ringIdx] = blockMean;
            m.ringTotalMeanSq += blockMean;
            m.maxWindowMeanSq = std::max(m.maxWindowMeanSq, m.ringTotalMeanSq / 10.0);
        }
        m.ringIdx = (m.ringIdx + 1) % 10;
        m.curBlockSumSq = 0.0;
        m.curBlockFrames = 0;
    }
}

} // namespace

void LoudnessMeter::FeedInt16(const short *samples, int numFrames)
{
    if (!samples || numFrames <= 0)
    {
        return;
    }
    constexpr float kInv32768 = 1.0f / 32768.0f;
    if (numChannels == 1)
    {
        for (int i = 0; i < numFrames; ++i)
        {
            const float x = static_cast<float>(samples[i]) * kInv32768;
            const float y = hpfAlpha * (prevOut[0] + x - prevIn[0]);
            prevIn[0] = x;
            prevOut[0] = y;
            PushFrameEnergy(*this, static_cast<double>(y) * static_cast<double>(y));
        }
    }
    else
    {
        for (int i = 0; i < numFrames; ++i)
        {
            const float x0 = static_cast<float>(samples[i * 2 + 0]) * kInv32768;
            const float x1 = static_cast<float>(samples[i * 2 + 1]) * kInv32768;
            const float y0 = hpfAlpha * (prevOut[0] + x0 - prevIn[0]);
            const float y1 = hpfAlpha * (prevOut[1] + x1 - prevIn[1]);
            prevIn[0] = x0;
            prevOut[0] = y0;
            prevIn[1] = x1;
            prevOut[1] = y1;
            const double e = 0.5 * (static_cast<double>(y0) * static_cast<double>(y0) +
                                    static_cast<double>(y1) * static_cast<double>(y1));
            PushFrameEnergy(*this, e);
        }
    }
}

void LoudnessMeter::FeedFloat32768(const float *samples, int numFrames)
{
    if (!samples || numFrames <= 0)
    {
        return;
    }
    constexpr float kInv32768 = 1.0f / 32768.0f;
    if (numChannels == 1)
    {
        for (int i = 0; i < numFrames; ++i)
        {
            const float x = samples[i] * kInv32768;
            const float y = hpfAlpha * (prevOut[0] + x - prevIn[0]);
            prevIn[0] = x;
            prevOut[0] = y;
            PushFrameEnergy(*this, static_cast<double>(y) * static_cast<double>(y));
        }
    }
    else
    {
        for (int i = 0; i < numFrames; ++i)
        {
            const float x0 = samples[i * 2 + 0] * kInv32768;
            const float x1 = samples[i * 2 + 1] * kInv32768;
            const float y0 = hpfAlpha * (prevOut[0] + x0 - prevIn[0]);
            const float y1 = hpfAlpha * (prevOut[1] + x1 - prevIn[1]);
            prevIn[0] = x0;
            prevOut[0] = y0;
            prevIn[1] = x1;
            prevOut[1] = y1;
            const double e = 0.5 * (static_cast<double>(y0) * static_cast<double>(y0) +
                                    static_cast<double>(y1) * static_cast<double>(y1));
            PushFrameEnergy(*this, e);
        }
    }
}

float LoudnessMeter::FinishNormGain() const
{
    double bestMeanSq = maxWindowMeanSq;
    if (bestMeanSq <= 0.0)
    {
        if (ringCount > 0)
        {
            bestMeanSq = ringTotalMeanSq / static_cast<double>(ringCount);
        }
        else if (totalFrames > 0)
        {
            bestMeanSq = totalSumSq / static_cast<double>(totalFrames);
        }
    }
    const double rms = std::sqrt(std::max(0.0, bestMeanSq));
    if (rms < static_cast<double>(kNormSilenceGate))
    {
        return 1.0f;
    }
    const float gain = static_cast<float>(static_cast<double>(kNormTargetRms) / rms);
    return std::clamp(gain, kNormMinGain, kNormMaxGain);
}

float ComputeNormGainInt16(const short *samples, int numFrames, int numChannels, int sampleRate)
{
    LoudnessMeter m;
    m.Init(sampleRate, numChannels);
    m.FeedInt16(samples, numFrames);
    return m.FinishNormGain();
}

} // namespace QrayAudioCore
