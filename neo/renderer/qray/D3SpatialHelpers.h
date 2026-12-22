#pragma once

#include <qray/qray.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

inline constexpr float kD3SpatialUnitsPerMeter = 40.0f;
inline constexpr float kD3MaxSafeRayLengthMeters = 200000.0f;
inline constexpr float kD3MinRayEnvelopeUnits = 32768.0f;
inline constexpr float kD3DefaultFogDistanceUnits = 500.0f;
// Exact ln(2) / (-255.0 * ln(0.982)) matching Doom 3 R_FogImage (0.982^255 Beer-Lambert curve).
inline constexpr float kD3FogHalfExtinctionRatio = 0.14965448f;
// Q2Fog.hlsli packs (0.69315 / halfExtinctionDistance) * 65536 into fp16 (max 65504);
// >= 0.75 m guarantees density * 65536 <= 60570 (strictly finite fp16 on retail shaderParm3 >= 4).
inline constexpr float kD3MinFogHalfExtinctionMeters = 0.75f;
inline constexpr std::array<float, 3> kD3DefaultSmokeWindDir = { 0.45f, 0.20f, 0.87f };

inline QrSpatialConvention MakeD3SpatialConvention()
{
    QrSpatialConvention conv{};
    conv.size = sizeof(QrSpatialConvention);
    conv.version = QR_SPATIAL_CONVENTION_VERSION;
    conv.sceneXAxis = QR_AXIS_POSITIVE_X;
    conv.sceneYAxis = QR_AXIS_POSITIVE_Y;
    conv.sceneZAxis = QR_AXIS_POSITIVE_Z;
    conv.hostIsRightHanded = QR_TRUE;
    conv.reserved0 = 0u;
    conv.reserved[0] = 0u;
    conv.reserved[1] = 0u;
    conv.reserved[2] = 0u;
    conv.reserved[3] = 0u;
    return conv;
}

inline QrSpatialConvention MakeD3SpatialConventionReadbackBuffer()
{
    QrSpatialConvention buf{};
    buf.size = sizeof(QrSpatialConvention);
    return buf;
}

inline bool ValidateD3SpatialConventionReadback(const QrSpatialConvention &expected,
                                               const QrSpatialConvention &actual)
{
    if (actual.size != expected.size ||
        actual.version != expected.version ||
        actual.sceneXAxis != expected.sceneXAxis ||
        actual.sceneYAxis != expected.sceneYAxis ||
        actual.sceneZAxis != expected.sceneZAxis ||
        actual.hostIsRightHanded != expected.hostIsRightHanded ||
        actual.reserved0 != 0u)
    {
        return false;
    }
    for (int i = 0; i < 4; ++i)
    {
        if (actual.reserved[i] != 0u)
        {
            return false;
        }
    }
    return true;
}

inline void SanitizeD3SmokeWindDirection(const float inDir[3], QrFloat3D &outDir)
{
    if (inDir &&
        std::isfinite(inDir[0]) && std::isfinite(inDir[1]) && std::isfinite(inDir[2]))
    {
        const float lenSq = inDir[0] * inDir[0] + inDir[1] * inDir[1] + inDir[2] * inDir[2];
        if (std::isfinite(lenSq) && lenSq > 1e-8f)
        {
            const float inv = 1.0f / std::sqrt(lenSq);
            outDir.data[0] = inDir[0] * inv;
            outDir.data[1] = inDir[1] * inv;
            outDir.data[2] = inDir[2] * inv;
            return;
        }
    }
    const float d0 = kD3DefaultSmokeWindDir[0];
    const float d1 = kD3DefaultSmokeWindDir[1];
    const float d2 = kD3DefaultSmokeWindDir[2];
    const float inv = 1.0f / std::sqrt(d0 * d0 + d1 * d1 + d2 * d2);
    outDir.data[0] = d0 * inv;
    outDir.data[1] = d1 * inv;
    outDir.data[2] = d2 * inv;
}

