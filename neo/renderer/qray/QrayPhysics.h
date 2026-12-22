#ifndef __QRAY_PHYSICS_H__
#define __QRAY_PHYSICS_H__

#include <stddef.h>
#include <stdint.h>

#include <qray/qray.h>

struct EditorScene;
struct EditorSurface;
struct D3MaterialDef;
class idMaterial;
struct qrayGamePhysics_s;

void   QrayPhysics_Init(void);
void   QrayPhysics_Shutdown(void);
void   QrayPhysics_OnWorldLoaded(const EditorScene &scene);
void   QrayPhysics_OnWorldFreed(void);
void   QrayPhysics_OnStaticRebuild(void);
void   QrayPhysics_StepAndUpload(float dtSec, bool paused = false);
size_t QrayPhysics_GetWorldTriangleCount(void);
void   QrayPhysics_SetDrawCollisionBoxes(bool enabled);
bool   QrayPhysics_GetDrawCollisionBoxes(void);
void   QrayPhysics_SetDismemberEnabled(bool enabled);
bool   QrayPhysics_GetDismemberEnabled(void);
bool   QrayPhysics_ShouldIncludeWorldSurface(const EditorSurface &surf,
                                             const D3MaterialDef *matDef,
                                             const idMaterial *engineMat);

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
bool     QrayPhysics_GetEntityRagdollOrigin(int entityNum, float outOriginQu[3]);
bool     QrayPhysics_IsPointInLiquid(const float posQu[3]);
uint32_t QrayPhysics_GetRagdollSurfaceCount(int entityNum);
bool     QrayPhysics_GetRagdollSurface(int entityNum, uint32_t surfaceIndex, QrayRagdollSurface *out);

// Disjoint body chunks (limbs, gibs, weapon props) simulated by Jolt and rendered through
// the same QuakeRaySDK material pipeline as ragdolls.
struct QrayChunkSurfaceView {
    uint64_t        uniqueID = 0;
    uint64_t        meshKey = 0;        // stable resident BLAS key for SDK instancing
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
    int                            entityNum = -1;       // owner Doom 3 entity for shader registers
    uint32_t                       cluster = 0;          // world PVS cluster (0 = unknown)
    bool                           isFrozen = false;     // resting chunk promoted from dynamic pool
    const char *                   skinName = nullptr;   // owner custom skin decl name (may be null)
    const char *                   customShaderName = nullptr;
    // Snapshot of owner render entity state captured at spawn time; survives
    // full-dismemberment Hide()/entity-number reuse.
    float                          ownerOrigin[3] = { 0.0f, 0.0f, 0.0f };
    float                          ownerAxis[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    float                          ownerShaderParms[12] = {};
    int                            ownerTimeGroup = 0;
    int                            ownerAllowSurfaceInViewID = 0;
    int                            ownerSuppressSurfaceInViewID = 0;
    bool                           ownerWeaponDepthHack = false;
};

uint32_t QrayPhysics_GetChunkViewCount(void);
bool     QrayPhysics_GetChunkView(uint32_t index, QrayChunkView *out);

#endif // __QRAY_PHYSICS_H__
