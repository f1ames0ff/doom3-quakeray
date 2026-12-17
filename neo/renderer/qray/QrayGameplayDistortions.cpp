#include "renderer/qray/QrayGameplayDistortions.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>

namespace
{

constexpr float kExplosionLifetimeSeconds = 0.80f;
constexpr float kWeaponFireLifetimeSeconds = 0.14f;
constexpr uint32_t kMaxActiveShockwaves = 64u;

char LowerAscii(char c)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

bool ContainsNoCase(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0])
    {
        return false;
    }
    for (const char *h = haystack; *h; ++h)
    {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && LowerAscii(*a) == LowerAscii(*b))
        {
            ++a;
            ++b;
        }
        if (!*b)
        {
            return true;
        }
    }
    return false;
}

bool ContainsAny(const char *haystack, std::initializer_list<const char *> needles)
{
    if (!haystack || !haystack[0])
    {
        return false;
    }
    for (const char *needle : needles)
    {
        if (ContainsNoCase(haystack, needle))
        {
            return true;
        }
    }
    return false;
}

bool IsDecalLikeName(const char *name)
{
    return ContainsNoCase(name, "decal") || ContainsNoCase(name, "stain");
}

bool IsEffectModelName(const char *name)
{
    if (!name || !name[0])
    {
        return false;
    }
    return ContainsNoCase(name, ".prt") || ContainsNoCase(name, ".particle") ||
           ContainsNoCase(name, "/particles/") || ContainsNoCase(name, "/sfx/") ||
           ContainsNoCase(name, "plasma_impact");
}

int CategoryPriority(QrayGameplayDistortionCategory category)
{
    switch (category)
    {
    case QrayGameplayDistortionCategory::Explosion:
        return 4;
    case QrayGameplayDistortionCategory::Plasma:
        return 3;
    case QrayGameplayDistortionCategory::Fire:
        return 2;
    case QrayGameplayDistortionCategory::WeaponFire:
        return 1;
    case QrayGameplayDistortionCategory::None:
    default:
        return 0;
    }
}

float DeterministicSeed(uint64_t key)
{
    uint64_t mixed = key ^ (key >> 33u);
    mixed *= 0xff51afd7ed558ccdull;
    mixed ^= mixed >> 33u;
    mixed *= 0xc4ceb9fe1a85ec53ull;
    mixed ^= mixed >> 33u;
    return static_cast<float>(mixed & 0xFFFFu) / 1024.0f;
}

float DistanceSquaredToCamera(const float pos[3], const float cam[3])
{
    const float dx = pos[0] - cam[0];
    const float dy = pos[1] - cam[1];
    const float dz = pos[2] - cam[2];
    const float d = dx * dx + dy * dy + dz * dz;
    return std::isfinite(d) ? d : std::numeric_limits<float>::max();
}

QrDistortionPrimitive BuildShockwavePrimitive(const QrayGameplayActiveShockwave &active,
                                              float progress)
{
    const float p = std::clamp(progress, 0.0f, 1.0f);
    const float easeOut = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);
    const float baseRadius = std::clamp(active.radiusMeters * 0.85f, 0.9f, 5.0f);
    const float radius = baseRadius * (0.35f + 0.95f * easeOut);

    QrDistortionPrimitive prim{};
    prim.type = QR_DISTORTION_TYPE_SHOCKWAVE;
    prim.position = { { active.positionMeters[0], active.positionMeters[1], active.positionMeters[2] } };
    prim.axis = { { 0.0f, 0.0f, 1.0f } };
    prim.radius = radius;
    prim.height = std::max(0.15f, radius * 0.32f);
    prim.strength = 0.9f;
    prim.frequency = 1.0f;
    prim.speed = 1.2f;
    prim.dispersion = 0.35f;
    prim.rimHighlight = 0.25f;
    prim.fade = std::pow(1.0f - p, 1.5f);
    prim.seed = active.seed;
    return prim;
}

