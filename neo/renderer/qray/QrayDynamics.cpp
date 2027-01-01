#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/DeclManager.h"
#include "framework/DeclSkin.h"
#include "framework/Game.h"
#include "renderer/tr_local.h"
#include "renderer/Model.h"
#include "renderer/ModelManager.h"
#include "renderer/Model_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/qray/D3Culling.h"
#include "renderer/qray/D3DynamicWinding.h"
#include "renderer/qray/D3ImageDecoder.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/D3Model.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/D3WorkerPool.h"
#include "renderer/qray/D3SpatialHelpers.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayProfiler.h"
#include "renderer/qray/QrayScene.h"

#include <EditorDtalPipeline.h>
#include <EditorMaterial.h>
#include <EditorOverlayPipeline.h>
#include <EditorSceneRuntime.h>
#include <EditorSpatial.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

idCVar r_qrayDetailCullDist("r_qrayDetailCullDist", "1200", CVAR_RENDERER | CVAR_ARCHIVE,
                            "360-degree radial cull distance in Doom 3 units for small dynamic detail entities (0=disabled)");
idCVar r_qrayDetailCullMaxRadius("r_qrayDetailCullMaxRadius", "48", CVAR_RENDERER | CVAR_ARCHIVE,
                                 "Maximum bound radius in Doom 3 units eligible for small dynamic detail culling");
idCVar r_qrayOffscreenSkinDist("r_qrayOffscreenSkinDist", "1200", CVAR_RENDERER | CVAR_ARCHIVE,
                               "360-degree radial cull distance in Doom 3 units for offscreen MD5 skinning and smaller offscreen entities (0=disabled)");
idCVar r_qrayDynMatBudgetMs("r_qrayDynMatBudgetMs", "3.0", CVAR_RENDERER | CVAR_ARCHIVE,
                            "Max CPU milliseconds per frame spent decoding/creating uncached dynamic PBR materials (0=unlimited)");
idCVar r_qrayPrewarmDynamics("r_qrayPrewarmDynamics", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                             "Prewarm placed dynamic entity PBR materials and rigid local meshes during level load");
idCVar r_qrayPrewarmBudgetMs("r_qrayPrewarmBudgetMs", "300", CVAR_RENDERER | CVAR_ARCHIVE,
                             "Max CPU milliseconds spent creating dynamic PBR materials during post-spawn prewarm (0=unlimited)");

namespace
{

constexpr uint32_t kMaxDynamicGeometriesPerFrame = 3800u;
D3FrameMaterialBudget g_dynMatBudget;
constexpr float kDefaultDynamicGlassTransparency = 0.85f;
constexpr float kDefaultDynamicGlassIor = 1.50f;
uint32_t g_lastUploadedSurfaces = 0;
uint32_t g_lastUploadedFpvSurfaces = 0;
uint32_t g_lastInstancedSurfaces = 0;
uint32_t g_lastRigidCachedSurfaces = 0;
uint32_t g_lastSkippedOffscreenSkin = 0;

QrInstance g_dynPbrInstance = nullptr;
std::unordered_map<std::string, QrMaterial> g_dynPbrCache;
std::unordered_map<const idImage *, QrMaterial> g_dynEyeballMatCache;

struct RigidLocalMeshKey
{
    const srfTriangles_t *geo = nullptr;
    bool backSided = false;
    bool twoSided = false;
    bool cutoutBias = false;
    bool useSmoothRecompute = false;

    bool operator==(const RigidLocalMeshKey &other) const
    {
        return geo == other.geo && backSided == other.backSided &&
               twoSided == other.twoSided && cutoutBias == other.cutoutBias &&
               useSmoothRecompute == other.useSmoothRecompute;
    }
};

struct RigidLocalMeshKeyHash
{
    size_t operator()(const RigidLocalMeshKey &k) const noexcept
    {
        size_t h = std::hash<const void *>{}(k.geo);
        const size_t bits = (k.backSided ? 1u : 0u) | (k.twoSided ? 2u : 0u) |
                            (k.cutoutBias ? 4u : 0u) | (k.useSmoothRecompute ? 8u : 0u);
        return h ^ (bits * 2654435761u);
    }
};

struct RigidLocalMeshEntry
{
    uint64_t fingerprint = 0ull;
    uint64_t opaqueMeshKey = 0ull;
    uint64_t nonOpaqueMeshKey = 0ull;
    std::vector<QrVertex> localVertsMeters;
    std::vector<uint32_t> indices;
    float localCentroidQu[3] = { 0.0f, 0.0f, 0.0f };
    float localAvgNormal[3] = { 0.0f, 0.0f, 0.0f };
};

struct RigidDtalCacheEntry
{
    uint64_t meshKey = 0ull;
    uint64_t settingsGeneration = 0ull;
    float modelMatrix[16] = {};
    QrMaterial lightMaterial = QR_NO_MATERIAL;
    uint32_t cluster = QR_CLUSTER_NONE;

    float truelight = 0.0f;
    float globalLightMult = 1.0f;
    float brightness = 1.0f;
    float emissionLightIntensity = 1.0f;
    int32_t dtalModelMaxPolys = 0;

    bool enabled = true;
    bool luma = false;
    float lightBrightness = 0.0f;
    bool hasLightColor = false;
    float lightColor[3] = { 1.0f, 1.0f, 1.0f };
    float lightFocus = 0.0f;
    float lightFocusSoft = 0.0f;
    bool lightProjector = false;
    bool lightShafts = false;
    float lightShaftsPower = 0.0f;
    float lightShaftsDistance = 0.0f;
    float lightShaftsFalloff = 1.0f;

    EditorMaterialEmission emission;
    bool truncatedByBudget = false;
    std::vector<EditorEmissiveLight> lights;
};

uint64_t g_nextInstancedMeshKey = 0ull;
uint64_t g_dtalCacheGeneration = 1ull;
std::unordered_map<RigidLocalMeshKey, RigidLocalMeshEntry, RigidLocalMeshKeyHash> g_rigidMeshCache;
std::unordered_map<uint64_t, RigidDtalCacheEntry> g_rigidDtalCache;

struct DynMatMetaEntry
{
    std::string normName;
    bool isToolNoDraw = false;
    const D3MaterialDef *d3Def = nullptr;
};

struct DynResolvedMatKey
{
    const idMaterial *mat = nullptr;
    bool suppressColoredEmission = false;
    bool wetMeatCap = false;

    bool operator==(const DynResolvedMatKey &other) const
    {
        return mat == other.mat && suppressColoredEmission == other.suppressColoredEmission &&
               wetMeatCap == other.wetMeatCap;
    }
};

struct DynResolvedMatKeyHash
{
    size_t operator()(const DynResolvedMatKey &k) const noexcept
    {
        return std::hash<const void *>{}(k.mat) ^ (k.suppressColoredEmission ? 0x9e3779b9u : 0u) ^
               (k.wetMeatCap ? 0x85ebca6bu : 0u);
    }
};

const D3MaterialLibrary *g_dynMatMetaLib = nullptr;
std::unordered_map<const idMaterial *, DynMatMetaEntry> g_dynMatMetaCache;

struct EmissiveModelCacheKey
{
    const idRenderModel *model = nullptr;
    const idDeclSkin *skin = nullptr;
    const idMaterial *customShader = nullptr;

    bool operator==(const EmissiveModelCacheKey &o) const
    {
        return model == o.model && skin == o.skin && customShader == o.customShader;
    }
};

struct EmissiveModelCacheKeyHash
{
    size_t operator()(const EmissiveModelCacheKey &k) const noexcept
    {
        size_t h = std::hash<const void *>{}(k.model);
        h ^= std::hash<const void *>{}(k.skin) * 0x9e3779b9u;
        h ^= std::hash<const void *>{}(k.customShader) * 0x85ebca6bu;
        return h;
    }
};

std::unordered_map<EmissiveModelCacheKey, bool, EmissiveModelCacheKeyHash> g_dynEmissiveModelCache;

struct DynWorkerScratch
{
    std::vector<QrVertex> verts;
    std::vector<uint32_t> indices;
    std::vector<uint32_t> silRemap;
    std::vector<QrVertex> meterVerts;
    std::vector<D3EyeballOutVert> eyeballVerts;
    std::vector<uint32_t> eyeballRawIndices;
    uint32_t uploadedSurfaces = 0u;
    uint32_t uploadedFpvSurfaces = 0u;
    uint32_t instancedSurfaces = 0u;
    uint32_t rigidCachedSurfaces = 0u;

    void ResetCounters()
    {
        uploadedSurfaces = 0u;
        uploadedFpvSurfaces = 0u;
        instancedSurfaces = 0u;
        rigidCachedSurfaces = 0u;
    }
};

constexpr size_t kMaxDynWorkers = 6u;
DynWorkerScratch g_dynWorkerScratch[kMaxDynWorkers];
std::vector<QrVertex> g_dtalVertsScratch;
std::vector<EditorEmissiveLight> g_dynEmissiveLights;
int32_t g_dynDtalBudget = 0;

bool ContainsAsciiLower(const std::string &lower, const char *needle)
{
    return lower.find(needle) != std::string::npos;
}

bool HasActiveAlphaTestStage(const idMaterial *mat, const D3MaterialDef *d3Def,
                             const float *shaderRegisters)
{
    if (!shaderRegisters)
    {
        return d3Def ? d3Def->hasAlphaTest : true;
    }
    const int numStages = mat->GetNumStages();
    for (int i = 0; i < numStages; ++i)
    {
        const shaderStage_t *st = mat->GetStage(i);
        if (st && st->hasAlphaTest &&
            (st->conditionRegister < 0 || shaderRegisters[st->conditionRegister] != 0.0f))
        {
            return true;
        }
    }
    return false;
}

bool IsFallbackTranslucentGlassName(const std::string &normName)
{
    if (normName.rfind("gui/", 0) == 0 || normName.rfind("guis/", 0) == 0 ||
        normName.rfind("textures/particles/", 0) == 0 ||
        normName.rfind("models/monsters/", 0) == 0 ||
        ContainsAsciiLower(normName, "keypadglass") ||
        ContainsAsciiLower(normName, "decal") || ContainsAsciiLower(normName, "stain") ||
        ContainsAsciiLower(normName, "blood") || ContainsAsciiLower(normName, "smoke") ||
        ContainsAsciiLower(normName, "spark") || ContainsAsciiLower(normName, "flare") ||
        ContainsAsciiLower(normName, "beam") || ContainsAsciiLower(normName, "muzzle"))
    {
        return false;
    }
    return ContainsAsciiLower(normName, "glass") || ContainsAsciiLower(normName, "window");
}

bool AuthoredOverridePromotesDynamicSurface(const std::string &normName,
                                           QrGeometryPassThroughType &outPassThrough)
{
    EditorMaterialParams authored;
    const bool hasAuthored = QrayScene_GetAuthoredMaterialOverride(normName, authored);
    const bool hasDtal = QrayScene_MaterialUsesAuthoredDtal(normName);
    if (!hasAuthored && !hasDtal)
    {
        return false;
    }
    if (hasAuthored)
    {
        if (authored.type == EditorMaterialType::Glass)
        {
            outPassThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT;
            return true;
        }
        if (authored.mirror)
        {
            outPassThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR;
            return true;
        }
        if (authored.type == EditorMaterialType::Water)
        {
            outPassThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT;
            return true;
        }
        if (authored.luma || authored.emissiveEnabled || !authored.emissiveBlocks.empty() ||
            !authored.baseTexture.empty() || !authored.normalTexture.empty() ||
            !authored.heightTexture.empty() || !authored.glossTexture.empty())
        {
            outPassThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
            return true;
        }
    }
    if (hasDtal)
    {
        outPassThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
        return true;
    }
    return false;
}

QrGeometryPassThroughType ClassifyDynamicPassThrough(const idMaterial *mat,
                                                      const D3MaterialDef *d3Def,
                                                      const std::string &normName,
                                                      const float *shaderRegisters,
                                                      bool &outShouldSkipAsOverlay)
{
    outShouldSkipAsOverlay = false;

    if (mat && mat->Deform() == DFRM_EYEBALL)
    {
        return QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED;
    }

    QrGeometryPassThroughType authoredPt = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    const bool authoredOverride = AuthoredOverridePromotesDynamicSurface(normName, authoredPt);

    if (d3Def)
    {
        if (d3Def->IsHelperNoDraw())
        {
            outShouldSkipAsOverlay = true;
            return QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
        }
        if (authoredOverride && authoredPt != QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE)
        {
            return authoredPt;
        }
        if (d3Def->isLightFixtureNoShadow && !authoredOverride)
        {
            outShouldSkipAsOverlay = true;
            return QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
        }
        if (d3Def->isWater)
        {
            return QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT;
        }
        if (d3Def->isGlass)
        {
            return QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT;
        }
        if (d3Def->isMirror)
        {
            return QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR;
        }
        if (d3Def->IsLitDiffuseCutoutDecal())
        {
            return QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED;
        }
        if (d3Def->IsOverlayOnly() && !authoredOverride)
        {
            outShouldSkipAsOverlay = true;
            return QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
        }
    }
    else if (authoredOverride && authoredPt != QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE)
    {
        return authoredPt;
    }

    const materialCoverage_t cov = mat->Coverage();
    if (cov == MC_PERFORATED)
    {
        return HasActiveAlphaTestStage(mat, d3Def, shaderRegisters)
                   ? QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED
                   : QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    }
    if (cov == MC_TRANSLUCENT)
    {
        if (authoredOverride)
        {
            return authoredPt;
        }
        if (ContainsAsciiLower(normName, "/water") || ContainsAsciiLower(normName, "slime"))
        {
            return QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT;
        }
        if (IsFallbackTranslucentGlassName(normName))
        {
            return QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT;
        }
        outShouldSkipAsOverlay = true;
        return QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    }
    return QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
}

bool IsPlaceholderTexture4x4(const EditorTexture &tex)
{
    return tex.width == 4u && tex.height == 4u && tex.rgba.size() == 64u &&
           tex.rgba[0] == 192u && tex.rgba[1] == 192u && tex.rgba[2] == 192u;
}

bool LoadDynamicTextureMap(EditorAssetSource &assets, const std::string &imageExpr,
                           std::vector<uint8_t> &outRgba, uint32_t &outW, uint32_t &outH)
{
    outRgba.clear();
    outW = 0u;
    outH = 0u;
    if (imageExpr.empty() || imageExpr == "_flat")
    {
        return false;
    }
    std::string normPath;
    if (!LoadD3ImageFromAssets(&assets, imageExpr, outRgba, outW, outH, normPath, nullptr) ||
        outW == 0u || outH == 0u)
    {
        outRgba.clear();
        outW = 0u;
        outH = 0u;
        return false;
    }
    return outRgba.size() >= static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u;
}

uint8_t DynamicGlossRoughnessFromPixel(const uint8_t *glossPixel)
{
    // Matches EditorMaterial.cpp SampleBakeRoughnessMetallic: max(R,G,B)/255 gloss -> 1-gloss roughness.
    const uint8_t peak = std::max({ glossPixel[0], glossPixel[1], glossPixel[2] });
    const float glossVal = static_cast<float>(peak) / 255.0f;
    const float roughness = std::clamp(1.0f - glossVal, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::clamp(roughness * 255.0f, 0.0f, 255.0f));
}

bool BuildDynamicGlossRoughnessMask(EditorAssetSource &assets, const std::string &glossExpr,
                                    uint32_t targetW, uint32_t targetH,
                                    std::vector<uint8_t> &outRoughness)
{
    outRoughness.clear();
    if (glossExpr.empty() || targetW == 0u || targetH == 0u)
    {
        return false;
    }
    std::vector<uint8_t> glossRgba;
    uint32_t glossW = 0u;
    uint32_t glossH = 0u;
    if (!LoadDynamicTextureMap(assets, glossExpr, glossRgba, glossW, glossH))
    {
        return false;
    }
    if (glossW != targetW || glossH != targetH)
    {
        std::vector<uint8_t> resampled;
        ResampleD3Rgba8(glossRgba, static_cast<int>(glossW), static_cast<int>(glossH),
                        static_cast<int>(targetW), static_cast<int>(targetH), resampled);
        glossRgba = std::move(resampled);
    }
    const size_t pixelCount = static_cast<size_t>(targetW) * static_cast<size_t>(targetH);
    if (glossRgba.size() < pixelCount * 4u)
    {
        return false;
    }
    outRoughness.resize(pixelCount);
    for (size_t i = 0; i < pixelCount; ++i)
    {
        outRoughness[i] = DynamicGlossRoughnessFromPixel(&glossRgba[i * 4u]);
    }
    return true;
}

void BakeGlassNormalAlpha(std::vector<uint8_t> &normRgba, bool &hasNorm, size_t pixelCount,
                          float glassTransparency)
{
    if (glassTransparency < 0.0f)
    {
        return;
    }
    const uint8_t alphaByte = static_cast<uint8_t>(
        std::clamp(std::lround(glassTransparency * 255.0f), 0l, 255l));
    if (!hasNorm || normRgba.size() < pixelCount * 4u)
    {
        normRgba.resize(pixelCount * 4u);
        for (size_t i = 0; i < pixelCount; ++i)
        {
            normRgba[i * 4u + 0u] = 128u;
            normRgba[i * 4u + 1u] = 128u;
            normRgba[i * 4u + 2u] = 255u;
            normRgba[i * 4u + 3u] = alphaByte;
        }
        hasNorm = true;
        return;
    }
    for (size_t i = 0; i < pixelCount; ++i)
    {
        normRgba[i * 4u + 3u] = alphaByte;
    }
}

QrMaterial CreateDynamicPbrMaterial(QrInstance inst, EditorAssetSource &assets,
                                    const D3MaterialDef &def, float glassTransparency,
                                    bool wetMeatCap = false)
{
    if (!inst)
    {
        return QR_NO_MATERIAL;
    }

    EditorTexture tex;
    const bool builtTex = BuildD3EditorTexture(&assets, def, tex) && tex.width > 0u &&
                          tex.height > 0u &&
                          tex.rgba.size() ==
                              static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height) * 4u;
    const bool missingAlbedo = (!builtTex || IsPlaceholderTexture4x4(tex));
    const std::string glossExpr =
        (!def.isGlass && !def.isMirror) ? tex.defaultGlossTexture : std::string();

    std::vector<uint8_t> normRgba;
    uint32_t normW = 0u;
    uint32_t normH = 0u;
    bool hasNorm = LoadDynamicTextureMap(assets, tex.defaultNormalTexture, normRgba, normW, normH);

