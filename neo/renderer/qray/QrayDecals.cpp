#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/tr_local.h"
#include "renderer/Image.h"
#include "renderer/Model.h"
#include "renderer/Model_local.h"
#include "renderer/ModelDecal.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/qray/D3ImageDecoder.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/D3SpatialHelpers.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayDecals.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayScene.h"

#include <EditorMaterial.h>
#include <EditorSceneRuntime.h>
#include <EditorSpatial.h>
#include <qray/qray.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

idCVar r_qrayPbrDecals("r_qrayPbrDecals", "1", CVAR_RENDERER | CVAR_ARCHIVE,
                       "QuakeRay G-buffer PBR decals (0=off legacy raster decals, 1=on)");

namespace
{

constexpr float kDecalDepthPaddingUnits = 2.0f;
constexpr float kOverlaySlabPaddingUnits = 1.0f;

inline bool QrayDecal_IsEntityRagdoll(const idRenderEntityLocal *entDef)
{
    return entDef != nullptr && QrayPhysics_IsEntityRagdoll(entDef->parms.entityNum);
}

struct QrayDecalRecord
{
    bool active = false;
    bool attached = false;
    bool managedRaster = true;
    const idMaterial *material = nullptr;
    const idRenderEntityLocal *entDef = nullptr;
    int entIndex = -1;
    int startTimeMs = 0;
    int stayTimeMs = 0;
    int fadeTimeMs = 0;
    float initialHeat = 0.0f;
    float heatDecayMs = 0.0f;
    QrDecalUploadFlags flags = 0u;
    // Attached: box -> entity-local Doom units (row-major 3x4).
    // World:    box -> world meters (row-major 3x4).
    float transform[12] = {};
};

struct DecalGpuEntry
{
    QrMaterial material = QR_NO_MATERIAL;
    bool valid = false;
    bool managedRaster = true;
};

QrayDecalRecord g_decalRecords[QRAY_DECALS_MAX_ACTIVE];
uint32_t g_decalRingNext = 0u;
QrInstance g_decalInstance = nullptr;
std::unordered_map<const idMaterial *, DecalGpuEntry> g_decalGpuMaterials;
std::unordered_set<const idMaterial *> g_managedRasterMaterials;

bool IsBlobShadowDecalName(const std::string &normName)
{
    return QrayDecal_AsciiContainsInsensitive(normName.c_str(), "blobshadow") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "roundshadow") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "markshadow") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "projectionshadow") ||
           normName == "textures/sfx/shadow";
}

bool IsDecalLikeMaterialName(const std::string &normName, const idMaterial *mat)
{
    if (mat && mat->GetSort() == static_cast<float>(SS_DECAL))
    {
        return true;
    }
    return QrayDecal_AsciiContainsInsensitive(normName.c_str(), "decal") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "stain") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "blood") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "scorch") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "splat") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "burn") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "bullet") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "plasma") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "crack") ||
           QrayDecal_AsciiContainsInsensitive(normName.c_str(), "impact");
}

int ClassifyBlendBits(int stateBits)
{
    const int src = stateBits & GLS_SRCBLEND_BITS;
    const int dst = stateBits & GLS_DSTBLEND_BITS;
    if (src == GLS_SRCBLEND_ZERO && dst == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR)
    {
        return QRAY_DECAL_BLEND_DARKEN_SRC_COLOR;
    }
    if (src == GLS_SRCBLEND_DST_COLOR && dst == GLS_DSTBLEND_ZERO)
    {
        return QRAY_DECAL_BLEND_MULTIPLY;
    }
    if (src == GLS_SRCBLEND_ZERO && dst == GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA)
    {
        return QRAY_DECAL_BLEND_DARKEN_SRC_ALPHA;
    }
    if (dst == GLS_DSTBLEND_ONE &&
        (src == GLS_SRCBLEND_ONE || src == GLS_SRCBLEND_SRC_ALPHA ||
         src == GLS_SRCBLEND_ALPHA_SATURATE))
    {
        return QRAY_DECAL_BLEND_ADDITIVE;
    }
    return QRAY_DECAL_BLEND_ALPHA;
}

