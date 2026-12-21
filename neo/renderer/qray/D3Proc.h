#pragma once

#include "Scene.h"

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

struct D3SceneProbeHit
{
    bool hit = false;
    float distanceUnits = 0.0f;
    float hitPoint[3] = { 0.0f, 0.0f, 0.0f };
    float hitNormal[3] = { 0.0f, 0.0f, 1.0f };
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

struct D3SurfaceAabb
{
    float bmin[3] = { 0.0f, 0.0f, 0.0f };
    float bmax[3] = { 0.0f, 0.0f, 0.0f };
    bool valid = false;
};

struct D3SceneRayAccelerator
{
    const EditorSurface *surfacesPtr = nullptr;
    size_t surfaceCount = 0;
    std::vector<D3SurfaceAabb> surfaceAabbs;
};

void BuildD3SceneRayAccelerator(const EditorScene &scene, D3SceneRayAccelerator &outAccel);

bool ProbeD3EditorSceneRay(const EditorScene &scene, const float originUnits[3],
                           const float dir[3], float maxDistUnits, D3SceneProbeHit &outHit);

bool ProbeD3EditorSceneRayFast(const EditorScene &scene, const D3SceneRayAccelerator &accel,
                               const float originUnits[3], const float dir[3],
                               float maxDistUnits, D3SceneProbeHit &outHit,
                               bool skipLeafLookup = false);

bool ExtractD3ProcLightsMemory(const std::vector<uint8_t> &bytes, const std::string &sourceName,
                               const EditorScene &scene, std::vector<EditorLight> &outLights,
                               std::string &error, const EditorSceneLoadOptions &options);

bool ExtractD3ProcStaticMapLightOriginsMemory(const std::vector<uint8_t> &bytes,
                                             const std::string &sourceName,
                                             const EditorSceneLoadOptions &options,
                                             std::vector<std::array<float, 3>> &outOrigins);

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
