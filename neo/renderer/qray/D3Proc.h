#pragma once

#include "Scene.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// Pure C++20 Doom 3 .proc (mapProcFile003) and companion .map scene/light loader.
// Shared identically between dhewm3 and quakerayeditor via d3_qray_adapter.

bool IsDoom3ProcMemory(const std::vector<uint8_t> &bytes);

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

struct D3SceneRayAccelerator
{
    const EditorSurface *surfacesPtr = nullptr;
    size_t surfaceCount = 0;
    size_t totalIndexCount = 0;
    std::vector<D3BvhNode> nodes;
    std::vector<D3BvhTriangle> triangles;
    bool built = false;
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
