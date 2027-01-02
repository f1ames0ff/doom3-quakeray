#pragma once

#include <qray/qray.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// Pure C++20 dynamic geometry winding, smooth-normal, and live-stage selection helpers.
// Shared between QrayDynamics.cpp (live dhewm3 upload) and D3ParityTests.cpp (unit tests).

namespace d3dyn
{

inline void Normalize3(float v[3])
{
    const float lenSq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (lenSq > 1e-12f && std::isfinite(lenSq))
    {
        const float inv = 1.0f / std::sqrt(lenSq);
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
    }
    else
    {
        v[0] = 0.0f;
        v[1] = 0.0f;
        v[2] = 1.0f;
    }
}

inline void Cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

} // namespace d3dyn

// Converts Doom 3 CW triangle indices to QuakeRay CCW winding deterministically:
//   swapToCcw = (modelMatrixDet >= 0.0f) != backSided
// Never performs per-triangle Dot3(geoN, avgN) flipping, which would invert valid front-facing
// triangles at sharply bent MD5 joints (especially under unsmoothedTangents).
template <typename IndexT>
inline void BuildD3DynamicCcwIndices(const IndexT *srcIndices, size_t nIndices, size_t nVerts,
                                     float modelMatrixDet, bool backSided, bool twoSided,
                                     std::vector<uint32_t> &outIndices)
{
    outIndices.clear();
    if (!srcIndices || nIndices < 3u || nVerts == 0u)
    {
        return;
    }

    outIndices.reserve(twoSided ? (nIndices * 2u) : nIndices);
    const bool swapToCcw = (modelMatrixDet >= 0.0f) != backSided;
    const uint32_t vertOffset = static_cast<uint32_t>(nVerts);

    for (size_t t = 0; t + 2u < nIndices; t += 3u)
    {
        const IndexT raw0 = srcIndices[t + 0u];
        const IndexT raw1 = srcIndices[t + (swapToCcw ? 2u : 1u)];
        const IndexT raw2 = srcIndices[t + (swapToCcw ? 1u : 2u)];
        if constexpr (std::is_signed_v<IndexT>)
        {
            if (raw0 < 0 || raw1 < 0 || raw2 < 0)
            {
                continue;
            }
        }
        const uint32_t i0 = static_cast<uint32_t>(raw0);
        const uint32_t i1 = static_cast<uint32_t>(raw1);
        const uint32_t i2 = static_cast<uint32_t>(raw2);
        if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts)
        {
            continue;
        }

        outIndices.push_back(i0);
        outIndices.push_back(i1);
        outIndices.push_back(i2);
        if (twoSided)
        {
            outIndices.push_back(vertOffset + i0);
            outIndices.push_back(vertOffset + i2);
            outIndices.push_back(vertOffset + i1);
        }
    }
}

// Recomputes smooth unit-face-normal-weighted vertex normals in world space from deterministic
// CCW triangles for unsmoothedTangents meshes (geo->dominantTris != nullptr), welding across UV
// seams via silIndexes when valid so QuakeRay primary-ray normal interpolation never inherits
// inverted dominant-triangle normals at bent finger/limb joints.
template <typename IndexT, typename SilIndexT>
inline void ComputeD3DynamicSmoothNormals(std::vector<QrVertex> &verts, size_t nVerts,
                                          const IndexT *srcIndices, size_t nSrcIndices,
                                          const SilIndexT *silIndices, size_t nSilIndices,
                                          const std::vector<uint32_t> &ccwIndices, bool twoSided,
                                          std::vector<uint32_t> *silRemapScratch = nullptr)
{
    if (nVerts == 0u || verts.size() < nVerts || ccwIndices.size() < 3u)
    {
        return;
    }

    std::vector<uint32_t> localRemap;
    std::vector<uint32_t> &vertToSil = silRemapScratch ? *silRemapScratch : localRemap;
    const bool useSil = (srcIndices != nullptr && silIndices != nullptr &&
                         nSrcIndices > 0u && nSilIndices == nSrcIndices);
    if (useSil)
    {
        vertToSil.resize(nVerts);
        for (size_t v = 0; v < nVerts; ++v)
        {
            vertToSil[v] = static_cast<uint32_t>(v);
        }
        for (size_t k = 0; k < nSrcIndices; ++k)
        {
            const IndexT sv = srcIndices[k];
            const SilIndexT si = silIndices[k];
            if constexpr (std::is_signed_v<IndexT>)
            {
                if (sv < 0)
                {
                    continue;
                }
            }
            if constexpr (std::is_signed_v<SilIndexT>)
            {
                if (si < 0)
                {
                    continue;
                }
            }
            if (static_cast<size_t>(sv) < nVerts && static_cast<size_t>(si) < nVerts)
            {
                vertToSil[static_cast<size_t>(sv)] = static_cast<uint32_t>(si);
            }
        }
        for (size_t v = 0; v < nVerts; ++v)
        {
            uint32_t root = vertToSil[v];
            uint32_t guard = 0u;
            while (vertToSil[root] != root && guard < 8u)
            {
                root = vertToSil[root];
                ++guard;
            }
            vertToSil[v] = root;
        }
    }

    for (size_t v = 0; v < nVerts; ++v)
    {
        verts[v].normal[0] = 0.0f;
        verts[v].normal[1] = 0.0f;
        verts[v].normal[2] = 0.0f;
    }

    const size_t stride = twoSided ? 6u : 3u;
    for (size_t t = 0; t + 2u < ccwIndices.size(); t += stride)
    {
        const uint32_t i0 = ccwIndices[t + 0u];
        const uint32_t i1 = ccwIndices[t + 1u];
        const uint32_t i2 = ccwIndices[t + 2u];
        if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts)
        {
            continue;
        }

        const QrVertex &v0 = verts[i0];
        const QrVertex &v1 = verts[i1];
        const QrVertex &v2 = verts[i2];
        const float e1[3] = {
            v1.position[0] - v0.position[0],
            v1.position[1] - v0.position[1],
            v1.position[2] - v0.position[2],
        };
        const float e2[3] = {
            v2.position[0] - v0.position[0],
            v2.position[1] - v0.position[1],
            v2.position[2] - v0.position[2],
        };
        float fn[3]{};
        d3dyn::Cross3(e1, e2, fn);
        const float lenSq = fn[0] * fn[0] + fn[1] * fn[1] + fn[2] * fn[2];
        if (lenSq <= 1e-12f || !std::isfinite(lenSq))
        {
            continue;
        }
        const float invLen = 1.0f / std::sqrt(lenSq);
        fn[0] *= invLen;
        fn[1] *= invLen;
        fn[2] *= invLen;

        const uint32_t dst[3] = {
            useSil ? vertToSil[i0] : i0,
            useSil ? vertToSil[i1] : i1,
            useSil ? vertToSil[i2] : i2,
        };
        for (uint32_t d : dst)
        {
            verts[d].normal[0] += fn[0];
            verts[d].normal[1] += fn[1];
            verts[d].normal[2] += fn[2];
        }
    }

    for (size_t v = 0; v < nVerts; ++v)
    {
        if (!useSil || vertToSil[v] == v)
        {
            d3dyn::Normalize3(verts[v].normal);
        }
    }
    if (useSil)
    {
        for (size_t v = 0; v < nVerts; ++v)
        {
            const uint32_t root = vertToSil[v];
            if (root != v)
            {
                verts[v].normal[0] = verts[root].normal[0];
                verts[v].normal[1] = verts[root].normal[1];
                verts[v].normal[2] = verts[root].normal[2];
            }
        }
    }

    if (twoSided && verts.size() >= nVerts * 2u)
    {
        for (size_t v = 0; v < nVerts; ++v)
        {
            verts[nVerts + v].normal[0] = -verts[v].normal[0];
            verts[nVerts + v].normal[1] = -verts[v].normal[1];
            verts[nVerts + v].normal[2] = -verts[v].normal[2];
        }
    }
}

