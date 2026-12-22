#ifndef __QRAY_LIGHTS_H__
#define __QRAY_LIGHTS_H__

#include <stdint.h>

class idCVar;
struct viewDef_s;

extern idCVar r_qrayLightScale;

// Translates live Doom 3 viewLights (point, projected spotlight, parallel directional)
// into QuakeRay LightGrid / ReSTIR uploads with stable uniqueIDs, and Doom 3 fogLight
// volumes into metric QrFogVolume uploads via qrSetFogVolumes.
void QrayLights_UploadView(const struct viewDef_s *vd);
void QrayLights_Reset(void);
uint32_t QrayLights_GetLastUploadedLights(void);
uint32_t QrayLights_GetLastUploadedFogVolumes(void);
bool QrayLights_GetIgnoreFpvShadowLightId(uint64_t *outLightUniqueId);
bool QrayLights_GetUploadedParallelSun(float outToSun[3], float outRgb[3]);
bool QrayLights_HasUploadedParallelSun(void);

#endif // __QRAY_LIGHTS_H__
