#ifndef __QRAY_GAMEPLAY_FX_H__
#define __QRAY_GAMEPLAY_FX_H__

#include <stdint.h>

struct drawSurf_s;

enum QrayGameplayFxCategory
{
    QRAY_GPFX_NONE = 0,
    QRAY_GPFX_SPARKS,
    QRAY_GPFX_FIRE,
    QRAY_GPFX_SHOTS,
    QRAY_GPFX_BLOOD,
    QRAY_GPFX_SMOKE,
};

// Gameplay effects replaced by QuakeRay GPU particles. Coordinates are in Doom 3 units.
int QrayGameplayFx_ClassifyName(const char *assetName, const char *materialName);
bool QrayGameplayFx_IsReplacedMaterial(const char *materialName, const char *contextName);
bool QrayGameplayFx_IsReplacedDrawSurf(const struct drawSurf_s *ds, const char *normMatName);
bool QrayGameplayFx_IsEffectParticleDrawSurf(const struct drawSurf_s *ds);

void QrayGameplayFx_Reset(void);

// Called from game code through idRenderWorld (units: Doom 3 world units).
void QrayGameplayFx_EmitParticleDecl(const char *declName, int startTime,
                                     const float origin[3], const float forward[3],
                                     const float up[3], bool oneShot, float scale);
void QrayGameplayFx_SpawnBurst(const char *assetName, const float origin[3],
                               const float forward[3], const float up[3], float scale);

#endif // __QRAY_GAMEPLAY_FX_H__
