#ifndef __QRAY_DECALS_H__
#define __QRAY_DECALS_H__

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

struct viewDef_s;
struct drawSurf_s;
struct decalProjectionInfo_s;
class idRenderEntityLocal;
class idPlane;
class idMaterial;
class idCVar;
typedef struct QrInstance_T *QrInstance;

extern idCVar r_qrayPbrDecals;

// Up to this many active decals are kept in the CPU ring buffer; each frame all
// live decals are re-uploaded to qrUploadDecal in world meters.
constexpr uint32_t QRAY_DECALS_MAX_ACTIVE = 256u;

// Emissive heat (molten/scorched core) decay window in milliseconds.
constexpr float QRAY_DECAL_HEAT_DECAY_DEFAULT_MS = 4000.0f;
constexpr float QRAY_DECAL_HEAT_DECAY_BULLET_MS = 1800.0f;
constexpr float QRAY_DECAL_HEAT_DECAY_PLASMA_MS = 5000.0f;

// ---------------------------------------------------------------------------
// Pure, engine-free helpers (shared with D3ParityTests.cpp).
// ---------------------------------------------------------------------------

inline bool QrayDecal_AsciiContainsInsensitive(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0])
    {
        return false;
    }
    const size_t needleLen = std::strlen(needle);
    for (const char *p = haystack; *p; ++p)
    {
        size_t i = 0;
        for (; i < needleLen; ++i)
        {
            const unsigned char a = static_cast<unsigned char>(p[i]);
            if (a == 0)
            {
                break;
            }
            const unsigned char b = static_cast<unsigned char>(needle[i]);
            if (std::tolower(a) != std::tolower(b))
            {
                break;
            }
        }
        if (i == needleLen)
        {
            return true;
        }
    }
    return false;
}

// Linear fade curve: full opacity during stayTime, then 1 -> 0 over fadeTime.
// stayTime == 0 && fadeTime == 0 means persistent (e.g. model overlays).
inline float QrayDecal_Clamp(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float QrayDecal_ComputeOpacity(int ageMs, int stayTimeMs, int fadeTimeMs)
{
    if (ageMs <= 0)
    {
        return 1.0f;
    }
    const int stay = std::max(0, stayTimeMs);
    const int fade = std::max(0, fadeTimeMs);
    if (stay == 0 && fade == 0)
    {
        return 1.0f;
    }
    if (ageMs <= stay)
    {
        return 1.0f;
    }
    if (fade == 0)
    {
        return 0.0f;
    }
    const float t = static_cast<float>(ageMs - stay) / static_cast<float>(fade);
    return QrayDecal_Clamp(1.0f - t, 0.0f, 1.0f);
}

// True once a finite-lifetime decal has fully faded and should be removed.
inline bool QrayDecal_IsExpired(int ageMs, int stayTimeMs, int fadeTimeMs)
{
    const int stay = std::max(0, stayTimeMs);
    const int fade = std::max(0, fadeTimeMs);
    if (stay == 0 && fade == 0)
    {
        return false;
    }
    return ageMs >= (stay + fade);
}

// Linear emissive heat decay from initialHeat [0..1] to 0 over decayMs.
inline float QrayDecal_ComputeEmissiveHeat(int ageMs, float initialHeat, float decayMs)
{
    if (initialHeat <= 0.0f || decayMs <= 0.0f)
    {
        return 0.0f;
    }
    const float age = static_cast<float>(std::max(0, ageMs));
    const float t = QrayDecal_Clamp(age / decayMs, 0.0f, 1.0f);
    return QrayDecal_Clamp(initialHeat * (1.0f - t), 0.0f, 1.0f);
}

// Hot/scorched decal materials start with an incandescent core.
inline float QrayDecal_InitialHeatForMaterialName(const char *materialName)
{
    if (!materialName)
    {
        return 0.0f;
    }
    if (QrayDecal_AsciiContainsInsensitive(materialName, "scorch") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "burn") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "plasma") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "bullet") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "hot") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "ember") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "molten") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "laser"))
    {
        return 1.0f;
    }
    return 0.0f;
}

inline float QrayDecal_HeatDecayForMaterialName(const char *materialName)
{
    if (!materialName)
    {
        return 0.0f;
    }
    if (QrayDecal_AsciiContainsInsensitive(materialName, "plasma") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "laser"))
    {
        return QRAY_DECAL_HEAT_DECAY_PLASMA_MS;
    }
    if (QrayDecal_AsciiContainsInsensitive(materialName, "bullet"))
    {
        return QRAY_DECAL_HEAT_DECAY_BULLET_MS;
    }
    if (QrayDecal_AsciiContainsInsensitive(materialName, "scorch") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "burn") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "hot") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "ember") ||
        QrayDecal_AsciiContainsInsensitive(materialName, "molten"))
    {
        return QRAY_DECAL_HEAT_DECAY_DEFAULT_MS;
    }
    return 0.0f;
}

