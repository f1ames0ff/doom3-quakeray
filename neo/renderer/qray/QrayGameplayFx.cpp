#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/DeclManager.h"
#include "framework/DeclParticle.h"
#include "renderer/tr_local.h"
#include "renderer/Model_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/qray/QrayGameplayFx.h"
#include "renderer/qray/QrayGameplayFxInternal.h"

#include <EditorSpatial.h>
#include <EditorParticles.h>
#include <EditorSceneRuntime.h>
#include <Scene.h>
#include <qray/qray.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace
{

constexpr float kFallbackGravityUnitsPerSec2 = 9.81f * 40.0f;
constexpr float kGameplayEmitterTtlSeconds = 0.75f;
constexpr float kSpriteEntityTtlSeconds = 0.35f;
constexpr uint64_t kGameplayEmitterIdBase = 0x47504C5900000000ULL;

struct GameplayTemplate
{
    EditorParticleEmitterDef def;
    QrayGameplayFxCategory category = QRAY_GPFX_NONE;
    float scale = 1.0f;
};

struct GameplayEmitter
{
    QrayGameplayFxCategory category = QRAY_GPFX_NONE;
    std::string sourceKey;
    EditorParticleEmitterDef def;
    float ttl = kGameplayEmitterTtlSeconds;
    float durationRemaining = -1.0f;
    bool persistent = false;
    bool seenThisFrame = false;
    bool exhausted = false;
};

std::mutex g_mutex;
std::deque<GameplayTemplate> g_pendingBursts;
std::deque<QrParticleBurstInfo> g_pendingRawBursts;
std::unordered_map<uint64_t, GameplayEmitter> g_emitters;
std::unordered_map<std::string, const idDeclParticle *> g_declCache;
std::unordered_map<std::string, float> g_spriteBurstSeen;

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

bool Contains(const std::string &s, const char *needle)
{
    return s.find(needle) != std::string::npos;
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

QrayGameplayFxCategory ClassifyLower(const std::string &lower)
{
    if (Contains(lower, "decal") && !Contains(lower, "particle"))
    {
        return QRAY_GPFX_NONE;
    }
    if (Contains(lower, "blood") || Contains(lower, "gore"))
    {
        return QRAY_GPFX_BLOOD;
    }
    if (Contains(lower, "smoke") || Contains(lower, "steam") || Contains(lower, "dust") ||
        Contains(lower, "mist") || Contains(lower, "fog") || Contains(lower, "cloud") ||
        Contains(lower, "poof") || Contains(lower, "smolder") || Contains(lower, "vent"))
    {
        return QRAY_GPFX_SMOKE;
    }
    if (Contains(lower, "muzzle") || Contains(lower, "plasma") || Contains(lower, "tracer") ||
        Contains(lower, "bullet") || Contains(lower, "projectile") || Contains(lower, "shot"))
    {
        return QRAY_GPFX_SHOTS;
    }
    if (Contains(lower, "fire") || Contains(lower, "flame") || Contains(lower, "ember") ||
        Contains(lower, "burn") || Contains(lower, "inferno") || Contains(lower, "blaze"))
    {
        return QRAY_GPFX_FIRE;
    }
    if (Contains(lower, "spark") || Contains(lower, "electric") || Contains(lower, "lightning") ||
        Contains(lower, "arc"))
    {
        return QRAY_GPFX_SPARKS;
    }
    return QRAY_GPFX_NONE;
}

void ScaleTemplateDef(EditorParticleEmitterDef &def, float scale)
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
    if (scale < 1.0f)
    {
        def.burstCount = std::max(1u, static_cast<uint32_t>(std::round(def.burstCount * scale)));
    }
}

// Keeps gameplay shapes tied to the authoring presets, only retargeting the
// properties that a Doom 3 particle stage / decl actually specifies.
EditorParticleEmitterDef BuildTemplate(QrayGameplayFxCategory category, const char *materialName,
                                       const char *declName, const idParticleStage *stage,
                                       float scale)
{
    EditorParticleEmitterDef def;
    const std::string combined = ToLower(std::string(declName ? declName : "") + " " +
                                         std::string(materialName ? materialName : ""));

    switch (category)
    {
    case QRAY_GPFX_SPARKS:
        if (Contains(combined, "explos") || Contains(combined, "detonat"))
        {
            ApplyEditorParticlePreset(EditorParticlePreset::ExplosionSparks, def);
        }
        else
        {
            ApplyEditorParticlePreset(EditorParticlePreset::MetalStrikeSparks, def);
        }
        break;
    case QRAY_GPFX_FIRE:
        ApplyEditorParticlePreset(EditorParticlePreset::FireEmbers, def);
        break;
    case QRAY_GPFX_SHOTS:
        ApplyEditorParticlePreset(EditorParticlePreset::ExplosionSparks, def);
        def.preset = EditorParticlePreset::Custom;
        def.renderMode = QR_GPU_PARTICLE_RENDER_BILLBOARD;
        def.coneHalfAngleDeg = 18.0f;
        def.spawnRate = 0.0f;
        def.burstCount = 4u;
        def.speedMinUnits = 60.0f;
        def.speedMaxUnits = 160.0f;
        def.sizeStartMinUnits = 0.8f;
        def.sizeStartMaxUnits = 1.8f;
        def.sizeEndScale = 0.5f;
        def.velocityStretch = 0.0f;
        def.lifetimeMin = 0.04f;
        def.lifetimeMax = 0.10f;
        def.gravityScale = 0.15f;
        def.drag = 3.5f;
        def.restitution = 0.0f;
        def.friction = 0.5f;
        def.colorStart[0] = 1.0f;
        def.colorStart[1] = 0.78f;
        def.colorStart[2] = 0.42f;
        def.colorStart[3] = 0.85f;
        def.colorEnd[0] = 0.9f;
        def.colorEnd[1] = 0.25f;
        def.colorEnd[2] = 0.05f;
        def.colorEnd[3] = 0.0f;
        def.emission = 4.0f;
        def.spinSpeed = 1.5f;
        def.collideWorld = true;
        def.restOnFloor = false;
        def.selfLit = true;
        def.additiveBlend = true;
        def.leaveStain = false;
        break;
    case QRAY_GPFX_BLOOD:
        ApplyEditorParticlePreset(EditorParticlePreset::QuakeRetroBlood, def);
        def.preset = EditorParticlePreset::Custom;
        // Blood droplets use the baked liquid dome renderer (and blood optics in
        // the SDK) rather than retro square sprites. The stain kind is carried in
        // the particle metadata so liquid blood is classified correctly; persistent
        // stains are stamped by the host chunk-impact path (QrayStains) instead of
        // duplicating them through per-particle GPU stain events.
        def.renderMode = QR_GPU_PARTICLE_RENDER_LIQUID;
        def.stainKind = QR_SURFACE_STAIN_BLOOD;
        def.leaveStain = false;
        break;
    case QRAY_GPFX_SMOKE:
    default:
        ApplyEditorParticlePreset(EditorParticlePreset::VolumetricSmoke, def);
        break;
    }

    // Gameplay balance: the editor presets are tuned for hand-placed test bursts and
    // are far too dense when emitted every frame by weapons / impacts.
    switch (category)
    {
    case QRAY_GPFX_SPARKS:
        def.spawnRate = 0.0f;
        def.burstCount = std::min(def.burstCount, 24u);
        break;
    case QRAY_GPFX_FIRE:
        def.spawnRate = std::min(def.spawnRate, 18.0f);
        def.burstCount = std::min(def.burstCount, 12u);
        break;
    case QRAY_GPFX_SHOTS:
        def.burstCount = 4u;
        break;
    case QRAY_GPFX_BLOOD:
        def.burstCount = 10u;
        def.speedMinUnits = 40.0f;
        def.speedMaxUnits = 130.0f;
        def.sizeStartMinUnits = 0.45f;
        def.sizeStartMaxUnits = 0.90f;
        def.sizeEndScale = 0.85f;
        def.lifetimeMin = 0.45f;
        def.lifetimeMax = 0.95f;
        def.colorStart[0] = 0.055f;
        def.colorStart[1] = 0.004f;
        def.colorStart[2] = 0.004f;
        def.colorStart[3] = 1.0f;
        def.colorEnd[0] = 0.025f;
        def.colorEnd[1] = 0.002f;
        def.colorEnd[2] = 0.002f;
        def.colorEnd[3] = 1.0f;
        def.emission = 0.0f;
        def.leaveStain = false;
        break;
    case QRAY_GPFX_SMOKE:
    default:
        def.spawnRate = std::min(def.spawnRate, 12.0f);
        def.burstCount = 4u;
        def.sizeStartMinUnits = 6.0f;
        def.sizeStartMaxUnits = 10.0f;
        def.sizeEndScale = 1.5f;
        def.originJitterUnits = 1.0f;
        break;
    }
    for (int i = 0; i < 3; ++i)
    {
        def.spawnBoxHalfExtents[i] = 0.0f;
    }

    if (stage != nullptr)
    {
        // Derive the emission volume from the Doom 3 stage instead of the preset's
        // large editor-test box; otherwise every shot fills a box around the player.
        const float distX = std::clamp(stage->distributionParms[0], 0.0f, 80.0f);
        const float distY = std::clamp(stage->distributionParms[1], 0.0f, 80.0f);
        const float distZ = std::clamp(stage->distributionParms[2], 0.0f, 80.0f);
        if (stage->distributionType == PDIST_RECT)
        {
            def.spawnBoxHalfExtents[0] = distX;
            def.spawnBoxHalfExtents[1] = distY;
            def.spawnBoxHalfExtents[2] = distZ;
            def.originJitterUnits = 0.0f;
        }
        else
        {
            def.originJitterUnits = std::clamp(std::max({ distX, distY, distZ }), 0.0f, 24.0f);
        }

        const float life = std::clamp(stage->particleLife, 0.05f, 10.0f);
        def.lifetimeMin = life;
        def.lifetimeMax = life;

        const float speedA = stage->speed.from;
        const float speedB = stage->speed.to;
        if (std::isfinite(speedA) && std::isfinite(speedB) &&
            (std::fabs(speedA) > 1e-3f || std::fabs(speedB) > 1e-3f))
        {
            const float lo = std::max(0.0f, std::min(speedA, speedB));
            const float hi = std::max(lo, std::max(speedA, speedB));
            def.speedMinUnits = std::clamp(lo, 0.0f, 2400.0f);
            def.speedMaxUnits = std::clamp(std::max(hi, 5.0f), def.speedMinUnits, 2800.0f);
        }

        const float sizeA = stage->size.from;
        const float sizeB = stage->size.to;
        if (std::isfinite(sizeA) && std::isfinite(sizeB) &&
            (std::fabs(sizeA) > 1e-3f || std::fabs(sizeB) > 1e-3f))
        {
            const float lo = std::max(0.25f, std::min(sizeA, sizeB));
            const float hi = std::max(lo, std::max(sizeA, sizeB));
            def.sizeStartMinUnits = std::clamp(lo, 0.25f, 512.0f);
            def.sizeStartMaxUnits = std::clamp(hi, def.sizeStartMinUnits, 512.0f);
        }

        const float r = stage->color.x;
        const float g = stage->color.y;
        const float b = stage->color.z;
        const float maxC = std::max({ r, g, b });
        const float minC = std::min({ r, g, b });
        if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) &&
            (maxC - minC > 0.05f || maxC < 0.9f))
        {
            def.colorStart[0] = std::clamp(r, 0.0f, 4.0f);
            def.colorStart[1] = std::clamp(g, 0.0f, 4.0f);
            def.colorStart[2] = std::clamp(b, 0.0f, 4.0f);
            def.colorStart[3] = std::clamp(stage->color.w, 0.0f, 1.0f);
            const float fr = stage->fadeColor.x;
            const float fg = stage->fadeColor.y;
            const float fb = stage->fadeColor.z;
            if (std::isfinite(fr) && std::isfinite(fg) && std::isfinite(fb))
            {
                def.colorEnd[0] = std::clamp(fr, 0.0f, 4.0f);
                def.colorEnd[1] = std::clamp(fg, 0.0f, 4.0f);
                def.colorEnd[2] = std::clamp(fb, 0.0f, 4.0f);
                def.colorEnd[3] = std::clamp(stage->fadeColor.w, 0.0f, 1.0f);
            }
        }

        if (std::isfinite(stage->gravity))
        {
            def.gravityScale = std::clamp(2.0f * stage->gravity / kFallbackGravityUnitsPerSec2,
                                          -1.5f, 3.0f);
        }

        if (stage->totalParticles > 0 && stage->cycleMsec > 0)
        {
            const float cycleSec = static_cast<float>(stage->cycleMsec) * 0.001f;
            const float bunch = stage->spawnBunching > 0.01f ? stage->spawnBunching : 1.0f;
            const float rate = static_cast<float>(stage->totalParticles) / std::max(0.05f, cycleSec * bunch);
            def.spawnRate = std::clamp(rate, 0.25f, 800.0f);
            def.burstCount = static_cast<uint32_t>(std::clamp(stage->totalParticles, 1, 256));
        }
    }

    def.burstCount = std::clamp(def.burstCount, 1u, 32u);
    if (category == QRAY_GPFX_BLOOD)
    {
        // Prevent Doom 3 particle stages from overriding blood into huge or neon-bright blobs.
        def.sizeStartMinUnits = std::clamp(def.sizeStartMinUnits, 0.25f, 0.90f);
        def.sizeStartMaxUnits = std::clamp(def.sizeStartMaxUnits, def.sizeStartMinUnits, 1.15f);
        def.colorStart[0] = std::clamp(def.colorStart[0], 0.0f, 0.075f);
        def.colorStart[1] = std::clamp(def.colorStart[1], 0.0f, 0.012f);
        def.colorStart[2] = std::clamp(def.colorStart[2], 0.0f, 0.012f);
        def.colorEnd[0] = std::clamp(def.colorEnd[0], 0.0f, 0.040f);
        def.colorEnd[1] = std::clamp(def.colorEnd[1], 0.0f, 0.008f);
        def.colorEnd[2] = std::clamp(def.colorEnd[2], 0.0f, 0.008f);
        def.emission = 0.0f;
    }
    else if (category == QRAY_GPFX_SHOTS)
    {
        def.burstCount = std::clamp(def.burstCount, 1u, 6u);
        def.sizeStartMinUnits = std::clamp(def.sizeStartMinUnits, 0.4f, 1.8f);
        def.sizeStartMaxUnits = std::clamp(def.sizeStartMaxUnits, def.sizeStartMinUnits, 2.5f);
        def.emission = std::clamp(def.emission, 0.0f, 5.0f);
    }
    if (category == QRAY_GPFX_SPARKS || category == QRAY_GPFX_SHOTS ||
        category == QRAY_GPFX_BLOOD)
    {
        def.spawnRate = 0.0f;
    }
    else
    {
        def.spawnRate = std::clamp(def.spawnRate, 0.0f, 45.0f);
    }

    ScaleTemplateDef(def, scale);
    return def;
}

