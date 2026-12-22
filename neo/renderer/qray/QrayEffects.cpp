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
#include "renderer/qray/D3Culling.h"
#include "renderer/qray/D3DynamicWinding.h"
#include "renderer/qray/D3ImageDecoder.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/D3RasterBatcher.h"
#include "renderer/qray/D3SpatialHelpers.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayEffects.h"
#include "renderer/qray/QrayGameplayFx.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayScene.h"

#if defined(__has_include)
#  if __has_include("renderer/qray/QrayDecals.h")
#    include "renderer/qray/QrayDecals.h"
#    define QRAY_EFFECTS_HAS_DECALS_HEADER 1
#  endif
#endif
#ifndef QRAY_EFFECTS_HAS_DECALS_HEADER
// Declared for the concurrent QrayDecals.h module; resolved at link time once present.
bool QrayDecals_IsManagedRasterDecal(const struct drawSurf_s *ds);
#endif

#include <EditorSceneRuntime.h>
#include <EditorSession.h>
#include <EditorSpatial.h>
#include <Scene.h>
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
idCVar r_qrayParticleLighting("r_qrayParticleLighting", "1", CVAR_RENDERER | CVAR_ARCHIVE,
                              "QuakeRay lit raster particle pipeline (0=off, 1=on)");
idCVar r_qrayGlassParticles("r_qrayGlassParticles", "1", CVAR_RENDERER | CVAR_ARCHIVE,
                            "QuakeRay behind-glass particle proxies (0=off, 1=on)");
idCVar r_qraySmokeMode("r_qraySmokeMode", "volumetric", CVAR_RENDERER | CVAR_ARCHIVE,
                       "QuakeRay smoke rendering mode: volumetric or legacy");
idCVar r_qraySmokeWind("r_qraySmokeWind", "0 0 0", CVAR_RENDERER | CVAR_ARCHIVE,
                       "QuakeRay smoke wind direction (x y z)");
idCVar r_qrayEffectCullDist("r_qrayEffectCullDist", "1200", CVAR_RENDERER | CVAR_ARCHIVE,
                            "360-degree radial cull distance in Doom 3 units for distant decals, particles, and distortions (0=disabled)");

namespace
{

constexpr uint32_t kMaxEffectDrawsPerFrame = 2400u;
constexpr uint32_t kMaxRawEffectSubmissionsPerFrame = 8192u;
uint32_t g_lastUploadedEffects = 0;
uint32_t g_lastUploadedSmokePuffs = 0;

QrInstance g_fxInstance = nullptr;
QrInstance g_smokeSettingsInstance = nullptr;
QrSmokeRenderMode g_lastSmokeMode = QR_SMOKE_RENDER_MODE_VOLUMETRIC;
QrFloat3D g_lastSmokeWind = { { 0.0f, 0.0f, 0.0f } };
bool g_smokeSettingsValid = false;
uint64_t g_levelEffectsFrameCounter = 0;
std::unordered_map<idCinematic *, QrMaterial> g_cinematicMats;
struct CinematicUploadCacheEntry
{
    const byte *lastPtr = nullptr;
    int lastW = 0;
    int lastH = 0;
    int lastBucket = -1;
};
std::unordered_map<idCinematic *, CinematicUploadCacheEntry> g_cinematicUploadCache;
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
std::unordered_map<const idRenderModel *, bool> g_fxModelIsPrtCache;
std::unordered_map<const idMaterial *, std::string> g_fxMatNormNameCache;

struct FxMatMeta
{
    std::string normName;
    const D3MaterialDef *d3Def = nullptr;
    bool rejectedEarly = false;
    bool hasGui = false;
    bool isHelperNoDraw = false;
    bool isFlareDeformOrFake = false;
    bool isDistortion = false;
    bool isShockwave = false;
    bool fxAllowed = true;
    float fxColorScale = 1.0f;
    bool fxScreenEmission = false;
    float fxEmissiveScale = 1.0f;
    bool hasCinematicStage = false;
    bool isTracedOpaqueGlassWaterMirror = false;
    bool isDecalOrOverlay = false;
    bool isSmoke = false;
    bool isParticleOrSpriteMat = false;
};

std::unordered_map<const idMaterial *, FxMatMeta> g_fxMatMetaCache;

const std::string &GetCachedNormalizedMatName(const idMaterial *mat)
{
    static const std::string kEmptyName;
    if (!mat)
    {
        return kEmptyName;
    }
    auto it = g_fxMatNormNameCache.find(mat);
    if (it != g_fxMatNormNameCache.end())
    {
        return it->second;
    }
    return g_fxMatNormNameCache.emplace(mat, NormalizeD3MaterialName(mat->GetName())).first->second;
}

bool IsFxParticleModel(const idRenderModel *model)
{
    if (!model)
    {
        return false;
    }
    const auto it = g_fxModelIsPrtCache.find(model);
    if (it != g_fxModelIsPrtCache.end())
    {
        return it->second;
    }
    const bool isPrt = (dynamic_cast<const idRenderModelPrt *>(model) != nullptr);
    g_fxModelIsPrtCache.emplace(model, isPrt);
    return isPrt;
}

struct FxMatMetaCacheEntry
{
    std::string normName;
    const D3MaterialDef *d3Def = nullptr;
    bool isToolOrBlob = false;
    bool hasCinematicStage = false;
    bool isHelperNoDraw = false;
    bool isFakeFlare = false;
    bool isDistortion = false;
    bool isTracedOpaqueGlassWaterMirror = false;
    bool isDecalOrOverlay = false;
};
const D3MaterialLibrary *g_fxMatMetaCacheLib = nullptr;
std::unordered_map<const idMaterial *, FxMatMetaCacheEntry> g_fxMatMetaCache;

D3RasterBatcher g_fxBatcher;
std::vector<std::array<float, 3>> g_fxWorldPts;
std::vector<QrVertex> g_fxVerts;
std::vector<uint32_t> g_fxIndices;

struct FxViewBasis
{
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float forward[3] = { 1.0f, 0.0f, 0.0f };
    float right[3] = { 0.0f, -1.0f, 0.0f };
    float up[3] = { 0.0f, 0.0f, 1.0f };
};

FxViewBasis BuildFxViewBasis(const viewDef_t *vd)
{
    const renderView_t &rv = vd->renderView;
    return FxViewBasis{
        { rv.vieworg.x, rv.vieworg.y, rv.vieworg.z },
        { rv.viewaxis[0].x, rv.viewaxis[0].y, rv.viewaxis[0].z },
        { -rv.viewaxis[1].x, -rv.viewaxis[1].y, -rv.viewaxis[1].z },
        { rv.viewaxis[2].x, rv.viewaxis[2].y, rv.viewaxis[2].z },
    };
}

void FlushEffectBatcher(QrInstance inst, D3RasterBatcher &batcher)
{
    if (!inst || batcher.GetActiveBatchCount() == 0u)
    {
        batcher.ResetPass();
        return;
    }

    QrRasterizedGeometryUploadInfo uploadInfo{};
    uploadInfo.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_DEFAULT;
    uploadInfo.transform.matrix[0][0] = 1.0f;
    uploadInfo.transform.matrix[1][1] = 1.0f;
    uploadInfo.transform.matrix[2][2] = 1.0f;
    uploadInfo.texCoordScale[0] = 1.0f;
    uploadInfo.texCoordScale[1] = 1.0f;

    batcher.Flush([&](const D3RasterBatch &batch) {
        if (g_lastUploadedEffects >= kMaxEffectDrawsPerFrame ||
            batch.vertices.empty() || batch.indices.size() < 3u)
        {
            return;
        }
        uploadInfo.vertexCount = static_cast<uint32_t>(batch.vertices.size());
        uploadInfo.pVertices = batch.vertices.data();
        uploadInfo.indexCount = static_cast<uint32_t>(batch.indices.size());
        uploadInfo.pIndices = batch.indices.data();
        uploadInfo.color = { { batch.color[0], batch.color[1], batch.color[2], batch.color[3] } };
        uploadInfo.material = batch.key.material;
        uploadInfo.blendFuncSrc = batch.key.blendFuncSrc;
        uploadInfo.blendFuncDst = batch.key.blendFuncDst;
        uploadInfo.pipelineState = batch.key.pipelineState;
        uploadInfo.smokeLook = batch.key.hasLitSmokeLook
                                   ? QrayEffects::LitParticleSmokeLook()
                                   : decltype(uploadInfo.smokeLook){};

        if (qrUploadRasterizedGeometry(inst, &uploadInfo, nullptr, nullptr) == QR_SUCCESS)
        {
            ++g_lastUploadedEffects;
        }
    });
}

const EditorMaterialParams *ResolveAuthoredFxMaterialParams(const std::string &normName,
                                                              bool *outAuthored)
{
    static const EditorMaterialParams kDefaultFxParams{};
    if (outAuthored)
    {
        *outAuthored = false;
    }
    if (normName.empty() || !QrayScene_HasLoadedWorld())
    {
        return &kDefaultFxParams;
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
        return &runtime.materials.At(static_cast<size_t>(idx));
    }
    if (const auto cached = g_fxMaterialParamsCache.find(normName);
        cached != g_fxMaterialParamsCache.end())
    {
        if (outAuthored)
        {
            *outAuthored = cached->second.authored;
        }
        return &cached->second.params;
    }
    CachedFxMaterialParams entry;
    if (doc && doc->Exists())
    {
        entry.authored = doc->ReadMaterial(normName, entry.params);
    }
    auto [insIt, inserted] = g_fxMaterialParamsCache.emplace(normName, std::move(entry));
    (void)inserted;
    if (outAuthored)
    {
        *outAuthored = insIt->second.authored;
    }
    return &insIt->second.params;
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
    uint8_t maxAlpha = 0u;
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
        if (px[3] > maxAlpha)
        {
            maxAlpha = px[3];
        }
    }

