#ifndef __QRAY_GAMEPLAY_FX_H__
#define __QRAY_GAMEPLAY_FX_H__

#include <stdint.h>

struct drawSurf_s;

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

#endif // __QRAY_GAMEPLAY_FX_H__
