#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/Image.h"
#include "renderer/Material.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/tr_local.h"
#include "renderer/qray/D3DynamicWinding.h"
#include "renderer/qray/D3SpatialHelpers.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayLights.h"
#include "renderer/qray/QrayScene.h"

#include <Scene.h>
#include <qray/qray.h>

#include <algorithm>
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
D3FpvShadowIgnoreCandidate g_fpvShadowIgnore{};
std::unordered_map<const idMaterial *, float> g_lightTransmittanceCache;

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

void TransformVectorByModelMatrix(const float mm[16], const idVec3 &v, float out[3])
{
    out[0] = mm[0] * v.x + mm[4] * v.y + mm[8] * v.z;
    out[1] = mm[1] * v.x + mm[5] * v.y + mm[9] * v.z;
    out[2] = mm[2] * v.x + mm[6] * v.y + mm[10] * v.z;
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

} // namespace

void QrayLights_UploadView(const struct viewDef_s *vd)
{
    g_lastUploadedLights = 0;
    g_fpvShadowIgnore = {};
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !vd || !vd->renderWorld)
    {
        return;
    }

    const float lightScale = std::max(0.0f, r_qrayLightScale.GetFloat());
    const bool uploadRegularLights = (lightScale > 0.0f);

    static std::unordered_map<const idRenderLightLocal *, const viewLight_t *> visibleLightMap;
    static std::vector<const idRenderLightLocal *> collectedLights;
    static std::vector<uint64_t> reachIds;
    static std::vector<float> reachMeters;
    static std::vector<D3FogVolumeCandidate> fogCandidates;
    static std::vector<QrFogVolume> selectedFogVolumes;

    visibleLightMap.clear();
    collectedLights.clear();
    reachIds.clear();
    reachMeters.clear();
    fogCandidates.clear();
    selectedFogVolumes.clear();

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

    bool hasParallel = false;
    float bestParallelScore = -1.0f;
    QrDirectionalLightUploadInfo bestParallelInfo{};
    float stackRegs[256];
    std::vector<float> heapRegs;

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
        if (viewId != 0 &&
            ((parms.suppressLightInViewID != 0 && parms.suppressLightInViewID == viewId) ||
             (parms.allowLightInViewID != 0 && parms.allowLightInViewID != viewId)))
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

        if (lightShader->IsFogLight())
        {
            float fogRgb[3] = {
                parms.shaderParms[SHADERPARM_RED],
                parms.shaderParms[SHADERPARM_GREEN],
                parms.shaderParms[SHADERPARM_BLUE],
            };
            float fogAlpha = parms.shaderParms[SHADERPARM_ALPHA];
            if (lightShader->GetNumStages() > 0 && regs)
            {
                const shaderStage_t *st = lightShader->GetStage(0);
                if (!st || regs[st->conditionRegister] == 0.0f)
                {
                    continue;
                }
                fogRgb[0] = regs[st->color.registers[0]];
                fogRgb[1] = regs[st->color.registers[1]];
                fogRgb[2] = regs[st->color.registers[2]];
                fogAlpha = regs[st->color.registers[3]];
            }

            float minsQu[3]{};
            float maxsQu[3]{};
            if (lightDef->frustumTris && !lightDef->frustumTris->bounds.IsCleared())
            {
                for (int a = 0; a < 3; ++a)
                {
                    minsQu[a] = lightDef->frustumTris->bounds[0][a];
                    maxsQu[a] = lightDef->frustumTris->bounds[1][a];
                }
            }
            else
            {
                const float rx = std::fabs(parms.lightRadius.x);
                const float ry = std::fabs(parms.lightRadius.y);
                const float rz = std::fabs(parms.lightRadius.z);
                minsQu[0] = origin.x - rx;
                minsQu[1] = origin.y - ry;
                minsQu[2] = origin.z - rz;
                maxsQu[0] = origin.x + rx;
                maxsQu[1] = origin.y + ry;
                maxsQu[2] = origin.z + rz;
            }

            QrFogVolume vol{};
            if (BuildD3FogVolumeMeters(minsQu, maxsQu, fogRgb, fogAlpha, kEditorUnitsPerMeter, vol))
            {
                D3FogVolumeCandidate cand{};
                cand.uniqueID = uniqueID;
                std::memcpy(cand.minsQu, minsQu, sizeof(minsQu));
                std::memcpy(cand.maxsQu, maxsQu, sizeof(maxsQu));
                cand.volume = vol;
                fogCandidates.push_back(cand);
            }
            continue;
        }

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

        if (parms.pointLight)
        {
            const float rx = std::fabs(parms.lightRadius.x);
            const float ry = std::fabs(parms.lightRadius.y);
            const float rz = std::fabs(parms.lightRadius.z);
            const float avgRUnits = std::max(16.0f, (rx + ry + rz) / 3.0f);
            const float maxRUnits = std::max(32.0f, std::max(rx, std::max(ry, rz)));
            const float avgRMeters = avgRUnits / kEditorUnitsPerMeter;
            const float maxRMeters = maxRUnits / kEditorUnitsPerMeter;

            const float powerScale = 0.50f * avgRMeters * avgRMeters * texTransmittance * lightScale;
            const float c0 = rgb[0] * powerScale;
            const float c1 = rgb[1] * powerScale;
            const float c2 = rgb[2] * powerScale;
            if ((c0 + c1 + c2) < 1e-4f)
            {
                continue;
            }

            QrSphericalLightUploadInfo info{};
            info.uniqueID = uniqueID;
            info.color = { { c0, c1, c2 } };
            info.position = { {
                origin.x / kEditorUnitsPerMeter,
                origin.y / kEditorUnitsPerMeter,
                origin.z / kEditorUnitsPerMeter,
            } };
            info.radius = std::clamp(avgRMeters * 0.03f, 0.04f, 0.18f);
            if (qrUploadSphericalLight(inst, &info) == QR_SUCCESS)
            {
                ++g_lastUploadedLights;
                reachIds.push_back(uniqueID);
                reachMeters.push_back(maxRMeters * 1.15f);
                ConsiderD3FpvShadowIgnoreLight(g_fpvShadowIgnore, isFirstPersonViewLight, false,
                                               c0 + c1 + c2, uniqueID);
            }
        }
        else
        {
            // Projected frustum spotlight: target/right/up are in local light coords, transformed by modelMatrix.
            float worldDir[3]{};
            TransformVectorByModelMatrix(lightDef->modelMatrix, parms.target, worldDir);
            const float targetLen = std::sqrt(worldDir[0] * worldDir[0] +
                                              worldDir[1] * worldDir[1] +
                                              worldDir[2] * worldDir[2]);
            if (!Normalize3(worldDir))
            {
                worldDir[0] = 1.0f;
                worldDir[1] = 0.0f;
                worldDir[2] = 0.0f;
            }

            const float coneExtent = std::max(parms.right.Length(), parms.up.Length());
            const float outerRad = std::clamp(
                std::atan2(std::max(1.0f, coneExtent), std::max(1.0f, targetLen)), 0.08f, 1.45f);
            const float innerRad = outerRad * 0.65f;
            const float reachM = std::max(64.0f, targetLen) / kEditorUnitsPerMeter;

            const float powerScale = 0.60f * reachM * reachM * texTransmittance * lightScale;
            const float c0 = rgb[0] * powerScale;
            const float c1 = rgb[1] * powerScale;
            const float c2 = rgb[2] * powerScale;
            if ((c0 + c1 + c2) < 1e-4f)
            {
                continue;
            }

            QrSpotLightUploadInfo info{};
            info.uniqueID = uniqueID;
            info.color = { { c0, c1, c2 } };
            info.position = { {
                origin.x / kEditorUnitsPerMeter,
                origin.y / kEditorUnitsPerMeter,
                origin.z / kEditorUnitsPerMeter,
            } };
            info.direction = { { worldDir[0], worldDir[1], worldDir[2] } };
            info.radius = std::clamp(reachM * 0.015f, 0.03f, 0.14f);
            info.angleInner = innerRad;
            info.angleOuter = outerRad;
            if (qrUploadSpotLight(inst, &info) == QR_SUCCESS)
            {
                ++g_lastUploadedLights;
                reachIds.push_back(uniqueID);
                reachMeters.push_back(reachM * 1.15f);
                ConsiderD3FpvShadowIgnoreLight(g_fpvShadowIgnore, isFirstPersonViewLight, true,
                                               c0 + c1 + c2, uniqueID);
            }
        }
    }

    if (hasParallel)
    {
        if (qrUploadDirectionalLight(inst, &bestParallelInfo) == QR_SUCCESS)
        {
            ++g_lastUploadedLights;
        }
    }

    qrSetLightGridReachOverrides(inst, reachIds.empty() ? nullptr : reachIds.data(),
                                 reachMeters.empty() ? nullptr : reachMeters.data(),
                                 static_cast<uint32_t>(reachIds.size()));

    const float camOriginQu[3] = {
        vd->renderView.vieworg.x,
        vd->renderView.vieworg.y,
        vd->renderView.vieworg.z,
    };
    SelectD3FogVolumes(fogCandidates, camOriginQu, selectedFogVolumes);
    qrSetFogVolumes(inst, static_cast<uint32_t>(selectedFogVolumes.size()),
                    selectedFogVolumes.empty() ? nullptr : selectedFogVolumes.data());
}

uint32_t QrayLights_GetLastUploadedLights(void)
{
    return g_lastUploadedLights;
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