bool StageUsesDecalTexture(const shaderStage_t *st)
{
    if (!st || st->newStage != nullptr)
    {
        return false;
    }
    if ((st->drawStateBits & GLS_COLORMASK) == GLS_COLORMASK)
    {
        return false;
    }
    if ((st->drawStateBits & (GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS)) ==
        (GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE))
    {
        return false;
    }
    if (st->lighting != SL_DIFFUSE && st->lighting != SL_AMBIENT)
    {
        return false;
    }
    if (st->texture.cinematic != nullptr)
    {
        return false;
    }
    if (st->texture.texgen == TG_REFLECT_CUBE || st->texture.texgen == TG_DIFFUSE_CUBE ||
        st->texture.texgen == TG_SKYBOX_CUBE || st->texture.texgen == TG_WOBBLESKY_CUBE)
    {
        return false;
    }
    const idImage *img = st->texture.image;
    if (!img || img->type == TT_CUBIC || img == globalImages->scratchImage ||
        img == globalImages->scratchImage2 || img == globalImages->currentRenderImage ||
        img == globalImages->currentDepthImage)
    {
        return false;
    }
    return true;
}

bool ClassifyDecalMaterial(const idMaterial *mat, int &outBlendClass)
{
    if (!mat || !mat->IsDrawn() || mat->HasGui() || mat->IsFogLight() || mat->IsBlendLight() ||
        mat->Spectrum() != 0)
    {
        return false;
    }
    const std::string normName = NormalizeD3MaterialName(mat->GetName());
    if (normName.empty() || IsDoom3ToolNoDrawMaterialName(normName) ||
        IsBlobShadowDecalName(normName))
    {
        return false;
    }
    if (!IsDecalLikeMaterialName(normName, mat))
    {
        return false;
    }

    bool foundNonAdditive = false;
    int nonAdditiveClass = QRAY_DECAL_BLEND_ALPHA;
    const int nStages = mat->GetNumStages();
    for (int s = 0; s < nStages; ++s)
    {
        const shaderStage_t *st = mat->GetStage(s);
        if (!StageUsesDecalTexture(st))
        {
            continue;
        }
        const int cls = ClassifyBlendBits(st->drawStateBits);
        if (cls != QRAY_DECAL_BLEND_ADDITIVE)
        {
            foundNonAdditive = true;
            nonAdditiveClass = cls;
        }
    }
    if (foundNonAdditive)
    {
        outBlendClass = nonAdditiveClass;
        return true;
    }
    // Additive-only decals stay on the raster FX-03 path: writing rgb=0 into the G-buffer
    // would paint a black smudge where an additive energy glow belongs.
    return false;
}

void PlaneToFloat4(const idPlane &pl, float out[4])
{
    out[0] = pl[0];
    out[1] = pl[1];
    out[2] = pl[2];
    out[3] = pl[3];
}

bool BuildBoxFromProjectionInfo(const decalProjectionInfo_t &info, float outRowMajor[12])
{
    float planeU[4];
    float planeV[4];
    float endA[4];
    float endB[4];
    PlaneToFloat4(info.textureAxis[0], planeU);
    PlaneToFloat4(info.textureAxis[1], planeV);
    PlaneToFloat4(info.boundingPlanes[NUM_DECAL_BOUNDING_PLANES - 2], endA);
    PlaneToFloat4(info.boundingPlanes[NUM_DECAL_BOUNDING_PLANES - 1], endB);
    return QrayDecal_BuildBoxTransformFromPlanes(planeU, planeV, endA, endB,
                                                 kDecalDepthPaddingUnits, outRowMajor);
}

QrayDecalRecord *AcquireDecalRecord()
{
    for (uint32_t i = 0u; i < QRAY_DECALS_MAX_ACTIVE; ++i)
    {
        const uint32_t idx = (g_decalRingNext + i) % QRAY_DECALS_MAX_ACTIVE;
        if (!g_decalRecords[idx].active)
        {
            g_decalRingNext = (idx + 1u) % QRAY_DECALS_MAX_ACTIVE;
            return &g_decalRecords[idx];
        }
    }
    const uint32_t idx = g_decalRingNext;
    g_decalRingNext = (idx + 1u) % QRAY_DECALS_MAX_ACTIVE;
    return &g_decalRecords[idx];
}

