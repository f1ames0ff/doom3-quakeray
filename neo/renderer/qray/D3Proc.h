#pragma once

#include "Scene.h"

#include <qray/qray.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// Pure C++20 Doom 3 .proc (mapProcFile003) and companion .map scene/light loader.
// Shared identically between dhewm3 and quakerayeditor via d3_qray_adapter.

bool IsDoom3ProcMemory(const std::vector<uint8_t> &bytes);

// 1-bit-per-cluster sky-visibility bitset helpers matching qrUploadClusterSkyVisibility /
// qrGenerateLocalLightVolumes and LightManager::SetClusterSkyVisibility.
inline bool D3ClusterSkyVisBit(const std::vector<uint8_t> &skyVis, uint32_t cluster)
{
    const size_t byteIdx = static_cast<size_t>(cluster >> 3u);
    if (byteIdx >= skyVis.size())
    {
        return false;
    }
    return (skyVis[byteIdx] & static_cast<uint8_t>(1u << (cluster & 7u))) != 0u;
}

inline void SetD3ClusterSkyVisBit(std::vector<uint8_t> &skyVis, uint32_t cluster)
{
    const size_t byteIdx = static_cast<size_t>(cluster >> 3u);
    if (byteIdx >= skyVis.size())
    {
        return;
    }
    skyVis[byteIdx] |= static_cast<uint8_t>(1u << (cluster & 7u));
}

bool LoadD3ProcSceneMemory(const std::vector<uint8_t> &bytes, const std::string &sourceName,
                           EditorScene &scene, std::string &error,
                           const EditorSceneLoadOptions &options);

struct D3ProcMapEntityHint
{
    std::string classname;
    std::string model;
};
const std::vector<D3ProcMapEntityHint> &GetLastD3ProcMapEntityHints(void);

struct D3SceneProbeHit
{
    bool hit = false;
    float distanceUnits = 0.0f;
    float hitPoint[3] = { 0.0f, 0.0f, 0.0f };
    float hitNormal[3] = { 0.0f, 0.0f, 1.0f };
    float surfaceNormal[3] = { 0.0f, 0.0f, 1.0f }; // outward CCW geometric normal (not flipped toward ray)
    bool frontFace = false;                        // ray hit the outward-facing side of the triangle
    size_t surfaceIndex = 0;
    std::string textureName;
    bool isSky = false;
    bool isWater = false;
    bool isGlass = false;
    bool isAlphaTested = false;
    bool isEmissive = false;
    int32_t camLeaf = -1;
    int32_t camCluster = -1;
    int32_t hitLeaf = -1;
    int32_t hitCluster = -1;
};

