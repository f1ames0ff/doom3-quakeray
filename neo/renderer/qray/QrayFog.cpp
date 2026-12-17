#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/Material.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/tr_local.h"
#include "renderer/qray/D3Fog.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayFog.h"

#include <qray/qray.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

idCVar r_qrayMapFogVolumesCvar("r_qrayMapFogVolumes", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                               "Translate live Doom 3 fog-light entities into QuakeRay local fog volumes");

namespace
{

struct FogCandidate
{
    QrFogVolume volume{};
    float distanceSq = 0.0f;
    int order = 0;
};

QrInstance g_fogInstance = nullptr;
QrFogVolume g_lastFogVolumes[QR_MAX_FOG_VOLUMES] = {};
uint32_t g_lastFogVolumeCount = 0;
bool g_fogNeedsSync = true;

float DistanceSqToVolume(const QrFogVolume &v, const float origin[3])
{
    float distSq = 0.0f;
    for (int axis = 0; axis < 3; ++axis)
    {
        const float lo = std::min(v.pointA.data[axis], v.pointB.data[axis]);
        const float hi = std::max(v.pointA.data[axis], v.pointB.data[axis]);
        const float d = origin[axis] < lo ? (lo - origin[axis])
                                          : (origin[axis] > hi ? (origin[axis] - hi) : 0.0f);
        distSq += d * d;
    }
    return distSq;
}

bool SameFogVolume(const QrFogVolume &a, const QrFogVolume &b)
{
    return std::memcmp(&a, &b, sizeof(QrFogVolume)) == 0;
}

bool FogSetChanged(const std::vector<FogCandidate> &candidates, uint32_t count)
{
    if (g_lastFogVolumeCount != count)
    {
        return true;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!SameFogVolume(candidates[i].volume, g_lastFogVolumes[i]))
        {
            return true;
        }
    }
    return false;
}

bool IsFogLightMaterial(const idMaterial *shader)
{
    return shader && shader->IsFogLight() && !shader->IsBlendLight() &&
           !shader->IsAmbientLight() && shader->Spectrum() == 0;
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

void EvaluateFogLightColor(const idMaterial *shader, const float *regs,
                           const renderLight_t &parms, float outRgb[3], float &outAlpha)
{
    outRgb[0] = outRgb[1] = outRgb[2] = 0.0f;
    outAlpha = 1.0f;

    if (shader && regs && shader->GetNumStages() > 0)
    {
        const shaderStage_t *stage = nullptr;
        for (int s = 0; s < shader->GetNumStages(); ++s)
        {
            const shaderStage_t *candidate = shader->GetStage(s);
            if (candidate && regs[candidate->conditionRegister])
            {
                stage = candidate;
                break;
            }
        }
        if (!stage)
        {
            stage = shader->GetStage(0);
        }
        if (stage)
        {
            outRgb[0] = regs[stage->color.registers[0]];
            outRgb[1] = regs[stage->color.registers[1]];
            outRgb[2] = regs[stage->color.registers[2]];
            outAlpha = regs[stage->color.registers[3]];
            if (std::isfinite(outRgb[0]) && std::isfinite(outRgb[1]) && std::isfinite(outRgb[2]))
            {
                return;
            }
        }
    }

    outRgb[0] = std::max(0.0f, parms.shaderParms[SHADERPARM_RED]);
    outRgb[1] = std::max(0.0f, parms.shaderParms[SHADERPARM_GREEN]);
    outRgb[2] = std::max(0.0f, parms.shaderParms[SHADERPARM_BLUE]);
    outAlpha = 1.0f;
}

} // namespace

void QrayFog_Reset(void)
{
    if (QrInstance inst = QrayBackend_GetInstance())
    {
        qrSetFogVolumes(inst, 0, nullptr);
    }
    g_fogInstance = nullptr;
    g_lastFogVolumeCount = 0;
    g_fogNeedsSync = true;
    std::memset(g_lastFogVolumes, 0, sizeof(g_lastFogVolumes));
}