QrDistortionPrimitive BuildHeatPrimitive(const QrayGameplayDistortionSource &source,
                                         float ageSeconds,
                                         bool hasAge)
{
    QrayGameplayDistortionCategory category = source.category;
    float strength = 0.65f;
    float frequency = 1.15f;
    float speed = 0.75f;
    float dispersion = 0.14f;
    float radius = std::clamp(source.radiusMeters, 0.30f, 2.5f);
    float height = std::clamp(source.heightMeters, 0.60f, 4.0f);
    float fade = 1.0f;

    if (category == QrayGameplayDistortionCategory::WeaponFire)
    {
        strength = 0.30f;
        frequency = 2.2f;
        speed = 1.2f;
        dispersion = 0.08f;
        radius = std::clamp(source.radiusMeters, 0.20f, 0.80f);
        height = std::clamp(source.heightMeters, 0.30f, 1.20f);
        if (hasAge)
        {
            const float p = std::clamp(ageSeconds / kWeaponFireLifetimeSeconds, 0.0f, 1.0f);
            fade = 1.0f - p;
        }
    }
    else if (category == QrayGameplayDistortionCategory::Plasma)
    {
        strength = 0.55f;
        frequency = 1.4f;
        speed = 0.95f;
        dispersion = 0.20f;
    }

    QrDistortionPrimitive prim{};
    prim.type = QR_DISTORTION_TYPE_HEAT_HAZE;
    prim.position = { { source.positionMeters[0], source.positionMeters[1],
                        source.positionMeters[2] - 0.5f * height } };
    prim.axis = { { 0.0f, 0.0f, 0.0f } };
    prim.radius = radius;
    prim.height = height;
    prim.strength = strength;
    prim.frequency = frequency;
    prim.speed = speed;
    prim.dispersion = dispersion;
    prim.rimHighlight = 0.0f;
    prim.fade = fade;
    prim.seed = source.seed != 0.0f ? source.seed : DeterministicSeed(source.key);
    return prim;
}

struct DistortionCandidate
{
    QrDistortionPrimitive primitive{};
    float distanceSq = 0.0f;
    int priority = 0;
};

QrayGameplayActiveShockwave *FindActiveShockwave(QrayGameplayDistortionState &state, uint64_t key)
{
    for (QrayGameplayActiveShockwave &active : state.activeShockwaves)
    {
        if (active.key == key)
        {
            return &active;
        }
    }
    return nullptr;
}

void AddOrUpdateExplosionSource(const QrayGameplayDistortionSource &source,
                                float frameTimeSeconds,
                                QrayGameplayDistortionState &state,
                                std::unordered_set<uint64_t> &presentKeys)
{
    presentKeys.insert(source.key);
    if (state.finishedShockwaveKeys.find(source.key) != state.finishedShockwaveKeys.end())
    {
        return;
    }
    const bool hasAge = source.ageSeconds >= 0.0f;
    if (hasAge && source.ageSeconds >= kExplosionLifetimeSeconds)
    {
        return;
    }

    QrayGameplayActiveShockwave *active = FindActiveShockwave(state, source.key);
    if (active)
    {
        active->positionMeters[0] = source.positionMeters[0];
        active->positionMeters[1] = source.positionMeters[1];
        active->positionMeters[2] = source.positionMeters[2];
        if (source.radiusMeters > 0.0f)
        {
            active->radiusMeters = source.radiusMeters;
        }
        return;
    }
    if (state.activeShockwaves.size() >= kMaxActiveShockwaves)
    {
        return;
    }

    QrayGameplayActiveShockwave created;
    created.key = source.key;
    const float initialAge = hasAge ? std::clamp(source.ageSeconds, 0.0f,
                                                 kExplosionLifetimeSeconds - 0.001f)
                                    : 0.0f;
    created.startTimeSeconds = frameTimeSeconds - initialAge;
    created.positionMeters[0] = source.positionMeters[0];
    created.positionMeters[1] = source.positionMeters[1];
    created.positionMeters[2] = source.positionMeters[2];
    created.radiusMeters = source.radiusMeters;
    created.seed = source.seed != 0.0f ? source.seed : DeterministicSeed(source.key);
    state.activeShockwaves.push_back(created);
}