struct D3BvhNode
{
    float bmin[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t leftFirst = 0u; // leaf: first index in triangles[]; internal: left child index (right = leftFirst + 1)
    float bmax[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t triCount = 0u;  // 0 = internal node, >0 = leaf triangle count
};

struct D3BvhTriangle
{
    float v0[3] = { 0.0f, 0.0f, 0.0f };
    float e1[3] = { 0.0f, 0.0f, 0.0f };
    float e2[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t surfaceIndex = 0u;
};

enum D3SurfFlagBits : uint8_t
{
    D3SurfFlag_Sky         = 1u << 0,
    D3SurfFlag_Liquid      = 1u << 1,
    D3SurfFlag_Glass       = 1u << 2,
    D3SurfFlag_AlphaTested = 1u << 3,
};

enum D3RaySurfaceFilter : uint32_t
{
    D3RayFilter_None            = 0u,
    D3RayFilter_IgnoreLiquids   = 1u << 0,
    D3RayFilter_IgnoreGlass     = 1u << 1,
    D3RayFilter_IgnoreAlphaTested = 1u << 2,
    D3RayFilter_IgnoreSky       = 1u << 3,
    D3RayFilter_SolidAndSkyOnly = D3RayFilter_IgnoreLiquids | D3RayFilter_IgnoreGlass |
                                  D3RayFilter_IgnoreAlphaTested,
    D3RayFilter_OcclusionSolid  = D3RayFilter_IgnoreLiquids | D3RayFilter_IgnoreSky,
};

struct D3SceneRayAccelerator
{
    const EditorSurface *surfacesPtr = nullptr;
    size_t surfaceCount = 0;
    size_t totalIndexCount = 0;
    std::vector<D3BvhNode> nodes;
    std::vector<D3BvhTriangle> triangles;
    std::vector<uint8_t> surfaceFlags;
    bool built = false;
};

void BuildD3SceneRayAccelerator(const EditorScene &scene, D3SceneRayAccelerator &outAccel);

bool ProbeD3EditorSceneRay(const EditorScene &scene, const float originUnits[3],
                           const float dir[3], float maxDistUnits, D3SceneProbeHit &outHit,
                           uint32_t filterFlags = D3RayFilter_None);

bool ProbeD3EditorSceneRayFast(const EditorScene &scene, const D3SceneRayAccelerator &accel,
                               const float originUnits[3], const float dir[3],
                               float maxDistUnits, D3SceneProbeHit &outHit,
                               bool skipLeafLookup = false,
                               uint32_t filterFlags = D3RayFilter_None);

bool ExtractD3ProcLightsMemory(const std::vector<uint8_t> &bytes, const std::string &sourceName,
                               const EditorScene &scene, std::vector<EditorLight> &outLights,
                               std::string &error, const EditorSceneLoadOptions &options);

bool ExtractD3ProcStaticMapLightOriginsMemory(const std::vector<uint8_t> &bytes,
                                             const std::string &sourceName,
                                             const EditorSceneLoadOptions &options,
                                             std::vector<std::array<float, 3>> &outOrigins);

struct D3MapLightSpawnDesc
{
    std::string entityName;
    std::string className;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float offset[3] = { 0.0f, 0.0f, 0.0f };
    bool hasOffset = false;
    // Row-major Doom 3 idMat3 convention (rows = local X, Y, Z basis axes in world space).
    float spawnRot[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
    float radiusAvg = 300.0f;
    float colorPeak = 1.0f;
    bool dynamicEntity = false;
    bool startOff = false;
    bool hidden = false;
};

bool ExtractD3MapLightSpawnDescsMemory(const std::vector<uint8_t> &bytes,
                                      const std::string &sourceName,
                                      const EditorSceneLoadOptions &options,
                                      std::vector<D3MapLightSpawnDesc> &outDescs);

struct D3BakedStaticEntity
{
    std::string normalizedModel;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    // Row-major Doom 3 idMat3 convention (rows = local X, Y, Z basis axes in world space).
    float rot[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
};

bool ExtractD3ImmutableStaticEntitiesMemory(const std::vector<uint8_t> &bytes,
                                            const std::string &sourceName,
                                            const EditorSceneLoadOptions &options,
                                            std::vector<D3BakedStaticEntity> &outEntities);

bool IsBakedD3EntityMatch(const std::vector<D3BakedStaticEntity> &candidates,
                          const float origin[3], const float rot[3][3]);

// sRGB -> linear RGB conversion (IEC 61966-2-1).
float D3SrgbToLinear(float c);

// Converts scene.generatedSkyboxFaces[0..5] (QuakeRay skybox slot order) into native
// Vulkan QrCubemapFaceData order [+X, -X, +Y, -Y, +Z, -Z] with RGBA8 pixels.
bool BuildD3VulkanCubemapFaces(const EditorScene &scene,
                               std::array<std::vector<uint8_t>, 6> &outFaces,
                               uint32_t &outSideSize);

// Finds the brightest skybox texel direction above lumaThreshold (prefers upper hemisphere).
bool ComputeD3SkyboxBrightPoint(const EditorScene &scene, float lumaThreshold,
                                float outDir[3], float outLinearRgb[3]);

// Doom 3 fogLight entity data (Quake units) for metric QrFogVolume conversion.
struct D3FogLightInput
{
    float minsUnits[3] = { 0.0f, 0.0f, 0.0f };
    float maxsUnits[3] = { 0.0f, 0.0f, 0.0f };
    float colorRgb[3] = { 1.0f, 1.0f, 1.0f }; // sRGB [0, 1]
    float fogDistanceUnits = 500.0f;          // <= 1 uses DEFAULT_FOG_DISTANCE (500u)
    uint32_t softface = 0u;                   // 0 = uniform, 6 = soft +Z top face
    uint64_t sortKey = 0ull;                  // deterministic tie-break
    bool valid = false;
};

bool BuildD3MetricFogVolume(const D3FogLightInput &input, QrFogVolume &outVolume);

void SelectTopD3FogVolumes(const std::vector<D3FogLightInput> &inputs,
                           const float viewerPosUnits[3],
                           std::vector<QrFogVolume> &outVolumes,
                           uint32_t maxCount = QR_MAX_FOG_VOLUMES);

bool ExtractD3ProcFogVolumesMemory(const std::vector<uint8_t> &bytes,
                                   const std::string &sourceName,
                                   const EditorSceneLoadOptions &options,
                                   const float viewerPosUnits[3],
                                   std::vector<QrFogVolume> &outVolumes,
                                   uint32_t maxCount = QR_MAX_FOG_VOLUMES);

// Merges coplanar adjacent UV-continuous emissive triangle pairs into single 4-vertex quad
// EditorSurfaceFaces while preserving contiguous surface.indices ranges.
// Returns the number of triangle pairs merged.
size_t MergeCoplanarEmissiveFaces(EditorScene &scene);
