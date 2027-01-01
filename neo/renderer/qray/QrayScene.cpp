#include "sys/platform.h"
#include "sys/sys_public.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/FileSystem.h"
#include "renderer/tr_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/qray/D3Culling.h"
#include "renderer/qray/D3ImageDecoder.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/D3QrayParamRegistry.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayConsole.h"
#include "renderer/qray/QrayDecals.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayEffects.h"
#include "renderer/qray/QrayGameplayFx.h"
#include "renderer/qray/QrayLights.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayScene.h"

#include <EditorDecorations.h>
#include <EditorDtalPipeline.h>
#include <EditorOverlayPipeline.h>
#include <EditorSceneRuntime.h>
#include <EditorSession.h>
#include <EditorSettings.h>
#include <EditorSpatial.h>
#include <qray/effects_policy.h>
#include <qray/qray.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

idCVar r_qrayUpscaler("r_qrayUpscaler", "fsr4_balanced", CVAR_RENDERER | CVAR_ARCHIVE,
                      "QuakeRay upscaler: native, fsr3, fsr3_balanced, fsr3_performance, fsr4, fsr4_balanced, fsr4_performance, balanced, auto, auto_balanced");
idCVar r_qrayExposureBias("r_qrayExposureBias", "0", CVAR_RENDERER | CVAR_ARCHIVE,
                          "QuakeRay Doom 3 fallback exposure bias in EV stops (used when no authored config.cfg is loaded or modified live)");
idCVar r_qrayTonemap("r_qrayTonemap", "q2rtx", CVAR_RENDERER | CVAR_ARCHIVE,
                     "QuakeRay tonemapper: q2rtx, agx, aces, reinhard, sdr, off");
idCVar r_qrayMinLuminance("r_qrayMinLuminance", "-1", CVAR_RENDERER | CVAR_ARCHIVE,
                          "QuakeRay minimum adapted luminance override (-1=use SDK/editor default 0.0035)");
idCVar r_qrayEmissionBoost("r_qrayEmissionBoost", "2.5", CVAR_RENDERER | CVAR_ARCHIVE,
                           "QuakeRay emissive map boost");
idCVar r_qrayTruelight("r_qrayTruelight", "0", CVAR_RENDERER | CVAR_ARCHIVE,
                       "QuakeRay truelight emissive DTAL mode (0=Doom3 lights, 1=truelight)");
idCVar r_qrayPortalCullStatic("r_qrayPortalCullStatic", "1", CVAR_RENDERER | CVAR_ARCHIVE,
                              "Portal-area culling for static DTAL, authored lights, and static overlays (0=off, 1=on)");
idCVar r_qrayDtalCullDist("r_qrayDtalCullDist", "1004", CVAR_RENDERER | CVAR_ARCHIVE,
                          "360-degree radial cull distance in Doom 3 units for static/dynamic DTAL lights (0=unlimited)");
idCVar r_qrayDtalMaxReach("r_qrayDtalMaxReach", "12.0", CVAR_RENDERER | CVAR_ARCHIVE,
                          "Maximum DTAL LightGrid reach cap in meters (0=SDK default 64m)");
idCVar r_qrayLightCullDist("r_qrayLightCullDist", "1600", CVAR_RENDERER | CVAR_ARCHIVE,
                           "360-degree radial cull distance in Doom 3 units for Doom 3 and authored lights (0=unlimited)");
idCVar r_qrayOverlayCullDist("r_qrayOverlayCullDist", "1400", CVAR_RENDERER | CVAR_ARCHIVE,
                             "360-degree radial cull distance in Doom 3 units for static overlays and authored decals (0=unlimited)");
idCVar r_qrayMaterialsPath("r_qrayMaterialsPath", "", CVAR_RENDERER,
                           "Optional override path to qray.materials.yaml");
idCVar r_qrayLightsPath("r_qrayLightsPath", "", CVAR_RENDERER,
                        "Optional override path to qray.lights.yaml");
idCVar r_qrayModelsPath("r_qrayModelsPath", "", CVAR_RENDERER,
                        "Optional override path to qray.models.yaml");
idCVar r_qrayConfigPath("r_qrayConfigPath", "", CVAR_RENDERER,
                        "Optional override path to qray config file");
idCVar r_qrayCameraMedia("r_qrayCameraMedia", "-1", CVAR_RENDERER | CVAR_INTEGER,
                         "Game-published camera liquid media (-1=volume probe, 0=vacuum, 1=water, 2=acid)",
                         -1, 2);