    if (missingAlbedo)
    {
        if (!def.isGlass && glassTransparency < 0.0f)
        {
            return QR_NO_MATERIAL;
        }
        tex = EditorTexture{};
        tex.width = hasNorm ? normW : 4u;
        tex.height = hasNorm ? normH : 4u;
        tex.rgba.assign(static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height) * 4u, 255u);
    }

    const size_t pixelCount = static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height);
    if (hasNorm && (normW != tex.width || normH != tex.height))
    {
        std::vector<uint8_t> resampled;
        ResampleD3Rgba8(normRgba, static_cast<int>(normW), static_cast<int>(normH),
                        static_cast<int>(tex.width), static_cast<int>(tex.height), resampled);
        normRgba = std::move(resampled);
        hasNorm = (normRgba.size() >= pixelCount * 4u);
    }

    if (!glossExpr.empty())
    {
        std::vector<uint8_t> roughMask;
        if (BuildDynamicGlossRoughnessMask(assets, glossExpr, tex.width, tex.height, roughMask))
        {
            tex.roughnessMask = std::move(roughMask);
        }
        else
        {
            tex.roughnessMask.clear();
        }
    }
    if (wetMeatCap)
    {
        if (tex.roughnessMask.size() == pixelCount)
        {
            for (uint8_t &r : tex.roughnessMask)
            {
                const float raw = static_cast<float>(r) / 255.0f;
                const float wet = QrayDynamics_MakeWetMeatCapRoughness(raw);
                r = static_cast<uint8_t>(std::clamp(std::lround(wet * 255.0f), 0l, 255l));
            }
        }
        else
        {
            const uint8_t wetByte =
                static_cast<uint8_t>(std::clamp(std::lround(0.16f * 255.0f), 0l, 255l));
            tex.roughnessMask.assign(pixelCount, wetByte);
        }
    }
    tex.metallicMask.clear();

    if (def.isGlass || glassTransparency >= 0.0f)
    {
        const float effectiveTransparency =
            (glassTransparency >= 0.0f) ? glassTransparency : kDefaultDynamicGlassTransparency;
        BakeGlassNormalAlpha(normRgba, hasNorm, pixelCount, effectiveTransparency);
    }

    const bool isMirrorOnly = (def.isMirror && !def.isGlass && !def.isWater);
    const bool needsRme =
        wetMeatCap || !tex.roughnessMask.empty() || !tex.fullbright.empty() || isMirrorOnly;
    std::vector<uint8_t> rme;
    if (needsRme)
    {
        const uint8_t defaultRough =
            static_cast<uint8_t>(std::clamp(std::lround((wetMeatCap ? 0.16f : 0.7f) * 255.0f), 0l, 255l));
        rme.resize(pixelCount * 4u);
        for (size_t i = 0; i < pixelCount; ++i)
        {
            const uint8_t roughVal =
                (tex.roughnessMask.size() == pixelCount) ? tex.roughnessMask[i] : defaultRough;
            rme[i * 4u + 0u] = isMirrorOnly ? 0u : roughVal;
            rme[i * 4u + 1u] = 0u; // Metallic stays 0 for Doom 3 default PBR maps.
            rme[i * 4u + 2u] = (tex.fullbright.size() == pixelCount) ? tex.fullbright[i] : 0u;
            rme[i * 4u + 3u] = 0u;
        }
    }

    QrMaterialCreateInfo info{};
    info.size = { tex.width, tex.height };
    info.textures.pDataAlbedoAlpha = tex.rgba.data();
    info.textures.pDataRoughnessMetallicEmission = needsRme ? rme.data() : nullptr;
    info.textures.pDataNormal = hasNorm ? normRgba.data() : nullptr;
    info.filter = QR_SAMPLER_FILTER_LINEAR;
    info.addressModeU = QR_SAMPLER_ADDRESS_MODE_REPEAT;
    info.addressModeV = QR_SAMPLER_ADDRESS_MODE_REPEAT;

    QrMaterial outMat = QR_NO_MATERIAL;
    if (qrCreateMaterial(inst, &info, &outMat) != QR_SUCCESS)
    {
        return QR_NO_MATERIAL;
    }
    return outMat;
}

bool ShouldSuppressColoredEmission(const D3MaterialDef *def, const idRenderEntityLocal *entDef)
{
    if (!def || !entDef)
    {
        return false;
    }
    bool hasColoredEmissive = false;
    for (const D3MaterialStage &st : def->stages)
    {
        if (st.blend == D3MaterialStage::BlendMode::Add && st.colored)
        {
            hasColoredEmissive = true;
            break;
        }
    }
    if (!hasColoredEmissive)
    {
        return false;
    }
    const float colorPeak = std::max({
        entDef->parms.shaderParms[0],
        entDef->parms.shaderParms[1],
        entDef->parms.shaderParms[2],
    });
    return colorPeak < 0.02f;
}

struct ResolvedDynamicMaterial
{
    QrMaterial material = QR_NO_MATERIAL;
    QrMaterial lightMaterial = QR_NO_MATERIAL;
    EditorMaterialParams editorParams{};
    EditorMaterialEmission emission{};
    bool hasEditorParams = false;
};

std::unordered_map<DynResolvedMatKey, ResolvedDynamicMaterial, DynResolvedMatKeyHash>
    g_dynResolvedMatCache;

const DynMatMetaEntry &GetOrBuildDynMatMeta(const D3MaterialLibrary *matLib, const idMaterial *mat)
{
    if (matLib != g_dynMatMetaLib)
    {
        g_dynMatMetaCache.clear();
        g_dynMatMetaLib = matLib;
    }
    if (const auto it = g_dynMatMetaCache.find(mat); it != g_dynMatMetaCache.end())
    {
        return it->second;
    }
    DynMatMetaEntry entry{};
    entry.normName = NormalizeD3MaterialName(mat->GetName());
    entry.isToolNoDraw = IsDoom3ToolNoDrawMaterialName(entry.normName);
    entry.d3Def = matLib ? matLib->Find(entry.normName) : nullptr;
    return g_dynMatMetaCache.emplace(mat, std::move(entry)).first->second;
}

QrMaterial LookupStaticWorldGpuMaterial(QrInstance inst, EditorSceneRuntime &runtime,
                                        EditorAssetSource &assets, const std::string &normName,
                                        const EditorMaterialParams &tableParams)
{
    const auto resolve = [&](const std::string &texName) {
        return runtime.ResolveOrLoadTexture(inst, assets, texName, false);
    };
    const QrMaterial baked =
        runtime.materialBakes.Get(inst, normName, tableParams, runtime.scene,
                                  runtime.textureMaterials, resolve);
    if (baked != QR_NO_MATERIAL)
    {
        return baked;
    }
    int32_t texIdx = -1;
    if (!tableParams.baseTexture.empty())
    {
        texIdx = runtime.ResolveOrLoadTexture(inst, assets, tableParams.baseTexture, true);
    }
    if (texIdx < 0)
    {
        texIdx = runtime.TextureIndexByName(normName);
    }
    if (texIdx >= 0 && static_cast<size_t>(texIdx) < runtime.scene.textures.size() &&
        (static_cast<size_t>(texIdx) >= runtime.textureMaterials.size() ||
         runtime.textureMaterials[static_cast<size_t>(texIdx)] == QR_NO_MATERIAL) &&
        inst != nullptr)
    {
        texIdx = runtime.ResolveOrLoadTexture(
            inst, assets, runtime.scene.textures[static_cast<size_t>(texIdx)].name, true);
    }
    if (texIdx >= 0 && static_cast<size_t>(texIdx) < runtime.textureMaterials.size() &&
        runtime.textureMaterials[static_cast<size_t>(texIdx)] != QR_NO_MATERIAL)
    {
        return runtime.textureMaterials[static_cast<size_t>(texIdx)];
    }
    return QR_NO_MATERIAL;
}

D3LiveStageLighting MapD3StageLighting(stageLighting_t lighting)
{
    switch (lighting)
    {
    case SL_BUMP:
        return D3LiveStageLighting::Bump;
    case SL_DIFFUSE:
        return D3LiveStageLighting::Diffuse;
    case SL_SPECULAR:
        return D3LiveStageLighting::Specular;
    case SL_AMBIENT:
    default:
        return D3LiveStageLighting::Ambient;
    }
}

QrMaterial ResolveLiveStageFallbackMaterial(const idMaterial *mat, const float *shaderRegisters)
{
    const int numStages = mat->GetNumStages();
    if (numStages <= 0)
    {
        return QR_NO_MATERIAL;
    }
    std::vector<D3LiveStageDesc> stages(static_cast<size_t>(numStages));
    for (int i = 0; i < numStages; ++i)
    {
        const shaderStage_t *st = mat->GetStage(i);
        if (!st)
        {
            continue;
        }
        D3LiveStageDesc &desc = stages[static_cast<size_t>(i)];
        desc.lighting = MapD3StageLighting(st->lighting);
        desc.hasImage = (st->texture.image != nullptr);
        desc.conditionActive = (!shaderRegisters || st->conditionRegister < 0 ||
                                shaderRegisters[st->conditionRegister] != 0.0f);
        desc.isNoDrawBlend = ((st->drawStateBits & (GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS)) ==
                              (GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE));
        desc.masksColor = ((st->drawStateBits & GLS_COLORMASK) == GLS_COLORMASK);
    }

    while (true)
    {
        const int picked = PickD3LiveFallbackStageIndex(stages.data(), numStages);
        if (picked < 0)
        {
            return QR_NO_MATERIAL;
        }
        const shaderStage_t *st = mat->GetStage(picked);
        const QrMaterial imgMat =
            (st && st->texture.image) ? QrayBackend_EnsureImageMaterial(st->texture.image)
                                      : QR_NULL_HANDLE;
        if (imgMat != QR_NULL_HANDLE)
        {
            return imgMat;
        }
        stages[static_cast<size_t>(picked)].hasImage = false;
    }
}

ResolvedDynamicMaterial ResolveMaterialForDynamicSurfaceUncached(
    QrInstance inst, EditorSceneRuntime &runtime, EditorAssetSource &assets,
    const D3MaterialDef *def, const idMaterial *mat, const std::string &normName,
    bool suppressColoredEmission, const float *shaderRegisters, QrMaterial fallbackMat,
    bool &outCacheable, bool wetMeatCap)
{
    outCacheable = true;
    ResolvedDynamicMaterial out{};
    const EditorMaterialsDocument *activeDoc = QrayScene_GetActiveMaterialsDoc();

    if (!normName.empty())
    {
        if (!suppressColoredEmission && !wetMeatCap)
        {
            const int32_t tableIdx = runtime.materials.IndexOf(normName);
            if (tableIdx >= 0)
            {
                out.editorParams = runtime.materials.At(static_cast<size_t>(tableIdx));
                out.hasEditorParams = true;
                const QrMaterial staticMat =
                    LookupStaticWorldGpuMaterial(inst, runtime, assets, normName, out.editorParams);
                if (staticMat != QR_NO_MATERIAL)
                {
                    out.material = staticMat;
                    out.lightMaterial = staticMat;
                    out.emission = runtime.MaterialEmissionOf(staticMat);
                    if (!out.emission.valid)
                    {
                        int32_t albedoIdx = !out.editorParams.baseTexture.empty()
                                                ? runtime.TextureIndexByName(out.editorParams.baseTexture)
                                                : -1;
                        if (albedoIdx < 0)
                        {
                            albedoIdx = runtime.TextureIndexByName(normName);
                        }
                        const EditorTexture *albedoTex =
                            (albedoIdx >= 0 &&
                             static_cast<size_t>(albedoIdx) < runtime.scene.textures.size())
                                ? &runtime.scene.textures[static_cast<size_t>(albedoIdx)]
                                : nullptr;
                        if (IsEditorUniformFullTextureEmissive(out.editorParams, albedoTex))
                        {
                            out.emission.valid = true;
                            out.emission.uniform = true;
                            out.emission.mean = 1.0f;
                            out.emission.meanBase = 1.0f;
                            out.emission.hasGlow = false;
                            if (!ComputeEditorTextureMeanAlbedoRgb(
                                    albedoTex, out.editorParams.baseFactor, out.emission.color))
                            {
                                out.emission.color[0] = 1.0f;
                                out.emission.color[1] = 1.0f;
                                out.emission.color[2] = 1.0f;
                            }
                        }
                    }
                    return out;
                }
            }
            else if (activeDoc && activeDoc->Exists() && activeDoc->HasMaterial(normName) &&
                     g_dynMatBudget.CanBuildAnother())
            {
                const auto tDyn0 = std::chrono::steady_clock::now();
                const EditorDynamicMaterialResult dyn =
                    runtime.ResolveDynamicMaterial(inst, assets, normName, activeDoc, nullptr);
                const double dynMs = std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - tDyn0).count();
                g_dynMatBudget.RecordBuild(dynMs);
                if (dyn.hasAuthoredOverride)
                {
                    out.editorParams = dyn.params;
                    out.hasEditorParams = true;
                    out.emission = dyn.emission;
                    if (dyn.surfaceMaterial != QR_NO_MATERIAL)
                    {
                        out.material = dyn.surfaceMaterial;
                        out.lightMaterial =
                            (dyn.lightMaterial != QR_NO_MATERIAL) ? dyn.lightMaterial
                                                                  : dyn.surfaceMaterial;
                        return out;
                    }
                }
            }
        }

        std::string cacheKey = suppressColoredEmission ? (normName + "#off") : normName;
        if (wetMeatCap)
        {
            cacheKey += "#wetmeat";
        }
        bool pbrNegCached = false;
        if (const auto it = g_dynPbrCache.find(cacheKey); it != g_dynPbrCache.end())
        {
            if (it->second != QR_NO_MATERIAL)
            {
                out.material = it->second;
                return out;
            }
            pbrNegCached = true;
        }

        if (!pbrNegCached)
        {
            D3MaterialDef implicitDef;
            const D3MaterialDef *effectiveDef = def;
            if (!effectiveDef && !normName.empty())
            {
                if (const std::shared_ptr<const D3MaterialLibrary> matLib =
                        GetCachedD3MaterialLibrary(&assets))
                {
                    implicitDef = matLib->ResolveOrImplicit(normName);
                    if (!implicitDef.IsOverlayOnly() && !implicitDef.IsHelperNoDraw())
                    {
                        effectiveDef = &implicitDef;
                    }
                }
            }
            if (effectiveDef)
            {
                if (!g_dynMatBudget.CanBuildAnother())
                {
                    const QrMaterial liveFallback = ResolveLiveStageFallbackMaterial(mat, shaderRegisters);
                    out.material = (liveFallback != QR_NO_MATERIAL) ? liveFallback : fallbackMat;
                    outCacheable = false;
                    return out;
                }

                float glassTransparency = -1.0f;
                if (out.hasEditorParams && out.editorParams.type == EditorMaterialType::Glass)
                {
                    glassTransparency = out.editorParams.transparency;
                }
                else if (effectiveDef->isGlass)
                {
                    glassTransparency = kDefaultDynamicGlassTransparency;
                }

                const auto tBuild0 = std::chrono::steady_clock::now();
                QrMaterial pbrMat = QR_NO_MATERIAL;
                if (suppressColoredEmission)
                {
                    D3MaterialDef offDef = *effectiveDef;
                    offDef.emissiveMap.clear();
                    offDef.emissiveScale = 0.0f;
                    pbrMat = CreateDynamicPbrMaterial(inst, assets, offDef, glassTransparency,
                                                      wetMeatCap);
                }
                else
                {
                    pbrMat = CreateDynamicPbrMaterial(inst, assets, *effectiveDef,
                                                      glassTransparency, wetMeatCap);
                }
                const double buildMs = std::chrono::duration<double, std::milli>(
                                           std::chrono::steady_clock::now() - tBuild0).count();
                g_dynMatBudget.RecordBuild(buildMs);

                // Always store negative result too so missing-albedo animated materials
                // never re-open .pk4 archives on every frame.
                g_dynPbrCache.emplace(cacheKey, pbrMat);
                if (pbrMat != QR_NO_MATERIAL)
                {
                    out.material = pbrMat;
                    return out;
                }
            }
        }
    }

    if (!normName.empty() && !suppressColoredEmission)
    {
        if (!g_dynMatBudget.CanBuildAnother())
        {
            const QrMaterial liveFallback = ResolveLiveStageFallbackMaterial(mat, shaderRegisters);
            out.material = (liveFallback != QR_NO_MATERIAL) ? liveFallback : fallbackMat;
            outCacheable = false;
            return out;
        }
        const auto tRes0 = std::chrono::steady_clock::now();
        const EditorDynamicMaterialResult dyn =
            runtime.ResolveDynamicMaterial(inst, assets, normName, activeDoc, nullptr);
        const double resMs = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - tRes0).count();
        g_dynMatBudget.RecordBuild(resMs);
        if (dyn.hasAuthoredOverride && !out.hasEditorParams)
        {
            out.editorParams = dyn.params;
            out.hasEditorParams = true;
        }
        if (dyn.surfaceMaterial != QR_NO_MATERIAL)
        {
            out.material = dyn.surfaceMaterial;
            return out;
        }
    }

    const QrMaterial liveFallback = ResolveLiveStageFallbackMaterial(mat, shaderRegisters);
    out.material = (liveFallback != QR_NO_MATERIAL) ? liveFallback : fallbackMat;
    outCacheable = (mat != nullptr && mat->ConstantRegisters() != nullptr);
    return out;
}

QrMaterial EnsureDynamicEyeballMaterial(QrInstance inst, idImage *img)
{
    if (!inst || !img)
    {
        return QR_NO_MATERIAL;
    }
    if (g_dynPbrInstance != inst)
    {
        g_dynPbrCache.clear();
        g_dynResolvedMatCache.clear();
        g_dynEyeballMatCache.clear();
        g_dynPbrInstance = inst;
    }
    if (const auto it = g_dynEyeballMatCache.find(img); it != g_dynEyeballMatCache.end())
    {
        return it->second;
    }
    if (!img->qrayPixels && img != globalImages->cinematicImage)
    {
        img->ActuallyLoadImage(true, true);
    }
    if (!img->qrayPixels || img->qrayTexWidth <= 0 || img->qrayTexHeight <= 0)
    {
        return QR_NO_MATERIAL;
    }

    const uint32_t w = static_cast<uint32_t>(img->qrayTexWidth);
    const uint32_t h = static_cast<uint32_t>(img->qrayTexHeight);
    std::vector<uint8_t> rgba;
    std::vector<uint8_t> rme;
    BuildD3EyeballCutoutRgba(img->qrayPixels, static_cast<size_t>(w) * static_cast<size_t>(h),
                             rgba, rme);

    QrMaterialCreateInfo info{};
    info.size = { w, h };
    info.textures.pDataAlbedoAlpha = rgba.data();
    info.textures.pDataRoughnessMetallicEmission = rme.data();
    info.pRelativePath = img->imgName.c_str();
    info.filter = QR_SAMPLER_FILTER_LINEAR;
    info.addressModeU = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

    QrMaterial outMat = QR_NO_MATERIAL;
    if (qrCreateMaterial(inst, &info, &outMat) != QR_SUCCESS || outMat == QR_NO_MATERIAL)
    {
        outMat = QR_NO_MATERIAL;
    }
    g_dynEyeballMatCache.emplace(img, outMat);
    return outMat;
}

const shaderStage_t *FindActiveEyeballTextureStage(const idMaterial *mat,
                                                    const float *shaderRegisters)
{
    if (!mat)
    {
        return nullptr;
    }
    const int numStages = mat->GetNumStages();
    for (int i = 0; i < numStages; ++i)
    {
        const shaderStage_t *st = mat->GetStage(i);
        if (!st || !st->texture.image)
        {
            continue;
        }
        if (!shaderRegisters || st->conditionRegister < 0 ||
            shaderRegisters[st->conditionRegister] != 0.0f)
        {
            return st;
        }
    }
    return nullptr;
}