enum class D3LiveStageLighting : uint8_t
{
    Ambient = 0,
    Bump = 1,
    Diffuse = 2,
    Specular = 3,
};

struct D3LiveStageDesc
{
    D3LiveStageLighting lighting = D3LiveStageLighting::Ambient;
    bool hasImage = false;
    bool conditionActive = true;
    bool isNoDrawBlend = false; // GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE
    bool masksColor = false;    // (drawStateBits & GLS_COLORMASK) != 0
};

// 2-pass live idMaterial stage picker: prefers SL_DIFFUSE over SL_AMBIENT while skipping
// SL_BUMP/SL_SPECULAR, inactive conditionRegister stages, no-draw gl_zero/gl_one stages, and
// color-masked stages.
inline int PickD3LiveFallbackStageIndex(const D3LiveStageDesc *stages, int numStages)
{
    if (!stages || numStages <= 0)
    {
        return -1;
    }

    for (int pass = 0; pass < 2; ++pass)
    {
        const D3LiveStageLighting wanted =
            (pass == 0) ? D3LiveStageLighting::Diffuse : D3LiveStageLighting::Ambient;
        for (int i = 0; i < numStages; ++i)
        {
            const D3LiveStageDesc &st = stages[i];
            if (st.lighting != wanted || !st.hasImage || !st.conditionActive ||
                st.isNoDrawBlend || st.masksColor)
            {
                continue;
            }
            return i;
        }
    }
    return -1;
}

// Classifies QuakeRay ray visibility for a Doom 3 dynamic render entity:
//   1. Viewmodels / view-restricted models -> FIRST_PERSON
//   2. Player body / head / world weapon (suppressed in primary player view) -> FIRST_PERSON_VIEWER
//   3. All other world entities -> WORLD_0
inline QrGeometryPrimaryVisibilityType ClassifyD3EntityVisibility(bool weaponDepthHack,
                                                           int allowSurfaceInViewID,
                                                           int suppressSurfaceInViewID,
                                                           int viewId)
{
    if (weaponDepthHack || (viewId > 0 && allowSurfaceInViewID == viewId))
    {
        return QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON;
    }
    if (viewId > 0 && suppressSurfaceInViewID == viewId)
    {
        return QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON_VIEWER;
    }
    return QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0;
}

// Returns true when an entity hidden from the first-person primary camera (e.g. player body,
// attached head, world weapon) must still be skinned and uploaded for reflections/shadows.
inline bool ShouldPrepareD3FirstPersonViewerEntity(bool isStaticWorldModel,
                                                   int allowSurfaceInViewID,
                                                   int suppressSurfaceInViewID,
                                                   int viewId)
{
    return !isStaticWorldModel &&
           viewId > 0 &&
           suppressSurfaceInViewID == viewId &&
           (allowSurfaceInViewID == 0 || allowSurfaceInViewID == viewId);
}

struct D3FpvShadowIgnoreCandidate
{
    bool valid = false;
    bool isSpotlight = false;
    float powerSum = 0.0f;
    uint64_t uniqueID = 0ull;
};

