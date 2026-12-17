#ifndef __QRAY_DYNAMICS_H__
#define __QRAY_DYNAMICS_H__

#include <stdint.h>
#include <vector>

struct EditorEmissiveLight;
struct viewDef_s;

// Translates all active Doom 3 dynamic entities (doors, movers, crates, MD5 NPCs, player/weapon)
// across 360 degrees (no frustum or portal culling) into QuakeRay QR_GEOMETRY_TYPE_DYNAMIC batches.
void QrayDynamics_PrepareOffscreenDynamicModels(struct viewDef_s *vd);
void QrayDynamics_PrepareFirstPersonViewerModels(struct viewDef_s *vd);
void QrayDynamics_UploadView(const struct viewDef_s *vd);
const std::vector<EditorEmissiveLight> &QrayDynamics_GetEmissiveLights(void);
void QrayDynamics_DestroyGpuResources(void);
void QrayDynamics_InvalidateDtalCache(void);
void QrayDynamics_InvalidateMaterialCache(void);
void QrayDynamics_ResetInstancedMeshes(void);
uint32_t QrayDynamics_GetLastUploadedSurfaces(void);
uint32_t QrayDynamics_GetLastUploadedFpvSurfaces(void);
uint32_t QrayDynamics_GetLastInstancedSurfaces(void);
uint32_t QrayDynamics_GetLastRigidCachedSurfaces(void);
uint32_t QrayDynamics_GetCachedRigidMeshCount(void);

#endif // __QRAY_DYNAMICS_H__
