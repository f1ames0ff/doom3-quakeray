#ifndef __QRAY_LIGHTS_H__
#define __QRAY_LIGHTS_H__

#include <stdint.h>
#include <vector>

class idCVar;
struct D3CullingStats;
struct viewDef_s;

extern idCVar r_qrayLightScale;

// Translates live Doom 3 viewLights (point, projected spotlight, parallel directional)
// into QuakeRay LightGrid / ReSTIR uploads with stable uniqueIDs and unified reach overrides.
void QrayLights_UploadView(const struct viewDef_s *vd,
                           std::vector<uint64_t> *sharedReachIds = nullptr,
                           std::vector<float> *sharedReachMeters = nullptr,
                           D3CullingStats *stats = nullptr);
uint32_t QrayLights_GetLastUploadedLights(void);
bool QrayLights_GetIgnoreFpvShadowLightId(uint64_t *outLightUniqueId);

#endif // __QRAY_LIGHTS_H__