ResolvedDynamicMaterial ResolveMaterialForDynamicSurface(QrInstance inst,
                                                         EditorSceneRuntime &runtime,
                                                         EditorAssetSource &assets,
                                                         const D3MaterialDef *def,
                                                         const idMaterial *mat,
                                                         const std::string &normName,
                                                         const idRenderEntityLocal *entDef,
                                                         const float *shaderRegisters,
                                                         QrMaterial fallbackMat,
                                                         bool wetMeatCap = false)
{
    if (g_dynPbrInstance != inst)
    {
        g_dynPbrCache.clear();
        g_dynResolvedMatCache.clear();
        g_dynEyeballMatCache.clear();
        g_dynPbrInstance = inst;
    }

    const bool suppressColoredEmission = ShouldSuppressColoredEmission(def, entDef);
    const DynResolvedMatKey cacheKey{ mat, suppressColoredEmission, wetMeatCap };
    if (const auto it = g_dynResolvedMatCache.find(cacheKey);
        it != g_dynResolvedMatCache.end())
    {
        return it->second;
    }

    bool cacheable = false;
    ResolvedDynamicMaterial out = ResolveMaterialForDynamicSurfaceUncached(
        inst, runtime, assets, def, mat, normName, suppressColoredEmission, shaderRegisters,
        fallbackMat, cacheable, wetMeatCap);
    if (cacheable)
    {
        g_dynResolvedMatCache.emplace(cacheKey, out);
    }
    return out;
}

uint32_t ProbeDynamicBatchCluster(const EditorSceneRuntime &runtime,
                                  const idRenderEntityLocal *entDef, const float centroid[3],
                                  const float avgNormalIn[3])
{
    if (runtime.scene.nodes.empty() || runtime.scene.worldClusters.leafCluster.empty())
    {
        return 0u;
    }
    float avgN[3] = { avgNormalIn[0], avgNormalIn[1], avgNormalIn[2] };
    d3dyn::Normalize3(avgN);
    const float probes[4][3] = {
        {
            centroid[0] + avgN[0] * 2.0f,
            centroid[1] + avgN[1] * 2.0f,
            centroid[2] + avgN[2] * 2.0f,
        },
        { centroid[0], centroid[1], centroid[2] + 4.0f },
        { centroid[0], centroid[1], centroid[2] },
        {
            entDef ? entDef->parms.origin.x : centroid[0],
            entDef ? entDef->parms.origin.y : centroid[1],
            (entDef ? entDef->parms.origin.z : centroid[2]) + 16.0f,
        },
    };
    for (const auto &pt : probes)
    {
        const int32_t leaf = FindEditorSceneLeafAtPoint(runtime.scene, pt);
        if (leaf > 0 && static_cast<size_t>(leaf) < runtime.scene.worldClusters.leafCluster.size())
        {
            const uint32_t c = runtime.scene.worldClusters.leafCluster[static_cast<size_t>(leaf)];
            if (c != 0u)
            {
                return c;
            }
        }
    }
    return 0u;
}

void ApplyDynamicUploadMaterialParams(const ResolvedDynamicMaterial &resolved,
                                      QrGeometryPassThroughType passThrough,
                                      QrGeometryUploadInfo &upload)
{
    if (resolved.hasEditorParams)
    {
        QrGeometryPassThroughType derivedForApply = passThrough;
        if (derivedForApply == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR &&
            !resolved.editorParams.mirror)
        {
            derivedForApply = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
        }
        ApplyEditorMaterial(resolved.editorParams, derivedForApply, upload);
        if (upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT &&
            resolved.editorParams.type != EditorMaterialType::Glass)
        {
            upload.layerColors[1] = { { 1.0f, 1.0f, 1.0f, 0.0f } };
            upload.layerColors[2] = { { kDefaultDynamicGlassIor, 0.02f * kEditorUnitsPerMeter,
                                        0.0f, 0.0f } };
        }
        return;
    }

    if (passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT)
    {
        EditorMaterialParams defaultGlass{};
        defaultGlass.type = EditorMaterialType::Glass;
        defaultGlass.glassIor = kDefaultDynamicGlassIor;
        defaultGlass.glassThickness = 0.02f * kEditorUnitsPerMeter;
        defaultGlass.transparency = kDefaultDynamicGlassTransparency;
        defaultGlass.glassColor[0] = 1.0f;
        defaultGlass.glassColor[1] = 1.0f;
        defaultGlass.glassColor[2] = 1.0f;
        ApplyEditorMaterial(defaultGlass, passThrough, upload);
    }
    else if (passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR)
    {
        upload.flags |= QR_GEOMETRY_UPLOAD_REFL_REFR_ALBEDO_MULTIPLY_BIT;
        upload.defaultRoughness = 0.0f;
    }
}

uint64_t NextInstancedMeshKey()
{
    ++g_nextInstancedMeshKey;
    if (g_nextInstancedMeshKey == 0ull)
    {
        ++g_nextInstancedMeshKey;
    }
    return g_nextInstancedMeshKey;
}

bool SameFloat3(const float a[3], const float b[3])
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

bool SameFloat2(const float a[2], const float b[2])
{
    return a[0] == b[0] && a[1] == b[1];
}

bool SameEditorEmission(const EditorMaterialEmission &a, const EditorMaterialEmission &b)
{
    return a.valid == b.valid && a.uniform == b.uniform && SameFloat3(a.color, b.color) &&
           a.mean == b.mean && a.meanBase == b.meanBase && a.hasGlow == b.hasGlow &&
           SameFloat2(a.glowUvMin, b.glowUvMin) && SameFloat2(a.glowUvMax, b.glowUvMax) &&
           a.glowMean == b.glowMean;
}

bool MatchesRigidDtalSignature(const RigidDtalCacheEntry &entry, uint64_t meshKey,
                               const float modelMatrix[16], QrMaterial lightMaterial,
                               uint32_t cluster, const EditorRenderSettings &settings,
                               const EditorMaterialParams &params,
                               const EditorMaterialEmission &emission)
{
    return entry.settingsGeneration == g_dtalCacheGeneration &&
           entry.meshKey == meshKey &&
           entry.lightMaterial == lightMaterial &&
           entry.cluster == cluster &&
           entry.truelight == settings.truelight &&
           entry.globalLightMult == settings.globalLightMult &&
           entry.brightness == settings.brightness &&
           entry.emissionLightIntensity == settings.emissionLightIntensity &&
           entry.dtalModelMaxPolys == settings.dtalModelMaxPolys &&
           entry.enabled == params.enabled &&
           entry.luma == params.luma &&
           entry.lightBrightness == params.lightBrightness &&
           entry.hasLightColor == params.hasLightColor &&
           SameFloat3(entry.lightColor, params.lightColor) &&
           entry.lightFocus == params.lightFocus &&
           entry.lightFocusSoft == params.lightFocusSoft &&
           entry.lightProjector == params.lightProjector &&
           entry.lightShafts == params.lightShafts &&
           entry.lightShaftsPower == params.lightShaftsPower &&
           entry.lightShaftsDistance == params.lightShaftsDistance &&
           entry.lightShaftsFalloff == params.lightShaftsFalloff &&
           SameEditorEmission(entry.emission, emission) &&
           std::memcmp(entry.modelMatrix, modelMatrix, sizeof(entry.modelMatrix)) == 0;
}

void StoreRigidDtalSignature(RigidDtalCacheEntry &entry, uint64_t meshKey,
                             const float modelMatrix[16], QrMaterial lightMaterial,
                             uint32_t cluster, const EditorRenderSettings &settings,
                             const EditorMaterialParams &params,
                             const EditorMaterialEmission &emission)
{
    entry.meshKey = meshKey;
    entry.settingsGeneration = g_dtalCacheGeneration;
    std::memcpy(entry.modelMatrix, modelMatrix, sizeof(entry.modelMatrix));
    entry.lightMaterial = lightMaterial;
    entry.cluster = cluster;
    entry.truelight = settings.truelight;
    entry.globalLightMult = settings.globalLightMult;
    entry.brightness = settings.brightness;
    entry.emissionLightIntensity = settings.emissionLightIntensity;
    entry.dtalModelMaxPolys = settings.dtalModelMaxPolys;
    entry.enabled = params.enabled;
    entry.luma = params.luma;
    entry.lightBrightness = params.lightBrightness;
    entry.hasLightColor = params.hasLightColor;
    std::memcpy(entry.lightColor, params.lightColor, sizeof(entry.lightColor));
    entry.lightFocus = params.lightFocus;
    entry.lightFocusSoft = params.lightFocusSoft;
    entry.lightProjector = params.lightProjector;
    entry.lightShafts = params.lightShafts;
    entry.lightShaftsPower = params.lightShaftsPower;
    entry.lightShaftsDistance = params.lightShaftsDistance;
    entry.lightShaftsFalloff = params.lightShaftsFalloff;
    entry.emission = emission;
}

bool BuildRigidLocalMeshData(const srfTriangles_t *geo, bool backSided, bool twoSided,
                             bool cutoutBias, bool useSmoothRecompute, uint64_t fingerprint,
                             RigidLocalMeshEntry &entry)
{
    entry = RigidLocalMeshEntry{};
    if (!geo || !geo->verts || !geo->indexes || geo->numVerts <= 0 || geo->numIndexes < 3)
    {
        return false;
    }

    const size_t nVerts = static_cast<size_t>(geo->numVerts);
    const size_t nIndices = static_cast<size_t>(geo->numIndexes);

    BuildD3DynamicCcwIndices(geo->indexes, nIndices, nVerts, 1.0f, backSided, twoSided,
                             entry.indices);
    if (entry.indices.size() < 3u)
    {
        return false;
    }

    entry.localVertsMeters.resize(twoSided ? (nVerts * 2u) : nVerts);
    const float normalSign = backSided ? -1.0f : 1.0f;
    const float invVerts = (nVerts > 0u) ? (1.0f / static_cast<float>(nVerts)) : 0.0f;

    for (size_t i = 0; i < nVerts; ++i)
    {
        const idDrawVert &sv = geo->verts[i];
        QrVertex dv{};
        dv.position[0] = sv.xyz.x;
        dv.position[1] = sv.xyz.y;
        dv.position[2] = sv.xyz.z;

        if (!useSmoothRecompute)
        {
            dv.normal[0] = sv.normal.x * normalSign;
            dv.normal[1] = sv.normal.y * normalSign;
            dv.normal[2] = sv.normal.z * normalSign;
            d3dyn::Normalize3(dv.normal);
            entry.localAvgNormal[0] += dv.normal[0];
            entry.localAvgNormal[1] += dv.normal[1];
            entry.localAvgNormal[2] += dv.normal[2];
        }

        entry.localCentroidQu[0] += sv.xyz.x * invVerts;
        entry.localCentroidQu[1] += sv.xyz.y * invVerts;
        entry.localCentroidQu[2] += sv.xyz.z * invVerts;

        dv.texCoord[0] = sv.st.x;
        dv.texCoord[1] = sv.st.y;
        dv.packedColor = 0xFFFFFFFFu;
        dv.cluster = 0u;

        entry.localVertsMeters[i] = dv;
        if (twoSided)
        {
            QrVertex back = dv;
            back.normal[0] = -back.normal[0];
            back.normal[1] = -back.normal[1];
            back.normal[2] = -back.normal[2];
            entry.localVertsMeters[nVerts + i] = back;
        }
    }

    if (useSmoothRecompute)
    {
        std::vector<uint32_t> silRemap;
        ComputeD3DynamicSmoothNormals(entry.localVertsMeters, nVerts, geo->indexes, nIndices,
                                      geo->silIndexes, geo->silIndexes ? nIndices : 0u,
                                      entry.indices, twoSided, &silRemap);
        for (size_t i = 0; i < nVerts; ++i)
        {
            entry.localAvgNormal[0] += entry.localVertsMeters[i].normal[0];
            entry.localAvgNormal[1] += entry.localVertsMeters[i].normal[1];
            entry.localAvgNormal[2] += entry.localVertsMeters[i].normal[2];
        }
    }
    d3dyn::Normalize3(entry.localAvgNormal);

    constexpr float kDynCutoutDecalBiasUnits = 0.04f;
    const float invUnitsPerMeter = 1.0f / kEditorUnitsPerMeter;
    for (QrVertex &dv : entry.localVertsMeters)
    {
        if (cutoutBias)
        {
            dv.position[0] += dv.normal[0] * kDynCutoutDecalBiasUnits;
            dv.position[1] += dv.normal[1] * kDynCutoutDecalBiasUnits;
            dv.position[2] += dv.normal[2] * kDynCutoutDecalBiasUnits;
        }
        dv.position[0] *= invUnitsPerMeter;
        dv.position[1] *= invUnitsPerMeter;
        dv.position[2] *= invUnitsPerMeter;
    }

    entry.fingerprint = fingerprint;
    return true;
}

const RigidLocalMeshEntry *GetOrBuildRigidLocalMesh(const srfTriangles_t *geo, bool backSided,
                                                    bool twoSided, bool cutoutBias,
                                                    bool useSmoothRecompute)
{
    if (!geo || !geo->verts || !geo->indexes || geo->numVerts <= 0 || geo->numIndexes < 3)
    {
        return nullptr;
    }

    const size_t nVerts = static_cast<size_t>(geo->numVerts);
    const size_t nIndices = static_cast<size_t>(geo->numIndexes);
    const uint64_t fp = ComputeD3RigidMeshFingerprint(
        nVerts, nIndices, geo->verts, geo->indexes, geo->verts[0].xyz.ToFloatPtr(),
        geo->verts[nVerts / 2u].xyz.ToFloatPtr(), geo->verts[nVerts - 1u].xyz.ToFloatPtr());

    const RigidLocalMeshKey key{ geo, backSided, twoSided, cutoutBias, useSmoothRecompute };
    if (const auto it = g_rigidMeshCache.find(key);
        it != g_rigidMeshCache.end() && it->second.fingerprint == fp &&
        it->second.opaqueMeshKey != 0ull && it->second.indices.size() >= 3u)
    {
        return &it->second;
    }

    if (!geo->tangentsCalculated && !useSmoothRecompute)
    {
        R_DeriveTangents(const_cast<srfTriangles_t *>(geo), false);
    }

    RigidLocalMeshEntry entry;
    if (!BuildRigidLocalMeshData(geo, backSided, twoSided, cutoutBias, useSmoothRecompute, fp, entry))
    {
        return nullptr;
    }
    entry.opaqueMeshKey = NextInstancedMeshKey();
    entry.nonOpaqueMeshKey = NextInstancedMeshKey();
    RigidLocalMeshEntry &stored = g_rigidMeshCache[key];
    stored = std::move(entry);
    return &stored;
}

void EmitRigidCachedDynamicDtal(uint64_t surfaceUid, const RigidLocalMeshEntry &rigid,
                                uint32_t batchCluster, const float modelMatrix[16],
                                const EditorRenderSettings &settings,
                                const ResolvedDynamicMaterial &resolved, uint64_t dtalBaseUid,
                                int32_t &budgetRemaining,
                                std::vector<EditorEmissiveLight> &outLights)
{
    if (budgetRemaining <= 0)
    {
        return;
    }
    const QrMaterial lightMat =
        (resolved.lightMaterial != QR_NO_MATERIAL) ? resolved.lightMaterial : resolved.material;
    RigidDtalCacheEntry &cacheEntry = g_rigidDtalCache[surfaceUid];
    if (MatchesRigidDtalSignature(cacheEntry, rigid.opaqueMeshKey, modelMatrix, lightMat,
                                  batchCluster, settings, resolved.editorParams, resolved.emission) &&
        !cacheEntry.truncatedByBudget &&
        cacheEntry.lights.size() <= static_cast<size_t>(budgetRemaining))
    {
        if (!cacheEntry.lights.empty())
        {
            outLights.insert(outLights.end(), cacheEntry.lights.begin(),
                             cacheEntry.lights.end());
            budgetRemaining -= static_cast<int32_t>(cacheEntry.lights.size());
        }
        return;
    }

    // BuildEditorDynamicMeshAreaLights expects vertices in Quake world units before
    // UploadEditorEmissiveLights calls EditorMetersAreaLight once at the boundary.
    g_dtalVertsScratch.resize(rigid.localVertsMeters.size());
    for (size_t i = 0; i < rigid.localVertsMeters.size(); ++i)
    {
        const QrVertex &lv = rigid.localVertsMeters[i];
        const float localQu[3] = {
            lv.position[0] * kEditorUnitsPerMeter,
            lv.position[1] * kEditorUnitsPerMeter,
            lv.position[2] * kEditorUnitsPerMeter,
        };
        QrVertex &wv = g_dtalVertsScratch[i];
        TransformD3Point(modelMatrix, localQu, wv.position);
        TransformD3NormalInverseTranspose(modelMatrix, lv.normal, wv.normal);
        wv.texCoord[0] = lv.texCoord[0];
        wv.texCoord[1] = lv.texCoord[1];
        wv.packedColor = lv.packedColor;
        wv.cluster = batchCluster;
    }

    uint64_t nextUid = dtalBaseUid;
    EditorDynamicMeshDtalRequest req{};
    req.settings = &settings;
    req.params = &resolved.editorParams;
    req.lightMaterial = lightMat;
    req.emission = resolved.emission;
    req.vertices = &g_dtalVertsScratch;
    req.indices = &rigid.indices;
    req.cluster = batchCluster;
    req.budgetRemaining = &budgetRemaining;
    req.nextUniqueId = &nextUid;

    const size_t before = outLights.size();
    BuildEditorDynamicMeshAreaLights(req, outLights);
    cacheEntry.lights.assign(outLights.begin() + static_cast<ptrdiff_t>(before),
                             outLights.end());
    cacheEntry.truncatedByBudget = (budgetRemaining <= 0);
    StoreRigidDtalSignature(cacheEntry, rigid.opaqueMeshKey, modelMatrix, lightMat, batchCluster,
                            settings, resolved.editorParams, resolved.emission);
}