void QrayFog_UploadView(const struct viewDef_s *vd)
{
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst)
    {
        QrayFog_Reset();
        return;
    }
    if (g_fogInstance != inst)
    {
        g_fogInstance = inst;
        g_lastFogVolumeCount = 0;
        g_fogNeedsSync = true;
    }

    const bool enabled = r_qrayMapFogVolumesCvar.GetBool() && vd && vd->renderWorld &&
                         !r_skipFogLights.GetBool();
    std::vector<FogCandidate> candidates;
    if (enabled)
    {
        const float *cameraUnits = &vd->renderView.vieworg.x;
        const float cameraMeters[3] = {
            cameraUnits[0] / d3fog::kUnitsPerMeter,
            cameraUnits[1] / d3fog::kUnitsPerMeter,
            cameraUnits[2] / d3fog::kUnitsPerMeter,
        };
        const idRenderWorldLocal *rw = vd->renderWorld;
        float stackRegs[256];
        std::vector<float> heapRegs;

        for (int i = 0; i < rw->lightDefs.Num(); ++i)
        {
            const idRenderLightLocal *lightDef = rw->lightDefs[i];
            if (!lightDef)
            {
                continue;
            }
            if ((lightDef->references == nullptr && lightDef->areaNum < 0) ||
                !LightTouchesConnectedArea(vd, lightDef))
            {
                continue;
            }
            const idMaterial *lightShader = lightDef->lightShader;
            if (!IsFogLightMaterial(lightShader))
            {
                continue;
            }
            const renderLight_t &parms = lightDef->parms;
            const int viewId = vd->renderView.viewID;
            if (!r_skipSuppress.GetBool() && viewId != 0 &&
                ((parms.suppressLightInViewID != 0 && parms.suppressLightInViewID == viewId) ||
                 (parms.allowLightInViewID != 0 && parms.allowLightInViewID != viewId)))
            {
                continue;
            }

            const float *regs = lightShader->ConstantRegisters();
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
                    lightShader->EvaluateRegisters(evalRegs, parms.shaderParms, vd,
                                                   parms.referenceSound);
                    regs = evalRegs;
                }
            }

            float rgb[3];
            float stageAlpha = 1.0f;
            EvaluateFogLightColor(lightShader, regs, parms, rgb, stageAlpha);
            if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2]) ||
                rgb[0] < 0.0f || rgb[1] < 0.0f || rgb[2] < 0.0f)
            {
                continue;
            }

            float boundsMin[3];
            float boundsMax[3];
            if (lightDef->frustumTris && !lightDef->frustumTris->bounds.IsCleared())
            {
                for (int axis = 0; axis < 3; ++axis)
                {
                    boundsMin[axis] = lightDef->frustumTris->bounds[0][axis];
                    boundsMax[axis] = lightDef->frustumTris->bounds[1][axis];
                }
            }
            else if (parms.pointLight)
            {
                float rot[3][3];
                for (int r = 0; r < 3; ++r)
                {
                    for (int c = 0; c < 3; ++c)
                    {
                        rot[r][c] = parms.axis[r][c];
                    }
                }
                const float origin[3] = { parms.origin.x, parms.origin.y, parms.origin.z };
                const float radius[3] = { parms.lightRadius.x, parms.lightRadius.y,
                                          parms.lightRadius.z };
                if (!d3fog::ComputeLightBoxBounds(origin, rot, radius, boundsMin, boundsMax))
                {
                    continue;
                }
            }
            else
            {
                continue;
            }

            D3FogZoneMeters zone;
            if (!d3fog::BuildFogZoneMeters(boundsMin, boundsMax, rgb, stageAlpha, zone))
            {
                continue;
            }

            QrFogVolume volume{};
            for (int axis = 0; axis < 3; ++axis)
            {
                volume.pointA.data[axis] = zone.pointA[axis];
                volume.pointB.data[axis] = zone.pointB[axis];
                volume.color.data[axis] = zone.color[axis];
            }
            volume.halfExtinctionDistance = zone.halfExtinctionDistance;
            volume.softface = zone.softface;

            FogCandidate candidate;
            candidate.volume = volume;
            candidate.distanceSq = DistanceSqToVolume(volume, cameraMeters);
            candidate.order = i;
            candidates.push_back(candidate);
        }
    }

    std::sort(candidates.begin(), candidates.end(), [](const FogCandidate &a, const FogCandidate &b) {
        if (a.distanceSq != b.distanceSq)
        {
            return a.distanceSq < b.distanceSq;
        }
        return a.order < b.order;
    });
    if (candidates.size() > QR_MAX_FOG_VOLUMES)
    {
        candidates.resize(QR_MAX_FOG_VOLUMES);
    }
    std::sort(candidates.begin(), candidates.end(), [](const FogCandidate &a, const FogCandidate &b) {
        return a.order < b.order;
    });

    const uint32_t count = static_cast<uint32_t>(candidates.size());
    if (!g_fogNeedsSync && !FogSetChanged(candidates, count))
    {
        return;
    }

    QrFogVolume volumes[QR_MAX_FOG_VOLUMES] = {};
    for (uint32_t i = 0; i < count; ++i)
    {
        volumes[i] = candidates[i].volume;
    }
    const QrResult result = qrSetFogVolumes(inst, count, count > 0 ? volumes : nullptr);
    if (result == QR_SUCCESS)
    {
        g_lastFogVolumeCount = count;
        for (uint32_t i = 0; i < count; ++i)
        {
            g_lastFogVolumes[i] = volumes[i];
        }
        g_fogNeedsSync = false;
    }
}

uint32_t QrayFog_GetLastUploadedFogVolumes(void)
{
    return g_lastFogVolumeCount;
}
