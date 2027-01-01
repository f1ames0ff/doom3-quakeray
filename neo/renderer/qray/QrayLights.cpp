#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/Image.h"
#include "renderer/Material.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/tr_local.h"
#include "renderer/qray/D3Culling.h"
#include "renderer/qray/D3DynamicWinding.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/D3SpatialHelpers.h"
#include "renderer/qray/D3WorkerPool.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayLights.h"
#include "renderer/qray/QrayProfiler.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <EditorSettings.h>
#include <Scene.h>
#include <qray/qray.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

idCVar r_qrayLightScale("r_qrayLightScale", "1.0", CVAR_RENDERER | CVAR_ARCHIVE,
                        "QuakeRay live Doom 3 light intensity multiplier");
idCVar r_qrayUseMapLights("r_qrayUseMapLights", "-1", CVAR_RENDERER | CVAR_ARCHIVE,
                          "QuakeRay Doom 3 static map lights (-1=auto: suppress when qray.lights.yaml replaces standard lights, 0=off, 1=always on)");

namespace
{

uint32_t g_lastUploadedLights = 0;
uint32_t g_lastUploadedFogVolumes = 0;
bool g_hasUploadedFogVolumes = false;
bool g_hasUploadedParallelSun = false;
float g_uploadedParallelToSun[3] = { 0.0f, 0.0f, 1.0f };
float g_uploadedParallelRgb[3] = { 0.0f, 0.0f, 0.0f };
D3FpvShadowIgnoreCandidate g_fpvShadowIgnore{};
std::unordered_map<const idMaterial *, float> g_lightTransmittanceCache;

struct LiveLightHandleKey
{
    const idRenderWorldLocal *world = nullptr;
    int handle = -1;