void AddHeatSourceCandidate(const QrayGameplayDistortionSource &source,
                            float frameTimeSeconds,
                            const float cameraPositionMeters[3],
                            std::vector<DistortionCandidate> &candidates)
{
    (void)frameTimeSeconds;
    const bool hasAge = source.ageSeconds >= 0.0f;
    if (source.category == QrayGameplayDistortionCategory::WeaponFire)
    {
        if (!hasAge || source.ageSeconds >= kWeaponFireLifetimeSeconds)
        {
            return;
        }
    }
    DistortionCandidate cand;
    cand.primitive = BuildHeatPrimitive(source, hasAge ? source.ageSeconds : 0.0f, hasAge);
    cand.distanceSq = DistanceSquaredToCamera(cand.primitive.position.data, cameraPositionMeters);
    cand.priority = CategoryPriority(source.category);
    candidates.push_back(cand);
}

void StepActiveShockwaves(float frameTimeSeconds,
                          const std::unordered_set<uint64_t> &presentKeys,
                          QrayGameplayDistortionState &state,
                          const float cameraPositionMeters[3],
                          std::vector<DistortionCandidate> &candidates)
{
    size_t write = 0;
    for (size_t i = 0; i < state.activeShockwaves.size(); ++i)
    {
        QrayGameplayActiveShockwave active = state.activeShockwaves[i];
        const float age = frameTimeSeconds - active.startTimeSeconds;
        if (!std::isfinite(age) || age < -0.05f)
        {
            continue;
        }
        const float clampedAge = std::max(0.0f, age);
        if (clampedAge >= kExplosionLifetimeSeconds)
        {
            if (presentKeys.find(active.key) != presentKeys.end())
            {
                state.finishedShockwaveKeys.insert(active.key);
            }
            continue;
        }
        DistortionCandidate cand;
        cand.primitive = BuildShockwavePrimitive(active, clampedAge / kExplosionLifetimeSeconds);
        cand.distanceSq = DistanceSquaredToCamera(cand.primitive.position.data, cameraPositionMeters);
        cand.priority = CategoryPriority(QrayGameplayDistortionCategory::Explosion);
        candidates.push_back(cand);
        state.activeShockwaves[write++] = active;
    }
    state.activeShockwaves.resize(write);
}

} // namespace

void QrayGameplayDistortionState::Reset()
{
    activeShockwaves.clear();
    finishedShockwaveKeys.clear();
}

QrayGameplayDistortionCategory QrayGameplayDistortions_Combine(
    QrayGameplayDistortionCategory a, QrayGameplayDistortionCategory b)
{
    return CategoryPriority(a) >= CategoryPriority(b) ? a : b;
}

QrayGameplayDistortionCategory QrayGameplayDistortions_Classify(
    const char *modelOrDeclName, const char *materialName, bool isLight, int lightId)
{
    const char *model = modelOrDeclName ? modelOrDeclName : "";
    if (isLight)
    {
        if (ContainsNoCase(model, "muzzle") ||
            (lightId != 0 && ContainsNoCase(model, "flash")))
        {
            return QrayGameplayDistortionCategory::WeaponFire;
        }
        return QrayGameplayDistortionCategory::None;
    }
    if (!IsEffectModelName(model))
    {
        return QrayGameplayDistortionCategory::None;
    }

    const char *rawMaterial = materialName ? materialName : "";
    const bool isEffectMaterialPath = ContainsNoCase(rawMaterial, "/particles/") ||
                                      ContainsNoCase(rawMaterial, "/sfx/") ||
                                      ContainsNoCase(rawMaterial, "lights/");
    const char *material =
        (!IsDecalLikeName(rawMaterial) && isEffectMaterialPath) ? rawMaterial : "";
    auto has = [&](const char *needle) {
        return ContainsNoCase(model, needle) || ContainsNoCase(material, needle);
    };

    if (ContainsAny(model, { "explosion", "explode", "detonate", "rocketblast",
                             "cyberrocketblast", "plasmaimpact", "plasma_impact" }) ||
        ContainsAny(material, { "explosion", "explode", "detonate" }))
    {
        return QrayGameplayDistortionCategory::Explosion;
    }
    if (ContainsAny(model, { "muzzle", "chaingun", "machinegun", "shotgun", "pistol",
                             "gunfire", "bulletsmoke", "cgsmoke", "sgsmoke" }) ||
        ContainsAny(material, { "muzzle" }))
    {
        return QrayGameplayDistortionCategory::WeaponFire;
    }
    if (has("plasma") || has("bfg") || has("duffybolt") || has("lightning") || has("telebolt"))
    {
        return QrayGameplayDistortionCategory::Plasma;
    }
    if (has("fire") || has("flame") || has("burn") || has("ember") || has("lava") ||
        has("backlit") || has("ignite"))
    {
        return QrayGameplayDistortionCategory::Fire;
    }
    return QrayGameplayDistortionCategory::None;
}