// Selects the primary first-person weapon light (flashlight spotlight preferred over point
// muzzleFlash/nozzleGlow/guiLight; highest luminous power breaks ties) whose shadow rays must
// ignore FIRST_PERSON_VIEWER geometry so the hidden player body never occludes its own beam.
inline void ConsiderD3FpvShadowIgnoreLight(D3FpvShadowIgnoreCandidate &best,
                                           bool isCandidateForView,
                                           bool isSpotlight,
                                           float powerSum,
                                           uint64_t uniqueID)
{
    if (!isCandidateForView || uniqueID == 0ull || !std::isfinite(powerSum) || powerSum <= 0.0f)
    {
        return;
    }
    if (!best.valid ||
        (isSpotlight && !best.isSpotlight) ||
        (isSpotlight == best.isSpotlight && powerSum > best.powerSum))
    {
        best.valid = true;
        best.isSpotlight = isSpotlight;
        best.powerSum = powerSum;
        best.uniqueID = uniqueID;
    }
}

// Mirrors Doom 3 tr_light.cpp viewID filtering: suppress if suppressLightInViewID matches
// viewId (including viewId == 0 in third-person / cutscenes), or if allowLightInViewID is
// non-zero and does not match viewId. Required for FPV weapon lights (muzzleFlash, guiLight,
// nozzleGlow, d3xp weapon_light) in both base and d3xp.
inline bool ShouldUploadD3LightInView(int allowLightInViewID,
                                      int suppressLightInViewID,
                                      int viewId)
{
    if (suppressLightInViewID != 0 && suppressLightInViewID == viewId)
    {
        return false;
    }
    if (allowLightInViewID != 0 && allowLightInViewID != viewId)
    {
        return false;
    }
    return true;
}

// Transforms a local-space direction/offset by the rigid Doom 3 modelMatrix (idMat3 row basis).
inline void TransformD3LocalVector(const float modelMatrix[16], const float v[3], float out[3])
{
    out[0] = modelMatrix[0] * v[0] + modelMatrix[4] * v[1] + modelMatrix[8] * v[2];
    out[1] = modelMatrix[1] * v[0] + modelMatrix[5] * v[1] + modelMatrix[9] * v[2];
    out[2] = modelMatrix[2] * v[0] + modelMatrix[6] * v[1] + modelMatrix[10] * v[2];
}

// Computes world-space direction, half-angle inner/outer cone angles (radians), and reach
// (in Quake/game units) for a Doom 3 projected spotlight from local parms.{target,right,up,start,end}
// and modelMatrix (rotation + translation).
inline void ComputeD3ProjectedSpotParams(const float modelMatrix[16],
                                         const float target[3],
                                         const float right[3],
                                         const float up[3],
                                         const float start[3],
                                         const float end[3],
                                         float outDir[3],
                                         float &outInnerRad,
                                         float &outOuterRad,
                                         float &outReachUnits)
{
    float worldTarget[3]{};
    TransformD3LocalVector(modelMatrix, target, worldTarget);
    float worldRight[3]{};
    TransformD3LocalVector(modelMatrix, right, worldRight);
    float worldUp[3]{};
    TransformD3LocalVector(modelMatrix, up, worldUp);

    const auto length3 = [](const float v[3]) -> float {
        return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    };
    const float targetLen = length3(worldTarget);
    if (targetLen > 1e-6f && std::isfinite(targetLen))
    {
        const float inv = 1.0f / targetLen;
        outDir[0] = worldTarget[0] * inv;
        outDir[1] = worldTarget[1] * inv;
        outDir[2] = worldTarget[2] * inv;
    }
    else
    {
        outDir[0] = 1.0f;
        outDir[1] = 0.0f;
        outDir[2] = 0.0f;
    }

    const float rLen = length3(worldRight);
    const float uLen = length3(worldUp);
    const float coneExtent = std::max(rLen, uLen);
    outOuterRad = std::clamp(
        std::atan2(std::max(1.0f, coneExtent), std::max(1.0f, targetLen)), 0.08f, 1.45f);
    outInnerRad = outOuterRad * 0.65f;

    const float spanLocal[3] = {
        end[0] - start[0],
        end[1] - start[1],
        end[2] - start[2],
    };
    float worldSpan[3]{};
    TransformD3LocalVector(modelMatrix, spanLocal, worldSpan);
    const float spanLen = length3(worldSpan);
    const float effectiveSpan = (spanLen > 1.0f && std::isfinite(spanLen)) ? spanLen : targetLen;
    outReachUnits = std::max(64.0f, effectiveSpan);
}

// Returns the index of the last primary 3D view in a command list (or (size_t)-1 if none).
// Used to skip intermediate capture views (such as d3xp portalSky) so static/dynamic world,
// lights, DTAL, particles and physics upload exactly once per qrStartFrame.
inline size_t FindLastPrimary3DViewIndex(const std::vector<bool> &isPrimary3DView)
{
    size_t last = static_cast<size_t>(-1);
    for (size_t i = 0; i < isPrimary3DView.size(); ++i)
    {
        if (isPrimary3DView[i])
        {
            last = i;
        }
    }
    return last;
}

inline uint64_t ComputeD3DynamicSurfaceUid(uint32_t entityIndex, uint32_t surfaceIndex)
{
    return 0x4000000000000000ull |
           (static_cast<uint64_t>(entityIndex) << 20) |
           static_cast<uint64_t>(surfaceIndex & 0xFFFFFu);
}