void PushDecalRecord(const idMaterial *material, int startTimeMs, int stayTimeMs, int fadeTimeMs,
                     bool attached, const idRenderEntityLocal *entDef, const float transform[12],
                     QrDecalUploadFlags flags)
{
    if (!material || !transform)
    {
        return;
    }
    int blendClass = QRAY_DECAL_BLEND_ALPHA;
    if (!ClassifyDecalMaterial(material, blendClass))
    {
        return;
    }

    QrayDecalRecord *rec = AcquireDecalRecord();
    *rec = QrayDecalRecord{};
    rec->active = true;
    rec->attached = attached;
    rec->managedRaster = true;
    rec->material = material;
    rec->entDef = entDef;
    rec->entIndex = entDef ? entDef->index : -1;
    rec->startTimeMs = startTimeMs;
    rec->stayTimeMs = stayTimeMs;
    rec->fadeTimeMs = fadeTimeMs;
    rec->initialHeat = QrayDecal_InitialHeatForMaterialName(material->GetName());
    rec->heatDecayMs = QrayDecal_HeatDecayForMaterialName(material->GetName());
    rec->flags = flags;
    for (int i = 0; i < 12; ++i)
    {
        rec->transform[i] = transform[i];
    }
}

bool IsPlaceholderTexture4x4(const EditorTexture &tex)
{
    return tex.width == 4u && tex.height == 4u && tex.rgba.size() == 64u &&
           tex.rgba[0] == 192u && tex.rgba[1] == 192u && tex.rgba[2] == 192u;
}

idImage *FindDecalStageImage(const idMaterial *mat)
{
    if (!mat)
    {
        return nullptr;
    }
    const int nStages = mat->GetNumStages();
    for (int s = 0; s < nStages; ++s)
    {
        const shaderStage_t *st = mat->GetStage(s);
        if (StageUsesDecalTexture(st) && st->texture.image)
        {
            return st->texture.image;
        }
    }
    return nullptr;
}

bool LoadImagePixelsToEditorTexture(idImage *img, EditorTexture &outTex)
{
    if (!img)
    {
        return false;
    }
    if (!img->qrayPixels && img != globalImages->cinematicImage)
    {
        img->ActuallyLoadImage(true, true);
    }
    if (!img->qrayPixels || img->qrayTexWidth <= 0 || img->qrayTexHeight <= 0)
    {
        return false;
    }
    const size_t w = static_cast<size_t>(img->qrayTexWidth);
    const size_t h = static_cast<size_t>(img->qrayTexHeight);
    const size_t nPix = w * h;
    if (img->qrayPixels == nullptr)
    {
        return false;
    }
    outTex.width = static_cast<uint32_t>(w);
    outTex.height = static_cast<uint32_t>(h);
    outTex.rgba.assign(img->qrayPixels, img->qrayPixels + nPix * 4u);
    return true;
}

void DestroyCachedDecalMaterials(QrInstance instance)
{
    if (instance)
    {
        for (const auto &entry : g_decalGpuMaterials)
        {
            if (entry.second.material != QR_NO_MATERIAL)
            {
                qrDestroyMaterial(instance, entry.second.material);
            }
        }
    }
    g_decalGpuMaterials.clear();
}

D3FrameMaterialBudget g_decalMatBudget;