void FinalizeDynamicSurfaceEmissionAndFlags(const EditorSceneRuntime &runtime,
                                           const D3MaterialDef *d3Def,
                                           const idRenderEntityLocal *entDef, uint32_t entIdx,
                                           bool isEyeball, bool surfDtalEnabled,
                                           bool emitOverlayDtalOnly, bool explicitDtal,
                                           bool emitDynamicDtal,
                                           const ResolvedDynamicMaterial &resolved,
                                           QrGeometryUploadInfo &upload)
{
    const bool suppressColoredEmis = ShouldSuppressColoredEmission(d3Def, entDef);
    const bool hasUnauthoredAddOverlay =
        (d3Def != nullptr && !d3Def->diffuseMap.empty() && !d3Def->emissiveMap.empty() &&
         !d3Def->IsOverlayOnly() && !d3Def->IsNonLightDecal());
    const bool isOverlayOnlyD3 = isEyeball || (d3Def != nullptr && d3Def->IsOverlayOnly());
    const bool hasColorEmissive =
        (resolved.hasEditorParams && resolved.editorParams.hasColorEmissive);
    const bool hasAuthoredSelfEmission =
        (resolved.hasEditorParams && resolved.editorParams.emissiveEnabled &&
         (!resolved.editorParams.emissiveTexture.empty() || resolved.editorParams.luma ||
          resolved.editorParams.hasColorEmissive));

    D3DynamicEmissionPolicyInput emisPolicy{};
    emisPolicy.emitDynamicDtal = emitDynamicDtal;
    emisPolicy.surfDtalEnabled = surfDtalEnabled;
    emisPolicy.suppressColoredEmission = suppressColoredEmis || isEyeball;
    emisPolicy.truelightEnabled = (runtime.settings.truelight > 0.0f);
    emisPolicy.emissiveNeeEnabled = runtime.settings.emissiveNee;
    emisPolicy.explicitDtal = explicitDtal;
    emisPolicy.hasUnauthoredAddOverlay = hasUnauthoredAddOverlay;
    emisPolicy.hasColorEmissive = hasColorEmissive;
    emisPolicy.hasAuthoredSelfEmission = hasAuthoredSelfEmission;
    emisPolicy.isOverlayOnlyD3 = isOverlayOnlyD3;
    if (ShouldSetD3DynamicEmissionRayOnly(emisPolicy))
    {
        upload.flags |= QR_GEOMETRY_UPLOAD_EMISSION_RAY_ONLY_BIT;
    }

    if (emitOverlayDtalOnly)
    {
        // Keep dynamic overlay light fixtures visible in mirror/glossy reflections behind the camera
        // without double-rendering on primary rays or adding un-sampled bounce emission.
        upload.visibilityType = QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON_VIEWER;
        upload.passThroughType = QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED;
        upload.flags &= ~QR_GEOMETRY_UPLOAD_EMISSION_RAY_ONLY_BIT;
    }
    else if (upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE &&
             upload.visibilityType != QR_GEOMETRY_VISIBILITY_TYPE_SKY)
    {
        const idRenderModel *hModel = entDef ? entDef->parms.hModel : nullptr;
        const dynamicModel_t dm = hModel ? hModel->IsDynamicModel() : DM_STATIC;
        const bool isStaticModel = (hModel != nullptr && dm == DM_STATIC);
        const bool isSkinnedOrCached = (hModel != nullptr && (dm == DM_CONTINUOUS || dm == DM_CACHED));
        if (QrayDynamics_ShouldReceiveDecals(isStaticModel, isSkinnedOrCached,
                                             entDef ? entDef->parms.allowSurfaceInViewID : 0,
                                             entDef ? entDef->parms.weaponDepthHack : false) &&
            upload.visibilityType == QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0)
        {
            upload.flags |= QR_GEOMETRY_UPLOAD_RECEIVE_DECALS_BIT;
            upload.stainObjectId = entIdx + 1u;
        }
    }
}

bool IsD3DynamicSkyMaterial(const idMaterial *mat, const D3MaterialDef *d3Def)
{
    if (!mat)
    {
        return false;
    }
    if (mat->IsPortalSky() || mat->GetSort() == static_cast<float>(SS_PORTAL_SKY))
    {
        return true;
    }
    if (d3Def && d3Def->isSky)
    {
        return true;
    }
    const int numStages = mat->GetNumStages();
    for (int s = 0; s < numStages; ++s)
    {
        const shaderStage_t *st = mat->GetStage(s);
        if (st &&
            (st->texture.texgen == TG_SKYBOX_CUBE || st->texture.texgen == TG_WOBBLESKY_CUBE))
        {
            return true;
        }
    }
    return false;
}

void ComputeEntityDistAndRadius(const idRenderEntityLocal *entDef, const idVec3 &camOrg,
                                float &outDist, float &outRadius)
{
    if (!entDef)
    {
        outDist = 0.0f;
        outRadius = 32.0f;
        return;
    }
    if (!entDef->referenceBounds.IsCleared())
    {
        const idVec3 localCenter = entDef->referenceBounds.GetCenter();
        const idVec3 worldCenter = entDef->parms.origin + entDef->parms.axis * localCenter;
        const float sx = entDef->parms.axis[0].Length();
        const float sy = entDef->parms.axis[1].Length();
        const float sz = entDef->parms.axis[2].Length();
        const float maxScale = std::max(1.0f, std::max(sx, std::max(sy, sz)));
        outRadius = std::max(0.0f, entDef->referenceBounds.GetRadius() * maxScale);
        outDist = (worldCenter - camOrg).Length();
        return;
    }
    outRadius = 32.0f;
    outDist = (entDef->parms.origin - camOrg).Length();
}

struct PreparedDynSurfaceTask
{
    const idMaterial *mat = nullptr;
    const srfTriangles_t *geo = nullptr;
    const idRenderEntityLocal *entDef = nullptr;
    float modelMatrix[16]{};
    const float *directShaderRegs = nullptr;
    size_t evalRegsOffset = SIZE_MAX;

    const D3MaterialDef *d3Def = nullptr;
    std::string normName;
    QrGeometryPassThroughType passThrough = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    bool isDynamicSky = false;
    bool isEyeball = false;
    bool emitOverlayDtalOnly = false;
    bool useSmoothRecompute = false;
    bool backSided = false;
    bool twoSided = false;
    bool cutoutBias = false;
    bool exactNormals = false;
    bool wetMeatCap = false;
    float det = 1.0f;

    const shaderStage_t *eyeballStage = nullptr;
    QrMaterial eyeballQrMat = QR_NO_MATERIAL;
    const RigidLocalMeshEntry *rigidCached = nullptr;
    float rigidCentroid[3]{};
    float rigidAvgNormal[3]{};
    uint32_t rigidBatchCluster = 0u;
    bool rigidSurfDtalEnabled = true;

    ResolvedDynamicMaterial resolved{};
    uint64_t explicitUid = 0ull;
    uint32_t entIdx = 0u;
    uint32_t batchIdx = 0u;
    int viewId = 0;
    float dynDtalFade = 1.0f;
    bool explicitDtal = false;
    bool emitDynamicDtal = false;
    bool dtalCulled = false;
    bool rigidDtalPrepared = false;
    bool isVisibleInView = false;
    float camDistSq = 0.0f;
};

bool PrepareDynamicSurfaceTask(
    QrInstance inst, EditorSceneRuntime &runtime, EditorAssetSource &assets,
    const D3MaterialLibrary *matLib, const idMaterial *mat,
    const srfTriangles_t *geo, const float modelMatrix[16],
    const idRenderEntityLocal *entDef, const viewDef_t *vd,
    const float *directShaderRegs, size_t evalRegsOffset,
    uint32_t batchIdx, bool isRigidStaticGeo, QrMaterial fallbackMat,
    float dynDtalFade, int32_t dtalBudgetLimit,
    PreparedDynSurfaceTask &outTask,
    std::vector<EditorEmissiveLight> &outRigidDtalChunk,
    uint64_t explicitUid = 0ull, bool exactNormals = false,
    bool wetMeatCap = false)
{
    if (!mat || !geo || !geo->verts || !geo->indexes || geo->numVerts <= 0 || geo->numIndexes < 3 ||
        !mat->IsDrawn() || mat->IsFogLight() || mat->IsBlendLight() || mat->HasGui() ||
        mat->Spectrum() != 0)
    {
        return false;
    }
    if (QrayDynamics_IsNonTracedFxDeform(static_cast<int>(mat->Deform())))
    {
        return false;
    }

    const DynMatMetaEntry &matMeta = GetOrBuildDynMatMeta(matLib, mat);
    const bool isDynamicSky = IsD3DynamicSkyMaterial(mat, matMeta.d3Def);
    if (matMeta.isToolNoDraw && !isDynamicSky)
    {
        return false;
    }

    const std::string &normName = matMeta.normName;
    const D3MaterialDef *d3Def = matMeta.d3Def;
    const bool isEyeball = !isDynamicSky && (mat->Deform() == DFRM_EYEBALL);
    bool skipOverlay = false;
    const QrGeometryPassThroughType passThrough =
        isDynamicSky
            ? QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE
            : ClassifyDynamicPassThrough(mat, d3Def, normName, directShaderRegs, skipOverlay);
    const bool emitOverlayDtalOnly =
        !isDynamicSky && skipOverlay && d3Def != nullptr && !d3Def->IsHelperNoDraw() &&
        d3Def->IsOverlayOnly() && QrayScene_MaterialUsesAuthoredDtal(normName);
    if (skipOverlay && !emitOverlayDtalOnly)
    {
        return false;
    }
    if (mat->GetSort() >= static_cast<float>(SS_POST_PROCESS) &&
        passThrough != QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT)
    {
        return false;
    }

    const bool useSmoothRecompute = !isEyeball && (geo->dominantTris != nullptr);
    const bool backSided = (mat->GetCullType() == CT_BACK_SIDED);
    const bool twoSided = (mat->GetCullType() == CT_TWO_SIDED || mat->ShouldCreateBackSides());
    const bool cutoutBias = !isEyeball && (d3Def && d3Def->IsLitDiffuseCutoutDecal());
    const float det = ComputeD3ModelMatrixDet(modelMatrix);

    outTask = PreparedDynSurfaceTask{};
    outTask.mat = mat;
    outTask.geo = geo;
    outTask.entDef = entDef;
    std::memcpy(outTask.modelMatrix, modelMatrix, sizeof(outTask.modelMatrix));
    outTask.directShaderRegs = directShaderRegs;
    outTask.evalRegsOffset = evalRegsOffset;
    outTask.d3Def = d3Def;
    outTask.normName = normName;
    outTask.passThrough = passThrough;
    outTask.isDynamicSky = isDynamicSky;
    outTask.isEyeball = isEyeball;
    outTask.emitOverlayDtalOnly = emitOverlayDtalOnly;
    outTask.useSmoothRecompute = useSmoothRecompute;
    outTask.backSided = backSided;
    outTask.twoSided = twoSided;
    outTask.cutoutBias = cutoutBias;
    outTask.det = det;
    outTask.entIdx = entDef ? static_cast<uint32_t>(std::max(0, entDef->index)) : 0u;
    outTask.batchIdx = batchIdx;
    outTask.viewId = vd ? vd->renderView.viewID : 0;
    outTask.dynDtalFade = dynDtalFade;

    if (isEyeball)
    {
        outTask.eyeballStage = FindActiveEyeballTextureStage(mat, directShaderRegs);
        if (!outTask.eyeballStage)
        {
            return false;
        }
        outTask.eyeballQrMat = EnsureDynamicEyeballMaterial(inst, outTask.eyeballStage->texture.image);
        if (outTask.eyeballQrMat == QR_NO_MATERIAL)
        {
            return false;
        }
        if (!geo->tangentsCalculated)
        {
            R_DeriveTangents(const_cast<srfTriangles_t *>(geo), false);
        }
        outTask.resolved.material = outTask.eyeballQrMat;
    }
    else
    {
        if (IsD3RigidInstancingEligible(isRigidStaticGeo, false, false, true, det, passThrough, 0u))
        {
            outTask.rigidCached = GetOrBuildRigidLocalMesh(geo, backSided, twoSided, cutoutBias,
                                                           useSmoothRecompute);
            if (!outTask.rigidCached)
            {
                return false;
            }
            TransformD3Point(modelMatrix, outTask.rigidCached->localCentroidQu, outTask.rigidCentroid);
            TransformD3NormalInverseTranspose(modelMatrix, outTask.rigidCached->localAvgNormal,
                                              outTask.rigidAvgNormal);
            bool surfRenderEnabled = true;
            bool surfDtalEnabled = true;
            QrayScene_ResolveDynamicSurfaceOverride(normName, outTask.rigidCentroid,
                                                    surfRenderEnabled, surfDtalEnabled);
            if (!surfRenderEnabled)
            {
                return false;
            }
            outTask.rigidSurfDtalEnabled = surfDtalEnabled;
            outTask.rigidBatchCluster = ProbeDynamicBatchCluster(
                runtime, entDef, outTask.rigidCentroid, outTask.rigidAvgNormal);
        }
        else if (!geo->tangentsCalculated && !useSmoothRecompute)
        {
            R_DeriveTangents(const_cast<srfTriangles_t *>(geo), false);
        }

        outTask.resolved = ResolveMaterialForDynamicSurface(
            inst, runtime, assets, d3Def, mat, normName, entDef, directShaderRegs, fallbackMat,
            wetMeatCap);
        if (outTask.resolved.hasEditorParams && !outTask.resolved.editorParams.enabled)
        {
            return false;
        }
    }
    outTask.explicitUid = explicitUid;
    outTask.exactNormals = exactNormals;
    outTask.wetMeatCap = wetMeatCap;

    const QrGeometryPrimaryVisibilityType visType = isDynamicSky
        ? QR_GEOMETRY_VISIBILITY_TYPE_SKY
        : ClassifyD3EntityVisibility(
              entDef ? entDef->parms.weaponDepthHack : false,
              entDef ? entDef->parms.allowSurfaceInViewID : 0,
              entDef ? entDef->parms.suppressSurfaceInViewID : 0,
              outTask.viewId);
    const bool suppressColoredEmis = ShouldSuppressColoredEmission(d3Def, entDef);
    outTask.explicitDtal =
        !isEyeball && !suppressColoredEmis && outTask.rigidSurfDtalEnabled &&
        outTask.resolved.hasEditorParams &&
        EditorSurfaceUsesDtalLighting(runtime.settings.truelight, outTask.resolved.editorParams) &&
        outTask.resolved.editorParams.lightBrightness > 0.0f;
    outTask.emitDynamicDtal =
        outTask.explicitDtal && runtime.settings.modelLights && !isDynamicSky &&
        (visType == QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0);

    if (outTask.emitDynamicDtal && dynDtalFade <= 0.0f)
    {
        outTask.dtalCulled = true;
    }
    else if (outTask.rigidCached && outTask.emitDynamicDtal && dtalBudgetLimit > 0)
    {
        int32_t localBudget = dtalBudgetLimit;
        const uint64_t surfaceUid = ComputeD3DynamicSurfaceUid(outTask.entIdx, batchIdx);
        const uint64_t batchAreaLightUid = ComputeD3DynamicDtalUid(outTask.entIdx, batchIdx);
        EmitRigidCachedDynamicDtal(surfaceUid, *outTask.rigidCached, outTask.rigidBatchCluster,
                                   modelMatrix, runtime.settings, outTask.resolved,
                                   batchAreaLightUid, localBudget, outRigidDtalChunk);
        outTask.rigidDtalPrepared = true;
    }

    return true;
}

