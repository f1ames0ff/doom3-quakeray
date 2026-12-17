#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/tr_local.h"
#include "renderer/Image.h"
#include "renderer/Cinematic.h"
#include "renderer/Model.h"
#include "renderer/Model_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/VertexCache.h"
#include "renderer/qray/D3DynamicWinding.h"
#include "renderer/qray/D3ImageDecoder.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayEffects.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <EditorSession.h>
#include <EditorSpatial.h>
#include <qray/qray.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

idCVar r_qrayLegacyFlares("r_qrayLegacyFlares", "0", CVAR_RENDERER | CVAR_ARCHIVE,
                          "QuakeRay legacy Doom 3 fake raster light flares (0=off, 1=on)");
idCVar r_qrayVolumetricSmoke("r_qrayVolumetricSmoke", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                             "Render Doom 3 smoke particle stages through QuakeRay volumetric SMOKE pipeline");
idCVar r_qraySmokeWindSpeed("r_qraySmokeWindSpeed", "0.35", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                            "Wind advection speed for volumetric smoke noise (m/s)");
idCVar r_qraySmokeWindDir("r_qraySmokeWindDir", "0.45 0.2 0.87", CVAR_RENDERER | CVAR_ARCHIVE,
                          "Global wind direction for volumetric smoke");

