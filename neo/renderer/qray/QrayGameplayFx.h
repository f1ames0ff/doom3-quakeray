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

#endif // __QRAY_GAMEPLAY_FX_H__
