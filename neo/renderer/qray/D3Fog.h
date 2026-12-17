#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Pure Doom 3 fog-light -> QuakeRay local fog-volume conversion helpers.
// Shared by the dhewm3 runtime adapter and the editor (.proc/.map) adapter.

struct D3FogZoneMeters
{
    float pointA[3] = { 0.0f, 0.0f, 0.0f };
    float pointB[3] = { 0.0f, 0.0f, 0.0f };
    float color[3] = { 1.0f, 1.0f, 1.0f };
    float halfExtinctionDistance = 10.0f; // meters
    uint32_t softface = 0;
};

namespace d3fog
{

inline constexpr float kUnitsPerMeter = 40.0f;
inline constexpr float kDefaultDistanceUnits = 500.0f;
inline constexpr float kMinHalfExtinctionMeters = 0.25f;

// Doom 3's R_FogImage alpha is 1 - 0.982^(255 * d / D), i.e. extinction per unit
// distance is -255 * ln(0.982) / D. QuakeRay's local fog uses density
// ln(2) / halfExtinctionDistance, so convert the Doom 3 fog distance D to the
// SDK half-extinction distance: ln(2) * D / (255 * -ln(0.982)) (~0.14965 * D).
inline constexpr float kDoom3FogExtinction = 255.0f * 0.0181639706f; // -255 * ln(0.982)
inline constexpr float kLn2 = 0.69314718056f;
inline constexpr float kHalfExtinctionScale = kLn2 / kDoom3FogExtinction;

inline bool IsFinite3(const float v[3])
{
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

// Doom 3 fog-light stage alpha is the fog distance in world units when it is > 1;
// otherwise the engine uses the default fog distance (see draw_common.cpp).
inline float FogDistanceUnits(float stageAlpha)
{
    if (!std::isfinite(stageAlpha) || stageAlpha <= 1.0f)
    {
        return kDefaultDistanceUnits;
    }
    return stageAlpha;
}

inline float HalfExtinctionDistanceMeters(float stageAlpha, float unitsPerMeter)
{
    const float distanceMeters =
        std::max(kMinHalfExtinctionMeters, FogDistanceUnits(stageAlpha) / unitsPerMeter);
    const float halfExtinction = distanceMeters * kHalfExtinctionScale;
    return std::max(kMinHalfExtinctionMeters, halfExtinction);
}

inline bool BuildFogZoneMeters(const float boundsMinUnits[3], const float boundsMaxUnits[3],
                               const float rgb[3], float stageAlpha,
                               D3FogZoneMeters &outZone,
                               float unitsPerMeter = kUnitsPerMeter)
{
    if (!boundsMinUnits || !boundsMaxUnits || !rgb || !std::isfinite(unitsPerMeter) ||
        unitsPerMeter <= 1e-6f)
    {
        return false;
    }
    if (!IsFinite3(boundsMinUnits) || !IsFinite3(boundsMaxUnits) || !IsFinite3(rgb))
    {
        return false;
    }

    float minM[3];
    float maxM[3];
    for (int axis = 0; axis < 3; ++axis)
    {
        const float a = boundsMinUnits[axis] / unitsPerMeter;
        const float b = boundsMaxUnits[axis] / unitsPerMeter;
        minM[axis] = std::min(a, b);
        maxM[axis] = std::max(a, b);
        if (maxM[axis] - minM[axis] <= 1e-4f)
        {
            return false;
        }
    }

    const float colorR = std::clamp(rgb[0], 0.0f, 64.0f);
    const float colorG = std::clamp(rgb[1], 0.0f, 64.0f);
    const float colorB = std::clamp(rgb[2], 0.0f, 64.0f);
    if (std::max({ colorR, colorG, colorB }) < 1e-4f)
    {
        return false;
    }

    outZone = D3FogZoneMeters{};
    for (int axis = 0; axis < 3; ++axis)
    {
        outZone.pointA[axis] = minM[axis];
        outZone.pointB[axis] = maxM[axis];
    }
    outZone.color[0] = colorR;
    outZone.color[1] = colorG;
    outZone.color[2] = colorB;
    outZone.halfExtinctionDistance = HalfExtinctionDistanceMeters(stageAlpha, unitsPerMeter);
    outZone.softface = 0;
    return true;
}

// Axis-aligned bounds (in Doom 3 map units) of a rotated point-light box.
inline bool ComputeLightBoxBounds(const float origin[3], const float rot[3][3],
                                  const float radius[3], float outMin[3], float outMax[3])
{
    if (!origin || !rot || !radius || !IsFinite3(origin))
    {
        return false;
    }
    outMin[0] = outMin[1] = outMin[2] = 1e30f;
    outMax[0] = outMax[1] = outMax[2] = -1e30f;
    bool anyCorner = false;
    for (int mask = 0; mask < 8; ++mask)
    {
        const float lx = (mask & 1) ? std::fabs(radius[0]) : -std::fabs(radius[0]);
        const float ly = (mask & 2) ? std::fabs(radius[1]) : -std::fabs(radius[1]);
        const float lz = (mask & 4) ? std::fabs(radius[2]) : -std::fabs(radius[2]);
        if (!std::isfinite(lx) || !std::isfinite(ly) || !std::isfinite(lz))
        {
            return false;
        }
        // Doom 3 idMat3 rows are the local axes in world space.
        const float wx = origin[0] + rot[0][0] * lx + rot[1][0] * ly + rot[2][0] * lz;
        const float wy = origin[1] + rot[0][1] * lx + rot[1][1] * ly + rot[2][1] * lz;
        const float wz = origin[2] + rot[0][2] * lx + rot[1][2] * ly + rot[2][2] * lz;
        if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz))
        {
            return false;
        }
        outMin[0] = std::min(outMin[0], wx);
        outMin[1] = std::min(outMin[1], wy);
        outMin[2] = std::min(outMin[2], wz);
        outMax[0] = std::max(outMax[0], wx);
        outMax[1] = std::max(outMax[1], wy);
        outMax[2] = std::max(outMax[2], wz);
        anyCorner = true;
    }
    return anyCorner;
}

} // namespace d3fog
