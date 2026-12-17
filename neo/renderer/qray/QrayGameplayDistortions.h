#pragma once

#include <qray/qray.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

// Gameplay-driven distortion synthesis for live Doom 3 combat FX (explosions,
// fire/plasma emitters, weapon muzzle flashes). Pure CPU logic shared with the
// host parity tests; the Doom 3 view collector lives in
// QrayGameplayDistortionsRuntime.cpp.

enum class QrayGameplayDistortionCategory : uint8_t
{
    None = 0,
    Explosion,
    Plasma,
    Fire,
    WeaponFire,
};

struct QrayGameplayDistortionSource
{
    QrayGameplayDistortionCategory category = QrayGameplayDistortionCategory::None;
    uint64_t key = 0;
    float positionMeters[3] = { 0.0f, 0.0f, 0.0f };
    float radiusMeters = 0.5f;
    float heightMeters = 1.0f;
    float ageSeconds = -1.0f; // < 0: unknown, tracked from first sighting
    float seed = 0.0f;
};

struct QrayGameplayActiveShockwave
{
    uint64_t key = 0;
    float startTimeSeconds = 0.0f;
    float positionMeters[3] = { 0.0f, 0.0f, 0.0f };
    float radiusMeters = 1.0f;
    float seed = 0.0f;
};

struct QrayGameplayDistortionState
{
    std::vector<QrayGameplayActiveShockwave> activeShockwaves;
    std::unordered_set<uint64_t> finishedShockwaveKeys;

    void Reset();
};

QrayGameplayDistortionCategory QrayGameplayDistortions_Classify(
    const char *modelOrDeclName, const char *materialName, bool isLight, int lightId);

QrayGameplayDistortionCategory QrayGameplayDistortions_Combine(
    QrayGameplayDistortionCategory a, QrayGameplayDistortionCategory b);

// Appends at most `maxAdditionalPrimitives` primitives to `outPrimitives`.
void QrayGameplayDistortions_Build(
    const std::vector<QrayGameplayDistortionSource> &sources,
    float frameTimeSeconds,
    const float cameraPositionMeters[3],
    QrayGameplayDistortionState &state,
    std::vector<QrDistortionPrimitive> &outPrimitives,
    size_t maxAdditionalPrimitives);

struct viewDef_s;

void QrayGameplayDistortions_Reset();
void QrayGameplayDistortions_AppendForView(const struct viewDef_s *vd,
                                           std::vector<QrDistortionPrimitive> &primitives,
                                           size_t maxAdditionalPrimitives);