DecalGpuEntry GetOrCreateDecalGpuMaterial(QrInstance inst, const idMaterial *mat)
{
    if (const auto it = g_decalGpuMaterials.find(mat); it != g_decalGpuMaterials.end())
    {
        return it->second;
    }
    DecalGpuEntry result{};
    result.valid = false;
    result.material = QR_NO_MATERIAL;
    if (!inst || !mat)
    {
        g_decalGpuMaterials.emplace(mat, result);
        return result;
    }

    int blendClass = QRAY_DECAL_BLEND_ALPHA;
    if (!ClassifyDecalMaterial(mat, blendClass))
    {
        g_decalGpuMaterials.emplace(mat, result);
        return result;
    }

    if (!g_decalMatBudget.CanBuildAnother())
    {
        // Defer unseen decal material creation until a later frame without caching failure.
        return result;
    }
    const auto tBuild0 = std::chrono::steady_clock::now();

    const std::string normName = NormalizeD3MaterialName(mat->GetName());
    EditorAssetSource &assets = QrayScene_GetAssets();
    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(&assets);
    const D3MaterialDef *d3Def = matLib ? matLib->Find(normName) : nullptr;

    EditorTexture tex;
    bool gotAlbedo = false;
    if (d3Def)
    {
        if (BuildD3EditorTexture(&assets, *d3Def, tex) && tex.width > 0u && tex.height > 0u &&
            tex.rgba.size() == static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height) * 4u &&
            !IsPlaceholderTexture4x4(tex))
        {
            gotAlbedo = true;
        }
    }
    if (!gotAlbedo)
    {
        tex = EditorTexture{};
        idImage *img = FindDecalStageImage(mat);
        if (!LoadImagePixelsToEditorTexture(img, tex))
        {
            g_decalGpuMaterials.emplace(mat, result);
            return result;
        }
        gotAlbedo = true;
    }
    if (!gotAlbedo || tex.width == 0u || tex.height == 0u || tex.rgba.size() < 4u)
    {
        g_decalGpuMaterials.emplace(mat, result);
        return result;
    }

    const size_t pixelCount = static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height);
    bool hasTransparentAlpha = false;
    for (size_t i = 0; i < pixelCount; ++i)
    {
        if (tex.rgba[i * 4u + 3u] < 250u)
        {
            hasTransparentAlpha = true;
            break;
        }
    }
    QrayDecal_ConvertRgbaToStraightAlpha(tex.rgba.data(), pixelCount, blendClass, hasTransparentAlpha);

    std::vector<uint8_t> normalRgba;
    uint32_t normalW = 0u;
    uint32_t normalH = 0u;
    bool hasNormal = false;
    if (d3Def && !d3Def->bumpMap.empty() && d3Def->bumpMap != "_flat")
    {
        std::string normPath;
        if (LoadD3ImageFromAssets(&assets, d3Def->bumpMap, normalRgba, normalW, normalH, normPath,
                                  nullptr) &&
            normalW > 0u && normalH > 0u &&
            normalRgba.size() >= static_cast<size_t>(normalW) * static_cast<size_t>(normalH) * 4u)
        {
            hasNormal = true;
            if (normalW != tex.width || normalH != tex.height)
            {
                std::vector<uint8_t> resampled;
                ResampleD3Rgba8(normalRgba, static_cast<int>(normalW), static_cast<int>(normalH),
                                static_cast<int>(tex.width), static_cast<int>(tex.height), resampled);
                normalRgba = std::move(resampled);
                hasNormal = normalRgba.size() >= pixelCount * 4u;
            }
        }
    }

    const uint8_t defaultRough = static_cast<uint8_t>(std::clamp(0.72f * 255.0f, 0.0f, 255.0f));
    std::vector<uint8_t> rme(pixelCount * 4u, 0u);
    for (size_t i = 0; i < pixelCount; ++i)
    {
        rme[i * 4u + 0u] = (tex.roughnessMask.size() == pixelCount) ? tex.roughnessMask[i] : defaultRough;
        rme[i * 4u + 1u] = (tex.metallicMask.size() == pixelCount) ? tex.metallicMask[i] : 0u;
        rme[i * 4u + 2u] = 0u;
        rme[i * 4u + 3u] = 0u;
    }

    QrMaterialCreateInfo createInfo{};
    createInfo.flags = 0u;
    createInfo.size = { tex.width, tex.height };
    createInfo.textures.pDataAlbedoAlpha = tex.rgba.data();
    createInfo.textures.pDataRoughnessMetallicEmission = rme.data();
    createInfo.textures.pDataNormal = hasNormal ? normalRgba.data() : nullptr;
    createInfo.pRelativePath = mat->GetName();
    createInfo.filter = QR_SAMPLER_FILTER_LINEAR;
    createInfo.addressModeU = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    createInfo.addressModeV = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

    QrMaterial qrMat = QR_NO_MATERIAL;
    if (qrCreateMaterial(inst, &createInfo, &qrMat) != QR_SUCCESS || qrMat == QR_NO_MATERIAL)
    {
        qrMat = QR_NO_MATERIAL;
    }
    const auto tBuild1 = std::chrono::steady_clock::now();
    g_decalMatBudget.RecordBuild(
        std::chrono::duration<double, std::milli>(tBuild1 - tBuild0).count());
    result.material = qrMat;
    result.valid = (qrMat != QR_NO_MATERIAL);
    result.managedRaster = result.valid;
    g_decalGpuMaterials.emplace(mat, result);
    return result;
}

} // namespace