inline void TransformD3Normal3x3ColsInverseTranspose(const float c0[3], const float c1[3],
                                                     const float c2[3], const float localNormal[3],
                                                     float outWorldNormal[3])
{
    if (!c0 || !c1 || !c2 || !localNormal || !outWorldNormal)
    {
        return;
    }

    const float cof0[3] = {
        c1[1] * c2[2] - c1[2] * c2[1],
        c1[2] * c2[0] - c1[0] * c2[2],
        c1[0] * c2[1] - c1[1] * c2[0],
    };
    const float cof1[3] = {
        c2[1] * c0[2] - c2[2] * c0[1],
        c2[2] * c0[0] - c2[0] * c0[2],
        c2[0] * c0[1] - c2[1] * c0[0],
    };
    const float cof2[3] = {
        c0[1] * c1[2] - c0[2] * c1[1],
        c0[2] * c1[0] - c0[0] * c1[2],
        c0[0] * c1[1] - c0[1] * c1[0],
    };

    const float det = c0[0] * cof0[0] + c0[1] * cof0[1] + c0[2] * cof0[2];
    float ox = 0.0f;
    float oy = 0.0f;
    float oz = 0.0f;
    if (std::isfinite(det) && std::fabs(det) > 1e-12f)
    {
        // sign(det) * cof(M) = |det| * (M^-1)^T: exact direction for both det > 0 and det < 0.
        const float detSign = (det < 0.0f) ? -1.0f : 1.0f;
        ox = (cof0[0] * localNormal[0] + cof1[0] * localNormal[1] + cof2[0] * localNormal[2]) *
             detSign;
        oy = (cof0[1] * localNormal[0] + cof1[1] * localNormal[1] + cof2[1] * localNormal[2]) *
             detSign;
        oz = (cof0[2] * localNormal[0] + cof1[2] * localNormal[1] + cof2[2] * localNormal[2]) *
             detSign;
    }
    else
    {
        ox = c0[0] * localNormal[0] + c1[0] * localNormal[1] + c2[0] * localNormal[2];
        oy = c0[1] * localNormal[0] + c1[1] * localNormal[1] + c2[1] * localNormal[2];
        oz = c0[2] * localNormal[0] + c1[2] * localNormal[1] + c2[2] * localNormal[2];
    }

    const float lenSq = ox * ox + oy * oy + oz * oz;
    if (std::isfinite(lenSq) && lenSq > 1e-12f)
    {
        const float inv = 1.0f / std::sqrt(lenSq);
        outWorldNormal[0] = ox * inv;
        outWorldNormal[1] = oy * inv;
        outWorldNormal[2] = oz * inv;
    }
    else
    {
        outWorldNormal[0] = 0.0f;
        outWorldNormal[1] = 0.0f;
        outWorldNormal[2] = 1.0f;
    }
}

inline void TransformD3NormalInverseTranspose(const float modelMatrix[16],
                                              const float localNormal[3],
                                              float outWorldNormal[3])
{
    if (!modelMatrix)
    {
        return;
    }
    const float c0[3] = { modelMatrix[0], modelMatrix[1], modelMatrix[2] };
    const float c1[3] = { modelMatrix[4], modelMatrix[5], modelMatrix[6] };
    const float c2[3] = { modelMatrix[8], modelMatrix[9], modelMatrix[10] };
    TransformD3Normal3x3ColsInverseTranspose(c0, c1, c2, localNormal, outWorldNormal);
}

inline void TransformD3RowBasisNormalInverseTranspose(const float rot[3][3],
                                                      const float localNormal[3],
                                                      float outWorldNormal[3])
{
    if (!rot)
    {
        return;
    }
    // In D3Proc.cpp, dst.pos = rot[0]*x + rot[1]*y + rot[2]*z + offset, so rot[k] are columns.
    TransformD3Normal3x3ColsInverseTranspose(rot[0], rot[1], rot[2], localNormal, outWorldNormal);
}