enum QrayDecalRasterBlendClass
{
    QRAY_DECAL_BLEND_ALPHA = 0,
    QRAY_DECAL_BLEND_DARKEN_SRC_COLOR = 1, // GL_ZERO / GL_ONE_MINUS_SRC_COLOR
    QRAY_DECAL_BLEND_MULTIPLY = 2,         // GL_DST_COLOR / GL_ZERO
    QRAY_DECAL_BLEND_DARKEN_SRC_ALPHA = 3, // GL_ZERO / GL_ONE_MINUS_SRC_ALPHA
    QRAY_DECAL_BLEND_ADDITIVE = 4,         // GL_ONE / GL_ONE or SRC_ALPHA / ONE
};

// Converts decal RGBA8 into straight-alpha form suitable for the G-buffer PBR decal shader
// (which composites outAlbedo = lerp(surface, decal.rgb, decal.a)).
inline void QrayDecal_ConvertRgbaToStraightAlpha(uint8_t *rgba, size_t pixelCount, int blendClass,
                                                 bool hasTransparentAlpha)
{
    if (!rgba || pixelCount == 0u)
    {
        return;
    }
    for (size_t i = 0; i < pixelCount; ++i)
    {
        uint8_t *px = rgba + i * 4u;
        const uint8_t lum = std::max(px[0], std::max(px[1], px[2]));
        const uint8_t srcAlpha = px[3];
        switch (blendClass)
        {
        case QRAY_DECAL_BLEND_DARKEN_SRC_COLOR:
            px[0] = px[1] = px[2] = 0u;
            px[3] = lum;
            break;
        case QRAY_DECAL_BLEND_MULTIPLY:
            px[0] = px[1] = px[2] = 0u;
            px[3] = static_cast<uint8_t>(255u - lum);
            break;
        case QRAY_DECAL_BLEND_DARKEN_SRC_ALPHA:
            px[0] = px[1] = px[2] = 0u;
            px[3] = hasTransparentAlpha ? srcAlpha : lum;
            break;
        case QRAY_DECAL_BLEND_ADDITIVE:
            px[0] = px[1] = px[2] = 0u;
            px[3] = hasTransparentAlpha ? static_cast<uint8_t>((static_cast<unsigned>(srcAlpha) * lum) / 255u)
                                        : lum;
            break;
        case QRAY_DECAL_BLEND_ALPHA:
        default:
            if (!hasTransparentAlpha)
            {
                px[3] = lum;
            }
            break;
        }
    }
}

// Builds a row-major 3x4 affine transform (same layout as QrTransform::matrix) that maps
// the unit decal box [-0.5, 0.5]^3 into the space of the supplied planes.
//   planeU / planeV: s = n.x*p.x + n.y*p.y + n.z*p.z + d in [0, 1] (texture coordinates).
//   endPlaneA / endPlaneB: the two parallel end-cap planes (n*p + d = 0) bounding projection depth.
// Units of the result match the planes (meters for world-space planes, entity-local units for
// entity-local planes). padding expands depth along the cap normal on both sides.
inline bool QrayDecal_BuildBoxTransformFromPlanes(const float planeU[4], const float planeV[4],
                                                  const float endPlaneA[4], const float endPlaneB[4],
                                                  float padding, float outRowMajor3x4[12])
{
    if (!planeU || !planeV || !endPlaneA || !endPlaneB || !outRowMajor3x4)
    {
        return false;
    }
    const float uLenSq = planeU[0] * planeU[0] + planeU[1] * planeU[1] + planeU[2] * planeU[2];
    const float vLenSq = planeV[0] * planeV[0] + planeV[1] * planeV[1] + planeV[2] * planeV[2];
    if (!(uLenSq > 1e-12f) || !(vLenSq > 1e-12f))
    {
        return false;
    }

    float col0[3] = { planeU[0] / uLenSq, planeU[1] / uLenSq, planeU[2] / uLenSq };
    float col1[3] = { planeV[0] / vLenSq, planeV[1] / vLenSq, planeV[2] / vLenSq };

    const float aLenSq = endPlaneA[0] * endPlaneA[0] + endPlaneA[1] * endPlaneA[1] +
                         endPlaneA[2] * endPlaneA[2];
    if (!(aLenSq > 1e-12f))
    {
        return false;
    }
    const float aLen = std::sqrt(aLenSq);
    float axisZ[3] = { endPlaneA[0] / aLen, endPlaneA[1] / aLen, endPlaneA[2] / aLen };
    const float dA = endPlaneA[3] / aLen;
    const float posA = -dA; // plane A is perpendicular to axisZ by construction.

    float posB = posA;
    const float bLenSq = endPlaneB[0] * endPlaneB[0] + endPlaneB[1] * endPlaneB[1] +
                         endPlaneB[2] * endPlaneB[2];
    if (bLenSq > 1e-12f)
    {
        const float bLen = std::sqrt(bLenSq);
        const float bDot = (endPlaneB[0] * axisZ[0] + endPlaneB[1] * axisZ[1] +
                            endPlaneB[2] * axisZ[2]) / bLen;
        if (std::fabs(bDot) > 1e-6f)
        {
            posB = -(endPlaneB[3] / bLen) / bDot;
        }
    }

    const float depth = std::fabs(posB - posA);
    const float pad = std::max(0.0f, padding);
    const float boxDepth = std::max(depth + 2.0f * pad, 1e-3f);
    const float midPos = 0.5f * (posA + posB);

    float center[3] = { axisZ[0] * midPos, axisZ[1] * midPos, axisZ[2] * midPos };
    const float sBase = planeU[0] * center[0] + planeU[1] * center[1] + planeU[2] * center[2] + planeU[3];
    const float tBase = planeV[0] * center[0] + planeV[1] * center[1] + planeV[2] * center[2] + planeV[3];
    const float aU = 0.5f - sBase;
    const float aV = 0.5f - tBase;
    center[0] += aU * col0[0] + aV * col1[0];
    center[1] += aU * col0[1] + aV * col1[1];
    center[2] += aU * col0[2] + aV * col1[2];

    const float col2[3] = { axisZ[0] * boxDepth, axisZ[1] * boxDepth, axisZ[2] * boxDepth };
    for (int r = 0; r < 3; ++r)
    {
        outRowMajor3x4[r * 4 + 0] = col0[r];
        outRowMajor3x4[r * 4 + 1] = col1[r];
        outRowMajor3x4[r * 4 + 2] = col2[r];
        outRowMajor3x4[r * 4 + 3] = center[r];
    }
    return true;
}