void QrayDecals_RecordWorldProjection(const decalProjectionInfo_t &globalInfo,
                                      const idRenderEntityLocal *const *touchedEntities,
                                      int numTouchedEntities)
{
    if (!r_qrayPbrDecals.GetBool() || !globalInfo.material)
    {
        return;
    }
    int blendClass = QRAY_DECAL_BLEND_ALPHA;
    if (!ClassifyDecalMaterial(globalInfo.material, blendClass))
    {
        return;
    }

    const idRenderEntityLocal *attachEnt = nullptr;
    if (touchedEntities)
    {
        constexpr int kMaxTouchedEntities = 32;
        const int safeCount = std::min(numTouchedEntities, kMaxTouchedEntities);
        int nonWorldCount = (numTouchedEntities > kMaxTouchedEntities) ? 2 : 0;
        const idRenderEntityLocal *onlyNonWorld = nullptr;
        for (int i = 0; i < safeCount && nonWorldCount < 2; ++i)
        {
            const idRenderEntityLocal *cand = touchedEntities[i];
            if (!cand || !cand->parms.hModel)
            {
                continue;
            }
            const bool isStaticWorld = QrayDecal_ShouldTreatAsStaticWorld(
                cand->parms.hModel->IsStaticWorldModel(), QrayScene_IsBakedStaticEntity(cand));
            if (!isStaticWorld)
            {
                if (cand == onlyNonWorld)
                {
                    continue;
                }
                if (onlyNonWorld != nullptr)
                {
                    nonWorldCount = 2;
                    break;
                }
                onlyNonWorld = cand;
                nonWorldCount = 1;
            }
        }
        if (QrayDecal_ShouldAttachWorldProjection(nonWorldCount, false))
        {
            attachEnt = onlyNonWorld;
        }
    }
    const decalInfo_t decalInfo = globalInfo.material->GetDecalInfo();
    if (attachEnt)
    {
        decalProjectionInfo_t localInfo{};
        idRenderModelDecal::GlobalProjectionInfoToLocal(localInfo, globalInfo, attachEnt->parms.origin,
                                                        attachEnt->parms.axis);
        float localBox[12] = {};
        if (!BuildBoxFromProjectionInfo(localInfo, localBox))
        {
            return;
        }
        PushDecalRecord(globalInfo.material, globalInfo.startTime, decalInfo.stayTime,
                        decalInfo.fadeTime, true, attachEnt, localBox, 0u);
        return;
    }

    float worldBoxUnits[12] = {};
    if (!BuildBoxFromProjectionInfo(globalInfo, worldBoxUnits))
    {
        return;
    }
    float worldBoxMeters[12] = {};
    QrayDecal_ScaleToMeters(worldBoxUnits, 1.0f / kEditorUnitsPerMeter, worldBoxMeters);
    PushDecalRecord(globalInfo.material, globalInfo.startTime, decalInfo.stayTime, decalInfo.fadeTime,
                    false, nullptr, worldBoxMeters, 0u);
}

void QrayDecals_RecordEntityProjection(const idRenderEntityLocal *entDef,
                                       const decalProjectionInfo_t &globalInfo)
{
    if (!r_qrayPbrDecals.GetBool() || !entDef || !globalInfo.material ||
        !QrayDecal_ShouldAttachToEntity(QrayDecal_IsEntityRagdoll(entDef)))
    {
        return;
    }
    int blendClass = QRAY_DECAL_BLEND_ALPHA;
    if (!ClassifyDecalMaterial(globalInfo.material, blendClass))
    {
        return;
    }

    decalProjectionInfo_t localInfo{};
    idRenderModelDecal::GlobalProjectionInfoToLocal(localInfo, globalInfo, entDef->parms.origin,
                                                    entDef->parms.axis);
    float localBox[12] = {};
    if (!BuildBoxFromProjectionInfo(localInfo, localBox))
    {
        return;
    }
    const idRenderModel *model = entDef->parms.hModel;
    const bool isDynamicMesh = model && model->IsDynamicModel() != DM_STATIC;
    const QrDecalUploadFlags flags =
        isDynamicMesh ? QR_DECAL_UPLOAD_DYNAMIC_ONLY_BIT : 0u;
    const decalInfo_t decalInfo = globalInfo.material->GetDecalInfo();
    PushDecalRecord(globalInfo.material, globalInfo.startTime, decalInfo.stayTime, decalInfo.fadeTime,
                    true, entDef, localBox, flags);
}

