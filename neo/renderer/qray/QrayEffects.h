#ifndef __QRAY_EFFECTS_H__
#define __QRAY_EFFECTS_H__

#include <stdint.h>

struct D3CullingStats;
struct viewDef_s;

// Uploads rasterized world effects in strict ordering:
//   1. Impact decals & monster overlays (excluding fake ground blob shadows)
//   2. 3D in-world GUI surfaces & live RoQ video screens
//   3. Sprites, beams, particles, volumetric smoke, and translucent world FX
//   4. Distortions (heat haze / shockwaves)
void QrayEffects_UploadView(const struct viewDef_s *vd, D3CullingStats *stats = nullptr);
void QrayEffects_DestroyGpuResources(void);
uint32_t QrayEffects_GetLastUploadedEffects(void);

#endif // __QRAY_EFFECTS_H__
