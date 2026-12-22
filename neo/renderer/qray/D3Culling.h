// Copyright (c) 2026 f1ames0ff <f1am3sdev.github@protonmail.com>
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
//

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Pure C++20 portal-area and 360-degree radial distance culling helpers.
// Shared between live dhewm3 QuakeRay uploaders and D3ParityTests.cpp.

inline constexpr uint8_t kD3MaxCachedPortalAreas = 8u;
inline constexpr float kD3DefaultRadialFadeFraction = 0.25f;
inline constexpr int kD3DefaultFadeQuantSteps = 16;

struct D3CachedPortalAreas
{
    int areas[kD3MaxCachedPortalAreas] = {};
    uint8_t count = 0u;

    void Clear()
    {
        count = 0u;
    }

    void AddUnique(int areaNum)
    {
        if (areaNum < 0 || count >= kD3MaxCachedPortalAreas)
        {
            return;
        }
        for (uint8_t i = 0u; i < count; ++i)
        {
            if (areas[i] == areaNum)
            {
                return;
            }
        }
        areas[count++] = areaNum;
    }

    // Fail-open when no portal areas were recorded (e.g. geometry outside BSP/skybox)
    // or when portal connectivity data is unavailable.
    bool TouchesConnectedAreas(const bool *connectedAreas, int numPortalAreas) const
    {
        if (count == 0u || connectedAreas == nullptr || numPortalAreas <= 0)
        {
            return true;
        }
        for (uint8_t i = 0u; i < count; ++i)
        {
            const int area = areas[i];
            if (area >= 0 && area < numPortalAreas && connectedAreas[area])
            {
                return true;
            }
        }
        return false;
    }
};

struct D3CullingStats
{
    uint32_t totalStaticDtal = 0u;
    uint32_t keptStaticDtal = 0u;
    uint32_t totalDynDtal = 0u;
    uint32_t keptDynDtal = 0u;
    uint32_t totalAuthoredLights = 0u;
    uint32_t keptAuthoredLights = 0u;
    uint32_t totalD3Lights = 0u;
    uint32_t keptD3Lights = 0u;
    uint32_t totalStaticOverlays = 0u;
    uint32_t keptStaticOverlays = 0u;
    uint32_t totalDynEntities = 0u;
    uint32_t keptDynEntities = 0u;
    uint32_t skippedOffscreenSkin = 0u;
    uint32_t totalFx = 0u;
    uint32_t keptFx = 0u;
};

// Computes quantized smoothstep radial fade in [0, 1] over the outer fadeFraction of maxDistUnits.
// Quantizing t onto quantSteps avoids per-millimeter LightGrid content-hash churn while walking,
// and the final nonzero step (1/16 -> 0.0112) suppresses DirtyLightPolicy flushes at cutoff.
inline float ComputeD3RadialFade(float distUnits, float boundRadiusUnits, float maxDistUnits,
                                 float fadeFraction = kD3DefaultRadialFadeFraction,
                                 int quantSteps = kD3DefaultFadeQuantSteps)
{
    if (!(maxDistUnits > 0.0f) || !std::isfinite(distUnits) || !std::isfinite(maxDistUnits))
    {
        return 1.0f;
    }
    const float safeRadius =
        (std::isfinite(boundRadiusUnits) && boundRadiusUnits > 0.0f) ? boundRadiusUnits : 0.0f;
    const float effDist = std::max(0.0f, distUnits - safeRadius);
    if (effDist >= maxDistUnits)
    {
        return 0.0f;
    }
    const float clampedFrac = std::clamp(fadeFraction, 0.01f, 0.99f);
    const float fadeBand = maxDistUnits * clampedFrac;
    const float fadeStart = maxDistUnits - fadeBand;
    if (effDist <= fadeStart)
    {
        return 1.0f;
    }
    float t = std::clamp((maxDistUnits - effDist) / fadeBand, 0.0f, 1.0f);
    if (quantSteps > 1)
    {
        const float steps = static_cast<float>(quantSteps);
        t = std::floor(t * steps + 0.5f) / steps;
    }
    return t * t * (3.0f - 2.0f * t);
}

inline bool ShouldCullD3Distance(float distUnits, float boundRadiusUnits, float maxDistUnits)
{
    if (!(maxDistUnits > 0.0f) || !std::isfinite(distUnits) || !std::isfinite(maxDistUnits))
    {
        return false;
    }
    const float safeRadius =
        (std::isfinite(boundRadiusUnits) && boundRadiusUnits > 0.0f) ? boundRadiusUnits : 0.0f;
    return std::max(0.0f, distUnits - safeRadius) > maxDistUnits;
}

inline bool ShouldCullD3SmallDetail(float distUnits, float boundRadiusUnits, float maxDistUnits,
                                    float maxDetailRadiusUnits)
{
    if (maxDetailRadiusUnits > 0.0f && boundRadiusUnits >= maxDetailRadiusUnits)
    {
        return false;
    }
    return ShouldCullD3Distance(distUnits, boundRadiusUnits, maxDistUnits);
}

inline float SafePositiveD3Float(float v)
{
    return (std::isfinite(v) && v > 0.0f) ? v : 0.0f;
}

// Mirrors LightManager::MakeTexturedAreaGridSource + EstimateNativeLightReach in meter space
// after EditorMetersAreaLight (which scales A/B/C by 1/unitsPerMeter and area by 1/unitsPerMeter^2
// while leaving color and meanEmiss unscaled).
inline float EstimateD3TexturedAreaNaturalReachMeters(const float color[3], float areaUnitsSq,
                                                      float meanEmiss, float radiusUnits,
                                                      float unitsPerMeter = 40.0f)
{
    constexpr float kPi = 3.14159265358979323846f;
    const float safeScale = (std::isfinite(unitsPerMeter) && unitsPerMeter > 0.0f)
                                ? unitsPerMeter
                                : 40.0f;
    const float radiusM = SafePositiveD3Float(radiusUnits) / safeScale;
    const float areaM = SafePositiveD3Float(areaUnitsSq) / (safeScale * safeScale);
    const float effectiveArea =
        (areaM > 0.0f) ? areaM : std::max(kPi * radiusM * radiusM, 1.0e-4f);
    const float emiss = SafePositiveD3Float(meanEmiss);
    const float effectiveEmiss = (emiss > 0.0f) ? emiss : 1.0f;

    float lum = 0.0f;
    if (color != nullptr)
    {
        const float r = std::isfinite(color[0]) ? std::fabs(color[0]) : 0.0f;
        const float g = std::isfinite(color[1]) ? std::fabs(color[1]) : 0.0f;
        const float b = std::isfinite(color[2]) ? std::fabs(color[2]) : 0.0f;
        lum = std::max(0.0f, 0.2126f * r + 0.7152f * g + 0.0722f * b);
    }
    const float power = std::max(lum * effectiveArea * effectiveEmiss, 1.0e-6f);
    if (!(power > 0.0f))
    {
        return std::max(4.0f, radiusM * 2.0f);
    }
    return std::clamp(std::sqrt(power / 1.0e-3f) + radiusM, 4.0f, 64.0f);
}

inline float ComputeD3CappedLightReachMeters(float naturalReachMeters, float maxReachMeters)
{
    if (!(maxReachMeters > 0.0f) || !std::isfinite(maxReachMeters))
    {
        return naturalReachMeters;
    }
    return std::min(naturalReachMeters, std::max(1.0f, maxReachMeters));
}