void QrayDecals_RecordOverlay(const idRenderEntityLocal *entDef,
                              const idPlane localTextureAxis[2],
                              const idMaterial *material)
{
    if (!r_qrayPbrDecals.GetBool() || !entDef || !localTextureAxis || !material ||
        !QrayDecal_ShouldAttachToEntity(QrayDecal_IsEntityRagdoll(entDef)))
    {
        return;
    }
    int blendClass = QRAY_DECAL_BLEND_ALPHA;
    if (!ClassifyDecalMaterial(material, blendClass))
    {
        return;
    }

    const idRenderModel *model = entDef->parms.hModel;
    if (QrayDecal_ShouldKeepRasterSkinnedOverlay(
            model && model->IsDynamicModel() == DM_CACHED))
    {
        return;
    }
    const bool isDynamicMesh = model && model->IsDynamicModel() != DM_STATIC;
    const QrDecalUploadFlags flags =
        QrayDecal_ShouldUseDynamicOnly(true, isDynamicMesh) ? QR_DECAL_UPLOAD_DYNAMIC_ONLY_BIT : 0u;

    float planeU[4];
    float planeV[4];
    PlaneToFloat4(localTextureAxis[0], planeU);
    PlaneToFloat4(localTextureAxis[1], planeV);

    idBounds bounds;
    bounds.Zero();
    if (model)
    {
        bounds = model->Bounds(&entDef->parms);
    }
    // Fallback slab if the model reports degenerate bounds.
    const float uLen = std::sqrt(planeU[0] * planeU[0] + planeU[1] * planeU[1] + planeU[2] * planeU[2]);
    const float vLen = std::sqrt(planeV[0] * planeV[0] + planeV[1] * planeV[1] + planeV[2] * planeV[2]);
    float n[3] = { 0.0f, 0.0f, 1.0f };
    if (uLen > 1e-8f && vLen > 1e-8f)
    {
        const float un[3] = { planeU[0] / uLen, planeU[1] / uLen, planeU[2] / uLen };
        const float vn[3] = { planeV[0] / vLen, planeV[1] / vLen, planeV[2] / vLen };
        float c[3] = {
            un[1] * vn[2] - un[2] * vn[1],
            un[2] * vn[0] - un[0] * vn[2],
            un[0] * vn[1] - un[1] * vn[0],
        };
        const float cLen = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        if (cLen > 1e-8f)
        {
            n[0] = c[0] / cLen;
            n[1] = c[1] / cLen;
            n[2] = c[2] / cLen;
        }
    }

    float slabMin = 1e30f;
    float slabMax = -1e30f;
    if (!bounds.IsCleared())
    {
        for (int mask = 0; mask < 8; ++mask)
        {
            const float lx = bounds[(mask & 1) ? 1 : 0].x;
            const float ly = bounds[(mask & 2) ? 1 : 0].y;
            const float lz = bounds[(mask & 4) ? 1 : 0].z;
            const float d = lx * n[0] + ly * n[1] + lz * n[2];
            slabMin = std::min(slabMin, d);
            slabMax = std::max(slabMax, d);
        }
    }
    if (!(slabMax >= slabMin))
    {
        slabMin = -16.0f;
        slabMax = 16.0f;
    }
    const float slabCenter = 0.5f * (slabMin + slabMax);
    const float slabDepth = (slabMax - slabMin) + 2.0f * kOverlaySlabPaddingUnits;

    float localBox[12] = {};
    if (!QrayDecal_BuildSlabBoxTransformFromPlanes(planeU, planeV, slabCenter, slabDepth, localBox))
    {
        return;
    }
    // Overlays on animated models persist until RemoveDecals/entity destruction.
    PushDecalRecord(material, 0, 0, 0, true, entDef, localBox, flags);
}

