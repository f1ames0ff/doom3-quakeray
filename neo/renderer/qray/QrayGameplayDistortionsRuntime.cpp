#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/tr_local.h"
#include "renderer/Model.h"
#include "renderer/Model_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/VertexCache.h"
#include "renderer/qray/QrayGameplayDistortions.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSpatial.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

idCVar r_qrayGameplayDistortions("r_qrayGameplayDistortions", "1", CVAR_RENDERER | CVAR_ARCHIVE,
                                 "QuakeRay gameplay combat FX distortions (explosions, fire, plasma, weapon fire)");
idCVar r_qrayGameplayDistortionScale("r_qrayGameplayDistortionScale", "1.0",
                                     CVAR_RENDERER | CVAR_ARCHIVE,
                                     "QuakeRay gameplay combat FX distortion strength multiplier",
                                     0.0f, 4.0f);

namespace
{

constexpr uint64_t kEntityKeyTag = 0x454e544954594b31ull;
constexpr uint64_t kLightKeyTag = 0x4c49474854594b31ull;

QrayGameplayDistortionState g_state;
const idRenderWorldLocal *g_lastWorld = nullptr;

void ComputeDrawSurfWorldAabb(const drawSurf_t *ds, float outMin[3], float outMax[3])
{
    outMin[0] = outMin[1] = outMin[2] = 1e30f;
    outMax[0] = outMax[1] = outMax[2] = -1e30f;
    const float *mm = ds->space->modelMatrix;
    const idBounds &b = ds->geo->bounds;
    if (!b.IsCleared())
    {
        for (int mask = 0; mask < 8; ++mask)
        {
            const float lx = b[(mask & 1) ? 1 : 0].x;
            const float ly = b[(mask & 2) ? 1 : 0].y;
            const float lz = b[(mask & 4) ? 1 : 0].z;
            const float wx = mm[0] * lx + mm[4] * ly + mm[8] * lz + mm[12];
            const float wy = mm[1] * lx + mm[5] * ly + mm[9] * lz + mm[13];
            const float wz = mm[2] * lx + mm[6] * ly + mm[10] * lz + mm[14];
            outMin[0] = std::min(outMin[0], wx);
            outMin[1] = std::min(outMin[1], wy);
            outMin[2] = std::min(outMin[2], wz);
            outMax[0] = std::max(outMax[0], wx);
            outMax[1] = std::max(outMax[1], wy);
            outMax[2] = std::max(outMax[2], wz);
        }
        return;
    }

    const idDrawVert *verts = ds->geo->verts;
    if (!verts && ds->geo->ambientCache)
    {
        verts = static_cast<const idDrawVert *>(vertexCache.Position(ds->geo->ambientCache));
    }
    if (!verts)
    {
        return;
    }
    for (int i = 0; i < ds->geo->numVerts; ++i)
    {
        const idVec3 &xyz = verts[i].xyz;
        const float wx = mm[0] * xyz.x + mm[4] * xyz.y + mm[8] * xyz.z + mm[12];
        const float wy = mm[1] * xyz.x + mm[5] * xyz.y + mm[9] * xyz.z + mm[13];
        const float wz = mm[2] * xyz.x + mm[6] * xyz.y + mm[10] * xyz.z + mm[14];
        outMin[0] = std::min(outMin[0], wx);
        outMin[1] = std::min(outMin[1], wy);
        outMin[2] = std::min(outMin[2], wz);
        outMax[0] = std::max(outMax[0], wx);
        outMax[1] = std::max(outMax[1], wy);
        outMax[2] = std::max(outMax[2], wz);
    }
}

uint64_t Mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31u);
}

uint64_t MakeSourceKey(uint64_t tag, uint32_t id, int64_t spawnMs, int category)
{
    uint64_t h = Mix64(tag ^ (static_cast<uint64_t>(id) * 0x9e3779b97f4a7c15ull));
    h ^= Mix64(static_cast<uint64_t>(spawnMs) ^ (static_cast<uint64_t>(category) << 56u));
    h = Mix64(h);
    return h != 0 ? h : 1u;
}

float ComputeAgeSeconds(float viewTimeSeconds, float timeOffset)
{
    if (std::isfinite(timeOffset) && timeOffset < -1e-4f)
    {
        return std::max(0.0f, viewTimeSeconds + timeOffset);
    }
    return -1.0f;
}

int64_t SpawnMsFromTimeOffset(float timeOffset)
{
    if (!std::isfinite(timeOffset) || timeOffset >= -1e-4f)
    {
        return 0;
    }
    return static_cast<int64_t>(std::llround(-static_cast<double>(timeOffset) * 1000.0));
}

struct EntityAggregate
{
    QrayGameplayDistortionCategory category = QrayGameplayDistortionCategory::None;
    float minBounds[3] = { 1e30f, 1e30f, 1e30f };
    float maxBounds[3] = { -1e30f, -1e30f, -1e30f };
    bool hasBounds = false;
};

