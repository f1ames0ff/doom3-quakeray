#ifndef __QRAY_FOG_H__
#define __QRAY_FOG_H__

#include <stdint.h>

struct viewDef_s;

// Converts live Doom 3 fog-light entities (fogLight materials) into QuakeRay local
// fog volumes (qrSetFogVolumes) and keeps the persistent set in sync with the world.
void QrayFog_UploadView(const struct viewDef_s *vd);
void QrayFog_Reset(void);
uint32_t QrayFog_GetLastUploadedFogVolumes(void);

#endif // __QRAY_FOG_H__