QrParticleBurstInfo BuildGameplayBurstQuakeUnits(const EditorParticleEmitterDef &def,
                                                 QrMaterial material = QR_NO_MATERIAL)
{
    QrParticleBurstInfo burst = BuildEditorBurstQuakeUnits(def, material);
    // BuildEditorBurstQuakeUnits only copies stain parameters when leaveStain is
    // enabled, but the GPU particle shaders use stain.kind to resolve liquid
    // optics (notably blood) even for particles that do not stamp surfaces.
    if (!def.leaveStain && def.stainKind != QR_SURFACE_STAIN_NONE)
    {
        burst.stain.kind = def.stainKind;
    }
    return burst;
}

void SetTemplatePose(EditorParticleEmitterDef &def, QrayGameplayFxCategory category,
                      const float origin[3], const float forward[3], const float up[3])
{
    def.origin[0] = origin[0];
    def.origin[1] = origin[1];
    def.origin[2] = origin[2];

    float dir[3] = { 0.0f, 0.0f, 1.0f };
    if (category == QRAY_GPFX_SMOKE || category == QRAY_GPFX_FIRE)
    {
        const float worldUp[3] = { 0.0f, 0.0f, 1.0f };
        NormalizeVec3(up, dir, worldUp);
    }
    else
    {
        const float fallback[3] = { 1.0f, 0.0f, 0.0f };
        NormalizeVec3(forward, dir, fallback);
    }
    def.direction[0] = dir[0];
    def.direction[1] = dir[1];
    def.direction[2] = dir[2];
}