inline uint64_t ComputeD3DynamicDtalUid(uint32_t entityIndex, uint32_t surfaceIndex)
{
    // 1024 DTAL polygon IDs per surface (supports qray_dtal_model_maxpolys up to 512 without
    // colliding into neighboring surfaces) and 2^20 entity slots.
    return 0x6000000000000000ull |
           (static_cast<uint64_t>(entityIndex & 0xFFFFFu) << 26) |
           (static_cast<uint64_t>(surfaceIndex & 0xFFFFu) << 10);
}

struct D3DynamicEmissionPolicyInput
{
    bool emitDynamicDtal = false;
    bool surfDtalEnabled = true;
    bool suppressColoredEmission = false;
    bool truelightEnabled = false;
    bool emissiveNeeEnabled = false;
    bool explicitDtal = false;
    bool hasUnauthoredAddOverlay = false;
    bool hasColorEmissive = false;
    bool hasAuthoredSelfEmission = false;
    bool isOverlayOnlyD3 = false;
};

// Mirrors EditorOverlayPipeline::ResolveEditorSurfaceEmissionUploadMode for live dynamic entities:
// Suppresses GEOM_INST_FLAG_EMISSION_RAY_ONLY on DTAL-lit surfaces, DTAL-disabled overrides, and
// un-authored Doom 3 multi-stage _add textures when truelight is active without emissive NEE,
// preventing un-importance-sampled GI/LightVolume/Specular firefly blotches.
inline bool ShouldSetD3DynamicEmissionRayOnly(const D3DynamicEmissionPolicyInput &in)
{
    if (in.emitDynamicDtal || !in.surfDtalEnabled || in.suppressColoredEmission || in.isOverlayOnlyD3)
    {
        return false;
    }
    if (in.truelightEnabled && !in.emissiveNeeEnabled && !in.explicitDtal)
    {
        if (in.hasUnauthoredAddOverlay && !in.hasColorEmissive)
        {
            return false;
        }
        if (!in.hasAuthoredSelfEmission)
        {
            return false;
        }
    }
    return true;
}

inline bool IsD3DynamicMaterialHiddenByEditor(bool enabled, uint32_t disabledStagesMask)
{
    return !enabled || (disabledStagesMask & 1u) != 0u;
}

struct D3DynamicSurfacePolicyInput
{
    bool isHelperNoDraw = false;
    bool isLightFixtureNoShadow = false;
    bool isOverlayOnly = false;
    bool isWater = false;
    bool isGlass = false;
    bool isMirror = false;
    bool isLitDiffuseCutoutDecal = false;
    bool isPerforated = false;
    bool hasActiveAlphaTestStage = false;
    bool isTranslucent = false;
    bool isFallbackTranslucentWater = false;
    bool isFallbackTranslucentGlass = false;
    bool hasAuthoredOverride = false;
    bool authoredEnabled = true;
    uint32_t authoredDisabledStagesMask = 0u;
    bool authoredGlass = false;
    bool authoredWater = false;
    bool authoredMirror = false;
    bool authoredWaterKeepOverlays = false;
    bool authoredUsesDtal = false;
};

struct D3DynamicSurfacePolicyResult
{
    QrGeometryPassThroughType passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    bool skipAsOverlay = false;
    bool hiddenByEditor = false;
    bool promotedOverlayToTraced = false;
};

inline D3DynamicSurfacePolicyResult EvaluateD3DynamicSurfacePolicy(
    const D3DynamicSurfacePolicyInput &in)
{
    D3DynamicSurfacePolicyResult out{};
    if (in.hasAuthoredOverride &&
        IsD3DynamicMaterialHiddenByEditor(in.authoredEnabled, in.authoredDisabledStagesMask))
    {
        out.skipAsOverlay = true;
        out.hiddenByEditor = true;
        return out;
    }
    if (in.isHelperNoDraw)
    {
        out.skipAsOverlay = true;
        return out;
    }

    const bool explicitGlass = in.hasAuthoredOverride && in.authoredGlass;
    const bool explicitWater = in.hasAuthoredOverride && !explicitGlass && in.authoredWater;
    const bool explicitMirror =
        in.hasAuthoredOverride && !explicitGlass && !explicitWater && in.authoredMirror;
    if (explicitGlass || explicitWater || explicitMirror)
    {
        out.passThrough = explicitGlass ? QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT
                          : explicitWater ? QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT
                                          : QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR;
        out.promotedOverlayToTraced =
            (in.isOverlayOnly || in.isTranslucent) &&
            !(explicitWater && in.authoredWaterKeepOverlays);
        return out;
    }

    if (in.isLightFixtureNoShadow && (in.isOverlayOnly || !in.authoredUsesDtal))
    {
        out.skipAsOverlay = true;
        return out;
    }
    if (in.isWater)
    {
        out.passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT;
        return out;
    }
    if (in.isGlass)
    {
        out.passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT;
        return out;
    }
    if (in.isMirror)
    {
        out.passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR;
        return out;
    }
    if (in.isLitDiffuseCutoutDecal)
    {
        out.passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED;
        return out;
    }
    if (in.isOverlayOnly)
    {
        out.skipAsOverlay = true;
        return out;
    }
    if (in.isPerforated)
    {
        out.passThrough = in.hasActiveAlphaTestStage
                              ? QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED
                              : QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
        return out;
    }
    if (in.isTranslucent)
    {
        if (in.isFallbackTranslucentWater)
        {
            out.passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT;
            return out;
        }
        if (in.isFallbackTranslucentGlass)
        {
            out.passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT;
            return out;
        }
        out.skipAsOverlay = true;
        return out;
    }
    return out;
}