inline float ComputeD3SceneRayEnvelopeUnits(const float boundsMin[3], const float boundsMax[3],
                                            bool hasBounds, const float camOrigin[3],
                                            float unitsPerMeter = kD3SpatialUnitsPerMeter)
{
    const float safeUpm = (std::isfinite(unitsPerMeter) && unitsPerMeter > 0.0f)
                              ? unitsPerMeter
                              : kD3SpatialUnitsPerMeter;
    const float maxAllowedUnits = kD3MaxSafeRayLengthMeters * safeUpm;
    float envelope = kD3MinRayEnvelopeUnits;

    if (hasBounds && boundsMin && boundsMax && camOrigin &&
        std::isfinite(boundsMin[0]) && std::isfinite(boundsMin[1]) && std::isfinite(boundsMin[2]) &&
        std::isfinite(boundsMax[0]) && std::isfinite(boundsMax[1]) && std::isfinite(boundsMax[2]) &&
        std::isfinite(camOrigin[0]) && std::isfinite(camOrigin[1]) && std::isfinite(camOrigin[2]) &&
        boundsMin[0] <= boundsMax[0] && boundsMin[1] <= boundsMax[1] &&
        boundsMin[2] <= boundsMax[2])
    {
        float maxDistSq = 0.0f;
        for (int a = 0; a < 3; ++a)
        {
            const float dMin = std::fabs(boundsMin[a] - camOrigin[a]);
            const float dMax = std::fabs(boundsMax[a] - camOrigin[a]);
            const float d = std::max(dMin, dMax);
            maxDistSq += d * d;
        }
        if (std::isfinite(maxDistSq) && maxDistSq > 0.0f)
        {
            envelope = std::max(envelope, std::sqrt(maxDistSq) * 1.25f);
        }
    }

    if (!std::isfinite(envelope) || envelope <= 0.0f)
    {
        return kD3MinRayEnvelopeUnits;
    }
    return std::clamp(envelope, kD3MinRayEnvelopeUnits, maxAllowedUnits);
}

struct D3FogVolumeCandidate
{
    uint64_t uniqueID = 0;
    float minsQu[3] = {};
    float maxsQu[3] = {};
    QrFogVolume volume{};
};

inline bool BuildD3FogVolumeMeters(const float minsQu[3], const float maxsQu[3],
                                   const float colorRgb[3], float fogDistanceQu,
                                   float unitsPerMeter, QrFogVolume &outVolume)
{
    if (!minsQu || !maxsQu || !colorRgb || !std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f)
    {
        return false;
    }
    for (int a = 0; a < 3; ++a)
    {
        if (!std::isfinite(minsQu[a]) || !std::isfinite(maxsQu[a]) || !std::isfinite(colorRgb[a]))
        {
            return false;
        }
    }

    QrFogVolume vol{};
    for (int a = 0; a < 3; ++a)
    {
        const float lo = std::min(minsQu[a], maxsQu[a]);
        const float hi = std::max(minsQu[a], maxsQu[a]);
        if ((hi - lo) <= 1e-3f)
        {
            return false;
        }
        vol.pointA.data[a] = lo / unitsPerMeter;
        vol.pointB.data[a] = hi / unitsPerMeter;
        vol.color.data[a] = std::clamp(colorRgb[a], 0.0f, 1.0f);
    }

    const float effFogDistQu = (std::isfinite(fogDistanceQu) && fogDistanceQu > 1.0f)
                                   ? fogDistanceQu
                                   : kD3DefaultFogDistanceUnits;
    vol.halfExtinctionDistance =
        std::max(kD3MinFogHalfExtinctionMeters, (effFogDistQu * kD3FogHalfExtinctionRatio) / unitsPerMeter);
    vol.softface = 0u;
    outVolume = vol;
    return true;
}