bool ExecutePreparedDynamicSurfaceTask(
    QrInstance inst, const EditorSceneRuntime &runtime,
    const PreparedDynSurfaceTask &task, const std::vector<float> &evalRegsPool,
    int32_t dtalBudgetLimit, DynWorkerScratch &scratch,
    std::vector<EditorEmissiveLight> &outDtalChunk)
{
    const float *shaderRegisters =
        (task.evalRegsOffset != SIZE_MAX)
            ? (evalRegsPool.data() + task.evalRegsOffset)
            : task.directShaderRegs;
    const srfTriangles_t *geo = task.geo;
    const idRenderEntityLocal *entDef = task.entDef;
    const float *modelMatrix = task.modelMatrix;
    const RigidLocalMeshEntry *rigidCached = task.rigidCached;

    float centroid[3] = { 0.0f, 0.0f, 0.0f };
    float avgVertNormal[3] = { 0.0f, 0.0f, 0.0f };

    if (task.isEyeball)
    {
        if (!BuildD3EyeballDeformGeometry(geo->verts, static_cast<size_t>(geo->numVerts),
                                          geo->indexes, static_cast<size_t>(geo->numIndexes),
                                          scratch.eyeballVerts, scratch.eyeballRawIndices))
        {
            return false;
        }

        float texMat[16]{};
        const bool hasTexMat =
            (task.eyeballStage && task.eyeballStage->texture.hasMatrix && shaderRegisters != nullptr);
        if (hasTexMat)
        {
            RB_GetShaderTextureMatrix(shaderRegisters, &task.eyeballStage->texture, texMat);
        }

        const size_t nEyeVerts = scratch.eyeballVerts.size();
        scratch.verts.resize(task.twoSided ? (nEyeVerts * 2u) : nEyeVerts);
        const float invVerts = 1.0f / static_cast<float>(nEyeVerts);
        constexpr float kEyeballOutwardBiasUnits = 0.06f;

        for (size_t i = 0; i < nEyeVerts; ++i)
        {
            const D3EyeballOutVert &ev = scratch.eyeballVerts[i];
            QrVertex dv{};
            const float localN[3] = { ev.normal[0], ev.normal[1], ev.normal[2] };
            TransformD3NormalInverseTranspose(modelMatrix, localN, dv.normal);
            if (task.backSided)
            {
                dv.normal[0] = -dv.normal[0];
                dv.normal[1] = -dv.normal[1];
                dv.normal[2] = -dv.normal[2];
            }

            dv.position[0] = modelMatrix[0] * ev.xyz[0] + modelMatrix[4] * ev.xyz[1] +
                             modelMatrix[8] * ev.xyz[2] + modelMatrix[12] +
                             dv.normal[0] * kEyeballOutwardBiasUnits;
            dv.position[1] = modelMatrix[1] * ev.xyz[0] + modelMatrix[5] * ev.xyz[1] +
                             modelMatrix[9] * ev.xyz[2] + modelMatrix[13] +
                             dv.normal[1] * kEyeballOutwardBiasUnits;
            dv.position[2] = modelMatrix[2] * ev.xyz[0] + modelMatrix[6] * ev.xyz[1] +
                             modelMatrix[10] * ev.xyz[2] + modelMatrix[14] +
                             dv.normal[2] * kEyeballOutwardBiasUnits;

            avgVertNormal[0] += dv.normal[0];
            avgVertNormal[1] += dv.normal[1];
            avgVertNormal[2] += dv.normal[2];
            centroid[0] += dv.position[0] * invVerts;
            centroid[1] += dv.position[1] * invVerts;
            centroid[2] += dv.position[2] * invVerts;

            float u = ev.st[0];
            float v = ev.st[1];
            if (hasTexMat)
            {
                const float nu = texMat[0] * u + texMat[4] * v + texMat[12];
                const float nv = texMat[1] * u + texMat[5] * v + texMat[13];
                u = nu;
                v = nv;
            }
            dv.texCoord[0] = u;
            dv.texCoord[1] = v;
            dv.packedColor = 0xFFFFFFFFu;
            dv.cluster = 0u;

            scratch.verts[i] = dv;
            if (task.twoSided)
            {
                QrVertex back = dv;
                back.normal[0] = -back.normal[0];
                back.normal[1] = -back.normal[1];
                back.normal[2] = -back.normal[2];
                scratch.verts[nEyeVerts + i] = back;
            }
        }

        BuildD3DynamicCcwIndices(scratch.eyeballRawIndices.data(),
                                 scratch.eyeballRawIndices.size(), nEyeVerts, task.det,
                                 task.backSided, task.twoSided, scratch.indices);
        if (scratch.indices.size() < 3u)
        {
            return false;
        }
    }
    else if (rigidCached)
    {
        centroid[0] = task.rigidCentroid[0];
        centroid[1] = task.rigidCentroid[1];
        centroid[2] = task.rigidCentroid[2];
        avgVertNormal[0] = task.rigidAvgNormal[0];
        avgVertNormal[1] = task.rigidAvgNormal[1];
        avgVertNormal[2] = task.rigidAvgNormal[2];
    }
    else
    {
        const size_t nVerts = static_cast<size_t>(geo->numVerts);
        const size_t nIndices = static_cast<size_t>(geo->numIndexes);
        scratch.verts.resize(task.twoSided ? (nVerts * 2u) : nVerts);

        const float invVerts = (nVerts > 0u) ? (1.0f / static_cast<float>(nVerts)) : 0.0f;

        for (size_t i = 0; i < nVerts; ++i)
        {
            const idDrawVert &sv = geo->verts[i];
            QrVertex dv{};
            dv.position[0] = modelMatrix[0] * sv.xyz.x + modelMatrix[4] * sv.xyz.y +
                             modelMatrix[8] * sv.xyz.z + modelMatrix[12];
            dv.position[1] = modelMatrix[1] * sv.xyz.x + modelMatrix[5] * sv.xyz.y +
                             modelMatrix[9] * sv.xyz.z + modelMatrix[13];
            dv.position[2] = modelMatrix[2] * sv.xyz.x + modelMatrix[6] * sv.xyz.y +
                             modelMatrix[10] * sv.xyz.z + modelMatrix[14];

            if (!task.useSmoothRecompute)
            {
                const float localN[3] = { sv.normal.x, sv.normal.y, sv.normal.z };
                TransformD3NormalInverseTranspose(modelMatrix, localN, dv.normal);
                if (task.backSided)
                {
                    dv.normal[0] = -dv.normal[0];
                    dv.normal[1] = -dv.normal[1];
                    dv.normal[2] = -dv.normal[2];
                }
                avgVertNormal[0] += dv.normal[0];
                avgVertNormal[1] += dv.normal[1];
                avgVertNormal[2] += dv.normal[2];
            }

            centroid[0] += dv.position[0] * invVerts;
            centroid[1] += dv.position[1] * invVerts;
            centroid[2] += dv.position[2] * invVerts;

            dv.texCoord[0] = sv.st.x;
            dv.texCoord[1] = sv.st.y;
            dv.packedColor = 0xFFFFFFFFu;
            dv.cluster = 0u;

            scratch.verts[i] = dv;
            if (task.twoSided)
            {
                QrVertex back = dv;
                back.normal[0] = -back.normal[0];
                back.normal[1] = -back.normal[1];
                back.normal[2] = -back.normal[2];
                scratch.verts[nVerts + i] = back;
            }
        }

        BuildD3DynamicCcwIndices(geo->indexes, nIndices, nVerts, task.det,
                                 task.backSided, task.twoSided, scratch.indices);
        if (scratch.indices.size() < 3u)
        {
            return false;
        }

        if (task.useSmoothRecompute)
        {
            ComputeD3DynamicSmoothNormals(scratch.verts, nVerts, geo->indexes, nIndices,
                                          geo->silIndexes, geo->silIndexes ? nIndices : 0u,
                                          scratch.indices, task.twoSided, &scratch.silRemap);
            for (size_t i = 0; i < nVerts; ++i)
            {
                avgVertNormal[0] += scratch.verts[i].normal[0];
                avgVertNormal[1] += scratch.verts[i].normal[1];
                avgVertNormal[2] += scratch.verts[i].normal[2];
            }
        }

        if (task.cutoutBias)
        {
            constexpr float kDynCutoutDecalBiasUnits = 0.04f;
            for (QrVertex &dv : scratch.verts)
            {
                dv.position[0] += dv.normal[0] * kDynCutoutDecalBiasUnits;
                dv.position[1] += dv.normal[1] * kDynCutoutDecalBiasUnits;
                dv.position[2] += dv.normal[2] * kDynCutoutDecalBiasUnits;
            }
        }
    }

    bool surfDtalEnabled = task.rigidSurfDtalEnabled;
    uint32_t batchCluster = task.rigidBatchCluster;
    if (!rigidCached)
    {
        bool surfRenderEnabled = true;
        QrayScene_ResolveDynamicSurfaceOverride(task.normName, centroid,
                                                surfRenderEnabled, surfDtalEnabled);
        if (!surfRenderEnabled)
        {
            return false;
        }
        batchCluster = ProbeDynamicBatchCluster(runtime, entDef, centroid, avgVertNormal);
        if (batchCluster != 0u)
        {
            for (QrVertex &dv : scratch.verts)
            {
                dv.cluster = batchCluster;
            }
        }
    }

    const uint64_t uid =
        task.explicitUid ? task.explicitUid : ComputeD3DynamicSurfaceUid(task.entIdx, task.batchIdx);

    QrGeometryUploadInfo upload{};
    upload.uniqueID = uid;
    // Smooth vertex normals provided on MD5; meat caps use exact face normals.
    upload.flags = task.exactNormals ? QR_GEOMETRY_UPLOAD_EXACT_NORMALS_BIT : 0u;
    upload.geomType = QR_GEOMETRY_TYPE_DYNAMIC;
    upload.passThroughType = task.passThrough;
    upload.visibilityType = task.isDynamicSky
        ? QR_GEOMETRY_VISIBILITY_TYPE_SKY
        : ClassifyD3EntityVisibility(
              entDef ? entDef->parms.weaponDepthHack : false,
              entDef ? entDef->parms.allowSurfaceInViewID : 0,
              entDef ? entDef->parms.suppressSurfaceInViewID : 0,
              task.viewId);
    const bool isTrueFpv =
        (upload.visibilityType == QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON_VIEWER);

    upload.layerColors[0] = { { 1.0f, 1.0f, 1.0f, 1.0f } };
    upload.layerBlendingTypes[0] = QR_GEOMETRY_MATERIAL_BLEND_TYPE_OPAQUE;
    upload.texCoordScale[0] = 1.0f;
    upload.texCoordScale[1] = 1.0f;
    upload.defaultRoughness = task.wetMeatCap ? 0.16f : (task.isEyeball ? 0.08f : 0.7f);
    upload.defaultMetallicity = 0.0f;
    upload.geomMaterial.layerMaterials[0] = task.resolved.material;

    if (rigidCached)
    {
        upload.vertexCount = static_cast<uint32_t>(rigidCached->localVertsMeters.size());
        upload.pVertices = rigidCached->localVertsMeters.data();
        upload.indexCount = static_cast<uint32_t>(rigidCached->indices.size());
        upload.pIndices = rigidCached->indices.data();
        upload.transform = BuildD3InstancedTransformMeters(modelMatrix, kEditorUnitsPerMeter);
        upload.clusterOverride = batchCluster;
    }
    else
    {
        upload.vertexCount = static_cast<uint32_t>(scratch.verts.size());
        upload.pVertices = scratch.verts.data();
        upload.indexCount = static_cast<uint32_t>(scratch.indices.size());
        upload.pIndices = scratch.indices.data();
        upload.transform.matrix[0][0] = 1.0f;
        upload.transform.matrix[1][1] = 1.0f;
        upload.transform.matrix[2][2] = 1.0f;
    }

    if (!task.isEyeball)
    {
        ApplyDynamicUploadMaterialParams(task.resolved, task.passThrough, upload);
        if (task.wetMeatCap)
        {
            upload.defaultRoughness = 0.16f;
        }
    }

    const bool emitDynamicDtal =
        !task.isEyeball && task.explicitDtal && surfDtalEnabled &&
        runtime.settings.modelLights && !task.isDynamicSky &&
        upload.visibilityType == QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0;

    if (!rigidCached && emitDynamicDtal && task.dynDtalFade > 0.0f && dtalBudgetLimit > 0)
    {
        int32_t localBudget = dtalBudgetLimit;
        uint64_t batchAreaLightUid = ComputeD3DynamicDtalUid(task.entIdx, task.batchIdx);
        EditorDynamicMeshDtalRequest req{};
        req.settings = &runtime.settings;
        req.params = &task.resolved.editorParams;
        req.lightMaterial = (task.resolved.lightMaterial != QR_NO_MATERIAL)
                                ? task.resolved.lightMaterial
                                : task.resolved.material;
        req.emission = task.resolved.emission;
        req.vertices = &scratch.verts;
        req.indices = &scratch.indices;
        req.cluster = batchCluster;
        req.budgetRemaining = &localBudget;
        req.nextUniqueId = &batchAreaLightUid;
        BuildEditorDynamicMeshAreaLights(req, outDtalChunk);
    }

    FinalizeDynamicSurfaceEmissionAndFlags(runtime, task.d3Def, entDef, task.entIdx,
                                           task.isEyeball, surfDtalEnabled,
                                           task.emitOverlayDtalOnly, task.explicitDtal,
                                           emitDynamicDtal, task.resolved, upload);

    if (rigidCached)
    {
        if (upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT)
        {
            upload.layerColors[2].data[1] = EditorMetersLength(upload.layerColors[2].data[1]);
        }
        const bool sdkEligible = IsD3RigidInstancingEligible(true, false, false, true, task.det,
                                                             upload.passThroughType, upload.flags);
        const uint32_t triCount = static_cast<uint32_t>(rigidCached->indices.size() / 3u);
        if (ShouldUseD3SdkInstancedBlas(triCount, sdkEligible))
        {
            upload.instancedMeshKey = IsD3SdkInstancedOpaquePassThrough(upload.passThroughType)
                                          ? rigidCached->opaqueMeshKey
                                          : rigidCached->nonOpaqueMeshKey;
        }
    }
    else
    {
        EditorMetersGeometry(upload, scratch.meterVerts);
    }

    if (qrUploadGeometry(inst, &upload) != QR_SUCCESS)
    {
        return false;
    }
    ++scratch.uploadedSurfaces;
    if (rigidCached)
    {
        ++scratch.rigidCachedSurfaces;
    }
    if (upload.instancedMeshKey != 0ull)
    {
        ++scratch.instancedSurfaces;
    }
    if (isTrueFpv)
    {
        ++scratch.uploadedFpvSurfaces;
    }
    return true;
}

bool IsNonTracedFxModel(const idRenderModel *model)
{
    if (!model)
    {
        return true;
    }
    if (model->IsStaticWorldModel())
    {
        return true;
    }
    const char *name = model->Name();
    if (!name || name[0] == '\0')
    {
        return false;
    }
    return QrayDynamics_IsNonTracedFxModelName(name);
}

bool EntityTouchesConnectedArea(const viewDef_t *vd, const idRenderEntityLocal *entDef)
{
    if (!vd || !vd->connectedAreas || !vd->renderWorld || vd->areaNum < 0)
    {
        return true;
    }
    const int numAreas = vd->renderWorld->numPortalAreas;
    if (entDef && QrayPhysics_IsEntityRagdoll(entDef->parms.entityNum))
    {
        float ragOriginQu[3];
        if (QrayPhysics_GetEntityRagdollOrigin(entDef->parms.entityNum, ragOriginQu))
        {
            const int area = vd->renderWorld->PointInArea(
                idVec3(ragOriginQu[0], ragOriginQu[1], ragOriginQu[2]));
            if (area >= 0 && area < numAreas)
            {
                return vd->connectedAreas[area] != 0;
            }
            return true;
        }
    }
    for (const areaReference_t *ref = entDef ? entDef->entityRefs : nullptr; ref != nullptr;
         ref = ref->ownerNext)
    {
        if (ref->area && ref->area->areaNum >= 0 && ref->area->areaNum < numAreas &&
            vd->connectedAreas[ref->area->areaNum])
        {
            return true;
        }
    }
    return false;
}

bool ShouldSkipDynamicEntity(const idRenderEntityLocal *entDef, int viewId)
{
    if (!entDef || !entDef->parms.hModel || entDef->entityRefs == nullptr)
    {
        return true;
    }
    if (IsNonTracedFxModel(entDef->parms.hModel) || QrayScene_IsBakedStaticEntity(entDef))
    {
        return true;
    }
    if (viewId != 0 && entDef->parms.allowSurfaceInViewID != 0 &&
        entDef->parms.allowSurfaceInViewID != viewId)
    {
        return true;
    }
    return false;
}

const float *EvaluateDynamicSurfaceRegisters(const idMaterial *mat,
                                             const idRenderEntityLocal *entDef,
                                             const viewDef_t *vd,
                                             std::vector<float> &heapRegs)
{
    if (!mat)
    {
        return nullptr;
    }
    if (const float *constRegs = mat->ConstantRegisters())
    {
        return constRegs;
    }
    const int numRegs = mat->GetNumRegisters();
    if (numRegs <= 0 || !entDef || !vd)
    {
        return nullptr;
    }

    heapRegs.resize(static_cast<size_t>(numRegs));
    float generatedShaderParms[MAX_ENTITY_SHADER_PARMS];
    const float *shaderParms = entDef->parms.shaderParms;

    if (entDef->parms.referenceShader)
    {
        const idMaterial *refMat = entDef->parms.referenceShader;
        const int refCount = std::max(1, refMat->GetNumRegisters());
        std::vector<float> refRegs(static_cast<size_t>(refCount));
        refMat->EvaluateRegisters(refRegs.data(), entDef->parms.shaderParms, vd,
                                  entDef->parms.referenceSound);
        const shaderStage_t *pStage = refMat->GetStage(0);
        std::memcpy(generatedShaderParms, entDef->parms.shaderParms, sizeof(generatedShaderParms));
        if (pStage)
        {
            generatedShaderParms[0] = refRegs[pStage->color.registers[0]];
            generatedShaderParms[1] = refRegs[pStage->color.registers[1]];
            generatedShaderParms[2] = refRegs[pStage->color.registers[2]];
        }
        shaderParms = generatedShaderParms;
    }

    viewDef_t *mutableVd = const_cast<viewDef_t *>(vd);
    const int timeGroup = entDef->parms.timeGroup;
    const float oldFloatTime = vd->floatTime;
    const int oldTime = vd->renderView.time;
    if (game && timeGroup)
    {
        game->SelectTimeGroup(timeGroup);
        mutableVd->floatTime = game->GetTimeGroupTime(timeGroup) * 0.001f;
        mutableVd->renderView.time = game->GetTimeGroupTime(timeGroup);
    }

    mat->EvaluateRegisters(heapRegs.data(), shaderParms, vd, entDef->parms.referenceSound);

    if (game && timeGroup)
    {
        mutableVd->floatTime = oldFloatTime;
        mutableVd->renderView.time = oldTime;
        game->SelectTimeGroup(0);
    }
    return heapRegs.data();
}

struct VisibleDrawSurfLookup
{
    struct GeoEntry
    {
        const srfTriangles_t *geo = nullptr;
        const drawSurf_t *ds = nullptr;
    };
    struct DeformedEntry
    {
        const idMaterial *mat = nullptr;
        std::vector<const drawSurf_t *> surfs;
        size_t cursor = 0u;
    };

    std::vector<GeoEntry> geoEntries;
    std::vector<DeformedEntry> deformedEntries;
    size_t activeDeformedCount = 0u;
    bool present = false;

    void Clear()
    {
        geoEntries.clear();
        for (size_t i = 0; i < activeDeformedCount; ++i)
        {
            deformedEntries[i].mat = nullptr;
            deformedEntries[i].surfs.clear();
            deformedEntries[i].cursor = 0u;
        }
        activeDeformedCount = 0u;
        present = false;
    }

    DeformedEntry &GetOrAddDeformed(const idMaterial *mat)
    {
        for (size_t i = 0; i < activeDeformedCount; ++i)
        {
            if (deformedEntries[i].mat == mat)
            {
                return deformedEntries[i];
            }
        }
        if (activeDeformedCount < deformedEntries.size())
        {
            DeformedEntry &de = deformedEntries[activeDeformedCount++];
            de.mat = mat;
            de.cursor = 0u;
            return de;
        }
        deformedEntries.push_back({ mat, {}, 0u });
        ++activeDeformedCount;
        return deformedEntries.back();
    }
};

void BuildVisibleDrawSurfLookups(const viewDef_t *vd,
                                 std::vector<VisibleDrawSurfLookup> &out,
                                 std::vector<int> &activeIndices)
{
    for (int idx : activeIndices)
    {
        if (idx >= 0 && idx < static_cast<int>(out.size()))
        {
            out[static_cast<size_t>(idx)].Clear();
        }
    }
    activeIndices.clear();
    if (!vd || !vd->renderWorld)
    {
        return;
    }
    const int numEnts = vd->renderWorld->entityDefs.Num();
    if (static_cast<int>(out.size()) < numEnts)
    {
        out.resize(static_cast<size_t>(numEnts));
    }
    for (int i = 0; i < vd->numDrawSurfs; ++i)
    {
        const drawSurf_t *ds = vd->drawSurfs[i];
        if (!ds || !ds->geo || !ds->material || !ds->space || !ds->space->entityDef)
        {
            continue;
        }
        const idRenderEntityLocal *entDef = ds->space->entityDef;
        const int entIdx = entDef->index;
        if (entIdx < 0 || entIdx >= numEnts || vd->renderWorld->entityDefs[entIdx] != entDef)
        {
            continue;
        }
        VisibleDrawSurfLookup &entry = out[static_cast<size_t>(entIdx)];
        if (!entry.present)
        {
            entry.present = true;
            activeIndices.push_back(entIdx);
        }
        if (ds->material->Deform() != DFRM_NONE)
        {
            entry.GetOrAddDeformed(ds->material).surfs.push_back(ds);
        }
        bool geoSeen = false;
        for (const VisibleDrawSurfLookup::GeoEntry &ge : entry.geoEntries)
        {
            if (ge.geo == ds->geo)
            {
                geoSeen = true;
                break;
            }
        }
        if (!geoSeen)
        {
            entry.geoEntries.push_back({ ds->geo, ds });
        }
    }
}

bool UploadDynamicSurfaceBatch(QrInstance inst, EditorSceneRuntime &runtime, EditorAssetSource &assets,
                               const D3MaterialLibrary *matLib, const idMaterial *mat,
                               const srfTriangles_t *geo, const float modelMatrix[16],
                               const idRenderEntityLocal *entDef, const viewDef_t *vd,
                               const float *shaderRegisters, uint32_t batchIdx,
                               bool isRigidStaticGeo, uint64_t explicitUid,
                               QrMaterial fallbackMat, bool exactNormals = false,
                               bool wetMeatCap = false)
{
    PreparedDynSurfaceTask task;
    std::vector<EditorEmissiveLight> dtalChunk;
    if (!PrepareDynamicSurfaceTask(inst, runtime, assets, matLib, mat, geo, modelMatrix, entDef, vd,
                                   shaderRegisters, SIZE_MAX, batchIdx, isRigidStaticGeo,
                                   fallbackMat, 1.0f, 0, task, dtalChunk, explicitUid,
                                   exactNormals, wetMeatCap))
    {
        return false;
    }
    static DynWorkerScratch ragdollScratch;
    static const std::vector<float> kEmptyPool;
    return ExecutePreparedDynamicSurfaceTask(inst, runtime, task, kEmptyPool, 0, ragdollScratch,
                                             dtalChunk);
}

