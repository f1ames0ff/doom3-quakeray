#ifndef __QRAY_GAMEPLAY_FX_H__
#define __QRAY_GAMEPLAY_FX_H__

#include <stdint.h>

struct drawSurf_s;

// Keep this header C++11-safe: RenderWorld.cpp is built with -std=c++11 in
// the dhewm3 target and only needs the plain function declarations below.
// The inline helpers pull in C++20 SDK editor headers, so expose them only
// for C++20 translation units (d3_qray_runtime and tests).
#if __cplusplus >= 202002L
#include <qray/qray.h>
#include <EditorParticles.h>

// FX-07: gameplay emitters never bind a light style. They must explicitly opt
// out instead of relying on a zero-initialized lightStyleIndex (style 0) and
// must clear any previously sticky style fields.
inline void QrayGameplayFx_ResetGameplayEmitterLightStyle(QrParticleEmitterInfo &info)
{
    info.lightStyleIndex = QR_PARTICLE_NO_LIGHT_STYLE;
    info.lightStyleMode = QR_PARTICLE_LIGHT_STYLE_NONE;
    info.lightStyleThreshold = 0.0f;
    info.lightStyleCooldown = 0.0f;
}

// FX-08/FX-09: sparks/fire presets react to vector fields and media volumes
// and are quenched when entering liquid volumes.
inline void QrayGameplayFx_ApplySparkFireMediumFlags(EditorParticleEmitterDef &def)
{
    def.affectedByVectorFields = true;
    def.affectedByMedia = true;
    def.extinguishInLiquid = true;
}

// Quake 1 Host reference (new_blood = 2): liquid metaball blood droplets with
// pure linear dark-red pigments, shatter/stain flags and liquid-media buoyancy.
// woundLayer=false -> Hit Primary layer; woundLayer=true -> Gib/wound light layer.
inline void QrayGameplayFx_ApplyLiquidBloodPreset(EditorParticleEmitterDef &em, bool woundLayer)
{
    em.preset = EditorParticlePreset::Custom;
    em.renderMode = QR_GPU_PARTICLE_RENDER_LIQUID;
    em.coneHalfAngleDeg = woundLayer ? 41.25f : 27.5f;
    em.originJitterUnits = woundLayer ? 1.6f : 2.2f;
    for (int i = 0; i < 3; ++i)
    {
        em.spawnBoxHalfExtents[i] = 0.0f;
    }
    em.speedMinUnits = woundLayer ? 18.0f : 43.75f;
    em.speedMaxUnits = woundLayer ? 68.0f : 143.75f;
    em.sizeStartMinUnits = woundLayer ? 0.85f : 0.90f;
    em.sizeStartMaxUnits = woundLayer ? 1.40f : 1.475f;
    em.sizeEndScale = 0.90f;
    em.velocityStretch = 0.012f;
    em.lifetimeMin = woundLayer ? 12.0f : 13.5f;
    em.lifetimeMax = woundLayer ? 22.5f : 24.0f;
    em.gravityScale = 1.45f;
    em.drag = woundLayer ? 0.95f : 1.05f;
    em.restitution = 0.04f;
    em.friction = 0.94f;
    if (woundLayer)
    {
        em.colorStart[0] = 0.066f; em.colorStart[1] = 0.0f; em.colorStart[2] = 0.0f; em.colorStart[3] = 1.0f;
        em.colorEnd[0] = 0.026f; em.colorEnd[1] = 0.0f; em.colorEnd[2] = 0.0f; em.colorEnd[3] = 1.0f;
        em.stainRadiusUnits = 4.0f;
        em.stainOpacity = 0.50f;
        em.stainWetness = 0.85f;
    }
    else
    {
        em.colorStart[0] = 0.072f; em.colorStart[1] = 0.0f; em.colorStart[2] = 0.0f; em.colorStart[3] = 1.0f;
        em.colorEnd[0] = 0.028f; em.colorEnd[1] = 0.0f; em.colorEnd[2] = 0.0f; em.colorEnd[3] = 1.0f;
        em.stainRadiusUnits = 6.8f;
        em.stainOpacity = 0.68f;
        em.stainWetness = 0.92f;
    }
    em.emission = 0.0f;
    em.spinSpeed = 0.0f;
    em.collideWorld = true;
    em.restOnFloor = false;
    em.affectedByVectorFields = false;
    em.selfLit = false;
    em.additiveBlend = false;
    em.affectedByMedia = true;
    em.extinguishInLiquid = false;
    em.popOnLiquidExit = false;
    em.floatOnSurface = true;
    em.noFloorRestInLiquid = true;
    em.killOnCollision = false;
    em.killOnLiquidEntry = false;
    em.shatterOnCollision = true;
    em.softDepthFade = false;
    em.buoyancy = 1.95f;
    em.mediumDragScale = 2.0f;
    em.quenchRate = 2.2f;
    em.hazardDecayRate = 4.5f;
    em.entrySpeedRetention = 0.14f;
    em.mediumTurbulenceScale = 0.55f;
    em.leaveStain = true;
    em.stainKind = QR_SURFACE_STAIN_BLOOD;
    em.stainHeat = 0.0f;
    em.stainColor[0] = 0.068f;
    em.stainColor[1] = 0.0f;
    em.stainColor[2] = 0.0f;
    em.lightStyleAuto = false;
    em.lightStyleIndex = 0;
    em.lightStyleMode = QR_PARTICLE_LIGHT_STYLE_NONE;
}
#endif

bool QrayGameplayFx_IsReplacedDrawSurf(const struct drawSurf_s *ds, const char *normMatName);
bool QrayGameplayFx_IsEffectParticleDrawSurf(const struct drawSurf_s *ds);

void QrayGameplayFx_Reset(void);
void QrayGameplayFx_ReloadConfig(void);

// Semantic gameplay event API called from game code through idRenderWorld (Doom 3 units).
void QrayGameplayFx_Event(const char *eventName, const char *assetName,
                          const char *targetEntity, const char *targetClass,
                          const float origin[3], const float forward[3], const float up[3],
                          float scale);
void QrayGameplayFx_EmitParticleDecl(const char *declName, int startTime,
                                     const char *targetEntity, const char *targetClass,
                                     const float origin[3], const float forward[3],
                                     const float up[3], bool oneShot, float scale);

// Quake 1 Host-matched dual-layer liquid blood & flying chunk trails (Doom 3 units).
void QrayGameplayFx_SpawnBlood(const float originQu[3], const float dirOrNull[3],
                               const float surfNormalOrNull[3], int count, bool inLiquid,
                               bool allowScreenBlood);
void QrayGameplayFx_SpawnGibTrail(const float prevPosQu[3], const float currPosQu[3], bool heavy,
                                  bool inLiquid);

// Continuous liquid blood stream pouring from a freshly severed stump / limb cut cap.
inline float QrayGameplayFx_ScaleBleedDuration(float unit01)
{
    const float f = unit01 < 0.0f ? 0.0f : (unit01 > 1.0f ? 1.0f : unit01);
    return 1.0f + f * 2.0f;
}
void QrayGameplayFx_SpawnBloodStream(const float originQu[3], const float dirQu[3], int count,
                                     float speedMinQu, float speedMaxQu, bool heavy, bool inLiquid);

#endif // __QRAY_GAMEPLAY_FX_H__
