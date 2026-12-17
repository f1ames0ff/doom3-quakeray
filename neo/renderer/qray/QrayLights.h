#ifndef __QRAY_LIGHTS_H__
#define __QRAY_LIGHTS_H__

#include <stdint.h>

class idCVar;
struct viewDef_s;

extern idCVar r_qrayLightScale;

// Translates live Doom 3 viewLights (point, projected spotlight, parallel directional)
// into QuakeRay LightGrid / ReSTIR uploads with stable uniqueIDs.
void QrayLights_UploadView(const struct viewDef_s *vd);
uint32_t QrayLights_GetLastUploadedLights(void);
bool QrayLights_GetIgnoreFpvShadowLightId(uint64_t *outLightUniqueId);

#endif // __QRAY_LIGHTS_H__