inline float ComputeD3ModelMatrixDet(const float modelMatrix[16])
{
    if (!modelMatrix)
    {
        return 0.0f;
    }
    // Doom 3 modelMatrix is OpenGL column-major (col0=[0..2], col1=[4..6], col2=[8..10], col3=[12..14]).
    return modelMatrix[0] * (modelMatrix[5] * modelMatrix[10] - modelMatrix[6] * modelMatrix[9]) -
           modelMatrix[4] * (modelMatrix[1] * modelMatrix[10] - modelMatrix[2] * modelMatrix[9]) +
           modelMatrix[8] * (modelMatrix[1] * modelMatrix[6] - modelMatrix[2] * modelMatrix[5]);
}

inline QrTransform BuildD3InstancedTransformMeters(const float modelMatrix[16],
                                                   float unitsPerMeter)
{
    QrTransform t{};
    if (!modelMatrix || !(unitsPerMeter > 0.0f))
    {
        t.matrix[0][0] = 1.0f;
        t.matrix[1][1] = 1.0f;
        t.matrix[2][2] = 1.0f;
        return t;
    }
    const float invScale = 1.0f / unitsPerMeter;
    for (int row = 0; row < 3; ++row)
    {
        for (int col = 0; col < 3; ++col)
        {
            t.matrix[row][col] = modelMatrix[col * 4 + row];
        }
        t.matrix[row][3] = modelMatrix[12 + row] * invScale;
    }
    return t;
}

inline void TransformD3Point(const float modelMatrix[16], const float localPt[3],
                             float outWorldPt[3])
{
    if (!modelMatrix || !localPt || !outWorldPt)
    {
        return;
    }
    outWorldPt[0] = modelMatrix[0] * localPt[0] + modelMatrix[4] * localPt[1] +
                    modelMatrix[8] * localPt[2] + modelMatrix[12];
    outWorldPt[1] = modelMatrix[1] * localPt[0] + modelMatrix[5] * localPt[1] +
                    modelMatrix[9] * localPt[2] + modelMatrix[13];
    outWorldPt[2] = modelMatrix[2] * localPt[0] + modelMatrix[6] * localPt[1] +
                    modelMatrix[10] * localPt[2] + modelMatrix[14];
}

inline void TransformD3DirectionNormalized(const float modelMatrix[16], const float localDir[3],
                                           float outWorldDir[3])
{
    if (!modelMatrix || !localDir || !outWorldDir)
    {
        return;
    }
    outWorldDir[0] =
        modelMatrix[0] * localDir[0] + modelMatrix[4] * localDir[1] + modelMatrix[8] * localDir[2];
    outWorldDir[1] =
        modelMatrix[1] * localDir[0] + modelMatrix[5] * localDir[1] + modelMatrix[9] * localDir[2];
    outWorldDir[2] = modelMatrix[2] * localDir[0] + modelMatrix[6] * localDir[1] +
                     modelMatrix[10] * localDir[2];
    d3dyn::Normalize3(outWorldDir);
}

inline bool IsD3RigidInstancingEligible(bool isStaticModel, bool hasCallback, bool hasDeform,
                                        bool sameGeoAsModel, float det,
                                        QrGeometryPassThroughType passThrough, uint32_t uploadFlags)
{
    return isStaticModel && !hasCallback && !hasDeform && sameGeoAsModel && det > 1e-6f &&
           (uploadFlags & QR_GEOMETRY_UPLOAD_TEXCOORD_TRANSFORM_BIT) == 0u &&
           passThrough != QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT &&
           passThrough != QR_GEOMETRY_PASS_THROUGH_TYPE_ACID_REFLECT_REFRACT;
}

inline constexpr uint32_t kD3MinInstancedBlasTriangles = 1u;

// Gates SDK resident BLAS + TLAS instancing for eligible rigid static surfaces.
inline bool ShouldUseD3SdkInstancedBlas(uint32_t triangleCount, bool sdkInstancingEligible)
{
    return sdkInstancingEligible && triangleCount >= kD3MinInstancedBlasTriangles;
}

inline bool IsD3SdkInstancedOpaquePassThrough(QrGeometryPassThroughType passThrough)
{
    switch (passThrough)
    {
    case QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE:
    case QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_ONLY_REFLECT:
    case QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR:
    case QR_GEOMETRY_PASS_THROUGH_TYPE_PORTAL:
        return true;
    default:
        return false;
    }
}

namespace d3dyn
{

inline uint64_t HashMixBytesFnv1a(uint64_t h, const void *data, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i)
    {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ull;
    }
    return h;
}

inline uint64_t HashMixPos3Fnv1a(uint64_t h, const float *pos)
{
    static constexpr float kZero[3] = { 0.0f, 0.0f, 0.0f };
    return HashMixBytesFnv1a(h, pos ? pos : kZero, sizeof(kZero));
}

} // namespace d3dyn

inline uint64_t ComputeD3RigidMeshFingerprint(size_t numVerts, size_t numIndexes,
                                             const void *vertsPtr, const void *indexesPtr,
                                             const float *firstPos, const float *midPos,
                                             const float *lastPos)
{
    uint64_t h = 14695981039346656037ull;
    h = d3dyn::HashMixBytesFnv1a(h, &numVerts, sizeof(numVerts));
    h = d3dyn::HashMixBytesFnv1a(h, &numIndexes, sizeof(numIndexes));
    const uintptr_t vAddr = reinterpret_cast<uintptr_t>(vertsPtr);
    const uintptr_t iAddr = reinterpret_cast<uintptr_t>(indexesPtr);
    h = d3dyn::HashMixBytesFnv1a(h, &vAddr, sizeof(vAddr));
    h = d3dyn::HashMixBytesFnv1a(h, &iAddr, sizeof(iAddr));
    h = d3dyn::HashMixPos3Fnv1a(h, firstPos);
    h = d3dyn::HashMixPos3Fnv1a(h, midPos);
    h = d3dyn::HashMixPos3Fnv1a(h, lastPos);
    return (h == 0ull) ? 1ull : h;
}