bool UploadQrayRagdollEntity(
    QrInstance inst, EditorSceneRuntime &runtime, EditorAssetSource &assets,
    const D3MaterialLibrary *matLib, const idRenderEntityLocal *entDef, const viewDef_t *vd,
    std::vector<float> &regsScratch, QrMaterial fallbackMat)
{
    const int entnum = entDef ? entDef->parms.entityNum : -1;
    if (entnum < 0 || !QrayPhysics_IsEntityRagdoll(entnum))
    {
        return false;
    }
    const uint32_t surfaceCount = QrayPhysics_GetRagdollSurfaceCount(entnum);
    if (surfaceCount == 0u)
    {
        return true; // entity is a ragdoll, never fall back to the Doom 3 skinned model
    }

    static std::vector<idDrawVert> ragdollVerts;
    static std::vector<glIndex_t> ragdollIndices;
    float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };

    for (uint32_t s = 0u; s < surfaceCount && g_lastUploadedSurfaces < kMaxDynamicGeometriesPerFrame; ++s)
    {
        QrayRagdollSurface surf{};
        if (!QrayPhysics_GetRagdollSurface(entnum, s, &surf) || !surf.vertices || !surf.indices ||
            surf.numVertices == 0u || surf.numIndices < 3u)
        {
            continue;
        }
        const idMaterial *baseMat = nullptr;
        if (surf.materialName && surf.materialName[0] != '\0' && declManager)
        {
            baseMat = declManager->FindMaterial(surf.materialName, false);
        }
        if (!baseMat && declManager)
        {
            baseMat = declManager->FindMaterial("_default", false);
        }
        const idMaterial *remappedMat = baseMat;
        if (remappedMat && !surf.meatCap)
        {
            remappedMat = R_RemapShaderBySkin(baseMat, entDef->parms.customSkin, entDef->parms.customShader);
        }
        if (!remappedMat)
        {
            continue;
        }
        ragdollVerts.resize(surf.numVertices);
        for (uint32_t v = 0u; v < surf.numVertices; ++v)
        {
            const QrVertex &src = surf.vertices[v];
            idDrawVert &dst = ragdollVerts[v];
            dst.Clear();
            dst.xyz.Set(src.position[0] + surf.offsetQu[0],
                        src.position[1] + surf.offsetQu[1],
                        src.position[2] + surf.offsetQu[2]);
            dst.normal.Set(src.normal[0], src.normal[1], src.normal[2]);
            dst.st.Set(src.texCoord[0], src.texCoord[1]);
            dst.SetColor(0xFFFFFFFFu);
        }

        ragdollIndices.resize(surf.numIndices);
        for (uint32_t i = 0u; i + 2u < surf.numIndices; i += 3u)
        {
            // Jolt/MeshCut surfaces are CCW; UploadDynamicSurfaceBatch expects Doom 3 winding.
            ragdollIndices[i + 0u] = static_cast<glIndex_t>(surf.indices[i + 0u]);
            ragdollIndices[i + 1u] = static_cast<glIndex_t>(surf.indices[i + 2u]);
            ragdollIndices[i + 2u] = static_cast<glIndex_t>(surf.indices[i + 1u]);
        }

        srfTriangles_t tri{};
        tri.numVerts = static_cast<int>(surf.numVertices);
        tri.verts = ragdollVerts.data();
        tri.numIndexes = static_cast<int>(ragdollIndices.size());
        tri.indexes = ragdollIndices.data();
        // SDK skinning already produced smooth normals; skip engine tangent derivation.
        tri.tangentsCalculated = true;
        tri.facePlanesCalculated = false;
        tri.generateNormals = false;

        const float *shaderRegisters = EvaluateDynamicSurfaceRegisters(remappedMat, entDef, vd, regsScratch);
        if (UploadDynamicSurfaceBatch(inst, runtime, assets, matLib, remappedMat, &tri, identity,
                                      entDef, vd, shaderRegisters, s + 0x100u, false,
                                      0ull, fallbackMat, surf.meatCap, surf.meatCap))
        {
            ++g_lastUploadedSurfaces;
        }
    }
    return true;
}

void UploadQrayPhysicsChunks(
    QrInstance inst, EditorSceneRuntime &runtime, EditorAssetSource &assets,
    const D3MaterialLibrary *matLib, const viewDef_t *vd, std::vector<float> &regsScratch,
    QrMaterial fallbackMat)
{
    const uint32_t chunkCount = QrayPhysics_GetChunkViewCount();
    if (chunkCount == 0u)
    {
        return;
    }
    static std::vector<QrVertex> chunkVertsMeters;
    static std::vector<uint32_t> chunkIndicesScratch;
    const float invUnitsPerMeter = 1.0f / kEditorUnitsPerMeter;
    const int viewId = vd ? vd->renderView.viewID : 0;

    for (uint32_t c = 0u; c < chunkCount && g_lastUploadedSurfaces < kMaxDynamicGeometriesPerFrame; ++c)
    {
        QrayChunkView chunk{};
        if (!QrayPhysics_GetChunkView(c, &chunk) || !chunk.surfaces)
        {
            continue;
        }
        // Full-dismemberment chunks outlive the hidden game entity's render def,
        // so synthesize minimal owner parms from the spawn-time snapshot.
        idRenderEntityLocal ownerDefStorage;
        ownerDefStorage.parms.entityNum = chunk.entityNum;
        ownerDefStorage.parms.origin.Set(chunk.ownerOrigin[0], chunk.ownerOrigin[1],
                                         chunk.ownerOrigin[2]);
        ownerDefStorage.parms.axis[0].Set(chunk.ownerAxis[0], chunk.ownerAxis[1],
                                          chunk.ownerAxis[2]);
        ownerDefStorage.parms.axis[1].Set(chunk.ownerAxis[3], chunk.ownerAxis[4],
                                          chunk.ownerAxis[5]);
        ownerDefStorage.parms.axis[2].Set(chunk.ownerAxis[6], chunk.ownerAxis[7],
                                          chunk.ownerAxis[8]);
        for (int i = 0; i < MAX_ENTITY_SHADER_PARMS; ++i)
        {
            ownerDefStorage.parms.shaderParms[i] = chunk.ownerShaderParms[i];
        }
        ownerDefStorage.parms.timeGroup = chunk.ownerTimeGroup;
        ownerDefStorage.parms.allowSurfaceInViewID = chunk.ownerAllowSurfaceInViewID;
        ownerDefStorage.parms.suppressSurfaceInViewID = chunk.ownerSuppressSurfaceInViewID;
        ownerDefStorage.parms.weaponDepthHack = chunk.ownerWeaponDepthHack;
        const idRenderEntityLocal *ownerDef = &ownerDefStorage;
        const uint32_t entIdx = static_cast<uint32_t>(std::max(0, chunk.entityNum));

        for (uint32_t s = 0u; s < chunk.numSurfaces && g_lastUploadedSurfaces < kMaxDynamicGeometriesPerFrame; ++s)
        {
            const QrayChunkSurfaceView &surf = chunk.surfaces[s];
            if (!surf.vertices || !surf.indices || surf.numVertices == 0u || surf.numIndices < 3u)
            {
                continue;
            }
            const idMaterial *mat = nullptr;
            if (surf.materialName && surf.materialName[0] != '\0' && declManager)
            {
                mat = declManager->FindMaterial(surf.materialName, false);
            }
            if (!mat && declManager)
            {
                mat = declManager->FindMaterial("_default", false);
            }
            if (!mat)
            {
                continue;
            }
            const idMaterial *remappedMat = mat;
            if (!surf.meatCap && declManager)
            {
                const idDeclSkin *skin = (chunk.skinName && chunk.skinName[0])
                                             ? declManager->FindSkin(chunk.skinName, false)
                                             : nullptr;
                const idMaterial *customShader = (chunk.customShaderName && chunk.customShaderName[0])
                                                     ? declManager->FindMaterial(chunk.customShaderName, false)
                                                     : nullptr;
                if (skin || customShader)
                {
                    const idMaterial *remapped = R_RemapShaderBySkin(mat, skin, customShader);
                    if (remapped)
                    {
                        remappedMat = remapped;
                    }
                }
            }
            if (!remappedMat || !remappedMat->IsDrawn() || remappedMat->IsFogLight() ||
                remappedMat->IsBlendLight() || remappedMat->HasGui() || remappedMat->Spectrum() != 0)
            {
                continue;
            }

            const DynMatMetaEntry &matMeta = GetOrBuildDynMatMeta(matLib, remappedMat);
            if (matMeta.isToolNoDraw)
            {
                continue;
            }
            const float *shaderRegisters =
                EvaluateDynamicSurfaceRegisters(remappedMat, ownerDef, vd, regsScratch);
            bool skipOverlay = false;
            const QrGeometryPassThroughType passThrough = ClassifyDynamicPassThrough(
                remappedMat, matMeta.d3Def, matMeta.normName, shaderRegisters, skipOverlay);
            if (skipOverlay)
            {
                continue;
            }
            if (remappedMat->GetSort() >= static_cast<float>(SS_POST_PROCESS) &&
                passThrough != QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT)
            {
                continue;
            }

            const ResolvedDynamicMaterial resolved = ResolveMaterialForDynamicSurface(
                inst, runtime, assets, matMeta.d3Def, remappedMat, matMeta.normName, ownerDef,
                shaderRegisters, fallbackMat, surf.meatCap);
            if (resolved.hasEditorParams && !resolved.editorParams.enabled)
            {
                continue;
            }

            const bool twoSided =
                (remappedMat->GetCullType() == CT_TWO_SIDED || remappedMat->ShouldCreateBackSides());
            const uint32_t baseVerts = surf.numVertices;
            chunkVertsMeters.resize(twoSided ? (static_cast<size_t>(baseVerts) * 2u) : baseVerts);
            for (uint32_t v = 0u; v < baseVerts; ++v)
            {
                const QrVertex &src = surf.vertices[v];
                QrVertex &dst = chunkVertsMeters[v];
                dst.position[0] = src.position[0] * invUnitsPerMeter;
                dst.position[1] = src.position[1] * invUnitsPerMeter;
                dst.position[2] = src.position[2] * invUnitsPerMeter;
                dst.normal[0] = src.normal[0];
                dst.normal[1] = src.normal[1];
                dst.normal[2] = src.normal[2];
                d3dyn::Normalize3(dst.normal);
                dst.texCoord[0] = src.texCoord[0];
                dst.texCoord[1] = src.texCoord[1];
                dst.packedColor = 0xFFFFFFFFu;
                dst.cluster = chunk.cluster;
                if (twoSided)
                {
                    QrVertex back = dst;
                    back.normal[0] = -back.normal[0];
                    back.normal[1] = -back.normal[1];
                    back.normal[2] = -back.normal[2];
                    chunkVertsMeters[baseVerts + v] = back;
                }
            }

            const uint32_t *uploadIndices = surf.indices;
            uint32_t uploadIndexCount = surf.numIndices;
            if (twoSided)
            {
                chunkIndicesScratch.clear();
                chunkIndicesScratch.reserve(static_cast<size_t>(surf.numIndices) * 2u);
                for (uint32_t i = 0u; i + 2u < surf.numIndices; i += 3u)
                {
                    const uint32_t i0 = surf.indices[i + 0u];
                    const uint32_t i1 = surf.indices[i + 1u];
                    const uint32_t i2 = surf.indices[i + 2u];
                    if (i0 >= baseVerts || i1 >= baseVerts || i2 >= baseVerts)
                    {
                        continue;
                    }
                    chunkIndicesScratch.push_back(i0);
                    chunkIndicesScratch.push_back(i1);
                    chunkIndicesScratch.push_back(i2);
                    chunkIndicesScratch.push_back(baseVerts + i0);
                    chunkIndicesScratch.push_back(baseVerts + i2);
                    chunkIndicesScratch.push_back(baseVerts + i1);
                }
                uploadIndices = chunkIndicesScratch.data();
                uploadIndexCount = static_cast<uint32_t>(chunkIndicesScratch.size());
            }
            if (uploadIndexCount < 3u)
            {
                continue;
            }

            QrGeometryUploadInfo upload{};
            upload.uniqueID = surf.uniqueID ? surf.uniqueID
                                            : ComputeD3DynamicSurfaceUid(entIdx, s + 0x200u);
            upload.flags = surf.meatCap ? QR_GEOMETRY_UPLOAD_EXACT_NORMALS_BIT : 0u;
            upload.geomType = QR_GEOMETRY_TYPE_DYNAMIC;
            upload.passThroughType = passThrough;
            upload.visibilityType = ClassifyD3EntityVisibility(
                ownerDef->parms.weaponDepthHack, ownerDef->parms.allowSurfaceInViewID,
                ownerDef->parms.suppressSurfaceInViewID, viewId);
            upload.layerColors[0] = { { 1.0f, 1.0f, 1.0f, 1.0f } };
            upload.layerBlendingTypes[0] = QR_GEOMETRY_MATERIAL_BLEND_TYPE_OPAQUE;
            upload.texCoordScale[0] = 1.0f;
            upload.texCoordScale[1] = 1.0f;
            upload.defaultRoughness = surf.meatCap ? 0.16f : 0.7f;
            upload.defaultMetallicity = 0.0f;
            upload.geomMaterial.layerMaterials[0] = resolved.material;
            // MeshCut emits CCW triangles and local vertices centered around chunk COM.
            upload.vertexCount = static_cast<uint32_t>(chunkVertsMeters.size());
            upload.pVertices = chunkVertsMeters.data();
            upload.indexCount = uploadIndexCount;
            upload.pIndices = uploadIndices;
            upload.transform = chunk.transform;
            upload.transform.matrix[0][3] *= invUnitsPerMeter;
            upload.transform.matrix[1][3] *= invUnitsPerMeter;
            upload.transform.matrix[2][3] *= invUnitsPerMeter;
            upload.clusterOverride = chunk.cluster;

            ApplyDynamicUploadMaterialParams(resolved, passThrough, upload);
            if (surf.meatCap)
            {
                upload.defaultRoughness = 0.16f;
            }
            FinalizeDynamicSurfaceEmissionAndFlags(runtime, matMeta.d3Def, ownerDef, entIdx, false,
                                                   false, false, false, false, resolved, upload);
            if (upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT)
            {
                upload.layerColors[2].data[1] = EditorMetersLength(upload.layerColors[2].data[1]);
            }
            if (surf.meshKey != 0ull &&
                IsD3RigidInstancingEligible(true, false, false, true, 1.0f,
                                            upload.passThroughType, upload.flags))
            {
                upload.instancedMeshKey = IsD3SdkInstancedOpaquePassThrough(upload.passThroughType)
                                              ? surf.meshKey
                                              : (surf.meshKey | (1ull << 50));
            }

            if (qrUploadGeometry(inst, &upload) == QR_SUCCESS)
            {
                ++g_lastUploadedSurfaces;
                if (upload.instancedMeshKey != 0ull)
                {
                    ++g_lastInstancedSurfaces;
                }
            }
        }
    }
}

void PrepareEntityDeterministicSurfaces(
    QrInstance inst, EditorSceneRuntime &runtime, EditorAssetSource &assets,
    const D3MaterialLibrary *matLib, const idRenderEntityLocal *entDef, const viewDef_t *vd,
    VisibleDrawSurfLookup *visLookup,
    std::vector<float> &regsScratch, std::vector<float> &evalRegsPool,
    QrMaterial fallbackMat, float dynDtalFade, int32_t dtalBudgetLimit,
    std::vector<PreparedDynSurfaceTask> &outTasks,
    std::vector<std::vector<EditorEmissiveLight>> &outDtalChunks,
    bool isVisibleInView = false, float camDistSq = 0.0f)
{
    if (entDef && UploadQrayRagdollEntity(inst, runtime, assets, matLib, entDef, vd,
                                          regsScratch, fallbackMat))
    {
        return;
    }
    idRenderModel *model = entDef->parms.hModel;
    if (!model)
    {
        return;
    }
    const bool isStaticSourceModel = (model->IsDynamicModel() == DM_STATIC);
    if (!isStaticSourceModel)
    {
        model = entDef->dynamicModel ? entDef->dynamicModel : entDef->cachedDynamicModel;
        if (!model)
        {
            return;
        }
    }

    float modelMatrix[16]{};
    R_AxisToModelMatrix(entDef->parms.axis, entDef->parms.origin, modelMatrix);

    const int numSurfs = model->NumSurfaces();
    for (int s = 0; s < numSurfs && outTasks.size() < kMaxDynamicGeometriesPerFrame; ++s)
    {
        const modelSurface_t *ms = model->Surface(s);
        if (!ms || !ms->geometry || !ms->shader)
        {
            continue;
        }
        const idMaterial *remappedMat =
            R_RemapShaderBySkin(ms->shader, entDef->parms.customSkin, entDef->parms.customShader);
        if (!remappedMat)
        {
            continue;
        }

        const srfTriangles_t *geo = ms->geometry;
        const float *shaderRegisters = nullptr;
        size_t evalRegsOffset = SIZE_MAX;
        if (visLookup)
        {
            if (remappedMat->Deform() != DFRM_NONE && remappedMat->Deform() != DFRM_EYEBALL)
            {
                for (size_t di = 0; di < visLookup->activeDeformedCount; ++di)
                {
                    VisibleDrawSurfLookup::DeformedEntry &de = visLookup->deformedEntries[di];
                    if (de.mat != remappedMat)
                    {
                        continue;
                    }
                    if (de.cursor < de.surfs.size())
                    {
                        const drawSurf_t *ds = de.surfs[de.cursor++];
                        geo = ds->geo;
                        shaderRegisters = ds->shaderRegisters;
                    }
                    break;
                }
            }
            if (!shaderRegisters)
            {
                for (const VisibleDrawSurfLookup::GeoEntry &ge : visLookup->geoEntries)
                {
                    if (ge.geo == ms->geometry)
                    {
                        shaderRegisters = ge.ds->shaderRegisters;
                        break;
                    }
                }
            }
        }
        if (!shaderRegisters)
        {
            shaderRegisters = EvaluateDynamicSurfaceRegisters(remappedMat, entDef, vd, regsScratch);
            if (shaderRegisters == regsScratch.data() && !regsScratch.empty())
            {
                evalRegsOffset = evalRegsPool.size();
                evalRegsPool.insert(evalRegsPool.end(), regsScratch.begin(), regsScratch.end());
            }
        }

        const size_t taskIdx = outTasks.size();
        if (outDtalChunks.size() <= taskIdx)
        {
            outDtalChunks.resize(taskIdx + 1u);
        }
        outDtalChunks[taskIdx].clear();

        // Key geometry & DTAL uniqueIDs by deterministic surface index `s` so frustum
        // crossings never shift IDs, mutate ReSTIR history, or dirty LightVolume AABBs.
        const bool isRigidStaticGeo =
            isStaticSourceModel &&
            (entDef->parms.callback == nullptr) &&
            (remappedMat->Deform() == DFRM_NONE) &&
            (geo == ms->geometry);
        PreparedDynSurfaceTask task;
        if (PrepareDynamicSurfaceTask(inst, runtime, assets, matLib, remappedMat, geo,
                                      modelMatrix, entDef, vd, shaderRegisters, evalRegsOffset,
                                      static_cast<uint32_t>(s), isRigidStaticGeo, fallbackMat,
                                      dynDtalFade, dtalBudgetLimit, task,
                                      outDtalChunks[taskIdx]))
        {
            task.isVisibleInView = isVisibleInView;
            task.camDistSq = camDistSq;
            outTasks.push_back(std::move(task));
        }
    }
}

} // namespace