uint32_t ResolveCluster(const EditorSceneRuntime &runtime, const float originUnits[3])
{
    uint32_t cluster = ResolveEditorLightCluster(runtime.scene, originUnits);
    return cluster == QR_CLUSTER_NONE ? 0u : cluster;
}

bool BuildEditorEmitterInfo(EditorSceneRuntime &runtime, QrInstance instance,
                            EditorAssetSource &assets, size_t index,
                            QrParticleEmitterInfo &outInfo)
{
    if (index >= runtime.particleEmitters.size())
    {
        return false;
    }
    const EditorParticleEmitterDef &def = runtime.particleEmitters[index];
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
    outInfo.uniqueID = static_cast<uint64_t>(index + 1u);
    outInfo.spawnRate = def.spawnRate;
    outInfo.burst = BuildGameplayBurstQuakeUnits(def, mat);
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

bool BuildGameplayEmitterInfo(const GameplayEmitter &emitter, const EditorSceneRuntime &runtime,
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
    outInfo.burst = BuildGameplayBurstQuakeUnits(def);
    outInfo.burst.cluster = def.cluster;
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
    g_declCache.emplace(std::move(key), decl);
    return decl;
}

QrayGameplayFxCategory ClassifyStage(const idDeclParticle *decl, const idParticleStage *stage)
{
    const char *declName = decl ? decl->GetName() : nullptr;
    const char *matName = (stage && stage->material) ? stage->material->GetName() : nullptr;
    QrayGameplayFxCategory cat = static_cast<QrayGameplayFxCategory>(
        QrayGameplayFx_ClassifyName(declName, matName));
    if (cat == QRAY_GPFX_NONE && declName)
    {
        cat = static_cast<QrayGameplayFxCategory>(QrayGameplayFx_ClassifyName(matName, declName));
    }
    return cat;
}

void QueueBurstTemplate(const GameplayTemplate &tpl)
{
    if (tpl.category == QRAY_GPFX_NONE)
    {
        return;
    }
    if (g_pendingBursts.size() >= 512u)
    {
        g_pendingBursts.pop_front();
    }
    g_pendingBursts.push_back(tpl);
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
    // Keep b.stain.kind = QR_SURFACE_STAIN_BLOOD so underwater particles render as blood clouds.
}

void UpsertEmitter(uint64_t id, const GameplayTemplate &tpl, float ttl, bool persistent,
                   float duration)
{
    if (g_emitters.size() >= 1024u && g_emitters.find(id) == g_emitters.end())
    {
        return;
    }
    GameplayEmitter &emitter = g_emitters[id];
    const bool isNew = emitter.category == QRAY_GPFX_NONE;
    emitter.category = tpl.category;
    emitter.def = tpl.def;
    emitter.persistent = persistent;
    emitter.seenThisFrame = true;
    if (isNew)
    {
        emitter.ttl = ttl;
        emitter.durationRemaining = duration;
        emitter.exhausted = false;
    }
    else if (ttl > emitter.ttl)
    {
        emitter.ttl = ttl;
    }
}

void UpdateSpriteEntityEmitters(const struct viewDef_s *vd, float nowSeconds)
{
    if (!vd)
    {
        return;
    }
    for (auto it = g_spriteBurstSeen.begin(); it != g_spriteBurstSeen.end();)
    {
        if (nowSeconds - it->second > 2.0f)
        {
            it = g_spriteBurstSeen.erase(it);
        }
        else
        {
            ++it;
        }
    }

    for (int i = 0; i < vd->numDrawSurfs; ++i)
    {
        const drawSurf_t *ds = vd->drawSurfs[i];
        if (!ds || !ds->material || !ds->space || !ds->space->entityDef)
        {
            continue;
        }
        const idRenderModel *model = ds->space->entityDef->parms.hModel;
        if (!model || IsSmokeSnapshotModel(model))
        {
            continue;
        }
        if (model->IsStaticWorldModel())
        {
            continue;
        }
        if (dynamic_cast<const idRenderModelPrt *>(model) != nullptr)
        {
            continue;
        }
        const idMaterial *mat = ds->material;
        if (!mat->IsDrawn() || mat->GetSort() >= static_cast<float>(SS_POST_PROCESS) ||
            mat->HasGui() || mat->IsFogLight() || mat->IsBlendLight() ||
            mat->Deform() == DFRM_EYEBALL)
        {
            continue;
        }
        std::string normName = ToLower(mat->GetName() ? mat->GetName() : "");
        if (normName.rfind("gui/", 0) == 0 || normName.rfind("guis/", 0) == 0)
        {
            continue;
        }
        if (!QrayGameplayFx_IsReplacedDrawSurf(ds, normName.c_str()))
        {
            continue;
        }
        const QrayGameplayFxCategory category =
            static_cast<QrayGameplayFxCategory>(QrayGameplayFx_ClassifyName(normName.c_str(),
                                                                            model ? model->Name() : nullptr));
        if (category == QRAY_GPFX_NONE)
        {
            continue;
        }
        const int entityIndex = ds->space->entityDef->index;
        const float origin[3] = {
            ds->space->entityDef->parms.origin.x,
            ds->space->entityDef->parms.origin.y,
            ds->space->entityDef->parms.origin.z,
        };
        const idVec3 &fwd = ds->space->entityDef->parms.axis[0];
        const idVec3 &up = ds->space->entityDef->parms.axis[2];
        const float forward[3] = { fwd.x, fwd.y, fwd.z };
        const float upf[3] = { up.x, up.y, up.z };

        if (category == QRAY_GPFX_SMOKE || category == QRAY_GPFX_FIRE)
        {
            GameplayTemplate tpl;
            tpl.category = category;
            tpl.def = BuildTemplate(category, normName.c_str(), model ? model->Name() : nullptr,
                                    nullptr, 1.0f);
            SetTemplatePose(tpl.def, category, origin, forward, upf);
            const uint64_t key = Fnv1a64("sprite:" + std::to_string(entityIndex) + ":" + normName);
            UpsertEmitter(GameplayEmitterKey(key), tpl, kSpriteEntityTtlSeconds, false, -1.0f);
        }
        else
        {
            const uint64_t key = Fnv1a64("spriteburst:" + std::to_string(entityIndex) + ":" + normName);
            if (g_spriteBurstSeen.find(std::to_string(key)) == g_spriteBurstSeen.end())
            {
                GameplayTemplate tpl;
                tpl.category = category;
                tpl.def = BuildTemplate(category, normName.c_str(), model ? model->Name() : nullptr,
                                        nullptr, 1.0f);
                tpl.def.spawnRate = 0.0f;
                SetTemplatePose(tpl.def, category, origin, forward, upf);
                QueueBurstTemplate(tpl);
                g_spriteBurstSeen.emplace(std::to_string(key), nowSeconds);
            }
        }
    }
}

void UpdateParticleModelEmitters(const struct viewDef_s *vd)
{
    if (!vd || !vd->renderWorld)
    {
        return;
    }
    idRenderWorldLocal *world = vd->renderWorld;
    for (int i = 0; i < world->entityDefs.Num(); ++i)
    {
        const idRenderEntityLocal *ent = world->entityDefs[i];
        if (!ent || !ent->parms.hModel)
        {
            continue;
        }
        const idRenderModelPrt *prt = dynamic_cast<const idRenderModelPrt *>(ent->parms.hModel);
        if (!prt)
        {
            continue;
        }
        const idDeclParticle *decl = prt->GetParticleSystem();
        if (!decl)
        {
            continue;
        }
        const float origin[3] = { ent->parms.origin.x, ent->parms.origin.y, ent->parms.origin.z };
        const idVec3 &fwd = ent->parms.axis[0];
        const idVec3 &up = ent->parms.axis[2];
        const float forward[3] = { fwd.x, fwd.y, fwd.z };
        const float upf[3] = { up.x, up.y, up.z };

        for (int stageIdx = 0; stageIdx < decl->stages.Num(); ++stageIdx)
        {
            const idParticleStage *stage = decl->stages[stageIdx];
            if (!stage || !stage->material || stage->cycleMsec <= 0)
            {
                continue;
            }
            const QrayGameplayFxCategory cat = ClassifyStage(decl, stage);
            if (cat == QRAY_GPFX_NONE)
            {
                continue;
            }
            GameplayTemplate tpl;
            tpl.category = cat;
            tpl.def = BuildTemplate(cat, stage->material ? stage->material->GetName() : nullptr,
                                    decl->GetName(), stage, 1.0f);
            SetTemplatePose(tpl.def, cat, origin, forward, upf);

            const uint64_t key = Fnv1a64("prt:" + std::to_string(ent->index) + ":" +
                                         std::to_string(stageIdx));
            const uint64_t id = GameplayEmitterKey(key);
            float duration = -1.0f;
            if (stage->cycles > 0.0f && stage->cycleMsec > 0)
            {
                duration = stage->cycles * static_cast<float>(stage->cycleMsec) * 0.001f;
            }
            const bool existed = g_emitters.find(id) != g_emitters.end();
            UpsertEmitter(id, tpl, 1.0f, true, duration);
            if (!existed && stage->spawnBunching <= 0.001f && stage->totalParticles > 0)
            {
                // A stage with zero bunching emits its whole count in one instant.
                GameplayTemplate burst = tpl;
                burst.def.spawnRate = 0.0f;
                burst.def.burstCount =
                    static_cast<uint32_t>(std::clamp(stage->totalParticles, 1, 32));
                QueueBurstTemplate(burst);
                g_emitters[id].exhausted = true;
            }
        }
    }
}

} // namespace