// Builds a row-major 3x4 box->space transform for model overlays (s/t planes in local space
// plus a slab centered at slabCenterAlongNormal with thickness slabDepth along n0 x n1).
inline bool QrayDecal_BuildSlabBoxTransformFromPlanes(const float planeU[4], const float planeV[4],
                                                      float slabCenterAlongNormal, float slabDepth,
                                                      float outRowMajor3x4[12])
{
    if (!planeU || !planeV || !outRowMajor3x4)
    {
        return false;
    }
    const float uLenSq = planeU[0] * planeU[0] + planeU[1] * planeU[1] + planeU[2] * planeU[2];
    const float vLenSq = planeV[0] * planeV[0] + planeV[1] * planeV[1] + planeV[2] * planeV[2];
    if (!(uLenSq > 1e-12f) || !(vLenSq > 1e-12f))
    {
        return false;
    }
    const float uLen = std::sqrt(uLenSq);
    const float vLen = std::sqrt(vLenSq);
    const float un[3] = { planeU[0] / uLen, planeU[1] / uLen, planeU[2] / uLen };
    const float vn[3] = { planeV[0] / vLen, planeV[1] / vLen, planeV[2] / vLen };
    float axisZ[3] = {
        un[1] * vn[2] - un[2] * vn[1],
        un[2] * vn[0] - un[0] * vn[2],
        un[0] * vn[1] - un[1] * vn[0],
    };
    const float zLenSq = axisZ[0] * axisZ[0] + axisZ[1] * axisZ[1] + axisZ[2] * axisZ[2];
    if (zLenSq > 1e-12f)
    {
        const float invZ = 1.0f / std::sqrt(zLenSq);
        axisZ[0] *= invZ;
        axisZ[1] *= invZ;
        axisZ[2] *= invZ;
    }
    else
    {
        axisZ[0] = 0.0f;
        axisZ[1] = 0.0f;
        axisZ[2] = 1.0f;
    }

    const float col0[3] = { planeU[0] / uLenSq, planeU[1] / uLenSq, planeU[2] / uLenSq };
    const float col1[3] = { planeV[0] / vLenSq, planeV[1] / vLenSq, planeV[2] / vLenSq };
    const float aU = 0.5f - planeU[3];
    const float aV = 0.5f - planeV[3];
    float center[3] = {
        aU * col0[0] + aV * col1[0] + axisZ[0] * slabCenterAlongNormal,
        aU * col0[1] + aV * col1[1] + axisZ[1] * slabCenterAlongNormal,
        aU * col0[2] + aV * col1[2] + axisZ[2] * slabCenterAlongNormal,
    };
    const float depth = std::max(slabDepth, 1e-3f);
    const float col2[3] = { axisZ[0] * depth, axisZ[1] * depth, axisZ[2] * depth };
    for (int r = 0; r < 3; ++r)
    {
        outRowMajor3x4[r * 4 + 0] = col0[r];
        outRowMajor3x4[r * 4 + 1] = col1[r];
        outRowMajor3x4[r * 4 + 2] = col2[r];
        outRowMajor3x4[r * 4 + 3] = center[r];
    }
    return true;
}