void ExpandAggregateBounds(EntityAggregate &agg, const float bmin[3], const float bmax[3])
{
    if (bmin[0] > bmax[0])
    {
        return;
    }
    for (int a = 0; a < 3; ++a)
    {
        agg.minBounds[a] = std::min(agg.minBounds[a], bmin[a]);
        agg.maxBounds[a] = std::max(agg.maxBounds[a], bmax[a]);
    }
    agg.hasBounds = true;
}

void CollectEntitySources(const viewDef_t *vd,
                          std::vector<QrayGameplayDistortionSource> &outSources)
{
    std::unordered_map<const idRenderEntityLocal *, EntityAggregate> aggregates;
    const int numDrawSurfs = vd->numDrawSurfs;
    for (int i = 0; i < numDrawSurfs; ++i)
    {
        const drawSurf_t *ds = vd->drawSurfs[i];
        if (!ds || !ds->geo || !ds->material || !ds->space)
        {
            continue;
        }
        idRenderEntityLocal *ent = ds->space->entityDef;
        if (!ent || !ent->parms.hModel || !ds->material->IsDrawn())
        {
            continue;
        }
        if (ent->parms.hModel->IsStaticWorldModel() || QrayScene_IsBakedStaticEntity(ent))
        {
            continue;
        }
        const char *matName = ds->material->GetName();
        if (ds->material->GetSort() == static_cast<float>(SS_DECAL))
        {
            continue;
        }

        const QrayGameplayDistortionCategory cat = QrayGameplayDistortions_Classify(
            ent->parms.hModel->Name(), matName, false, 0);
        auto it = aggregates.find(ent);
        if (it == aggregates.end())
        {
            if (cat == QrayGameplayDistortionCategory::None)
            {
                continue;
            }
            EntityAggregate created;
            created.category = cat;
            it = aggregates.emplace(ent, created).first;
        }
        else if (cat != QrayGameplayDistortionCategory::None)
        {
            it->second.category = QrayGameplayDistortions_Combine(it->second.category, cat);
        }

        float bmin[3]{};
        float bmax[3]{};
        ComputeDrawSurfWorldAabb(ds, bmin, bmax);
        ExpandAggregateBounds(it->second, bmin, bmax);
    }

    const float viewTimeSeconds = static_cast<float>(vd->renderView.time) * 0.001f;
    for (const auto &entry : aggregates)
    {
        const idRenderEntityLocal *ent = entry.first;
        const EntityAggregate &agg = entry.second;
        if (!agg.hasBounds || agg.category == QrayGameplayDistortionCategory::None)
        {
            continue;
        }
        const float dx = agg.maxBounds[0] - agg.minBounds[0];
        const float dy = agg.maxBounds[1] - agg.minBounds[1];
        const float dz = agg.maxBounds[2] - agg.minBounds[2];
        const float centerX = 0.5f * (agg.minBounds[0] + agg.maxBounds[0]);
        const float centerY = 0.5f * (agg.minBounds[1] + agg.maxBounds[1]);
        const float centerZ = 0.5f * (agg.minBounds[2] + agg.maxBounds[2]);
        const float radiusUnits =
            std::max(8.0f, 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz));
        const float heightUnits = std::max(16.0f, dz);

        const float timeOffset = ent->parms.shaderParms[SHADERPARM_TIMEOFFSET];
        const uint32_t entityId = static_cast<uint32_t>(
            ent->index >= 0 ? ent->index : static_cast<int>(reinterpret_cast<uintptr_t>(ent) & 0xFFFFFFFFu));

        QrayGameplayDistortionSource source;
        source.category = agg.category;
        source.key = MakeSourceKey(kEntityKeyTag, entityId, SpawnMsFromTimeOffset(timeOffset),
                                   static_cast<int>(agg.category));
        source.positionMeters[0] = EditorMetersLength(centerX);
        source.positionMeters[1] = EditorMetersLength(centerY);
        source.positionMeters[2] = EditorMetersLength(centerZ);
        source.radiusMeters = EditorMetersLength(radiusUnits);
        source.heightMeters = EditorMetersLength(heightUnits);
        source.ageSeconds = ComputeAgeSeconds(viewTimeSeconds, timeOffset);
        source.seed = 0.0f;
        outSources.push_back(source);
    }
}

struct LightCandidate
{
    QrayGameplayDistortionSource source;
    int lightId = 0;
    int64_t spawnMs = 0;
};