    bool operator==(const LiveLightHandleKey &other) const
    {
        return world == other.world && handle == other.handle;
    }
};

struct LiveLightHandleKeyHash
{
    size_t operator()(const LiveLightHandleKey &k) const noexcept
    {
        return std::hash<const void *>{}(k.world) ^
               (std::hash<int>{}(k.handle) * 0x9e3779b97f4a7c15ull);
    }
};

std::unordered_map<LiveLightHandleKey, size_t, LiveLightHandleKeyHash> g_liveLightToSpawnDesc;
std::unordered_set<size_t> g_claimedSpawnDescs;

std::string LowercaseLightName(const char *raw)
{
    std::string out = raw ? raw : "";
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

size_t FindSpawnDescByPrelightName(const std::vector<D3MapLightSpawnDesc> &descs,
                                   const idRenderModel *prelightModel)
{
    if (!prelightModel || !prelightModel->Name())
    {
        return SIZE_MAX;
    }
    const std::string nameLower = LowercaseLightName(prelightModel->Name());
    static constexpr const char kPrelightPrefix[] = "_prelight_";
    if (nameLower.rfind(kPrelightPrefix, 0u) != 0u)
    {
        return SIZE_MAX;
    }
    const std::string entName = nameLower.substr(sizeof(kPrelightPrefix) - 1u);
    for (size_t i = 0u; i < descs.size(); ++i)
    {
        if (!descs[i].entityName.empty() &&
            LowercaseLightName(descs[i].entityName.c_str()) == entName)
        {
            return i;
        }
    }
    return SIZE_MAX;
}

size_t FindBestUnclaimedSpawnDesc(const std::vector<D3MapLightSpawnDesc> &descs,
                                  const renderLight_t &parms)
{
    const idVec3 effOrigin = parms.origin + parms.axis * parms.lightCenter;
    const float radiusAvg =
        (std::fabs(parms.lightRadius.x) + std::fabs(parms.lightRadius.y) +
         std::fabs(parms.lightRadius.z)) /
        3.0f;
    size_t bestIdx = SIZE_MAX;
    float bestScore = 1.0e30f;
    for (size_t i = 0u; i < descs.size(); ++i)
    {
        if (g_claimedSpawnDescs.count(i) != 0u)
        {
            continue;
        }
        const D3MapLightSpawnDesc &d = descs[i];
        const float dx0 = parms.origin.x - d.origin[0];
        const float dy0 = parms.origin.y - d.origin[1];
        const float dz0 = parms.origin.z - d.origin[2];
        const float d0Sq = dx0 * dx0 + dy0 * dy0 + dz0 * dz0;

        const float effSpawnX = d.origin[0] + (d.hasOffset ? d.offset[0] : 0.0f);
        const float effSpawnY = d.origin[1] + (d.hasOffset ? d.offset[1] : 0.0f);
        const float effSpawnZ = d.origin[2] + (d.hasOffset ? d.offset[2] : 0.0f);
        const float dx1 = effOrigin.x - effSpawnX;
        const float dy1 = effOrigin.y - effSpawnY;
        const float dz1 = effOrigin.z - effSpawnZ;
        const float d1Sq = dx1 * dx1 + dy1 * dy1 + dz1 * dz1;

        const float minDistSq = std::min(d0Sq, d1Sq);
        if (minDistSq > 16.0f) // 4.0 units
        {
            continue;
        }
        if (parms.pointLight)
        {
            const float rDiff = std::fabs(radiusAvg - d.radiusAvg) / std::max(16.0f, d.radiusAvg);
            if (rDiff > 0.35f)
            {
                continue;
            }
            const float score = minDistSq + rDiff * 4.0f;
            if (score < bestScore)
            {
                bestScore = score;
                bestIdx = i;
            }
        }
        else if (minDistSq < bestScore)
        {
            bestScore = minDistSq;
            bestIdx = i;
        }
    }
    return bestIdx;
}

idMat3 BuildIdMat3FromD3RowBasis(const float rowRot[3][3])
{
    return idMat3(idVec3(rowRot[0][0], rowRot[0][1], rowRot[0][2]),
                  idVec3(rowRot[1][0], rowRot[1][1], rowRot[1][2]),
                  idVec3(rowRot[2][0], rowRot[2][1], rowRot[2][2]));
}

bool TryUploadAuthoredDynamicLight(QrInstance inst, const idRenderLightLocal *lightDef,
                                   const D3MapLightSpawnDesc &desc, const EditorLight &authored,
                                   const idVec3 &liveOrigin, const float liveRgb[3],
                                   float lightCullDist, float camDist,
                                   std::vector<uint64_t> &reachIds,
                                   std::vector<float> &reachMeters, uint32_t &ioKeptCount)
{
    if (!authored.enabled)
    {
        return true; // Matched dynamic authored light explicitly disabled (e.g. DTAL bulb mode).
    }
    const float livePeak = std::max({ liveRgb[0], liveRgb[1], liveRgb[2] });
    if (livePeak < 1.0e-4f)
    {
        return true; // Lamp is broken / turned off -> stay dark.
    }
    const float basePeak = std::max(1.0e-4f, desc.colorPeak);
    const float liveRatio = std::clamp(livePeak / basePeak, 0.0f, 8.0f);
    const float maxReachUnits = lightDef->parms.pointLight
                                    ? std::max({
                                          std::fabs(lightDef->parms.lightRadius.x),
                                          std::fabs(lightDef->parms.lightRadius.y),
                                          std::fabs(lightDef->parms.lightRadius.z),
                                          32.0f,
                                      })
                                    : std::max(64.0f, lightDef->parms.target.Length());
    const float fade = ComputeD3RadialFade(camDist, maxReachUnits, lightCullDist);
    if (fade <= 0.0f)
    {
        return true;
    }

    EditorLight liveLight = authored;
    liveLight.hasOffset = false;
    liveLight.offset[0] = liveLight.offset[1] = liveLight.offset[2] = 0.0f;
    const idMat3 spawnAxis = BuildIdMat3FromD3RowBasis(desc.spawnRot);
    const idMat3 deltaAxis = lightDef->parms.axis * spawnAxis.Transpose();
    if (authored.hasOffset)
    {
        const idVec3 worldOff =
            deltaAxis * idVec3(authored.offset[0], authored.offset[1], authored.offset[2]);
        liveLight.position[0] = lightDef->parms.origin.x + worldOff.x;
        liveLight.position[1] = lightDef->parms.origin.y + worldOff.y;
        liveLight.position[2] = lightDef->parms.origin.z + worldOff.z;
    }
    else
    {
        liveLight.position[0] = liveOrigin.x;
        liveLight.position[1] = liveOrigin.y;
        liveLight.position[2] = liveOrigin.z;
    }
    if (authored.spot)
    {
        idVec3 dir = deltaAxis *
                     idVec3(authored.direction[0], authored.direction[1], authored.direction[2]);
        if (dir.Normalize() > 1.0e-6f)
        {
            liveLight.direction[0] = dir.x;
            liveLight.direction[1] = dir.y;
            liveLight.direction[2] = dir.z;
        }
    }

    const float globalScale = ComputeEditorGlobalLightScale(QrayScene_GetRuntime().settings);
    const uint64_t uid =
        0x5200000000000000ull | static_cast<uint64_t>(static_cast<uint32_t>(lightDef->index));
    if (EditorSceneRuntime::UploadSingleLight(inst, liveLight, uid,
                                              liveRatio * globalScale * fade) == QR_SUCCESS)
    {
        ++ioKeptCount;
        reachIds.push_back(uid);
        reachMeters.push_back((maxReachUnits / kEditorUnitsPerMeter) * 1.15f);
    }
    return true;
}

float GetLightShaderTransmittance(const idMaterial *lightShader)
{
    if (!lightShader)
    {
        return 1.0f;
    }
    if (const auto it = g_lightTransmittanceCache.find(lightShader);
        it != g_lightTransmittanceCache.end())
    {
        return it->second;
    }

    float result = 1.0f;
    if (lightShader->IsAmbientLight())
    {
        // Doom 3 ambient lights have no directional falloff/shadowing; attenuate gently so corners stay deep.
        result = 0.28f;
        g_lightTransmittanceCache.emplace(lightShader, result);
        return result;
    }

    const int numStages = lightShader->GetNumStages();
    for (int s = 0; s < numStages; ++s)
    {
        const shaderStage_t *st = lightShader->GetStage(s);
        idImage *img = st ? st->texture.image : nullptr;
        if (!img || img->type != TT_2D || img == globalImages->cinematicImage)
        {
            continue;
        }
        if (!img->qrayPixels)
        {
            img->ActuallyLoadImage(true, true);
        }
        if (img->qrayPixels && img->qrayTexWidth > 0 && img->qrayTexHeight > 0)
        {
            const size_t nPix =
                static_cast<size_t>(img->qrayTexWidth) * static_cast<size_t>(img->qrayTexHeight);
            const size_t step = std::max<size_t>(1u, nPix / 8192u);
            double sumLum = 0.0;
            size_t samples = 0;
            for (size_t i = 0; i < nPix; i += step)
            {
                const uint8_t *px = img->qrayPixels + i * 4u;
                const float lum =
                    (0.2126f * px[0] + 0.7152f * px[1] + 0.0722f * px[2]) * (1.0f / 255.0f);
                sumLum += static_cast<double>(lum);
                ++samples;
            }
            if (samples > 0)
            {
                const float meanLum = static_cast<float>(sumLum / static_cast<double>(samples));
                // Normalize around standard Doom 3 radial falloff texture average (~0.35).
                result = std::clamp(meanLum / 0.35f, 0.18f, 1.35f);
                break;
            }
        }
    }

    g_lightTransmittanceCache.emplace(lightShader, result);
    return result;
}

void EvaluateDoom3LightColor(const idMaterial *shader, const float *regs,
                             const renderLight_t &parms, float outRgb[3])
{
    outRgb[0] = outRgb[1] = outRgb[2] = 0.0f;

    if (shader && regs && shader->GetNumStages() > 0)
    {
        bool anyStage = false;
        const int numStages = shader->GetNumStages();
        for (int s = 0; s < numStages; ++s)
        {
            const shaderStage_t *st = shader->GetStage(s);
            if (!st || !regs[st->conditionRegister])
            {
                continue;
            }
            const float sr = regs[st->color.registers[0]];
            const float sg = regs[st->color.registers[1]];
            const float sb = regs[st->color.registers[2]];
            if (!std::isfinite(sr) || !std::isfinite(sg) || !std::isfinite(sb))
            {
                continue;
            }
            outRgb[0] = std::max(outRgb[0], std::max(0.0f, sr));
            outRgb[1] = std::max(outRgb[1], std::max(0.0f, sg));
            outRgb[2] = std::max(outRgb[2], std::max(0.0f, sb));
            anyStage = true;
        }
        if (anyStage)
        {
            return;
        }
    }

    outRgb[0] = std::max(0.0f, parms.shaderParms[SHADERPARM_RED]);
    outRgb[1] = std::max(0.0f, parms.shaderParms[SHADERPARM_GREEN]);
    outRgb[2] = std::max(0.0f, parms.shaderParms[SHADERPARM_BLUE]);
}

bool Normalize3(float v[3])
{
    const float lenSq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (lenSq <= 1e-12f || !std::isfinite(lenSq))
    {
        return false;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
    return true;
}

void EvaluateDoom3FogParams(const idMaterial *shader, const float *regs,
                            const renderLight_t &parms, float outRgb[3], float &outFogDistUnits,
                            uint32_t &outSoftface)
{
    outRgb[0] = outRgb[1] = outRgb[2] = 1.0f;
    outFogDistUnits = DEFAULT_FOG_DISTANCE;
    outSoftface = 0u;
    if (shader && shader->GetNumStages() > 0)
    {
        const shaderStage_t *st = shader->GetStage(0);
        if (st)
        {
            if (regs)
            {
                const float sr = regs[st->color.registers[0]];
                const float sg = regs[st->color.registers[1]];
                const float sb = regs[st->color.registers[2]];
                const float sa = regs[st->color.registers[3]];
                if (std::isfinite(sr) && std::isfinite(sg) && std::isfinite(sb))
                {
                    outRgb[0] = std::max(0.0f, sr);
                    outRgb[1] = std::max(0.0f, sg);
                    outRgb[2] = std::max(0.0f, sb);
                }
                if (std::isfinite(sa) && sa > 1.0f)
                {
                    outFogDistUnits = sa;
                }
            }
            else
            {
                outRgb[0] = std::max(0.0f, parms.shaderParms[SHADERPARM_RED]);
                outRgb[1] = std::max(0.0f, parms.shaderParms[SHADERPARM_GREEN]);
                outRgb[2] = std::max(0.0f, parms.shaderParms[SHADERPARM_BLUE]);
                const float sa = parms.shaderParms[SHADERPARM_TIMESCALE];
                if (std::isfinite(sa) && sa > 1.0f)
                {
                    outFogDistUnits = sa;
                }
            }
        }
    }
    for (int c = 0; c < 3; ++c)
    {
        outRgb[c] = std::clamp(std::isfinite(outRgb[c]) ? outRgb[c] : 0.0f, 0.0f, 1.0f);
    }
    const std::string normName =
        NormalizeD3MaterialName(shader ? shader->GetName() : "");
    if (normName.find("pitfog") != std::string::npos)
    {
        outSoftface = 6u;
    }
}

bool ComputeDoom3FogBounds(const idRenderLightLocal *lightDef, float outMins[3], float outMaxs[3])
{
    if (!lightDef)
    {
        return false;
    }
    if (lightDef->frustumTris)
    {
        const idBounds &b = lightDef->frustumTris->bounds;
        bool ok = true;
        for (int a = 0; a < 3; ++a)
        {
            if (!std::isfinite(b[0][a]) || !std::isfinite(b[1][a]) || b[0][a] > b[1][a] ||
                std::fabs(b[0][a]) > 1e15f || std::fabs(b[1][a]) > 1e15f)
            {
                ok = false;
                break;
            }
        }
        if (ok)
        {
            for (int a = 0; a < 3; ++a)
            {
                outMins[a] = b[0][a];
                outMaxs[a] = b[1][a];
            }
            return true;
        }
    }
    const renderLight_t &parms = lightDef->parms;
    const float rx = std::fabs(parms.lightRadius.x);
    const float ry = std::fabs(parms.lightRadius.y);
    const float rz = std::fabs(parms.lightRadius.z);
    const idVec3 center = parms.origin + parms.axis * parms.lightCenter;
    for (int a = 0; a < 3; ++a)
    {
        outMins[a] = 1e30f;
        outMaxs[a] = -1e30f;
    }
    for (int sx = -1; sx <= 1; sx += 2)
    {
        for (int sy = -1; sy <= 1; sy += 2)
        {
            for (int sz = -1; sz <= 1; sz += 2)
            {
                const idVec3 local(static_cast<float>(sx) * rx, static_cast<float>(sy) * ry,
                                   static_cast<float>(sz) * rz);
                const idVec3 wp = center + parms.axis * local;
                for (int a = 0; a < 3; ++a)
                {
                    outMins[a] = std::min(outMins[a], wp[a]);
                    outMaxs[a] = std::max(outMaxs[a], wp[a]);
                }
            }
        }
    }
    return true;
}

bool LightTouchesConnectedArea(const viewDef_t *vd, const idRenderLightLocal *ld)
{
    if (!vd || !vd->connectedAreas || !vd->renderWorld || vd->areaNum < 0 || !ld ||
        ld->parms.parallel)
    {
        return true;
    }
    const int numAreas = vd->renderWorld->numPortalAreas;
    if (ld->areaNum >= 0 && ld->areaNum < numAreas && vd->connectedAreas[ld->areaNum])
    {
        return true;
    }
    for (const areaReference_t *ref = ld->references; ref != nullptr; ref = ref->ownerNext)
    {
        if (ref->area && ref->area->areaNum >= 0 && ref->area->areaNum < numAreas &&
            vd->connectedAreas[ref->area->areaNum])
        {
            return true;
        }
    }
    return false;
}

struct PreparedD3LightTask
{
    const idRenderLightLocal *lightDef = nullptr;
    uint64_t uniqueID = 0ull;
    idVec3 origin{};
    float rgb[3]{};
    float texTransmittance = 1.0f;
    float camDist = 0.0f;
    bool isFirstPersonViewLight = false;
    bool isProtected = false;
};

struct LightWorkerScratch
{
    uint32_t totalLights = 0u;
    uint32_t keptLights = 0u;
    std::vector<uint64_t> reachIds;
    std::vector<float> reachMeters;
    D3FpvShadowIgnoreCandidate fpvShadowIgnore{};

    void Reset()
    {
        totalLights = 0u;
        keptLights = 0u;
        reachIds.clear();
        reachMeters.clear();
        fpvShadowIgnore = {};
    }
};

constexpr size_t kMaxLightWorkers = 6u;
LightWorkerScratch g_lightWorkerScratch[kMaxLightWorkers];
std::vector<PreparedD3LightTask> g_preparedLightTasks;

void ProcessPreparedD3LightTask(QrInstance inst, const PreparedD3LightTask &task,
                                float lightScale, float lightCullDist,
                                LightWorkerScratch &scratch)
{
    const renderLight_t &parms = task.lightDef->parms;
    if (parms.pointLight)
    {
        const float rx = std::fabs(parms.lightRadius.x);
        const float ry = std::fabs(parms.lightRadius.y);
        const float rz = std::fabs(parms.lightRadius.z);
        const float avgRUnits = std::max(16.0f, (rx + ry + rz) / 3.0f);
        const float maxRUnits = std::max(32.0f, std::max(rx, std::max(ry, rz)));
        ++scratch.totalLights;
        const float fade =
            task.isProtected ? 1.0f : ComputeD3RadialFade(task.camDist, maxRUnits, lightCullDist);
        if (fade <= 0.0f)
        {
            return;
        }
        const float avgRMeters = avgRUnits / kEditorUnitsPerMeter;
        const float maxRMeters = maxRUnits / kEditorUnitsPerMeter;

        const float powerScale =
            0.50f * avgRMeters * avgRMeters * task.texTransmittance * lightScale * fade;
        const float c0 = task.rgb[0] * powerScale;
        const float c1 = task.rgb[1] * powerScale;
        const float c2 = task.rgb[2] * powerScale;
        if ((c0 + c1 + c2) < 1e-4f)
        {
            return;
        }

        QrSphericalLightUploadInfo info{};
        info.uniqueID = task.uniqueID;
        info.color = { { c0, c1, c2 } };
        info.position = { {
            task.origin.x / kEditorUnitsPerMeter,
            task.origin.y / kEditorUnitsPerMeter,
            task.origin.z / kEditorUnitsPerMeter,
        } };
        info.radius = std::clamp(avgRMeters * 0.03f, 0.04f, 0.18f);
        if (qrUploadSphericalLight(inst, &info) == QR_SUCCESS)
        {
            ++scratch.keptLights;
            scratch.reachIds.push_back(task.uniqueID);
            scratch.reachMeters.push_back(
                task.isProtected ? (maxRMeters * 1.15f) : std::min(maxRMeters * 1.15f, 16.0f));
            ConsiderD3FpvShadowIgnoreLight(scratch.fpvShadowIgnore, task.isFirstPersonViewLight,
                                           false, c0 + c1 + c2, task.uniqueID);
        }
        return;
    }

    float worldDir[3]{};
    float outerRad = 1.45f;
    float innerRad = 0.94f;
    float reachUnits = 64.0f;
    ComputeD3ProjectedSpotParams(task.lightDef->modelMatrix, &parms.target.x, &parms.right.x,
                                 &parms.up.x, &parms.start.x, &parms.end.x,
                                 worldDir, innerRad, outerRad, reachUnits);
    ++scratch.totalLights;
    const float fade =
        task.isProtected ? 1.0f : ComputeD3RadialFade(task.camDist, reachUnits, lightCullDist);
    if (fade <= 0.0f)
    {
        return;
    }
    const float reachM = reachUnits / kEditorUnitsPerMeter;

    const float powerScale = 0.60f * reachM * reachM * task.texTransmittance * lightScale * fade;
    const float c0 = task.rgb[0] * powerScale;
    const float c1 = task.rgb[1] * powerScale;
    const float c2 = task.rgb[2] * powerScale;
    if ((c0 + c1 + c2) < 1e-4f)
    {
        return;
    }

    QrSpotLightUploadInfo info{};
    info.uniqueID = task.uniqueID;
    info.color = { { c0, c1, c2 } };
    info.position = { {
        task.origin.x / kEditorUnitsPerMeter,
        task.origin.y / kEditorUnitsPerMeter,
        task.origin.z / kEditorUnitsPerMeter,
    } };
    info.direction = { { worldDir[0], worldDir[1], worldDir[2] } };
    info.radius = std::clamp(reachM * 0.015f, 0.03f, 0.14f);
    info.angleInner = innerRad;
    info.angleOuter = outerRad;
    if (qrUploadSpotLight(inst, &info) == QR_SUCCESS)
    {
        ++scratch.keptLights;
        scratch.reachIds.push_back(task.uniqueID);
        scratch.reachMeters.push_back(
            task.isProtected ? (reachM * 1.15f) : std::min(reachM * 1.15f, 18.0f));
        ConsiderD3FpvShadowIgnoreLight(scratch.fpvShadowIgnore, task.isFirstPersonViewLight, true,
                                       c0 + c1 + c2, task.uniqueID);
    }
}

} // namespace

void QrayLights_UploadView(const struct viewDef_s *vd,
                           std::vector<uint64_t> *sharedReachIds,
                           std::vector<float> *sharedReachMeters,
                           D3CullingStats *stats)
{
    g_lastUploadedLights = 0;
    g_fpvShadowIgnore = {};
    g_hasUploadedParallelSun = false;
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !vd || !vd->renderWorld)
    {
        return;
    }

    static std::vector<uint64_t> fallbackReachIds;
    static std::vector<float> fallbackReachMeters;
    const bool useSharedReach = (sharedReachIds != nullptr && sharedReachMeters != nullptr);
    std::vector<uint64_t> &reachIds = useSharedReach ? *sharedReachIds : fallbackReachIds;
    std::vector<float> &reachMeters = useSharedReach ? *sharedReachMeters : fallbackReachMeters;
    if (!useSharedReach)
    {
        reachIds.clear();
        reachMeters.clear();
    }

    const float rawLightScale = std::max(0.0f, r_qrayLightScale.GetFloat());
    const float globalLightScale =
        ComputeEditorGlobalLightScale(QrayScene_GetRuntime().settings);
    const float lightScale = rawLightScale * globalLightScale;
    const bool uploadRegularLights = (lightScale > 0.0f);

    static std::unordered_map<const idRenderLightLocal *, const viewLight_t *> visibleLightMap;
    static std::vector<const idRenderLightLocal *> collectedLights;
    static std::vector<D3FogLightInput> fogInputs;
    static std::vector<QrFogVolume> fogVolumes;

    visibleLightMap.clear();
    collectedLights.clear();
    fogInputs.clear();
    fogVolumes.clear();

    // 1. Build a lookup of pre-evaluated viewLights for visible shaderRegisters reuse.
    for (const viewLight_t *vLight = vd->viewLights; vLight; vLight = vLight->next)
    {
        if (vLight->lightDef)
        {
            visibleLightMap[vLight->lightDef] = vLight;
        }
    }

    // 2. Gather ALL active lights in 360-degree portal-connected areas in deterministic index order
    //    (NO frustum gating) so camera turns never drop off-screen lights or reset ReSTIR history.
    const idRenderWorldLocal *rw = vd->renderWorld;
    collectedLights.reserve(static_cast<size_t>(rw->lightDefs.Num()));
    for (int i = 0; i < rw->lightDefs.Num(); ++i)
    {
        const idRenderLightLocal *ld = rw->lightDefs[i];
        if (!ld)
        {
            continue;
        }
        if (visibleLightMap.find(ld) == visibleLightMap.end())
        {
            if ((ld->references == nullptr && ld->areaNum < 0) ||
                !LightTouchesConnectedArea(vd, ld))
            {
                continue;
            }
        }
        collectedLights.push_back(ld);
    }

    const int mapLightMode = r_qrayUseMapLights.GetInteger();
    const bool suppressStaticMapLights =
        (mapLightMode == 0) || (mapLightMode < 0 && QrayScene_HasAuthoredStandardLights());
    const bool suppressParallelForAuthoredSky = QrayScene_HasActiveSun();
    const bool skipFogLights = (r_skipFogLights.GetBool());

    bool hasParallel = false;
    float bestParallelScore = -1.0f;
    QrDirectionalLightUploadInfo bestParallelInfo{};
    float stackRegs[256];
    std::vector<float> heapRegs;

    g_preparedLightTasks.clear();
    const float lightCullDist = std::max(0.0f, r_qrayLightCullDist.GetFloat());

    for (const idRenderLightLocal *lightDef : collectedLights)
    {
        const auto visIt = visibleLightMap.find(lightDef);
        const viewLight_t *vLight = (visIt != visibleLightMap.end()) ? visIt->second : nullptr;

        const idMaterial *lightShader = vLight ? vLight->lightShader : lightDef->lightShader;
        if (!lightShader || lightShader->IsBlendLight() || lightShader->Spectrum() != 0)
        {
            continue;
        }

        const renderLight_t &parms = lightDef->parms;
        const int viewId = vd->renderView.viewID;
        if (!ShouldUploadD3LightInView(parms.allowLightInViewID, parms.suppressLightInViewID,
                                       viewId))
        {
            continue;
        }

        if (lightShader->IsFogLight())
        {
            if (!skipFogLights && lightShader->Spectrum() == 0)
            {
                const float *fogRegs = vLight ? vLight->shaderRegisters : lightShader->ConstantRegisters();
                if (!fogRegs)
                {
                    const int numRegs = lightShader->GetNumRegisters();
                    if (numRegs > 0)
                    {
                        float *evalRegs = stackRegs;
                        if (numRegs > static_cast<int>(sizeof(stackRegs) / sizeof(stackRegs[0])))
                        {
                            heapRegs.resize(static_cast<size_t>(numRegs));
                            evalRegs = heapRegs.data();
                        }
                        lightShader->EvaluateRegisters(evalRegs, parms.shaderParms, vd,
                                                       parms.referenceSound);
                        fogRegs = evalRegs;
                    }
                }
                D3FogLightInput input{};
                EvaluateDoom3FogParams(lightShader, fogRegs, parms, input.colorRgb,
                                       input.fogDistanceUnits, input.softface);
                if (ComputeDoom3FogBounds(lightDef, input.minsUnits, input.maxsUnits))
                {
                    // Skip fog volumes outside volumetricFar so distant fog rooms do not keep
                    // volumetric froxels active indoors.
                    const float volFarQu = std::max(1000.0f, QrayScene_GetRuntime().settings.volumeFar);
                    const idVec3 &cOrg = vd->renderView.vieworg;
                    const float dx = std::max({ input.minsUnits[0] - cOrg.x, 0.0f, cOrg.x - input.maxsUnits[0] });
                    const float dy = std::max({ input.minsUnits[1] - cOrg.y, 0.0f, cOrg.y - input.maxsUnits[1] });
                    const float dz = std::max({ input.minsUnits[2] - cOrg.z, 0.0f, cOrg.z - input.maxsUnits[2] });
                    if ((dx * dx + dy * dy + dz * dz) <= volFarQu * volFarQu)
                    {
                        input.sortKey = (lightDef->index >= 0)
                            ? static_cast<uint64_t>(static_cast<uint32_t>(lightDef->index))
                            : (0x8000000000000000ull |
                               (reinterpret_cast<uintptr_t>(lightDef) & 0x00FFFFFFFFFFFFFFull));
                        input.valid = true;
                        fogInputs.push_back(input);
                    }
                }
            }
            continue;
        }

        if (lightScale <= 0.0f || lightShader->IsBlendLight() || lightShader->Spectrum() != 0)
        {
            continue;
        }
        const bool isFirstPersonViewLight = (viewId > 0 && parms.allowLightInViewID == viewId);

        const float *regs = vLight ? vLight->shaderRegisters : lightShader->ConstantRegisters();
        if (!regs)
        {
            const int numRegs = lightShader->GetNumRegisters();
            if (numRegs > 0)
            {
                float *evalRegs = stackRegs;
                if (numRegs > static_cast<int>(sizeof(stackRegs) / sizeof(stackRegs[0])))
                {
                    heapRegs.resize(static_cast<size_t>(numRegs));
                    evalRegs = heapRegs.data();
                }
                lightShader->EvaluateRegisters(evalRegs, parms.shaderParms, vd, parms.referenceSound);
                regs = evalRegs;
            }
        }

        const idVec3 &origin = vLight ? vLight->globalLightOrigin : lightDef->globalLightOrigin;
        const uint64_t uniqueID = (lightDef->index >= 0)
            ? (0x5000000000000000ull | static_cast<uint64_t>(static_cast<uint32_t>(lightDef->index)))
            : (0x5100000000000000ull | (reinterpret_cast<uintptr_t>(lightDef) & 0x00FFFFFFFFFFFFFFull));

        if (!uploadRegularLights)
        {
            continue;
        }

        float rgb[3]{};
        EvaluateDoom3LightColor(lightShader, regs, parms, rgb);
        if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2]) ||
            rgb[0] < 0.0f || rgb[1] < 0.0f || rgb[2] < 0.0f)
        {
            continue;
        }
        const float sumRgb = rgb[0] + rgb[1] + rgb[2];
        if (sumRgb < 0.0001f)
        {
            continue;
        }

        if (parms.parallel)
        {
            if (suppressParallelForAuthoredSky)
            {
                continue;
            }
            // LightGrid/SDK supports a single primary directional light per frame.
            float toSun[3] = { parms.lightCenter.x, parms.lightCenter.y, parms.lightCenter.z };
            if (!Normalize3(toSun))
            {
                toSun[0] = 0.0f;
                toSun[1] = 0.0f;
                toSun[2] = 1.0f;
            }
            if (sumRgb > bestParallelScore)
            {
                bestParallelScore = sumRgb;
                hasParallel = true;
                bestParallelInfo = QrDirectionalLightUploadInfo{};
                bestParallelInfo.uniqueID = uniqueID;
                bestParallelInfo.color = { {
                    rgb[0] * 1.2f * lightScale,
                    rgb[1] * 1.2f * lightScale,
                    rgb[2] * 1.2f * lightScale,
                } };
                bestParallelInfo.direction = { { -toSun[0], -toSun[1], -toSun[2] } };
                bestParallelInfo.angularDiameterDegrees = 1.5f;
            }
            continue;
        }

        if (suppressStaticMapLights)
        {
            const bool isViewOrWeaponLight =
                (parms.allowLightInViewID != 0 || parms.suppressLightInViewID != 0 ||
                 parms.lightId != 0);
            if (!isViewOrWeaponLight)
            {
                const std::vector<D3MapLightSpawnDesc> &spawnDescs =
                    QrayScene_GetMapLightSpawnDescs();
                size_t descIdx = SIZE_MAX;
                if (const auto bindIt = g_liveLightToSpawnDesc.find(
                        LiveLightHandleKey{ vd->renderWorld, lightDef->index });
                    bindIt != g_liveLightToSpawnDesc.end())
                {
                    descIdx = bindIt->second;
                }
                else
                {
                    descIdx = FindSpawnDescByPrelightName(spawnDescs, parms.prelightModel);
                }

                if (descIdx < spawnDescs.size())
                {
                    const D3MapLightSpawnDesc &desc = spawnDescs[descIdx];
                    const EditorLight *authored =
                        QrayScene_FindAuthoredLightByEntityName(desc.entityName);
                    if (authored == nullptr)
                    {
                        // User deleted this map light in qray.lights.yaml.
                        continue;
                    }
                    if (!authored->dynamicEntity)
                    {
                        // Static authored light already uploaded by QrayScene_UploadAuthoredLights.
                        continue;
                    }
                    const float camDist = (origin - vd->renderView.vieworg).Length();
                    TryUploadAuthoredDynamicLight(inst, lightDef, desc, *authored, origin, rgb,
                                                  lightCullDist, camDist, reachIds, reachMeters,
                                                  g_lastUploadedLights);
                    continue;
                }

                const float effPos[3] = { origin.x, origin.y, origin.z };
                const float rawPos[3] = { parms.origin.x, parms.origin.y, parms.origin.z };
                if (parms.prelightModel != nullptr ||
                    QrayScene_MatchesStaticMapLightOrigin(effPos, 4.0f) ||
                    QrayScene_MatchesStaticMapLightOrigin(rawPos, 4.0f))
                {
                    continue;
                }
            }
        }

        const float texTransmittance = GetLightShaderTransmittance(lightShader);
        PreparedD3LightTask task{};
        task.lightDef = lightDef;
        task.uniqueID = uniqueID;
        task.origin = origin;
        task.rgb[0] = rgb[0];
        task.rgb[1] = rgb[1];
        task.rgb[2] = rgb[2];
        task.texTransmittance = texTransmittance;
        task.camDist = (origin - vd->renderView.vieworg).Length();
        task.isFirstPersonViewLight = isFirstPersonViewLight;
        task.isProtected = isFirstPersonViewLight || (parms.lightId != 0);
        g_preparedLightTasks.push_back(task);
    }

    if (!g_preparedLightTasks.empty())
    {
        const size_t lightTaskCount = g_preparedLightTasks.size();
        for (size_t w = 0; w < kMaxLightWorkers; ++w)
        {
            g_lightWorkerScratch[w].Reset();
        }
        D3ParallelWorkerPool &pool = QrayBackend_GetUploadWorkerPool();
        const bool useParallelDeferred = (lightTaskCount >= 8u && pool.WorkerCount() > 1u);
        if (useParallelDeferred)
        {
            const double waitStart = QrayProfiler_BeginWait();
            pool.ParallelForWorkers(
                lightTaskCount,
                [&](size_t workerIdx, const D3ParallelWorkerPool::RangeFetcher &ranges) {
                    const size_t slot = workerIdx % kMaxLightWorkers;
                    D3ScopedDeferredLightSlot deferredSlot(inst, static_cast<uint32_t>(slot));
                    size_t begin = 0u;
                    size_t end = 0u;
                    while (ranges.Next(begin, end))
                    {
                        for (size_t taskIdx = begin; taskIdx < end; ++taskIdx)
                        {
                            ProcessPreparedD3LightTask(inst, g_preparedLightTasks[taskIdx], lightScale,
                                                       lightCullDist, g_lightWorkerScratch[slot]);
                        }
                    }
                },
                8u);
            QrayProfiler_EndWait(waitStart);
            qrFlushDeferredLightUploads(inst);
        }
        else
        {
            for (size_t i = 0; i < lightTaskCount; ++i)
            {
                ProcessPreparedD3LightTask(inst, g_preparedLightTasks[i], lightScale,
                                           lightCullDist, g_lightWorkerScratch[0]);
            }
        }

        for (size_t w = 0; w < kMaxLightWorkers; ++w)
        {
            const LightWorkerScratch &ws = g_lightWorkerScratch[w];
            g_lastUploadedLights += ws.keptLights;
            if (stats)
            {
                stats->totalD3Lights += ws.totalLights;
                stats->keptD3Lights += ws.keptLights;
            }
            if (!ws.reachIds.empty())
            {
                reachIds.insert(reachIds.end(), ws.reachIds.begin(), ws.reachIds.end());
                reachMeters.insert(reachMeters.end(), ws.reachMeters.begin(),
                                   ws.reachMeters.end());
            }
            if (ws.fpvShadowIgnore.valid)
            {
                ConsiderD3FpvShadowIgnoreLight(g_fpvShadowIgnore, true,
                                               ws.fpvShadowIgnore.isSpotlight,
                                               ws.fpvShadowIgnore.powerSum,
                                               ws.fpvShadowIgnore.uniqueID);
            }
        }
    }

    // Upload local metric fog volumes derived from active Doom 3 fogLight entities
    // (<= QR_MAX_FOG_VOLUMES nearest to the viewer; cleared when skipped or absent).
    {
        const float viewerUnits[3] = {
            vd->renderView.vieworg.x,
            vd->renderView.vieworg.y,
            vd->renderView.vieworg.z,
        };
        SelectTopD3FogVolumes(fogInputs, viewerUnits, fogVolumes, QR_MAX_FOG_VOLUMES);
        const uint32_t fogCount = static_cast<uint32_t>(fogVolumes.size());
        if (fogCount > 0u || g_hasUploadedFogVolumes)
        {
            const QrResult fogRes = (fogCount > 0u)
                ? qrSetFogVolumes(inst, fogCount, fogVolumes.data())
                : qrSetFogVolumes(inst, 0u, nullptr);
            if (fogRes == QR_SUCCESS)
            {
                g_lastUploadedFogVolumes = fogCount;
                g_hasUploadedFogVolumes = (fogCount > 0u);
            }
        }
    }

    if (lightScale <= 0.0f)
    {
        qrSetLightGridReachOverrides(inst, nullptr, nullptr, 0);
        return;
    }

    if (hasParallel)
    {
        if (qrUploadDirectionalLight(inst, &bestParallelInfo) == QR_SUCCESS)
        {
            ++g_lastUploadedLights;
            g_hasUploadedParallelSun = true;
            g_uploadedParallelToSun[0] = -bestParallelInfo.direction.data[0];
            g_uploadedParallelToSun[1] = -bestParallelInfo.direction.data[1];
            g_uploadedParallelToSun[2] = -bestParallelInfo.direction.data[2];
            g_uploadedParallelRgb[0] = bestParallelInfo.color.data[0];
            g_uploadedParallelRgb[1] = bestParallelInfo.color.data[1];
            g_uploadedParallelRgb[2] = bestParallelInfo.color.data[2];
        }
    }

    qrSetLightGridReachOverrides(inst, reachIds.empty() ? nullptr : reachIds.data(),
                                 reachMeters.empty() ? nullptr : reachMeters.data(),
                                 static_cast<uint32_t>(reachIds.size()));
}