// Composes a box->entity-local row-major 3x4 transform with a Doom 3 column-major entity model
// matrix and converts the final world transform to meters (QrTransform layout).
inline void QrayDecal_ComposeEntityTransform(const float boxLocalRowMajor3x4[12],
                                             const float entityModelMatrixColMajor16[16],
                                             float invUnitsPerMeter, float outRowMajor3x4[12])
{
    if (!boxLocalRowMajor3x4 || !entityModelMatrixColMajor16 || !outRowMajor3x4)
    {
        return;
    }
    float tmp[12];
    for (int r = 0; r < 3; ++r)
    {
        for (int k = 0; k < 4; ++k)
        {
            float sum = 0.0f;
            for (int c = 0; c < 3; ++c)
            {
                sum += entityModelMatrixColMajor16[c * 4 + r] * boxLocalRowMajor3x4[c * 4 + k];
            }
            if (k == 3)
            {
                sum += entityModelMatrixColMajor16[12 + r];
            }
            tmp[r * 4 + k] = sum * invUnitsPerMeter;
        }
    }
    for (int i = 0; i < 12; ++i)
    {
        outRowMajor3x4[i] = tmp[i];
    }
}

inline void QrayDecal_ScaleToMeters(const float boxRowMajor3x4[12], float invUnitsPerMeter,
                                    float outRowMajor3x4[12])
{
    if (!boxRowMajor3x4 || !outRowMajor3x4)
    {
        return;
    }
    for (int i = 0; i < 12; ++i)
    {
        outRowMajor3x4[i] = boxRowMajor3x4[i] * invUnitsPerMeter;
    }
}

// Overlays on skinned/dynamic models (monsters, ragdolls) project strictly onto dynamic meshes.
inline bool QrayDecal_ShouldUseDynamicOnly(bool isOverlay, bool modelIsDynamicMesh)
{
    return isOverlay && modelIsDynamicMesh;
}

// A world projection that touched exactly one non-static-world entity (a mover brush) is
// attached to that entity's local space so the mark moves with it.
inline bool QrayDecal_ShouldAttachWorldProjection(int numTouchedEntities,
                                                  bool onlyTouchedEntityIsStaticWorld)
{
    return numTouchedEntities == 1 && !onlyTouchedEntityIsStaticWorld;
}

// FX-02: baked static props (func_static) are part of the static world and must not count
// as movable entities touched by a world decal projection.
inline bool QrayDecal_ShouldTreatAsStaticWorld(bool isStaticWorldModel,
                                               bool isBakedStaticEntity)
{
    return isStaticWorldModel || isBakedStaticEntity;
}

// FX-02: skinned/cached models (MD5 monsters, ragdolls) keep Doom 3's skinned
// idRenderModelOverlay on the raster decal pass instead of a rigid entity-AABB G-buffer box.
inline bool QrayDecal_ShouldKeepRasterSkinnedOverlay(bool modelIsCachedDynamic)
{
    return modelIsCachedDynamic;
}

// Jolt ragdoll entities reuse their Doom 3 entity slot whose original skeleton was cleared
// to T-pose; attached decals/overlays must not render or be recorded against that slot.
inline bool QrayDecal_ShouldAttachToEntity(bool entityIsRagdoll)
{
    return !entityIsRagdoll;
}

// ---------------------------------------------------------------------------
// Engine hooks.
// ---------------------------------------------------------------------------

// Recording hooks called from RenderWorld.cpp (shared by base game and d3xp).
void QrayDecals_RecordWorldProjection(const struct decalProjectionInfo_s &globalInfo,
                                      const class idRenderEntityLocal *const *touchedEntities,
                                      int numTouchedEntities);
void QrayDecals_RecordEntityProjection(const class idRenderEntityLocal *entDef,
                                       const struct decalProjectionInfo_s &globalInfo);
void QrayDecals_RecordOverlay(const class idRenderEntityLocal *entDef,
                              const class idPlane localTextureAxis[2],
                              const class idMaterial *material);
void QrayDecals_RemoveForEntity(const class idRenderEntityLocal *entDef);

// Lifecycle (called from QrayScene map load / teardown).
void QrayDecals_Reset(QrInstance instance);
void QrayDecals_DestroyGpuResources(void);

// Per-frame G-buffer decal upload (called FIRST in QrayBackend RC_DRAW_VIEW).
void QrayDecals_UploadView(const struct viewDef_s *vd);

// True when raster decal drawSurf should skip its base stage because a managed PBR decal is
// uploaded for the same material this frame.
bool QrayDecals_IsManagedRasterDecal(const struct drawSurf_s *ds);

#endif // __QRAY_DECALS_H__