void QrayGameplayDistortions_Build(
    const std::vector<QrayGameplayDistortionSource> &sources,
    float frameTimeSeconds,
    const float cameraPositionMeters[3],
    QrayGameplayDistortionState &state,
    std::vector<QrDistortionPrimitive> &outPrimitives,
    size_t maxAdditionalPrimitives)
{
    const float safeFrameTime = std::isfinite(frameTimeSeconds) ? frameTimeSeconds : 0.0f;
    float safeCamera[3] = { 0.0f, 0.0f, 0.0f };
    if (cameraPositionMeters)
    {
        safeCamera[0] = std::isfinite(cameraPositionMeters[0]) ? cameraPositionMeters[0] : 0.0f;
        safeCamera[1] = std::isfinite(cameraPositionMeters[1]) ? cameraPositionMeters[1] : 0.0f;
        safeCamera[2] = std::isfinite(cameraPositionMeters[2]) ? cameraPositionMeters[2] : 0.0f;
    }

    std::unordered_set<uint64_t> presentExplosionKeys;
    std::vector<DistortionCandidate> candidates;

    for (const QrayGameplayDistortionSource &source : sources)
    {
        if (source.category == QrayGameplayDistortionCategory::None)
        {
            continue;
        }
        if (!std::isfinite(source.positionMeters[0]) ||
            !std::isfinite(source.positionMeters[1]) ||
            !std::isfinite(source.positionMeters[2]) ||
            !std::isfinite(source.radiusMeters) || !std::isfinite(source.heightMeters) ||
            !std::isfinite(source.ageSeconds) || !std::isfinite(source.seed))
        {
            continue;
        }
        if (source.category == QrayGameplayDistortionCategory::Explosion)
        {
            AddOrUpdateExplosionSource(source, safeFrameTime, state, presentExplosionKeys);
            continue;
        }
        if (source.radiusMeters <= 0.0f || source.heightMeters <= 0.0f)
        {
            continue;
        }
        AddHeatSourceCandidate(source, safeFrameTime, safeCamera, candidates);
    }

    StepActiveShockwaves(safeFrameTime, presentExplosionKeys, state, safeCamera, candidates);

    for (auto it = state.finishedShockwaveKeys.begin();
         it != state.finishedShockwaveKeys.end();)
    {
        if (presentExplosionKeys.find(*it) == presentExplosionKeys.end())
        {
            it = state.finishedShockwaveKeys.erase(it);
        }
        else
        {
            ++it;
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const DistortionCandidate &a, const DistortionCandidate &b) {
                  if (a.priority != b.priority)
                  {
                      return a.priority > b.priority;
                  }
                  return a.distanceSq < b.distanceSq;
              });
    const size_t limit = std::min(candidates.size(), maxAdditionalPrimitives);
    for (size_t i = 0; i < limit; ++i)
    {
        outPrimitives.push_back(candidates[i].primitive);
    }
}