void QrayDynamics_PrepareOffscreenDynamicModels(struct viewDef_s *vd)
{
    g_lastSkippedOffscreenSkin = 0;
    if (!vd || vd->isSubview || vd->superView != nullptr || vd->isMirror || vd->isXraySubview ||
        !vd->renderWorld || r_skipSuppress.GetBool())
    {
        return;
    }

    const idRenderWorldLocal *rw = vd->renderWorld;
    const int viewId = vd->renderView.viewID;
    const idVec3 &camOrg = vd->renderView.vieworg;
    const float offscreenSkinDist = std::max(0.0f, r_qrayOffscreenSkinDist.GetFloat());

    for (int idx = 0; idx < rw->entityDefs.Num(); ++idx)
    {
        idRenderEntityLocal *entDef = rw->entityDefs[idx];
        if (ShouldSkipDynamicEntity(entDef, viewId) ||
            QrayPhysics_IsEntityRagdoll(entDef->parms.entityNum))
        {
            continue;
        }
        if (entDef->parms.hModel->IsDynamicModel() == DM_STATIC &&
            entDef->parms.callback == nullptr)
        {
            continue;
        }
        const bool isFpv = ShouldPrepareD3FirstPersonViewerEntity(
            entDef->parms.hModel->IsStaticWorldModel(), entDef->parms.allowSurfaceInViewID,
            entDef->parms.suppressSurfaceInViewID, viewId);
        if (!isFpv && ((entDef->viewCount == tr.viewCount && entDef->dynamicModel != nullptr) ||
                       !EntityTouchesConnectedArea(vd, entDef)))
        {
            continue;
        }
        if (!isFpv && entDef->viewCount != tr.viewCount && offscreenSkinDist > 0.0f)
        {
            float dist = 0.0f;
            float radius = 0.0f;
            ComputeEntityDistAndRadius(entDef, camOrg, dist, radius);
            if (ShouldCullD3Distance(dist, radius, offscreenSkinDist))
            {
                ++g_lastSkippedOffscreenSkin;
                continue;
            }
        }

        const int timeGroup = entDef->parms.timeGroup;
        const float oldFloatTime = vd->floatTime;
        const int oldTime = vd->renderView.time;
        if (game && timeGroup)
        {
            game->SelectTimeGroup(timeGroup);
            vd->floatTime = game->GetTimeGroupTime(timeGroup) * 0.001f;
            vd->renderView.time = game->GetTimeGroupTime(timeGroup);
        }

        R_EntityDefDynamicModel(entDef);

        if (game && timeGroup)
        {
            vd->floatTime = oldFloatTime;
            vd->renderView.time = oldTime;
            game->SelectTimeGroup(0);
        }
    }
}

void QrayDynamics_PrepareFirstPersonViewerModels(struct viewDef_s *vd)
{
    QrayDynamics_PrepareOffscreenDynamicModels(vd);
}

void QrayDynamics_PrewarmWorld(const idRenderWorldLocal *rw)
{
    struct PrewarmMatCandidate
    {
        const idMaterial *mat = nullptr;
        const idRenderEntityLocal *entDef = nullptr;
    };

    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !rw || !r_qrayPrewarmDynamics.GetBool())
    {
        return;
    }

    const auto tStart = std::chrono::steady_clock::now();
    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    EditorAssetSource &assets = QrayScene_GetAssets();
    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(&assets);
    const QrMaterial fallbackMat = QrayBackend_GetWhiteMaterial();

    // Bound synchronous dynamic PBR material builds during level load; remaining materials stream in
    // via r_qrayDynMatBudgetMs on the first frames instead of stalling map load for seconds.
    g_dynMatBudget.Reset(std::max(0.0f, r_qrayPrewarmBudgetMs.GetFloat()));

    if (g_dynPbrInstance != inst)
    {
        g_dynPbrCache.clear();
        g_dynResolvedMatCache.clear();
        g_dynEyeballMatCache.clear();
        g_dynPbrInstance = inst;
    }

    uint32_t prewarmedMats = 0u;
    uint32_t prewarmedMeshes = 0u;

    // Phase 1: collect missing rigid local meshes (DM_STATIC entities) and build them in parallel.
    struct RigidPrewarmTask
    {
        RigidLocalMeshKey key;
        const srfTriangles_t *geo = nullptr;
        uint64_t fingerprint = 0ull;
    };
    std::vector<RigidPrewarmTask> rigidTasks;
    std::unordered_set<RigidLocalMeshKey, RigidLocalMeshKeyHash> seenMeshKeys;
    for (int idx = 0; idx < rw->entityDefs.Num(); ++idx)
    {
        const idRenderEntityLocal *entDef = rw->entityDefs[idx];
        if (!entDef || !entDef->parms.hModel)
        {
            continue;
        }
        const idRenderModel *model = entDef->parms.hModel;
        if (model->IsStaticWorldModel() || QrayScene_IsBakedStaticEntity(entDef) ||
            QrayDynamics_IsNonTracedFxModelName(model->Name()) ||
            dynamic_cast<const idRenderModelPrt *>(model) != nullptr)
        {
            continue;
        }
        const bool isDmStatic = (model->IsDynamicModel() == DM_STATIC) &&
                                (entDef->parms.callback == nullptr);
        if (!isDmStatic)
        {
            continue;
        }
        const int numSurfs = model->NumSurfaces();
        for (int s = 0; s < numSurfs; ++s)
        {
            const modelSurface_t *ms = model->Surface(s);
            if (!ms || !ms->shader || !ms->geometry)
            {
                continue;
            }
            const idMaterial *mat = R_RemapShaderBySkin(
                ms->shader, entDef->parms.customSkin, entDef->parms.customShader);
            if (!mat || !mat->IsDrawn() || mat->IsFogLight() || mat->IsBlendLight() ||
                mat->HasGui() || mat->Spectrum() != 0 ||
                QrayDynamics_IsNonTracedFxDeform(static_cast<int>(mat->Deform())))
            {
                continue;
            }
            const DynMatMetaEntry &meta = GetOrBuildDynMatMeta(matLib.get(), mat);
            if (meta.isToolNoDraw ||
                (meta.d3Def && (meta.d3Def->IsOverlayOnly() || meta.d3Def->IsHelperNoDraw())))
            {
                continue;
            }
            if (mat->Deform() != DFRM_NONE || !ms->geometry->verts ||
                !ms->geometry->indexes || ms->geometry->numVerts <= 0 ||
                ms->geometry->numIndexes < 3)
            {
                continue;
            }
            const bool useSmooth = (ms->geometry->dominantTris != nullptr);
            const bool backSided = (mat->GetCullType() == CT_BACK_SIDED);
            const bool twoSided =
                (mat->GetCullType() == CT_TWO_SIDED || mat->ShouldCreateBackSides());
            const bool cutoutBias = (meta.d3Def && meta.d3Def->IsLitDiffuseCutoutDecal());
            const RigidLocalMeshKey key{ ms->geometry, backSided, twoSided, cutoutBias, useSmooth };
            if (!seenMeshKeys.insert(key).second)
            {
                continue;
            }
            const size_t nVerts = static_cast<size_t>(ms->geometry->numVerts);
            const size_t nIndices = static_cast<size_t>(ms->geometry->numIndexes);
            const uint64_t fp = ComputeD3RigidMeshFingerprint(
                nVerts, nIndices, ms->geometry->verts, ms->geometry->indexes,
                ms->geometry->verts[0].xyz.ToFloatPtr(),
                ms->geometry->verts[nVerts / 2u].xyz.ToFloatPtr(),
                ms->geometry->verts[nVerts - 1u].xyz.ToFloatPtr());
            if (const auto it = g_rigidMeshCache.find(key);
                it != g_rigidMeshCache.end() && it->second.fingerprint == fp &&
                it->second.opaqueMeshKey != 0ull && it->second.indices.size() >= 3u)
            {
                continue;
            }
            if (!ms->geometry->tangentsCalculated && !useSmooth)
            {
                R_DeriveTangents(const_cast<srfTriangles_t *>(ms->geometry), false);
            }
            rigidTasks.push_back({ key, ms->geometry, fp });
        }
    }

    if (!rigidTasks.empty())
    {
        std::vector<RigidLocalMeshEntry> built(rigidTasks.size());
        std::vector<uint8_t> builtOk(rigidTasks.size(), 0u);
        D3ParallelWorkerPool &pool = QrayBackend_GetUploadWorkerPool();
        pool.ParallelFor(
            rigidTasks.size(),
            [&](size_t, size_t taskIdx) {
                const RigidPrewarmTask &task = rigidTasks[taskIdx];
                if (BuildRigidLocalMeshData(task.geo, task.key.backSided, task.key.twoSided,
                                            task.key.cutoutBias, task.key.useSmoothRecompute,
                                            task.fingerprint, built[taskIdx]))
                {
                    builtOk[taskIdx] = 1u;
                }
            },
            2u);
        for (size_t i = 0; i < rigidTasks.size(); ++i)
        {
            if (!builtOk[i])
            {
                continue;
            }
            built[i].opaqueMeshKey = NextInstancedMeshKey();
            built[i].nonOpaqueMeshKey = NextInstancedMeshKey();
            g_rigidMeshCache[rigidTasks[i].key] = std::move(built[i]);
            ++prewarmedMeshes;
        }
    }

    // Phase 2: prewarm dynamic PBR materials under the configured CPU budget.
    // Prioritize first-person viewer entities and nearest entities to the player start,
    // and parallel-predecode their texture expressions so each PBR build only copies pixels.
    struct PrewarmEntityEntry
    {
        const idRenderEntityLocal *entDef = nullptr;
        bool isFpv = false;
        float distSq = 0.0f;
    };
    const idVec3 prewarmCam = runtime.scene.hasCamera
                                 ? idVec3(runtime.scene.cameraPosition[0],
                                          runtime.scene.cameraPosition[1],
                                          runtime.scene.cameraPosition[2])
                                 : idVec3(0.0f, 0.0f, 0.0f);
    std::vector<PrewarmEntityEntry> prewarmEntities;
    prewarmEntities.reserve(static_cast<size_t>(rw->entityDefs.Num()));
    for (int idx = 0; idx < rw->entityDefs.Num(); ++idx)
    {
        const idRenderEntityLocal *entDef = rw->entityDefs[idx];
        if (!entDef || !entDef->parms.hModel)
        {
            continue;
        }
        const idRenderModel *model = entDef->parms.hModel;
        if (model->IsStaticWorldModel() || QrayScene_IsBakedStaticEntity(entDef) ||
            QrayDynamics_IsNonTracedFxModelName(model->Name()) ||
            dynamic_cast<const idRenderModelPrt *>(model) != nullptr)
        {
            continue;
        }
        PrewarmEntityEntry entry;
        entry.entDef = entDef;
        entry.isFpv = (entDef->parms.allowSurfaceInViewID != 0) ||
                      entDef->parms.weaponDepthHack;
        entry.distSq = (entDef->parms.origin - prewarmCam).LengthSqr();
        prewarmEntities.push_back(entry);
    }
    std::sort(prewarmEntities.begin(), prewarmEntities.end(),
              [](const PrewarmEntityEntry &a, const PrewarmEntityEntry &b) {
                  if (a.isFpv != b.isFpv)
                  {
                      return a.isFpv;
                  }
                  return a.distSq < b.distSq;
              });

    const EditorMaterialsDocument *activeDoc = QrayScene_GetActiveMaterialsDoc();
    constexpr size_t kMaxPrewarmMatCandidates = 24u;
    constexpr size_t kMaxPrewarmHintCandidates = 13u;
    constexpr size_t kMaxPrewarmEntityCandidates = 8u;
    std::vector<PrewarmMatCandidate> matCandidates;
    matCandidates.reserve(kMaxPrewarmMatCandidates);
    std::unordered_set<const idMaterial *> seenCandidateMats;
    std::unordered_set<std::string> seenCandidateNames;

    auto addCandidateMat = [&](const idMaterial *mat, const idRenderEntityLocal *entDef,
                               bool allowAuthored = false) {
        if (matCandidates.size() >= kMaxPrewarmMatCandidates || !mat ||
            !seenCandidateMats.insert(mat).second)
        {
            return false;
        }
        if (!mat->IsDrawn() || mat->IsFogLight() || mat->IsBlendLight() || mat->HasGui() ||
            mat->Spectrum() != 0 || mat->Deform() == DFRM_EYEBALL ||
            QrayDynamics_IsNonTracedFxDeform(static_cast<int>(mat->Deform())))
        {
            return false;
        }
        const DynMatMetaEntry &meta = GetOrBuildDynMatMeta(matLib.get(), mat);
        if (meta.isToolNoDraw ||
            (meta.d3Def && (meta.d3Def->IsOverlayOnly() || meta.d3Def->IsHelperNoDraw())))
        {
            return false;
        }
        if (!meta.normName.empty())
        {
            if (!allowAuthored && activeDoc && activeDoc->Exists() &&
                activeDoc->HasMaterial(meta.normName))
            {
                // Authored overrides may reference large upscaled texture sets; stream them on
                // demand instead of synchronously reading hundreds of MB during level load.
                return false;
            }
            if (!seenCandidateNames.insert(meta.normName).second)
            {
                return false;
            }
            if (g_dynPbrCache.find(meta.normName) != g_dynPbrCache.end() ||
                runtime.materials.IndexOf(meta.normName) >= 0)
            {
                return false;
            }
        }
        matCandidates.push_back({ mat, entDef });
        return true;
    };

    std::vector<std::string> predecodeExprs;
    std::unordered_set<std::string> seenPredecodeMats;
    auto appendPredecodeExprs = [&](const std::string &normName, const D3MaterialDef *defIn) {
        if (normName.empty() || !seenPredecodeMats.insert(normName).second)
        {
            return;
        }
        const D3MaterialDef def =
            defIn ? *defIn : (matLib ? matLib->ResolveOrImplicit(normName) : D3MaterialDef{});
        if (activeDoc && activeDoc->Exists() && activeDoc->HasMaterial(normName))
        {
            EditorMaterialParams authored;
            if (activeDoc->ReadMaterial(normName, authored))
            {
                if (!authored.baseTexture.empty())
                {
                    predecodeExprs.push_back(authored.baseTexture);
                }
                if (!authored.normalTexture.empty())
                {
                    predecodeExprs.push_back(authored.normalTexture);
                }
                if (!authored.heightTexture.empty())
                {
                    predecodeExprs.push_back(authored.heightTexture);
                }
                if (!authored.glossTexture.empty())
                {
                    predecodeExprs.push_back(authored.glossTexture);
                }
                if (!authored.emissiveTexture.empty())
                {
                    predecodeExprs.push_back(authored.emissiveTexture);
                }
            }
        }
        const std::string primaryExpr = def.PreferredAlbedoExpr();
        if (!primaryExpr.empty())
        {
            predecodeExprs.push_back(primaryExpr);
        }
        if (!def.editorImage.empty() && def.editorImage != primaryExpr)
        {
            predecodeExprs.push_back(def.editorImage);
        }
        if (!def.name.empty() && def.name != primaryExpr)
        {
            predecodeExprs.push_back(def.name);
        }
        if (!def.emissiveMap.empty())
        {
            predecodeExprs.push_back(def.emissiveMap);
        }
        std::string normMap;
        std::string heightMap;
        std::string glossMap;
        ResolveD3DefaultPbrMaps(&assets, def, normMap, heightMap, glossMap);
        if (!normMap.empty())
        {
            predecodeExprs.push_back(normMap);
        }
        if (!heightMap.empty())
        {
            predecodeExprs.push_back(heightMap);
        }
        if (!glossMap.empty())
        {
            predecodeExprs.push_back(glossMap);
        }
    };

    // Collect materials from companion .map entity hints + player/weapon models (dormant/FPV
    // entities are not yet present in rw->entityDefs during the settle frames).
    std::vector<const idMaterial *> hintMats;
    std::vector<std::string> hintMatNames;
    std::unordered_set<const idMaterial *> seenHintMats;
    auto findHintSkin = [&](const char *classname) -> const idDeclSkin * {
        if (!gameEdit || !declManager || !classname || !classname[0])
        {
            return nullptr;
        }
        const idDict *def = gameEdit->FindEntityDefDict(classname, false);
        if (!def)
        {
            return nullptr;
        }
        const char *skinName = def->GetString("skin");
        if (!skinName || !skinName[0])
        {
            return nullptr;
        }
        return declManager->FindSkin(skinName, false);
    };
    auto isAuthoredWeaponMat = [&](const idMaterial *mat) -> bool {
        if (!activeDoc || !activeDoc->Exists() || !mat || !mat->GetName())
        {
            return false;
        }
        const std::string norm = NormalizeD3MaterialName(mat->GetName());
        return norm.rfind("models/weapons/", 0) == 0 && activeDoc->HasMaterial(norm);
    };
    auto addHintMaterial = [&](const idMaterial *mat, const idDeclSkin *skin) {
        if (!mat || isAuthoredWeaponMat(mat))
        {
            return;
        }
        const idMaterial *mapped = skin ? skin->RemapShaderBySkin(mat) : mat;
        const idMaterial *effective = mapped ? mapped : mat;
        if (effective && seenHintMats.insert(effective).second)
        {
            hintMats.push_back(effective);
        }
    };
    auto addModelHintMats = [&](const idRenderModel *model, const idDeclSkin *skin) {
        if (!model || model->IsStaticWorldModel() || model->IsDefaultModel())
        {
            return;
        }
        if (!model->IsLoaded())
        {
            const_cast<idRenderModel *>(model)->LoadModel();
        }
        const int numSurfs = model->NumSurfaces();
        for (int s = 0; s < numSurfs; ++s)
        {
            const modelSurface_t *ms = model->Surface(s);
            if (!ms || !ms->shader)
            {
                continue;
            }
            addHintMaterial(ms->shader, skin);
        }
        if (numSurfs == 0 && model->Name())
        {
            const std::string modelName = model->Name();
            if (modelName.size() >= 8 &&
                modelName.compare(modelName.size() - 8, 8, ".md5mesh") == 0)
            {
                D3ParsedMd5Rig rig;
                std::string err;
                if (LoadD3Md5RigFromAssets(&assets, modelName, rig, err))
                {
                    for (const D3Md5Mesh &mesh : rig.meshes)
                    {
                        if (mesh.shader.empty())
                        {
                            continue;
                        }
                        if (declManager)
                        {
                            if (const idDecl *decl = declManager->FindType(
                                    DECL_MATERIAL, mesh.shader.c_str(), false))
                            {
                                addHintMaterial(static_cast<const idMaterial *>(decl), skin);
                                continue;
                            }
                        }
                        hintMatNames.push_back(mesh.shader);
                    }
                }
            }
        }
    };
    auto addWeaponHintMats = [&](const char *classname) {
        if (!gameEdit || !classname || !classname[0])
        {
            return;
        }
        const idDeclSkin *skin = findHintSkin(classname);
        const idDict *def = gameEdit->FindEntityDefDict(classname, false);
        if (!def)
        {
            return;
        }
        const char *modelView = def->GetString("model_view");
        if (modelView && modelView[0] != '\0')
        {
            idDict viewDict;
            viewDict.Set("model", modelView);
            addModelHintMats(gameEdit->ANIM_GetModelFromEntityDef(&viewDict), skin);
        }
        const char *modelWorld = def->GetString("model_world");
        if (modelWorld && modelWorld[0] != '\0')
        {
            idDict worldDict;
            worldDict.Set("model", modelWorld);
            addModelHintMats(gameEdit->ANIM_GetModelFromEntityDef(&worldDict), skin);
        }
    };
    std::unordered_set<std::string> mapWeaponNames;
    if (gameEdit)
    {
        addModelHintMats(gameEdit->ANIM_GetModelFromEntityDef("player"),
                         findHintSkin("player_doommarine"));
        addModelHintMats(gameEdit->ANIM_GetModelFromEntityDef("player_doommarine"),
                         findHintSkin("player_doommarine"));
        addWeaponHintMats("weapon_fists");
        addWeaponHintMats("weapon_flashlight");
        for (const D3ProcMapEntityHint &hint : GetLastD3ProcMapEntityHints())
        {
            if (hint.classname.rfind("weapon_", 0) == 0)
            {
                mapWeaponNames.insert(hint.classname.substr(7));
                addWeaponHintMats(hint.classname.c_str());
                continue;
            }
            if (hint.classname.rfind("monster_", 0) == 0 ||
                hint.classname.rfind("char_", 0) == 0 ||
                hint.classname.rfind("npc_", 0) == 0)
            {
                const idDict *def = gameEdit->FindEntityDefDict(hint.classname.c_str(), false);
                if (def)
                {
                    addModelHintMats(gameEdit->ANIM_GetModelFromEntityDef(def),
                                     findHintSkin(hint.classname.c_str()));
                }
            }
        }
    }
    for (const std::string &name : hintMatNames)
    {
        const std::string norm = NormalizeD3MaterialName(name);
        if (activeDoc && activeDoc->Exists() && activeDoc->HasMaterial(norm) &&
            norm.rfind("models/weapons/", 0) == 0)
        {
            continue;
        }
        const D3MaterialDef *def = matLib ? matLib->Find(name) : nullptr;
        appendPredecodeExprs(norm, def);
    }
    for (const idMaterial *mat : hintMats)
    {
        if (matCandidates.size() >= kMaxPrewarmHintCandidates)
        {
            break;
        }
        addCandidateMat(mat, nullptr);
    }

    size_t entityCandidates = 0u;
    for (const PrewarmEntityEntry &entry : prewarmEntities)
    {
        if (entityCandidates >= kMaxPrewarmEntityCandidates ||
            matCandidates.size() >= kMaxPrewarmMatCandidates)
        {
            break;
        }
        const idRenderEntityLocal *entDef = entry.entDef;
        const idRenderModel *model = entDef->parms.hModel;
        const int numSurfs = model->NumSurfaces();
        for (int s = 0; s < numSurfs; ++s)
        {
            if (entityCandidates >= kMaxPrewarmEntityCandidates ||
                matCandidates.size() >= kMaxPrewarmMatCandidates)
            {
                break;
            }
            const modelSurface_t *ms = model->Surface(s);
            if (!ms || !ms->shader || !ms->geometry)
            {
                continue;
            }
            const idMaterial *mat = R_RemapShaderBySkin(
                ms->shader, entDef->parms.customSkin, entDef->parms.customShader);
            if (addCandidateMat(mat, entDef))
            {
                ++entityCandidates;
            }
        }
    }

    std::vector<const idMaterial *> authoredWeaponCandidates;
    if (activeDoc && activeDoc->Exists() && declManager && !mapWeaponNames.empty())
    {
        for (const std::string &name : activeDoc->MaterialNames())
        {
            if (name.rfind("models/weapons/", 0) != 0)
            {
                continue;
            }
            const size_t slash = name.find('/', 15u);
            const std::string weaponDir =
                (slash != std::string::npos) ? name.substr(15u, slash - 15u) : std::string();
            if (weaponDir.empty() || mapWeaponNames.count(weaponDir) == 0u)
            {
                continue;
            }
            if (const idMaterial *mat = declManager->FindMaterial(name.c_str(), false))
            {
                authoredWeaponCandidates.push_back(mat);
            }
        }
    }
    for (const idMaterial *mat : authoredWeaponCandidates)
    {
        addCandidateMat(mat, nullptr, true);
    }

    for (const PrewarmMatCandidate &candidate : matCandidates)
    {
        const DynMatMetaEntry &meta = GetOrBuildDynMatMeta(matLib.get(), candidate.mat);
        appendPredecodeExprs(meta.normName, meta.d3Def);
    }
    if (!predecodeExprs.empty())
    {
        PredecodeD3ImagesForLevelLoad(&assets, predecodeExprs);
    }

    for (const PrewarmMatCandidate &candidate : matCandidates)
    {
        if (!g_dynMatBudget.CanBuildAnother())
        {
            break;
        }
        const DynMatMetaEntry &meta = GetOrBuildDynMatMeta(matLib.get(), candidate.mat);
        const bool suppressColoredEmission = ShouldSuppressColoredEmission(meta.d3Def, candidate.entDef);
        const DynResolvedMatKey resolvedKey{ candidate.mat, suppressColoredEmission, false };
        if (g_dynResolvedMatCache.find(resolvedKey) != g_dynResolvedMatCache.end())
        {
            continue;
        }
        ResolveMaterialForDynamicSurface(inst, runtime, assets, meta.d3Def, candidate.mat,
                                         meta.normName, candidate.entDef, nullptr, fallbackMat);
        ++prewarmedMats;
    }
    ClearD3PredecodedImageCache();

    const double elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();
    if (common && (prewarmedMats > 0u || prewarmedMeshes > 0u))
    {
        common->Printf("QuakeRay: prewarmed %u dynamic materials and %u rigid meshes in %.1f ms\n",
                       prewarmedMats, prewarmedMeshes, elapsedMs);
    }
}