void QrayDecals_RemoveForEntity(const idRenderEntityLocal *entDef)
{
    if (!entDef)
    {
        return;
    }
    for (uint32_t i = 0u; i < QRAY_DECALS_MAX_ACTIVE; ++i)
    {
        QrayDecalRecord &rec = g_decalRecords[i];
        if (rec.active && rec.attached && rec.entDef == entDef)
        {
            rec.active = false;
        }
    }
}

void QrayDecals_Reset(QrInstance instance)
{
    for (uint32_t i = 0u; i < QRAY_DECALS_MAX_ACTIVE; ++i)
    {
        g_decalRecords[i] = QrayDecalRecord{};
    }
    g_decalRingNext = 0u;
    g_managedRasterMaterials.clear();

    if (g_decalInstance && g_decalInstance != instance)
    {
        DestroyCachedDecalMaterials(g_decalInstance);
    }
    else if (g_decalInstance == nullptr && instance != nullptr)
    {
        // Cached entries can only belong to a live previous instance that is now gone.
        g_decalGpuMaterials.clear();
    }
    g_decalInstance = instance;
}

void QrayDecals_DestroyGpuResources(void)
{
    QrInstance activeInst = QrayBackend_GetInstance();
    if (g_decalInstance != nullptr && activeInst != nullptr && g_decalInstance == activeInst)
    {
        DestroyCachedDecalMaterials(g_decalInstance);
    }
    g_decalGpuMaterials.clear();
    g_managedRasterMaterials.clear();
    for (uint32_t i = 0u; i < QRAY_DECALS_MAX_ACTIVE; ++i)
    {
        g_decalRecords[i] = QrayDecalRecord{};
    }
    g_decalRingNext = 0u;
    g_decalInstance = nullptr;
}

void QrayDecals_UploadView(const viewDef_s *vd)
{
    g_managedRasterMaterials.clear();
    if (!vd || vd->isSubview || vd->isMirror || vd->isXraySubview)
    {
        return;
    }
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst)
    {
        return;
    }
    if (g_decalInstance != inst)
    {
        // Instance was recreated; cached GPU materials belong to the old device.
        g_decalGpuMaterials.clear();
        g_decalInstance = inst;
    }
    if (!r_qrayPbrDecals.GetBool())
    {
        return;
    }
    g_decalMatBudget.Reset(std::max(0.0f, r_qrayDynMatBudgetMs.GetFloat()));

    const int nowMs = vd->renderView.time;
    const idRenderWorldLocal *world = vd->renderWorld;
    const float invUnitsPerMeter = 1.0f / std::max(1.0f, kEditorUnitsPerMeter);
    const float camMeters[3] = {
        vd->renderView.vieworg.x * invUnitsPerMeter,
        vd->renderView.vieworg.y * invUnitsPerMeter,
        vd->renderView.vieworg.z * invUnitsPerMeter,
    };
    const float maxDecalDistUnits = std::max(0.0f, r_qrayOverlayCullDist.GetFloat());
    const float maxDecalDistMetersSq =
        (maxDecalDistUnits > 0.0f)
            ? (maxDecalDistUnits * invUnitsPerMeter) * (maxDecalDistUnits * invUnitsPerMeter)
            : 0.0f;

    for (uint32_t i = 0u; i < QRAY_DECALS_MAX_ACTIVE; ++i)
    {
        QrayDecalRecord &rec = g_decalRecords[i];
        if (!rec.active)
        {
            continue;
        }
        const int ageMs = std::max(0, nowMs - rec.startTimeMs);
        if (QrayDecal_IsExpired(ageMs, rec.stayTimeMs, rec.fadeTimeMs))
        {
            rec.active = false;
            continue;
        }
        const float opacity = QrayDecal_ComputeOpacity(ageMs, rec.stayTimeMs, rec.fadeTimeMs);
        if (opacity <= 1e-4f)
        {
            rec.active = false;
            continue;
        }
        const float heat = QrayDecal_ComputeEmissiveHeat(ageMs, rec.initialHeat, rec.heatDecayMs);

        float worldMatrix[12] = {};
        if (rec.attached)
        {
            const idRenderEntityLocal *ent = rec.entDef;
            if (!world || !ent || rec.entIndex < 0 || rec.entIndex >= world->entityDefs.Num() ||
                world->entityDefs[rec.entIndex] != ent)
            {
                rec.active = false;
                continue;
            }
            if (!QrayDecal_ShouldAttachToEntity(QrayDecal_IsEntityRagdoll(ent)))
            {
                continue;
            }
            float modelMatrix[16] = {};
            R_AxisToModelMatrix(ent->parms.axis, ent->parms.origin, modelMatrix);
            QrayDecal_ComposeEntityTransform(rec.transform, modelMatrix, invUnitsPerMeter, worldMatrix);
        }
        else
        {
            for (int k = 0; k < 12; ++k)
            {
                worldMatrix[k] = rec.transform[k];
            }
        }

        if (maxDecalDistMetersSq > 0.0f)
        {
            const float dx = worldMatrix[3] - camMeters[0];
            const float dy = worldMatrix[7] - camMeters[1];
            const float dz = worldMatrix[11] - camMeters[2];
            if ((dx * dx + dy * dy + dz * dz) > maxDecalDistMetersSq)
            {
                if (rec.managedRaster)
                {
                    g_managedRasterMaterials.insert(rec.material);
                }
                continue;
            }
        }

        const DecalGpuEntry gpu = GetOrCreateDecalGpuMaterial(inst, rec.material);
        if (!gpu.valid || gpu.material == QR_NO_MATERIAL)
        {
            continue;
        }

        QrDecalUploadInfo upload{};
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 4; ++c)
            {
                upload.transform.matrix[r][c] = worldMatrix[r * 4 + c];
            }
        }
        upload.material = gpu.material;
        upload.opacity = std::clamp(opacity, 1e-4f, 1.0f);
        upload.emissiveHeat = std::clamp(heat, 0.0f, 1.0f);
        upload.flags = rec.flags;
        if (qrUploadDecal(inst, &upload) == QR_SUCCESS)
        {
            if (rec.managedRaster && gpu.managedRaster)
            {
                g_managedRasterMaterials.insert(rec.material);
            }
        }
    }
}