struct D3ActiveSpectrumLight
{
    int spectrum = 0;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float axis[3][3] = {
        { 1.0f, 0.0f, 0.0f },
        { 0.0f, 1.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f },
    };
    float radius[3] = { 300.0f, 300.0f, 300.0f };
    float boundsMin[3] = { 0.0f, 0.0f, 0.0f };
    float boundsMax[3] = { 0.0f, 0.0f, 0.0f };
    float color[3] = { 1.0f, 1.0f, 1.0f };
};

inline bool D3BoundsOverlap(const float aMin[3], const float aMax[3],
                            const float bMin[3], const float bMax[3])
{
    return aMin[0] <= bMax[0] && aMax[0] >= bMin[0] &&
           aMin[1] <= bMax[1] && aMax[1] >= bMin[1] &&
           aMin[2] <= bMax[2] && aMax[2] >= bMin[2];
}

inline void EvaluateD3SpectrumLightAtPoint(const D3ActiveSpectrumLight &light,
                                           const float worldPos[3],
                                           float outRgb[3])
{
    const float dx = worldPos[0] - light.origin[0];
    const float dy = worldPos[1] - light.origin[1];
    const float dz = worldPos[2] - light.origin[2];

    const float lx = dx * light.axis[0][0] + dy * light.axis[0][1] + dz * light.axis[0][2];
    const float ly = dx * light.axis[1][0] + dy * light.axis[1][1] + dz * light.axis[1][2];
    const float lz = dx * light.axis[2][0] + dy * light.axis[2][1] + dz * light.axis[2][2];

    const float rx = std::max(16.0f, std::fabs(light.radius[0]));
    const float ry = std::max(16.0f, std::fabs(light.radius[1]));
    const float rz = std::max(16.0f, std::fabs(light.radius[2]));

    const float nx = lx / rx;
    const float ny = ly / ry;
    const float nz = lz / rz;
    const float r2 = nx * nx + ny * ny + nz * nz;
    if (!std::isfinite(r2) || r2 >= 1.0f)
    {
        return;
    }
    const float falloff = 1.0f - std::sqrt(r2);
    const float atten = falloff * falloff;
    outRgb[0] += light.color[0] * atten;
    outRgb[1] += light.color[1] * atten;
    outRgb[2] += light.color[2] * atten;
}

struct D3EyeballOutVert
{
    float xyz[3] = { 0.0f, 0.0f, 0.0f };
    float normal[3] = { 0.0f, 0.0f, 1.0f };
    float st[2] = { 0.5f, 0.5f };
};

