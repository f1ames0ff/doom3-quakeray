#ifndef __QRAY_DYNAMICS_H__
#define __QRAY_DYNAMICS_H__

#include <cctype>
#include <cstring>
#include <stdint.h>
#include <vector>

class idCVar;
class idRenderWorldLocal;
struct D3CullingStats;
struct EditorEmissiveLight;
struct viewDef_s;

extern idCVar r_qrayDynMatBudgetMs;
extern idCVar r_qrayPrewarmDynamics;
extern idCVar r_qrayPrewarmBudgetMs;

// Pure FX-01 helpers (engine-free; shared with D3ParityTests.cpp).
// Rejects non-traced FX models: _beam, _sprite, _trail, _SmokeParticle_Snapshot_*, *.prt.
inline bool QrayDynamics_IsNonTracedFxModelName(const char *name)
{
    if (!name || name[0] == '\0')
    {
        return false;
    }
    auto ieq = [](const char *a, const char *b) {
        while (*a && *b)
        {
            if (std::tolower(static_cast<unsigned char>(*a)) !=
                std::tolower(static_cast<unsigned char>(*b)))
            {
                return false;
            }
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    if (ieq(name, "_beam") || ieq(name, "_sprite") || ieq(name, "_trail"))
    {
        return true;
    }
    const char *snapshot = "_SmokeParticle_Snapshot_";
    const size_t snapLen = std::strlen(snapshot);
    for (const char *p = name; *p; ++p)
    {
        size_t i = 0;
        for (; i < snapLen; ++i)
        {
            const unsigned char c = static_cast<unsigned char>(p[i]);
            if (c == 0 ||
                std::tolower(c) != std::tolower(static_cast<unsigned char>(snapshot[i])))
            {
                break;
            }
        }
        if (i == snapLen)
        {
            return true;
        }
    }
    const size_t len = std::strlen(name);
    if (len >= 4)
    {
        const char *tail = name + len - 4;
        return std::tolower(static_cast<unsigned char>(tail[0])) == '.' &&
               std::tolower(static_cast<unsigned char>(tail[1])) == 'p' &&
               std::tolower(static_cast<unsigned char>(tail[2])) == 'r' &&
               std::tolower(static_cast<unsigned char>(tail[3])) == 't';
    }
    return false;
}

// FX-01: Deform types that must never be sent through qrUploadGeometry.
// Mirrors deform_t: DFRM_SPRITE=1, DFRM_TUBE=2, DFRM_FLARE=3, DFRM_PARTICLE=7, DFRM_PARTICLE2=8.
inline bool QrayDynamics_IsNonTracedFxDeform(int deform)
{
    return deform == 1 || deform == 2 || deform == 3 || deform == 7 || deform == 8;
}

// FX-02: Only dynamic brush/mover entities (DM_STATIC static-source movable brushes) may set
// QR_GEOMETRY_UPLOAD_RECEIVE_DECALS_BIT. Skinned actors/ragdolls, continuous/cached models and
// first-person viewer weapons must not.
inline bool QrayDynamics_ShouldReceiveDecals(bool isDmStaticModel, bool isSkinnedOrCachedModel,
                                             int allowSurfaceInViewID, bool weaponDepthHack)
{
    return isDmStaticModel && !isSkinnedOrCachedModel && allowSurfaceInViewID == 0 &&
           !weaponDepthHack;
}

// Wet raw-flesh cut surface: maps specular-derived roughness into a glossy wet-flesh range.
inline float QrayDynamics_MakeWetMeatCapRoughness(float rawRoughness)
{
    const float f = rawRoughness < 0.0f ? 0.0f : (rawRoughness > 1.0f ? 1.0f : rawRoughness);
    return 0.10f + f * 0.18f;
}

// Translates active Doom 3 dynamic entities (doors, movers, crates, MD5 NPCs, player/weapon)
// across 360 degrees (portal-connected, with optional radial culling for small details and
// distant offscreen entities/DTAL) into QuakeRay QR_GEOMETRY_TYPE_DYNAMIC batches.
void QrayDynamics_PrepareOffscreenDynamicModels(struct viewDef_s *vd);
void QrayDynamics_PrepareFirstPersonViewerModels(struct viewDef_s *vd);
void QrayDynamics_PrewarmWorld(const idRenderWorldLocal *rw);
void QrayDynamics_UploadView(const struct viewDef_s *vd, D3CullingStats *stats = nullptr);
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
bool QrayDynamics_CanBuildDynamicMaterial(void);
void QrayDynamics_RecordDynamicMaterialBuild(double durationMs);

#endif // __QRAY_DYNAMICS_H__