void QrayDynamics_UploadView(const struct viewDef_s *vd, D3CullingStats *stats)
{
    g_dynMatBudget.Reset(std::max(0.0f, r_qrayDynMatBudgetMs.GetFloat()));
    g_lastUploadedSurfaces = 0;
    g_lastUploadedFpvSurfaces = 0;
    g_lastInstancedSurfaces = 0;
    g_lastRigidCachedSurfaces = 0;
    g_dynEmissiveLights.clear();
    if (stats)
    {
        stats->skippedOffscreenSkin = g_lastSkippedOffscreenSkin;
    }
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !vd || !vd->renderWorld)
    {
        g_dynDtalBudget = 0;
        return;
    }

    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    g_dynDtalBudget = std::max<int32_t>(0, runtime.settings.dtalModelBudget);
    EditorAssetSource &assets = QrayScene_GetAssets();
    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(&assets);
    const QrMaterial fallbackMat = QrayBackend_GetWhiteMaterial();

    static std::vector<VisibleDrawSurfLookup> visibleLookups;
    static std::vector<int> activeVisibleLookupIndices;
    static std::vector<float> regsScratch;
    static std::vector<float> evalRegsPool;
    static std::vector<PreparedDynSurfaceTask> preparedTasks;
    static std::vector<std::vector<EditorEmissiveLight>> taskDtalChunks;
    static std::vector<float> taskDtalFades;

    BuildVisibleDrawSurfLookups(vd, visibleLookups, activeVisibleLookupIndices);
    evalRegsPool.clear();
    preparedTasks.clear();

    auto getVisibleLookup = [&](const idRenderEntityLocal *entDef) -> VisibleDrawSurfLookup * {
        if (!entDef || entDef->index < 0 ||
            static_cast<size_t>(entDef->index) >= visibleLookups.size())
        {
            return nullptr;
        }
        VisibleDrawSurfLookup &entry = visibleLookups[static_cast<size_t>(entDef->index)];
        return entry.present ? &entry : nullptr;
    };

    const idRenderWorldLocal *rw = vd->renderWorld;
    const int viewId = vd->renderView.viewID;
    const idVec3 &camOrg = vd->renderView.vieworg;
    const float detailCullDist = std::max(0.0f, r_qrayDetailCullDist.GetFloat());
    const float detailMaxRadius = std::max(0.0f, r_qrayDetailCullMaxRadius.GetFloat());
    const float offscreenDist = std::max(0.0f, r_qrayOffscreenSkinDist.GetFloat());
    const float dtalCullDist = std::max(0.0f, r_qrayDtalCullDist.GetFloat());

    // Phase 1 (main thread): collect surface tasks and pre-resolve materials/caches/tangents.
    if (viewId > 0)
    {
        for (int idx = 0; idx < rw->entityDefs.Num() && preparedTasks.size() < kMaxDynamicGeometriesPerFrame; ++idx)
        {
            const idRenderEntityLocal *entDef = rw->entityDefs[idx];
            if (ShouldSkipDynamicEntity(entDef, viewId) ||
                !ShouldPrepareD3FirstPersonViewerEntity(entDef->parms.hModel->IsStaticWorldModel(),
                                                       entDef->parms.allowSurfaceInViewID,
                                                       entDef->parms.suppressSurfaceInViewID,
                                                       viewId))
            {
                continue;
            }
            PrepareEntityDeterministicSurfaces(
                inst, runtime, assets, matLib.get(), entDef, vd,
                getVisibleLookup(entDef), regsScratch, evalRegsPool, fallbackMat, 1.0f,
                g_dynDtalBudget, preparedTasks, taskDtalChunks, true, 0.0f);
        }
    }

    for (int idx = 0; idx < rw->entityDefs.Num() && preparedTasks.size() < kMaxDynamicGeometriesPerFrame; ++idx)
    {
        const idRenderEntityLocal *entDef = rw->entityDefs[idx];
        if (ShouldSkipDynamicEntity(entDef, viewId))
        {
            continue;
        }
        if (viewId > 0 &&
            ShouldPrepareD3FirstPersonViewerEntity(entDef->parms.hModel->IsStaticWorldModel(),
                                                   entDef->parms.allowSurfaceInViewID,
                                                   entDef->parms.suppressSurfaceInViewID,
                                                   viewId))
        {
            continue;
        }
        VisibleDrawSurfLookup *visLookup = getVisibleLookup(entDef);
        if (!visLookup && !EntityTouchesConnectedArea(vd, entDef))
        {
            continue;
        }
        if (stats)
        {
            ++stats->totalDynEntities;
        }
        float dist = 0.0f;
        float radius = 0.0f;
        ComputeEntityDistAndRadius(entDef, camOrg, dist, radius);
        if (ShouldCullD3SmallDetail(dist, radius, detailCullDist, detailMaxRadius))
        {
            // Never drop emissive/DTAL light fixture models via small-detail culling when they
            // are still inside r_qrayDtalCullDist.
            bool protectAsLight = false;
            if (!ShouldCullD3Distance(dist, radius, dtalCullDist) &&
                entDef->parms.hModel && entDef->parms.hModel->IsDynamicModel() == DM_STATIC)
            {
                const EmissiveModelCacheKey eKey{
                    entDef->parms.hModel, entDef->parms.customSkin, entDef->parms.customShader
                };
                if (const auto eit = g_dynEmissiveModelCache.find(eKey);
                    eit != g_dynEmissiveModelCache.end())
                {
                    protectAsLight = eit->second;
                }
                else
                {
                    const int nSurfs = entDef->parms.hModel->NumSurfaces();
                    for (int si = 0; si < nSurfs; ++si)
                    {
                        const modelSurface_t *ms = entDef->parms.hModel->Surface(si);
                        if (!ms || !ms->shader)
                        {
                            continue;
                        }
                        const idMaterial *rm = R_RemapShaderBySkin(
                            ms->shader, entDef->parms.customSkin, entDef->parms.customShader);
                        if (!rm)
                        {
                            continue;
                        }
                        const DynMatMetaEntry &meta = GetOrBuildDynMatMeta(matLib.get(), rm);
                        if (meta.d3Def && !meta.d3Def->IsNonLightDecal() &&
                            !meta.d3Def->emissiveMap.empty())
                        {
                            protectAsLight = true;
                            break;
                        }
                        const int32_t tableIdx = runtime.materials.IndexOf(meta.normName);
                        if (tableIdx >= 0)
                        {
                            const EditorMaterialParams &mp =
                                runtime.materials.At(static_cast<size_t>(tableIdx));
                            if (EditorSurfaceUsesDtalLighting(runtime.settings.truelight, mp) &&
                                mp.lightBrightness > 0.0f)
                            {
                                protectAsLight = true;
                                break;
                            }
                        }
                    }
                    g_dynEmissiveModelCache.emplace(eKey, protectAsLight);
                }
            }
            if (!protectAsLight)
            {
                continue;
            }
        }
        if (!visLookup && radius < 128.0f &&
            ShouldCullD3Distance(dist, radius, offscreenDist))
        {
            continue;
        }
        if (stats)
        {
            ++stats->keptDynEntities;
        }
        const float dynDtalFade = ComputeD3RadialFade(dist, radius, dtalCullDist);
        PrepareEntityDeterministicSurfaces(
            inst, runtime, assets, matLib.get(), entDef, vd,
            visLookup, regsScratch, evalRegsPool, fallbackMat, dynDtalFade,
            g_dynDtalBudget, preparedTasks, taskDtalChunks,
            visLookup != nullptr, dist * dist);
    }

    const size_t taskCount = preparedTasks.size();
    if (taskCount == 0u)
    {
        return;
    }

    for (size_t w = 0; w < kMaxDynWorkers; ++w)
    {
        g_dynWorkerScratch[w].ResetCounters();
    }

    // Phase 2 (parallel workers via SDK upload lanes): transform, normals, cluster, qrUploadGeometry.
    D3ParallelWorkerPool &pool = QrayBackend_GetUploadWorkerPool();
    const double waitStart = QrayProfiler_BeginWait();
    pool.ParallelForWorkers(
        taskCount,
        [&](size_t workerIdx, const D3ParallelWorkerPool::RangeFetcher &ranges) {
            const size_t slot = workerIdx % kMaxDynWorkers;
            const uint32_t lane = static_cast<uint32_t>(QR_UPLOAD_LANE_ENTITIES_0 + slot);
            D3ScopedUploadLane uploadLane(inst, lane);
            size_t begin = 0u;
            size_t end = 0u;
            while (ranges.Next(begin, end))
            {
                for (size_t taskIdx = begin; taskIdx < end; ++taskIdx)
                {
                    ExecutePreparedDynamicSurfaceTask(inst, runtime, preparedTasks[taskIdx],
                                                      evalRegsPool, g_dynDtalBudget,
                                                      g_dynWorkerScratch[slot], taskDtalChunks[taskIdx]);
                }
            }
        },
        4u);
    QrayProfiler_EndWait(waitStart);

    // Phase 3 (main thread): aggregate stats & merge dynamic DTAL prioritized by visibility & distance.
    for (size_t w = 0; w < kMaxDynWorkers; ++w)
    {
        g_lastUploadedSurfaces += g_dynWorkerScratch[w].uploadedSurfaces;
        g_lastUploadedFpvSurfaces += g_dynWorkerScratch[w].uploadedFpvSurfaces;
        g_lastInstancedSurfaces += g_dynWorkerScratch[w].instancedSurfaces;
        g_lastRigidCachedSurfaces += g_dynWorkerScratch[w].rigidCachedSurfaces;
    }

    static std::vector<size_t> s_dtalPriorityOrder;
    s_dtalPriorityOrder.clear();
    taskDtalFades.resize(taskCount);
    taskDtalChunks.resize(taskCount);
    for (size_t i = 0; i < taskCount; ++i)
    {
        taskDtalFades[i] = preparedTasks[i].dynDtalFade;
        if (!taskDtalChunks[i].empty() && taskDtalFades[i] > 0.0f)
        {
            s_dtalPriorityOrder.push_back(i);
        }
        if (stats && preparedTasks[i].dtalCulled)
        {
            ++stats->totalDynDtal;
        }
    }
    std::sort(s_dtalPriorityOrder.begin(), s_dtalPriorityOrder.end(),
              [&](size_t a, size_t b) {
                  const PreparedDynSurfaceTask &ta = preparedTasks[a];
                  const PreparedDynSurfaceTask &tb = preparedTasks[b];
                  if (ta.isVisibleInView != tb.isVisibleInView)
                  {
                      return ta.isVisibleInView;
                  }
                  if (ta.camDistSq != tb.camDistSq)
                  {
                      return ta.camDistSq < tb.camDistSq;
                  }
                  return a < b;
              });
    const size_t prevCount = g_dynEmissiveLights.size();
    const uint32_t emitted = MergeD3PrioritizedBudgetedChunks(
        taskDtalChunks, taskDtalFades, s_dtalPriorityOrder, g_dynDtalBudget, g_dynEmissiveLights,
        [](EditorEmissiveLight &item, float fade) {
            item.info.color.data[0] *= fade;
            item.info.color.data[1] *= fade;
            item.info.color.data[2] *= fade;
        });
    (void)prevCount;
    if (stats && emitted > 0u)
    {
        stats->totalDynDtal += emitted;
        stats->keptDynDtal += emitted;
    }

    // Pass C: Jolt dismembered chunks/limbs/props, textured with their source model materials.
    UploadQrayPhysicsChunks(inst, runtime, assets, matLib.get(), vd, regsScratch, fallbackMat);
}

const std::vector<EditorEmissiveLight> &QrayDynamics_GetEmissiveLights(void)
{
    return g_dynEmissiveLights;
}

void QrayDynamics_InvalidateDtalCache(void)
{
    g_rigidDtalCache.clear();
    ++g_dtalCacheGeneration;
}

void QrayDynamics_InvalidateMaterialCache(void)
{
    g_dynResolvedMatCache.clear();
    g_dynMatMetaCache.clear();
    g_dynEmissiveModelCache.clear();
    g_dynMatMetaLib = nullptr;
}

void QrayDynamics_ResetInstancedMeshes(void)
{
    g_rigidMeshCache.clear();
    QrayDynamics_InvalidateDtalCache();
    if (QrInstance activeInst = QrayBackend_GetInstance())
    {
        qrResetInstancedMeshes(activeInst);
    }
}

void QrayDynamics_DestroyGpuResources(void)
{
    QrayDynamics_ResetInstancedMeshes();
    QrayDynamics_InvalidateMaterialCache();

    QrInstance activeInst = QrayBackend_GetInstance();
    if (g_dynPbrInstance != nullptr && activeInst != nullptr && g_dynPbrInstance == activeInst)
    {
        for (const auto &entry : g_dynPbrCache)
        {
            if (entry.second != QR_NO_MATERIAL)
            {
                qrDestroyMaterial(g_dynPbrInstance, entry.second);
            }
        }
        for (const auto &entry : g_dynEyeballMatCache)
        {
            if (entry.second != QR_NO_MATERIAL)
            {
                qrDestroyMaterial(g_dynPbrInstance, entry.second);
            }
        }
    }
    g_dynPbrCache.clear();
    g_dynEyeballMatCache.clear();
    g_dynEmissiveLights.clear();
    g_dynDtalBudget = 0;
    g_dynPbrInstance = nullptr;
    ClearD3PredecodedImageCache();
}

uint32_t QrayDynamics_GetLastUploadedSurfaces(void)
{
    return g_lastUploadedSurfaces;
}

uint32_t QrayDynamics_GetLastUploadedFpvSurfaces(void)
{
    return g_lastUploadedFpvSurfaces;
}

uint32_t QrayDynamics_GetLastInstancedSurfaces(void)
{
    return g_lastInstancedSurfaces;
}

uint32_t QrayDynamics_GetLastRigidCachedSurfaces(void)
{
    return g_lastRigidCachedSurfaces;
}

uint32_t QrayDynamics_GetCachedRigidMeshCount(void)
{
    return static_cast<uint32_t>(g_rigidMeshCache.size());
}

bool QrayDynamics_CanBuildDynamicMaterial(void)
{
    return g_dynMatBudget.CanBuildAnother();
}

void QrayDynamics_RecordDynamicMaterialBuild(double durationMs)
{
    g_dynMatBudget.RecordBuild(durationMs);
}