namespace d3dyn
{

struct EyeballIsland
{
    std::array<size_t, 20u> tris{};
    size_t numTris = 0u;
    float bmin[3] = { 1e30f, 1e30f, 1e30f };
    float bmax[3] = { -1e30f, -1e30f, -1e30f };
    float mid[3] = { 0.0f, 0.0f, 0.0f };
};

inline float Dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline bool TryNormalizeExact3(float v[3])
{
    const float lenSq = Dot3(v, v);
    if (!std::isfinite(lenSq) || lenSq <= 1e-12f)
    {
        return false;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
    return true;
}

template <typename VertT>
inline void ExpandIslandBounds(const VertT &v, EyeballIsland &island)
{
    for (int a = 0; a < 3; ++a)
    {
        const float c = v.xyz[a];
        island.bmin[a] = std::min(island.bmin[a], c);
        island.bmax[a] = std::max(island.bmax[a], c);
    }
}

template <typename VertT, typename IndexT>
inline bool BuildEyeballIsland(const VertT *srcVerts, size_t nVerts, const IndexT *srcIndices,
                               size_t numTris, size_t seedTri, std::array<bool, 120u> &triUsed,
                               EyeballIsland &island)
{
    std::array<size_t, 120u> queue{};
    size_t qHead = 0u;
    size_t qTail = 0u;
    triUsed[seedTri] = true;
    queue[qTail++] = seedTri;

    while (qHead < qTail)
    {
        const size_t t = queue[qHead++];
        if (island.numTris >= island.tris.size())
        {
            return false;
        }
        island.tris[island.numTris++] = t;

        const IndexT ia = srcIndices[t * 3u + 0u];
        const IndexT ib = srcIndices[t * 3u + 1u];
        const IndexT ic = srcIndices[t * 3u + 2u];
        if (ia < 0 || ib < 0 || ic < 0 ||
            static_cast<size_t>(ia) >= nVerts || static_cast<size_t>(ib) >= nVerts ||
            static_cast<size_t>(ic) >= nVerts)
        {
            return false;
        }
        ExpandIslandBounds(srcVerts[ia], island);
        ExpandIslandBounds(srcVerts[ib], island);
        ExpandIslandBounds(srcVerts[ic], island);

        for (size_t nt = 0u; nt < numTris; ++nt)
        {
            if (triUsed[nt])
            {
                continue;
            }
            const IndexT na = srcIndices[nt * 3u + 0u];
            const IndexT nb = srcIndices[nt * 3u + 1u];
            const IndexT nc = srcIndices[nt * 3u + 2u];
            if (na == ia || nb == ia || nc == ia ||
                na == ib || nb == ib || nc == ib ||
                na == ic || nb == ic || nc == ic)
            {
                triUsed[nt] = true;
                queue[qTail++] = nt;
            }
        }
    }

    for (int a = 0; a < 3; ++a)
    {
        island.mid[a] = 0.5f * (island.bmin[a] + island.bmax[a]);
    }
    return island.numTris > 0u;
}

} // namespace d3dyn

// Replicates Doom 3 R_EyeballDeform (dropping origin/focus guide triangles and projecting planar
// iris/pupil UVs) into compact local-space vertices + raw Doom 3 CW triangle indices.
template <typename VertT, typename IndexT>
inline bool BuildD3EyeballDeformGeometry(const VertT *srcVerts, size_t nVerts,
                                         const IndexT *srcIndices, size_t nIndices,
                                         std::vector<D3EyeballOutVert> &outVerts,
                                         std::vector<uint32_t> &outRawIndices)
{
    outVerts.clear();
    outRawIndices.clear();
    if (!srcVerts || !srcIndices || nVerts == 0u || nIndices < 3u)
    {
        return false;
    }

    const size_t numTris = nIndices / 3u;
    constexpr size_t kMaxEyeballTris = 20u;
    constexpr size_t kMaxEyeballIslands = 6u;
    if (numTris == 0u || numTris > kMaxEyeballTris * kMaxEyeballIslands)
    {
        return false;
    }

    std::array<d3dyn::EyeballIsland, kMaxEyeballIslands> islands{};
    std::array<bool, kMaxEyeballTris * kMaxEyeballIslands> triUsed{};
    size_t numIslands = 0u;

    for (size_t seed = 0u; seed < numTris; ++seed)
    {
        if (triUsed[seed])
        {
            continue;
        }
        if (numIslands >= kMaxEyeballIslands ||
            !d3dyn::BuildEyeballIsland(srcVerts, nVerts, srcIndices, numTris, seed, triUsed,
                                       islands[numIslands]))
        {
            return false;
        }
        ++numIslands;
    }

    if (numIslands != 3u)
    {
        return false;
    }

    std::vector<uint32_t> remap(nVerts, std::numeric_limits<uint32_t>::max());
    for (size_t i = 0u; i < numIslands; ++i)
    {
        const d3dyn::EyeballIsland &island = islands[i];
        if (island.numTris == 1u)
        {
            continue;
        }

        std::array<size_t, 3u> order = { 0u, 1u, 2u };
        std::array<float, 3u> distSq{};
        for (size_t j = 0u; j < 3u; ++j)
        {
            const float dx = islands[j].mid[0] - island.mid[0];
            const float dy = islands[j].mid[1] - island.mid[1];
            const float dz = islands[j].mid[2] - island.mid[2];
            distSq[j] = dx * dx + dy * dy + dz * dz;
        }
        std::sort(order.begin(), order.end(),
                  [&](size_t a, size_t b) { return distSq[a] < distSq[b]; });

        const d3dyn::EyeballIsland &originIsland = islands[order[1]];
        const d3dyn::EyeballIsland &focusIsland = islands[order[2]];
        if (originIsland.numTris < 1u)
        {
            return false;
        }

        float dir[3] = {
            focusIsland.mid[0] - originIsland.mid[0],
            focusIsland.mid[1] - originIsland.mid[1],
            focusIsland.mid[2] - originIsland.mid[2],
        };
        if (!d3dyn::TryNormalizeExact3(dir))
        {
            return false;
        }

        const size_t originTriBase = originIsland.tris[0] * 3u;
        const IndexT oi0 = srcIndices[originTriBase + 0u];
        const IndexT oi1 = srcIndices[originTriBase + 1u];
        const IndexT oi2 = srcIndices[originTriBase + 2u];
        float v1[3] = {
            srcVerts[oi1].xyz[0] - srcVerts[oi0].xyz[0],
            srcVerts[oi1].xyz[1] - srcVerts[oi0].xyz[1],
            srcVerts[oi1].xyz[2] - srcVerts[oi0].xyz[2],
        };
        float v2[3] = {
            srcVerts[oi2].xyz[0] - srcVerts[oi0].xyz[0],
            srcVerts[oi2].xyz[1] - srcVerts[oi0].xyz[1],
            srcVerts[oi2].xyz[2] - srcVerts[oi0].xyz[2],
        };
        if (!d3dyn::TryNormalizeExact3(v1) || !d3dyn::TryNormalizeExact3(v2))
        {
            return false;
        }

        float texVec0[3]{};
        d3dyn::Cross3(v1, v2, texVec0);
        float texVec1[3]{};
        d3dyn::Cross3(texVec0, dir, texVec1);
        const float d0 = d3dyn::Dot3(texVec0, dir);
        const float d1 = d3dyn::Dot3(texVec1, dir);
        for (int a = 0; a < 3; ++a)
        {
            texVec0[a] -= dir[a] * d0;
            texVec1[a] -= dir[a] * d1;
        }
        if (!d3dyn::TryNormalizeExact3(texVec0) || !d3dyn::TryNormalizeExact3(texVec1))
        {
            return false;
        }

        for (size_t j = 0u; j < island.numTris; ++j)
        {
            const size_t triBase = island.tris[j] * 3u;
            for (size_t k = 0u; k < 3u; ++k)
            {
                const size_t rawIdx = static_cast<size_t>(srcIndices[triBase + k]);
                if (remap[rawIdx] == std::numeric_limits<uint32_t>::max())
                {
                    D3EyeballOutVert outV{};
                    for (int a = 0; a < 3; ++a)
                    {
                        outV.xyz[a] = srcVerts[rawIdx].xyz[a];
                        outV.normal[a] = srcVerts[rawIdx].normal[a];
                    }
                    const float local[3] = {
                        outV.xyz[0] - originIsland.mid[0],
                        outV.xyz[1] - originIsland.mid[1],
                        outV.xyz[2] - originIsland.mid[2],
                    };
                    outV.st[0] = 0.5f + d3dyn::Dot3(local, texVec0);
                    outV.st[1] = 0.5f + d3dyn::Dot3(local, texVec1);
                    remap[rawIdx] = static_cast<uint32_t>(outVerts.size());
                    outVerts.push_back(outV);
                }
                outRawIndices.push_back(remap[rawIdx]);
            }
        }
    }

    return !outVerts.empty() && outRawIndices.size() >= 3u;
}

// Converts Doom 3 `blend filter` eye textures (white background + colored iris + black pupil)
// into alpha-tested RGBA8 + glossy corneal RME masks for ray-traced rendering.
inline void BuildD3EyeballCutoutRgba(const uint8_t *srcRgba, size_t pixelCount,
                                     std::vector<uint8_t> &outRgba,
                                     std::vector<uint8_t> &outRme)
{
    outRgba.clear();
    outRme.clear();
    if (!srcRgba || pixelCount == 0u)
    {
        return;
    }

    outRgba.resize(pixelCount * 4u);
    outRme.resize(pixelCount * 4u);
    for (size_t i = 0u; i < pixelCount; ++i)
    {
        const uint8_t r = srcRgba[i * 4u + 0u];
        const uint8_t g = srcRgba[i * 4u + 1u];
        const uint8_t b = srcRgba[i * 4u + 2u];
        const uint8_t minCh = std::min(r, std::min(g, b));
        const uint32_t darkness = 255u - static_cast<uint32_t>(minCh);
        uint8_t alpha = 0u;
        if (darkness >= 48u)
        {
            alpha = 255u;
        }
        else if (darkness > 16u)
        {
            alpha = static_cast<uint8_t>(((darkness - 16u) * 255u) / 32u);
        }

        outRgba[i * 4u + 0u] = r;
        outRgba[i * 4u + 1u] = g;
        outRgba[i * 4u + 2u] = b;
        outRgba[i * 4u + 3u] = alpha;

        // Wet glossy cornea surface with zero emission
        outRme[i * 4u + 0u] = 20u;
        outRme[i * 4u + 1u] = 0u;
        outRme[i * 4u + 2u] = 0u;
        outRme[i * 4u + 3u] = 0u;
    }
}

/// Persistent single-slot background worker used to overlap swapchain acquire with CPU scene prep.
class D3SingleSlotWorker
{
public:
    D3SingleSlotWorker() = default;
    ~D3SingleSlotWorker() { Stop(); }