void QrayLights_OnAddLightDef(const idRenderWorldLocal *world, int lightHandle,
                              const renderLight_t &parms)
{
    if (!world || lightHandle < 0)
    {
        return;
    }
    const bool isViewOrWeaponLight =
        (parms.allowLightInViewID != 0 || parms.suppressLightInViewID != 0 || parms.lightId != 0);
    if (isViewOrWeaponLight || parms.parallel)
    {
        return;
    }
    const std::vector<D3MapLightSpawnDesc> &descs = QrayScene_GetMapLightSpawnDescs();
    if (descs.empty())
    {
        return;
    }
    const LiveLightHandleKey key{ world, lightHandle };
    if (const auto old = g_liveLightToSpawnDesc.find(key); old != g_liveLightToSpawnDesc.end())
    {
        g_claimedSpawnDescs.erase(old->second);
        g_liveLightToSpawnDesc.erase(old);
    }
    size_t idx = FindSpawnDescByPrelightName(descs, parms.prelightModel);
    if (idx == SIZE_MAX)
    {
        idx = FindBestUnclaimedSpawnDesc(descs, parms);
    }
    if (idx != SIZE_MAX)
    {
        g_liveLightToSpawnDesc.emplace(key, idx);
        g_claimedSpawnDescs.insert(idx);
    }
}