    // Bake texture alpha into RGB and set alpha to 255 so additive sprites match the
    // behind-glass proxy PARTICLE_BLEND_ADD_ALPHA (SRC_ALPHA / ONE) exactly and broken
    // all-zero-alpha 32-bit TGAs stay visible (matching Doom 3's SelectInternalFormat).
    for (size_t i = 0; i < nPix; ++i)
    {
        uint8_t *px = &cleaned[i * 4u];
        const uint8_t a = (maxAlpha == 0u) ? 255u : px[3];
        if (a != 255u)
        {
            px[0] = static_cast<uint8_t>((static_cast<unsigned>(px[0]) * a + 127u) / 255u);
            px[1] = static_cast<uint8_t>((static_cast<unsigned>(px[1]) * a + 127u) / 255u);
            px[2] = static_cast<uint8_t>((static_cast<unsigned>(px[2]) * a + 127u) / 255u);
        }
        px[3] = 255u;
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

QrMaterial EnsureCinematicMaterial(QrInstance inst, idCinematic *cinObj, const byte *rgba, int w,
                                   int h, int cinMs = -1)
{
    if (!inst || !cinObj || !rgba || w <= 0 || h <= 0)
    {
        return QR_NO_MATERIAL;
    }

    const QrExtent2D ext = { static_cast<uint32_t>(w), static_cast<uint32_t>(h) };
    const int frameBucket = (cinMs >= 0) ? (cinMs / 33) : -1;
    auto it = g_cinematicMats.find(cinObj);
    if (it != g_cinematicMats.end() && it->second != QR_NO_MATERIAL)
    {
        if (frameBucket >= 0)
        {
            const auto cit = g_cinematicUploadCache.find(cinObj);
            if (cit != g_cinematicUploadCache.end() && cit->second.lastPtr == rgba &&
                cit->second.lastW == w && cit->second.lastH == h &&
                cit->second.lastBucket == frameBucket)
            {
                return it->second;
            }
        }
        if (qrCanUpdateMaterialContents(inst, it->second, ext) == QR_SUCCESS)
        {
            QrMaterialUpdateInfo updateInfo{};
            updateInfo.target = it->second;
            updateInfo.textures.pDataAlbedoAlpha = rgba;
            if (qrUpdateMaterialContents(inst, &updateInfo) == QR_SUCCESS)
            {
                g_cinematicUploadCache[cinObj] = { rgba, w, h, frameBucket };
                return it->second;
            }
        }
        qrDestroyMaterial(inst, it->second);
        it->second = QR_NO_MATERIAL;
        g_cinematicUploadCache.erase(cinObj);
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
        g_cinematicUploadCache[cinObj] = { rgba, w, h, frameBucket };
        return mat;
    }
    return QR_NO_MATERIAL;
}

bool MatchesStaticModelSurfaceGeo(const idRenderEntityLocal *entDef, const srfTriangles_t *geo)
{
    if (!entDef || !geo)
    {
        return false;
    }
    auto matchModel = [geo](const idRenderModel *model) -> bool {
        if (!model)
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
    };
    return matchModel(entDef->parms.hModel) || matchModel(entDef->dynamicModel);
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
    return QrayEffects::IsFakeBlobShadowName(normName);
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

bool IsHeatHazeOrDistortion(const idMaterial *mat, const D3MaterialDef *d3Def,
                            const std::string &normName)
{
    if (d3Def && d3Def->IsCurrentRenderDistortionOnly())
    {
        return true;
    }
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

bool IsAdditiveOnlyFxMaterial(const idMaterial *mat, const float *regs)
{
    if (!mat)
    {
        return false;
    }
    bool found = false;
    const int nStages = mat->GetNumStages();
    for (int s = 0; s < nStages; ++s)
    {
        const shaderStage_t *st = mat->GetStage(s);
        if (!st || st->newStage != nullptr)
        {
            continue;
        }
        if (regs && regs[st->conditionRegister] == 0.0f)
        {
            continue;
        }
        if ((st->drawStateBits & GLS_COLORMASK) == GLS_COLORMASK)
        {
            continue;
        }
        if (st->lighting != SL_AMBIENT && st->lighting != SL_DIFFUSE)
        {
            continue;
        }
        const int src = st->drawStateBits & GLS_SRCBLEND_BITS;
        const int dst = st->drawStateBits & GLS_DSTBLEND_BITS;
        if (dst == GLS_DSTBLEND_ZERO)
        {
            continue;
        }
        found = true;
        if (dst != GLS_DSTBLEND_ONE)
        {
            return false;
        }
        if (src != GLS_SRCBLEND_ONE && src != GLS_SRCBLEND_SRC_ALPHA &&
            src != GLS_SRCBLEND_ALPHA_SATURATE)
        {
            return false;
        }
    }
    return found;
}

bool IsBillboardOrParticleSmokeSource(const drawSurf_t *ds)
{
    if (!ds)
    {
        return false;
    }
    if (ds->particle_radius >= 0.0f)
    {
        return true;
    }
    if (ds->space && ds->space->entityDef && ds->space->entityDef->parms.hModel)
    {
        const idRenderModel *model = ds->space->entityDef->parms.hModel;
        if (IsFxParticleModel(model))
        {
            return true;
        }
        const char *modelName = model->Name();
        if (modelName && std::strstr(modelName, "_SmokeParticle_Snapshot_") != nullptr)
        {
            return true;
        }
    }
    if (ds->material)
    {
        const deform_t deform = ds->material->Deform();
        if (deform == DFRM_SPRITE || deform == DFRM_TUBE ||
            deform == DFRM_PARTICLE || deform == DFRM_PARTICLE2)
        {
            return true;
        }
    }
    return false;
}

bool IsNonTracedFxDrawSurf(const drawSurf_t *ds, const idMaterial *mat, const idRenderEntityLocal *entDef)
{
    if (mat && QrayDynamics_IsNonTracedFxDeform(static_cast<int>(mat->Deform())))
    {
        return true;
    }
    if (ds && ds->particle_radius >= 0.0f)
    {
        return true;
    }
    if (entDef && entDef->parms.hModel)
    {
        const idRenderModel *model = entDef->parms.hModel;
        if (IsFxParticleModel(model))
        {
            return true;
        }
        const char *modelName = model->Name();
        if (modelName && QrayDynamics_IsNonTracedFxModelName(modelName))
        {
            return true;
        }
    }
    return false;
}

bool MatchesSelfLitFxKeywords(const std::string &normName)
{
    static constexpr const char *kKeys[] = {
        "fire", "flame", "ember", "plasma", "muzzle", "electric", "spark",
        "glow", "corona", "flare", "explosion", "blast", "bolt", "arc",
        "lightning", "shock", "bfg", "rocket", "flash"
    };
    for (const char *kw : kKeys)
    {
        if (ContainsLower(normName, kw))
        {
            return true;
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
    return QrayEffects::MatchesSmokeKeywords(normName) || ContainsLower(normName, "poof");
}

bool IsEnvOrCubemapStage(const shaderStage_t *stage, const idImage *img)
{
    if (stage && (stage->texture.texgen == TG_REFLECT_CUBE ||
                  stage->texture.texgen == TG_DIFFUSE_CUBE ||
                  stage->texture.texgen == TG_SKYBOX_CUBE ||
                  stage->texture.texgen == TG_WOBBLESKY_CUBE))
    {
        return true;
    }
    if (img && img->type == TT_CUBIC)
    {
        return true;
    }
    if (img && img->imgName.c_str() &&
        QrayEffects::IsEnvOrCubemapShellName(ToLowerAsciiFx(img->imgName.c_str())))
    {
        return true;
    }
    return false;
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
    if (QrayDynamics_IsNonTracedFxDeform(static_cast<int>(mat->Deform())))
    {
        return false;
    }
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
    const float modelDet = ComputeD3ModelMatrixDet(mm);
    const float *vieworg = &vd->renderView.vieworg.x;
    const int nVerts = tri->numVerts;
    const int nIndices = tri->numIndexes;
    const cullType_t cullType = mat->GetCullType();
    const bool applyFaceCull = ShouldApplyD3EffectFaceCull(
        cullType != CT_TWO_SIDED, isGuiSurface, isDecal, isEffectSprite,
        isSpectrumDecal, ds->space->entityDef != nullptr, mat->Deform() != DFRM_NONE);

    // Precompute Doom 3 world coordinates once (in Doom units) and apply one uniform
    // per-surface anti-Z-fight offset along normalize(vieworg - centroid).
    g_fxWorldPts.resize(static_cast<size_t>(nVerts));
    double centroidSum[3] = { 0.0, 0.0, 0.0 };
    for (int v = 0; v < nVerts; ++v)
    {
        const idVec3 &xyz = srcVerts[v].xyz;
        const float wx = mm[0] * xyz.x + mm[4] * xyz.y + mm[8] * xyz.z + mm[12];
        const float wy = mm[1] * xyz.x + mm[5] * xyz.y + mm[9] * xyz.z + mm[13];
        const float wz = mm[2] * xyz.x + mm[6] * xyz.y + mm[10] * xyz.z + mm[14];
        g_fxWorldPts[static_cast<size_t>(v)] = { wx, wy, wz };
        centroidSum[0] += wx;
        centroidSum[1] += wy;
        centroidSum[2] += wz;
    }
    const float centroidUnits[3] = {
        static_cast<float>(centroidSum[0] / nVerts),
        static_cast<float>(centroidSum[1] / nVerts),
        static_cast<float>(centroidSum[2] / nVerts),
    };
    if (biasUnits > 0.0f)
    {
        QrayEffects::ApplyUniformCentroidOffset(
            reinterpret_cast<float (*)[3]>(g_fxWorldPts.data()), nVerts, vieworg, biasUnits);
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
            const auto &p0 = g_fxWorldPts[i0];
            const auto &p1 = g_fxWorldPts[i1];
            const auto &p2 = g_fxWorldPts[i2];
            if (ShouldCullD3EffectTriangle(p0.data(), p1.data(), p2.data(), vieworg, modelDet,
                                           cullType == CT_FRONT_SIDED,
                                           cullType == CT_BACK_SIDED))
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

    const FxViewBasis viewBasis = BuildFxViewBasis(vd);
    const D3ScreenRect screenRect = ComputeD3ProjectedScreenRect(
        viewBasis.origin, viewBasis.forward, viewBasis.right, viewBasis.up,
        g_fxWorldPts, g_fxIndices);

    bool anyStageUploaded = false;
    bool hasMaskAlpha = false;
    float maskAlpha = 1.0f;
    const bool managedRasterDecal =
        (isDecal && !isGuiSurface && !isSpectrumDecal) ? QrayDecals_IsManagedRasterDecal(ds) : false;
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
        const bool isDarkenBlend = QrayEffects::IsDarkenBlend(srcBlend, dstBlend);
        const bool isAdditiveBlend = (dstBlend == QR_BLEND_FACTOR_ONE &&
                                      (srcBlend == QR_BLEND_FACTOR_ONE ||
                                       srcBlend == QR_BLEND_FACTOR_SRC_ALPHA ||
                                       srcBlend == QR_BLEND_FACTOR_SRC_COLOR));
        const bool stageAlphaTested = (pStage->hasAlphaTest && !pStage->ignoreAlphaTest);
        // FX-02/FX-03: when the PBR G-buffer decal manager owns this surface, skip the
        // base/darken raster stage (keeping any additive glow stage).
        if (managedRasterDecal && !isAdditiveBlend)
        {
            continue;
        }

        QrMaterial qrMat = QR_NO_MATERIAL;
        bool useStageScreenEmission = false;
        bool stageUsesLumaAlpha = false;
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
                                                    cin.image, cin.imageWidth, cin.imageHeight,
                                                    cinMs);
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
                const bool isEnvMap = IsEnvOrCubemapStage(pStage, img);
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
                    stageUsesLumaAlpha = true;
                    stageColor[3] *= std::clamp(colorPeak, 0.0f, 1.0f);
                    srcBlend = QR_BLEND_FACTOR_ONE;
                    dstBlend = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    qrMat = EnsureLumaAlphaMaterial(inst, img);
                }
                else
                {
                    if (!isDarkenBlend && isEffectSprite && !isEnvMap &&
                        ((!hasAlpha && !isAdditiveBlend) ||
                         (srcBlend == QR_BLEND_FACTOR_ONE && dstBlend == QR_BLEND_FACTOR_ONE)))
                    {
                        // Use SRC_ALPHA / ONE additive blend so behind-glass particle proxies
                        // (PARTICLE_BLEND_ADD_ALPHA) accept the sprite instead of rejecting ONE/ONE.
                        srcBlend = QR_BLEND_FACTOR_SRC_ALPHA;
                        dstBlend = QR_BLEND_FACTOR_ONE;
                    }
                    useStageScreenEmission = useAuthoredScreenEmission && !isGuiSurface && !isDecal &&
                                             isAdditiveBlend && !isEnvMap && !isDarkenBlend;
                    const bool useCleanAdditive =
                        !isDarkenBlend && !isEnvMap &&
                        ((isEffectSprite && (isAdditiveBlend || !hasAlpha)) ||
                         (isDecal && !isGuiSurface && isAdditiveBlend));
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

        const bool isParticleSprite = !isGuiSurface && !isDecal && isEffectSprite;
        const bool isSelfLitSpark = isParticleSprite &&
                                    (dstBlend == QR_BLEND_FACTOR_ONE ||
                                     stageUsesLumaAlpha ||
                                     MatchesSelfLitFxKeywords(normName));
        uint32_t resolvedCluster = QrayEffects::SelfLitCluster();
        if (!isSelfLitSpark)
        {
            const EditorScene &scene = QrayScene_GetRuntime().scene;
            uint32_t probed = ResolveEditorLightCluster(scene, centroidUnits);
            if (probed == 0u || probed == QR_CLUSTER_NONE)
            {
                float nudged[3]{};
                NudgeD3PointTowardCamera(centroidUnits, vieworg, 4.0f, nudged);
                probed = ResolveEditorLightCluster(scene, nudged);
            }
            if (probed != 0u && probed != QR_CLUSTER_NONE)
            {
                resolvedCluster = probed;
            }
        }

        g_fxVerts.resize(static_cast<size_t>(nVerts));
        float maxSpecContribution = isSpectrumDecal ? 0.0f : 1.0f;
        for (int v = 0; v < nVerts; ++v)
        {
            const idDrawVert &sv = srcVerts[v];
            const auto &wp = g_fxWorldPts[static_cast<size_t>(v)];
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
                if (QrayEffects::IsZeroedVertexRgba(sv.color))
                {
                    // rgbGen identity with uninitialized (0,0,0,0) vertex color must be white.
                    vr = 1.0f;
                    vg = 1.0f;
                    vb = 1.0f;
                    va = 1.0f;
                }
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
            qv.cluster = resolvedCluster;
        }
        if (isSpectrumDecal && maxSpecContribution <= 1e-4f)
        {
            continue;
        }

        const float emissionMult = useStageScreenEmission
                                       ? (1.5f * std::max(0.0f, authoredEmissiveScale))
                                       : 1.0f;
        const float scale = (isGuiSurface ? 1.0f : std::max(0.0f, colorScale)) * emissionMult;
        const float uploadColor[4] = { scale, scale, scale, 1.0f };

        QrRasterizedGeometryStateFlags pipelineState = QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST;
        if (pStage->hasAlphaTest && !pStage->ignoreAlphaTest)
        {
            pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_ALPHA_TEST;
        }
        if (srcBlend != QR_BLEND_FACTOR_ONE || dstBlend != QR_BLEND_FACTOR_ZERO ||
            (pStage->hasAlphaTest && !pStage->ignoreAlphaTest))
        {
            pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE;
        }
        bool hasLitSmokeLook = false;
        if (isParticleSprite)
        {
            // When authored screen emission is active, keep PARTICLE_SPRITE (proxy capture +
            // behind-glass discard) but omit STATE_PARTICLE so RsWorld outputs outScreenEmission.
            pipelineState |=
                QrayEffects::LitParticlePipelineState(
                    r_qrayParticleLighting.GetBool() && !useStageScreenEmission, true);
            hasLitSmokeLook = !useStageScreenEmission;
        }

        const D3RasterBatchKey batchKey = MakeD3RasterBatchKey(
            qrMat, pipelineState, srcBlend, dstBlend, uploadColor, hasLitSmokeLook);
        g_fxBatcher.Submit(batchKey, uploadColor, screenRect,
                           g_fxVerts.data(), static_cast<uint32_t>(g_fxVerts.size()),
                           g_fxIndices.data(), static_cast<uint32_t>(g_fxIndices.size()));
        anyStageUploaded = true;
    }

    return anyStageUploaded;
}

void ComputeDrawSurfDistAndRadius(const drawSurf_t *ds, const idVec3 &camOrg,
                                  float &outDist, float &outRadius, float outCenter[3])
{
    const idVec3 centerLocal = ds->geo->bounds.GetCenter();
    const float *mm = ds->space->modelMatrix;
    const float cx = mm[0] * centerLocal.x + mm[4] * centerLocal.y + mm[8] * centerLocal.z + mm[12];
    const float cy = mm[1] * centerLocal.x + mm[5] * centerLocal.y + mm[9] * centerLocal.z + mm[13];
    const float cz = mm[2] * centerLocal.x + mm[6] * centerLocal.y + mm[10] * centerLocal.z + mm[14];
    outCenter[0] = cx;
    outCenter[1] = cy;
    outCenter[2] = cz;

    const float sx = std::sqrt(mm[0] * mm[0] + mm[1] * mm[1] + mm[2] * mm[2]);
    const float sy = std::sqrt(mm[4] * mm[4] + mm[5] * mm[5] + mm[6] * mm[6]);
    const float sz = std::sqrt(mm[8] * mm[8] + mm[9] * mm[9] + mm[10] * mm[10]);
    const float maxScale = std::max(1.0f, std::max(sx, std::max(sy, sz)));
    outRadius = std::max(8.0f, ds->geo->bounds.GetRadius()) * maxScale;

    const float dx = cx - camOrg.x;
    const float dy = cy - camOrg.y;
    const float dz = cz - camOrg.z;
    outDist = std::sqrt(dx * dx + dy * dy + dz * dz);
}

} // namespace

namespace
{

struct FxDrawCandidate
{
    int dsIndex = -1;
    float colorScale = 1.0f;
    bool useScreenEmission = false;
    float emissiveScale = 1.0f;
    bool isSpectrumDecal = false;
    int spectrum = 0;
    std::string normName;
    std::string assetKey;
    uint64_t instanceId = 0;
    float originUnits[3] = {};
    float originMeters[3] = {};
    uint32_t cluster = QR_CLUSTER_NONE;
    bool hiddenByLevelEffects = false;
};

struct FxObsPrev
{
    float prevOrigin[3] = {};
    double prevTime = 0.0;
    uint64_t lastSeenFrame = 0;
    bool valid = false;
};

struct FxSmokeBirth
{
    double birthTime = 0.0;
    uint64_t lastSeenFrame = 0;
};

struct FxFrameState
{
    const viewDef_t *vd = nullptr;
    QrInstance inst = nullptr;
    bool classified = false;
    std::vector<FxDrawCandidate> passDecals;
    std::vector<int> passGuisAndCinematics;
    std::vector<FxDrawCandidate> passWorldFx;
    std::vector<FxDrawCandidate> passParticles;
    std::vector<FxDrawCandidate> passSmoke;
    std::vector<QrDistortionPrimitive> distortions;
    std::vector<D3ActiveSpectrumLight> spectrumLights;
};

FxFrameState g_frameState;
std::unordered_map<uint64_t, FxObsPrev> g_obsPrev;
std::unordered_map<uint64_t, FxSmokeBirth> g_smokeBirth;
double g_prevViewTime = -1.0;

uint64_t HashFxString(const std::string &s)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s)
    {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

float HashFxToUnit(uint64_t h)
{
    return static_cast<float>((h >> 40u) & 0xFFFFFFu) / 16777215.0f;
}

uint64_t MakeFxInstanceId(const idRenderEntityLocal *ent, const std::string &normName)
{
    const uint64_t entPart = static_cast<uint64_t>(ent ? (ent->index + 1) : 0) << 32u;
    return entPart ^ (HashFxString(normName) & 0xFFFFFFFFULL);
}

std::string MakeFxAssetKey(const std::string &normName, const idRenderEntityLocal *ent)
{
    std::string out = normName;
    if (ent && ent->parms.hModel && ent->parms.hModel->Name() &&
        ent->parms.hModel->Name()[0] != '\0')
    {
        out += ' ';
        out += ToLowerAsciiFx(ent->parms.hModel->Name());
    }
    return out;
}

void ComputeSurfCentroidUnits(const drawSurf_t *ds, float out[3])
{
    out[0] = out[1] = out[2] = 0.0f;
    if (!ds || !ds->geo || !ds->space)
    {
        return;
    }
    const idVec3 centerLocal = ds->geo->bounds.GetCenter();
    const float *mm = ds->space->modelMatrix;
    out[0] = mm[0] * centerLocal.x + mm[4] * centerLocal.y + mm[8] * centerLocal.z + mm[12];
    out[1] = mm[1] * centerLocal.x + mm[5] * centerLocal.y + mm[9] * centerLocal.z + mm[13];
    out[2] = mm[2] * centerLocal.x + mm[6] * centerLocal.y + mm[10] * centerLocal.z + mm[14];
}

void EnsureFxInstanceCaches(QrInstance inst)
{
    if (g_fxInstance != inst)
    {
        g_cinematicMats.clear();
    g_cinematicUploadCache.clear();
        g_cleanAdditiveMats.clear();
        g_screenEmissiveAdditiveMats.clear();
        g_lumaAlphaMats.clear();
        g_imageHasAlphaCache.clear();
        g_fxMaterialParamsCache.clear();
        g_fxMatMetaCache.clear();
        g_fxModelIsPrtCache.clear();
        g_fxMatNormNameCache.clear();
        g_fxInstance = inst;
        g_smokeSettingsValid = false;
    }
}

void SyncSmokeAndParticleSettings(QrInstance inst)
{
    if (!inst)
    {
        return;
    }
    const bool instanceChanged = !g_smokeSettingsValid || g_smokeSettingsInstance != inst;

    const std::string modeStr = ToLowerAsciiFx(r_qraySmokeMode.GetString());
    const QrSmokeRenderMode mode = (modeStr == "legacy") ? QR_SMOKE_RENDER_MODE_LEGACY
                                                         : QR_SMOKE_RENDER_MODE_VOLUMETRIC;
    if (instanceChanged || mode != g_lastSmokeMode)
    {
        qrSetSmokeRenderMode(inst, mode);
        g_lastSmokeMode = mode;
    }

    float wx = 0.0f, wy = 0.0f, wz = 0.0f;
    if (const char *windStr = r_qraySmokeWind.GetString())
    {
        if (std::sscanf(windStr, "%f %f %f", &wx, &wy, &wz) != 3)
        {
            wx = wy = wz = 0.0f;
        }
    }
    if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz))
    {
        wx = wy = wz = 0.0f;
    }
    const QrFloat3D wind = { { wx, wy, wz } };
    if (instanceChanged ||
        g_lastSmokeWind.data[0] != wind.data[0] ||
        g_lastSmokeWind.data[1] != wind.data[1] ||
        g_lastSmokeWind.data[2] != wind.data[2])
    {
        qrSetSmokeWindDirection(inst, &wind);
        g_lastSmokeWind = wind;
    }

    // FX-05: enable particle proxy capture only when behind-glass particles are on.
    qrSetParticleProxyGate(inst, 1u, QrayEffects_GetGlassParticlesEnabled() ? 1u : 0u);

    g_smokeSettingsInstance = inst;
    g_smokeSettingsValid = true;
}

FxMatMeta BuildFxMatMeta(const idMaterial *mat, const D3MaterialLibrary *matLib)
{
    FxMatMeta meta{};
    if (!mat)
    {
        meta.rejectedEarly = true;
        return meta;
    }
    if (!mat->IsDrawn() || mat->IsPortalSky() ||
        mat->GetSort() == static_cast<float>(SS_SUBVIEW) ||
        mat->GetSort() == static_cast<float>(SS_PORTAL_SKY) || mat->IsFogLight() ||
        mat->IsBlendLight() || mat->Deform() == DFRM_EYEBALL)
    {
        meta.rejectedEarly = true;
        return meta;
    }

    meta.normName = NormalizeD3MaterialName(mat->GetName());
    if (IsDoom3ToolNoDrawMaterialName(meta.normName) || IsFakeBlobShadow(meta.normName))
    {
        meta.rejectedEarly = true;
        return meta;
    }

    meta.hasCinematicStage = HasCinematicStage(mat);
    meta.hasGui = mat->HasGui();
    meta.d3Def = matLib ? matLib->Find(meta.normName) : nullptr;
    meta.isHelperNoDraw = (meta.d3Def && meta.d3Def->IsHelperNoDraw());
    meta.isFlareDeformOrFake =
        (mat->Deform() == DFRM_FLARE) || (meta.d3Def && meta.d3Def->IsFakeLightFlare());
    meta.isDistortion =
        !IsGlassExcludedFromDistortion(mat, meta.d3Def, meta.normName) &&
        IsHeatHazeOrDistortion(mat, meta.d3Def, meta.normName);
    meta.isShockwave = ContainsLower(meta.normName, "shockwave");

    bool fxAuthored = false;
    const EditorMaterialParams fxParams = ResolveAuthoredFxMaterialParams(meta.normName, &fxAuthored);
    meta.fxAllowed =
        fxParams.enabled &&
        !((meta.d3Def && meta.d3Def->IsOverlayOnly()) && (fxParams.disabledStagesMask & 1u) != 0u);
    meta.fxColorScale = std::max(0.0f, fxParams.baseFactor);
    meta.fxScreenEmission =
        fxAuthored && fxParams.emissiveEnabled &&
        (!fxParams.emissiveTexture.empty() || fxParams.luma);
    meta.fxEmissiveScale = std::max(0.0f, fxParams.emissiveFactor);

    meta.isTracedOpaqueGlassWaterMirror =
        IsTracedOpaqueGlassWaterMirror(mat, meta.d3Def, meta.normName);
    meta.isDecalOrOverlay = IsDecalOrOverlayMaterial(mat, meta.d3Def, meta.normName);
    meta.isSmoke = IsSmokeMaterial(meta.normName);
    const deform_t deform = mat->Deform();
    meta.isParticleOrSpriteMat =
        (deform == DFRM_SPRITE || deform == DFRM_TUBE || deform == DFRM_FLARE ||
         deform == DFRM_PARTICLE || deform == DFRM_PARTICLE2) ||
        QrayEffects::MatchesParticleOrSpriteKeywords(meta.normName);
    return meta;
}

void ClassifyViewDrawSurfs(QrInstance inst, const viewDef_t *vd, D3CullingStats *stats)
{
    g_frameState.vd = vd;
    g_frameState.inst = inst;
    g_frameState.classified = true;
    g_frameState.passDecals.clear();
    g_frameState.passGuisAndCinematics.clear();
    g_frameState.passWorldFx.clear();
    g_frameState.passParticles.clear();
    g_frameState.passSmoke.clear();
    g_frameState.distortions.clear();

    EditorAssetSource &assets = QrayScene_GetAssets();
    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(&assets);
    if (matLib.get() != g_fxMatMetaCacheLib)
    {
        g_fxMatMetaCache.clear();
        g_fxMatMetaCacheLib = matLib.get();
    }
    auto getFxMatMeta = [&](const idMaterial *mat) -> const FxMatMetaCacheEntry & {
        if (const auto it = g_fxMatMetaCache.find(mat); it != g_fxMatMetaCache.end())
        {
            return it->second;
        }
        FxMatMetaCacheEntry entry;
        entry.normName = NormalizeD3MaterialName(mat->GetName());
        entry.isToolOrBlob =
            IsDoom3ToolNoDrawMaterialName(entry.normName) || IsFakeBlobShadow(entry.normName);
        if (!entry.isToolOrBlob)
        {
            entry.hasCinematicStage = HasCinematicStage(mat);
            entry.d3Def = matLib ? matLib->Find(entry.normName) : nullptr;
            entry.isHelperNoDraw = (entry.d3Def && entry.d3Def->IsHelperNoDraw());
            entry.isFakeFlare =
                (mat->Deform() == DFRM_FLARE || (entry.d3Def && entry.d3Def->IsFakeLightFlare()));
            entry.isDistortion =
                !IsGlassExcludedFromDistortion(mat, entry.d3Def, entry.normName) &&
                IsHeatHazeOrDistortion(mat, entry.d3Def, entry.normName);
            entry.isTracedOpaqueGlassWaterMirror =
                IsTracedOpaqueGlassWaterMirror(mat, entry.d3Def, entry.normName);
            entry.isDecalOrOverlay =
                IsDecalOrOverlayMaterial(mat, entry.d3Def, entry.normName);
        }
        return g_fxMatMetaCache.emplace(mat, std::move(entry)).first->second;
    };

    CollectActiveSpectrumLights(vd, g_frameState.spectrumLights);
    static std::unordered_map<uint64_t, uint32_t> entityMatOccurrences;
    entityMatOccurrences.clear();
    const idVec3 &camOrg = vd->renderView.vieworg;
    const float fxCullDist = std::max(0.0f, r_qrayEffectCullDist.GetFloat());
    const bool legacyFlares = r_qrayLegacyFlares.GetBool();

    const bool cacheMatMeta = QrayScene_HasLoadedWorld();
    for (int i = 0; i < vd->numDrawSurfs; ++i)
    {
        const drawSurf_t *ds = vd->drawSurfs[i];
        if (!ds || !ds->geo || !ds->material || !ds->space)
        {
            continue;
        }
        const idMaterial *mat = ds->material;
        FxMatMeta localMeta;
        const FxMatMeta *metaPtr = nullptr;
        if (cacheMatMeta)
        {
            auto it = g_fxMatMetaCache.find(mat);
            if (it == g_fxMatMetaCache.end())
            {
                it = g_fxMatMetaCache.emplace(mat, BuildFxMatMeta(mat, matLib.get())).first;
            }
            metaPtr = &it->second;
        }
        else
        {
            localMeta = BuildFxMatMeta(mat, matLib.get());
            metaPtr = &localMeta;
        }
        const FxMatMeta &meta = *metaPtr;
        if (meta.rejectedEarly)
        {
            continue;
        }
        const std::string &normName = meta.normName;

        float dsDist = 0.0f;
        float dsRadius = 0.0f;
        float dsCenter[3] = { 0.0f, 0.0f, 0.0f };
        bool dsBoundsComputed = false;
        auto ensureBounds = [&]() {
            if (!dsBoundsComputed)
            {
                ComputeDrawSurfDistAndRadius(ds, camOrg, dsDist, dsRadius, dsCenter);
                dsBoundsComputed = true;
            }
        };

        // World FX pass candidates: 3D GUI quads emitted by tr_guisurf (entityDef == nullptr) or RoQ screens.
        // Never radial-cull these: idGuiModel leaves tri->bounds zeroed and screens should stay visible.
        if (ds->space->entityDef == nullptr || meta.hasCinematicStage)
        {
            if (stats)
            {
                ++stats->totalFx;
            }
            g_frameState.passGuisAndCinematics.push_back(i);
            if (stats)
            {
                ++stats->keptFx;
            }
            continue;
        }

        // Jolt ragdolls replace the Doom 3 skinned skeleton with simulated bodies; suppress
        // stale T-posed wound overlays, blood decals and burnaway FX draw surfs for that entity.
        if (QrayPhysics_IsEntityRagdoll(ds->space->entityDef->parms.entityNum))
        {
            continue;
        }

        // Skip base GUI host polygon (whose GUI content is already emitted into passGuisAndCinematics)
        if (meta.hasGui)
        {
            continue;
        }

        if (meta.isHelperNoDraw)
        {
            continue;
        }
        if (!r_qrayLegacyFlares.GetBool() && meta.isFlareDeformOrFake)
        {
            continue;
        }

        // Distortions: heat-haze / plasma shockwave (never Doom 3 glass). Checked before
        // authored stage masks so _currentRender-only distortion materials (vpstatic) still
        // produce distortion primitives even when overlay stages are disabled.
        if (meta.isDistortion)
        {
            if (g_frameState.distortions.size() < QR_MAX_DISTORTION_PRIMITIVES)
            {
                if (stats)
                {
                    ++stats->totalFx;
                }
                ensureBounds();
                if (fxCullDist > 0.0f && ShouldCullD3Distance(dsDist, dsRadius, fxCullDist))
                {
                    continue;
                }

                QrDistortionPrimitive prim{};
                prim.type = meta.isShockwave
                                ? QR_DISTORTION_TYPE_SHOCKWAVE
                                : QR_DISTORTION_TYPE_HEAT_HAZE;
                prim.position = { {
                    EditorMetersLength(dsCenter[0]),
                    EditorMetersLength(dsCenter[1]),
                    EditorMetersLength(dsCenter[2]),
                } };
                prim.axis = { { 0.0f, 0.0f, 1.0f } };
                prim.radius = EditorMetersLength(dsRadius);
                prim.height = prim.radius * 1.5f;
                prim.strength = 0.6f;
                prim.frequency = 3.0f;
                prim.speed = 1.5f;
                prim.dispersion = 0.1f;
                prim.rimHighlight = 0.0f;
                prim.fade = 1.0f;
                prim.seed = static_cast<float>(i);
                g_frameState.distortions.push_back(prim);
                if (stats)
                {
                    ++stats->keptFx;
                }
            }
            continue;
        }

        if (!meta.fxAllowed)
        {
            continue;
        }
        const float fxColorScale = meta.fxColorScale;
        const bool fxScreenEmission = meta.fxScreenEmission;
        const float fxEmissiveScale = meta.fxEmissiveScale;
        const int surfSpectrum = mat->Spectrum();

        // Spectrum-gated decals/surfaces ("invisible ink" pentagrams revealed only during spawn FX)
        if (surfSpectrum != 0)
        {
            if (SurfaceOverlapsSpectrumLight(ds, g_frameState.spectrumLights, surfSpectrum))
            {
                if (stats)
                {
                    ++stats->totalFx;
                }
                if (fxCullDist > 0.0f)
                {
                    ensureBounds();
                    if (dsRadius < 128.0f && ShouldCullD3Distance(dsDist, dsRadius, fxCullDist))
                    {
                        continue;
                    }
                }
                FxDrawCandidate cand;
                cand.dsIndex = i;
                cand.colorScale = fxColorScale;
                cand.isSpectrumDecal = true;
                cand.spectrum = surfSpectrum;
                cand.normName = normName;
                g_frameState.passDecals.push_back(cand);
                if (stats)
                {
                    ++stats->keptFx;
                }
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

        bool isTraced = meta.isTracedOpaqueGlassWaterMirror;
        if (meta.d3Def && meta.d3Def->isLightFixtureNoShadow)
        {
            isTraced = QrayScene_MaterialUsesAuthoredDtal(normName);
        }
        if (isTraced && !isLiveDecal && !IsNonTracedFxDrawSurf(ds, mat, entDef))
        {
            // Traced opaque / cutout / mirror / glass / water handled by QrayDynamics.
            continue;
        }
        if (stats)
        {
            ++stats->totalFx;
        }
        if (fxCullDist > 0.0f)
        {
            ensureBounds();
            if (dsRadius < 128.0f && ShouldCullD3Distance(dsDist, dsRadius, fxCullDist))
            {
                continue;
            }
        }
        if (stats)
        {
            ++stats->keptFx;
        }

        FxDrawCandidate cand;
        cand.dsIndex = i;
        cand.colorScale = fxColorScale;
        cand.useScreenEmission = fxScreenEmission;
        cand.emissiveScale = fxEmissiveScale;
        cand.normName = normName;
        if (isLiveDecal || meta.isDecalOrOverlay)
        {
            g_frameState.passDecals.push_back(cand);
        }
        else
        {
            cand.assetKey = MakeFxAssetKey(normName, entDef);
            const uint64_t baseInstanceId = MakeFxInstanceId(entDef, normName);
            const uint32_t occ = entityMatOccurrences[baseInstanceId]++;
            cand.instanceId = (occ == 0u)
                                  ? baseInstanceId
                                  : (baseInstanceId ^
                                     (static_cast<uint64_t>(occ) * 0x9E3779B97F4A7C15ULL));
            ComputeSurfCentroidUnits(ds, cand.originUnits);
            cand.originMeters[0] = EditorMetersLength(cand.originUnits[0]);
            cand.originMeters[1] = EditorMetersLength(cand.originUnits[1]);
            cand.originMeters[2] = EditorMetersLength(cand.originUnits[2]);
            cand.cluster = ResolveEditorLightCluster(QrayScene_GetRuntime().scene, cand.originUnits);

            const bool particleOrSprite =
                ds->particle_radius >= 0.0f ||
                IsFxParticleModel(entDef->parms.hModel) ||
                meta.isParticleOrSpriteMat;
            if (meta.isSmoke &&
                (IsBillboardOrParticleSmokeSource(ds) || particleOrSprite) &&
                !IsAdditiveOnlyFxMaterial(mat, ds->shaderRegisters))
            {
                g_frameState.passSmoke.push_back(cand);
            }
            else if (particleOrSprite)
            {
                g_frameState.passParticles.push_back(cand);
            }
            else
            {
                g_frameState.passWorldFx.push_back(cand);
            }
        }
        if (stats)
        {
            ++stats->keptFx;
        }
    }

    // FX-10: observe classic sprites for the authored level-effects runtime, then hide
    // sprites replaced by referenced smoke/particle effects.
    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    runtime.SyncLevelEffectsRuntime();

    const double now = static_cast<double>(vd->floatTime);
    const float frameDt = (g_prevViewTime >= 0.0 && now >= g_prevViewTime)
                              ? static_cast<float>(std::clamp(now - g_prevViewTime, 0.001, 0.05))
                              : (1.0f / 60.0f);
    g_prevViewTime = now;
    runtime.levelEffectsSimTime += static_cast<double>(frameDt);

    ++g_levelEffectsFrameCounter;
    const uint64_t frameSerial = g_levelEffectsFrameCounter;

    static std::vector<qray::fx::Observation> observations;
    observations.clear();
    auto appendObservation = [&](const FxDrawCandidate &cand) {
        if (cand.assetKey.empty())
        {
            return;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        qray::fx::Observation obs{};
        obs.asset = cand.assetKey.c_str();
        obs.instanceId = cand.instanceId;
        obs.origin[0] = cand.originMeters[0];
        obs.origin[1] = cand.originMeters[1];
        obs.origin[2] = cand.originMeters[2];
        FxObsPrev &prev = g_obsPrev[cand.instanceId];
        if (prev.valid && prev.lastSeenFrame + 2u >= frameSerial)
        {
            obs.prevOrigin[0] = prev.prevOrigin[0];
            obs.prevOrigin[1] = prev.prevOrigin[1];
            obs.prevOrigin[2] = prev.prevOrigin[2];
            obs.prevDt = static_cast<float>(std::clamp(now - prev.prevTime, 0.0, 0.1));
        }
        else
        {
            obs.prevOrigin[0] = cand.originMeters[0];
            obs.prevOrigin[1] = cand.originMeters[1];
            obs.prevOrigin[2] = cand.originMeters[2];
            obs.prevDt = 0.0f;
        }
        if (ds && ds->space && ds->space->entityDef)
        {
            const idVec3 &fwd = ds->space->entityDef->parms.axis[0];
            obs.forward[0] = fwd.x;
            obs.forward[1] = fwd.y;
            obs.forward[2] = fwd.z;
        }
        if (ds && ds->geo)
        {
            obs.radius = std::max(0.0f, EditorMetersLength(ds->geo->bounds.GetRadius()));
            obs.isStatic = false;
        }
        obs.alpha = 1.0f;
        obs.frame = static_cast<uint32_t>(frameSerial);
        obs.cluster = cand.cluster;
        observations.push_back(obs);

        prev.prevOrigin[0] = cand.originMeters[0];
        prev.prevOrigin[1] = cand.originMeters[1];
        prev.prevOrigin[2] = cand.originMeters[2];
        prev.prevTime = now;
        prev.lastSeenFrame = frameSerial;
        prev.valid = true;
    };
    for (const FxDrawCandidate &cand : g_frameState.passWorldFx)
    {
        appendObservation(cand);
    }
    for (const FxDrawCandidate &cand : g_frameState.passParticles)
    {
        appendObservation(cand);
    }
    for (const FxDrawCandidate &cand : g_frameState.passSmoke)
    {
        appendObservation(cand);
    }

    const float camMeters[3] = {
        EditorMetersLength(vd->renderView.vieworg.x),
        EditorMetersLength(vd->renderView.vieworg.y),
        EditorMetersLength(vd->renderView.vieworg.z),
    };
    runtime.levelEffectsRuntime.Step(runtime.levelEffectsSimTime, frameDt, false, camMeters,
                                     observations.empty() ? nullptr : observations.data(),
                                     observations.size());

    auto filterLevelEffectsHidden = [&](std::vector<FxDrawCandidate> &list) {
        for (FxDrawCandidate &cand : list)
        {
            bool keepLight = false;
            if (!cand.assetKey.empty() &&
                runtime.levelEffectsRuntime.ShouldHide(cand.assetKey.c_str(), cand.instanceId,
                                                       cand.originMeters, &keepLight))
            {
                cand.hiddenByLevelEffects = true;
            }
        }
    };
    filterLevelEffectsHidden(g_frameState.passWorldFx);
    filterLevelEffectsHidden(g_frameState.passParticles);
    filterLevelEffectsHidden(g_frameState.passSmoke);

    // Prune stale observation / smoke trackers periodically.
    if ((frameSerial % 600u) == 0u)
    {
        for (auto it = g_obsPrev.begin(); it != g_obsPrev.end();)
        {
            it = (it->second.lastSeenFrame + 120u < frameSerial) ? g_obsPrev.erase(it) : std::next(it);
        }
        for (auto it = g_smokeBirth.begin(); it != g_smokeBirth.end();)
        {
            it = (it->second.lastSeenFrame + 600u < frameSerial) ? g_smokeBirth.erase(it)
                                                                 : std::next(it);
        }
    }
}

struct FxSmokePuff
{
    float centerMeters[3] = {};
    float distSq = 0.0f;
    float sizeMeters = 0.5f;
    float alpha = 0.7f;
    float density = 1.0f;
    float age01 = 0.25f;
    float seed = 0.0f;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    uint32_t cluster = QR_CLUSTER_NONE;
};

void UploadSmokeCandidates(QrInstance inst, const viewDef_t *vd)
{
    g_lastUploadedSmokePuffs = 0u;
    if (!inst || !vd || !g_frameState.classified || g_frameState.vd != vd)
    {
        return;
    }
    const float *vieworg = &vd->renderView.vieworg.x;
    const float camMeters[3] = {
        EditorMetersLength(vieworg[0]),
        EditorMetersLength(vieworg[1]),
        EditorMetersLength(vieworg[2]),
    };
    const double now = static_cast<double>(vd->floatTime);
    static std::vector<FxSmokePuff> puffs;
    puffs.clear();
    puffs.reserve(g_frameState.passSmoke.size());

    for (const FxDrawCandidate &cand : g_frameState.passSmoke)
    {
        if (cand.hiddenByLevelEffects)
        {
            continue;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        if (!ds || !ds->geo || !ds->material || !ds->space)
        {
            continue;
        }
        if (QrayGameplayFx_IsReplacedDrawSurf(ds, cand.normName.c_str()))
        {
            continue;
        }
        const float *regs = ds->shaderRegisters;
        if (!regs)
        {
            continue;
        }
        const idMaterial *mat = ds->material;
        float sr = 1.0f, sg = 1.0f, sb = 1.0f, sa = 0.7f;
        bool foundStage = false;
        for (int s = 0; s < mat->GetNumStages(); ++s)
        {
            const shaderStage_t *st = mat->GetStage(s);
            if (!st || st->newStage != nullptr || regs[st->conditionRegister] == 0.0f)
            {
                continue;
            }
            sr = regs[st->color.registers[0]];
            sg = regs[st->color.registers[1]];
            sb = regs[st->color.registers[2]];
            sa = regs[st->color.registers[3]];
            if (!std::isfinite(sr) || !std::isfinite(sg) || !std::isfinite(sb) || !std::isfinite(sa))
            {
                sr = sg = sb = 1.0f;
                sa = 0.7f;
            }
            foundStage = true;
            break;
        }
        if (!foundStage)
        {
            continue;
        }

        FxSmokeBirth &birth = g_smokeBirth[cand.instanceId];
        if (QrayEffects::ShouldResetSmokeBirth(birth.lastSeenFrame, g_levelEffectsFrameCounter))
        {
            birth.birthTime = now;
        }
        birth.lastSeenFrame = g_levelEffectsFrameCounter;
        const float baseAge01 =
            std::clamp(static_cast<float>((now - birth.birthTime) / 1.5), 0.05f, 0.95f);

        const float density = std::clamp(cand.colorScale, 0.05f, 4.0f);
        const float *mm = ds->space->modelMatrix;
        const idDrawVert *verts = ds->geo->verts;
        if (!verts && ds->geo->ambientCache)
        {
            verts = static_cast<const idDrawVert *>(vertexCache.Position(ds->geo->ambientCache));
        }

        const int numVerts = ds->geo->numVerts;
        const int numIndexes = ds->geo->numIndexes;
        const bool isQuadStripMesh =
            verts != nullptr && QrayEffects::IsQuadStripSmokeMesh(numVerts, numIndexes);
        if (isQuadStripMesh)
        {
            const int quadCount = numVerts / 4;
            static constexpr size_t kMaxSmokePuffsPerFrame = 1024u;
            for (int q = 0; q < quadCount; ++q)
            {
                if (puffs.size() >= kMaxSmokePuffsPerFrame)
                {
                    break;
                }
                const int base = q * 4;
                float quadAlpha = 0.0f;
                float quadR = 0.0f, quadG = 0.0f, quadB = 0.0f;
                float cxU = 0.0f, cyU = 0.0f, czU = 0.0f;
                for (int k = 0; k < 4; ++k)
                {
                    const idDrawVert &sv = verts[base + k];
                    cxU += mm[0] * sv.xyz.x + mm[4] * sv.xyz.y + mm[8] * sv.xyz.z + mm[12];
                    cyU += mm[1] * sv.xyz.x + mm[5] * sv.xyz.y + mm[9] * sv.xyz.z + mm[13];
                    czU += mm[2] * sv.xyz.x + mm[6] * sv.xyz.y + mm[10] * sv.xyz.z + mm[14];
                    if (!QrayEffects::IsZeroedVertexRgba(sv.color))
                    {
                        quadR += sv.color[0] / 255.0f;
                        quadG += sv.color[1] / 255.0f;
                        quadB += sv.color[2] / 255.0f;
                        quadAlpha += sv.color[3] / 255.0f;
                    }
                    else
                    {
                        quadR += 1.0f;
                        quadG += 1.0f;
                        quadB += 1.0f;
                        quadAlpha += 1.0f;
                    }
                }
                cxU *= 0.25f;
                cyU *= 0.25f;
                czU *= 0.25f;
                float radSumU = 0.0f;
                for (int k = 0; k < 4; ++k)
                {
                    const idDrawVert &sv = verts[base + k];
                    const float wx = mm[0] * sv.xyz.x + mm[4] * sv.xyz.y + mm[8] * sv.xyz.z + mm[12];
                    const float wy = mm[1] * sv.xyz.x + mm[5] * sv.xyz.y + mm[9] * sv.xyz.z + mm[13];
                    const float wz = mm[2] * sv.xyz.x + mm[6] * sv.xyz.y + mm[10] * sv.xyz.z + mm[14];
                    const float dx = wx - cxU;
                    const float dy = wy - cyU;
                    const float dz = wz - czU;
                    radSumU += std::sqrt(dx * dx + dy * dy + dz * dz);
                }
                const float quadAlphaAvg = (quadAlpha * 0.25f) * sa;
                if (quadAlphaAvg <= 0.01f)
                {
                    continue;
                }

                FxSmokePuff puff;
                puff.centerMeters[0] = EditorMetersLength(cxU);
                puff.centerMeters[1] = EditorMetersLength(cyU);
                puff.centerMeters[2] = EditorMetersLength(czU);
                const float dx = puff.centerMeters[0] - camMeters[0];
                const float dy = puff.centerMeters[1] - camMeters[1];
                const float dz = puff.centerMeters[2] - camMeters[2];
                puff.distSq = dx * dx + dy * dy + dz * dz;
                puff.sizeMeters = std::max(0.05f, EditorMetersLength(radSumU * 0.25f));
                puff.alpha = std::clamp(quadAlphaAvg, 0.05f, 1.0f);
                puff.density = density;
                puff.age01 = std::clamp(baseAge01 + static_cast<float>((q * 37) & 63) * (0.6f / 63.0f),
                                        0.05f, 0.95f);
                puff.seed = HashFxToUnit(
                    cand.instanceId ^ (0x9E3779B97F4A7C15ULL * static_cast<uint64_t>(q + 1)));
                const float vr = quadR * 0.25f;
                const float vg = quadG * 0.25f;
                const float vb = quadB * 0.25f;
                puff.r = std::max(0.0f, sr) * vr * std::max(0.0f, cand.colorScale);
                puff.g = std::max(0.0f, sg) * vg * std::max(0.0f, cand.colorScale);
                puff.b = std::max(0.0f, sb) * vb * std::max(0.0f, cand.colorScale);
                puff.cluster = cand.cluster; // QR_CLUSTER_NONE on clusterless hosts
                puffs.push_back(puff);
            }
            continue;
        }

        float radiusUnits = ds->geo->bounds.GetRadius();
        if (!(radiusUnits > 0.0f))
        {
            float bMin[3], bMax[3];
            ComputeDrawSurfWorldAabb(ds, bMin, bMax);
            if (bMin[0] <= bMax[0])
            {
                const float ex = (bMax[0] - bMin[0]) * 0.5f;
                const float ey = (bMax[1] - bMin[1]) * 0.5f;
                const float ez = (bMax[2] - bMin[2]) * 0.5f;
                radiusUnits = std::sqrt(ex * ex + ey * ey + ez * ez);
            }
        }
        const float sizeMeters = std::max(0.05f, EditorMetersLength(radiusUnits));

        FxSmokePuff puff;
        std::memcpy(puff.centerMeters, cand.originMeters, sizeof(puff.centerMeters));
        const float dx = puff.centerMeters[0] - camMeters[0];
        const float dy = puff.centerMeters[1] - camMeters[1];
        const float dz = puff.centerMeters[2] - camMeters[2];
        puff.distSq = dx * dx + dy * dy + dz * dz;
        puff.sizeMeters = sizeMeters;
        puff.alpha = std::clamp(sa, 0.05f, 1.0f);
        puff.density = density;
        puff.age01 = baseAge01;
        puff.seed = HashFxToUnit(cand.instanceId ^ 0x9E3779B97F4A7C15ULL);
        puff.r = std::max(0.0f, sr) * std::max(0.0f, cand.colorScale);
        puff.g = std::max(0.0f, sg) * std::max(0.0f, cand.colorScale);
        puff.b = std::max(0.0f, sb) * std::max(0.0f, cand.colorScale);
        puff.cluster = cand.cluster; // QR_CLUSTER_NONE on clusterless hosts
        puffs.push_back(puff);
    }

    if (puffs.empty())
    {
        return;
    }

    g_lastUploadedSmokePuffs = static_cast<uint32_t>(puffs.size());
    std::sort(puffs.begin(), puffs.end(), [](const FxSmokePuff &a, const FxSmokePuff &b) {
        return a.distSq > b.distSq; // back-to-front
    });

    static const float kCorners[6][2] = {
        { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f },
        { -1.0f, -1.0f }, { 1.0f, 1.0f },  { -1.0f, 1.0f },
    };
    g_fxVerts.clear();
    g_fxVerts.reserve(puffs.size() * 6u);
    for (const FxSmokePuff &p : puffs)
    {
        const uint32_t packed = PackRgba8Fx(p.r, p.g, p.b, 1.0f);
        for (int c = 0; c < 6; ++c)
        {
            g_fxVerts.push_back(QrayEffects::SmokeVertex(
                p.centerMeters[0], p.centerMeters[1], p.centerMeters[2],
                kCorners[c][0], kCorners[c][1],
                p.age01, p.sizeMeters, p.seed,
                p.alpha, p.density, packed, p.cluster));
        }
    }

    QrRasterizedGeometryUploadInfo uploadInfo{};
    uploadInfo.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_DEFAULT;
    uploadInfo.vertexCount = static_cast<uint32_t>(g_fxVerts.size());
    uploadInfo.pVertices = g_fxVerts.data();
    uploadInfo.indexCount = 0u;
    uploadInfo.pIndices = nullptr;
    uploadInfo.transform.matrix[0][0] = 1.0f;
    uploadInfo.transform.matrix[1][1] = 1.0f;
    uploadInfo.transform.matrix[2][2] = 1.0f;
    uploadInfo.color.data[0] = uploadInfo.color.data[1] = uploadInfo.color.data[2] =
        uploadInfo.color.data[3] = 1.0f;
    uploadInfo.texCoordScale[0] = 1.0f;
    uploadInfo.texCoordScale[1] = 1.0f;
    uploadInfo.material = QR_NO_MATERIAL;
    uploadInfo.pipelineState =
        QrayEffects::SmokePipelineState(QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE |
                                        QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST);
    uploadInfo.blendFuncSrc = QR_BLEND_FACTOR_ONE;
    uploadInfo.blendFuncDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    uploadInfo.smokeNoise = QrayEffects::DefaultSmokeNoise();
    uploadInfo.smokeLook = QrayEffects::DefaultSmokeLook();
    if (qrUploadRasterizedGeometry(inst, &uploadInfo, nullptr, nullptr) == QR_SUCCESS)
    {
        ++g_lastUploadedEffects;
    }
}

} // namespace

void QrayEffects_BeginViewAndUploadDecals(const struct viewDef_s *vd, D3CullingStats *stats)
{
    g_lastUploadedEffects = 0;
    g_frameState.vd = nullptr;
    g_frameState.inst = nullptr;
    g_frameState.classified = false;
    g_frameState.passDecals.clear();
    g_frameState.passGuisAndCinematics.clear();
    g_frameState.passWorldFx.clear();
    g_frameState.passParticles.clear();
    g_frameState.passSmoke.clear();
    g_frameState.distortions.clear();
    g_frameState.spectrumLights.clear();
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !vd)
    {
        return;
    }
    EnsureFxInstanceCaches(inst);
    SyncSmokeAndParticleSettings(inst);
    ClassifyViewDrawSurfs(inst, vd, stats);

    // Pass 1: Decals & monster overlays BEFORE particles/explosions/smoke
    g_fxBatcher.ResetPass();
    uint32_t rawSubmitted = 0u;
    for (const FxDrawCandidate &cand : g_frameState.passDecals)
    {
        if (rawSubmitted >= kMaxRawEffectSubmissionsPerFrame)
        {
            break;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        if (QrayGameplayFx_IsEffectParticleDrawSurf(ds) &&
            QrayGameplayFx_IsReplacedDrawSurf(ds, cand.normName.c_str()))
        {
            continue;
        }
        if (UploadEffectDrawSurf(inst, vd, ds, cand.normName,
                                 true, false, false, 0.10f, cand.colorScale,
                                 cand.useScreenEmission, cand.emissiveScale,
                                 cand.isSpectrumDecal, &g_frameState.spectrumLights, cand.spectrum))
        {
            ++rawSubmitted;
        }
    }
    FlushEffectBatcher(inst, g_fxBatcher);
}

void QrayEffects_UploadWorldFxPass(const struct viewDef_s *vd)
{
    if (!vd || !g_frameState.classified || g_frameState.vd != vd)
    {
        return;
    }
    QrInstance inst = g_frameState.inst ? g_frameState.inst : QrayBackend_GetInstance();
    if (!inst)
    {
        return;
    }

    // 3D in-world GUI surfaces & RoQ screens (constant anti-Z-fight bias; painter's order preserved)
    constexpr float kGuiSurfaceBias = 0.06f;
    g_fxBatcher.ResetPass();
    uint32_t rawSubmitted = 0u;
    for (size_t gi = 0; gi < g_frameState.passGuisAndCinematics.size(); ++gi)
    {
        if (rawSubmitted >= kMaxRawEffectSubmissionsPerFrame)
        {
            break;
        }
        const drawSurf_t *ds = vd->drawSurfs[g_frameState.passGuisAndCinematics[gi]];
        if (UploadEffectDrawSurf(inst, vd, ds,
                                 GetCachedNormalizedMatName(ds ? ds->material : nullptr),
                                 false, true, false, kGuiSurfaceBias, 1.0f))
        {
            ++rawSubmitted;
        }
    }
    FlushEffectBatcher(inst, g_fxBatcher);

    // World translucent FX / beams / additive shells
    g_fxBatcher.ResetPass();
    rawSubmitted = 0u;
    for (const FxDrawCandidate &cand : g_frameState.passWorldFx)
    {
        if (rawSubmitted >= kMaxRawEffectSubmissionsPerFrame)
        {
            break;
        }
        if (cand.hiddenByLevelEffects)
        {
            continue;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        if (QrayGameplayFx_IsReplacedDrawSurf(ds, cand.normName.c_str()))
        {
            continue;
        }
        if (UploadEffectDrawSurf(inst, vd, ds, cand.normName, false, false, false, 0.0f,
                                 cand.colorScale, cand.useScreenEmission, cand.emissiveScale))
        {
            ++rawSubmitted;
        }
    }
    FlushEffectBatcher(inst, g_fxBatcher);
}

void QrayEffects_UploadParticlesPass(const struct viewDef_s *vd)
{
    if (!vd || !g_frameState.classified || g_frameState.vd != vd)
    {
        return;
    }
    QrInstance inst = g_frameState.inst ? g_frameState.inst : QrayBackend_GetInstance();
    if (!inst)
    {
        return;
    }

    g_fxBatcher.ResetPass();
    uint32_t rawSubmitted = 0u;
    for (const FxDrawCandidate &cand : g_frameState.passParticles)
    {
        if (rawSubmitted >= kMaxRawEffectSubmissionsPerFrame)
        {
            break;
        }
        if (cand.hiddenByLevelEffects)
        {
            continue;
        }
        const drawSurf_t *ds = vd->drawSurfs[cand.dsIndex];
        if (QrayGameplayFx_IsReplacedDrawSurf(ds, cand.normName.c_str()))
        {
            continue;
        }
        if (UploadEffectDrawSurf(inst, vd, ds, cand.normName, false, false, true, 0.0f,
                                 cand.colorScale, cand.useScreenEmission, cand.emissiveScale))
        {
            ++rawSubmitted;
        }
    }
    FlushEffectBatcher(inst, g_fxBatcher);
}

void QrayEffects_UploadSmokePass(const struct viewDef_s *vd)
{
    if (!vd || !g_frameState.classified || g_frameState.vd != vd)
    {
        return;
    }
    QrInstance inst = g_frameState.inst ? g_frameState.inst : QrayBackend_GetInstance();
    if (!inst)
    {
        return;
    }
    UploadSmokeCandidates(inst, vd);
}

void QrayEffects_UploadDistortionsPass(void)
{
    QrInstance inst = g_frameState.inst ? g_frameState.inst : QrayBackend_GetInstance();
    if (!inst)
    {
        return;
    }
    QrayScene_GetRuntime().UploadDistortions(inst, &g_frameState.distortions);
}

void QrayEffects_UploadView(const struct viewDef_s *vd, D3CullingStats *stats)
{
    QrayEffects_BeginViewAndUploadDecals(vd, stats);
    QrayEffects_UploadWorldFxPass(vd);
    QrayEffects_UploadParticlesPass(vd);
    QrayEffects_UploadSmokePass(vd);
    QrayEffects_UploadDistortionsPass();
}

bool QrayEffects_GetGlassParticlesEnabled(void)
{
    return r_qrayGlassParticles.GetBool();
}

void QrayEffects_InvalidateMaterialCache(void)
{
    g_fxMaterialParamsCache.clear();
    g_fxMatMetaCache.clear();
    g_fxMatNormNameCache.clear();
}

void QrayEffects_DestroyGpuResources(void)
{
    QrayGameplayFx_Reset();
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
    g_cinematicUploadCache.clear();
    g_cleanAdditiveMats.clear();
    g_screenEmissiveAdditiveMats.clear();
    g_lumaAlphaMats.clear();
    g_imageHasAlphaCache.clear();
    g_fxMaterialParamsCache.clear();
    g_fxMatMetaCache.clear();
    g_fxModelIsPrtCache.clear();
    g_fxMatNormNameCache.clear();
    g_fxBatcher.ReleaseMemory();
    g_fxWorldPts.clear();
    g_fxVerts.clear();
    g_fxIndices.clear();
    g_fxInstance = nullptr;

    g_frameState = FxFrameState{};
    g_obsPrev.clear();
    g_smokeBirth.clear();
    g_prevViewTime = -1.0;
    g_smokeSettingsInstance = nullptr;
    g_smokeSettingsValid = false;
    g_lastSmokeMode = QR_SMOKE_RENDER_MODE_VOLUMETRIC;
    g_lastSmokeWind = { { 0.0f, 0.0f, 0.0f } };
}

uint32_t QrayEffects_GetLastUploadedEffects(void)
{
    return g_lastUploadedEffects;
}

uint32_t QrayEffects_GetLastUploadedSmokePuffs(void)
{
    return g_lastUploadedSmokePuffs;
}