namespace
{

constexpr uint32_t kMaxEffectDrawsPerFrame = 2400u;
uint32_t g_lastUploadedEffects = 0;

QrInstance g_fxInstance = nullptr;
QrInstance g_smokeWindInstance = nullptr;
QrFloat3D g_smokeWindDir = { { 0.45f, 0.2f, 0.87f } };
std::unordered_map<idCinematic *, QrMaterial> g_cinematicMats;
std::unordered_map<const idImage *, QrMaterial> g_cleanAdditiveMats;
std::unordered_map<const idImage *, QrMaterial> g_screenEmissiveAdditiveMats;
std::unordered_map<const idImage *, QrMaterial> g_lumaAlphaMats;
std::unordered_map<const idImage *, bool> g_imageHasAlphaCache;
struct CachedFxMaterialParams
{
    EditorMaterialParams params;
    bool authored = false;
};
std::unordered_map<std::string, CachedFxMaterialParams> g_fxMaterialParamsCache;

std::vector<QrVertex> g_fxVerts;
std::vector<uint32_t> g_fxIndices;

EditorMaterialParams ResolveAuthoredFxMaterialParams(const std::string &normName, bool *outAuthored)
{
    if (outAuthored)
    {
        *outAuthored = false;
    }
    if (normName.empty() || !QrayScene_HasLoadedWorld())
    {
        return EditorMaterialParams{};
    }
    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    const EditorMaterialsDocument *doc = QrayScene_GetActiveMaterialsDoc();
    const int32_t idx = runtime.materials.IndexOf(normName);
    if (idx >= 0)
    {
        if (outAuthored && doc && doc->Exists())
        {
            *outAuthored = doc->HasMaterial(normName);
        }
        return runtime.materials.At(static_cast<size_t>(idx));
    }
    if (const auto cached = g_fxMaterialParamsCache.find(normName);
        cached != g_fxMaterialParamsCache.end())
    {
        if (outAuthored)
        {
            *outAuthored = cached->second.authored;
        }
        return cached->second.params;
    }
    CachedFxMaterialParams entry;
    if (doc && doc->Exists())
    {
        entry.authored = doc->ReadMaterial(normName, entry.params);
    }
    g_fxMaterialParamsCache.emplace(normName, entry);
    if (outAuthored)
    {
        *outAuthored = entry.authored;
    }
    return entry.params;
}

std::string ToLowerAsciiFx(const char *str)
{
    if (!str)
    {
        return std::string();
    }
    std::string out(str);
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool ContainsLower(const std::string &lower, const char *needle)
{
    return lower.find(needle) != std::string::npos;
}

uint32_t PackRgba8Fx(float r, float g, float b, float a)
{
    auto clampU8 = [](float v) -> uint32_t {
        const float clamped = std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f);
        return static_cast<uint32_t>(clamped * 255.0f + 0.5f);
    };
    return clampU8(r) | (clampU8(g) << 8) | (clampU8(b) << 16) | (clampU8(a) << 24);
}

QrBlendFactor MapSrcBlendFx(int stateBits)
{
    switch (stateBits & GLS_SRCBLEND_BITS)
    {
    case GLS_SRCBLEND_ZERO:
        return QR_BLEND_FACTOR_ZERO;
    case GLS_SRCBLEND_ONE:
        return QR_BLEND_FACTOR_ONE;
    case GLS_SRCBLEND_DST_COLOR:
        return QR_BLEND_FACTOR_DST_COLOR;
    case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
        return QR_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case GLS_SRCBLEND_SRC_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case GLS_SRCBLEND_ALPHA_SATURATE:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_SRCBLEND_DST_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    default:
        return QR_BLEND_FACTOR_ONE;
    }
}

QrBlendFactor MapDstBlendFx(int stateBits)
{
    switch (stateBits & GLS_DSTBLEND_BITS)
    {
    case GLS_DSTBLEND_ZERO:
        return QR_BLEND_FACTOR_ZERO;
    case GLS_DSTBLEND_ONE:
        return QR_BLEND_FACTOR_ONE;
    case GLS_DSTBLEND_SRC_COLOR:
        return QR_BLEND_FACTOR_SRC_COLOR;
    case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case GLS_DSTBLEND_SRC_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case GLS_DSTBLEND_DST_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    default:
        return QR_BLEND_FACTOR_ZERO;
    }
}

bool ImageHasTransparentAlpha(idImage *img)
{
    if (!img)
    {
        return true;
    }
    if (const auto it = g_imageHasAlphaCache.find(img); it != g_imageHasAlphaCache.end())
    {
        return it->second;
    }

    if (!img->qrayPixels && img != globalImages->cinematicImage)
    {
        img->ActuallyLoadImage(true, true);
    }
    bool hasAlpha = true;
    if (img->qrayPixels && img->qrayTexWidth > 0 && img->qrayTexHeight > 0)
    {
        hasAlpha = false;
        const size_t nPix = static_cast<size_t>(img->qrayTexWidth) * static_cast<size_t>(img->qrayTexHeight);
        for (size_t i = 0; i < nPix; ++i)
        {
            if (img->qrayPixels[i * 4u + 3u] < 250u)
            {
                hasAlpha = true;
                break;
            }
        }
    }
    g_imageHasAlphaCache.emplace(img, hasAlpha);
    return hasAlpha;
}

QrMaterial CreateCleanAdditiveMaterialVariant(
    QrInstance inst, idImage *img, bool withScreenEmission,
    std::unordered_map<const idImage *, QrMaterial> &cache)
{
    if (!inst || !img)
    {
        return QR_NO_MATERIAL;
    }
    if (const auto it = cache.find(img); it != cache.end())
    {
        return it->second != QR_NO_MATERIAL ? it->second : QrayBackend_EnsureImageMaterial(img);
    }

    if (!img->qrayPixels && img != globalImages->cinematicImage)
    {
        img->ActuallyLoadImage(true, true);
    }
    if (!img->qrayPixels || img->qrayTexWidth <= 0 || img->qrayTexHeight <= 0)
    {
        return QrayBackend_EnsureImageMaterial(img);
    }

    const size_t w = static_cast<size_t>(img->qrayTexWidth);
    const size_t h = static_cast<size_t>(img->qrayTexHeight);
    const size_t nPix = w * h;
    std::vector<uint8_t> cleaned(img->qrayPixels, img->qrayPixels + nPix * 4u);

    // Zero low JPEG/DXT black-background noise <= 6 and smoothly ramp 6..18 to prevent HDR ignition.
    for (size_t i = 0; i < nPix; ++i)
    {
        uint8_t *px = &cleaned[i * 4u];
        const uint8_t peak = std::max(px[0], std::max(px[1], px[2]));
        if (peak <= 6u)
        {
            px[0] = 0u;
            px[1] = 0u;
            px[2] = 0u;
        }
        else if (peak < 18u)
        {
            const float scale = static_cast<float>(peak - 6u) / 12.0f;
            px[0] = static_cast<uint8_t>(static_cast<float>(px[0]) * scale);
            px[1] = static_cast<uint8_t>(static_cast<float>(px[1]) * scale);
            px[2] = static_cast<uint8_t>(static_cast<float>(px[2]) * scale);
        }
    }

    std::vector<uint8_t> rme;
    QrMaterialCreateInfo createInfo{};
    createInfo.flags = 0u;
    createInfo.size = { static_cast<uint32_t>(w), static_cast<uint32_t>(h) };
    createInfo.textures.pDataAlbedoAlpha = cleaned.data();
    if (withScreenEmission)
    {
        rme.resize(nPix * 4u, 0u);
        for (size_t i = 0; i < nPix; ++i)
        {
            const uint8_t peak = std::max(cleaned[i * 4u + 0u],
                                          std::max(cleaned[i * 4u + 1u], cleaned[i * 4u + 2u]));
            rme[i * 4u + 0u] = 255u;
            rme[i * 4u + 1u] = 0u;
            rme[i * 4u + 2u] = peak;
            rme[i * 4u + 3u] = 0u;
        }
        createInfo.textures.pDataRoughnessMetallicEmission = rme.data();
    }
    createInfo.pRelativePath = img->imgName.c_str();
    createInfo.filter = QR_SAMPLER_FILTER_LINEAR;
    createInfo.addressModeU = (img->repeat == TR_CLAMP) ? QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                                        : QR_SAMPLER_ADDRESS_MODE_REPEAT;
    createInfo.addressModeV = createInfo.addressModeU;

    QrMaterial mat = QR_NO_MATERIAL;
    if (qrCreateMaterial(inst, &createInfo, &mat) != QR_SUCCESS || mat == QR_NO_MATERIAL)
    {
        mat = QR_NO_MATERIAL;
    }
    cache.emplace(img, mat);
    return mat != QR_NO_MATERIAL ? mat : QrayBackend_EnsureImageMaterial(img);
}

QrMaterial EnsureCleanAdditiveMaterial(QrInstance inst, idImage *img)
{
    return CreateCleanAdditiveMaterialVariant(inst, img, false, g_cleanAdditiveMats);
}

QrMaterial EnsureScreenEmissiveAdditiveMaterial(QrInstance inst, idImage *img)
{
    return CreateCleanAdditiveMaterialVariant(inst, img, true, g_screenEmissiveAdditiveMats);
}

QrMaterial EnsureLumaAlphaMaterial(QrInstance inst, idImage *img)
{
    if (!inst || !img)
    {
        return QR_NO_MATERIAL;
    }
    if (const auto it = g_lumaAlphaMats.find(img); it != g_lumaAlphaMats.end())
    {
        return it->second != QR_NO_MATERIAL ? it->second : QrayBackend_EnsureImageMaterial(img);
    }

    if (!img->qrayPixels && img != globalImages->cinematicImage)
    {
        img->ActuallyLoadImage(true, true);
    }
    if (!img->qrayPixels || img->qrayTexWidth <= 0 || img->qrayTexHeight <= 0)
    {
        return QrayBackend_EnsureImageMaterial(img);
    }

    const size_t w = static_cast<size_t>(img->qrayTexWidth);
    const size_t h = static_cast<size_t>(img->qrayTexHeight);
    const size_t nPix = w * h;
    std::vector<uint8_t> premul(img->qrayPixels, img->qrayPixels + nPix * 4u);
    ApplyD3LumaAlpha(premul);

    QrMaterialCreateInfo createInfo{};
    createInfo.flags = 0u;
    createInfo.size = { static_cast<uint32_t>(w), static_cast<uint32_t>(h) };
    createInfo.textures.pDataAlbedoAlpha = premul.data();
    createInfo.pRelativePath = img->imgName.c_str();
    createInfo.filter = QR_SAMPLER_FILTER_LINEAR;
    createInfo.addressModeU = (img->repeat == TR_REPEAT) ? QR_SAMPLER_ADDRESS_MODE_REPEAT
                                                         : QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    createInfo.addressModeV = createInfo.addressModeU;

    QrMaterial mat = QR_NO_MATERIAL;
    if (qrCreateMaterial(inst, &createInfo, &mat) != QR_SUCCESS || mat == QR_NO_MATERIAL)
    {
        mat = QR_NO_MATERIAL;
    }
    g_lumaAlphaMats.emplace(img, mat);
    return mat != QR_NO_MATERIAL ? mat : QrayBackend_EnsureImageMaterial(img);
}

QrMaterial EnsureCinematicMaterial(QrInstance inst, idCinematic *cinObj, const byte *rgba, int w, int h)
{
    if (!inst || !cinObj || !rgba || w <= 0 || h <= 0)
    {
        return QR_NO_MATERIAL;
    }

    const QrExtent2D ext = { static_cast<uint32_t>(w), static_cast<uint32_t>(h) };
    auto it = g_cinematicMats.find(cinObj);
    if (it != g_cinematicMats.end() && it->second != QR_NO_MATERIAL)
    {
        if (qrCanUpdateMaterialContents(inst, it->second, ext) == QR_SUCCESS)
        {
            QrMaterialUpdateInfo updateInfo{};
            updateInfo.target = it->second;
            updateInfo.textures.pDataAlbedoAlpha = rgba;
            if (qrUpdateMaterialContents(inst, &updateInfo) == QR_SUCCESS)
            {
                return it->second;
            }
        }
        qrDestroyMaterial(inst, it->second);
        it->second = QR_NO_MATERIAL;
    }

    QrMaterialCreateInfo createInfo{};
    createInfo.flags =
        QR_MATERIAL_CREATE_UPDATEABLE_BIT | QR_MATERIAL_CREATE_DONT_GENERATE_MIPMAPS_BIT;
    createInfo.size = ext;
    createInfo.textures.pDataAlbedoAlpha = rgba;
    createInfo.pRelativePath = "_cinematic_3d";
    createInfo.filter = QR_SAMPLER_FILTER_LINEAR;
    createInfo.addressModeU = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    createInfo.addressModeV = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

    QrMaterial mat = QR_NO_MATERIAL;
    if (qrCreateMaterial(inst, &createInfo, &mat) == QR_SUCCESS && mat != QR_NO_MATERIAL)
    {
        g_cinematicMats[cinObj] = mat;
        return mat;
    }
    return QR_NO_MATERIAL;
}

bool MatchesStaticModelSurfaceGeo(const idRenderEntityLocal *entDef, const srfTriangles_t *geo)
{
    if (!entDef || !entDef->parms.hModel || !geo)
    {
        return false;
    }
    const idRenderModel *model = entDef->parms.hModel;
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

bool IsLiveRuntimeDecalOnStaticWorld(const drawSurf_t *ds)
{
    if (!ds || !ds->space || !ds->space->entityDef)
    {
        return false;
    }
    const idRenderEntityLocal *entDef = ds->space->entityDef;
    const bool isStaticWorldEnt =
        (entDef->parms.hModel && entDef->parms.hModel->IsStaticWorldModel()) ||
        QrayScene_IsBakedStaticEntity(entDef);
    if (!isStaticWorldEnt)
    {
        return false;
    }
    if (!entDef->decals)
    {
        return false;
    }
    return !MatchesStaticModelSurfaceGeo(entDef, ds->geo);
}

bool IsFakeBlobShadow(const std::string &normName)
{
    return ContainsLower(normName, "blobshadow") ||
           ContainsLower(normName, "roundshadow") ||
           ContainsLower(normName, "markshadow") ||
           ContainsLower(normName, "projectionshadow") ||
           normName == "textures/sfx/shadow";
}

bool IsGlassExcludedFromDistortion(const idMaterial *mat, const D3MaterialDef *d3Def,
                                   const std::string &normName)
{
    if (d3Def)
    {
        return d3Def->isGlass;
    }
    if (!mat || mat->Coverage() != MC_TRANSLUCENT)
    {
        return false;
    }
    if (ContainsLower(normName, "decal") || ContainsLower(normName, "particle") ||
        ContainsLower(normName, "smoke") || ContainsLower(normName, "spark") ||
        ContainsLower(normName, "flare") || ContainsLower(normName, "beam") ||
        ContainsLower(normName, "muzzle") || normName.rfind("gui/", 0) == 0 ||
        normName.rfind("guis/", 0) == 0)
    {
        return false;
    }
    return ContainsLower(normName, "glass") || ContainsLower(normName, "window");
}

bool IsHeatHazeOrDistortion(const idMaterial *mat, const std::string &normName)
{
    if (!mat)
    {
        return false;
    }
    const int nStages = mat->GetNumStages();
    for (int s = 0; s < nStages; ++s)
    {
        const shaderStage_t *st = mat->GetStage(s);
        if (st && st->newStage != nullptr)
        {
            if (ContainsLower(normName, "heathaze") ||
                ContainsLower(normName, "heat_haze") ||
                ContainsLower(normName, "distortion") ||
                ContainsLower(normName, "shockwave") ||
                ContainsLower(normName, "warp") ||
                mat->GetSort() >= static_cast<float>(SS_POST_PROCESS))
            {
                return true;
            }
        }
    }
    return false;
}

bool IsDecalOrOverlayMaterial(const idMaterial *mat, const D3MaterialDef *d3Def,
                              const std::string &normName)
{
    if (d3Def && d3Def->isDecal)
    {
        return true;
    }
    if (mat && mat->GetSort() == static_cast<float>(SS_DECAL))
    {
        return true;
    }
    return ContainsLower(normName, "decal") || ContainsLower(normName, "stain") ||
           ContainsLower(normName, "blood") || ContainsLower(normName, "scorch") ||
           ContainsLower(normName, "splat");
}

bool IsSmokeMaterial(const std::string &normName)
{
    return ContainsLower(normName, "smoke") || ContainsLower(normName, "steam") ||
           ContainsLower(normName, "dust") || ContainsLower(normName, "mist") ||
           ContainsLower(normName, "fog") || ContainsLower(normName, "cloud");
}

bool IsParticleOrSpriteMaterial(const drawSurf_t *ds, const idMaterial *mat,
                                const std::string &normName)
{
    if (ds->particle_radius >= 0.0f)
    {
        return true;
    }
    if (ds->space && ds->space->entityDef && ds->space->entityDef->parms.hModel &&
        dynamic_cast<const idRenderModelPrt *>(ds->space->entityDef->parms.hModel) != nullptr)
    {
        return true;
    }
    const deform_t def = mat->Deform();
    if (def == DFRM_SPRITE || def == DFRM_TUBE || def == DFRM_FLARE ||
        def == DFRM_PARTICLE || def == DFRM_PARTICLE2)
    {
        return true;
    }
    return ContainsLower(normName, "particle") || ContainsLower(normName, "spark") ||
           ContainsLower(normName, "flare") || ContainsLower(normName, "flame") ||
           ContainsLower(normName, "fire") || ContainsLower(normName, "muzzle") ||
           ContainsLower(normName, "plasma") || ContainsLower(normName, "beam") ||
           ContainsLower(normName, "laser") || ContainsLower(normName, "sprite");
}

bool HasCinematicStage(const idMaterial *mat)
{
    if (!mat)
    {
        return false;
    }
    const int nStages = mat->GetNumStages();
    for (int s = 0; s < nStages; ++s)
    {
        const shaderStage_t *st = mat->GetStage(s);
        if (st && st->texture.cinematic != nullptr)
        {
            return true;
        }
    }
    return false;
}

bool IsTracedOpaqueGlassWaterMirror(const idMaterial *mat, const D3MaterialDef *d3Def,
                                    const std::string &normName)
{
    if (d3Def && d3Def->IsOverlayOnly())
    {
        return false;
    }
    if (d3Def && d3Def->isLightFixtureNoShadow && !QrayScene_MaterialUsesAuthoredDtal(normName))
    {
        return false;
    }
    if (d3Def && (d3Def->isMirror || d3Def->isWater || d3Def->isGlass ||
                  d3Def->IsLitDiffuseCutoutDecal()))
    {
        return true;
    }
    if (mat->Coverage() != MC_TRANSLUCENT)
    {
        return true;
    }
    if (!ContainsLower(normName, "decal") && !ContainsLower(normName, "stain") &&
        !ContainsLower(normName, "blood") && !ContainsLower(normName, "smoke") &&
        !ContainsLower(normName, "spark") && !ContainsLower(normName, "flare") &&
        !ContainsLower(normName, "beam") && !ContainsLower(normName, "muzzle") &&
        (ContainsLower(normName, "glass") || ContainsLower(normName, "window") ||
         ContainsLower(normName, "/water") || ContainsLower(normName, "slime")))
    {
        return true;
    }
    return false;
}

bool SpectrumLightTouchesConnectedArea(const viewDef_t *vd, const idRenderLightLocal *ld)
{
    if (!vd || !vd->connectedAreas || !vd->renderWorld || vd->areaNum < 0 || !ld ||
        ld->parms.parallel)
    {
        return true;
    }
    const int numAreas = vd->renderWorld->numPortalAreas;
    if (ld->areaNum >= 0 && ld->areaNum < numAreas && vd->connectedAreas[ld->areaNum])
    {
        return true;
    }
    for (const areaReference_t *ref = ld->references; ref != nullptr; ref = ref->ownerNext)
    {
        if (ref->area && ref->area->areaNum >= 0 && ref->area->areaNum < numAreas &&
            vd->connectedAreas[ref->area->areaNum])
        {
            return true;
        }
    }
    return false;
}

void CollectActiveSpectrumLights(const viewDef_t *vd, std::vector<D3ActiveSpectrumLight> &outLights)
{
    outLights.clear();
    if (!vd || !vd->renderWorld)
    {
        return;
    }
    const idRenderWorldLocal *rw = vd->renderWorld;
    bool anyCandidate = false;
    for (int i = 0; i < rw->lightDefs.Num(); ++i)
    {
        const idRenderLightLocal *ld = rw->lightDefs[i];
        if (ld && ld->lightShader && ld->lightShader->Spectrum() != 0 &&
            !ld->lightShader->IsFogLight() && !ld->lightShader->IsBlendLight())
        {
            anyCandidate = true;
            break;
        }
    }
    if (!anyCandidate)
    {
        return;
    }

    float stackRegs[256];
    std::vector<float> heapRegs;
    const int viewId = vd->renderView.viewID;

    for (int i = 0; i < rw->lightDefs.Num(); ++i)
    {
        const idRenderLightLocal *ld = rw->lightDefs[i];
        if (!ld || !ld->lightShader || ld->lightShader->Spectrum() == 0 ||
            ld->lightShader->IsFogLight() || ld->lightShader->IsBlendLight())
        {
            continue;
        }
        const renderLight_t &parms = ld->parms;
        if (viewId != 0 &&
            ((parms.suppressLightInViewID != 0 && parms.suppressLightInViewID == viewId) ||
             (parms.allowLightInViewID != 0 && parms.allowLightInViewID != viewId)))
        {
            continue;
        }
        const viewLight_t *vLight =
            (ld->viewCount == tr.viewCount && ld->viewLight && ld->viewLight->lightDef == ld)
                ? ld->viewLight
                : nullptr;
        if (!vLight &&
            ((ld->references == nullptr && ld->areaNum < 0) ||
             !SpectrumLightTouchesConnectedArea(vd, ld)))
        {
            continue;
        }

        const idMaterial *lightShader = vLight ? vLight->lightShader : ld->lightShader;
        const float *regs = vLight ? vLight->shaderRegisters : lightShader->ConstantRegisters();
        if (!regs)
        {
            const int numRegs = lightShader->GetNumRegisters();
            if (numRegs > 0)
            {
                float *evalRegs = stackRegs;
                if (numRegs > static_cast<int>(sizeof(stackRegs) / sizeof(stackRegs[0])))
                {
                    heapRegs.resize(static_cast<size_t>(numRegs));
                    evalRegs = heapRegs.data();
                }
                lightShader->EvaluateRegisters(evalRegs, parms.shaderParms, vd, parms.referenceSound);
                regs = evalRegs;
            }
        }

        float rgb[3] = { 0.0f, 0.0f, 0.0f };
        if (regs && lightShader->GetNumStages() > 0)
        {
            bool anyStage = false;
            for (int s = 0; s < lightShader->GetNumStages(); ++s)
            {
                const shaderStage_t *st = lightShader->GetStage(s);
                if (!st || !regs[st->conditionRegister])
                {
                    continue;
                }
                const float sr = regs[st->color.registers[0]];
                const float sg = regs[st->color.registers[1]];
                const float sb = regs[st->color.registers[2]];
                if (!std::isfinite(sr) || !std::isfinite(sg) || !std::isfinite(sb))
                {
                    continue;
                }
                rgb[0] = std::max(rgb[0], std::max(0.0f, sr));
                rgb[1] = std::max(rgb[1], std::max(0.0f, sg));
                rgb[2] = std::max(rgb[2], std::max(0.0f, sb));
                anyStage = true;
            }
            if (!anyStage)
            {
                rgb[0] = std::max(0.0f, parms.shaderParms[SHADERPARM_RED]);
                rgb[1] = std::max(0.0f, parms.shaderParms[SHADERPARM_GREEN]);
                rgb[2] = std::max(0.0f, parms.shaderParms[SHADERPARM_BLUE]);
            }
        }
        else
        {
            rgb[0] = std::max(0.0f, parms.shaderParms[SHADERPARM_RED]);
            rgb[1] = std::max(0.0f, parms.shaderParms[SHADERPARM_GREEN]);
            rgb[2] = std::max(0.0f, parms.shaderParms[SHADERPARM_BLUE]);
        }

        if ((rgb[0] + rgb[1] + rgb[2]) <= 1e-3f)
        {
            continue;
        }

        D3ActiveSpectrumLight sl{};
        sl.spectrum = lightShader->Spectrum();
        sl.color[0] = rgb[0];
        sl.color[1] = rgb[1];
        sl.color[2] = rgb[2];

        const idBounds *frBounds = (ld->frustumTris && !ld->frustumTris->bounds.IsCleared())
                                       ? &ld->frustumTris->bounds
                                       : nullptr;
        if (parms.pointLight)
        {
            const idVec3 &org = vLight ? vLight->globalLightOrigin : ld->globalLightOrigin;
            sl.origin[0] = org.x;
            sl.origin[1] = org.y;
            sl.origin[2] = org.z;
            for (int r = 0; r < 3; ++r)
            {
                for (int c = 0; c < 3; ++c)
                {
                    sl.axis[r][c] = parms.axis[r][c];
                }
            }
            sl.radius[0] = std::max(16.0f, std::fabs(parms.lightRadius.x));
            sl.radius[1] = std::max(16.0f, std::fabs(parms.lightRadius.y));
            sl.radius[2] = std::max(16.0f, std::fabs(parms.lightRadius.z));
            if (frBounds)
            {
                for (int a = 0; a < 3; ++a)
                {
                    sl.boundsMin[a] = (*frBounds)[0][a];
                    sl.boundsMax[a] = (*frBounds)[1][a];
                }
            }
            else
            {
                const float maxR = std::max({ sl.radius[0], sl.radius[1], sl.radius[2] });
                for (int a = 0; a < 3; ++a)
                {
                    sl.boundsMin[a] = sl.origin[a] - maxR;
                    sl.boundsMax[a] = sl.origin[a] + maxR;
                }
            }
        }
        else if (frBounds)
        {
            const idVec3 center = frBounds->GetCenter();
            const idVec3 ext = ((*frBounds)[1] - (*frBounds)[0]) * 0.5f;
            sl.origin[0] = center.x;
            sl.origin[1] = center.y;
            sl.origin[2] = center.z;
            sl.radius[0] = std::max(16.0f, ext.x);
            sl.radius[1] = std::max(16.0f, ext.y);
            sl.radius[2] = std::max(16.0f, ext.z);
            for (int a = 0; a < 3; ++a)
            {
                sl.boundsMin[a] = (*frBounds)[0][a];
                sl.boundsMax[a] = (*frBounds)[1][a];
            }
        }
        else
        {
            continue;
        }
        outLights.push_back(sl);
    }
}

void ComputeDrawSurfWorldAabb(const drawSurf_t *ds, float outMin[3], float outMax[3])
{
    outMin[0] = outMin[1] = outMin[2] = 1e30f;
    outMax[0] = outMax[1] = outMax[2] = -1e30f;
    const float *mm = ds->space->modelMatrix;
    const idBounds &b = ds->geo->bounds;
    if (!b.IsCleared())
    {
        for (int mask = 0; mask < 8; ++mask)
        {
            const float lx = b[(mask & 1) ? 1 : 0].x;
            const float ly = b[(mask & 2) ? 1 : 0].y;
            const float lz = b[(mask & 4) ? 1 : 0].z;
            const float wx = mm[0] * lx + mm[4] * ly + mm[8] * lz + mm[12];
            const float wy = mm[1] * lx + mm[5] * ly + mm[9] * lz + mm[13];
            const float wz = mm[2] * lx + mm[6] * ly + mm[10] * lz + mm[14];
            outMin[0] = std::min(outMin[0], wx);
            outMin[1] = std::min(outMin[1], wy);
            outMin[2] = std::min(outMin[2], wz);
            outMax[0] = std::max(outMax[0], wx);
            outMax[1] = std::max(outMax[1], wy);
            outMax[2] = std::max(outMax[2], wz);
        }
        return;
    }

    const idDrawVert *verts = ds->geo->verts;
    if (!verts && ds->geo->ambientCache)
    {
        verts = static_cast<const idDrawVert *>(vertexCache.Position(ds->geo->ambientCache));
    }
    if (!verts)
    {
        return;
    }
    for (int i = 0; i < ds->geo->numVerts; ++i)
    {
        const idVec3 &xyz = verts[i].xyz;
        const float wx = mm[0] * xyz.x + mm[4] * xyz.y + mm[8] * xyz.z + mm[12];
        const float wy = mm[1] * xyz.x + mm[5] * xyz.y + mm[9] * xyz.z + mm[13];
        const float wz = mm[2] * xyz.x + mm[6] * xyz.y + mm[10] * xyz.z + mm[14];
        outMin[0] = std::min(outMin[0], wx);
        outMin[1] = std::min(outMin[1], wy);
        outMin[2] = std::min(outMin[2], wz);
        outMax[0] = std::max(outMax[0], wx);
        outMax[1] = std::max(outMax[1], wy);
        outMax[2] = std::max(outMax[2], wz);
    }
}

bool SurfaceOverlapsSpectrumLight(const drawSurf_t *ds,
                                  const std::vector<D3ActiveSpectrumLight> &lights,
                                  int surfSpectrum)
{
    if (lights.empty() || !ds || !ds->geo || !ds->space)
    {
        return false;
    }
    float sMin[3]{};
    float sMax[3]{};
    ComputeDrawSurfWorldAabb(ds, sMin, sMax);
    if (sMin[0] > sMax[0])
    {
        return false;
    }
    for (const D3ActiveSpectrumLight &sl : lights)
    {
        if (sl.spectrum == surfSpectrum &&
            D3BoundsOverlap(sMin, sMax, sl.boundsMin, sl.boundsMax))
        {
            return true;
        }
    }
    return false;
}

void UpdateSmokeWindSettings(QrInstance inst)
{
    if (!inst)
    {
        return;
    }
    QrFloat3D parsed = { { 0.45f, 0.2f, 0.87f } };
    float x = 0.45f;
    float y = 0.2f;
    float z = 0.87f;
    if (std::sscanf(r_qraySmokeWindDir.GetString(), "%f %f %f", &x, &y, &z) == 3 &&
        std::isfinite(x) && std::isfinite(y) && std::isfinite(z))
    {
        parsed.data[0] = x;
        parsed.data[1] = y;
        parsed.data[2] = z;
    }
    if (g_smokeWindInstance != inst ||
        g_smokeWindDir.data[0] != parsed.data[0] ||
        g_smokeWindDir.data[1] != parsed.data[1] ||
        g_smokeWindDir.data[2] != parsed.data[2])
    {
        if (qrSetSmokeWindDirection(inst, &parsed) == QR_SUCCESS)
        {
            g_smokeWindInstance = inst;
            g_smokeWindDir = parsed;
        }
    }
}

bool UploadVolumetricSmokeStage(QrInstance inst, const viewDef_t *vd,
                                const shaderStage_t *pStage, const float stageColor[4],
                                const idDrawVert *srcVerts,
                                const std::vector<std::array<float, 3>> &worldPts,
                                const std::vector<uint32_t> &indices, int nVerts,
                                float colorScale)
{
    if (!inst || !vd || !pStage || !srcVerts || nVerts < 4 || (nVerts % 4) != 0 ||
        indices.empty() || (indices.size() % 6) != 0)
    {
        return false;
    }
    const size_t quadCount = static_cast<size_t>(nVerts / 4);
    if (indices.size() / 6 != quadCount)
    {
        return false;
    }
    for (size_t q = 0; q < quadCount; ++q)
    {
        const uint32_t b = static_cast<uint32_t>(q * 4);
        const uint32_t *idx = indices.data() + q * 6;
        if (idx[0] != b || idx[1] != b + 2 || idx[2] != b + 3 ||
            idx[3] != b || idx[4] != b + 3 || idx[5] != b + 1)
        {
            return false;
        }
    }

    struct SmokePuff
    {
        float centerMeters[3];
        float sizeMeters;
        uint32_t packedColor;
        float alpha;
        uint32_t cluster;
        float distanceSq;
    };
    std::vector<SmokePuff> puffs;
    puffs.reserve(quadCount);
    const float *vieworg = &vd->renderView.vieworg.x;

    for (size_t q = 0; q < quadCount; ++q)
    {
        const int base = static_cast<int>(q * 4);
        const auto &w0 = worldPts[static_cast<size_t>(base + 0)];
        const auto &w1 = worldPts[static_cast<size_t>(base + 1)];
        const auto &w2 = worldPts[static_cast<size_t>(base + 2)];
        const auto &w3 = worldPts[static_cast<size_t>(base + 3)];
        float cx = 0.25f * (w0[0] + w1[0] + w2[0] + w3[0]);
        float cy = 0.25f * (w0[1] + w1[1] + w2[1] + w3[1]);
        float cz = 0.25f * (w0[2] + w1[2] + w2[2] + w3[2]);

        const float dxw = w1[0] - w0[0];
        const float dyw = w1[1] - w0[1];
        const float dzw = w1[2] - w0[2];
        const float dxh = w2[0] - w0[0];
        const float dyh = w2[1] - w0[1];
        const float dzh = w2[2] - w0[2];
        const float halfWidthUnits = 0.5f * std::sqrt(dxw * dxw + dyw * dyw + dzw * dzw);
        const float halfHeightUnits = 0.5f * std::sqrt(dxh * dxh + dyh * dyh + dzh * dzh);
        const float sizeMeters =
            EditorMetersLength(0.5f * (halfWidthUnits + halfHeightUnits));
        if (!std::isfinite(sizeMeters) || sizeMeters <= 0.01f)
        {
            continue;
        }

        const idDrawVert &sv = srcVerts[base];
        float vr = 1.0f;
        float vg = 1.0f;
        float vb = 1.0f;
        float va = 1.0f;
        if (pStage->vertexColor == SVC_MODULATE)
        {
            vr = sv.color[0] / 255.0f;
            vg = sv.color[1] / 255.0f;
            vb = sv.color[2] / 255.0f;
            va = sv.color[3] / 255.0f;
        }
        else if (pStage->vertexColor == SVC_INVERSE_MODULATE)
        {
            vr = 1.0f - (sv.color[0] / 255.0f);
            vg = 1.0f - (sv.color[1] / 255.0f);
            vb = 1.0f - (sv.color[2] / 255.0f);
            va = sv.color[3] / 255.0f;
        }
        const float scale = 2.5f * std::max(0.0f, colorScale);
        const float cr = stageColor[0] * vr * scale;
        const float cg = stageColor[1] * vg * scale;
        const float cb = stageColor[2] * vb * scale;
        const float ca = std::clamp(stageColor[3] * va, 0.0f, 1.0f);
        if (ca <= 0.003f || (cr + cg + cb) <= 1e-5f)
        {
            continue;
        }

        SmokePuff puff{};
        puff.centerMeters[0] = EditorMetersLength(cx);
        puff.centerMeters[1] = EditorMetersLength(cy);
        puff.centerMeters[2] = EditorMetersLength(cz);
        puff.sizeMeters = sizeMeters;
        puff.packedColor = PackRgba8Fx(cr, cg, cb, 1.0f);
        puff.alpha = std::clamp(ca * 0.70f, 0.0f, 1.0f);
        const float centerUnits[3] = { cx, cy, cz };
        const uint32_t cluster =
            ResolveEditorLightCluster(QrayScene_GetRuntime().scene, centerUnits);
        puff.cluster = cluster;
        const float ddx = cx - vieworg[0];
        const float ddy = cy - vieworg[1];
        const float ddz = cz - vieworg[2];
        puff.distanceSq = ddx * ddx + ddy * ddy + ddz * ddz;
        puffs.push_back(puff);
    }

    if (puffs.empty())
    {
        return false;
    }

    constexpr size_t kMaxSmokePuffsPerUpload = 1024u;
    if (puffs.size() > kMaxSmokePuffsPerUpload)
    {
        std::sort(puffs.begin(), puffs.end(), [](const SmokePuff &a, const SmokePuff &b) {
            return a.distanceSq < b.distanceSq;
        });
        puffs.resize(kMaxSmokePuffsPerUpload);
    }
    std::sort(puffs.begin(), puffs.end(), [](const SmokePuff &a, const SmokePuff &b) {
        return a.distanceSq > b.distanceSq;
    });

    static const float kCorners[6][2] = {
        { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f },
        { -1.0f, -1.0f }, { 1.0f, 1.0f },  { -1.0f, 1.0f },
    };
    static std::vector<QrVertex> smokeVerts;
    smokeVerts.clear();
    smokeVerts.reserve(puffs.size() * 6u);
    const float density = 1.5f;
    for (const SmokePuff &puff : puffs)
    {
        for (int c = 0; c < 6; ++c)
        {
            QrVertex v{};
            v.position[0] = puff.centerMeters[0];
            v.position[1] = puff.centerMeters[1];
            v.position[2] = puff.centerMeters[2];
            v.packedColor = puff.packedColor;
            v.texCoord[0] = kCorners[c][0];
            v.texCoord[1] = kCorners[c][1];
            v.normal[0] = 0.0f;
            v.normal[1] = puff.sizeMeters;
            v.normal[2] = 0.0f;
            v.texCoordLayer1[0] = puff.alpha;
            v.texCoordLayer1[1] = density;
            v.cluster = puff.cluster;
            smokeVerts.push_back(v);
        }
    }

    QrRasterizedGeometryUploadInfo uploadInfo{};
    uploadInfo.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_DEFAULT;
    uploadInfo.vertexCount = static_cast<uint32_t>(smokeVerts.size());
    uploadInfo.pVertices = smokeVerts.data();
    uploadInfo.indexCount = 0;
    uploadInfo.pIndices = nullptr;
    uploadInfo.transform.matrix[0][0] = 1.0f;
    uploadInfo.transform.matrix[1][1] = 1.0f;
    uploadInfo.transform.matrix[2][2] = 1.0f;
    uploadInfo.color = { { 1.0f, 1.0f, 1.0f, 1.0f } };
    uploadInfo.texCoordScale[0] = 1.0f;
    uploadInfo.texCoordScale[1] = 1.0f;
    uploadInfo.material = QR_NO_MATERIAL;
    uploadInfo.blendFuncSrc = QR_BLEND_FACTOR_ONE;
    uploadInfo.blendFuncDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    uploadInfo.pipelineState = QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST |
                               QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE |
                               QR_RASTERIZED_GEOMETRY_STATE_SMOKE;
    uploadInfo.smokeNoise.data[0] = 2.0f;
    uploadInfo.smokeNoise.data[1] = 4.0f;
    uploadInfo.smokeNoise.data[2] = 4.0f;
    uploadInfo.smokeNoise.data[3] = std::max(0.0f, r_qraySmokeWindSpeed.GetFloat());
    uploadInfo.smokeLook.data[0] = 1.0f;
    uploadInfo.smokeLook.data[1] = 0.25f;
    uploadInfo.smokeLook.data[2] = 2.0f;
    uploadInfo.smokeLook.data[3] = 1.0f;
    return qrUploadRasterizedGeometry(inst, &uploadInfo, nullptr, nullptr) == QR_SUCCESS;
}

bool UploadEffectDrawSurf(QrInstance inst, const viewDef_t *vd, const drawSurf_t *ds,
                          const std::string &normName, bool isDecal, bool isGuiSurface,
                          bool isEffectSprite, float biasUnits, float colorScale = 1.0f,
                          bool useAuthoredScreenEmission = false, float authoredEmissiveScale = 1.0f,
                          bool isSpectrumDecal = false,
                          const std::vector<D3ActiveSpectrumLight> *spectrumLights = nullptr,
                          int surfSpectrum = 0)
{
    if (!inst || !vd || !ds || !ds->geo || !ds->material || !ds->space)
    {
        return false;
    }
    if (!isGuiSurface && colorScale <= 1e-4f)
    {
        return false;
    }
    const srfTriangles_t *tri = ds->geo;
    const idMaterial *mat = ds->material;
    if (tri->numVerts <= 0 || tri->numIndexes < 3 || !tri->indexes)
    {
        return false;
    }

    const idDrawVert *srcVerts = tri->verts;
    if (!srcVerts && tri->ambientCache)
    {
        srcVerts = static_cast<const idDrawVert *>(vertexCache.Position(tri->ambientCache));
    }
    if (!srcVerts)
    {
        return false;
    }

    const float *regs = ds->shaderRegisters;
    if (!regs)
    {
        return false;
    }

    const float *mm = ds->space->modelMatrix;
    const float *vieworg = &vd->renderView.vieworg.x;
    const int nVerts = tri->numVerts;
    const int nIndices = tri->numIndexes;
    const cullType_t cullType = mat->GetCullType();
    const bool applyFaceCull =
        (cullType != CT_TWO_SIDED) &&
        (isGuiSurface ||
         (!isDecal && !isEffectSprite && !isSpectrumDecal && ds->space->entityDef != nullptr &&
          mat->Deform() == DFRM_NONE));

    // Precompute Doom 3 world coordinates once in meters (with anti-Z-fight camera push if requested).
    static std::vector<std::array<float, 3>> worldPts;
    worldPts.resize(static_cast<size_t>(nVerts));
    for (int v = 0; v < nVerts; ++v)
    {
        const idVec3 &xyz = srcVerts[v].xyz;
        float wx = mm[0] * xyz.x + mm[4] * xyz.y + mm[8] * xyz.z + mm[12];
        float wy = mm[1] * xyz.x + mm[5] * xyz.y + mm[9] * xyz.z + mm[13];
        float wz = mm[2] * xyz.x + mm[6] * xyz.y + mm[10] * xyz.z + mm[14];
        if (biasUnits > 0.0f)
        {
            const float dx = vieworg[0] - wx;
            const float dy = vieworg[1] - wy;
            const float dz = vieworg[2] - wz;
            const float lenSq = dx * dx + dy * dy + dz * dz;
            if (lenSq > 1e-6f)
            {
                const float inv = biasUnits / std::sqrt(lenSq);
                wx += dx * inv;
                wy += dy * inv;
                wz += dz * inv;
            }
        }
        worldPts[static_cast<size_t>(v)] = { wx, wy, wz };
    }

    g_fxIndices.clear();
    g_fxIndices.reserve(static_cast<size_t>(nIndices));
    for (int k = 0; k + 2 < nIndices; k += 3)
    {
        const uint32_t i0 = static_cast<uint32_t>(tri->indexes[k + 0]);
        const uint32_t i1 = static_cast<uint32_t>(tri->indexes[k + 1]);
        const uint32_t i2 = static_cast<uint32_t>(tri->indexes[k + 2]);
        if (i0 >= static_cast<uint32_t>(nVerts) ||
            i1 >= static_cast<uint32_t>(nVerts) ||
            i2 >= static_cast<uint32_t>(nVerts))
        {
            continue;
        }
        if (applyFaceCull)
        {
            const auto &p0 = worldPts[i0];
            const auto &p1 = worldPts[i1];
            const auto &p2 = worldPts[i2];
            const float e1[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
            const float e2[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
            const float fn[3] = {
                e1[1] * e2[2] - e1[2] * e2[1],
                e1[2] * e2[0] - e1[0] * e2[2],
                e1[0] * e2[1] - e1[1] * e2[0],
            };
            const float toCam[3] = { vieworg[0] - p0[0], vieworg[1] - p0[1], vieworg[2] - p0[2] };
            const float facing = fn[0] * toCam[0] + fn[1] * toCam[1] + fn[2] * toCam[2];
            if ((cullType == CT_FRONT_SIDED && facing <= 0.0f) ||
                (cullType == CT_BACK_SIDED && facing >= 0.0f))
            {
                continue;
            }
        }
        g_fxIndices.push_back(i0);
        g_fxIndices.push_back(i1);
        g_fxIndices.push_back(i2);
    }

    if (g_fxIndices.size() < 3u)
    {
        return false;
    }

    bool anyStageUploaded = false;
    bool hasMaskAlpha = false;
    float maskAlpha = 1.0f;
    const int nStages = mat->GetNumStages();
    for (int s = 0; s < nStages; ++s)
    {
        const shaderStage_t *pStage = mat->GetStage(s);
        const bool isTranslucentDiffuse =
            !isGuiSurface && (mat->Coverage() == MC_TRANSLUCENT || isSpectrumDecal) &&
            pStage != nullptr && pStage->lighting == SL_DIFFUSE;
        if (!pStage || (pStage->lighting != SL_AMBIENT && !isTranslucentDiffuse) ||
            pStage->newStage != nullptr)
        {
            continue;
        }
        if (regs[pStage->conditionRegister] == 0.0f)
        {
            continue;
        }
        const int blendBits = pStage->drawStateBits & (GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS);
        if (!isTranslucentDiffuse && blendBits == (GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE))
        {
            continue;
        }

        float stageColor[4] = {
            regs[pStage->color.registers[0]],
            regs[pStage->color.registers[1]],
            regs[pStage->color.registers[2]],
            regs[pStage->color.registers[3]],
        };
        if ((pStage->drawStateBits & GLS_COLORMASK) == GLS_COLORMASK)
        {
            hasMaskAlpha = true;
            maskAlpha = std::clamp(std::isfinite(stageColor[3]) ? stageColor[3] : 1.0f, 0.0f, 1.0f);
            continue;
        }
        if (pStage->texture.texgen == TG_REFLECT_CUBE ||
            pStage->texture.texgen == TG_DIFFUSE_CUBE ||
            pStage->texture.texgen == TG_SKYBOX_CUBE ||
            pStage->texture.texgen == TG_WOBBLESKY_CUBE)
        {
            continue;
        }
        if (!pStage->texture.cinematic && pStage->texture.image != nullptr)
        {
            const idImage *imgCheck = pStage->texture.image;
            if (imgCheck->type == TT_CUBIC ||
                imgCheck == globalImages->scratchImage ||
                imgCheck == globalImages->scratchImage2 ||
                imgCheck == globalImages->currentRenderImage ||
                imgCheck == globalImages->currentDepthImage)
            {
                continue;
            }
        }

        const int srcBits = pStage->drawStateBits & GLS_SRCBLEND_BITS;
        const int dstBits = pStage->drawStateBits & GLS_DSTBLEND_BITS;
        const bool usesDstAlpha =
            srcBits == GLS_SRCBLEND_DST_ALPHA ||
            srcBits == GLS_SRCBLEND_ONE_MINUS_DST_ALPHA ||
            dstBits == GLS_DSTBLEND_DST_ALPHA ||
            dstBits == GLS_DSTBLEND_ONE_MINUS_DST_ALPHA;
        if (usesDstAlpha && hasMaskAlpha)
        {
            stageColor[3] = std::min(stageColor[3], maskAlpha);
        }

        QrBlendFactor srcBlend = MapSrcBlendFx(pStage->drawStateBits);
        QrBlendFactor dstBlend = MapDstBlendFx(pStage->drawStateBits);
        if (isSpectrumDecal)
        {
            srcBlend = QR_BLEND_FACTOR_ONE;
            dstBlend = QR_BLEND_FACTOR_ONE;
        }
        else if (isTranslucentDiffuse)
        {
            srcBlend = QR_BLEND_FACTOR_SRC_ALPHA;
            dstBlend = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
        if (blendBits == (GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE) &&
            stageColor[0] <= 0.0f && stageColor[1] <= 0.0f && stageColor[2] <= 0.0f)
        {
            continue;
        }
        if (srcBlend == QR_BLEND_FACTOR_SRC_ALPHA &&
            (dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA || dstBlend == QR_BLEND_FACTOR_ONE) &&
            stageColor[3] <= 0.0f)
        {
            continue;
        }
        const bool isDarkenBlend =
            (srcBlend == QR_BLEND_FACTOR_ZERO && dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR) ||
            (srcBlend == QR_BLEND_FACTOR_DST_COLOR && dstBlend == QR_BLEND_FACTOR_ZERO);
        const bool isAdditiveBlend = (dstBlend == QR_BLEND_FACTOR_ONE &&
                                      (srcBlend == QR_BLEND_FACTOR_ONE ||
                                       srcBlend == QR_BLEND_FACTOR_SRC_ALPHA ||
                                       srcBlend == QR_BLEND_FACTOR_SRC_COLOR));
        const bool stageAlphaTested = (pStage->hasAlphaTest && !pStage->ignoreAlphaTest);

        QrMaterial qrMat = QR_NO_MATERIAL;
        bool useStageScreenEmission = false;
        if (pStage->texture.cinematic != nullptr)
        {
            if (r_skipDynamicTextures.GetBool())
            {
                qrMat = QrayBackend_EnsureImageMaterial(globalImages->defaultImage);
            }
            else
            {
                const int cinMs =
                    static_cast<int>(1000.0f * (vd->floatTime + vd->renderView.shaderParms[11]));
                const cinData_t cin = pStage->texture.cinematic->ImageForTime(cinMs);
                if (cin.image && cin.imageWidth > 0 && cin.imageHeight > 0)
                {
                    qrMat = EnsureCinematicMaterial(inst, pStage->texture.cinematic,
                                                    cin.image, cin.imageWidth, cin.imageHeight);
                }
                else
                {
                    qrMat = QrayBackend_EnsureImageMaterial(globalImages->blackImage);
                }
            }
        }
        else if (idImage *img = pStage->texture.image)
        {
            if (isSpectrumDecal)
            {
                srcBlend = QR_BLEND_FACTOR_ONE;
                dstBlend = QR_BLEND_FACTOR_ONE;
                useStageScreenEmission = false;
                qrMat = EnsureCleanAdditiveMaterial(inst, img);
            }
            else
            {
                const bool hasAlpha = isDarkenBlend ? true : ImageHasTransparentAlpha(img);
                const bool isEnvMap = (pStage->texture.texgen == TG_REFLECT_CUBE) ||
                                      ContainsLower(ToLowerAsciiFx(img->imgName.c_str()), "env");
                const bool isOpaqueAlphaDecal =
                    isDecal && !isGuiSurface && !stageAlphaTested && !isDarkenBlend &&
                    !isAdditiveBlend &&
                    ((srcBlend == QR_BLEND_FACTOR_SRC_ALPHA &&
                      dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) ||
                     (srcBlend == QR_BLEND_FACTOR_ONE && dstBlend == QR_BLEND_FACTOR_ZERO));
                const bool useLumaAlpha =
                    !hasAlpha && !stageAlphaTested && !isEnvMap &&
                    (isTranslucentDiffuse || isOpaqueAlphaDecal);
                if (useLumaAlpha)
                {
                    const float colorPeak = std::max({ stageColor[0], stageColor[1], stageColor[2], 0.0f });
                    if (colorPeak <= 0.0f)
                    {
                        continue;
                    }
                    stageColor[3] *= std::clamp(colorPeak, 0.0f, 1.0f);
                    srcBlend = QR_BLEND_FACTOR_ONE;
                    dstBlend = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    qrMat = EnsureLumaAlphaMaterial(inst, img);
                }
                else
                {
                    if (!isDarkenBlend && !hasAlpha && isEffectSprite && !isEnvMap)
                    {
                        srcBlend = QR_BLEND_FACTOR_ONE;
                        dstBlend = QR_BLEND_FACTOR_ONE;
                    }
                    useStageScreenEmission = useAuthoredScreenEmission && !isGuiSurface && !isDecal &&
                                             isAdditiveBlend && !isEnvMap && !isDarkenBlend;
                    const bool useCleanAdditive =
                        !isDarkenBlend && !isEnvMap && isEffectSprite &&
                        (isAdditiveBlend || !hasAlpha);
                    qrMat = useStageScreenEmission
                                ? EnsureScreenEmissiveAdditiveMaterial(inst, img)
                                : (useCleanAdditive ? EnsureCleanAdditiveMaterial(inst, img)
                                                    : QrayBackend_EnsureImageMaterial(img));
                }
            }
        }

        if (qrMat == QR_NULL_HANDLE || qrMat == QR_NO_MATERIAL)
        {
            continue;
        }

        float texMat[16]{};
        if (pStage->texture.hasMatrix)
        {
            RB_GetShaderTextureMatrix(regs, &pStage->texture, texMat);
        }

        const bool isSmokeSprite =
            !isGuiSurface && !isDecal && !isAdditiveBlend &&
            srcBlend == QR_BLEND_FACTOR_SRC_ALPHA &&
            dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA &&
            (IsSmokeMaterial(normName) || ContainsLower(normName, "poof"));
        if (r_qrayVolumetricSmoke.GetBool() && isSmokeSprite &&
            UploadVolumetricSmokeStage(inst, vd, pStage, stageColor, srcVerts, worldPts,
                                       g_fxIndices, nVerts, colorScale))
        {
            anyStageUploaded = true;
            ++g_lastUploadedEffects;
            continue;
        }
        const bool isParticleSprite = !isGuiSurface && !isDecal && isEffectSprite;
        const bool isSelfLitSpark = isParticleSprite &&
                                    (dstBlend == QR_BLEND_FACTOR_ONE);

        g_fxVerts.resize(static_cast<size_t>(nVerts));
        float maxSpecContribution = isSpectrumDecal ? 0.0f : 1.0f;
        for (int v = 0; v < nVerts; ++v)
        {
            const idDrawVert &sv = srcVerts[v];
            const auto &wp = worldPts[static_cast<size_t>(v)];
            QrVertex &qv = g_fxVerts[static_cast<size_t>(v)];
            std::memset(&qv, 0, sizeof(qv));

            qv.position[0] = EditorMetersLength(wp[0]);
            qv.position[1] = EditorMetersLength(wp[1]);
            qv.position[2] = EditorMetersLength(wp[2]);
            qv.normal[2] = 1.0f;

            float u = sv.st.x;
            float w = sv.st.y;
            if (pStage->texture.hasMatrix)
            {
                const float nu = texMat[0] * u + texMat[4] * w + texMat[12];
                const float nw = texMat[1] * u + texMat[5] * w + texMat[13];
                u = nu;
                w = nw;
            }
            qv.texCoord[0] = u;
            qv.texCoord[1] = w;

            float vr = 1.0f;
            float vg = 1.0f;
            float vb = 1.0f;
            float va = 1.0f;
            if (pStage->vertexColor == SVC_MODULATE)
            {
                vr = sv.color[0] / 255.0f;
                vg = sv.color[1] / 255.0f;
                vb = sv.color[2] / 255.0f;
                va = sv.color[3] / 255.0f;
            }
            else if (pStage->vertexColor == SVC_INVERSE_MODULATE)
            {
                vr = 1.0f - (sv.color[0] / 255.0f);
                vg = 1.0f - (sv.color[1] / 255.0f);
                vb = 1.0f - (sv.color[2] / 255.0f);
                va = sv.color[3] / 255.0f;
            }

            float cr = stageColor[0] * vr;
            float cg = stageColor[1] * vg;
            float cb = stageColor[2] * vb;
            const float ca = stageColor[3] * va;
            if (isSpectrumDecal && spectrumLights != nullptr && surfSpectrum != 0)
            {
                float specRgb[3] = { 0.0f, 0.0f, 0.0f };
                for (const D3ActiveSpectrumLight &sl : *spectrumLights)
                {
                    if (sl.spectrum == surfSpectrum)
                    {
                        EvaluateD3SpectrumLightAtPoint(sl, wp.data(), specRgb);
                    }
                }
                cr *= std::clamp(specRgb[0], 0.0f, 2.0f);
                cg *= std::clamp(specRgb[1], 0.0f, 2.0f);
                cb *= std::clamp(specRgb[2], 0.0f, 2.0f);
                maxSpecContribution = std::max({ maxSpecContribution, cr, cg, cb });
            }

            qv.packedColor = PackRgba8Fx(cr, cg, cb, ca);
            qv.cluster = isSelfLitSpark ? 0xFFFFFFFFu : 0u;
        }
        if (isSpectrumDecal && maxSpecContribution <= 1e-4f)
        {
            continue;
        }

        QrRasterizedGeometryUploadInfo uploadInfo{};
        uploadInfo.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_DEFAULT;
        uploadInfo.vertexCount = static_cast<uint32_t>(g_fxVerts.size());
        uploadInfo.pVertices = g_fxVerts.data();
        uploadInfo.indexCount = static_cast<uint32_t>(g_fxIndices.size());
        uploadInfo.pIndices = g_fxIndices.data();
        uploadInfo.transform.matrix[0][0] = 1.0f;
        uploadInfo.transform.matrix[1][1] = 1.0f;
        uploadInfo.transform.matrix[2][2] = 1.0f;
        const float emissionMult = useStageScreenEmission
                                       ? (1.5f * std::max(0.0f, authoredEmissiveScale))
                                       : 1.0f;
        const float scale = (isGuiSurface ? 1.0f : std::max(0.0f, colorScale)) * emissionMult;
        if (isSmokeSprite)
        {
            uploadInfo.color = { { 2.5f * scale, 2.5f * scale, 2.5f * scale, 0.70f } };
        }
        else
        {
            uploadInfo.color = { { scale, scale, scale, 1.0f } };
        }
        uploadInfo.texCoordScale[0] = 1.0f;
        uploadInfo.texCoordScale[1] = 1.0f;
        uploadInfo.material = qrMat;
        uploadInfo.blendFuncSrc = srcBlend;
        uploadInfo.blendFuncDst = dstBlend;

        uploadInfo.pipelineState = QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST;
        if (pStage->hasAlphaTest && !pStage->ignoreAlphaTest)
        {
            uploadInfo.pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_ALPHA_TEST;
        }
        if (srcBlend != QR_BLEND_FACTOR_ONE || dstBlend != QR_BLEND_FACTOR_ZERO ||
            (pStage->hasAlphaTest && !pStage->ignoreAlphaTest))
        {
            uploadInfo.pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE;
        }
        if (isParticleSprite)
        {
            uploadInfo.pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE;
        }

        if (qrUploadRasterizedGeometry(inst, &uploadInfo, nullptr, nullptr) == QR_SUCCESS)
        {
            anyStageUploaded = true;
            ++g_lastUploadedEffects;
        }
    }

    return anyStageUploaded;
}

} // namespace

void QrayEffects_UploadView(const struct viewDef_s *vd)
{
    g_lastUploadedEffects = 0;
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !vd)
    {
        return;
    }

    if (g_fxInstance != inst)
    {
        g_cinematicMats.clear();
        g_cleanAdditiveMats.clear();
        g_screenEmissiveAdditiveMats.clear();
        g_lumaAlphaMats.clear();
        g_imageHasAlphaCache.clear();
        g_fxMaterialParamsCache.clear();
        g_fxInstance = inst;
        g_smokeWindInstance = nullptr;
    }
    UpdateSmokeWindSettings(inst);

    EditorAssetSource &assets = QrayScene_GetAssets();
    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(&assets);

    static std::vector<D3ActiveSpectrumLight> activeSpectrumLights;
    CollectActiveSpectrumLights(vd, activeSpectrumLights);

    struct FxDrawCandidate
    {
        int dsIndex = -1;
        float colorScale = 1.0f;
        bool useScreenEmission = false;
        float emissiveScale = 1.0f;
        bool isSpectrumDecal = false;
        int spectrum = 0;
    };
    std::vector<FxDrawCandidate> passDecals;
    std::vector<int> passGuisAndCinematics;
    std::vector<FxDrawCandidate> passParticlesAndFx;
    std::vector<QrDistortionPrimitive> distortions;

    for (int i = 0; i < vd->numDrawSurfs; ++i)
    {
        const drawSurf_t *ds = vd->drawSurfs[i];
        if (!ds || !ds->geo || !ds->material || !ds->space)
        {
            continue;
        }
        const idMaterial *mat = ds->material;
        if (!mat->IsDrawn() || mat->GetSort() == static_cast<float>(SS_SUBVIEW) ||
            mat->IsFogLight() || mat->IsBlendLight() || mat->Deform() == DFRM_EYEBALL)
        {
            continue;
        }

        const std::string normName = NormalizeD3MaterialName(mat->GetName());
        if (IsDoom3ToolNoDrawMaterialName(normName) || IsFakeBlobShadow(normName))
        {
            continue;
        }

        // Pass 2 candidates: 3D GUI quads emitted by tr_guisurf (entityDef == nullptr) or RoQ screens
        if (ds->space->entityDef == nullptr || HasCinematicStage(mat))
        {
            passGuisAndCinematics.push_back(i);
            continue;
        }

        // Skip base GUI host polygon (whose GUI content is already emitted into passGuisAndCinematics)
        if (mat->HasGui())
        {
            continue;
        }

        const D3MaterialDef *d3Def = matLib ? matLib->Find(normName) : nullptr;
        if (d3Def && d3Def->IsHelperNoDraw())
        {
            continue;
        }
        if (!r_qrayLegacyFlares.GetBool() &&
            (mat->Deform() == DFRM_FLARE || (d3Def && d3Def->IsFakeLightFlare())))
        {
            continue;
        }

        bool fxAuthored = false;
        const EditorMaterialParams fxParams = ResolveAuthoredFxMaterialParams(normName, &fxAuthored);
        if (!fxParams.enabled ||
            ((d3Def && d3Def->IsOverlayOnly()) && (fxParams.disabledStagesMask & 1u) != 0u))
        {
            continue;
        }
        const float fxColorScale = std::max(0.0f, fxParams.baseFactor);
        const bool fxScreenEmission =
            fxAuthored && fxParams.emissiveEnabled &&
            (!fxParams.emissiveTexture.empty() || fxParams.luma);
        const float fxEmissiveScale = std::max(0.0f, fxParams.emissiveFactor);

        // Spectrum-gated decals/surfaces ("invisible ink" pentagrams revealed only during spawn FX)
        const int surfSpectrum = mat->Spectrum();
        if (surfSpectrum != 0)
        {
            if (SurfaceOverlapsSpectrumLight(ds, activeSpectrumLights, surfSpectrum))
            {
                passDecals.push_back(
                    FxDrawCandidate{ i, fxColorScale, false, 0.0f, true, surfSpectrum });
            }
            continue;
        }

        // Pass 4 candidates: heat-haze / plasma shockwave distortions (never Doom 3 glass)
        if (!IsGlassExcludedFromDistortion(mat, d3Def, normName) &&
            IsHeatHazeOrDistortion(mat, normName))
        {
            if (distortions.size() < QR_MAX_DISTORTION_PRIMITIVES)
            {
                const idVec3 centerLocal = ds->geo->bounds.GetCenter();
                const float *mm = ds->space->modelMatrix;
                const float cx = mm[0] * centerLocal.x + mm[4] * centerLocal.y +
                                 mm[8] * centerLocal.z + mm[12];
                const float cy = mm[1] * centerLocal.x + mm[5] * centerLocal.y +
                                 mm[9] * centerLocal.z + mm[13];
                const float cz = mm[2] * centerLocal.x + mm[6] * centerLocal.y +
                                 mm[10] * centerLocal.z + mm[14];
                const float radiusU = std::max(8.0f, ds->geo->bounds.GetRadius());

                QrDistortionPrimitive prim{};
                prim.type = ContainsLower(normName, "shockwave")
                                ? QR_DISTORTION_TYPE_SHOCKWAVE
                                : QR_DISTORTION_TYPE_HEAT_HAZE;
                prim.position = { {
                    EditorMetersLength(cx),
                    EditorMetersLength(cy),
                    EditorMetersLength(cz),
                } };
                prim.axis = { { 0.0f, 0.0f, 1.0f } };
                prim.radius = EditorMetersLength(radiusU);
                prim.height = prim.radius * 1.5f;
                prim.strength = 0.6f;
                prim.frequency = 3.0f;
                prim.speed = 1.5f;
                prim.dispersion = 0.1f;
                prim.rimHighlight = 0.0f;
                prim.fade = 1.0f;
                prim.seed = static_cast<float>(i);
                distortions.push_back(prim);
            }
            continue;
        }

        const idRenderEntityLocal *entDef = ds->space->entityDef;
        const bool isStaticWorldEnt =
            (entDef->parms.hModel && entDef->parms.hModel->IsStaticWorldModel()) ||
            QrayScene_IsBakedStaticEntity(entDef);
        const bool isLiveDecal = IsLiveRuntimeDecalOnStaticWorld(ds);
        if (isStaticWorldEnt && !isLiveDecal)
        {
            // Static .proc walls, baked func_static props, and their static overlays are already handled by QrayScene.
            continue;
        }

        if (IsTracedOpaqueGlassWaterMirror(mat, d3Def, normName) && !isLiveDecal)
        {
            // Traced opaque / cutout / mirror / glass / water handled by QrayDynamics.
            continue;
        }

        const FxDrawCandidate cand{ i, fxColorScale, fxScreenEmission, fxEmissiveScale };
        if (isLiveDecal || IsDecalOrOverlayMaterial(mat, d3Def, normName))
        {
            passDecals.push_back(cand);
        }
        else
        {
            passParticlesAndFx.push_back(cand);
        }
    }

    // Strictly ordered submission:
    // Pass 1: Decals & monster overlays BEFORE particles/explosions/smoke
    for (const FxDrawCandidate &cand : passDecals)
    {
        if (g_lastUploadedEffects >= kMaxEffectDrawsPerFrame)
        {
            break;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        UploadEffectDrawSurf(inst, vd, ds, NormalizeD3MaterialName(ds->material->GetName()),
                             true, false, false, 0.10f, cand.colorScale,
                             cand.useScreenEmission, cand.emissiveScale,
                             cand.isSpectrumDecal, &activeSpectrumLights, cand.spectrum);
    }

    // Pass 2: 3D in-world GUI surfaces & RoQ screens (constant anti-Z-fight bias; painter's order preserved)
    constexpr float kGuiSurfaceBias = 0.06f;
    for (size_t gi = 0; gi < passGuisAndCinematics.size(); ++gi)
    {
        if (g_lastUploadedEffects >= kMaxEffectDrawsPerFrame)
        {
            break;
        }
        const drawSurf_t *ds = vd->drawSurfs[passGuisAndCinematics[gi]];
        UploadEffectDrawSurf(inst, vd, ds, NormalizeD3MaterialName(ds->material->GetName()),
                             false, true, false, kGuiSurfaceBias, 1.0f);
    }

    // Pass 3: Sprites, beams, particles, volumetric smoke, and translucent FX
    for (const FxDrawCandidate &cand : passParticlesAndFx)
    {
        if (g_lastUploadedEffects >= kMaxEffectDrawsPerFrame)
        {
            break;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        const std::string normName = NormalizeD3MaterialName(ds->material->GetName());
        const bool isSprite = IsParticleOrSpriteMaterial(ds, ds->material, normName);
        UploadEffectDrawSurf(inst, vd, ds, normName, false, false, isSprite, 0.0f,
                             cand.colorScale, cand.useScreenEmission, cand.emissiveScale);
    }

    // Pass 4: Distortions
    QrayScene_GetRuntime().UploadDistortions(inst, &distortions);
}

void QrayEffects_DestroyGpuResources(void)
{
    g_smokeWindInstance = nullptr;
    QrInstance activeInst = QrayBackend_GetInstance();
    if (g_fxInstance != nullptr && activeInst != nullptr && g_fxInstance == activeInst)
    {
        for (const auto &entry : g_cinematicMats)
        {
            if (entry.second != QR_NO_MATERIAL)
            {
                qrDestroyMaterial(g_fxInstance, entry.second);
            }
        }
        for (auto *mapPtr : { &g_cleanAdditiveMats, &g_screenEmissiveAdditiveMats, &g_lumaAlphaMats })
        {
            for (const auto &entry : *mapPtr)
            {
                if (entry.second != QR_NO_MATERIAL)
                {
                    qrDestroyMaterial(g_fxInstance, entry.second);
                }
            }
        }
    }
    g_cinematicMats.clear();
    g_cleanAdditiveMats.clear();
    g_screenEmissiveAdditiveMats.clear();
    g_lumaAlphaMats.clear();
    g_imageHasAlphaCache.clear();
    g_fxMaterialParamsCache.clear();
    g_fxInstance = nullptr;
}

uint32_t QrayEffects_GetLastUploadedEffects(void)
{
    return g_lastUploadedEffects;
}