namespace
{

EditorAssetSource g_assets;
EditorSceneRuntime g_runtime;
EditorMaterialsDocument g_activeMaterialsDoc;
bool g_vfsConfigured = false;
bool g_hasStaticScene = false;
bool g_uploadingStaticScene = false;
bool g_hasAuthoredSky = false;
bool g_hasAuthoredConfig = false;
bool g_seededMenuDefaults = false;
bool g_minLuminanceLiveOverride = false;
bool g_replacedStandardLights = false;
bool g_lastFrameHasActiveLightShafts = false;
size_t g_populatedNormalMaps = 0;
size_t g_populatedHeightMaps = 0;
size_t g_populatedGlossMaps = 0;
size_t g_remappedSurfaceOverrides = 0;
std::vector<std::array<float, 3>> g_staticMapLightOrigins;
std::vector<D3MapLightSpawnDesc> g_mapLightSpawnDescs;
std::unordered_map<std::string, size_t> g_authoredLightsByEntity;
void RebuildAuthoredLightsByEntityIndex();
std::vector<D3BakedStaticEntity> g_bakedStaticEntities;
std::unordered_map<std::string, std::vector<D3BakedStaticEntity>> g_bakedByModel;
D3SurfaceOverrideIndex g_surfaceOverrideIndex;
std::unordered_map<std::string, bool> g_authoredDtalCache;
bool g_authoredDtalCacheTruelightActive = false;
const idRenderWorldLocal *g_loadedWorld = nullptr;
const idRenderWorldLocal *g_prewarmedWorld = nullptr;
std::string g_loadedProcPath;
QrInstance g_uploadedInstance = nullptr;
QrCubemap g_skyCubemap = QR_NULL_HANDLE;
uint32_t g_skyCubemapSize = 0u;
bool g_hasSkyBrightPoint = false;
bool g_hasSkyBrightPointThreshold = false;
float g_skyBrightPointThreshold = 0.0f;
float g_skyBrightPointDir[3] = { 0.0f, 0.0f, 1.0f };
float g_skyBrightPointRgb[3] = { 0.0f, 0.0f, 0.0f };

void ResetSkyCubemapHandle()
{
    g_skyCubemap = QR_NULL_HANDLE;
    g_skyCubemapSize = 0u;
    g_hasSkyBrightPoint = false;
    g_hasSkyBrightPointThreshold = false;
}

void DestroySkyCubemapResources(QrInstance inst)
{
    if (inst && g_skyCubemap != QR_NULL_HANDLE)
    {
        qrDestroyCubemap(inst, g_skyCubemap);
    }
    ResetSkyCubemapHandle();
}

void CreateSkyCubemapResources(QrInstance inst)
{
    DestroySkyCubemapResources(inst);
    if (!inst)
    {
        return;
    }
    std::array<std::vector<uint8_t>, 6> faces;
    uint32_t sideSize = 0u;
    if (!BuildD3VulkanCubemapFaces(g_runtime.scene, faces, sideSize))
    {
        return;
    }
    QrCubemapCreateInfo info{};
    info.sideSize = sideSize;
    info.useMipmaps = QR_TRUE;
    info.filter = QR_SAMPLER_FILTER_LINEAR;
    for (uint32_t i = 0; i < 6u; ++i)
    {
        info.pData[i] = faces[static_cast<size_t>(i)].empty()
            ? nullptr
            : faces[static_cast<size_t>(i)].data();
    }
    QrCubemap created = QR_NULL_HANDLE;
    if (qrCreateCubemap(inst, &info, &created) == QR_SUCCESS && created != QR_NULL_HANDLE)
    {
        g_skyCubemap = created;
        g_skyCubemapSize = sideSize;
    }
    else
    {
        Sys_Printf("QuakeRay WARNING: qrCreateCubemap failed for %s (side=%u)\n",
                   g_loadedProcPath.c_str(), sideSize);
    }
}

void ClearFogVolumesResources(QrInstance inst)
{
    if (inst)
    {
        qrSetFogVolumes(inst, 0u, nullptr);
    }
    QrayLights_Reset();
}

uint64_t g_spatialCacheGen = 1ull;

struct StaticSpatialEntry
{
    D3CachedPortalAreas areas;
    float center[3] = { 0.0f, 0.0f, 0.0f };
    float radiusUnits = 0.0f;
    float naturalReachM = 0.0f;
    bool hasNaturalReach = false;
};

struct StaticSpatialCache
{
    const idRenderWorldLocal *world = nullptr;
    uint64_t gen = 0ull;
    std::vector<StaticSpatialEntry> entries;
};

StaticSpatialCache g_staticDtalSpatialCache;
StaticSpatialCache g_sceneLightSpatialCache;
StaticSpatialCache g_customLightSpatialCache;
StaticSpatialCache g_staticOverlaySpatialCache;
StaticSpatialCache g_authoredDecalSpatialCache;

void InvalidateStaticSpatialCaches()
{
    ++g_spatialCacheGen;
    g_staticDtalSpatialCache.entries.clear();
    g_sceneLightSpatialCache.entries.clear();
    g_customLightSpatialCache.entries.clear();
    g_staticOverlaySpatialCache.entries.clear();
    g_authoredDecalSpatialCache.entries.clear();
}

float ComputeDistance3(const float a[3], const float b[3])
{
    const float dx = a[0] - b[0];
    const float dy = a[1] - b[1];
    const float dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void PopulateCachedPortalAreasFromBounds(const idRenderWorldLocal *rw, const idBounds &bounds,
                                         const float *fallbackPos, const float *fallbackNormal,
                                         D3CachedPortalAreas &out)
{
    out.Clear();
    if (!rw || bounds.IsCleared())
    {
        return;
    }
    int areaBuf[kD3MaxCachedPortalAreas]{};
    const int numFound = rw->BoundsInAreas(bounds, areaBuf, static_cast<int>(kD3MaxCachedPortalAreas));
    for (int i = 0; i < numFound && i < static_cast<int>(kD3MaxCachedPortalAreas); ++i)
    {
        out.AddUnique(areaBuf[i]);
    }
    if (out.count == 0u && fallbackPos != nullptr)
    {
        if (fallbackNormal != nullptr)
        {
            const float nLenSq = fallbackNormal[0] * fallbackNormal[0] +
                                 fallbackNormal[1] * fallbackNormal[1] +
                                 fallbackNormal[2] * fallbackNormal[2];
            if (nLenSq > 1e-6f && std::isfinite(nLenSq))
            {
                const float invLen = 1.0f / std::sqrt(nLenSq);
                const float nx = fallbackNormal[0] * invLen;
                const float ny = fallbackNormal[1] * invLen;
                const float nz = fallbackNormal[2] * invLen;
                const int p4 = rw->PointInArea(idVec3(fallbackPos[0] + nx * 4.0f,
                                                      fallbackPos[1] + ny * 4.0f,
                                                      fallbackPos[2] + nz * 4.0f));
                if (p4 >= 0)
                {
                    out.AddUnique(p4);
                    return;
                }
                const int p12 = rw->PointInArea(idVec3(fallbackPos[0] + nx * 12.0f,
                                                       fallbackPos[1] + ny * 12.0f,
                                                       fallbackPos[2] + nz * 12.0f));
                if (p12 >= 0)
                {
                    out.AddUnique(p12);
                    return;
                }
            }
        }
        const int p0 = rw->PointInArea(idVec3(fallbackPos[0], fallbackPos[1], fallbackPos[2]));
        if (p0 >= 0)
        {
            out.AddUnique(p0);
        }
    }
}

void ComputeAreaLightCenterAndRadiusUnits(const QrTexturedAreaLightUploadInfo &info,
                                          float outCenter[3], float &outRadiusUnits,
                                          idBounds *outBounds)
{
    const int numVerts = std::clamp(info.numVerts, 0, MAX_TEXTURED_AREA_LIGHT_VERTS);
    if (outBounds)
    {
        outBounds->Clear();
    }
    if (numVerts <= 0)
    {
        outCenter[0] = info.C.data[0];
        outCenter[1] = info.C.data[1];
        outCenter[2] = info.C.data[2];
        constexpr float kPi = 3.14159265358979323846f;
        outRadiusUnits = std::sqrt(std::max(SafePositiveD3Float(info.area) / kPi, 0.0f));
        if (outBounds)
        {
            outBounds->AddPoint(idVec3(outCenter[0], outCenter[1], outCenter[2]));
        }
        return;
    }

    float uvCenter[2] = { 0.0f, 0.0f };
    for (int i = 0; i < numVerts; ++i)
    {
        uvCenter[0] += info.uvVerts[i].data[0];
        uvCenter[1] += info.uvVerts[i].data[1];
    }
    uvCenter[0] /= static_cast<float>(numVerts);
    uvCenter[1] /= static_cast<float>(numVerts);
    for (int a = 0; a < 3; ++a)
    {
        outCenter[a] = info.C.data[a] + info.A.data[a] * uvCenter[0] + info.B.data[a] * uvCenter[1];
    }

    float maxDistSq = 0.0f;
    for (int i = 0; i < numVerts; ++i)
    {
        const float u = info.uvVerts[i].data[0];
        const float v = info.uvVerts[i].data[1];
        const float px = info.C.data[0] + info.A.data[0] * u + info.B.data[0] * v;
        const float py = info.C.data[1] + info.A.data[1] * u + info.B.data[1] * v;
        const float pz = info.C.data[2] + info.A.data[2] * u + info.B.data[2] * v;
        if (outBounds)
        {
            outBounds->AddPoint(idVec3(px, py, pz));
        }
        const float dx = px - outCenter[0];
        const float dy = py - outCenter[1];
        const float dz = pz - outCenter[2];
        maxDistSq = std::max(maxDistSq, dx * dx + dy * dy + dz * dz);
    }
    outRadiusUnits = std::sqrt(maxDistSq);
}

void EnsureStaticDtalSpatialCache(const idRenderWorldLocal *rw)
{
    const auto &lights = g_runtime.emissiveLights;
    if (g_staticDtalSpatialCache.world == rw && g_staticDtalSpatialCache.gen == g_spatialCacheGen &&
        g_staticDtalSpatialCache.entries.size() == lights.size())
    {
        return;
    }
    g_staticDtalSpatialCache.world = rw;
    g_staticDtalSpatialCache.gen = g_spatialCacheGen;
    g_staticDtalSpatialCache.entries.assign(lights.size(), StaticSpatialEntry{});
    for (size_t i = 0; i < lights.size(); ++i)
    {
        const EditorEmissiveLight &entry = lights[i];
        StaticSpatialEntry &sp = g_staticDtalSpatialCache.entries[i];
        idBounds bounds;
        ComputeAreaLightCenterAndRadiusUnits(entry.info, sp.center, sp.radiusUnits, &bounds);
        if (entry.info.numVerts <= 0)
        {
            sp.center[0] = entry.center[0];
            sp.center[1] = entry.center[1];
            sp.center[2] = entry.center[2];
            bounds.Clear();
            bounds.AddPoint(idVec3(sp.center[0], sp.center[1], sp.center[2]));
        }
        const idVec3 nOffset(entry.info.normal.data[0] * 4.0f,
                             entry.info.normal.data[1] * 4.0f,
                             entry.info.normal.data[2] * 4.0f);
        bounds.AddPoint(idVec3(sp.center[0], sp.center[1], sp.center[2]) + nOffset);
        bounds.ExpandSelf(4.0f);
        PopulateCachedPortalAreasFromBounds(rw, bounds, sp.center, entry.info.normal.data, sp.areas);
        sp.naturalReachM = EstimateD3TexturedAreaNaturalReachMeters(
            entry.info.color.data, entry.info.area, entry.info.meanEmiss, sp.radiusUnits,
            kEditorUnitsPerMeter);
        sp.hasNaturalReach = true;
    }
}

void EnsureEditorLightSpatialCache(const idRenderWorldLocal *rw,
                                   const std::vector<EditorLight> &lights,
                                   StaticSpatialCache &cache)
{
    if (cache.world == rw && cache.gen == g_spatialCacheGen &&
        cache.entries.size() == lights.size())
    {
        return;
    }
    cache.world = rw;
    cache.gen = g_spatialCacheGen;
    cache.entries.assign(lights.size(), StaticSpatialEntry{});
    for (size_t i = 0; i < lights.size(); ++i)
    {
        const EditorLight &l = lights[i];
        StaticSpatialEntry &sp = cache.entries[i];
        sp.center[0] = l.position[0] + (l.hasOffset ? l.offset[0] : 0.0f);
        sp.center[1] = l.position[1] + (l.hasOffset ? l.offset[1] : 0.0f);
        sp.center[2] = l.position[2] + (l.hasOffset ? l.offset[2] : 0.0f);
        sp.radiusUnits = std::max(0.0f, l.radius);
        idBounds bounds(idVec3(sp.center[0] - 8.0f, sp.center[1] - 8.0f, sp.center[2] - 8.0f),
                        idVec3(sp.center[0] + 8.0f, sp.center[1] + 8.0f, sp.center[2] + 8.0f));
        PopulateCachedPortalAreasFromBounds(rw, bounds, sp.center, nullptr, sp.areas);
    }
}

void EnsureStaticOverlaySpatialCache(const idRenderWorldLocal *rw)
{
    const auto &overlays = g_runtime.scene.overlaySurfaces;
    if (g_staticOverlaySpatialCache.world == rw &&
        g_staticOverlaySpatialCache.gen == g_spatialCacheGen &&
        g_staticOverlaySpatialCache.entries.size() == overlays.size())
    {
        return;
    }
    g_staticOverlaySpatialCache.world = rw;
    g_staticOverlaySpatialCache.gen = g_spatialCacheGen;
    g_staticOverlaySpatialCache.entries.assign(overlays.size(), StaticSpatialEntry{});
    for (size_t i = 0; i < overlays.size(); ++i)
    {
        const EditorOverlaySurface &surf = overlays[i];
        StaticSpatialEntry &sp = g_staticOverlaySpatialCache.entries[i];
        idBounds bounds;
        bounds.Clear();
        if (surf.hasBounds)
        {
            bounds.AddPoint(idVec3(surf.boundsMin[0], surf.boundsMin[1], surf.boundsMin[2]));
            bounds.AddPoint(idVec3(surf.boundsMax[0], surf.boundsMax[1], surf.boundsMax[2]));
        }
        else
        {
            for (const QrVertex &v : surf.vertices)
            {
                bounds.AddPoint(idVec3(v.position[0], v.position[1], v.position[2]));
            }
        }
        if (bounds.IsCleared())
        {
            continue;
        }
        const idVec3 c = bounds.GetCenter();
        sp.center[0] = c.x;
        sp.center[1] = c.y;
        sp.center[2] = c.z;
        sp.radiusUnits = bounds.GetRadius();
        bounds.ExpandSelf(4.0f);
        PopulateCachedPortalAreasFromBounds(rw, bounds, sp.center, nullptr, sp.areas);
    }
}

void EnsureAuthoredDecalSpatialCache(const idRenderWorldLocal *rw)
{
    const auto &meshes = g_runtime.authoredDecalMeshes;
    if (g_authoredDecalSpatialCache.world == rw &&
        g_authoredDecalSpatialCache.gen == g_spatialCacheGen &&
        g_authoredDecalSpatialCache.entries.size() == meshes.size())
    {
        return;
    }
    g_authoredDecalSpatialCache.world = rw;
    g_authoredDecalSpatialCache.gen = g_spatialCacheGen;
    g_authoredDecalSpatialCache.entries.assign(meshes.size(), StaticSpatialEntry{});
    for (size_t i = 0; i < meshes.size(); ++i)
    {
        const EditorAuthoredDecalMesh &mesh = meshes[i];
        if (!mesh.valid)
        {
            continue;
        }
        StaticSpatialEntry &sp = g_authoredDecalSpatialCache.entries[i];
        idBounds bounds(idVec3(mesh.boundsMin[0], mesh.boundsMin[1], mesh.boundsMin[2]),
                        idVec3(mesh.boundsMax[0], mesh.boundsMax[1], mesh.boundsMax[2]));
        const idVec3 c = bounds.GetCenter();
        sp.center[0] = c.x;
        sp.center[1] = c.y;
        sp.center[2] = c.z;
        sp.radiusUnits = bounds.GetRadius();
        bounds.ExpandSelf(4.0f);
        PopulateCachedPortalAreasFromBounds(rw, bounds, sp.center, nullptr, sp.areas);
    }
}

bool ShouldKeepStaticPortalEntry(const viewDef_t *vd, const StaticSpatialEntry &sp, bool portalCull)
{
    if (!portalCull || !vd || !vd->connectedAreas || !vd->renderWorld || vd->areaNum < 0)
    {
        return true;
    }
    return sp.areas.TouchesConnectedAreas(vd->connectedAreas, vd->renderWorld->numPortalAreas);
}

void AppendDtalReachOverride(const EditorEmissiveLight &entry, float radiusUnits, float maxReachM,
                             std::vector<uint64_t> &outReachIds,
                             std::vector<float> &outReachMeters)
{
    const float naturalM = EstimateD3TexturedAreaNaturalReachMeters(
        entry.info.color.data, entry.info.area, entry.info.meanEmiss, radiusUnits,
        kEditorUnitsPerMeter);
    outReachIds.push_back(entry.info.uniqueID);
    outReachMeters.push_back(ComputeD3CappedLightReachMeters(naturalM, maxReachM));
}

QrTonemapMode ResolveTonemapMode()
{
    const idStr raw = r_qrayTonemap.GetString();
    if (idStr::Icmp(raw.c_str(), "agx") == 0)
    {
        return QR_TONEMAP_MODE_AGX;
    }
    if (idStr::Icmp(raw.c_str(), "aces") == 0)
    {
        return QR_TONEMAP_MODE_ACES;
    }
    if (idStr::Icmp(raw.c_str(), "reinhard") == 0)
    {
        return QR_TONEMAP_MODE_REINHARD;
    }
    if (idStr::Icmp(raw.c_str(), "sdr") == 0)
    {
        return QR_TONEMAP_MODE_SDR;
    }
    if (idStr::Icmp(raw.c_str(), "off") == 0 || idStr::Icmp(raw.c_str(), "none") == 0)
    {
        return QR_TONEMAP_MODE_OFF;
    }
    return QR_TONEMAP_MODE_Q2RTX;
}

bool SceneHasAnySkySurface()
{
    if (g_runtime.hasSkybox || !g_runtime.scene.skyboxName.empty())
    {
        return true;
    }
    for (const EditorSurface &surf : g_runtime.scene.surfaces)
    {
        if (surf.kind == EditorSurfaceKind::Sky)
        {
            return true;
        }
    }
    return false;
}

std::string DeriveLevelKeyFromProcPath(const std::string &procPath)
{
    std::string key = NormalizeEditorAssetPath(procPath);
    if (key.rfind("maps/", 0) == 0)
    {
        key.erase(0, 5);
    }
    for (const char *ext : { ".proc", ".bsp" })
    {
        const size_t extLen = std::strlen(ext);
        if (key.size() > extLen && key.compare(key.size() - extLen, extLen, ext) == 0)
        {
            key.resize(key.size() - extLen);
            break;
        }
    }
    return key;
}

std::string DeriveBaseLevelKey(const std::string &levelKey)
{
    const size_t slash = levelKey.find_last_of('/');
    return (slash != std::string::npos) ? levelKey.substr(slash + 1) : levelKey;
}

template <typename DocT>
std::string ResolveMatchingLevelKey(const DocT &doc, const std::string &fullKey,
                                    const std::string &baseKey)
{
    if (!fullKey.empty() && doc.ReadLevel(fullKey).present)
    {
        return fullKey;
    }
    if (!baseKey.empty() && baseKey != fullKey && doc.ReadLevel(baseKey).present)
    {
        return baseKey;
    }
    return fullKey;
}

bool ReadTextDocumentOverrideOrVfs(const char *overridePath, const char *vfsDefault,
                                   std::string &outText)
{
    outText.clear();
    if (overridePath && overridePath[0] != '\0')
    {
        std::ifstream f(overridePath, std::ios::binary | std::ios::ate);
        if (f)
        {
            const std::streamsize sz = f.tellg();
            if (sz > 0)
            {
                outText.resize(static_cast<size_t>(sz));
                f.seekg(0, std::ios::beg);
                if (f.read(outText.data(), sz))
                {
                    return true;
                }
                outText.clear();
            }
        }
    }
    if (vfsDefault && vfsDefault[0] != '\0')
    {
        std::vector<uint8_t> bytes;
        if (g_assets.ReadFile(vfsDefault, bytes) && !bytes.empty())
        {
            outText.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            return true;
        }
    }
    return false;
}

struct ScopedBoolGuard
{
    explicit ScopedBoolGuard(bool &flag) : m_flag(flag) { m_flag = true; }
    ~ScopedBoolGuard() { m_flag = false; }
    bool &m_flag;
};

void QraySceneLog(const char *msg)
{
    if (msg && msg[0] != '\0')
    {
        // Use Sys_Printf directly so SDK upload logs never trigger PacifierUpdate/UpdateScreen re-entrancy.
        Sys_Printf("[QuakeRayScene] %s\n", msg);
    }
}

std::string StripSlashes(std::string s)
{
    for (char &ch : s)
    {
        if (ch == '\\')
        {
            ch = '/';
        }
    }
    while (!s.empty() && s.front() == '/')
    {
        s.erase(s.begin());
    }
    while (!s.empty() && s.back() == '/')
    {
        s.pop_back();
    }
    return s;
}

void EnsureVfsConfigured()
{
    if (g_vfsConfigured)
    {
        return;
    }

    EditorAssetVfsCallbacks cbs;
    cbs.exists = [](const std::string &path) -> bool
    {
        if (!fileSystem || path.empty())
        {
            return false;
        }
        return fileSystem->ReadFile(path.c_str(), nullptr, nullptr) >= 0;
    };
    cbs.readFile = [](const std::string &path, std::vector<uint8_t> &out) -> bool
    {
        out.clear();
        if (!fileSystem || path.empty())
        {
            return false;
        }
        void *buf = nullptr;
        const int len = fileSystem->ReadFile(path.c_str(), &buf, nullptr);
        if (len < 0 || !buf)
        {
            if (buf)
            {
                fileSystem->FreeFile(buf);
            }
            return false;
        }
        const uint8_t *bytes = static_cast<const uint8_t *>(buf);
        out.assign(bytes, bytes + static_cast<size_t>(len));
        fileSystem->FreeFile(buf);
        return true;
    };
    cbs.listFiles = [](const std::string &prefix, const std::string &extension,
                       std::vector<EditorAssetCatalogEntry> &out)
    {
        if (!fileSystem)
        {
            return;
        }
        const std::string dir = StripSlashes(prefix);
        idFileList *list = fileSystem->ListFilesTree(dir.c_str(), extension.c_str(), true);
        if (!list)
        {
            return;
        }
        const int n = list->GetNumFiles();
        for (int i = 0; i < n; ++i)
        {
            const char *f = list->GetFile(i);
            if (!f || f[0] == '\0')
            {
                continue;
            }
            EditorAssetCatalogEntry entry;
            entry.path = NormalizeEditorAssetPath(f);
            entry.source = "vfs";
            out.push_back(std::move(entry));
        }
        fileSystem->FreeFileList(list);
    };

    g_assets.Clear();
    g_assets.SetVfsCallbacks(std::move(cbs));
    g_vfsConfigured = true;
}

void ClearLiveSettingCvarModifiedFlags()
{
    r_qrayUpscaler.ClearModified();
    r_qrayExposureBias.ClearModified();
    r_qrayTonemap.ClearModified();
    r_qrayMinLuminance.ClearModified();
    r_qrayEmissionBoost.ClearModified();
    r_qrayTruelight.ClearModified();
}

void ApplyUpscalerCvarToSettings(QrInstance inst, EditorRenderSettings &s)
{
    const idStr mode = r_qrayUpscaler.GetString();
    s.upscaleFsr4 = 0;
    s.upscaleFsr31 = 0;
    s.upscaleDlss = 0;
    s.renderScale = 100.0f;

    if (!inst)
    {
        return;
    }

    const bool availFsr4 =
        qrIsRenderUpscaleTechniqueAvailable(inst, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR4) == QR_TRUE;
    const bool availFsr3 =
        qrIsRenderUpscaleTechniqueAvailable(inst, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR3) == QR_TRUE;
    const bool availDlss =
        qrIsRenderUpscaleTechniqueAvailable(inst, QR_RENDER_UPSCALE_TECHNIQUE_NVIDIA_DLSS) == QR_TRUE;

    int preset = 2; // Quality default
    int dlssPreset = 1;
    bool wantFsr4 = false;
    bool wantFsr3 = false;
    bool wantDlss = false;

    if (idStr::Icmp(mode.c_str(), "fsr4") == 0 || idStr::Icmp(mode.c_str(), "fsr4_quality") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 2;
        dlssPreset = 1;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr4_balanced") == 0 ||
             idStr::Icmp(mode.c_str(), "balanced") == 0 ||
             idStr::Icmp(mode.c_str(), "auto_balanced") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 3; // Balanced (2258x1270 at 4K)
        dlssPreset = 2;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr4_performance") == 0 ||
             idStr::Icmp(mode.c_str(), "performance") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 4; // Performance
        dlssPreset = 3;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr4_ultra_performance") == 0 ||
             idStr::Icmp(mode.c_str(), "ultra_performance") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 5; // Ultra Performance
        dlssPreset = 4;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr3") == 0 || idStr::Icmp(mode.c_str(), "fsr3_quality") == 0)
    {
        wantFsr3 = true;
        preset = 2;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr3_balanced") == 0)
    {
        wantFsr3 = true;
        preset = 3;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr3_performance") == 0)
    {
        wantFsr3 = true;
        preset = 4;
    }
    else if (idStr::Icmp(mode.c_str(), "fsr3_ultra_performance") == 0)
    {
        wantFsr3 = true;
        preset = 5;
    }
    else if (idStr::Icmp(mode.c_str(), "dlss") == 0 || idStr::Icmp(mode.c_str(), "dlss_quality") == 0)
    {
        wantDlss = true;
        dlssPreset = 1;
    }
    else if (idStr::Icmp(mode.c_str(), "dlss_balanced") == 0)
    {
        wantDlss = true;
        dlssPreset = 2;
    }
    else if (idStr::Icmp(mode.c_str(), "dlss_performance") == 0)
    {
        wantDlss = true;
        dlssPreset = 3;
    }
    else if (idStr::Icmp(mode.c_str(), "dlss_ultra_performance") == 0)
    {
        wantDlss = true;
        dlssPreset = 4;
    }
    else if (idStr::Icmp(mode.c_str(), "auto") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 2;
        dlssPreset = 1;
    }

    if (wantFsr4 && availFsr4)
    {
        s.upscaleFsr4 = preset;
    }
    else if (wantFsr3 && availFsr3)
    {
        s.upscaleFsr31 = preset;
    }
    else if (wantDlss && availDlss)
    {
        s.upscaleDlss = dlssPreset;
    }
}

void ApplySkyFallbackIfNeeded(EditorRenderSettings &s)
{
    if (g_hasAuthoredSky || g_hasAuthoredConfig)
    {
        return;
    }

    if (!SceneHasAnySkySurface())
    {
        s.skyType = QR_SKY_TYPE_COLOR;
        s.skyColor[0] = 0.0f;
        s.skyColor[1] = 0.0f;
        s.skyColor[2] = 0.0f;
        s.skyBrightness = 0.0f;
        s.skyLightMultiplier = 0.0f;
        s.skyNee = false;
        s.clouds = false;
        s.godRays = false;
        g_runtime.sun.enabled = false;
        g_runtime.sun.radiance = 0.0f;
    }
    else if (g_runtime.hasSkybox || QrayScene_HasSkyCubemap() ||
             g_runtime.scene.generatedSkyboxSize > 0u)
    {
        s.skyType = QR_SKY_TYPE_CUBEMAP;
        s.skyBrightness = 1.0f;
        s.skyLightMultiplier = 1.0f;
        s.skyNee = true;
    }
    else if (g_runtime.scene.hasScrollingSky)
    {
        s.skyType = QR_SKY_TYPE_RASTERIZED_GEOMETRY;
        s.skyBrightness = 1.0f;
        s.skyLightMultiplier = 1.0f;
        s.skyNee = true;
    }
    else
    {
        // Maps with sky surfaces (e.g. d3xp portal_sky) but no cameraCubeMap/scrolling sky:
        // select procedural sky so the sky portal never renders black.
        s.skyType = QR_SKY_TYPE_PROCEDURAL;
        s.skyBrightness = 1.0f;
        s.skyLightMultiplier = 1.0f;
        s.skyNee = true;
    }
}

void ConfigureFallbackDoom3Settings(QrInstance inst)
{
    EditorRenderSettings &s = g_runtime.settings;
    s.tonemapType = static_cast<int32_t>(ResolveTonemapMode());
    s.tonemapWhite = 20.0f;
    s.tonemapChroma = 0.8f;
    s.tonemapMinLog = -8.0f;
    s.tonemapMaxLog = 0.0f;
    s.autoExposure = true;
    s.exposureBias = std::clamp(r_qrayExposureBias.GetFloat(), -8.0f, 8.0f);
    s.localExposure = 0.0f;
    s.vignetteIntensity = 0.0f;
    s.filmGrainIntensity = 0.0f;
    s.bloomEnabled = true;
    s.bloomIntensity = 0.4f;
    s.emissionMapBoost = std::clamp(r_qrayEmissionBoost.GetFloat(), 0.0f, 60.0f);
    s.emissionMaxScreenColor = 2.0f;
    s.truelight = std::clamp(r_qrayTruelight.GetFloat(), 0.0f, 2.0f);
    s.restir = 1.0f;
    s.restirCandidates = 8.0f;
    s.restirAdaptive = true;
    s.shadowRays = 1u;
    s.neeSamples = 1.0f;
    s.giLevel = 1.0f;
    s.finalGather = true;
    s.finalGatherQuality = 1;
    s.ssdo = false;
    s.dtalGroups = 0;
    s.dtalSpacing = 32.0f;
    s.dtalDebug = 0;
    s.clouds = false;
    s.cirrusEnabled = false;
    s.lightShaftsResolution = 0;
    s.bloomQuality = 1;
    s.motionBlurEnabled = true;
    s.causticsEnabled = false;
    s.transparencyFroxel = false;
    s.godRays = false;
    s.gradientCellMeters = 2.0f;

    ApplySkyFallbackIfNeeded(s);
    ApplyUpscalerCvarToSettings(inst, s);
}

void ApplyD3MaterialRuntimeDefaults(const std::shared_ptr<const D3MaterialLibrary> &matLib)
{
    g_populatedNormalMaps = 0;
    g_populatedHeightMaps = 0;
    g_populatedGlossMaps = 0;
    for (size_t i = 0; i < g_runtime.materials.Count(); ++i)
    {
        const std::string &matName = g_runtime.materials.NameAt(i);
        const D3MaterialDef *def = matLib ? matLib->Find(matName) : nullptr;
        if (def && def->IsOverlayOnly())
        {
            continue;
        }
        EditorMaterialParams &params = g_runtime.materials.At(i);
        if (!params.normalTexture.empty())
        {
            ++g_populatedNormalMaps;
        }
        if (!params.heightTexture.empty())
        {
            ++g_populatedHeightMaps;
        }
        if (!params.glossTexture.empty())
        {
            ++g_populatedGlossMaps;
        }
        if (!def)
        {
            continue;
        }
        if (def->isGlass && params.type == EditorMaterialType::None)
        {
            params.type = EditorMaterialType::Glass;
            params.glassIor = 1.50f;
            params.glassThickness = 0.02f * kEditorUnitsPerMeter;
            params.transparency = 0.85f;
            params.glassColor[0] = 1.0f;
            params.glassColor[1] = 1.0f;
            params.glassColor[2] = 1.0f;
        }
        if (def->isLightFixtureNoShadow &&
            !(EditorSurfaceUsesDtalLighting(g_runtime.settings.truelight, params) &&
              params.lightBrightness > 0.0f))
        {
            params.forceRasterize = true;
        }
        // FX-09: automatically tag Doom 3 lava/slime/water materials as particle media
        // unless qray.materials.yaml already authored an explicit particle_medium.
        if (params.particleMedium == EditorParticleMediumType::None)
        {
            const EditorParticleMediumType medium = D3MaterialLiquidMedium(*def);
            if (medium != EditorParticleMediumType::None)
            {
                params.particleMedium = medium;
                g_runtime.mediumVolumesDirty = true;
            }
        }
    }
}

bool LoadStaticSceneIntoRuntimeFromVfs()
{
    if (!fileSystem || g_loadedProcPath.empty())
    {
        return false;
    }

    EnsureVfsConfigured();

    void *buf = nullptr;
    const int len = fileSystem->ReadFile(g_loadedProcPath.c_str(), &buf, nullptr);
    if (len <= 0 || !buf)
    {
        if (buf)
        {
            fileSystem->FreeFile(buf);
        }
        Sys_Printf("QuakeRay WARNING: unable to read static .proc '%s'\n", g_loadedProcPath.c_str());
        return false;
    }

    std::vector<uint8_t> bytes(static_cast<const uint8_t *>(buf),
                               static_cast<const uint8_t *>(buf) + static_cast<size_t>(len));
    fileSystem->FreeFile(buf);

    EditorSceneLoadOptions opts;
    opts.assets = &g_assets;
    opts.includeInlineSubmodels = false; // Live entities/doors/movers upload dynamically per frame
    opts.parseBspLights = false;         // Live Doom 3 viewLights upload dynamically per frame

    std::string err;
    if (!g_runtime.LoadBspSceneMemory(bytes, g_loadedProcPath, nullptr, opts, err))
    {
        Sys_Printf("QuakeRay WARNING: LoadBspSceneMemory('%s') failed: %s\n",
                   g_loadedProcPath.c_str(), err.c_str());
        return false;
    }

    g_hasAuthoredSky = false;
    g_hasAuthoredConfig = false;
    g_minLuminanceLiveOverride = false;
    g_replacedStandardLights = false;
    g_populatedNormalMaps = 0;
    g_populatedHeightMaps = 0;
    g_populatedGlossMaps = 0;
    g_remappedSurfaceOverrides = 0;
    g_staticMapLightOrigins.clear();
    g_mapLightSpawnDescs.clear();
    g_authoredLightsByEntity.clear();
    g_bakedStaticEntities.clear();
    g_bakedByModel.clear();
    g_surfaceOverrideIndex.clear();
    g_authoredDtalCache.clear();
    g_authoredDtalCacheTruelightActive = false;
    ExtractD3ProcStaticMapLightOriginsMemory(bytes, g_loadedProcPath, opts, g_staticMapLightOrigins);
    ExtractD3MapLightSpawnDescsMemory(bytes, g_loadedProcPath, opts, g_mapLightSpawnDescs);
    ExtractD3ImmutableStaticEntitiesMemory(bytes, g_loadedProcPath, opts, g_bakedStaticEntities);
    for (const D3BakedStaticEntity &b : g_bakedStaticEntities)
    {
        g_bakedByModel[b.normalizedModel].push_back(b);
    }

    g_runtime.materials.Rebuild(g_runtime.scene);
    g_runtime.settings = EditorRenderSettings{};
    g_runtime.sun = EditorSunState{};
    g_runtime.ApplySceneRenderDefaults();

    const std::string levelKey = DeriveLevelKeyFromProcPath(g_loadedProcPath);
    const std::string baseLevelKey = DeriveBaseLevelKey(levelKey);

    std::string matsText;
    g_activeMaterialsDoc = EditorMaterialsDocument{};
    if (ReadTextDocumentOverrideOrVfs(r_qrayMaterialsPath.GetString(), "qray.materials.yaml", matsText))
    {
        g_activeMaterialsDoc.LoadFromText(std::move(matsText));
    }
    g_runtime.ApplyMaterialsDocuments(g_activeMaterialsDoc, nullptr, nullptr, nullptr, &g_assets);

    std::string modelsText;
    if (ReadTextDocumentOverrideOrVfs(r_qrayModelsPath.GetString(), "qray.models.yaml", modelsText))
    {
        EditorDecorationsDocument decDoc;
        if (decDoc.LoadFromText(std::move(modelsText)))
        {
            EditorDecorationBuildContext decCtx;
            decCtx.instance = QrayBackend_GetInstance();
            decCtx.activeMaterialsDoc = g_activeMaterialsDoc.Exists() ? &g_activeMaterialsDoc : nullptr;
            decCtx.log = QraySceneLog;
            const std::string effectiveModelsKey =
                ResolveMatchingLevelKey(decDoc, levelKey, baseLevelKey);
            g_runtime.ApplyDecorationsDocument(decDoc, effectiveModelsKey, g_assets, decCtx);
        }
    }

    std::string cfgText;
    if ((ReadTextDocumentOverrideOrVfs(r_qrayConfigPath.GetString(), "config.cfg", cfgText) ||
         ReadTextDocumentOverrideOrVfs(nullptr, "qray.cfg", cfgText)) &&
        g_runtime.ApplyConfigText(cfgText) > 0)
    {
        g_hasAuthoredConfig = true;
        ApplyD3ParamRegistryConfigText(cfgText, g_runtime.settings, g_runtime.sun);
    }

    std::string lightsText;
    g_surfaceOverrideIndex.clear();
    if (ReadTextDocumentOverrideOrVfs(r_qrayLightsPath.GetString(), "qray.lights.yaml", lightsText))
    {
        EditorLevelDocument levelDoc;
        if (levelDoc.LoadFromText(std::move(lightsText)))
        {
            const std::string effectiveLightsKey =
                ResolveMatchingLevelKey(levelDoc, levelKey, baseLevelKey);
            const EditorLevelApplyResult res =
                g_runtime.ApplyLevelDocument(levelDoc, effectiveLightsKey);
            g_hasAuthoredSky = res.hasSky;
            g_replacedStandardLights = res.replacedStandardLights;
            RebuildAuthoredLightsByEntityIndex();
            g_remappedSurfaceOverrides =
                RemapD3SurfaceOverridesByCoordinate(g_runtime.scene, g_runtime.surfaceState);
            if (g_remappedSurfaceOverrides > 0u)
            {
                g_runtime.RebuildSurfaceMask();
            }
            BuildD3SurfaceOverrideIndex(g_runtime.surfaceState, g_surfaceOverrideIndex);
        }
    }

    if (!g_hasAuthoredConfig)
    {
        ConfigureFallbackDoom3Settings(QrayBackend_GetInstance());
    }
    // Clear archived cvar dirty flags after loading scene/config so per-frame sync only applies
    // explicit live user changes (SDK Pitfall 29).
    ClearLiveSettingCvarModifiedFlags();
    QrayConsole_Init();
    QrayConsole_SyncCvarsFromRuntime(g_runtime, true);

    // Defaults for Doom 3 normal/height/gloss maps, mirror and glass assets are seeded by
    // EditorSceneRuntime::DefaultMaterialParamsFor before YAML is read, so partial YAML entries
    // and explicit clears win. Glass classification, noShadows light fixtures, and liquid particle
    // media are wired here after YAML.
    ApplyD3MaterialRuntimeDefaults(GetCachedD3MaterialLibrary(&g_assets));

    // Albedo/emissive predecode cache is no longer needed now that scene.textures holds decoded pixels.
    ClearD3PredecodedImageCache();
    return true;
}

bool UploadStaticSceneToGpu(QrInstance inst)
{
    if (!inst || !g_hasStaticScene || g_uploadingStaticScene)
    {
        return false;
    }

    ScopedBoolGuard uploadGuard(g_uploadingStaticScene);
    EnsureVfsConfigured();

    // Recover CPU scene data when GPU resources were destroyed separately (e.g. across vid_restart).
    if (g_runtime.scene.surfaces.empty())
    {
        if (!LoadStaticSceneIntoRuntimeFromVfs())
        {
            return false;
        }
    }
    else if (!g_hasAuthoredConfig && inst &&
             g_runtime.settings.upscaleFsr4 == 0 && g_runtime.settings.upscaleFsr31 == 0)
    {
        ApplyUpscalerCvarToSettings(inst, g_runtime.settings);
    }

    const QrMaterial fallbackMat = QrayBackend_GetWhiteMaterial();
    {
        std::vector<std::string> predecodeExprs;
        predecodeExprs.reserve(g_runtime.scene.textures.size() * 4u);
        for (const EditorTexture &tex : g_runtime.scene.textures)
        {
            if (!tex.defaultNormalTexture.empty())
            {
                predecodeExprs.push_back(tex.defaultNormalTexture);
            }
            if (!tex.defaultHeightTexture.empty())
            {
                predecodeExprs.push_back(tex.defaultHeightTexture);
            }
            if (!tex.defaultGlossTexture.empty())
            {
                predecodeExprs.push_back(tex.defaultGlossTexture);
            }
            if (!tex.defaultEmissiveTexture.empty())
            {
                predecodeExprs.push_back(tex.defaultEmissiveTexture);
            }
        }
        if (!predecodeExprs.empty())
        {
            PredecodeD3ImagesForLevelLoad(&g_assets, predecodeExprs);
        }
    }
    if (!g_runtime.CreateTextureMaterials(inst, g_assets, QraySceneLog))
    {
        ClearD3PredecodedImageCache();
        Sys_Printf("QuakeRay WARNING: CreateTextureMaterials failed for %s\n", g_loadedProcPath.c_str());
        return false;
    }
    QrayDynamics_ResetInstancedMeshes();
    if (!g_runtime.UploadStaticGeometry(inst, g_assets, fallbackMat, QraySceneLog))
    {
        ClearD3PredecodedImageCache();
        Sys_Printf("QuakeRay WARNING: UploadStaticGeometry failed for %s\n", g_loadedProcPath.c_str());
        return false;
    }
    ClearD3PredecodedImageCache();
    if (!g_runtime.UploadWorldClusters(inst, QraySceneLog))
    {
        Sys_Printf("QuakeRay WARNING: UploadWorldClusters failed for %s\n", g_loadedProcPath.c_str());
    }
    CreateSkyCubemapResources(inst);

    if (g_runtime.localLightVolumes.empty())
    {
        g_runtime.localLightVolumes = GenerateEditorLocalLightVolumes(g_runtime.scene);
    }
    g_runtime.hasSavedLocalVolumes = !g_runtime.localLightVolumes.empty();

    // [Map Load] SDK lifecycle order (particles-fx-and-decals.md §2):
    // reset GPU particles -> medium volumes -> vector fields -> authored fx runtime.
    qrResetGpuParticles(inst);
    g_runtime.UploadMediumVolumes(inst, nullptr, QraySceneLog);
    g_runtime.levelEffectsRuntime.Reset();
    g_runtime.syncedLevelEffects.clear();
    g_runtime.SyncLevelEffectsRuntime();
    // Game mode honors authored syncToSource emitters (only editor previews ignore them).
    g_runtime.levelEffectsRuntime.SetIgnoreSourceSync(false);
    // Mark particles dirty so Frame 1 QrayGameplayFx_UploadAndStep uploads all editor /
    // gameplay / level-FX emitters together with stable FNV-1a uniqueIDs (no index+1 -> hash
    // emitter ID switch between map load and the first rendered frame).
    g_runtime.particlesDirty = true;
    QrayDecals_Reset(inst);

    QrayPhysics_OnWorldLoaded(g_runtime.scene);

    // Re-apply fallback sky settings after CreateTextureMaterials (which updates hasSkybox)
    // when neither qray.lights.yaml nor config.cfg authored sky/atmosphere settings.
    if (!g_hasAuthoredConfig && !g_hasAuthoredSky)
    {
        ApplySkyFallbackIfNeeded(g_runtime.settings);
    }

    g_uploadedInstance = inst;
    Sys_Printf("QuakeRay: static world uploaded '%s' (%zu surfs, %zu overlays, %zu texs, bakedStatic=%zu, remappedOv=%zu, %zu normalMaps, %zu heightMaps, %zu glossMaps, %zu localVols, areaLights=%zu, authoredLights=%zu, replacedStd=%d, cfg=%d, truelight=%.2f, emisBoost=%.1f, emisLight=%.2f, expBias=%.2f, fsr4=%d, tonemap=%s)\n",
               g_loadedProcPath.c_str(), g_runtime.scene.surfaces.size(),
               g_runtime.scene.overlaySurfaces.size(), g_runtime.scene.textures.size(),
               g_bakedStaticEntities.size(), g_remappedSurfaceOverrides,
               g_populatedNormalMaps, g_populatedHeightMaps, g_populatedGlossMaps,
               g_runtime.localLightVolumes.size(),
               g_runtime.emissiveLights.size(),
               g_runtime.scene.lights.size() + g_runtime.customLights.size(),
               g_replacedStandardLights ? 1 : 0, g_hasAuthoredConfig ? 1 : 0,
               g_runtime.settings.truelight, g_runtime.settings.emissionMapBoost,
               g_runtime.settings.emissionLightIntensity, g_runtime.settings.exposureBias,
               g_runtime.settings.upscaleFsr4, QrayScene_GetTonemapName());
    return true;
}

} // namespace

void QrayScene_OnWorldLoaded(const idRenderWorldLocal *world, const char *procFilename)
{
    if (!R_UseQuakeRay() || !world || !procFilename || procFilename[0] == '\0')
    {
        return;
    }
    QrayAudio_OnMapUnload();

    const std::string normPath = NormalizeEditorAssetPath(procFilename);
    QrInstance activeInst = QrayBackend_GetInstance();
    if (g_hasStaticScene && g_loadedWorld == world && g_loadedProcPath == normPath &&
        g_uploadedInstance != nullptr && g_uploadedInstance == activeInst &&
        !g_runtime.scene.surfaces.empty())
    {
        return;
    }

    EnsureVfsConfigured();
    QrayConsole_Init();
    QrayConsole_CapturePreLoadOverrides();

    QrayDynamics_DestroyGpuResources();
    QrayEffects_DestroyGpuResources();
    QrayDecals_DestroyGpuResources();
    QrayPhysics_OnWorldFreed();
    g_runtime.levelEffectsRuntime.Reset();
    g_runtime.syncedLevelEffects.clear();

    if (activeInst)
    {
        g_runtime.DestroyGpuResources(activeInst);
    }
    else
    {
        g_runtime.ResetGpuHandlesOnly();
    }
    DestroySkyCubemapResources(activeInst);
    ClearFogVolumesResources(activeInst);
    g_uploadedInstance = nullptr;
    g_hasStaticScene = false;
    g_prewarmedWorld = nullptr;
    g_activeMaterialsDoc = EditorMaterialsDocument{};
    g_surfaceOverrideIndex.clear();
    g_authoredDtalCache.clear();
    g_authoredDtalCacheTruelightActive = false;
    InvalidateStaticSpatialCaches();
    g_loadedWorld = world;
    g_loadedProcPath = normPath;

    if (!LoadStaticSceneIntoRuntimeFromVfs())
    {
        return;
    }

    g_hasStaticScene = true;

    if (QrInstance inst = QrayBackend_GetInstance())
    {
        UploadStaticSceneToGpu(inst);
    }
}

void QrayScene_OnWorldFreed(const idRenderWorldLocal *world)
{
    if (world && g_loadedWorld && world != g_loadedWorld)
    {
        return;
    }
    QrayAudio_OnMapUnload();

    QrayDynamics_DestroyGpuResources();
    QrayEffects_DestroyGpuResources();
    QrayDecals_DestroyGpuResources();
    QrayPhysics_OnWorldFreed();
    g_runtime.levelEffectsRuntime.Reset();
    g_runtime.syncedLevelEffects.clear();

    QrInstance inst = QrayBackend_GetInstance();
    if (inst)
    {
        qrSetFogVolumes(inst, 0u, nullptr);
        g_runtime.DestroyGpuResources(inst);
    }
    else
    {
        g_runtime.ResetGpuHandlesOnly();
    }
    DestroySkyCubemapResources(inst);
    ClearFogVolumesResources(inst);
    r_qrayCameraMedia.SetInteger(-1);

    QrayBackend_ClearViewPose();

    g_runtime.scene = EditorScene{};
    g_runtime.localLightVolumes.clear();
    g_staticMapLightOrigins.clear();
    g_mapLightSpawnDescs.clear();
    g_authoredLightsByEntity.clear();
    g_bakedStaticEntities.clear();
    g_bakedByModel.clear();
    g_surfaceOverrideIndex.clear();
    g_authoredDtalCache.clear();
    g_authoredDtalCacheTruelightActive = false;
    InvalidateStaticSpatialCaches();
    g_activeMaterialsDoc = EditorMaterialsDocument{};
    g_hasStaticScene = false;
    g_hasAuthoredSky = false;
    g_hasAuthoredConfig = false;
    g_minLuminanceLiveOverride = false;
    g_replacedStandardLights = false;
    g_populatedNormalMaps = 0;
    g_populatedHeightMaps = 0;
    g_populatedGlossMaps = 0;
    g_remappedSurfaceOverrides = 0;
    g_uploadedInstance = nullptr;
    g_loadedWorld = nullptr;
    g_prewarmedWorld = nullptr;
    g_loadedProcPath.clear();
}

bool QrayScene_HasCustomMinLuminance(float *outValue)
{
    const float val = r_qrayMinLuminance.GetFloat();
    if ((!g_hasAuthoredConfig || g_minLuminanceLiveOverride) && val > 0.0f)
    {
        if (outValue)
        {
            *outValue = std::clamp(val, 0.0035f, 4.0f);
        }
        return true;
    }
    return false;
}

float QrayScene_GetMinLuminance(void)
{
    float customVal = 0.0f;
    if (QrayScene_HasCustomMinLuminance(&customVal))
    {
        return customVal;
    }
    return QR_DEFAULT_EXPOSURE_MIN_LUMINANCE;
}

const char *QrayScene_GetTonemapName(void)
{
    const QrTonemapMode mode = g_hasStaticScene
        ? static_cast<QrTonemapMode>(g_runtime.settings.tonemapType)
        : ResolveTonemapMode();
    switch (mode)
    {
    case QR_TONEMAP_MODE_AGX:
        return "agx";
    case QR_TONEMAP_MODE_ACES:
        return "aces";
    case QR_TONEMAP_MODE_REINHARD:
        return "reinhard";
    case QR_TONEMAP_MODE_SDR:
        return "sdr";
    case QR_TONEMAP_MODE_OFF:
        return "off";
    case QR_TONEMAP_MODE_Q2RTX:
    default:
        return "q2rtx";
    }
}

void QrayScene_OnEndLevelLoad(const idRenderWorldLocal *world)
{
    const idRenderWorldLocal *target = world ? world : g_loadedWorld;
    QrayScene_EnsureGpuUploaded();
    if (!target || !QrayBackend_GetInstance())
    {
        return;
    }
    QrayBackend_PrewarmCommonUiMaterials();
    g_prewarmedWorld = target;
}

void QrayScene_OnPostSpawnPrewarm(const idRenderWorldLocal *world)
{
    if (!R_UseQuakeRay())
    {
        return;
    }
    const idRenderWorldLocal *target = world ? world : g_loadedWorld;
    QrayScene_EnsureGpuUploaded();
    if (!target || !QrayBackend_GetInstance())
    {
        return;
    }
    QrayDynamics_PrewarmWorld(target);
    g_prewarmedWorld = target;
}

void QrayScene_EnsureGpuUploaded(void)
{
    if (!g_hasStaticScene)
    {
        return;
    }
    QrInstance inst = QrayBackend_GetInstance();
    if (inst && g_uploadedInstance != inst)
    {
        UploadStaticSceneToGpu(inst);
    }
}

void QrayScene_DestroyGpuResources(void)
{
    QrayDynamics_DestroyGpuResources();
    QrayEffects_DestroyGpuResources();
    QrayDecals_DestroyGpuResources();
    g_runtime.levelEffectsRuntime.Reset();
    g_runtime.syncedLevelEffects.clear();

    QrInstance inst = QrayBackend_GetInstance();
    if (inst)
    {
        qrSetFogVolumes(inst, 0u, nullptr);
        g_runtime.DestroyGpuResources(inst);
    }
    else
    {
        g_runtime.ResetGpuHandlesOnly();
    }
    DestroySkyCubemapResources(inst);
    ClearFogVolumesResources(inst);
    g_uploadedInstance = nullptr;
    g_prewarmedWorld = nullptr;
    g_seededMenuDefaults = false;
}

void QrayScene_SyncSettings(void)
{
    QrInstance inst = QrayBackend_GetInstance();
    QrayConsole_Init();
    if (!g_hasStaticScene && !g_seededMenuDefaults)
    {
        QrayConsole_CapturePreLoadOverrides();
        EnsureVfsConfigured();
        std::string cfgText;
        if ((ReadTextDocumentOverrideOrVfs(r_qrayConfigPath.GetString(), "config.cfg", cfgText) ||
             ReadTextDocumentOverrideOrVfs(nullptr, "qray.cfg", cfgText)) &&
            g_runtime.ApplyConfigText(cfgText) > 0)
        {
            g_hasAuthoredConfig = true;
            ApplyD3ParamRegistryConfigText(cfgText, g_runtime.settings, g_runtime.sun);
        }
        ClearLiveSettingCvarModifiedFlags();
        QrayConsole_SyncCvarsFromRuntime(g_runtime, true);
        g_seededMenuDefaults = true;
    }
    QrayConsole_SyncModifiedCvarsToRuntime(g_runtime, inst);

    if (!g_hasStaticScene && inst &&
        g_runtime.settings.upscaleFsr4 == 0 && g_runtime.settings.upscaleFsr31 == 0 &&
        g_runtime.settings.upscaleDlss == 0 &&
        idStr::Icmp(r_qrayUpscaler.GetString(), "native") != 0)
    {
        ApplyUpscalerCvarToSettings(inst, g_runtime.settings);
    }
}

bool QrayScene_IsUploading(void)
{
    return g_uploadingStaticScene;
}

bool QrayScene_IsWorldReady(const idRenderWorldLocal *world)
{
    return g_hasStaticScene && g_uploadedInstance != nullptr &&
           g_uploadedInstance == QrayBackend_GetInstance() &&
           (!world || !g_loadedWorld || world == g_loadedWorld);
}

bool QrayScene_HasLoadedWorld(void)
{
    return g_hasStaticScene;
}

bool QrayScene_HasAuthoredStandardLights(void)
{
    return g_hasStaticScene && g_replacedStandardLights;
}

bool QrayScene_HasAuthoredSky(void)
{
    return g_hasStaticScene && g_hasAuthoredSky;
}

bool QrayScene_HasActiveSun(void)
{
    return g_hasStaticScene &&
           (g_runtime.sun.enabled ||
            (g_runtime.settings.skyType == QR_SKY_TYPE_PROCEDURAL &&
             g_runtime.settings.timeOfDayEnable));
}

namespace
{

std::string LowercaseEntityKey(const std::string &s)
{
    std::string out = s;
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

void RebuildAuthoredLightsByEntityIndex()
{
    g_authoredLightsByEntity.clear();
    for (size_t i = 0u; i < g_runtime.scene.lights.size(); ++i)
    {
        EditorLight &light = g_runtime.scene.lights[i];
        if (light.entityName.empty() && !g_mapLightSpawnDescs.empty())
        {
            float bestDist2 = 1.0f;
            const D3MapLightSpawnDesc *best = nullptr;
            for (const D3MapLightSpawnDesc &desc : g_mapLightSpawnDescs)
            {
                if (desc.entityName.empty())
                {
                    continue;
                }
                const float dx = light.position[0] - desc.origin[0];
                const float dy = light.position[1] - desc.origin[1];
                const float dz = light.position[2] - desc.origin[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 <= bestDist2)
                {
                    bestDist2 = d2;
                    best = &desc;
                }
            }
            if (best != nullptr)
            {
                light.entityName = best->entityName;
                light.dynamicEntity = light.dynamicEntity || best->dynamicEntity;
            }
        }
        else if (!light.entityName.empty())
        {
            const std::string key = LowercaseEntityKey(light.entityName);
            for (const D3MapLightSpawnDesc &desc : g_mapLightSpawnDescs)
            {
                if (!desc.entityName.empty() && LowercaseEntityKey(desc.entityName) == key)
                {
                    light.dynamicEntity = light.dynamicEntity || desc.dynamicEntity;
                    break;
                }
            }
        }
        if (!light.entityName.empty())
        {
            g_authoredLightsByEntity.emplace(LowercaseEntityKey(light.entityName), i);
        }
    }
}

} // namespace

bool QrayScene_MatchesStaticMapLightOrigin(const float pos[3], float toleranceUnits)
{
    if (!pos || g_staticMapLightOrigins.empty() || toleranceUnits < 0.0f)
    {
        return false;
    }
    const float tolSq = toleranceUnits * toleranceUnits;
    for (const std::array<float, 3> &orig : g_staticMapLightOrigins)
    {
        const float dx = pos[0] - orig[0];
        const float dy = pos[1] - orig[1];
        const float dz = pos[2] - orig[2];
        if (dx * dx + dy * dy + dz * dz <= tolSq)
        {
            return true;
        }
    }
    return false;
}

const std::vector<D3MapLightSpawnDesc> &QrayScene_GetMapLightSpawnDescs(void)
{
    return g_mapLightSpawnDescs;
}

const EditorLight *QrayScene_FindAuthoredLightByEntityName(const std::string &entityName)
{
    if (entityName.empty() || g_authoredLightsByEntity.empty())
    {
        return nullptr;
    }
    const auto it = g_authoredLightsByEntity.find(LowercaseEntityKey(entityName));
    if (it == g_authoredLightsByEntity.end() || it->second >= g_runtime.scene.lights.size())
    {
        return nullptr;
    }
    return &g_runtime.scene.lights[it->second];
}

bool QrayScene_GetAuthoredMaterialOverride(const std::string &normName,
                                           EditorMaterialParams &outParams)
{
    if (normName.empty() || !g_hasStaticScene || !g_activeMaterialsDoc.Exists())
    {
        return false;
    }
    EditorMaterialParams params;
    if (!g_activeMaterialsDoc.ReadMaterial(normName, params))
    {
        return false;
    }
    outParams = params;
    return true;
}

bool QrayScene_MaterialUsesAuthoredDtal(const std::string &normName)
{
    if (normName.empty() || !g_hasStaticScene || !(g_runtime.settings.truelight > 0.0f))
    {
        return false;
    }
    const bool truelightActive = (g_runtime.settings.truelight > 0.0f);
    if (!g_authoredDtalCacheTruelightActive || g_authoredDtalCacheTruelightActive != truelightActive)
    {
        g_authoredDtalCache.clear();
        g_authoredDtalCacheTruelightActive = truelightActive;
    }
    if (const auto it = g_authoredDtalCache.find(normName); it != g_authoredDtalCache.end())
    {
        return it->second;
    }

    bool usesDtal = false;
    const int32_t tableIdx = g_runtime.materials.IndexOf(normName);
    if (tableIdx >= 0)
    {
        const EditorMaterialParams &params = g_runtime.materials.At(static_cast<size_t>(tableIdx));
        usesDtal = EditorSurfaceUsesDtalLighting(g_runtime.settings.truelight, params) &&
                   params.lightBrightness > 0.0f;
    }
    else if (g_activeMaterialsDoc.Exists())
    {
        EditorMaterialParams params;
        if (g_activeMaterialsDoc.ReadMaterial(normName, params))
        {
            usesDtal = EditorSurfaceUsesDtalLighting(g_runtime.settings.truelight, params) &&
                       params.lightBrightness > 0.0f;
        }
    }
    g_authoredDtalCache.emplace(normName, usesDtal);
    return usesDtal;
}

bool QrayScene_IsBakedStaticModel(const char *modelName, const float origin[3], const float axis9[9])
{
    if (!modelName || modelName[0] == '\0' || !origin || !axis9 || !g_hasStaticScene || g_bakedByModel.empty())
    {
        return false;
    }
    const std::string normModel = NormalizeEditorAssetPath(modelName);
    const auto it = g_bakedByModel.find(normModel);
    if (it == g_bakedByModel.end())
    {
        return false;
    }
    const float rot[3][3] = {
        { axis9[0], axis9[1], axis9[2] },
        { axis9[3], axis9[4], axis9[5] },
        { axis9[6], axis9[7], axis9[8] },
    };
    return IsBakedD3EntityMatch(it->second, origin, rot);
}

bool QrayScene_IsBakedStaticEntity(const idRenderEntityLocal *entDef)
{
    if (!entDef || !entDef->parms.hModel || !g_hasStaticScene || g_bakedByModel.empty() ||
        entDef->parms.customSkin != nullptr || entDef->parms.customShader != nullptr)
    {
        return false;
    }
    const float origin[3] = {
        entDef->parms.origin.x,
        entDef->parms.origin.y,
        entDef->parms.origin.z,
    };
    const float axis9[9] = {
        entDef->parms.axis[0][0], entDef->parms.axis[0][1], entDef->parms.axis[0][2],
        entDef->parms.axis[1][0], entDef->parms.axis[1][1], entDef->parms.axis[1][2],
        entDef->parms.axis[2][0], entDef->parms.axis[2][1], entDef->parms.axis[2][2],
    };
    return QrayScene_IsBakedStaticModel(entDef->parms.hModel->Name(), origin, axis9);
}

bool QrayScene_ResolveDynamicSurfaceOverride(const std::string &normName,
                                            const float worldCentroid[3],
                                            bool &outRenderEnabled,
                                            bool &outDtalEnabled)
{
    outRenderEnabled = true;
    outDtalEnabled = true;
    if (!g_hasStaticScene || !worldCentroid || normName.empty())
    {
        return false;
    }
    return ResolveD3SurfaceOverrideIndexed(g_surfaceOverrideIndex, normName, worldCentroid, 8.0f,
                                           outRenderEnabled, outDtalEnabled);
}

void QrayScene_RebuildDtalAndLights(bool rebuildStaticGeometry)
{
    if (!g_hasStaticScene)
    {
        return;
    }
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst)
    {
        return;
    }
    EnsureVfsConfigured();
    const QrMaterial fallbackMat = QrayBackend_GetWhiteMaterial();
    g_authoredDtalCache.clear();
    QrayDynamics_InvalidateDtalCache();
    QrayDynamics_InvalidateMaterialCache();
    QrayEffects_InvalidateMaterialCache();
    if (rebuildStaticGeometry || g_runtime.HasForceRasterizedSetChanged())
    {
        QrayDynamics_ResetInstancedMeshes();
        g_runtime.UploadStaticGeometry(inst, g_assets, fallbackMat, QraySceneLog);
        g_runtime.UploadWorldClusters(inst, QraySceneLog);
    }
    g_runtime.BuildEmissiveLights(inst, g_assets, fallbackMat, QraySceneLog);
    g_runtime.ReapplyGeneratedLights();
    InvalidateStaticSpatialCaches();
}

void QrayScene_ReloadConfigAndSkyFromDisk(void)
{
    if (!g_hasStaticScene || g_loadedProcPath.empty())
    {
        return;
    }
    EnsureVfsConfigured();
    g_runtime.settings = EditorRenderSettings{};
    g_runtime.sun = EditorSunState{};
    g_runtime.ApplySceneRenderDefaults();

    g_hasAuthoredConfig = false;
    g_hasAuthoredSky = false;
    g_minLuminanceLiveOverride = false;

    const std::string levelKey = DeriveLevelKeyFromProcPath(g_loadedProcPath);
    const std::string baseLevelKey = DeriveBaseLevelKey(levelKey);

    std::string cfgText;
    if ((ReadTextDocumentOverrideOrVfs(r_qrayConfigPath.GetString(), "config.cfg", cfgText) ||
         ReadTextDocumentOverrideOrVfs(nullptr, "qray.cfg", cfgText)) &&
        g_runtime.ApplyConfigText(cfgText) > 0)
    {
        g_hasAuthoredConfig = true;
        ApplyD3ParamRegistryConfigText(cfgText, g_runtime.settings, g_runtime.sun);
    }

    std::string lightsText;
    g_surfaceOverrideIndex.clear();
    if (ReadTextDocumentOverrideOrVfs(r_qrayLightsPath.GetString(), "qray.lights.yaml", lightsText))
    {
        EditorLevelDocument levelDoc;
        if (levelDoc.LoadFromText(std::move(lightsText)))
        {
            const std::string effectiveLightsKey =
                ResolveMatchingLevelKey(levelDoc, levelKey, baseLevelKey);
            const EditorLevelApplyResult res =
                g_runtime.ApplyLevelDocument(levelDoc, effectiveLightsKey);
            g_hasAuthoredSky = res.hasSky;
            g_replacedStandardLights = res.replacedStandardLights;
            RebuildAuthoredLightsByEntityIndex();
            if (RemapD3SurfaceOverridesByCoordinate(g_runtime.scene, g_runtime.surfaceState) > 0u)
            {
                g_runtime.RebuildSurfaceMask();
            }
            BuildD3SurfaceOverrideIndex(g_runtime.surfaceState, g_surfaceOverrideIndex);
        }
    }

    g_authoredDtalCache.clear();
    QrayDynamics_InvalidateMaterialCache();
    QrayEffects_InvalidateMaterialCache();
    if (!g_hasAuthoredConfig)
    {
        ConfigureFallbackDoom3Settings(QrayBackend_GetInstance());
    }
    ClearLiveSettingCvarModifiedFlags();
    QrayConsole_SyncCvarsFromRuntime(g_runtime, false);
    QrayGameplayFx_ReloadConfig();
    if (g_runtime.localLightVolumes.empty())
    {
        g_runtime.localLightVolumes = GenerateEditorLocalLightVolumes(g_runtime.scene);
        g_runtime.hasSavedLocalVolumes = !g_runtime.localLightVolumes.empty();
    }
    QrayScene_RebuildDtalAndLights(true);
    InvalidateStaticSpatialCaches();
}

void QrayScene_UploadWorldOverlays(QrInstance inst, const struct viewDef_s *vd,
                                   const EditorCameraBasis &cam, float timeSeconds,
                                   D3CullingStats *stats)
{
    if (!inst)
    {
        return;
    }
    if (g_runtime.scene.overlaySurfaces.empty() && g_runtime.overlayState.authoredDecals.empty())
    {
        g_runtime.UploadWorldOverlays(inst, g_assets, cam, timeSeconds);
        return;
    }

    if (g_runtime.authoredDecalMeshes.size() != g_runtime.overlayState.authoredDecals.size())
    {
        g_runtime.RebuildAuthoredDecalCache();
        InvalidateStaticSpatialCaches();
    }

    const idRenderWorldLocal *rw = vd ? vd->renderWorld : nullptr;
    const bool portalCull = r_qrayPortalCullStatic.GetBool();
    const float maxOverlayDist = std::max(0.0f, r_qrayOverlayCullDist.GetFloat());
    const bool doCull = (rw != nullptr) && (portalCull || maxOverlayDist > 0.0f);

    struct SwappedIndices
    {
        size_t idx = 0u;
        std::vector<uint32_t> saved;
    };
    struct SavedDecalValid
    {
        size_t idx = 0u;
        bool prevValid = false;
    };
    struct OverlayRestoreGuard
    {
        std::vector<SwappedIndices> &swapped;
        std::vector<SavedDecalValid> &decalSaved;
        ~OverlayRestoreGuard()
        {
            for (SwappedIndices &item : swapped)
            {
                g_runtime.scene.overlaySurfaces[item.idx].indices.swap(item.saved);
            }
            swapped.clear();
            for (SavedDecalValid &item : decalSaved)
            {
                g_runtime.authoredDecalMeshes[item.idx].valid = item.prevValid;
            }
            decalSaved.clear();
        }
    };

    static std::vector<SwappedIndices> s_swappedIndices;
    static std::vector<SavedDecalValid> s_savedDecalValid;
    s_swappedIndices.clear();
    s_savedDecalValid.clear();
    OverlayRestoreGuard restoreGuard{ s_swappedIndices, s_savedDecalValid };

    if (doCull)
    {
        if (!g_runtime.scene.overlaySurfaces.empty())
        {
            EnsureStaticOverlaySpatialCache(rw);
            for (size_t i = 0; i < g_runtime.scene.overlaySurfaces.size(); ++i)
            {
                EditorOverlaySurface &surf = g_runtime.scene.overlaySurfaces[i];
                if (surf.indices.empty())
                {
                    continue;
                }
                if (stats)
                {
                    ++stats->totalStaticOverlays;
                }
                const StaticSpatialEntry &sp = g_staticOverlaySpatialCache.entries[i];
                const float dist = ComputeDistance3(cam.origin, sp.center);
                if (!ShouldKeepStaticPortalEntry(vd, sp, portalCull) ||
                    ShouldCullD3Distance(dist, sp.radiusUnits, maxOverlayDist))
                {
                    SwappedIndices sw;
                    sw.idx = i;
                    sw.saved.swap(surf.indices);
                    s_swappedIndices.push_back(std::move(sw));
                    continue;
                }
                if (stats)
                {
                    ++stats->keptStaticOverlays;
                }
            }
        }

        if (!g_runtime.authoredDecalMeshes.empty())
        {
            EnsureAuthoredDecalSpatialCache(rw);
            for (size_t i = 0; i < g_runtime.authoredDecalMeshes.size(); ++i)
            {
                EditorAuthoredDecalMesh &mesh = g_runtime.authoredDecalMeshes[i];
                if (!mesh.valid)
                {
                    continue;
                }
                if (stats)
                {
                    ++stats->totalStaticOverlays;
                }
                const StaticSpatialEntry &sp = g_authoredDecalSpatialCache.entries[i];
                const float dist = ComputeDistance3(cam.origin, sp.center);
                if (!ShouldKeepStaticPortalEntry(vd, sp, portalCull) ||
                    ShouldCullD3Distance(dist, sp.radiusUnits, maxOverlayDist))
                {
                    s_savedDecalValid.push_back({ i, mesh.valid });
                    mesh.valid = false;
                    continue;
                }
                if (stats)
                {
                    ++stats->keptStaticOverlays;
                }
            }
        }
    }
    else if (stats)
    {
        for (const EditorOverlaySurface &surf : g_runtime.scene.overlaySurfaces)
        {
            if (!surf.indices.empty())
            {
                ++stats->totalStaticOverlays;
                ++stats->keptStaticOverlays;
            }
        }
        for (const EditorAuthoredDecalMesh &mesh : g_runtime.authoredDecalMeshes)
        {
            if (mesh.valid)
            {
                ++stats->totalStaticOverlays;
                ++stats->keptStaticOverlays;
            }
        }
    }

    g_runtime.UploadWorldOverlays(inst, g_assets, cam, timeSeconds);
}

void QrayScene_UploadAuthoredLights(QrInstance inst, const struct viewDef_s *vd,
                                    double timeSeconds, bool animateLightStyles,
                                    std::vector<uint64_t> &,
                                    std::vector<float> &,
                                    D3CullingStats *stats)
{
    if (!inst)
    {
        return;
    }

    const idRenderWorldLocal *rw = vd ? vd->renderWorld : nullptr;
    const bool portalCull = r_qrayPortalCullStatic.GetBool();
    const float maxLightDist = std::max(0.0f, r_qrayLightCullDist.GetFloat());
    const float camOrg[3] = {
        vd ? vd->renderView.vieworg.x : 0.0f,
        vd ? vd->renderView.vieworg.y : 0.0f,
        vd ? vd->renderView.vieworg.z : 0.0f,
    };
    const float globalScale = ComputeEditorGlobalLightScale(g_runtime.settings);

    auto uploadGroup = [&](const std::vector<EditorLight> &lights, StaticSpatialCache &cache,
                           bool isCustom) {
        if (lights.empty())
        {
            return;
        }
        if (rw)
        {
            EnsureEditorLightSpatialCache(rw, lights, cache);
        }
        for (size_t i = 0; i < lights.size(); ++i)
        {
            const EditorLight &light = lights[i];
            if (!light.enabled || (!isCustom && light.dynamicEntity))
            {
                continue;
            }
            if (stats)
            {
                ++stats->totalAuthoredLights;
            }
            float fade = 1.0f;
            if (rw && i < cache.entries.size())
            {
                const StaticSpatialEntry &sp = cache.entries[i];
                if (!ShouldKeepStaticPortalEntry(vd, sp, portalCull))
                {
                    continue;
                }
                const float dist = ComputeDistance3(camOrg, sp.center);
                fade = ComputeD3RadialFade(dist, sp.radiusUnits, maxLightDist);
                if (fade <= 0.0f)
                {
                    continue;
                }
            }
            const float style = (animateLightStyles && light.hasStyle && light.style > 0)
                                    ? EvaluateEditorLightStyle(light.style, timeSeconds)
                                    : 1.0f;
            const uint64_t uid = isCustom ? EditorCustomLightUniqueID(i) : EditorLightUniqueID(i);
            const QrResult res = EditorSceneRuntime::UploadSingleLight(
                inst, light, uid, style * globalScale * fade);
            if (res == QR_SUCCESS && stats)
            {
                ++stats->keptAuthoredLights;
            }
        }
    };

    uploadGroup(g_runtime.scene.lights, g_sceneLightSpatialCache, false);
    uploadGroup(g_runtime.customLights, g_customLightSpatialCache, true);
}

void QrayScene_UploadEmissiveLights(QrInstance inst, const struct viewDef_s *vd,
                                    float timeSeconds,
                                    const std::vector<EditorEmissiveLight> *dynLights,
                                    std::vector<uint64_t> &outReachIds,
                                    std::vector<float> &outReachMeters,
                                    D3CullingStats *stats)
{
    if (!inst)
    {
        return;
    }

    const idRenderWorldLocal *rw = vd ? vd->renderWorld : nullptr;
    const bool portalCull = r_qrayPortalCullStatic.GetBool();
    const float maxDtalDist = std::max(0.0f, r_qrayDtalCullDist.GetFloat());
    const float maxReachM = std::max(0.0f, r_qrayDtalMaxReach.GetFloat());
    const float camOrg[3] = {
        vd ? vd->renderView.vieworg.x : 0.0f,
        vd ? vd->renderView.vieworg.y : 0.0f,
        vd ? vd->renderView.vieworg.z : 0.0f,
    };

    g_lastFrameHasActiveLightShafts = false;
    static std::vector<EditorEmissiveLight> s_filteredStatic;
    s_filteredStatic.clear();
    const auto &staticLights = g_runtime.emissiveLights;
    if (!staticLights.empty())
    {
        if (rw)
        {
            EnsureStaticDtalSpatialCache(rw);
        }
        s_filteredStatic.reserve(staticLights.size());
        for (size_t i = 0; i < staticLights.size(); ++i)
        {
            if (stats)
            {
                ++stats->totalStaticDtal;
            }
            float fade = 1.0f;
            float radiusUnits = 0.0f;
            float cachedNaturalReachM = 0.0f;
            bool hasCachedReach = false;
            if (rw && i < g_staticDtalSpatialCache.entries.size())
            {
                const StaticSpatialEntry &sp = g_staticDtalSpatialCache.entries[i];
                radiusUnits = sp.radiusUnits;
                cachedNaturalReachM = sp.naturalReachM;
                hasCachedReach = sp.hasNaturalReach;
                if (!ShouldKeepStaticPortalEntry(vd, sp, portalCull))
                {
                    continue;
                }
                const float dist = ComputeDistance3(camOrg, sp.center);
                fade = ComputeD3RadialFade(dist, sp.radiusUnits, maxDtalDist);
                if (fade <= 0.0f)
                {
                    continue;
                }
            }
            EditorEmissiveLight copy = staticLights[i];
            if (fade < 1.0f)
            {
                copy.info.color.data[0] *= fade;
                copy.info.color.data[1] *= fade;
                copy.info.color.data[2] *= fade;
            }
            if (copy.info.lightShafts)
            {
                g_lastFrameHasActiveLightShafts = true;
            }
            if (maxReachM > 0.0f)
            {
                if (hasCachedReach && fade == 1.0f)
                {
                    outReachIds.push_back(copy.info.uniqueID);
                    outReachMeters.push_back(
                        ComputeD3CappedLightReachMeters(cachedNaturalReachM, maxReachM));
                }
                else
                {
                    if (radiusUnits <= 0.0f)
                    {
                        float dummyCenter[3]{};
                        ComputeAreaLightCenterAndRadiusUnits(copy.info, dummyCenter, radiusUnits, nullptr);
                    }
                    AppendDtalReachOverride(copy, radiusUnits, maxReachM, outReachIds, outReachMeters);
                }
            }
            s_filteredStatic.push_back(std::move(copy));
            if (stats)
            {
                ++stats->keptStaticDtal;
            }
        }
    }

    if (dynLights != nullptr)
    {
        for (const EditorEmissiveLight &dyn : *dynLights)
        {
            if (dyn.info.lightShafts)
            {
                g_lastFrameHasActiveLightShafts = true;
            }
            if (maxReachM > 0.0f)
            {
                float dummyCenter[3]{};
                float radiusUnits = 0.0f;
                ComputeAreaLightCenterAndRadiusUnits(dyn.info, dummyCenter, radiusUnits, nullptr);
                AppendDtalReachOverride(dyn, radiusUnits, maxReachM, outReachIds, outReachMeters);
            }
        }
    }

    if (!s_filteredStatic.empty() || (dynLights != nullptr && !dynLights->empty()))
    {
        UploadEditorEmissiveLights(inst, g_runtime.scene, g_runtime.materials,
                                   s_filteredStatic, timeSeconds, dynLights);
    }
}

bool QrayScene_LastFrameHasActiveLightShafts(void)
{
    return g_lastFrameHasActiveLightShafts;
}

bool QrayScene_CreateSkyCubemap(QrInstance inst)
{
    CreateSkyCubemapResources(inst);
    return g_skyCubemap != QR_NULL_HANDLE;
}

void QrayScene_DestroySkyCubemap(QrInstance inst)
{
    DestroySkyCubemapResources(inst);
}

bool QrayScene_HasSkyCubemap(void)
{
    return g_skyCubemap != QR_NULL_HANDLE;
}

uint32_t QrayScene_GetSkyCubemap(void)
{
    return static_cast<uint32_t>(g_skyCubemap);
}

uint32_t QrayScene_GetSkyCubemapSize(void)
{
    return g_skyCubemapSize;
}

bool QrayScene_GetSkyBrightPoint(float lumaThreshold, float outDir[3], float outLinearRgb[3])
{
    const float threshold =
        std::clamp(std::isfinite(lumaThreshold) ? lumaThreshold : 0.0f, 0.0f, 1.0f);
    if (!g_hasSkyBrightPointThreshold || std::fabs(g_skyBrightPointThreshold - threshold) > 1e-4f)
    {
        g_hasSkyBrightPointThreshold = true;
        g_skyBrightPointThreshold = threshold;
        g_hasSkyBrightPoint = ComputeD3SkyboxBrightPoint(g_runtime.scene, threshold,
                                                         g_skyBrightPointDir, g_skyBrightPointRgb);
    }
    if (!g_hasSkyBrightPoint)
    {
        return false;
    }
    if (outDir)
    {
        std::memcpy(outDir, g_skyBrightPointDir, sizeof(g_skyBrightPointDir));
    }
    if (outLinearRgb)
    {
        std::memcpy(outLinearRgb, g_skyBrightPointRgb, sizeof(g_skyBrightPointRgb));
    }
    return true;
}

size_t QrayScene_GetBakedStaticEntityCount(void)
{
    return g_bakedStaticEntities.size();
}

void QrayScene_SetMinLuminanceLiveOverride(bool active)
{
    g_minLuminanceLiveOverride = active;
}

const char *QrayScene_GetLoadedProcPath(void)
{
    return g_loadedProcPath.c_str();
}

int QrayScene_QueryPointLiquidKind(const float posQu[3], float *outSurfaceZ)
{
    if (outSurfaceZ)
    {
        *outSurfaceZ = 0.0f;
    }
    if (!g_hasStaticScene || !posQu)
    {
        return 0;
    }
    if (g_runtime.mediumVolumesDirty &&
        g_runtime.resolvedMediumVolumes.empty() && !g_runtime.scene.surfaces.empty())
    {
        BuildSceneMaterialMediumVolumes(g_runtime.scene, g_runtime.materials,
                                        g_runtime.resolvedMediumVolumes);
        g_runtime.mediumVolumesDirty = false;
    }
    int bestPriority = -1;
    int bestKind = 0;
    float bestTopZ = 0.0f;
    for (const EditorResolvedMediumVolume &vol : g_runtime.resolvedMediumVolumes)
    {
        if (posQu[0] < vol.boundsMinUnits[0] || posQu[0] > vol.boundsMaxUnits[0] ||
            posQu[1] < vol.boundsMinUnits[1] || posQu[1] > vol.boundsMaxUnits[1] ||
            posQu[2] < vol.boundsMinUnits[2] || posQu[2] > vol.boundsMaxUnits[2])
        {
            continue;
        }
        int prio = 0;
        int kind = 1;
        if (vol.kind == EditorParticleMediumType::Lava)
        {
            prio = 20;
            kind = 3;
        }
        else if (vol.kind == EditorParticleMediumType::Slime)
        {
            prio = 10;
            kind = 2;
        }
        else if (vol.kind == EditorParticleMediumType::Custom)
        {
            prio = 5;
            kind = 1;
        }
        if (prio > bestPriority)
        {
            bestPriority = prio;
            bestKind = kind;
            bestTopZ = vol.boundsMaxUnits[2];
        }
    }
    if (bestKind != 0 && outSurfaceZ)
    {
        *outSurfaceZ = bestTopZ;
    }
    return bestKind;
}

int QrayScene_QueryCameraMediaType(const float eyePosQu[3])
{
    const int gameMedia = r_qrayCameraMedia.GetInteger();
    if (gameMedia >= 0)
    {
        return gameMedia;
    }
    if (!g_hasStaticScene || !eyePosQu)
    {
        return static_cast<int>(QR_MEDIA_TYPE_VACUUM);
    }
    const int kind = QrayScene_QueryPointLiquidKind(eyePosQu, nullptr);
    if (kind == 0)
    {
        return static_cast<int>(QR_MEDIA_TYPE_VACUUM);
    }
    return (kind == 1) ? static_cast<int>(QR_MEDIA_TYPE_WATER)
                       : static_cast<int>(QR_MEDIA_TYPE_ACID);
}

bool QrayScene_HasAuthoredConfig(void)
{
    return g_hasAuthoredConfig;
}

EditorSceneRuntime &QrayScene_GetRuntime(void)
{
    return g_runtime;
}

EditorAssetSource &QrayScene_GetAssets(void)
{
    EnsureVfsConfigured();
    return g_assets;
}

const EditorMaterialsDocument *QrayScene_GetActiveMaterialsDoc(void)
{
    return g_activeMaterialsDoc.Exists() ? &g_activeMaterialsDoc : nullptr;
}