bool MatchesModelSurfaceGeo(const idRenderModel *model, const srfTriangles_t *geo)
{
    if (!model || !geo)
    {
        return false;
    }
    const int nSurfs = model->NumSurfaces();
    for (int i = 0; i < nSurfs; ++i)
    {
        const modelSurface_t *ms = model->Surface(i);
        if (ms && ms->geometry == geo)
        {
            return true;
        }
    }
    return false;
}

bool IsRuntimeEntityDecalDrawSurf(const drawSurf_t *ds)
{
    if (!ds || !ds->space || !ds->space->entityDef || !ds->geo || !ds->material)
    {
        return false;
    }
    const idRenderEntityLocal *ent = ds->space->entityDef;
    if (!ent->decals || !QrayDecal_ShouldAttachToEntity(QrayDecal_IsEntityRagdoll(ent)))
    {
        return false;
    }
    // idRenderModelDecal::AddDecalDrawSurf allocates a frame-temp srfTriangles_t copy with
    // no indexCache and an ambientCache copy. Base model surfaces (including skinned overlays
    // baked into cachedDynamicModel) have indexCache set and match a model surface geometry.
    if (ds->geo->indexCache != 0)
    {
        return false;
    }
    if (MatchesModelSurfaceGeo(ent->parms.hModel, ds->geo) ||
        MatchesModelSurfaceGeo(ent->dynamicModel, ds->geo) ||
        MatchesModelSurfaceGeo(ent->cachedDynamicModel, ds->geo))
    {
        return false;
    }
    const std::string normName = NormalizeD3MaterialName(ds->material->GetName());
    return IsDecalLikeMaterialName(normName, ds->material);
}

bool QrayDecals_IsManagedRasterDecal(const drawSurf_t *ds)
{
    if (!r_qrayPbrDecals.GetBool() || !ds || !ds->material)
    {
        return false;
    }
    if (!IsRuntimeEntityDecalDrawSurf(ds))
    {
        return false;
    }
    return g_managedRasterMaterials.find(ds->material) != g_managedRasterMaterials.end();
}