int QrayGameplayFx_ClassifyName(const char *assetName, const char *materialName)
{
    std::string combined;
    if (assetName && *assetName)
    {
        combined += ToLower(assetName);
    }
    if (materialName && *materialName)
    {
        if (!combined.empty())
        {
            combined.push_back(' ');
        }
        combined += ToLower(materialName);
    }
    return static_cast<int>(ClassifyLower(combined));
}

bool QrayGameplayFx_IsReplacedMaterial(const char *materialName, const char *contextName)
{
    return QrayGameplayFx_ClassifyName(materialName, contextName) != QRAY_GPFX_NONE;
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
    const idRenderModelPrt *prt = dynamic_cast<const idRenderModelPrt *>(model);
    if (!prt && (mat->GetSort() == static_cast<float>(SS_DECAL) || mat->HasGui()))
    {
        return false;
    }
    const char *context = model ? model->Name() : nullptr;
    if (prt)
    {
        const idDeclParticle *decl = prt->GetParticleSystem();
        if (decl)
        {
            context = decl->GetName();
        }
    }
    std::string matName = normMatName && *normMatName
                              ? ToLower(normMatName)
                              : ToLower(mat->GetName() ? mat->GetName() : "");
    return QrayGameplayFx_ClassifyName(matName.c_str(), context) != QRAY_GPFX_NONE;
}