void QrayLights_OnFreeLightDef(const idRenderWorldLocal *world, int lightHandle)
{
    if (!world || lightHandle < 0)
    {
        return;
    }
    const LiveLightHandleKey key{ world, lightHandle };
    const auto it = g_liveLightToSpawnDesc.find(key);
    if (it != g_liveLightToSpawnDesc.end())
    {
        g_claimedSpawnDescs.erase(it->second);
        g_liveLightToSpawnDesc.erase(it);
    }
}

void QrayLights_Reset(void)
{
    g_lastUploadedLights = 0;
    g_lastUploadedFogVolumes = 0;
    g_hasUploadedFogVolumes = false;
    g_hasUploadedParallelSun = false;
    g_uploadedParallelToSun[0] = 0.0f;
    g_uploadedParallelToSun[1] = 0.0f;
    g_uploadedParallelToSun[2] = 1.0f;
    g_uploadedParallelRgb[0] = g_uploadedParallelRgb[1] = g_uploadedParallelRgb[2] = 0.0f;
    g_fpvShadowIgnore = {};
    g_liveLightToSpawnDesc.clear();
    g_claimedSpawnDescs.clear();
}

uint32_t QrayLights_GetLastUploadedLights(void)
{
    return g_lastUploadedLights;
}

uint32_t QrayLights_GetLastUploadedFogVolumes(void)
{
    return g_lastUploadedFogVolumes;
}

bool QrayLights_GetUploadedParallelSun(float outToSun[3], float outRgb[3])
{
    if (!g_hasUploadedParallelSun)
    {
        return false;
    }
    if (outToSun)
    {
        std::memcpy(outToSun, g_uploadedParallelToSun, sizeof(g_uploadedParallelToSun));
    }
    if (outRgb)
    {
        std::memcpy(outRgb, g_uploadedParallelRgb, sizeof(g_uploadedParallelRgb));
    }
    return true;
}

bool QrayLights_HasUploadedParallelSun(void)
{
    return g_hasUploadedParallelSun;
}

bool QrayLights_GetIgnoreFpvShadowLightId(uint64_t *outLightUniqueId)
{
    if (!g_fpvShadowIgnore.valid)
    {
        return false;
    }
    if (outLightUniqueId)
    {
        *outLightUniqueId = g_fpvShadowIgnore.uniqueID;
    }
    return true;
}