void CollectLightSources(const viewDef_t *vd,
                         std::vector<QrayGameplayDistortionSource> &outSources)
{
    const idRenderWorldLocal *rw = vd->renderWorld;
    if (!rw)
    {
        return;
    }
    const float viewTimeSeconds = static_cast<float>(vd->renderView.time) * 0.001f;
    std::vector<LightCandidate> lightCandidates;

    for (int i = 0; i < rw->lightDefs.Num(); ++i)
    {
        const idRenderLightLocal *ld = rw->lightDefs[i];
        if (!ld)
        {
            continue;
        }
        const renderLight_t &parms = ld->parms;
        if (parms.lightId == 0)
        {
            continue;
        }
        const idMaterial *lightShader = ld->lightShader;
        if (!lightShader || lightShader->IsFogLight() || lightShader->IsBlendLight())
        {
            continue;
        }
        const QrayGameplayDistortionCategory cat = QrayGameplayDistortions_Classify(
            lightShader->GetName(), "", true, parms.lightId);
        if (cat == QrayGameplayDistortionCategory::None)
        {
            continue;
        }

        const idVec3 &origin = ld->globalLightOrigin;
        const float avgRadiusUnits =
            (std::fabs(parms.lightRadius.x) + std::fabs(parms.lightRadius.y) +
             std::fabs(parms.lightRadius.z)) / 3.0f;
        const float radiusMeters = std::clamp(EditorMetersLength(std::max(1.0f, avgRadiusUnits)),
                                              0.20f, 0.80f);
        const float heightMeters = std::clamp(radiusMeters * 1.5f, 0.30f, 1.20f);
        const float timeOffset = parms.shaderParms[SHADERPARM_TIMEOFFSET];

        LightCandidate cand;
        cand.lightId = parms.lightId;
        cand.spawnMs = SpawnMsFromTimeOffset(timeOffset);
        cand.source.category = cat;
        cand.source.positionMeters[0] = EditorMetersLength(origin.x);
        cand.source.positionMeters[1] = EditorMetersLength(origin.y);
        cand.source.positionMeters[2] = EditorMetersLength(origin.z);
        cand.source.radiusMeters = radiusMeters;
        cand.source.heightMeters = heightMeters;
        cand.source.ageSeconds = ComputeAgeSeconds(viewTimeSeconds, timeOffset);
        cand.source.seed = 0.0f;
        lightCandidates.push_back(cand);
    }

    std::vector<LightCandidate> kept;
    for (const LightCandidate &cand : lightCandidates)
    {
        bool merged = false;
        for (LightCandidate &existing : kept)
        {
            if (existing.spawnMs != cand.spawnMs)
            {
                continue;
            }
            const float dx = existing.source.positionMeters[0] - cand.source.positionMeters[0];
            const float dy = existing.source.positionMeters[1] - cand.source.positionMeters[1];
            const float dz = existing.source.positionMeters[2] - cand.source.positionMeters[2];
            if (dx * dx + dy * dy + dz * dz > 2.25f)
            {
                continue;
            }
            if (cand.lightId < existing.lightId)
            {
                existing = cand;
            }
            merged = true;
            break;
        }
        if (!merged)
        {
            kept.push_back(cand);
        }
    }

    for (LightCandidate &cand : kept)
    {
        cand.source.key = MakeSourceKey(kLightKeyTag, static_cast<uint32_t>(cand.lightId),
                                        cand.spawnMs, static_cast<int>(cand.source.category));
        outSources.push_back(cand.source);
    }
}

} // namespace

void QrayGameplayDistortions_Reset()
{
    g_state.Reset();
    g_lastWorld = nullptr;
}

void QrayGameplayDistortions_AppendForView(const viewDef_s *vd,
                                           std::vector<QrDistortionPrimitive> &primitives,
                                           size_t maxAdditionalPrimitives)
{
    if (!r_qrayGameplayDistortions.GetBool())
    {
        QrayGameplayDistortions_Reset();
        return;
    }
    const float scale = std::clamp(r_qrayGameplayDistortionScale.GetFloat(), 0.0f, 4.0f);
    if (scale <= 0.0f || maxAdditionalPrimitives == 0 || !vd || !vd->renderWorld)
    {
        return;
    }
    if (vd->renderWorld != g_lastWorld)
    {
        g_state.Reset();
        g_lastWorld = vd->renderWorld;
    }

    std::vector<QrayGameplayDistortionSource> sources;
    CollectEntitySources(vd, sources);
    CollectLightSources(vd, sources);
    if (sources.empty() && g_state.activeShockwaves.empty())
    {
        return;
    }

    const float cameraMeters[3] = {
        EditorMetersLength(vd->renderView.vieworg.x),
        EditorMetersLength(vd->renderView.vieworg.y),
        EditorMetersLength(vd->renderView.vieworg.z),
    };
    const float frameTimeSeconds = static_cast<float>(vd->renderView.time) * 0.001f;
    const size_t before = primitives.size();
    QrayGameplayDistortions_Build(sources, frameTimeSeconds, cameraMeters, g_state, primitives,
                                  maxAdditionalPrimitives);
    for (size_t i = before; i < primitives.size(); ++i)
    {
        primitives[i].strength = std::max(0.0f, primitives[i].strength * scale);
    }
}
