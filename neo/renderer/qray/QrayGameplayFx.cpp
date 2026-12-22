#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/DeclManager.h"
#include "framework/DeclParticle.h"
#include "renderer/tr_local.h"
#include "renderer/Model_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/qray/D3Culling.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayGameplayFx.h"
#include "renderer/qray/QrayGameplayFxInternal.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSpatial.h>
#include <EditorParticles.h>
#include <EditorSceneRuntime.h>
#include <Scene.h>
#include <qray/qray.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern idCVar r_qrayEffectCullDist;

namespace
{

constexpr float kFallbackGravityUnitsPerSec2 = 9.81f * 40.0f;
constexpr float kGameplayEmitterTtlSeconds = 0.75f;
constexpr float kSpriteEntityTtlSeconds = 0.35f;
constexpr uint64_t kGameplayEmitterIdBase = 0x47504C5900000000ULL;
constexpr const char *kEffectsConfigFile = "qray.effects.yaml";

struct GameplayEvent
{
    std::string eventName;
    std::string assetName;
    std::string targetEntity;
    std::string targetClass;
    float origin[3] = {};
    float forward[3] = { 1.0f, 0.0f, 0.0f };
    float up[3] = { 0.0f, 0.0f, 1.0f };
    float scale = 1.0f;
    bool oneShot = true;
    bool continuous = false;
    int startTime = 0;
    // Optional direct emitter update for continuous particle declarations.
    uint64_t emitterId = 0;
};

struct GameplayEmitter
{
    std::string sourceKey;
    EditorParticleEmitterDef def;
    float ttl = kGameplayEmitterTtlSeconds;
    float durationRemaining = -1.0f;
    bool persistent = false;
    bool seenThisFrame = false;
    bool exhausted = false;
};

struct ResolvedPreset
{
    const EditorParticleEmitterDef *emitter = nullptr;
    const EditorEffectBindingDef *binding = nullptr;
    const EditorEffectPresetDef *preset = nullptr;
    float scale = 1.0f;
    float offset[3] = {};
    bool replaceGlobal = false;
    bool fromMarker = false;
    float markerOrigin[3] = {};
    float markerDirection[3] = { 1.0f, 0.0f, 0.0f };
};

std::mutex g_mutex;
std::deque<GameplayEvent> g_pendingEvents;
std::unordered_map<uint64_t, GameplayEmitter> g_emitters;
std::unordered_map<std::string, uint64_t> g_spriteBurstSeen;
uint64_t g_frameSerial = 1;
std::unordered_map<std::string, const idDeclParticle *> g_declCache;

struct ParticleModelInfo
{
    bool valid = false;
    bool looping = false;
    bool resolved = false;
    bool hasEmitter = false;
    std::string asset;
    uint64_t loopingEmitterId = 0;
    std::string loopingSourceKey;
    ResolvedPreset preset;
};

struct SpriteEntityKey
{
    const idRenderModel *model = nullptr;
    const idMaterial *mat = nullptr;