inline void SelectD3FogVolumes(const std::vector<D3FogVolumeCandidate> &candidates,
                               const float camOriginQu[3], std::vector<QrFogVolume> &outVolumes)
{
    outVolumes.clear();
    if (candidates.empty())
    {
        return;
    }

    struct RankedFog
    {
        float distSq = 0.0f;
        uint64_t uniqueID = 0;
        size_t idx = 0;
    };

    std::vector<RankedFog> ranked;
    ranked.reserve(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i)
    {
        const D3FogVolumeCandidate &c = candidates[i];
        float distSq = 0.0f;
        if (camOriginQu &&
            std::isfinite(camOriginQu[0]) && std::isfinite(camOriginQu[1]) &&
            std::isfinite(camOriginQu[2]))
        {
            for (int a = 0; a < 3; ++a)
            {
                const float lo = std::min(c.minsQu[a], c.maxsQu[a]);
                const float hi = std::max(c.minsQu[a], c.maxsQu[a]);
                float delta = 0.0f;
                if (camOriginQu[a] < lo)
                {
                    delta = lo - camOriginQu[a];
                }
                else if (camOriginQu[a] > hi)
                {
                    delta = camOriginQu[a] - hi;
                }
                distSq += delta * delta;
            }
        }
        ranked.push_back(RankedFog{ distSq, c.uniqueID, i });
    }

    std::sort(ranked.begin(), ranked.end(), [](const RankedFog &a, const RankedFog &b) {
        if (a.distSq != b.distSq)
        {
            return a.distSq < b.distSq;
        }
        return a.uniqueID < b.uniqueID;
    });

    const size_t limit = std::min<size_t>(ranked.size(), QR_MAX_FOG_VOLUMES);
    outVolumes.reserve(limit);
    for (size_t i = 0; i < limit; ++i)
    {
        outVolumes.push_back(candidates[ranked[i].idx].volume);
    }
}

struct D3ViewCandidate
{
    int index = -1;
    int64_t viewportArea = 0;
    bool followedByCopyRender = false;
};

inline int SelectD3Primary3DViewIndex(const std::vector<D3ViewCandidate> &candidates)
{
    if (candidates.empty())
    {
        return -1;
    }

    std::vector<size_t> eligible;
    eligible.reserve(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i)
    {
        const bool hasLaterCandidate = (i + 1u) < candidates.size();
        if (candidates[i].followedByCopyRender && hasLaterCandidate)
        {
            continue;
        }
        eligible.push_back(i);
    }

    if (eligible.empty())
    {
        for (size_t i = 0; i < candidates.size(); ++i)
        {
            eligible.push_back(i);
        }
    }

    size_t bestIdx = eligible[0];
    int64_t bestArea = candidates[bestIdx].viewportArea;
    for (size_t k = 1u; k < eligible.size(); ++k)
    {
        const size_t ci = eligible[k];
        if (candidates[ci].viewportArea >= bestArea)
        {
            bestArea = candidates[ci].viewportArea;
            bestIdx = ci;
        }
    }
    return candidates[bestIdx].index;
}

inline float ComputeD3ModelMatrixMaxAxisScale(const float modelMatrix[16])
{
    if (!modelMatrix)
    {
        return 1.0f;
    }
    const float sx = std::sqrt(modelMatrix[0] * modelMatrix[0] + modelMatrix[1] * modelMatrix[1] +
                               modelMatrix[2] * modelMatrix[2]);
    const float sy = std::sqrt(modelMatrix[4] * modelMatrix[4] + modelMatrix[5] * modelMatrix[5] +
                               modelMatrix[6] * modelMatrix[6]);
    const float sz = std::sqrt(modelMatrix[8] * modelMatrix[8] + modelMatrix[9] * modelMatrix[9] +
                               modelMatrix[10] * modelMatrix[10]);
    float maxScale = 0.0f;
    if (std::isfinite(sx))
    {
        maxScale = std::max(maxScale, sx);
    }
    if (std::isfinite(sy))
    {
        maxScale = std::max(maxScale, sy);
    }
    if (std::isfinite(sz))
    {
        maxScale = std::max(maxScale, sz);
    }
    return (maxScale > 1e-4f) ? maxScale : 1.0f;
}