bool QrayGameplayFx_IsEffectParticleDrawSurf(const struct drawSurf_s *ds)
{
    if (!ds || !ds->space || !ds->space->entityDef)
    {
        return false;
    }
    const idRenderModel *model = ds->space->entityDef->parms.hModel;
    if (IsSmokeSnapshotModel(model) || dynamic_cast<const idRenderModelPrt *>(model) != nullptr)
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

void QrayGameplayFx_Reset(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pendingBursts.clear();
    g_pendingRawBursts.clear();
    g_emitters.clear();
    g_spriteBurstSeen.clear();
    g_declCache.clear();
}

void QrayGameplayFx_EmitParticleDecl(const char *declName, int startTime,
                                     const float origin[3], const float forward[3],
                                     const float up[3], bool oneShot, float scale)
{
    if (!declName || !origin || !forward || !up || !std::isfinite(scale) || scale <= 0.0f)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    const idDeclParticle *decl = FindParticleDecl(declName);
    if (!decl)
    {
        return;
    }
    for (int stageIdx = 0; stageIdx < decl->stages.Num(); ++stageIdx)
    {
        const idParticleStage *stage = decl->stages[stageIdx];
        if (!stage || !stage->material || stage->cycleMsec <= 0)
        {
            continue;
        }
        QrayGameplayFxCategory cat = ClassifyStage(decl, stage);
        if (cat == QRAY_GPFX_NONE)
        {
            // idSmokeParticles is the dynamic particle-decl path (wounds, muzzle smoke,
            // projectile trails, dust). Anything not named for a specific effect stays smoke.
            cat = QRAY_GPFX_SMOKE;
        }
        GameplayTemplate tpl;
        tpl.category = cat;
        tpl.scale = scale;
        tpl.def = BuildTemplate(cat, stage->material ? stage->material->GetName() : nullptr,
                                decl->GetName(), stage, scale);
        SetTemplatePose(tpl.def, cat, origin, forward, up);
        if (oneShot)
        {
            tpl.def.spawnRate = 0.0f;
            if (stage->spawnBunching <= 0.001f && stage->totalParticles > 0)
            {
                tpl.def.burstCount = static_cast<uint32_t>(std::clamp(stage->totalParticles, 1, 32));
            }
            else
            {
                tpl.def.burstCount = 1u;
            }
            QueueBurstTemplate(tpl);
        }
        else
        {
            const std::string sourceKey =
                std::string(declName) + ":" + std::to_string(stageIdx) + ":" +
                std::to_string(static_cast<int>(cat));
            uint64_t id = 0;
            constexpr float kReuseRadiusUnits = 96.0f;
            const float radiusSq = kReuseRadiusUnits * kReuseRadiusUnits;
            for (const auto &kv : g_emitters)
            {
                if (kv.second.persistent || kv.second.sourceKey != sourceKey)
                {
                    continue;
                }
                const float dx = kv.second.def.origin[0] - origin[0];
                const float dy = kv.second.def.origin[1] - origin[1];
                const float dz = kv.second.def.origin[2] - origin[2];
                if (dx * dx + dy * dy + dz * dz <= radiusSq)
                {
                    id = kv.first;
                    break;
                }
            }
            if (id == 0)
            {
                const uint64_t hash =
                    Fnv1a64(sourceKey + ":" + std::to_string(startTime) + ":" +
                            std::to_string(static_cast<int>(origin[0])) + ":" +
                            std::to_string(static_cast<int>(origin[1])) + ":" +
                            std::to_string(static_cast<int>(origin[2])));
                id = GameplayEmitterKey(hash);
            }
            UpsertEmitter(id, tpl, kGameplayEmitterTtlSeconds, false, -1.0f);
            g_emitters[id].sourceKey = sourceKey;
        }
    }
}

void QrayGameplayFx_SpawnBurst(const char *assetName, const float origin[3],
                               const float forward[3], const float up[3], float scale)
{
    if (!assetName || !origin || !forward || !up || !std::isfinite(scale) || scale <= 0.0f)
    {
        return;
    }
    const QrayGameplayFxCategory cat =
        static_cast<QrayGameplayFxCategory>(QrayGameplayFx_ClassifyName(assetName, nullptr));
    if (cat == QRAY_GPFX_NONE)
    {
        return;
    }
    if (cat == QRAY_GPFX_BLOOD)
    {
        const float dirLenSq = forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2];
        const float upLenSq = up[0] * up[0] + up[1] * up[1] + up[2] * up[2];
        const int scaledCnt = std::clamp(static_cast<int>(std::lround(14.0f * std::clamp(scale, 0.5f, 3.5f))), 8, 48);
        QrayGameplayFx_SpawnBlood(origin,
                                  (std::isfinite(dirLenSq) && dirLenSq > 1e-8f) ? forward : nullptr,
                                  (std::isfinite(upLenSq) && upLenSq > 1e-8f) ? up : nullptr,
                                  scaledCnt, false, true);
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    GameplayTemplate tpl;
    tpl.category = cat;
    tpl.scale = scale;
    tpl.def = BuildTemplate(cat, nullptr, assetName, nullptr, scale);
    tpl.def.spawnRate = 0.0f;
    SetTemplatePose(tpl.def, cat, origin, forward, up);
    QueueBurstTemplate(tpl);
}

void QrayGameplayFx_BuildBloodBursts(const float originQu[3], const float dirOrNull[3],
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
        std::isfinite(surfNormalOrNull[0]) && std::isfinite(surfNormalOrNull[1]) && std::isfinite(surfNormalOrNull[2]) &&
        (surfNormalOrNull[0] * surfNormalOrNull[0] + surfNormalOrNull[1] * surfNormalOrNull[1] + surfNormalOrNull[2] * surfNormalOrNull[2]) > 1e-8f;
    if (hasSurfNormal)
    {
        NormalizeVec3(surfNormalOrNull, surfN, kWorldUp);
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
        NormalizeVec3(dirOrNull, nd, kWorldUp);
        nd[2] += 0.12f;
        NormalizeVec3(nd, sprayDir, kWorldUp);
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
    outPrimary.flags = commonFlags | QR_GPU_PARTICLE_FLAG_SHATTER_ON_COLLISION_BIT | QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT;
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
    outFine.flags = commonFlags | QR_GPU_PARTICLE_FLAG_KILL_ON_COLLISION_BIT | QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT;
    outFine.stain.kind = QR_SURFACE_STAIN_BLOOD;
    outFine.stain.radius = 4.0f;
    outFine.stain.opacity = 0.50f;
    outFine.stain.wetness = 0.85f;
    outFine.stain.heat = 0.0f;
    outFine.stain.color = { { 0.068f, 0.0f, 0.0f } };
    ApplyBloodMediumResponse(outFine);
    ApplySubmergedBloodRule(outFine, inLiquid);
}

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
    QrayGameplayFx_BuildBloodBursts(originQu, dirOrNull, surfNormalOrNull, count, inLiquid,
                                    allowScreenBlood, primary, fine);
    std::lock_guard<std::mutex> lock(g_mutex);
    QueueRawBurstLocked(primary);
    QueueRawBurstLocked(fine);
}

void QrayGameplayFx_BuildGibTrailBurst(const float posQu[3], const float dirOrNull[3], bool heavy,
                                       bool inLiquid, QrParticleBurstInfo &outBurst)
{
    std::memset(&outBurst, 0, sizeof(outBurst));
    static const float kWorldUp[3] = { 0.0f, 0.0f, 1.0f };
    float dir[3] = { 0.0f, 0.0f, 1.0f };
    if (dirOrNull)
    {
        NormalizeVec3(dirOrNull, dir, kWorldUp);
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
    if (!std::isfinite(distSq) || distSq < 2.25f) // 1.5 QU threshold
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
        QrayGameplayFx_BuildGibTrailBurst(pos, dir, heavy, inLiquid, burst);
        QueueRawBurstLocked(burst);
    }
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
    std::deque<GameplayTemplate> bursts;
    std::deque<QrParticleBurstInfo> rawBursts;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto &kv : g_emitters)
        {
            kv.second.seenThisFrame = false;
        }
        UpdateParticleModelEmitters(vd);
        UpdateSpriteEntityEmitters(vd, timeSeconds);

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
        rawBursts.swap(g_pendingRawBursts);
    }

    std::vector<QrParticleEmitterInfo> emitters;
    emitters.reserve(runtime.particleEmitters.size() + g_emitters.size() + 32);

    for (size_t i = 0; i < runtime.particleEmitters.size(); ++i)
    {
        QrParticleEmitterInfo info;
        if (BuildEditorEmitterInfo(runtime, instance, assets, i, info))
        {
            emitters.push_back(info);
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
            if (BuildGameplayEmitterInfo(kv.second, runtime, info))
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

    qrUploadParticleEmitters(instance, static_cast<uint32_t>(emitters.size()),
                             emitters.empty() ? nullptr : emitters.data());

    for (GameplayTemplate &tpl : bursts)
    {
        tpl.def.cluster = ResolveCluster(runtime, tpl.def.origin);
        QrParticleBurstInfo burst = BuildGameplayBurstQuakeUnits(tpl.def);
        burst.cluster = tpl.def.cluster;
        EditorMetersParticleBurst(burst);
        qrSpawnParticleBurst(instance, &burst);
    }

    for (QrParticleBurstInfo &burst : rawBursts)
    {
        const float originQu[3] = { burst.origin.data[0], burst.origin.data[1], burst.origin.data[2] };
        burst.cluster = ResolveCluster(runtime, originQu);
        EditorMetersParticleBurst(burst);
        qrSpawnParticleBurst(instance, &burst);
    }
}
