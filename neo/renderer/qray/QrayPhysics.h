#ifndef __QRAY_PHYSICS_H__
#define __QRAY_PHYSICS_H__

#include <stddef.h>
#include <stdint.h>

#include <qray/qray.h>

struct EditorScene;
struct qrayGamePhysics_s;

void   QrayPhysics_Init(void);
void   QrayPhysics_Shutdown(void);
void   QrayPhysics_OnWorldLoaded(const EditorScene &scene);
void   QrayPhysics_OnWorldFreed(void);
void   QrayPhysics_StepAndUpload(float dtSec);
size_t QrayPhysics_GetWorldTriangleCount(void);
void   QrayPhysics_SetDrawCollisionBoxes(bool enabled);
bool   QrayPhysics_GetDrawCollisionBoxes(void);

// Game module bridge (Qt-style function table passed through gameImport_t).
const struct qrayGamePhysics_s *QrayPhysics_GetGameBridge(void);

// Ragdoll render bridge used by QrayDynamics to draw Jolt-skinned surfaces
// through the normal Doom 3 material pipeline.
struct QrayRagdollSurface {
    uint32_t       meshIndex = 0;      // Doom 3 MD5 mesh index (modelSurface_t::id)
    const char *   materialName = nullptr;
    const QrVertex *vertices = nullptr;
    uint32_t       numVertices = 0;
    const uint32_t *indices = nullptr;
    uint32_t       numIndices = 0;
    float          offsetQu[3] = { 0.0f, 0.0f, 0.0f };
    bool           meatCap = false;
};

bool     QrayPhysics_IsEntityRagdoll(int entityNum);
uint32_t QrayPhysics_GetRagdollSurfaceCount(int entityNum);
bool     QrayPhysics_GetRagdollSurface(int entityNum, uint32_t surfaceIndex, QrayRagdollSurface *out);

// Disjoint body chunks (limbs, gibs, weapon props) simulated by Jolt and rendered through
// the same QuakeRaySDK material pipeline as ragdolls.
struct QrayChunkSurfaceView {
    uint64_t        uniqueID = 0;
    const char *    materialName = nullptr;
    const QrVertex *vertices = nullptr; // local to chunk COM, Doom 3 units
    uint32_t        numVertices = 0;
    const uint32_t *indices = nullptr;
    uint32_t        numIndices = 0;
    bool            meatCap = false;
};

struct QrayChunkView {
    QrTransform                    transform{};
    const QrayChunkSurfaceView *   surfaces = nullptr;
    uint32_t                       numSurfaces = 0;
};

uint32_t QrayPhysics_GetChunkViewCount(void);
bool     QrayPhysics_GetChunkView(uint32_t index, QrayChunkView *out);

#endif // __QRAY_PHYSICS_H__