inline bool ShouldApplyD3EffectFaceCull(bool isSingleSided,
                                         bool isGuiSurface,
                                         bool isDecal,
                                         bool isEffectSprite,
                                         bool isSpectrumDecal,
                                         bool hasEntityDef,
                                         bool hasDeform)
{
    // 3D GUI surfaces are already frustum/backface culled by R_PreciseCullSurface
    // before R_RenderGuiSurf emits quads, and guiModelMatrix normally has det < 0
    // because GUI T runs top-to-bottom while quads wind outward.
    return isSingleSided && !isGuiSurface && !isDecal && !isEffectSprite &&
           !isSpectrumDecal && hasEntityDef && !hasDeform;
}

inline bool ShouldCullD3EffectTriangle(const float p0[3], const float p1[3], const float p2[3],
                                       const float vieworg[3], float modelMatrixDet,
                                       bool isFrontSided, bool isBackSided)
{
    if ((!isFrontSided && !isBackSided) || !p0 || !p1 || !p2 || !vieworg)
    {
        return false;
    }
    const float e1[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
    const float e2[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
    const float fn[3] = {
        e1[1] * e2[2] - e1[2] * e2[1],
        e1[2] * e2[0] - e1[0] * e2[2],
        e1[0] * e2[1] - e1[1] * e2[0],
    };
    const float toCam[3] = { vieworg[0] - p0[0], vieworg[1] - p0[1], vieworg[2] - p0[2] };
    const float detSign = (modelMatrixDet < 0.0f) ? -1.0f : 1.0f;
    const float facing = (fn[0] * toCam[0] + fn[1] * toCam[1] + fn[2] * toCam[2]) * detSign;
    return (isFrontSided && facing <= 0.0f) || (isBackSided && facing >= 0.0f);
}

inline void NudgeD3PointTowardCamera(const float point[3], const float vieworg[3],
                                     float nudgeUnits, float outPoint[3])
{
    if (!point || !outPoint)
    {
        return;
    }
    outPoint[0] = point[0];
    outPoint[1] = point[1];
    outPoint[2] = point[2];
    if (!vieworg || !std::isfinite(nudgeUnits) || nudgeUnits <= 0.0f ||
        !std::isfinite(point[0]) || !std::isfinite(point[1]) || !std::isfinite(point[2]) ||
        !std::isfinite(vieworg[0]) || !std::isfinite(vieworg[1]) || !std::isfinite(vieworg[2]))
    {
        return;
    }
    const float dx = vieworg[0] - point[0];
    const float dy = vieworg[1] - point[1];
    const float dz = vieworg[2] - point[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distSq) || distSq <= 1e-8f)
    {
        return;
    }
    const float dist = std::sqrt(distSq);
    const float step = std::min(nudgeUnits, dist * 0.5f) / dist;
    outPoint[0] = point[0] + dx * step;
    outPoint[1] = point[1] + dy * step;
    outPoint[2] = point[2] + dz * step;
}

// Per-frame CPU budget helper for lazy PBR material creation so bursts of newly
// revealed surfaces (e.g. behind an opening door) never stall a single frame.
struct D3FrameMaterialBudget
{
    float budgetMs = 0.0f; // <= 0 means unlimited
    uint32_t buildsThisFrame = 0u;
    double elapsedMsThisFrame = 0.0;

    void Reset(float maxMs)
    {
        budgetMs = maxMs;
        buildsThisFrame = 0u;
        elapsedMsThisFrame = 0.0;
    }

    bool CanBuildAnother() const
    {
        if (budgetMs <= 0.0f || buildsThisFrame == 0u)
        {
            return true;
        }
        return elapsedMsThisFrame < static_cast<double>(budgetMs);
    }

    void RecordBuild(double durationMs)
    {
        ++buildsThisFrame;
        if (durationMs > 0.0)
        {
            elapsedMsThisFrame += durationMs;
        }
    }
};