    bool operator==(const SpriteEntityKey &other) const
    {
        return model == other.model && mat == other.mat;
    }
};

struct SpriteEntityKeyHash
{
    size_t operator()(const SpriteEntityKey &key) const
    {
        const size_t h1 = std::hash<const void *>{}(key.model);
        const size_t h2 = std::hash<const void *>{}(key.mat);
        return h1 ^ (h2 + 0x9E3779B97F4A7C15ULL + (h1 << 6) + (h1 >> 2));
    }
};

struct SpriteEntityInfo
{
    bool rejected = true;
    std::string normName;
    std::string asset;
    ResolvedPreset preset;
};

std::unordered_map<const idRenderModel *, bool> g_modelIsPrtCache;
std::unordered_map<const idRenderModel *, ParticleModelInfo> g_particleModelCache;
std::unordered_map<SpriteEntityKey, SpriteEntityInfo, SpriteEntityKeyHash> g_spriteEntityCache;
std::unordered_map<SpriteEntityKey, bool, SpriteEntityKeyHash> g_replacedDrawSurfCache;

bool ModelIsPrt(const idRenderModel *model)
{
    if (!model)
    {
        return false;
    }
    const auto it = g_modelIsPrtCache.find(model);
    if (it != g_modelIsPrtCache.end())
    {
        return it->second;
    }
    const bool isPrt = (dynamic_cast<const idRenderModelPrt *>(model) != nullptr);
    g_modelIsPrtCache.emplace(model, isPrt);
    return isPrt;
}

std::vector<EditorEffectPresetDef> g_presets;
std::unordered_map<std::string, size_t> g_presetIndex;
std::vector<EditorEffectBindingDef> g_yamlBindings;
std::vector<EditorEffectBindingDef> g_defaultBindings;
std::vector<EditorEffectBindingDef> g_levelBindings;
bool g_configLoaded = false;
std::string g_loadedLevelKey;
// Cached merged vector-field upload state (see QrayGameplayFx_UploadAndStep).
bool g_vectorFieldsUploaded = false;
uint64_t g_lastFxVectorFieldHash = 0;
size_t g_lastFxVectorFieldCount = 0;

std::string ToLower(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (char c : in)
    {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

uint64_t Fnv1a64(const std::string &s)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s)
    {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t GameplayEmitterKey(uint64_t salt)
{
    return kGameplayEmitterIdBase | (salt & 0x00000000FFFFFFFFULL);
}

void NormalizeVec3(const float in[3], float out[3], const float fallback[3])
{
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (!std::isfinite(lenSq) || lenSq < 1e-10f)
    {
        out[0] = fallback[0];
        out[1] = fallback[1];
        out[2] = fallback[2];
        return;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    out[0] = in[0] * inv;
    out[1] = in[1] * inv;
    out[2] = in[2] * inv;
}

void ScaleDef(EditorParticleEmitterDef &def, float scale)
{
    if (!std::isfinite(scale) || scale <= 0.0f || std::fabs(scale - 1.0f) < 1e-4f)
    {
        return;
    }
    def.sizeStartMinUnits = std::max(0.25f, def.sizeStartMinUnits * scale);
    def.sizeStartMaxUnits = std::max(def.sizeStartMinUnits, def.sizeStartMaxUnits * scale);
    def.originJitterUnits = std::max(0.0f, def.originJitterUnits * scale);
    for (int i = 0; i < 3; ++i)
    {
        def.spawnBoxHalfExtents[i] = std::max(0.0f, def.spawnBoxHalfExtents[i] * scale);
    }
    def.stainRadiusUnits = std::max(0.0f, def.stainRadiusUnits * scale);
    def.speedMinUnits *= std::sqrt(std::max(scale, 0.01f));
    def.speedMaxUnits *= std::sqrt(std::max(scale, 0.01f));
    def.burstCount = std::max(1u, static_cast<uint32_t>(
        std::round(static_cast<float>(def.burstCount) * std::clamp(scale, 0.5f, 2.0f))));
}

void SetPose(EditorParticleEmitterDef &def, const float origin[3], const float forward[3],
             const float up[3])
{
    def.origin[0] = origin[0];
    def.origin[1] = origin[1];
    def.origin[2] = origin[2];
    float dir[3];
    const float fallback[3] = { 1.0f, 0.0f, 0.0f };
    NormalizeVec3(forward, dir, fallback);
    def.direction[0] = dir[0];
    def.direction[1] = dir[1];
    def.direction[2] = dir[2];
    (void)up;
}

void SetPoseFromStoredDirection(EditorParticleEmitterDef &def, const float origin[3],
                                const float markerDirection[3])
{
    def.origin[0] = origin[0];
    def.origin[1] = origin[1];
    def.origin[2] = origin[2];
    float fallback[3] = { 1.0f, 0.0f, 0.0f };
    NormalizeVec3(def.direction, fallback, fallback);
    float dir[3];
    NormalizeVec3(markerDirection, dir, fallback);
    def.direction[0] = dir[0];
    def.direction[1] = dir[1];
    def.direction[2] = dir[2];
}

bool AssetMatches(const std::string &filter, const std::string &asset)
{
    if (filter.empty() || filter == "*")
    {
        return true;
    }
    const std::string f = ToLower(filter);
    const std::string a = ToLower(asset);
    if (f == "*")
    {
        return true;
    }
    if (f.size() >= 2 && f.front() == '*' && f.back() == '*')
    {
        return a.find(f.substr(1, f.size() - 2)) != std::string::npos;
    }
    if (!f.empty() && f.front() == '*')
    {
        return a.size() >= f.size() - 1 &&
               a.compare(a.size() - (f.size() - 1), f.size() - 1, f.substr(1)) == 0;
    }
    if (!f.empty() && f.back() == '*')
    {
        return a.size() >= f.size() - 1 &&
               a.compare(0, f.size() - 1, f.substr(0, f.size() - 1)) == 0;
    }
    return a.find(f) != std::string::npos;
}

bool EntityMatches(const std::string &filter, const std::string &value)
{
    if (filter.empty() || filter == "*")
    {
        return true;
    }
    const std::string f = ToLower(filter);
    const std::string v = ToLower(value);
    return v == f || v.find(f) != std::string::npos;
}

int BindingScore(const EditorEffectBindingDef &b, const std::string &event,
                 const std::string &asset, const std::string &entity, const std::string &cls)
{
    const std::string ev = ToLower(b.event);
    if (!(ev.empty() || ev == "*"))
    {
        if (ev != ToLower(event))
        {
            return -1;
        }
    }
    if (!b.asset.empty() && !AssetMatches(b.asset, asset))
    {
        return -1;
    }
    if (!b.targetEntity.empty() && !EntityMatches(b.targetEntity, entity))
    {
        return -1;
    }
    if (!b.targetClass.empty() && !EntityMatches(b.targetClass, cls))
    {
        return -1;
    }
    int score = 0;
    if (!b.targetEntity.empty())
    {
        score += 8;
    }
    if (!b.targetClass.empty())
    {
        score += 4;
    }
    if (!ev.empty() && ev != "*")
    {
        score += 2;
    }
    if (!b.asset.empty() && b.asset != "*")
    {
        score += 1;
    }
    return score;
}

const EditorEffectBindingDef *FindBindingIn(const std::vector<EditorEffectBindingDef> &list,
                                            const std::string &event, const std::string &asset,
                                            const std::string &entity, const std::string &cls)
{
    const EditorEffectBindingDef *best = nullptr;
    int bestScore = -1;
    for (const EditorEffectBindingDef &b : list)
    {
        const int score = BindingScore(b, event, asset, entity, cls);
        if (score > bestScore)
        {
            bestScore = score;
            best = &b;
        }
    }
    return best;
}

const EditorParticleEmitterDef *FindPresetEmitter(const std::string &name)
{
    auto it = g_presetIndex.find(name);
    if (it == g_presetIndex.end() || it->second >= g_presets.size())
    {
        return nullptr;
    }
    return g_presets[it->second].enabled ? &g_presets[it->second].emitter : nullptr;
}

bool HasResolvableBindingIn(const std::vector<EditorEffectBindingDef> &list,
                            const std::string &event, const std::string &asset)
{
    const EditorEffectBindingDef *b = FindBindingIn(list, event, asset, "", "");
    return b != nullptr && FindPresetEmitter(b->preset) != nullptr;
}

bool HasAnyBinding(const std::string &event, const std::string &asset)
{
    if (!g_configLoaded)
    {
        return false;
    }
    return HasResolvableBindingIn(g_levelBindings, event, asset) ||
           HasResolvableBindingIn(g_yamlBindings, event, asset) ||
           HasResolvableBindingIn(g_defaultBindings, event, asset);
}

EditorParticleEmitterDef MakeBasePreset(EditorParticlePreset preset)
{
    EditorParticleEmitterDef def;
    ApplyEditorParticlePreset(preset, def);
    return def;
}

void AddBuiltInPresets()
{
    g_presets.clear();
    g_presetIndex.clear();

    auto add = [](EditorEffectPresetDef p) {
        g_presetIndex[p.name] = g_presets.size();
        g_presets.push_back(std::move(p));
    };
    // Sparks and fire presets must be pushed by vector fields/wind, dragged and
    // quenched by liquids, and extinguished when they enter liquid media.
    auto applySparkFireMediumFlags = [](EditorParticleEmitterDef &em) {
        QrayGameplayFx_ApplySparkFireMediumFlags(em);
    };

    {
        EditorEffectPresetDef p;
        p.name = "default_muzzle_flash";
        p.emitter = MakeBasePreset(EditorParticlePreset::ExplosionSparks);
        p.emitter.preset = EditorParticlePreset::Custom;
        applySparkFireMediumFlags(p.emitter);
        p.emitter.renderMode = QR_GPU_PARTICLE_RENDER_BILLBOARD;
        p.emitter.coneHalfAngleDeg = 36.0f;
        p.emitter.spawnRate = 0.0f;
        p.emitter.burstCount = 8u;
        p.emitter.speedMinUnits = 20.0f;
        p.emitter.speedMaxUnits = 85.0f;
        p.emitter.sizeStartMinUnits = 4.0f;
        p.emitter.sizeStartMaxUnits = 8.0f;
        p.emitter.sizeEndScale = 1.45f;
        p.emitter.velocityStretch = 0.0f;
        p.emitter.lifetimeMin = 0.06f;
        p.emitter.lifetimeMax = 0.16f;
        p.emitter.gravityScale = 0.1f;
        p.emitter.drag = 2.5f;
        p.emitter.restitution = 0.0f;
        p.emitter.friction = 0.5f;
        std::copy_n(std::array<float, 4>{ 1.0f, 0.84f, 0.52f, 1.0f }.data(), 4, p.emitter.colorStart);
        std::copy_n(std::array<float, 4>{ 1.0f, 0.25f, 0.05f, 0.0f }.data(), 4, p.emitter.colorEnd);
        p.emitter.emission = 24.0f;
        p.emitter.spinSpeed = 2.0f;
        p.emitter.additiveBlend = true;
        p.emitter.selfLit = true;
        p.emitter.leaveStain = false;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_sparks";
        p.emitter = MakeBasePreset(EditorParticlePreset::MetalStrikeSparks);
        applySparkFireMediumFlags(p.emitter);
        p.emitter.spawnRate = 0.0f;
        p.emitter.burstCount = 22u;
        p.emitter.originJitterUnits = 2.0f;
        p.emitter.sizeStartMinUnits = 1.2f;
        p.emitter.sizeStartMaxUnits = 2.8f;
        p.emitter.lifetimeMin = 0.35f;
        p.emitter.lifetimeMax = 0.95f;
        p.emitter.leaveStain = false;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_fire";
        p.emitter = MakeBasePreset(EditorParticlePreset::FireEmbers);
        applySparkFireMediumFlags(p.emitter);
        p.emitter.spawnRate = 18.0f;
        p.emitter.burstCount = 10u;
        p.emitter.originJitterUnits = 2.0f;
        p.emitter.sizeStartMinUnits = 2.0f;
        p.emitter.sizeStartMaxUnits = 4.5f;
        p.emitter.lifetimeMin = 0.8f;
        p.emitter.lifetimeMax = 2.0f;
        p.emitter.leaveStain = false;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_blood";
        p.emitter = MakeBasePreset(EditorParticlePreset::Custom);
        QrayGameplayFx_ApplyLiquidBloodPreset(p.emitter, false);
        p.emitter.spawnRate = 0.0f;
        p.emitter.burstCount = 14u;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_smoke";
        p.emitter = MakeBasePreset(EditorParticlePreset::VolumetricSmoke);
        p.emitter.spawnRate = 14.0f;
        p.emitter.burstCount = 4u;
        p.emitter.sizeStartMinUnits = 5.0f;
        p.emitter.sizeStartMaxUnits = 9.0f;
        p.emitter.sizeEndScale = 1.5f;
        p.emitter.originJitterUnits = 1.0f;
        for (int i = 0; i < 3; ++i) p.emitter.spawnBoxHalfExtents[i] = 0.0f;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_smoke_muzzle";
        p.emitter = MakeBasePreset(EditorParticlePreset::VolumetricSmoke);
        p.emitter.spawnRate = 15.0f;
        p.emitter.burstCount = 1u;
        p.emitter.lifetimeMin = 0.7f;
        p.emitter.lifetimeMax = 1.0f;
        p.emitter.speedMinUnits = 5.0f;
        p.emitter.speedMaxUnits = 18.0f;
        p.emitter.sizeStartMinUnits = 4.0f;
        p.emitter.sizeStartMaxUnits = 8.0f;
        p.emitter.sizeEndScale = 1.6f;
        p.emitter.originJitterUnits = 1.0f;
        for (int i = 0; i < 3; ++i) p.emitter.spawnBoxHalfExtents[i] = 0.0f;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_sparks_continuous";
        p.emitter = MakeBasePreset(EditorParticlePreset::MetalStrikeSparks);
        applySparkFireMediumFlags(p.emitter);
        p.emitter.spawnRate = 12.0f;
        p.emitter.burstCount = 1u;
        p.emitter.originJitterUnits = 2.0f;
        p.emitter.sizeStartMinUnits = 1.2f;
        p.emitter.sizeStartMaxUnits = 2.8f;
        p.emitter.lifetimeMin = 0.35f;
        p.emitter.lifetimeMax = 0.95f;
        p.emitter.leaveStain = false;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_smoke_puff";
        p.emitter = MakeBasePreset(EditorParticlePreset::VolumetricSmoke);
        p.emitter.spawnRate = 0.0f;
        p.emitter.burstCount = 3u;
        p.emitter.lifetimeMin = 0.7f;
        p.emitter.lifetimeMax = 1.1f;
        p.emitter.speedMinUnits = 5.0f;
        p.emitter.speedMaxUnits = 18.0f;
        p.emitter.sizeStartMinUnits = 4.0f;
        p.emitter.sizeStartMaxUnits = 8.0f;
        p.emitter.sizeEndScale = 1.5f;
        p.emitter.originJitterUnits = 1.0f;
        for (int i = 0; i < 3; ++i) p.emitter.spawnBoxHalfExtents[i] = 0.0f;
        add(std::move(p));
    }
    {
        EditorEffectPresetDef p;
        p.name = "default_blood_wound";
        p.emitter = MakeBasePreset(EditorParticlePreset::Custom);
        QrayGameplayFx_ApplyLiquidBloodPreset(p.emitter, true);
        p.emitter.spawnRate = 8.0f;
        p.emitter.burstCount = 1u;
        add(std::move(p));
    }
}

void AddBuiltInBindings()
{
    auto add = [](const char *event, const char *asset, const char *preset, bool replace = true) {
        EditorEffectBindingDef b;
        b.event = event ? event : "";
        b.asset = asset ? asset : "";
        b.preset = preset ? preset : "";
        b.replaceGlobal = replace;
        g_defaultBindings.push_back(std::move(b));
    };

    add("weapon.muzzleflash", "", "");
    add("damage.blood", "", "default_blood");

    add("particle.oneshot", "*blood*", "default_blood");
    add("particle.oneshot", "*gore*", "default_blood");
    add("particle.oneshot", "*wound*", "default_blood");
    add("particle.oneshot", "*squirt*", "default_blood");
    add("particle.oneshot", "*muzzle*", "");
    add("particle.oneshot", "*smoke*", "default_smoke_puff");
    add("particle.oneshot", "*steam*", "default_smoke_puff");
    add("particle.oneshot", "*dust*", "default_smoke_muzzle");
    add("particle.oneshot", "*fire*", "");
    add("particle.oneshot", "*flame*", "");
    add("particle.oneshot", "*ember*", "");
    add("particle.oneshot", "*fireball*", "");
    add("particle.oneshot", "*imp*", "");
    add("particle.oneshot", "*projectile*", "");
    add("particle.oneshot", "*plasma*", "");
    add("particle.oneshot", "*rocket*", "");
    add("particle.oneshot", "*spark*", "default_sparks");
    add("particle.oneshot", "*", "default_smoke");
    add("particle.continuous", "*blood*", "default_blood_wound");
    add("particle.continuous", "*gore*", "default_blood_wound");
    add("particle.continuous", "*wound*", "default_blood_wound");
    add("particle.continuous", "*squirt*", "default_blood_wound");
    add("particle.continuous", "*muzzle*", "");
    add("particle.continuous", "*smoke*", "default_smoke_muzzle");
    add("particle.continuous", "*steam*", "default_smoke_muzzle");
    add("particle.continuous", "*dust*", "default_smoke_muzzle");
    add("particle.continuous", "*fire*", "");
    add("particle.continuous", "*flame*", "");
    add("particle.continuous", "*ember*", "");
    add("particle.continuous", "*fireball*", "");
    add("particle.continuous", "*imp*", "");
    add("particle.continuous", "*projectile*", "");
    add("particle.continuous", "*plasma*", "");
    add("particle.continuous", "*rocket*", "");
    add("particle.continuous", "*spark*", "default_sparks_continuous");
    add("particle.continuous", "*", "default_smoke");

    add("entity.particle_model", "*blood*", "default_blood");
    add("entity.particle_model", "*gore*", "default_blood");
    add("entity.particle_model", "*wound*", "default_blood");
    add("entity.particle_model", "*squirt*", "default_blood");
    add("entity.particle_model", "*smoke*", "default_smoke");
    add("entity.particle_model", "*steam*", "default_smoke");
    add("entity.particle_model", "*dust*", "default_smoke");
    add("entity.particle_model", "*fire*", "");
    add("entity.particle_model", "*flame*", "");
    add("entity.particle_model", "*ember*", "");
    add("entity.particle_model", "*muzzle*", "");
    add("entity.particle_model", "*spark*", "default_sparks");
    add("entity.particle_model", "*plasma*", "");
    add("entity.particle_model", "*fireball*", "");
    add("entity.particle_model", "*imp*", "");
    add("entity.particle_model", "*projectile*", "");
    add("entity.particle_model", "*rocket*", "");
    add("entity.particle_model", "*tracer*", "");

    add("entity.sprite", "*blood*", "default_blood");
    add("entity.sprite", "*gore*", "default_blood");
    add("entity.sprite", "*wound*", "default_blood");
    add("entity.sprite", "*squirt*", "default_blood");
    add("entity.sprite", "*smoke*", "default_smoke");
    add("entity.sprite", "*steam*", "default_smoke");
    add("entity.sprite", "*dust*", "default_smoke");
    add("entity.sprite", "*mist*", "default_smoke");
    add("entity.sprite", "*fog*", "default_smoke");
    add("entity.sprite", "*cloud*", "default_smoke");
    add("entity.sprite", "*fire*", "");
    add("entity.sprite", "*flame*", "");
    add("entity.sprite", "*ember*", "");
    add("entity.sprite", "*spark*", "default_sparks");
    add("entity.sprite", "*muzzle*", "");
    add("entity.sprite", "*plasma*", "");
    add("entity.sprite", "*fireball*", "");
    add("entity.sprite", "*imp*", "");
    add("entity.sprite", "*projectile*", "");
    add("entity.sprite", "*rocket*", "");
    add("entity.sprite", "*shot*", "");
    add("entity.sprite", "*tracer*", "");
}

std::string DeriveLevelKey(const char *procPath)
{
    std::string key = procPath ? procPath : "";
    for (char &c : key)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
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

void EnsureConfigLoaded(EditorSceneRuntime &runtime)
{
    const std::string levelKey = DeriveLevelKey(QrayScene_GetLoadedProcPath());
    if (g_configLoaded && g_loadedLevelKey == levelKey)
    {
        return;
    }
    g_configLoaded = true;
    g_loadedLevelKey = levelKey;
    g_modelIsPrtCache.clear();
    g_particleModelCache.clear();
    g_spriteEntityCache.clear();
    g_replacedDrawSurfCache.clear();
    g_yamlBindings.clear();
    g_defaultBindings.clear();
    g_levelBindings = runtime.levelEffectBindings;
    AddBuiltInPresets();
    AddBuiltInBindings();

    std::vector<uint8_t> bytes;
    bool haveText = false;
    std::string text;
    if (QrayScene_GetAssets().ReadFile(kEffectsConfigFile, bytes) && !bytes.empty())
    {
        text.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        haveText = true;
    }
    if (haveText)
    {
        std::vector<EditorEffectPresetDef> yamlPresets;
        std::vector<EditorEffectBindingDef> yamlBindings;
        ReadEditorGlobalEffectsYaml(text, yamlPresets, yamlBindings);
        for (EditorEffectPresetDef &p : yamlPresets)
        {
            auto it = g_presetIndex.find(p.name);
            if (it == g_presetIndex.end())
            {
                g_presetIndex[p.name] = g_presets.size();
                g_presets.push_back(std::move(p));
            }
            else
            {
                g_presets[it->second] = std::move(p);
            }
        }
        g_yamlBindings = std::move(yamlBindings);
    }
}

uint32_t ResolveCluster(const EditorSceneRuntime &runtime, const float originUnits[3])
{
    uint32_t cluster = ResolveEditorLightCluster(runtime.scene, originUnits);
    return cluster == QR_CLUSTER_NONE ? 0u : cluster;
}

std::string CombinedModelAssetName(const idRenderModel *model)
{
    std::string asset = model && model->Name() ? model->Name() : "";
    if (ModelIsPrt(model))
    {
        const auto *prt = static_cast<const idRenderModelPrt *>(model);
        const idDeclParticle *decl = prt->GetParticleSystem();
        if (decl && decl->GetName())
        {
            asset += " ";
            asset += decl->GetName();
            for (int i = 0; i < decl->stages.Num(); ++i)
            {
                const idParticleStage *stage = decl->stages[i];
                if (stage && stage->material && stage->material->GetName())
                {
                    asset += " ";
                    asset += stage->material->GetName();
                }
            }
        }
    }
    return asset;
}

bool MatchMarker(const EditorParticleEmitterDef &em, const std::string &event,
                 const std::string &entity, const std::string &cls)
{
    if (!em.enabled || em.triggerMode != 1)
    {
        return false;
    }
    if (em.eventName.empty() && em.targetEntity.empty() && em.targetClass.empty())
    {
        return false;
    }
    if (!em.eventName.empty() && !AssetMatches(em.eventName, event))
    {
        return false;
    }
    if (!em.targetEntity.empty() && !EntityMatches(em.targetEntity, entity))
    {
        return false;
    }
    if (!em.targetClass.empty() && !EntityMatches(em.targetClass, cls))
    {
        return false;
    }
    return true;
}

void ResolveEvents(EditorSceneRuntime &runtime, const std::string &eventName,
                   const std::string &asset, const std::string &entity,
                   const std::string &cls, std::vector<ResolvedPreset> &out)
{
    out.clear();
    bool suppressGlobal = false;
    // 1. Level bindings have the highest priority.
    if (const EditorEffectBindingDef *b =
            FindBindingIn(g_levelBindings, eventName, asset, entity, cls))
    {
        if (const EditorParticleEmitterDef *em = FindPresetEmitter(b->preset))
        {
            ResolvedPreset r;
            r.emitter = em;
            r.binding = b;
            r.scale = b->scale;
            std::copy_n(b->offset, 3, r.offset);
            r.replaceGlobal = b->replaceGlobal;
            out.push_back(r);
            if (b->replaceGlobal)
            {
                suppressGlobal = true;
            }
        }
    }
    if (suppressGlobal)
    {
        return;
    }

    // 2. Level markers triggered by events: they use their own world transform.
    bool anyMarkerReplace = false;
    for (const EditorParticleEmitterDef &marker : runtime.particleEmitters)
    {
        if (!MatchMarker(marker, eventName, entity, cls))
        {
            continue;
        }
        const EditorParticleEmitterDef *em = nullptr;
        if (!marker.presetRef.empty())
        {
            em = FindPresetEmitter(marker.presetRef);
        }
        else
        {
            em = &marker;
        }
        if (!em)
        {
            continue;
        }
        ResolvedPreset r;
        r.emitter = em;
        r.scale = 1.0f;
        r.replaceGlobal = marker.replaceGlobal;
        r.fromMarker = true;
        std::copy_n(marker.origin, 3, r.markerOrigin);
        std::copy_n(marker.direction, 3, r.markerDirection);
        out.push_back(r);
        anyMarkerReplace = anyMarkerReplace || marker.replaceGlobal;
    }
    if (anyMarkerReplace)
    {
        return;
    }

    // 3. Global YAML bindings.
    if (const EditorEffectBindingDef *b =
            FindBindingIn(g_yamlBindings, eventName, asset, entity, cls))
    {
        if (const EditorParticleEmitterDef *em = FindPresetEmitter(b->preset))
        {
            ResolvedPreset r;
            r.emitter = em;
            r.binding = b;
            r.scale = b->scale;
            std::copy_n(b->offset, 3, r.offset);
            r.replaceGlobal = b->replaceGlobal;
            out.push_back(r);
            return;
        }
    }
    // 4. Built-in default bindings.
    if (const EditorEffectBindingDef *b =
            FindBindingIn(g_defaultBindings, eventName, asset, entity, cls))
    {
        if (const EditorParticleEmitterDef *em = FindPresetEmitter(b->preset))
        {
            ResolvedPreset r;
            r.emitter = em;
            r.binding = b;
            r.scale = b->scale;
            std::copy_n(b->offset, 3, r.offset);
            r.replaceGlobal = b->replaceGlobal;
            out.push_back(r);
        }
    }
}

bool ResolveEvent(EditorSceneRuntime &runtime, const std::string &eventName,
                  const std::string &asset, const std::string &entity, const std::string &cls,
                  ResolvedPreset &out)
{
    std::vector<ResolvedPreset> list;
    ResolveEvents(runtime, eventName, asset, entity, cls, list);
    if (list.empty())
    {
        return false;
    }
    out = list[0];
    return true;
}

uint64_t StableEditorEmitterId(const EditorParticleEmitterDef &def, size_t index,
                               std::unordered_set<uint64_t> &usedIds)
{
    const std::string key = def.name + "@" + std::to_string(def.origin[0]) + "," +
                            std::to_string(def.origin[1]) + "," +
                            std::to_string(def.origin[2]);
    uint64_t id = Fnv1a64(key);
    if (id == 0)
    {
        id = Fnv1a64(key + "|uid");
    }
    if (!usedIds.insert(id).second)
    {
        // Deterministic disambiguation for duplicate name+origin pairs: probe with
        // a salted hash so identical emitters still receive distinct, stable IDs.
        for (uint32_t attempt = 0; attempt < 256u; ++attempt)
        {
            const uint64_t candidate =
                Fnv1a64(key + "#" + std::to_string(attempt) + ":" + std::to_string(index));
            if (candidate != 0 && usedIds.insert(candidate).second)
            {
                id = candidate;
                break;
            }
        }
    }
    return id;
}

bool BuildEditorEmitterInfo(EditorSceneRuntime &runtime, QrInstance instance,
                            EditorAssetSource &assets, size_t index,
                            std::unordered_set<uint64_t> &usedIds,
                            QrParticleEmitterInfo &outInfo)
{
    if (index >= runtime.particleEmitters.size())
    {
        return false;
    }
    const EditorParticleEmitterDef &marker = runtime.particleEmitters[index];
    if (marker.triggerMode == 1)
    {
        return false;
    }
    EditorParticleEmitterDef def = marker;
    if (!marker.presetRef.empty())
    {
        if (const EditorParticleEmitterDef *preset = FindPresetEmitter(marker.presetRef))
        {
            def = *preset;
            def.name = marker.name;
            def.enabled = marker.enabled;
            std::copy_n(marker.origin, 3, def.origin);
            std::copy_n(marker.direction, 3, def.direction);
            def.cluster = marker.cluster;
        }
        else
        {
            def.enabled = false;
        }
    }
    const bool flickerBurstActive =
        def.lightStyleMode == QR_PARTICLE_LIGHT_STYLE_FLICKER_BURST && def.burstCount > 0u;
    if (!def.enabled || !(def.spawnRate > 0.0f || flickerBurstActive))
    {
        return false;
    }

    QrMaterial mat = QR_NO_MATERIAL;
    if (!def.textureName.empty())
    {
        const int32_t texIdx = runtime.ResolveOrLoadTexture(instance, assets, def.textureName);
        if (texIdx >= 0 && static_cast<size_t>(texIdx) < runtime.textureMaterials.size())
        {
            mat = runtime.textureMaterials[static_cast<size_t>(texIdx)];
        }
    }

    outInfo = {};
    outInfo.uniqueID = StableEditorEmitterId(def, index, usedIds);
    outInfo.spawnRate = def.spawnRate;
    outInfo.burst = BuildEditorBurstQuakeUnits(def, mat);
    if (outInfo.burst.cluster == 0u)
    {
        uint32_t cluster = ResolveEditorLightCluster(runtime.scene, def.origin);
        outInfo.burst.cluster = cluster == QR_CLUSTER_NONE ? 0u : cluster;
    }
    if (def.preset == EditorParticlePreset::AcidSplash)
    {
        auto linearize = [](float c) { return std::pow(std::clamp(c, 0.0f, 1.0f), 2.2f); };
        outInfo.burst.colorStart.data[0] = runtime.settings.acidColor[0];
        outInfo.burst.colorStart.data[1] = runtime.settings.acidColor[1];
        outInfo.burst.colorStart.data[2] = runtime.settings.acidColor[2];
        outInfo.burst.colorEnd.data[0] = runtime.settings.acidColor[0] * 0.65f;
        outInfo.burst.colorEnd.data[1] = runtime.settings.acidColor[1] * 0.65f;
        outInfo.burst.colorEnd.data[2] = runtime.settings.acidColor[2] * 0.65f;
        outInfo.burst.stain.color.data[0] = linearize(runtime.settings.acidColor[0]) * 0.14f;
        outInfo.burst.stain.color.data[1] = linearize(runtime.settings.acidColor[1]) * 0.28f;
        outInfo.burst.stain.color.data[2] = linearize(runtime.settings.acidColor[2]) * 0.18f;
    }
    outInfo.lightStyleIndex = ResolveEditorEmitterLightStyle(def, runtime.scene, runtime.customLights);
    outInfo.lightStyleMode = def.lightStyleMode;
    outInfo.lightStyleThreshold = std::max(0.0f, def.lightStyleThreshold);
    outInfo.lightStyleCooldown = std::max(0.0f, def.lightStyleCooldown);
    EditorMetersParticleEmitter(outInfo);
    return true;
}

QrMaterial ResolvePresetMaterial(EditorSceneRuntime &runtime, QrInstance instance,
                                 EditorAssetSource &assets, const EditorParticleEmitterDef &def);

bool BuildGameplayEmitterInfo(const GameplayEmitter &emitter, EditorSceneRuntime &runtime,
                              QrInstance instance, EditorAssetSource &assets,
                              QrParticleEmitterInfo &outInfo)
{
    if (emitter.exhausted || emitter.def.spawnRate <= 0.0f)
    {
        return false;
    }
    EditorParticleEmitterDef def = emitter.def;
    def.cluster = ResolveCluster(runtime, def.origin);
    outInfo = {};
    outInfo.spawnRate = def.spawnRate;
    const QrMaterial mat = ResolvePresetMaterial(runtime, instance, assets, def);
    outInfo.burst = BuildEditorBurstQuakeUnits(def, mat);
    outInfo.burst.cluster = def.cluster;
    QrayGameplayFx_ResetGameplayEmitterLightStyle(outInfo);
    EditorMetersParticleEmitter(outInfo);
    return true;
}

bool IsSmokeSnapshotModel(const idRenderModel *model)
{
    if (!model)
    {
        return false;
    }
    const char *name = model->Name();
    return name && std::strstr(name, "_SmokeParticle_Snapshot_") != nullptr;
}

bool EntityTouchesConnectedAreaForFx(const struct viewDef_s *vd,
                                     const idRenderEntityLocal *entDef)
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

struct QueuedBurst
{
    EditorParticleEmitterDef def;
    QrMaterial material = QR_NO_MATERIAL;
};
std::deque<QueuedBurst> g_pendingBursts;
std::deque<QrParticleBurstInfo> g_pendingRawBursts;

QrMaterial ResolvePresetMaterial(EditorSceneRuntime &runtime, QrInstance instance,
                                 EditorAssetSource &assets, const EditorParticleEmitterDef &def)
{
    if (def.textureName.empty() || instance == nullptr)
    {
        return QR_NO_MATERIAL;
    }
    const int32_t existingIdx = runtime.TextureIndexByName(def.textureName);
    int32_t texIdx = -1;
    if (existingIdx < 0)
    {
        if (!QrayDynamics_CanBuildDynamicMaterial())
        {
            return QR_NO_MATERIAL;
        }
        const auto tResolve0 = std::chrono::steady_clock::now();
        texIdx = runtime.ResolveOrLoadTexture(instance, assets, def.textureName);
        const auto tResolve1 = std::chrono::steady_clock::now();
        QrayDynamics_RecordDynamicMaterialBuild(
            std::chrono::duration<double, std::milli>(tResolve1 - tResolve0).count());
    }
    else
    {
        texIdx = runtime.ResolveOrLoadTexture(instance, assets, def.textureName);
    }
    if (texIdx >= 0 && static_cast<size_t>(texIdx) < runtime.textureMaterials.size())
    {
        return runtime.textureMaterials[static_cast<size_t>(texIdx)];
    }
    return QR_NO_MATERIAL;
}

void QueueBurstDef(EditorParticleEmitterDef def, QrMaterial material = QR_NO_MATERIAL)
{
    if (g_pendingBursts.size() >= 512u)
    {
        g_pendingBursts.pop_front();
    }
    g_pendingBursts.push_back({ std::move(def), material });
}

bool ShouldSpawnBurstOnce(const std::string &key)
{
    auto it = g_spriteBurstSeen.find(key);
    if (it != g_spriteBurstSeen.end() && it->second + 1 == g_frameSerial)
    {
        it->second = g_frameSerial;
        return false;
    }
    g_spriteBurstSeen[key] = g_frameSerial;
    return true;
}

void UpsertEmitter(uint64_t id, const std::string &sourceKey, const EditorParticleEmitterDef &def,
                   float ttl)
{
    if (g_emitters.size() >= 1024u && g_emitters.find(id) == g_emitters.end())
    {
        return;
    }
    GameplayEmitter &emitter = g_emitters[id];
    const bool isNew = emitter.sourceKey.empty();
    emitter.sourceKey = sourceKey;
    emitter.def = def;
    emitter.persistent = false;
    if (isNew)
    {
        emitter.ttl = ttl;
        emitter.durationRemaining = -1.0f;
        emitter.exhausted = false;
    }
    else if (ttl > emitter.ttl)
    {
        emitter.ttl = ttl;
    }
}

const idDeclParticle *FindParticleDecl(const char *declName)
{
    if (!declName || !*declName || !declManager)
    {
        return nullptr;
    }
    std::string key(declName);
    auto it = g_declCache.find(key);
    if (it != g_declCache.end())
    {
        return it->second;
    }
    const idDeclParticle *decl =
        static_cast<const idDeclParticle *>(declManager->FindType(DECL_PARTICLE, declName, false));
    if (decl != nullptr)
    {
        g_declCache.emplace(std::move(key), decl);
    }
    return decl;
}

void QueueRawBurstLocked(const QrParticleBurstInfo &burst);
void BuildBloodBursts(const float originQu[3], const float dirOrNull[3],
                      const float surfNormalOrNull[3], int count, bool inLiquid,
                      bool allowScreenBlood, QrParticleBurstInfo &outPrimary,
                      QrParticleBurstInfo &outFine);

void ProcessGameplayEvent(EditorSceneRuntime &runtime, QrInstance instance,
                          EditorAssetSource &assets, const GameplayEvent &ev)
{
    const std::string asset = ev.assetName;
    std::vector<ResolvedPreset> resolvedList;
    ResolveEvents(runtime, ev.eventName, asset, ev.targetEntity, ev.targetClass, resolvedList);
    if (ev.eventName == "damage.blood")
    {
        bool useDualLayerLiquid = resolvedList.empty();
        if (!resolvedList.empty() && resolvedList[0].binding != nullptr)
        {
            const EditorEffectBindingDef *b = resolvedList[0].binding;
            const EditorEffectBindingDef *base =
                g_defaultBindings.empty() ? nullptr : g_defaultBindings.data();
            useDualLayerLiquid =
                base != nullptr && b >= base && b < base + g_defaultBindings.size();
        }
        if (useDualLayerLiquid)
        {
            const int bloodCount =
                std::clamp(static_cast<int>(std::lround(14.0f * std::max(0.25f, ev.scale))), 1, 48);
            const bool inLiquid = QrayPhysics_IsPointInLiquid(ev.origin);
            QrParticleBurstInfo primary{};
            QrParticleBurstInfo fine{};
            BuildBloodBursts(ev.origin, ev.forward, nullptr, bloodCount, inLiquid, true, primary, fine);
            QueueRawBurstLocked(primary);
            QueueRawBurstLocked(fine);
            return;
        }
    }
    for (const ResolvedPreset &resolved : resolvedList)
    {
        if (!resolved.emitter)
        {
            continue;
        }
        if (ev.continuous)
        {
            EditorParticleEmitterDef def = *resolved.emitter;
            ScaleDef(def, resolved.scale * ev.scale);
            float o[3] = { ev.origin[0] + resolved.offset[0], ev.origin[1] + resolved.offset[1],
                           ev.origin[2] + resolved.offset[2] };
            if (resolved.fromMarker)
            {
                SetPoseFromStoredDirection(def, resolved.markerOrigin, resolved.markerDirection);
            }
            else
            {
                SetPose(def, o, ev.forward, ev.up);
            }
            if (def.spawnRate <= 0.0f)
            {
                const float life = std::max(0.25f, def.lifetimeMax);
                def.spawnRate = std::clamp(static_cast<float>(std::max(1u, def.burstCount)) / life,
                                           1.0f, 30.0f);
            }
            std::string sourceKey = ev.eventName + ":" + asset + ":" + ev.targetEntity + ":" +
                                    ev.targetClass;
            uint64_t id = 0;
            constexpr float kReuseRadiusUnits = 24.0f;
            const float radiusSq = kReuseRadiusUnits * kReuseRadiusUnits;
            for (const auto &kv : g_emitters)
            {
                if (kv.second.sourceKey != sourceKey)
                {
                    continue;
                }
                const float dx = kv.second.def.origin[0] - def.origin[0];
                const float dy = kv.second.def.origin[1] - def.origin[1];
                const float dz = kv.second.def.origin[2] - def.origin[2];
                if (dx * dx + dy * dy + dz * dz <= radiusSq)
                {
                    id = kv.first;
                    break;
                }
            }
            if (id == 0)
            {
                id = GameplayEmitterKey(Fnv1a64(sourceKey + ":" + std::to_string(ev.startTime) + ":" +
                                                 std::to_string(static_cast<int>(def.origin[0])) + ":" +
                                                 std::to_string(static_cast<int>(def.origin[1])) + ":" +
                                                 std::to_string(static_cast<int>(def.origin[2]))));
            }
            UpsertEmitter(id, sourceKey, def, kGameplayEmitterTtlSeconds);
            continue;
        }
        if (resolved.fromMarker)
        {
            EditorParticleEmitterDef def = *resolved.emitter;
            ScaleDef(def, resolved.scale * ev.scale);
            SetPoseFromStoredDirection(def, resolved.markerOrigin, resolved.markerDirection);
            def.spawnRate = 0.0f;
            def.burstCount = std::clamp(def.burstCount, 1u, 64u);
            QueueBurstDef(std::move(def), ResolvePresetMaterial(runtime, instance, assets, *resolved.emitter));
            continue;
        }
        EditorParticleEmitterDef def = *resolved.emitter;
        ScaleDef(def, resolved.scale * ev.scale);
        const float o[3] = { ev.origin[0] + resolved.offset[0], ev.origin[1] + resolved.offset[1],
                             ev.origin[2] + resolved.offset[2] };
        SetPose(def, o, ev.forward, ev.up);
        def.spawnRate = 0.0f;
        def.burstCount = std::clamp(def.burstCount, 1u, 64u);
        QueueBurstDef(std::move(def), ResolvePresetMaterial(runtime, instance, assets, *resolved.emitter));
    }
}

void TransformLocalDirection(const idMat3 &axis, const float local[3], float out[3])
{
    float lx = local[0], ly = local[1], lz = local[2];
    const float lenSq = lx * lx + ly * ly + lz * lz;
    if (!std::isfinite(lenSq) || lenSq < 1e-8f)
    {
        lx = 1.0f;
        ly = 0.0f;
        lz = 0.0f;
    }
    out[0] = axis[0].x * lx + axis[1].x * ly + axis[2].x * lz;
    out[1] = axis[0].y * lx + axis[1].y * ly + axis[2].y * lz;
    out[2] = axis[0].z * lx + axis[1].z * ly + axis[2].z * lz;
}

void UpdateParticleModelEmitters(const struct viewDef_s *vd, EditorSceneRuntime &runtime,
                                 QrInstance instance, EditorAssetSource &assets)
{
    if (!vd || !vd->renderWorld)
    {
        return;
    }
    const float viewTimeSec = static_cast<float>(vd->renderView.time) * 0.001f;
    const idVec3 &camOrg = vd->renderView.vieworg;
    const float cullDist = std::max(0.0f, r_qrayEffectCullDist.GetFloat());
    constexpr float kMaxPrtVolumetricDistSq = 800.0f * 800.0f;
    idRenderWorldLocal *world = vd->renderWorld;
    for (int i = 0; i < world->entityDefs.Num(); ++i)
    {
        const idRenderEntityLocal *ent = world->entityDefs[i];
        if (!ent || !ent->parms.hModel ||
            ent->parms.hModel->IsDynamicModel() != DM_CONTINUOUS)
        {
            continue;
        }
        if ((ent->parms.origin - camOrg).LengthSqr() > kMaxPrtVolumetricDistSq)
        {
            continue;
        }
        if (!ModelIsPrt(ent->parms.hModel))
        {
            continue;
        }
        const float stopTime = ent->parms.shaderParms[SHADERPARM_PARTICLE_STOPTIME];
        if (stopTime > 0.0f && viewTimeSec >= stopTime - 0.001f)
        {
            continue;
        }

        auto cacheIt = g_particleModelCache.find(ent->parms.hModel);
        if (cacheIt == g_particleModelCache.end())
        {
            const auto *prt = static_cast<const idRenderModelPrt *>(ent->parms.hModel);
            ParticleModelInfo info{};
            const idDeclParticle *decl = prt ? prt->GetParticleSystem() : nullptr;
            if (decl && decl->GetName())
            {
                info.valid = true;
                for (int stageIdx = 0; stageIdx < decl->stages.Num(); ++stageIdx)
                {
                    const idParticleStage *stage = decl->stages[stageIdx];
                    if (stage && stage->cycles <= 0.0f)
                    {
                        info.looping = true;
                        break;
                    }
                }
                info.asset = CombinedModelAssetName(prt);
                ResolvedPreset resolved;
                if (ResolveEvent(runtime, "entity.particle_model", info.asset, "", "", resolved) &&
                    resolved.emitter)
                {
                    info.hasEmitter = true;
                    info.preset = resolved;
                }
                info.resolved = true;
            }
            cacheIt = g_particleModelCache.emplace(ent->parms.hModel, std::move(info)).first;
        }
        const ParticleModelInfo &info = cacheIt->second;
        if (!info.valid || !info.hasEmitter)
        {
            continue;
        }

        const auto markCulledPersistentSeen = [&]() {
            if (!info.looping)
            {
                return;
            }
            const uint64_t id = GameplayEmitterKey(Fnv1a64(std::string("pm:") +
                                                           std::to_string(ent->index)));
            auto it = g_emitters.find(id);
            if (it != g_emitters.end())
            {
                it->second.seenThisFrame = true;
            }
        };

        if (!EntityTouchesConnectedAreaForFx(vd, ent))
        {
            markCulledPersistentSeen();
            continue;
        }
        if (cullDist > 0.0f)
        {
            const bool hasBounds = !ent->referenceBounds.IsCleared();
            const idVec3 worldCenter = hasBounds
                ? (ent->parms.origin + ent->parms.axis * ent->referenceBounds.GetCenter())
                : ent->parms.origin;
            const float sx = ent->parms.axis[0].Length();
            const float sy = ent->parms.axis[1].Length();
            const float sz = ent->parms.axis[2].Length();
            const float maxScale = std::max(1.0f, std::max(sx, std::max(sy, sz)));
            const float radius = hasBounds
                ? std::max(0.0f, ent->referenceBounds.GetRadius() * maxScale)
                : 32.0f;
            const float dist = (worldCenter - camOrg).Length();
            if (ShouldCullD3Distance(dist, radius, cullDist))
            {
                markCulledPersistentSeen();
                continue;
            }
        }

        const ResolvedPreset &resolved = info.preset;
        const idVec3 &up = ent->parms.axis[2];
        const float origin[3] = { ent->parms.origin.x, ent->parms.origin.y, ent->parms.origin.z };
        const float upf[3] = { up.x, up.y, up.z };
        if (info.looping)
        {
            EditorParticleEmitterDef def = *resolved.emitter;
            ScaleDef(def, resolved.scale);
            float localDir[3] = { def.direction[0], def.direction[1], def.direction[2] };
            float worldDir[3];
            TransformLocalDirection(ent->parms.axis, localDir, worldDir);
            SetPose(def, origin, worldDir, upf);
            if (def.spawnRate <= 0.0f)
            {
                const float life = std::max(0.25f, def.lifetimeMax);
                def.spawnRate = std::clamp(static_cast<float>(std::max(1u, def.burstCount)) / life,
                                           1.0f, 30.0f);
            }
            const uint64_t id = GameplayEmitterKey(Fnv1a64(std::string("pm:") +
                                                           std::to_string(ent->index)));
            auto it = g_emitters.find(id);
            if (it == g_emitters.end())
            {
                if (g_emitters.size() >= 1024u)
                {
                    continue;
                }
                GameplayEmitter &em = g_emitters[id];
                em.sourceKey = "pm:" + std::to_string(ent->index);
                em.def = def;
                em.persistent = true;
                em.ttl = 1.0f;
                em.seenThisFrame = true;
                em.durationRemaining = -1.0f;
            }
            else
            {
                it->second.def = def;
                it->second.seenThisFrame = true;
                it->second.persistent = true;
            }
        }
        else
        {
            const std::string key = "pm:" + std::to_string(ent->index) + ":" + info.asset;
            if (ShouldSpawnBurstOnce(key))
            {
                EditorParticleEmitterDef def = *resolved.emitter;
                ScaleDef(def, resolved.scale);
                float localDir[3] = { def.direction[0], def.direction[1], def.direction[2] };
                float worldDir[3];
                TransformLocalDirection(ent->parms.axis, localDir, worldDir);
                SetPose(def, origin, worldDir, upf);
                def.spawnRate = 0.0f;
                def.burstCount = std::clamp(def.burstCount, 1u, 64u);
                QueueBurstDef(std::move(def),
                              ResolvePresetMaterial(runtime, instance, assets, *resolved.emitter));
            }
        }
    }
}

void UpdateSpriteEntityEmitters(const struct viewDef_s *vd, EditorSceneRuntime &runtime,
                                QrInstance instance, EditorAssetSource &assets)
{
    if (!vd)
    {
        return;
    }
    for (int i = 0; i < vd->numDrawSurfs; ++i)
    {
        const drawSurf_t *ds = vd->drawSurfs[i];
        if (!ds || !ds->material || !ds->space || !ds->space->entityDef)
        {
            continue;
        }
        const idRenderModel *model = ds->space->entityDef->parms.hModel;
        if (!model || IsSmokeSnapshotModel(model) || ModelIsPrt(model) ||
            model->IsStaticWorldModel())
        {
            continue;
        }
        if (!QrayGameplayFx_IsEffectParticleDrawSurf(ds))
        {
            continue;
        }
        const idMaterial *mat = ds->material;
        if (!mat->IsDrawn() || mat->GetSort() == static_cast<float>(SS_DECAL) ||
            mat->GetSort() == static_cast<float>(SS_SUBVIEW) || mat->HasGui() ||
            mat->IsFogLight() || mat->IsBlendLight() || mat->Deform() == DFRM_EYEBALL)
        {
            continue;
        }
        const SpriteEntityKey cacheKey{ model, mat };
        auto cacheIt = g_spriteEntityCache.find(cacheKey);
        if (cacheIt == g_spriteEntityCache.end())
        {
            SpriteEntityInfo info{};
            info.normName = ToLower(mat->GetName() ? mat->GetName() : "");
            if (info.normName.rfind("gui/", 0) != 0 && info.normName.rfind("guis/", 0) != 0)
            {
                info.asset = info.normName + " " + (model->Name() ? model->Name() : "");
                ResolvedPreset resolved;
                if (ResolveEvent(runtime, "entity.sprite", info.asset, "", "", resolved) &&
                    resolved.emitter)
                {
                    info.preset = resolved;
                    info.rejected = false;
                }
            }
            cacheIt = g_spriteEntityCache.emplace(cacheKey, std::move(info)).first;
        }
        if (cacheIt->second.rejected)
        {
            continue;
        }
        const SpriteEntityInfo &info = cacheIt->second;
        const ResolvedPreset &resolved = info.preset;
        const idVec3 &up = ds->space->entityDef->parms.axis[2];
        const float origin[3] = { ds->space->entityDef->parms.origin.x,
                                  ds->space->entityDef->parms.origin.y,
                                  ds->space->entityDef->parms.origin.z };
        const float upf[3] = { up.x, up.y, up.z };
        const std::string baseKey = std::to_string(ds->space->entityDef->index) + ":" + info.normName;
        float localDir[3] = { resolved.emitter->direction[0], resolved.emitter->direction[1],
                              resolved.emitter->direction[2] };
        float worldDir[3];
        TransformLocalDirection(ds->space->entityDef->parms.axis, localDir, worldDir);
        if (resolved.emitter->spawnRate > 0.0f)
        {
            EditorParticleEmitterDef def = *resolved.emitter;
            ScaleDef(def, resolved.scale);
            SetPose(def, origin, worldDir, upf);
            const uint64_t id = GameplayEmitterKey(Fnv1a64("sprite:" + baseKey));
            UpsertEmitter(id, "sprite:" + baseKey, def, kSpriteEntityTtlSeconds);
        }
        else
        {
            const std::string seenKey = "spriteburst:" + baseKey;
            if (ShouldSpawnBurstOnce(seenKey))
            {
                EditorParticleEmitterDef def = *resolved.emitter;
                ScaleDef(def, resolved.scale);
                SetPose(def, origin, worldDir, upf);
                def.spawnRate = 0.0f;
                def.burstCount = std::clamp(def.burstCount, 1u, 64u);
                QueueBurstDef(std::move(def),
                              ResolvePresetMaterial(runtime, instance, assets, *resolved.emitter));
            }
        }
    }
}

QrVectorField ResolveGameplayVectorFieldHandle(QrInstance instance, EditorAssetSource &assets,
                                               const EditorVectorFieldDef &vf,
                                               std::unordered_map<std::string, QrVectorField> &cache)
{
    if (vf.fgaPath.empty())
    {
        return QR_EMPTY_VECTOR_FIELD;
    }
    const auto cachedIt = cache.find(vf.fgaPath);
    if (cachedIt != cache.end())
    {
        return cachedIt->second;
    }
    EditorFgaGrid grid;
    std::string error;
    if (!LoadEditorFgaFile(vf.fgaPath, &assets, grid, error))
    {
        return QR_EMPTY_VECTOR_FIELD;
    }
    EditorMetersFgaVectors(grid.vectorsXYZ);
    const QrVectorFieldCreateInfo ci = {
        grid.width,
        grid.height,
        grid.depth,
        grid.vectorsXYZ.data(),
    };
    QrVectorField handle = QR_EMPTY_VECTOR_FIELD;
    if (qrCreateVectorField(instance, &ci, &handle) != QR_SUCCESS ||
        handle == QR_EMPTY_VECTOR_FIELD)
    {
        return QR_EMPTY_VECTOR_FIELD;
    }
    cache[vf.fgaPath] = handle;
    return handle;
}

uint64_t HashVectorFieldVolumes(const std::vector<QrVectorFieldVolume> &volumes)
{
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](const void *data, size_t bytes) {
        const auto *p = static_cast<const unsigned char *>(data);
        for (size_t i = 0; i < bytes; ++i)
        {
            h ^= static_cast<uint64_t>(p[i]);
            h *= 1099511628211ULL;
        }
    };
    const uint64_t count = static_cast<uint64_t>(volumes.size());
    mix(&count, sizeof(count));
    for (const QrVectorFieldVolume &v : volumes)
    {
        mix(&v.field, sizeof(v.field));
        mix(&v.kind, sizeof(v.kind));
        mix(v.worldFromLocal.matrix, sizeof(v.worldFromLocal.matrix));
        mix(&v.intensity, sizeof(v.intensity));
        mix(&v.maxSpeed, sizeof(v.maxSpeed));
        mix(&v.tightness, sizeof(v.tightness));
        mix(&v.edgeFalloff, sizeof(v.edgeFalloff));
        mix(&v.curlFrequency, sizeof(v.curlFrequency));
        mix(&v.curlScrollSpeed, sizeof(v.curlScrollSpeed));
        mix(v.axis.data, sizeof(v.axis.data));
    }
    return h;
}

void UploadMergedVectorFieldVolumes(QrInstance instance, EditorSceneRuntime &runtime,
                                    EditorAssetSource &assets,
                                    const std::vector<QrVectorFieldVolume> &fxVolumes)
{
    std::vector<QrVectorFieldVolume> gpuVolumes;
    gpuVolumes.reserve(std::min<size_t>(runtime.vectorFields.size() + fxVolumes.size(),
                                        QR_MAX_VECTOR_FIELD_VOLUMES));
    for (const EditorVectorFieldDef &vf : runtime.vectorFields)
    {
        if (!vf.enabled || gpuVolumes.size() >= QR_MAX_VECTOR_FIELD_VOLUMES)
        {
            continue;
        }
        QrVectorField handle = QR_EMPTY_VECTOR_FIELD;
        if (vf.kind == QR_VECTOR_FIELD_KIND_LUT_3D)
        {
            handle = ResolveGameplayVectorFieldHandle(instance, assets, vf,
                                                      runtime.vectorFieldCache);
            if (handle == QR_EMPTY_VECTOR_FIELD)
            {
                continue;
            }
        }
        QrVectorFieldVolume vol = BuildEditorVectorFieldVolumeQuakeUnits(vf, handle);
        EditorMetersVectorFieldVolume(vol);
        gpuVolumes.push_back(vol);
    }
    for (const QrVectorFieldVolume &vol : fxVolumes)
    {
        if (gpuVolumes.size() >= QR_MAX_VECTOR_FIELD_VOLUMES)
        {
            break;
        }
        gpuVolumes.push_back(vol);
    }
    qrSetVectorFieldVolumes(instance, static_cast<uint32_t>(gpuVolumes.size()),
                            gpuVolumes.empty() ? nullptr : gpuVolumes.data());
}

} // namespace

bool QrayGameplayFx_IsEffectParticleDrawSurf(const struct drawSurf_s *ds)
{
    if (!ds || !ds->space || !ds->space->entityDef)
    {
        return false;
    }
    const idRenderModel *model = ds->space->entityDef->parms.hModel;
    if (IsSmokeSnapshotModel(model) || ModelIsPrt(model))
    {
        return true;
    }
    if (ds->particle_radius >= 0.0f)
    {
        return true;
    }
    if (ds->material)
    {
        const deform_t deform = ds->material->Deform();
        if (deform == DFRM_SPRITE || deform == DFRM_TUBE || deform == DFRM_FLARE ||
            deform == DFRM_PARTICLE || deform == DFRM_PARTICLE2)
        {
            return true;
        }
    }
    return false;
}

struct ReplacedBindingPairKey
{
    const idMaterial *mat = nullptr;
    const idRenderModel *model = nullptr;

    bool operator==(const ReplacedBindingPairKey &o) const
    {
        return mat == o.mat && model == o.model;
    }
};

struct ReplacedBindingPairKeyHash
{
    size_t operator()(const ReplacedBindingPairKey &k) const noexcept
    {
        return std::hash<const void *>{}(k.mat) ^
               (std::hash<const void *>{}(k.model) * 0x9e3779b9u);
    }
};

uint64_t g_replacedCacheGen = 0ull;
uint64_t g_configGeneration = 1ull;
// 0 = not a prt model, 1 = prt model (no binding), 2 = prt model (replaced by binding)
std::unordered_map<const idRenderModel *, uint8_t> g_prtReplacedCache;
std::unordered_map<ReplacedBindingPairKey, bool, ReplacedBindingPairKeyHash> g_spriteReplacedCache;

void SyncReplacedCachesLocked()
{
    if (g_replacedCacheGen != g_configGeneration)
    {
        g_prtReplacedCache.clear();
        g_spriteReplacedCache.clear();
        g_replacedCacheGen = g_configGeneration;
    }
}

bool QrayGameplayFx_IsReplacedDrawSurf(const struct drawSurf_s *ds, const char *normMatName)
{
    if (!ds || !ds->material || !ds->space || !ds->space->entityDef)
    {
        return false;
    }
    const idMaterial *mat = ds->material;
    const idRenderEntityLocal *ent = ds->space->entityDef;
    const idRenderModel *model = ent->parms.hModel;
    if (IsSmokeSnapshotModel(model))
    {
        return true;
    }
    const SpriteEntityKey cacheKey{ model, mat };
    if (const auto it = g_replacedDrawSurfCache.find(cacheKey);
        it != g_replacedDrawSurfCache.end())
    {
        return it->second;
    }
    bool replaced = false;
    if (ModelIsPrt(model))
    {
        const std::string asset = CombinedModelAssetName(model);
        std::lock_guard<std::mutex> lock(g_mutex);
        replaced = HasAnyBinding("entity.particle_model", asset);
    }
    else if (!(mat->GetSort() == static_cast<float>(SS_DECAL) || mat->HasGui() ||
               !QrayGameplayFx_IsEffectParticleDrawSurf(ds)))
    {
        std::string matName = normMatName && *normMatName
                                  ? ToLower(normMatName)
                                  : ToLower(mat->GetName() ? mat->GetName() : "");
        const std::string asset = matName + " " + (model && model->Name() ? model->Name() : "");
        std::lock_guard<std::mutex> lock(g_mutex);
        replaced = HasAnyBinding("entity.sprite", asset);
    }
    g_replacedDrawSurfCache.emplace(cacheKey, replaced);
    return replaced;
}

void QrayGameplayFx_ReloadConfig(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_configLoaded = false;
    g_loadedLevelKey.clear();
    g_modelIsPrtCache.clear();
    g_particleModelCache.clear();
    g_spriteEntityCache.clear();
    g_replacedDrawSurfCache.clear();
}

void QrayGameplayFx_Reset(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    ++g_configGeneration;
    g_pendingEvents.clear();
    g_pendingBursts.clear();
    g_pendingRawBursts.clear();
    g_emitters.clear();
    g_spriteBurstSeen.clear();
    g_declCache.clear();
    g_modelIsPrtCache.clear();
    g_particleModelCache.clear();
    g_spriteEntityCache.clear();
    g_replacedDrawSurfCache.clear();
    g_presets.clear();
    g_presetIndex.clear();
    g_yamlBindings.clear();
    g_defaultBindings.clear();
    g_levelBindings.clear();
    g_configLoaded = false;
    g_loadedLevelKey.clear();
    g_vectorFieldsUploaded = false;
    g_lastFxVectorFieldHash = 0;
    g_lastFxVectorFieldCount = 0;
    g_frameSerial = 1;
}

void QrayGameplayFx_Event(const char *eventName, const char *assetName,
                          const char *targetEntity, const char *targetClass,
                          const float origin[3], const float forward[3], const float up[3],
                          float scale)
{
    if (!eventName || !*eventName || !origin || !forward || !up || !std::isfinite(scale) ||
        scale <= 0.0f)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_pendingEvents.size() >= 2048u)
    {
        g_pendingEvents.pop_front();
    }
    GameplayEvent ev;
    ev.eventName = eventName;
    ev.assetName = assetName ? assetName : "";
    ev.targetEntity = targetEntity ? targetEntity : "";
    ev.targetClass = targetClass ? targetClass : "";
    std::copy_n(origin, 3, ev.origin);
    std::copy_n(forward, 3, ev.forward);
    std::copy_n(up, 3, ev.up);
    ev.scale = scale;
    ev.oneShot = true;
    ev.continuous = false;
    g_pendingEvents.push_back(std::move(ev));
}

void QrayGameplayFx_EmitParticleDecl(const char *declName, int startTime,
                                     const char *targetEntity, const char *targetClass,
                                     const float origin[3], const float forward[3],
                                     const float up[3], bool oneShot, float scale)
{
    if (!declName || !*declName || !origin || !forward || !up || !std::isfinite(scale) ||
        scale <= 0.0f)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!FindParticleDecl(declName))
    {
        return;
    }
    if (g_pendingEvents.size() >= 2048u)
    {
        g_pendingEvents.pop_front();
    }
    GameplayEvent ev;
    ev.eventName = oneShot ? "particle.oneshot" : "particle.continuous";
    ev.assetName = declName;
    ev.targetEntity = targetEntity ? targetEntity : "";
    ev.targetClass = targetClass ? targetClass : "";
    std::copy_n(origin, 3, ev.origin);
    std::copy_n(forward, 3, ev.forward);
    std::copy_n(up, 3, ev.up);
    ev.scale = scale;
    ev.oneShot = oneShot;
    ev.continuous = !oneShot;
    ev.startTime = startTime;
    g_pendingEvents.push_back(std::move(ev));
}

void QrayGameplayFx_UploadAndStep(QrInstance instance, EditorSceneRuntime &runtime,
                                  EditorAssetSource &assets, const struct viewDef_s *vd,
                                  float frameDt, float timeSeconds)
{
    if (instance == nullptr)
    {
        return;
    }
    const float dt = std::clamp(frameDt, 0.0f, 0.1f);
    (void)timeSeconds;

    runtime.SyncLevelEffectsRuntime();
    if (runtime.mediumVolumesDirty)
    {
        runtime.UploadMediumVolumes(instance, nullptr, nullptr);
    }

    std::deque<GameplayEvent> events;
    std::deque<QueuedBurst> bursts;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureConfigLoaded(runtime);
        events.swap(g_pendingEvents);
        ++g_frameSerial;
        if (g_frameSerial == 0)
        {
            g_frameSerial = 1;
        }
        for (auto &kv : g_emitters)
        {
            kv.second.seenThisFrame = false;
        }
        for (const GameplayEvent &ev : events)
        {
            ProcessGameplayEvent(runtime, instance, assets, ev);
        }
        UpdateParticleModelEmitters(vd, runtime, instance, assets);
        UpdateSpriteEntityEmitters(vd, runtime, instance, assets);
        for (auto it = g_spriteBurstSeen.begin(); it != g_spriteBurstSeen.end();)
        {
            if (it->second + 1 < g_frameSerial)
            {
                it = g_spriteBurstSeen.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (auto it = g_emitters.begin(); it != g_emitters.end();)
        {
            GameplayEmitter &emitter = it->second;
            bool erase = false;
            if (emitter.persistent)
            {
                if (!emitter.seenThisFrame)
                {
                    erase = true;
                }
            }
            else
            {
                emitter.ttl -= dt;
                if (emitter.ttl <= 0.0f)
                {
                    erase = true;
                }
            }
            if (!erase && !emitter.exhausted && emitter.durationRemaining > 0.0f)
            {
                emitter.durationRemaining -= dt;
                if (emitter.durationRemaining <= 0.0f)
                {
                    emitter.exhausted = true;
                }
            }
            if (erase)
            {
                it = g_emitters.erase(it);
            }
            else
            {
                ++it;
            }
        }
        bursts.swap(g_pendingBursts);
    }
    std::deque<QrParticleBurstInfo> rawBursts;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rawBursts.swap(g_pendingRawBursts);
    }

    // Editor emitters + gameplay emitters + authored level-FX GPU emitters are
    // merged into ONE qrUploadParticleEmitters call so nobody overwrites another.
    std::vector<QrParticleEmitterInfo> emitters;
    emitters.reserve(runtime.particleEmitters.size() + 128u + 32u);
    {
        std::unordered_set<uint64_t> usedEditorIds;
        for (size_t i = 0; i < runtime.particleEmitters.size() && emitters.size() < 96u; ++i)
        {
            QrParticleEmitterInfo info;
            if (BuildEditorEmitterInfo(runtime, instance, assets, i, usedEditorIds, info))
            {
                emitters.push_back(info);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto &kv : g_emitters)
        {
            if (emitters.size() >= 128u)
            {
                break;
            }
            QrParticleEmitterInfo info;
            if (BuildGameplayEmitterInfo(kv.second, runtime, instance, assets, info))
            {
                info.uniqueID = kv.first;
                emitters.push_back(info);
            }
        }
    }

    std::vector<QrParticleEmitterInfo> fxEmitters;
    std::vector<QrVectorFieldVolume> fxVolumes;
    runtime.levelEffectsRuntime.CollectGpu(fxEmitters, fxVolumes);
    for (const QrParticleEmitterInfo &e : fxEmitters)
    {
        if (emitters.size() >= 128u)
        {
            break;
        }
        emitters.push_back(e);
    }
    const std::vector<QrParticleBurstInfo> fxBursts = runtime.levelEffectsRuntime.TakeBursts();

    qrUploadParticleEmitters(instance, static_cast<uint32_t>(emitters.size()),
                             emitters.empty() ? nullptr : emitters.data());

    const uint64_t fxVolumesHash = HashVectorFieldVolumes(fxVolumes);
    if (runtime.particlesDirty || !g_vectorFieldsUploaded ||
        fxVolumesHash != g_lastFxVectorFieldHash ||
        fxVolumes.size() != g_lastFxVectorFieldCount)
    {
        UploadMergedVectorFieldVolumes(instance, runtime, assets, fxVolumes);
        runtime.particlesDirty = false;
        g_vectorFieldsUploaded = true;
        g_lastFxVectorFieldHash = fxVolumesHash;
        g_lastFxVectorFieldCount = fxVolumes.size();
    }

    for (QueuedBurst &qb : bursts)
    {
        EditorParticleEmitterDef def = qb.def;
        def.cluster = ResolveCluster(runtime, def.origin);
        QrParticleBurstInfo burst = BuildEditorBurstQuakeUnits(def, qb.material);
        burst.cluster = def.cluster;
        EditorMetersParticleBurst(burst);
        qrSpawnParticleBurst(instance, &burst);
    }
    for (const QrParticleBurstInfo &fxBurst : fxBursts)
    {
        qrSpawnParticleBurst(instance, &fxBurst);
    }
    for (QrParticleBurstInfo &rawBurst : rawBursts)
    {
        const float originQu[3] = { rawBurst.origin.data[0], rawBurst.origin.data[1],
                                    rawBurst.origin.data[2] };
        rawBurst.cluster = ResolveCluster(runtime, originQu);
        EditorMetersParticleBurst(rawBurst);
        qrSpawnParticleBurst(instance, &rawBurst);
    }
}

namespace
{

void NormalizeBloodVec3(const float in[3], float out[3], const float fallback[3])
{
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (!std::isfinite(lenSq) || lenSq < 1e-10f)
    {
        out[0] = fallback[0];
        out[1] = fallback[1];
        out[2] = fallback[2];
        return;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    out[0] = in[0] * inv;
    out[1] = in[1] * inv;
    out[2] = in[2] * inv;
}

void QueueRawBurstLocked(const QrParticleBurstInfo &burst)
{
    if (burst.count == 0u)
    {
        return;
    }
    if (g_pendingRawBursts.size() >= 1024u)
    {
        g_pendingRawBursts.pop_front();
    }
    g_pendingRawBursts.push_back(burst);
}

void ApplyBloodMediumResponse(QrParticleBurstInfo &b)
{
    b.mediumResponse.buoyancy = 1.95f;
    b.mediumResponse.dragScale = 2.0f;
    b.mediumResponse.quenchRate = 2.2f;
    b.mediumResponse.hazardDecayRate = 4.5f;
    b.mediumResponse.entrySpeedRetention = 0.14f;
    b.mediumResponse.turbulenceScale = 0.55f;
}

void ApplySubmergedBloodRule(QrParticleBurstInfo &b, bool inLiquid)
{
    if (!inLiquid)
    {
        return;
    }
    b.flags &= ~(QR_GPU_PARTICLE_FLAG_SHATTER_ON_COLLISION_BIT | QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT);
    b.speedMin *= 0.55f;
    b.speedMax *= 0.55f;
}

void BuildBloodBursts(const float originQu[3], const float dirOrNull[3],
                      const float surfNormalOrNull[3], int count, bool inLiquid,
                      bool allowScreenBlood, QrParticleBurstInfo &outPrimary,
                      QrParticleBurstInfo &outFine)
{
    std::memset(&outPrimary, 0, sizeof(outPrimary));
    std::memset(&outFine, 0, sizeof(outFine));

    static const float kWorldUp[3] = { 0.0f, 0.0f, 1.0f };
    float safeOrg[3] = { originQu[0], originQu[1], originQu[2] };
    float surfN[3] = { 0.0f, 0.0f, 1.0f };
    const bool hasSurfNormal =
        surfNormalOrNull != nullptr &&
        std::isfinite(surfNormalOrNull[0]) && std::isfinite(surfNormalOrNull[1]) &&
        std::isfinite(surfNormalOrNull[2]) &&
        (surfNormalOrNull[0] * surfNormalOrNull[0] + surfNormalOrNull[1] * surfNormalOrNull[1] +
         surfNormalOrNull[2] * surfNormalOrNull[2]) > 1e-8f;
    if (hasSurfNormal)
    {
        NormalizeBloodVec3(surfNormalOrNull, surfN, kWorldUp);
        safeOrg[0] += surfN[0] * 2.5f;
        safeOrg[1] += surfN[1] * 2.5f;
        safeOrg[2] += surfN[2] * 2.5f;
    }

    float sprayDir[3] = { surfN[0], surfN[1], surfN[2] };
    float cone = 0.78f;
    const bool hasDir =
        dirOrNull != nullptr &&
        std::isfinite(dirOrNull[0]) && std::isfinite(dirOrNull[1]) && std::isfinite(dirOrNull[2]) &&
        (dirOrNull[0] * dirOrNull[0] + dirOrNull[1] * dirOrNull[1] + dirOrNull[2] * dirOrNull[2]) > 1e-8f;
    if (hasDir)
    {
        float nd[3]{};
        NormalizeBloodVec3(dirOrNull, nd, kWorldUp);
        nd[2] += 0.12f;
        NormalizeBloodVec3(nd, sprayDir, kWorldUp);
        cone = 0.48f;
    }

    constexpr float kCountScale = 1.50f;
    const uint32_t screenBit = allowScreenBlood ? QR_GPU_PARTICLE_FLAG_SCREEN_BLOOD_BIT : 0u;
    const uint32_t commonFlags = QR_GPU_PARTICLE_FLAG_COLLIDE_WORLD_BIT |
                                 QR_GPU_PARTICLE_FLAG_AFFECTED_BY_MEDIA_BIT |
                                 QR_GPU_PARTICLE_FLAG_FLOAT_ON_SURFACE_BIT |
                                 QR_GPU_PARTICLE_FLAG_NO_FLOOR_REST_IN_LIQUID_BIT |
                                 screenBit;

    const int primaryBase = std::clamp(count * 2, 14, 96);
    outPrimary.origin = { { safeOrg[0], safeOrg[1], safeOrg[2] } };
    outPrimary.direction = { { sprayDir[0], sprayDir[1], sprayDir[2] } };
    outPrimary.coneHalfAngleRadians = cone;
    outPrimary.count = static_cast<uint32_t>(std::lround(static_cast<float>(primaryBase) * kCountScale));
    outPrimary.originJitterRadius = 2.2f;
    outPrimary.speedMin = 43.75f;
    outPrimary.speedMax = 143.75f;
    outPrimary.sizeStartMin = 0.90f;
    outPrimary.sizeStartMax = 1.475f;
    outPrimary.sizeEndScale = 0.90f;
    outPrimary.velocityStretch = 0.012f;
    outPrimary.lifetimeMin = 13.5f;
    outPrimary.lifetimeMax = 24.0f;
    outPrimary.gravityScale = 1.45f;
    outPrimary.drag = 1.05f;
    outPrimary.restitution = 0.04f;
    outPrimary.friction = 0.94f;
    outPrimary.colorStart = { { 0.072f, 0.0f, 0.0f, 1.0f } };
    outPrimary.colorEnd = { { 0.028f, 0.0f, 0.0f, 1.0f } };
    outPrimary.emission = 0.0f;
    outPrimary.material = QR_NO_MATERIAL;
    outPrimary.renderMode = QR_GPU_PARTICLE_RENDER_LIQUID;
    outPrimary.flags = commonFlags | QR_GPU_PARTICLE_FLAG_SHATTER_ON_COLLISION_BIT |
                       QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT;
    outPrimary.stain.kind = QR_SURFACE_STAIN_BLOOD;
    outPrimary.stain.radius = 6.8f;
    outPrimary.stain.opacity = 0.68f;
    outPrimary.stain.wetness = 0.92f;
    outPrimary.stain.heat = 0.0f;
    outPrimary.stain.color = { { 0.068f, 0.0f, 0.0f } };
    ApplyBloodMediumResponse(outPrimary);
    ApplySubmergedBloodRule(outPrimary, inLiquid);

    const int fineBase = std::clamp(count, 8, 48);
    outFine.origin = { { safeOrg[0], safeOrg[1], safeOrg[2] } };
    outFine.direction = { { sprayDir[0], sprayDir[1], sprayDir[2] } };
    outFine.coneHalfAngleRadians = cone + 0.16f;
    outFine.count = static_cast<uint32_t>(std::lround(static_cast<float>(fineBase) * kCountScale));
    outFine.originJitterRadius = 1.6f;
    outFine.speedMin = 68.75f;
    outFine.speedMax = 181.25f;
    outFine.sizeStartMin = 0.494f;
    outFine.sizeStartMax = 0.798f;
    outFine.sizeEndScale = 0.85f;
    outFine.velocityStretch = 0.014f;
    outFine.lifetimeMin = 9.0f;
    outFine.lifetimeMax = 16.5f;
    outFine.gravityScale = 1.40f;
    outFine.drag = 1.35f;
    outFine.restitution = 0.03f;
    outFine.friction = 0.95f;
    outFine.colorStart = { { 0.060f, 0.0f, 0.0f, 1.0f } };
    outFine.colorEnd = { { 0.024f, 0.0f, 0.0f, 1.0f } };
    outFine.emission = 0.0f;
    outFine.material = QR_NO_MATERIAL;
    outFine.renderMode = QR_GPU_PARTICLE_RENDER_LIQUID;
    outFine.flags = commonFlags | QR_GPU_PARTICLE_FLAG_KILL_ON_COLLISION_BIT |
                    QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT;
    outFine.stain.kind = QR_SURFACE_STAIN_BLOOD;
    outFine.stain.radius = 4.0f;
    outFine.stain.opacity = 0.50f;
    outFine.stain.wetness = 0.85f;
    outFine.stain.heat = 0.0f;
    outFine.stain.color = { { 0.068f, 0.0f, 0.0f } };
    ApplyBloodMediumResponse(outFine);
    ApplySubmergedBloodRule(outFine, inLiquid);
}

void BuildGibTrailBurst(const float posQu[3], const float dirOrNull[3], bool heavy,
                        bool inLiquid, QrParticleBurstInfo &outBurst)
{
    std::memset(&outBurst, 0, sizeof(outBurst));
    static const float kWorldUp[3] = { 0.0f, 0.0f, 1.0f };
    float dir[3] = { 0.0f, 0.0f, 1.0f };
    if (dirOrNull)
    {
        NormalizeBloodVec3(dirOrNull, dir, kWorldUp);
    }

    outBurst.origin = { { posQu[0], posQu[1], posQu[2] } };
    outBurst.direction = { { dir[0], dir[1], dir[2] } };
    outBurst.coneHalfAngleRadians = 0.72f;
    outBurst.count = heavy ? 9u : 5u;
    outBurst.originJitterRadius = heavy ? 2.2f : 1.6f;
    outBurst.speedMin = 18.0f;
    outBurst.speedMax = 68.0f;
    outBurst.sizeStartMin = 0.85f;
    outBurst.sizeStartMax = 1.40f;
    outBurst.sizeEndScale = 0.90f;
    outBurst.velocityStretch = 0.012f;
    outBurst.lifetimeMin = 12.0f;
    outBurst.lifetimeMax = 22.5f;
    outBurst.gravityScale = 1.45f;
    outBurst.drag = 0.95f;
    outBurst.restitution = 0.04f;
    outBurst.friction = 0.94f;
    outBurst.colorStart = { { 0.066f, 0.0f, 0.0f, 1.0f } };
    outBurst.colorEnd = { { 0.026f, 0.0f, 0.0f, 1.0f } };
    outBurst.emission = 0.0f;
    outBurst.material = QR_NO_MATERIAL;
    outBurst.renderMode = QR_GPU_PARTICLE_RENDER_LIQUID;
    outBurst.flags = QR_GPU_PARTICLE_FLAG_COLLIDE_WORLD_BIT |
                     QR_GPU_PARTICLE_FLAG_SHATTER_ON_COLLISION_BIT |
                     QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT |
                     QR_GPU_PARTICLE_FLAG_AFFECTED_BY_MEDIA_BIT |
                     QR_GPU_PARTICLE_FLAG_FLOAT_ON_SURFACE_BIT |
                     QR_GPU_PARTICLE_FLAG_NO_FLOOR_REST_IN_LIQUID_BIT;
    outBurst.stain.kind = QR_SURFACE_STAIN_BLOOD;
    outBurst.stain.radius = heavy ? 5.8f : 4.0f;
    outBurst.stain.opacity = heavy ? 0.64f : 0.50f;
    outBurst.stain.wetness = heavy ? 0.92f : 0.85f;
    outBurst.stain.heat = 0.0f;
    outBurst.stain.color = { { 0.068f, 0.0f, 0.0f } };
    ApplyBloodMediumResponse(outBurst);
    ApplySubmergedBloodRule(outBurst, inLiquid);
}

} // namespace

void QrayGameplayFx_SpawnBlood(const float originQu[3], const float dirOrNull[3],
                               const float surfNormalOrNull[3], int count, bool inLiquid,
                               bool allowScreenBlood)
{
    if (!originQu || !std::isfinite(originQu[0]) || !std::isfinite(originQu[1]) ||
        !std::isfinite(originQu[2]))
    {
        return;
    }
    QrParticleBurstInfo primary{};
    QrParticleBurstInfo fine{};
    BuildBloodBursts(originQu, dirOrNull, surfNormalOrNull, count, inLiquid, allowScreenBlood,
                     primary, fine);
    std::lock_guard<std::mutex> lock(g_mutex);
    QueueRawBurstLocked(primary);
    QueueRawBurstLocked(fine);
}

void QrayGameplayFx_SpawnGibTrail(const float prevPosQu[3], const float currPosQu[3], bool heavy,
                                  bool inLiquid)
{
    if (!prevPosQu || !currPosQu)
    {
        return;
    }
    const float dx = currPosQu[0] - prevPosQu[0];
    const float dy = currPosQu[1] - prevPosQu[1];
    const float dz = currPosQu[2] - prevPosQu[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distSq) || distSq < 2.25f)
    {
        return;
    }
    const float dist = std::sqrt(distSq);
    const float invDist = 1.0f / dist;
    const float dir[3] = { dx * invDist, dy * invDist, dz * invDist };
    const float step = heavy ? 8.0f : 14.0f;
    const int steps = std::clamp(static_cast<int>(dist / step) + 1, 1, 4);

    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < steps; ++i)
    {
        const float frac = (static_cast<float>(i) + 0.5f) / static_cast<float>(steps);
        const float pos[3] = {
            prevPosQu[0] + dx * frac,
            prevPosQu[1] + dy * frac,
            prevPosQu[2] + dz * frac,
        };
        QrParticleBurstInfo burst{};
        BuildGibTrailBurst(pos, dir, heavy, inLiquid, burst);
        QueueRawBurstLocked(burst);
    }
}

void QrayGameplayFx_SpawnBloodStream(const float originQu[3], const float dirQu[3], int count,
                                     float speedMinQu, float speedMaxQu, bool heavy, bool inLiquid)
{
    if (!originQu || !std::isfinite(originQu[0]) || !std::isfinite(originQu[1]) ||
        !std::isfinite(originQu[2]))
    {
        return;
    }
    static const float kDown[3] = { 0.0f, 0.0f, -1.0f };
    float dir[3] = { kDown[0], kDown[1], kDown[2] };
    if (dirQu)
    {
        NormalizeBloodVec3(dirQu, dir, kDown);
    }
    const int clampedCount = std::clamp(count, 1, 12);
    const float sMin = std::max(0.0f, std::isfinite(speedMinQu) ? speedMinQu : 18.0f);
    const float sMax = std::max(sMin, std::isfinite(speedMaxQu) ? speedMaxQu : sMin + 40.0f);

    QrParticleBurstInfo outBurst{};
    outBurst.origin = { { originQu[0], originQu[1], originQu[2] } };
    outBurst.direction = { { dir[0], dir[1], dir[2] } };
    outBurst.coneHalfAngleRadians = heavy ? 0.34f : 0.55f;
    outBurst.count = static_cast<uint32_t>(clampedCount);
    outBurst.originJitterRadius = heavy ? 1.4f : 1.0f;
    outBurst.speedMin = sMin;
    outBurst.speedMax = sMax;
    outBurst.sizeStartMin = heavy ? 0.70f : 0.42f;
    outBurst.sizeStartMax = heavy ? 1.25f : 0.72f;
    outBurst.sizeEndScale = 0.88f;
    outBurst.velocityStretch = 0.012f;
    outBurst.lifetimeMin = heavy ? 6.5f : 5.0f;
    outBurst.lifetimeMax = heavy ? 12.0f : 9.5f;
    outBurst.gravityScale = 1.55f;
    outBurst.drag = heavy ? 0.45f : 0.85f;
    outBurst.restitution = 0.04f;
    outBurst.friction = 0.94f;
    if (heavy)
    {
        outBurst.colorStart = { { 0.072f, 0.0f, 0.0f, 1.0f } };
        outBurst.colorEnd = { { 0.028f, 0.0f, 0.0f, 1.0f } };
    }
    else
    {
        outBurst.colorStart = { { 0.060f, 0.0f, 0.0f, 1.0f } };
        outBurst.colorEnd = { { 0.024f, 0.0f, 0.0f, 1.0f } };
    }
    outBurst.emission = 0.0f;
    outBurst.material = QR_NO_MATERIAL;
    outBurst.renderMode = QR_GPU_PARTICLE_RENDER_LIQUID;
    outBurst.flags = QR_GPU_PARTICLE_FLAG_COLLIDE_WORLD_BIT |
                     QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT |
                     QR_GPU_PARTICLE_FLAG_AFFECTED_BY_MEDIA_BIT |
                     QR_GPU_PARTICLE_FLAG_FLOAT_ON_SURFACE_BIT |
                     QR_GPU_PARTICLE_FLAG_NO_FLOOR_REST_IN_LIQUID_BIT |
                     (heavy ? QR_GPU_PARTICLE_FLAG_SHATTER_ON_COLLISION_BIT
                            : QR_GPU_PARTICLE_FLAG_KILL_ON_COLLISION_BIT);
    outBurst.stain.kind = QR_SURFACE_STAIN_BLOOD;
    outBurst.stain.radius = heavy ? 4.6f : 3.2f;
    outBurst.stain.opacity = heavy ? 0.62f : 0.45f;
    outBurst.stain.wetness = heavy ? 0.90f : 0.82f;
    outBurst.stain.heat = 0.0f;
    outBurst.stain.color = { { 0.068f, 0.0f, 0.0f } };
    ApplyBloodMediumResponse(outBurst);
    ApplySubmergedBloodRule(outBurst, inLiquid);

    std::lock_guard<std::mutex> lock(g_mutex);
    QueueRawBurstLocked(outBurst);
}