    D3SingleSlotWorker(const D3SingleSlotWorker &) = delete;
    D3SingleSlotWorker &operator=(const D3SingleSlotWorker &) = delete;
    D3SingleSlotWorker(D3SingleSlotWorker &&) = delete;
    D3SingleSlotWorker &operator=(D3SingleSlotWorker &&) = delete;

    void Start()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_)
        {
            return;
        }
        stopRequested_ = false;
        hasPending_ = false;
        busy_ = false;
        pendingTask_ = nullptr;
        running_ = true;
        thread_ = std::thread([this]() { WorkerLoop(); });
    }

    void Dispatch(std::function<void()> task)
    {
        if (!task)
        {
            return;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (!running_)
        {
            lock.unlock();
            RunTaskSafely(task);
            return;
        }
        idleCv_.wait(lock, [this]() { return (!hasPending_ && !busy_) || !running_; });
        if (!running_ || stopRequested_)
        {
            lock.unlock();
            RunTaskSafely(task);
            return;
        }
        pendingTask_ = std::move(task);
        hasPending_ = true;
        busy_ = true;
        lock.unlock();
        workCv_.notify_one();
    }

    void WaitIdle()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        idleCv_.wait(lock, [this]() { return !hasPending_ && !busy_; });
    }

    void Stop()
    {
        WaitIdle();
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_)
            {
                return;
            }
            stopRequested_ = true;
            toJoin = std::move(thread_);
        }
        workCv_.notify_all();
        if (toJoin.joinable())
        {
            toJoin.join();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            running_ = false;
            stopRequested_ = false;
            pendingTask_ = nullptr;
            hasPending_ = false;
            busy_ = false;
        }
        idleCv_.notify_all();
    }

    bool IsRunning() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_;
    }

private:
    static void RunTaskSafely(const std::function<void()> &task) noexcept
    {
        try
        {
            if (task)
            {
                task();
            }
        }
        catch (...)
        {
        }
    }

    void WorkerLoop()
    {
        for (;;)
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                workCv_.wait(lock, [this]() { return stopRequested_ || hasPending_; });
                if (!hasPending_ && stopRequested_)
                {
                    break;
                }
                task = std::move(pendingTask_);
                pendingTask_ = nullptr;
                hasPending_ = false;
            }
            RunTaskSafely(task);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                busy_ = false;
            }
            idleCv_.notify_all();
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable workCv_;
    std::condition_variable idleCv_;
    std::thread thread_;
    std::function<void()> pendingTask_;
    bool running_ = false;
    bool stopRequested_ = false;
    bool hasPending_ = false;
    bool busy_ = false;
};
