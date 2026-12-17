#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/QrayGamePhysics.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayGameplayFx.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayScene.h"
#include "renderer/qray/QrayStains.h"
#include "renderer/qray/D3Model.h"

#include <EditorSpatial.h>
#include <Scene.h>
#include <qray/dismember_preset.h>
#include <qray/mesh_cut.h>
#include <qray/physics.h>
#include <qray/qray.h>
#include <qray/rig.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

idCVar r_qrayPhysics("r_qrayPhysics", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                     "enable QuakeRay Jolt physics core & dismemberment bridge");

namespace
{

bool g_initialized = false;
bool g_cmdRegistered = false;
bool g_drawCollisionBoxes = false;
size_t g_worldTris = 0;

struct RigSurfaceMeta
{
    uint32_t meshIndex = 0u;
    uint32_t firstVert = 0u;
    uint32_t numVerts = 0u;
    std::string materialName;
    std::vector<uint32_t> indices;
};

struct RagdollRigAsset
{
    std::string path;
    qr_rig_t *rig = nullptr;
    std::vector<QrVertex> templateVerts;
    std::vector<RigSurfaceMeta> surfaces;
    std::vector<qr_cut_surf_in_t> cutSurfaces;
    std::vector<float> refPositions;
    bool hasPreset = false;
    qr_dismember_preset_t preset{};

    ~RagdollRigAsset()
    {
        if (rig)
        {
            QR_Rig_Free(rig);
            rig = nullptr;
        }
    }
};

struct ActiveRagdoll
{
    int entnum = -1;
    int skinToken = 0;
    RagdollRigAsset *asset = nullptr;
};

struct CollectedChunkView
{
    QrayChunkView view{};
    std::vector<QrayChunkSurfaceView> surfaces;
};

struct EntitySkinOverride
{
    int entityNum = -1;
    std::string skinName;
    std::string customShaderName;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float axis[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    float shaderParms[12] = {};
    int timeGroup = 0;
    int allowSurfaceInViewID = 0;
    int suppressSurfaceInViewID = 0;
    bool weaponDepthHack = false;
};

struct ActiveChunkSnapshot
{
    double age = -1.0;
    const void *modelKey = nullptr;
    float posQu[3] = { 0.0f, 0.0f, 0.0f };
};

struct FrozenChunkSnapshot
{
    uint32_t slotId = 0u;
    const void *modelKey = nullptr;
    float posQu[3] = { 0.0f, 0.0f, 0.0f };
};

struct ChunkSpawnSnapshot
{
    std::array<ActiveChunkSnapshot, QR_MAX_ACTIVE_CHUNKS> active{};
    std::vector<FrozenChunkSnapshot> frozen;
};

constexpr const char *kQrayMeatMaterialName = "models/gibs/pork";
constexpr int kMaxChunkBloodBurstsPerFrame = 16;
constexpr int kMaxChunkBloodStainsPerFrame = 6;
constexpr int kMaxChunkBloodProbesPerFrame = 8;
constexpr int kMaxChunkSpawnBurstsPerCall = 8;

std::unordered_map<std::string, std::unique_ptr<RagdollRigAsset>> g_ragdollRigs;
std::unordered_map<int, ActiveRagdoll> g_activeRagdolls;
std::unordered_map<int, EntitySkinOverride> g_entitySkinOverrides;
int g_nextEntitySkinToken = 1;
std::vector<CollectedChunkView> g_chunkViews;
uint32_t g_chunkBloodSeedCounter = 1u;

void EmitChunkBloodBurst(const float originQu[3], const float dir[3], float scale);

ChunkSpawnSnapshot SnapshotChunkSpawns(void)
{
    ChunkSpawnSnapshot snapshot;
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) != 0 && chunk.active != 0)
        {
            ActiveChunkSnapshot &entry = snapshot.active[slot];
            entry.age = chunk.age_sec;
            entry.modelKey = chunk.model_key;
            std::copy_n(chunk.curr_pos_qu, 3, entry.posQu);
        }
    }
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    snapshot.frozen.reserve(frozenCount);
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0)
        {
            FrozenChunkSnapshot entry;
            entry.slotId = chunk.slot_id;
            entry.modelKey = chunk.model_key;
            std::copy_n(chunk.curr_pos_qu, 3, entry.posQu);
            snapshot.frozen.push_back(entry);
        }
    }
    return snapshot;
}

bool SnapshotChunkMatches(const void *modelKey, const float posQu[3], const float otherPosQu[3])
{
    if (modelKey == nullptr)
    {
        return false;
    }
    const float dx = posQu[0] - otherPosQu[0];
    const float dy = posQu[1] - otherPosQu[1];
    const float dz = posQu[2] - otherPosQu[2];
    return dx * dx + dy * dy + dz * dz <= 64.0f;
}

void EmitNewChunkBloodBursts(const ChunkSpawnSnapshot &before)
{
    static const float kUp[3] = { 0.0f, 0.0f, 1.0f };
    int burstBudget = kMaxChunkSpawnBurstsPerCall;

    std::unordered_set<uint32_t> beforeFrozenIds;
    beforeFrozenIds.reserve(before.frozen.size() * 2u + 1u);
    for (const FrozenChunkSnapshot &entry : before.frozen)
    {
        beforeFrozenIds.insert(entry.slotId);
    }

    std::unordered_set<uint32_t> afterFrozenIds;
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    afterFrozenIds.reserve(frozenCount * 2u + 1u);
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0)
        {
            afterFrozenIds.insert(chunk.slot_id);
        }
    }

    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS && burstBudget > 0; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) == 0 || !chunk.active)
        {
            continue;
        }
        const ActiveChunkSnapshot &prev = before.active[slot];
        bool isNewChunk = chunk.age_sec <= 1e-6 && (prev.age < 0.0 || prev.age > 1e-6);
        if (!isNewChunk && chunk.age_sec <= 1e-6 && prev.age >= 0.0 && prev.age <= 1e-6)
        {
            // Same-tick slot reuse can leave both ages at zero; distinguish by identity.
            isNewChunk = prev.modelKey != chunk.model_key ||
                         !SnapshotChunkMatches(chunk.model_key, chunk.curr_pos_qu, prev.posQu);
        }
        if (!isNewChunk || chunk.is_weapon_prop)
        {
            continue;
        }
        bool wasThawed = false;
        for (const FrozenChunkSnapshot &entry : before.frozen)
        {
            if (afterFrozenIds.find(entry.slotId) != afterFrozenIds.end())
            {
                continue;
            }
            if (entry.modelKey == chunk.model_key &&
                SnapshotChunkMatches(chunk.model_key, entry.posQu, chunk.curr_pos_qu))
            {
                wasThawed = true;
                break;
            }
        }
        if (wasThawed)
        {
            continue;
        }
        EmitChunkBloodBurst(chunk.curr_pos_qu, kUp, 0.85f);
        --burstBudget;
    }

    for (uint32_t i = 0u; i < frozenCount && burstBudget > 0; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) == 0 || !chunk.active ||
            chunk.is_weapon_prop)
        {
            continue;
        }
        if (beforeFrozenIds.find(chunk.slot_id) != beforeFrozenIds.end())
        {
            continue;
        }
        // AllocateChunkSlot freezes the oldest active chunk when the dynamic pool
        // is full; that creates a new frozen slot_id for an old chunk. Do not
        // spray blood from evictions of already-existing active chunks.
        bool wasEvictedOldChunk = false;
        for (const ActiveChunkSnapshot &entry : before.active)
        {
            if (entry.age < 0.0)
            {
                continue;
            }
            if (entry.modelKey == chunk.model_key &&
                SnapshotChunkMatches(chunk.model_key, entry.posQu, chunk.curr_pos_qu))
            {
                wasEvictedOldChunk = true;
                break;
            }
        }
        if (wasEvictedOldChunk)
        {
            continue;
        }
        EmitChunkBloodBurst(chunk.curr_pos_qu, kUp, 0.85f);
        --burstBudget;
    }
}

int StoreEntitySkin(int entnum, const qrayGameRagdollSpawn_t *in)
{
    if (!in || entnum < 0)
    {
        return 0;
    }
    if (g_nextEntitySkinToken <= 0)
    {
        g_entitySkinOverrides.clear();
        g_nextEntitySkinToken = 1;
    }
    const int token = g_nextEntitySkinToken++;
    EntitySkinOverride &overrideInfo = g_entitySkinOverrides[token];
    overrideInfo.entityNum = entnum;
    overrideInfo.skinName = (in->skinName && in->skinName[0]) ? in->skinName : "";
    overrideInfo.customShaderName =
        (in->customShaderName && in->customShaderName[0]) ? in->customShaderName : "";
    for (int i = 0; i < 3; ++i)
    {
        overrideInfo.origin[i] = std::isfinite(in->ownerOrigin[i]) ? in->ownerOrigin[i] : 0.0f;
    }
    for (int i = 0; i < 9; ++i)
    {
        overrideInfo.axis[i] = std::isfinite(in->ownerAxis[i]) ? in->ownerAxis[i] : (i % 4 == 0 ? 1.0f : 0.0f);
    }
    for (int i = 0; i < 12; ++i)
    {
        overrideInfo.shaderParms[i] =
            std::isfinite(in->ownerShaderParms[i]) ? in->ownerShaderParms[i] : 0.0f;
    }
    overrideInfo.timeGroup = in->ownerTimeGroup;
    overrideInfo.allowSurfaceInViewID = in->ownerAllowSurfaceInViewID;
    overrideInfo.suppressSurfaceInViewID = in->ownerSuppressSurfaceInViewID;
    overrideInfo.weaponDepthHack = in->ownerWeaponDepthHack != 0;
    return token;
}

void DiscardEntitySkinToken(int token)
{
    if (token > 0)
    {
        g_entitySkinOverrides.erase(token);
    }
}

void PruneEntitySkinOverrides(void)
{
    if (g_entitySkinOverrides.size() <= 4096u)
    {
        return;
    }
    std::unordered_set<int> usedTokens;
    usedTokens.reserve(256u);
    for (const auto &kv : g_activeRagdolls)
    {
        if (kv.second.skinToken > 0)
        {
            usedTokens.insert(kv.second.skinToken);
        }
    }
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) != 0 && chunk.active != 0)
        {
            usedTokens.insert(chunk.skinnum);
        }
    }
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0)
        {
            usedTokens.insert(chunk.skinnum);
        }
    }
    for (auto it = g_entitySkinOverrides.begin(); it != g_entitySkinOverrides.end();)
    {
        if (usedTokens.find(it->first) == usedTokens.end())
        {
            it = g_entitySkinOverrides.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

float QrayWeaponImpulseScale(int weaponClass, void *)
{
    switch (weaponClass)
    {
    case QRAY_WPN_BULLET:
        return 0.75f;
    case QRAY_WPN_SHOTGUN:
        return 1.0f;
    case QRAY_WPN_MELEE:
        return 0.85f;
    case QRAY_WPN_EXPLOSIVE:
        return 1.35f;
    case QRAY_WPN_FULL:
        return 1.5f;
    default:
        return 1.0f;
    }
}

int QrayComputeSeverCount(int weaponClass, float damage, uint32_t, int isLarge, int hasQuad,
                          int remainingParts, void *)
{
    if (remainingParts <= 0)
    {
        return 0;
    }
    const float scaledDamage = damage * (hasQuad ? 2.0f : 1.0f);
    int severCount = 0;
    switch (weaponClass)
    {
    case QRAY_WPN_SHOTGUN:
        severCount = (scaledDamage >= 90.0f) ? 2 : 1;
        break;
    case QRAY_WPN_EXPLOSIVE:
        severCount = 4;
        break;
    case QRAY_WPN_FULL:
        severCount = remainingParts;
        break;
    case QRAY_WPN_MELEE:
        severCount = 1;
        break;
    case QRAY_WPN_BULLET:
        severCount = (scaledDamage >= 20.0f) ? 1 : 0;
        break;
    default:
        severCount = (scaledDamage >= 140.0f) ? 4
                   : (scaledDamage >= 90.0f)  ? 3
                   : (scaledDamage >= 50.0f)  ? 2
                   : (scaledDamage >= 25.0f)  ? 1
                                              : 0;
        break;
    }
    if (isLarge && weaponClass != QRAY_WPN_FULL)
    {
        severCount = std::min(severCount, 2);
    }
    return std::min(severCount, remainingParts);
}

uint32_t QrayClassifyHit(int weaponClass, float damage, int hasQuad, void *)
{
    uint32_t flags = 0u;
    const float scaledDamage = damage * (hasQuad ? 2.0f : 1.0f);
    if (weaponClass == QRAY_WPN_EXPLOSIVE)
    {
        flags |= QR_PHYSICS_HIT_EXPLOSION | QR_PHYSICS_HIT_HEAVY_SEVER;
    }
    else if (weaponClass == QRAY_WPN_FULL)
    {
        flags |= QR_PHYSICS_HIT_HEAVY_SEVER;
    }
    else if (weaponClass == QRAY_WPN_SHOTGUN || scaledDamage >= 35.0f)
    {
        flags |= QR_PHYSICS_HIT_WALL_PIN;
        if (scaledDamage >= 35.0f)
        {
            flags |= QR_PHYSICS_HIT_HEAVY_SEVER;
        }
    }
    else if (weaponClass == QRAY_WPN_MELEE || weaponClass == QRAY_WPN_BULLET)
    {
        flags |= QR_PHYSICS_HIT_WALL_PIN;
    }
    return flags;
}

std::string NormalizeModelPathKey(const char *path)
{
    std::string key = path ? path : "";
    for (char &c : key)
    {
        if (c == '\\')
        {
            c = '/';
        }
        else if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return key;
}

RagdollRigAsset *FindRagdollAssetByKey(const void *key)
{
    if (!key)
    {
        return nullptr;
    }
    for (const auto &entry : g_ragdollRigs)
    {
        if (entry.second.get() == key)
        {
            return entry.second.get();
        }
    }
    return nullptr;
}

RagdollRigAsset *GetOrLoadRagdollAsset(const char *modelPath)
{
    if (!modelPath || modelPath[0] == '\0')
    {
        return nullptr;
    }
    const std::string key = NormalizeModelPathKey(modelPath);
    const auto existing = g_ragdollRigs.find(key);
    if (existing != g_ragdollRigs.end())
    {
        return existing->second.get();
    }

    D3ParsedMd5Rig md5;
    std::string err;
    if (!LoadD3Md5RigFromAssets(&QrayScene_GetAssets(), key, md5, err))
    {
        if (common)
        {
            common->Warning("QuakeRay Physics: cannot load MD5 rig '%s': %s", key.c_str(), err.c_str());
        }
        return nullptr;
    }

    std::unique_ptr<RagdollRigAsset> asset(new RagdollRigAsset);
    asset->path = key;
    asset->rig = BuildD3Md5QrRigPosed(md5, nullptr, 0u);
    if (!asset->rig)
    {
        if (common)
        {
            common->Warning("QuakeRay Physics: cannot build rig for '%s'", key.c_str());
        }
        return nullptr;
    }

    uint32_t runningVerts = 0u;
    for (size_t meshIndex = 0u; meshIndex < md5.meshes.size(); ++meshIndex)
    {
        const D3Md5Mesh &mesh = md5.meshes[meshIndex];
        if (mesh.verts.empty() || mesh.indices.size() < 3u || mesh.weights.empty())
        {
            continue;
        }

        RigSurfaceMeta meta;
        meta.meshIndex = static_cast<uint32_t>(meshIndex);
        meta.materialName = mesh.shader;
        meta.firstVert = runningVerts;
        meta.numVerts = static_cast<uint32_t>(mesh.verts.size());
        meta.indices = mesh.indices;
        asset->surfaces.push_back(std::move(meta));

        for (const D3Md5Vert &v : mesh.verts)
        {
            QrVertex qv{};
            qv.position[0] = v.bindPos[0];
            qv.position[1] = v.bindPos[1];
            qv.position[2] = v.bindPos[2];
            qv.normal[2] = 1.0f;
            qv.texCoord[0] = v.uv[0];
            qv.texCoord[1] = v.uv[1];
            qv.packedColor = 0xFFFFFFFFu;
            asset->templateVerts.push_back(qv);
            asset->refPositions.push_back(v.bindPos[0]);
            asset->refPositions.push_back(v.bindPos[1]);
            asset->refPositions.push_back(v.bindPos[2]);
        }
        runningVerts += static_cast<uint32_t>(mesh.verts.size());
    }

    if (asset->templateVerts.empty() ||
        asset->templateVerts.size() != asset->rig->num_vbo_verts ||
        asset->surfaces.empty())
    {
        if (common)
        {
            common->Warning("QuakeRay Physics: rig surface mismatch for '%s'", key.c_str());
        }
        return nullptr;
    }

    asset->cutSurfaces.reserve(asset->surfaces.size());
    for (const RigSurfaceMeta &meta : asset->surfaces)
    {
        qr_cut_surf_in_t surf{};
        surf.first_vert = meta.firstVert;
        surf.num_verts = meta.numVerts;
        surf.num_indices = static_cast<uint32_t>(meta.indices.size());
        surf.local_indices = meta.indices.data();
        asset->cutSurfaces.push_back(surf);
    }

    char normName[64]{};
    QR_DismemberPresets_NormalizeModelName(key.c_str(), normName, sizeof(normName));
    const qr_dismember_preset_t *preset =
        QR_DismemberPresets_Find(normName, asset->rig->mesh_topology_hash);
    if (!preset)
    {
        preset = QR_DismemberPresets_Find(normName, 0ull);
    }
    if (preset)
    {
        asset->preset = *preset;
        asset->hasPreset = true;
    }

    RagdollRigAsset *raw = asset.get();
    g_ragdollRigs.emplace(key, std::move(asset));
    return raw;
}

ActiveRagdoll *FindActiveRagdoll(int entnum)
{
    const auto it = g_activeRagdolls.find(entnum);
    return (it != g_activeRagdolls.end()) ? &it->second : nullptr;
}

bool IsEntryRagdollRenderable(const ActiveRagdoll &entry)
{
    if (!entry.asset || entry.entnum < 0)
    {
        return false;
    }
    qr_ragdoll_render_t render{};
    return QR_PhysicsCore_GetRagdollRender(entry.entnum, entry.asset, &render) != 0 &&
           render.active != 0;
}

bool BuildGameRagdollDesc(const qrayGameRagdollSpawn_t *in, RagdollRigAsset *asset,
                          bool fullDismember, int ownerToken, qr_ragdoll_spawn_desc_t &desc)
{
    if (!in || !asset || !asset->rig)
    {
        return false;
    }
    qr_rig_t *rig = asset->rig;
    if (in->jointMats12 && in->numJoints > 0 &&
        static_cast<uint32_t>(in->numJoints) == rig->num_bones && rig->num_poses >= 2u)
    {
        qr_pose_bone_t *pose = rig->anim_poses + static_cast<size_t>(rig->num_bones);
        for (uint32_t j = 0u; j < rig->num_bones; ++j)
        {
            QR_Rig_PosQuatFromMat34(in->jointMats12 + static_cast<size_t>(j) * 12u,
                                    pose[j].pos, pose[j].quat);
        }
    }

    desc = qr_ragdoll_spawn_desc_t{};
    desc.entnum = in->entnum;
    desc.model_key = asset;
    desc.rig = rig;
    desc.total_mass_kg = std::clamp(in->totalMassKg > 0.0f ? in->totalMassKg : 80.0f, 15.0f, 500.0f);
    desc.pose1 = (rig->num_poses >= 2u) ? 1 : 0;
    desc.pose2 = desc.pose1;
    desc.prev_pose1 = desc.pose1;
    desc.prev_pose2 = desc.pose1;
    desc.blend = 0.0f;
    desc.prev_blend = 0.0f;
    desc.pose_dt = (in->entityDt > 1e-4f) ? in->entityDt : (1.0f / 60.0f);
    desc.entity_dt = desc.pose_dt;
    std::memcpy(desc.curr_entity_mat12, in->currEntityMat12, sizeof(desc.curr_entity_mat12));
    std::memcpy(desc.prev_entity_mat12, in->prevEntityMat12, sizeof(desc.prev_entity_mat12));

    desc.template_verts = asset->templateVerts.data();
    desc.num_template_verts = static_cast<uint32_t>(asset->templateVerts.size());
    desc.impulse_scale = (in->impulseScale > 0.0f) ? in->impulseScale : 1.0f;

    desc.impulse.has_impulse = in->hasImpulse ? 1 : 0;
    desc.impulse.is_explosion = in->isExplosion ? 1 : 0;
    desc.impulse.is_direct_hit = in->isDirectHit ? 1 : 0;
    desc.impulse.damage = in->damage;
    const int severCount = fullDismember ? 0 : std::max(0, in->severCount > 0 ? in->severCount : (in->severLimb ? 1 : 0));
    desc.impulse.sever_limb = (severCount > 0) ? 1 : 0;
    desc.impulse.dismember_zone = fullDismember ? QR_DISMEMBER_FULL
                                                : std::clamp(in->dismemberZone, 0, 2);
    desc.impulse.cut_seed = in->cutSeed ? in->cutSeed
                                        : (static_cast<uint32_t>(in->entnum) * 747796405u + 1u);
    desc.impulse.allow_gib = in->allowGib ? 1 : 0;
    desc.impulse.weapon_class = in->weaponClass;
    desc.impulse.has_quad = in->hasQuad ? 1 : 0;
    desc.impulse.sever_count = severCount;
    for (int k = 0; k < 3; ++k)
    {
        desc.impulse.hit_pos_qu[k] = in->hitPosQu[k];
        desc.impulse.hit_dir[k] = in->hitDir[k];
    }

    desc.surfaces = asset->cutSurfaces.data();
    desc.num_surfaces = static_cast<uint32_t>(asset->cutSurfaces.size());
    // The SDK treats skinnum as an opaque host slot; carry a unique spawn token
    // through ragdoll/chunk rendering so skin/owner state survives entity-number reuse.
    desc.skinnum = ownerToken;
    // Sample the middle of the Doom 3 pork gib meat texture for all cut faces.
    desc.meat_uv_box[0] = 0.06f;
    desc.meat_uv_box[1] = 0.06f;
    desc.meat_uv_box[2] = 0.94f;
    desc.meat_uv_box[3] = 0.94f;
    desc.sever_closest_limb = severCount;
    desc.preset = asset->hasPreset ? &asset->preset : nullptr;
    desc.ref_positions_xyz = asset->refPositions.empty() ? nullptr : asset->refPositions.data();
    desc.tier_hint = in->tierHint;
    desc.disable_post_death_dismember = in->disablePostDeathDismember ? 1 : 0;
    desc.allow_wall_pin = in->allowWallPin ? 1 : 0;
    return true;
}

int Bridge_SpawnRagdoll(const qrayGameRagdollSpawn_t *in)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !in || in->entnum < 0 ||
        !in->modelPath)
    {
        return 0;
    }

    RagdollRigAsset *asset = GetOrLoadRagdollAsset(in->modelPath);
    if (!asset || !asset->rig)
    {
        return 0;
    }

    const int ownerToken = StoreEntitySkin(in->entnum, in);
    qr_ragdoll_spawn_desc_t desc{};
    if (!BuildGameRagdollDesc(in, asset, false, ownerToken, desc))
    {
        DiscardEntitySkinToken(ownerToken);
        return 0;
    }
    const ChunkSpawnSnapshot before = SnapshotChunkSpawns();
    if (!QR_PhysicsCore_SpawnRagdoll(&desc))
    {
        DiscardEntitySkinToken(ownerToken);
        return 0;
    }
    EmitNewChunkBloodBursts(before);

    ActiveRagdoll entry;
    entry.entnum = in->entnum;
    entry.skinToken = ownerToken;
    entry.asset = asset;
    g_activeRagdolls[in->entnum] = entry;
    return 1;
}

int Bridge_SpawnDismemberedChunks(const qrayGameRagdollSpawn_t *in)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !in || !in->modelPath)
    {
        return 0;
    }
    RagdollRigAsset *asset = GetOrLoadRagdollAsset(in->modelPath);
    if (!asset || !asset->rig)
    {
        return 0;
    }
    const int ownerToken = StoreEntitySkin(in->entnum, in);
    qr_ragdoll_spawn_desc_t desc{};
    if (!BuildGameRagdollDesc(in, asset, true, ownerToken, desc))
    {
        DiscardEntitySkinToken(ownerToken);
        return 0;
    }
    const ChunkSpawnSnapshot before = SnapshotChunkSpawns();
    const int spawned = QR_PhysicsCore_SpawnDismemberedChunks(&desc);
    if (spawned > 0)
    {
        EmitNewChunkBloodBursts(before);
    }
    else
    {
        DiscardEntitySkinToken(ownerToken);
    }
    return spawned;
}

int Bridge_ResolveKill(const qrayGameKillContext_t *ctx, qrayGameKillDecision_t *out)
{
    if (out)
    {
        out->scenario = QRAY_KILL_RAGDOLL;
        out->severCount = 0;
    }
    if (!g_initialized || !r_qrayPhysics.GetBool() || !ctx || !out || !ctx->modelPath)
    {
        return 0;
    }
    RagdollRigAsset *asset = GetOrLoadRagdollAsset(ctx->modelPath);
    if (!asset || !asset->rig)
    {
        return 0;
    }

    const qr_rig_t *rig = asset->rig;
    uint32_t severableParts = 0u;
    for (uint32_t p = 1u; p < rig->num_parts; ++p)
    {
        if (rig->parts[p].severable != 0u)
        {
            ++severableParts;
        }
    }
    if (severableParts == 0u || !ctx->monsterAllowsGib)
    {
        return 1;
    }

    const bool isLarge = ctx->totalMassKg >= 350.0f || ctx->modelRadiusQu >= 115.0f;
    int desired = 0;
    switch (ctx->weaponClass)
    {
    case QRAY_WPN_FULL:
        desired = static_cast<int>(severableParts);
        break;
    case QRAY_WPN_EXPLOSIVE:
        desired = 4;
        break;
    case QRAY_WPN_SHOTGUN:
        desired = (ctx->damage >= 90.0f) ? 2 : 1;
        break;
    case QRAY_WPN_MELEE:
        desired = 1;
        break;
    case QRAY_WPN_BULLET:
        desired = (ctx->damage >= 20.0f) ? 1 : 0;
        break;
    default:
        desired = (ctx->damage >= 140.0f) ? 4
                : (ctx->damage >= 90.0f)  ? 3
                : (ctx->damage >= 50.0f)  ? 2
                : (ctx->damage >= 25.0f)  ? 1
                                           : 0;
        break;
    }
    if (ctx->isExplosion)
    {
        desired = std::max(desired, 4);
    }
    if (desired > 0 && ctx->hasQuad)
    {
        desired = std::min(desired + 1, static_cast<int>(severableParts));
    }
    if (isLarge && ctx->weaponClass != QRAY_WPN_FULL)
    {
        desired = std::min(desired, 2);
    }
    if (desired <= 0)
    {
        return 1;
    }

    const int totalSeverable = static_cast<int>(severableParts);
    const bool fullAllowed = ctx->damageAllowsGib || ctx->isExplosion ||
                             ctx->weaponClass == QRAY_WPN_FULL || ctx->healthAfter < -20.0f;
    if (desired >= totalSeverable)
    {
        if (fullAllowed)
        {
            out->scenario = QRAY_KILL_FULL;
            out->severCount = totalSeverable;
            return 1;
        }
        desired = totalSeverable - 1;
    }
    if (desired > 0)
    {
        out->scenario = QRAY_KILL_PARTIAL;
        out->severCount = desired;
    }
    return 1;
}

void Bridge_RetireRagdoll(int entnum)
{
    if (!g_initialized)
    {
        return;
    }
    g_activeRagdolls.erase(entnum);
    QR_PhysicsCore_RetireRagdoll(entnum);
}

int Bridge_IsRagdollActive(int entnum)
{
    if (!g_initialized)
    {
        return 0;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entnum);
    if (!entry)
    {
        return 0;
    }
    if (!IsEntryRagdollRenderable(*entry))
    {
        g_activeRagdolls.erase(entnum);
        return 0;
    }
    return 1;
}

bool EqualBoneName(const char *a, const char *b)
{
    if (!a || !b)
    {
        return false;
    }
    while (*a && *b)
    {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb)
        {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

void SolveSymmetric4x4Eigen(double N[4][4], double outVec[4])
{
    double A[4][4];
    double V[4][4];
    for (int i = 0; i < 4; ++i)
    {
        for (int j = 0; j < 4; ++j)
        {
            A[i][j] = N[i][j];
            V[i][j] = (i == j) ? 1.0 : 0.0;
        }
    }
    for (int sweep = 0; sweep < 32; ++sweep)
    {
        int p = 0, q = 1;
        double maxAbs = 0.0;
        for (int i = 0; i < 4; ++i)
        {
            for (int j = i + 1; j < 4; ++j)
            {
                const double v = std::fabs(A[i][j]);
                if (v > maxAbs)
                {
                    maxAbs = v;
                    p = i;
                    q = j;
                }
            }
        }
        if (maxAbs < 1e-12)
        {
            break;
        }
        const double app = A[p][p];
        const double aqq = A[q][q];
        const double apq = A[p][q];
        const double tau = (aqq - app) / (2.0 * apq);
        const double t = (tau >= 0.0 ? 1.0 : -1.0) /
                         (std::fabs(tau) + std::sqrt(1.0 + tau * tau));
        const double c = 1.0 / std::sqrt(1.0 + t * t);
        const double s = t * c;
        for (int k = 0; k < 4; ++k)
        {
            if (k == p || k == q)
            {
                continue;
            }
            const double akp = A[k][p];
            const double akq = A[k][q];
            A[k][p] = A[p][k] = c * akp - s * akq;
            A[k][q] = A[q][k] = s * akp + c * akq;
        }
        A[p][p] = c * c * app - 2.0 * s * c * apq + s * s * aqq;
        A[q][q] = s * s * app + 2.0 * s * c * apq + c * c * aqq;
        A[p][q] = A[q][p] = 0.0;
        for (int k = 0; k < 4; ++k)
        {
            const double vkp = V[k][p];
            const double vkq = V[k][q];
            V[k][p] = c * vkp - s * vkq;
            V[k][q] = s * vkp + c * vkq;
        }
    }
    int best = 0;
    for (int i = 1; i < 4; ++i)
    {
        if (A[i][i] > A[best][best])
        {
            best = i;
        }
    }
    for (int i = 0; i < 4; ++i)
    {
        outVec[i] = V[i][best];
    }
}

int Bridge_GetRagdollBoneTransform(int entnum, const char *boneName, float outMat12[12])
{
    if (!g_initialized || !boneName || !outMat12)
    {
        return 0;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entnum);
    if (!entry || !entry->asset || !entry->asset->rig)
    {
        return 0;
    }
    const qr_rig_t *rig = entry->asset->rig;
    int boneIndex = -1;
    for (uint32_t b = 0u; b < rig->num_bones; ++b)
    {
        if (EqualBoneName(rig->bones[b].name, boneName))
        {
            boneIndex = static_cast<int>(b);
            break;
        }
    }
    if (boneIndex < 0)
    {
        return 0;
    }

    struct PartSample
    {
        double a[3];
        double b[3];
        double w;
    };
    std::vector<PartSample> samples;
    const float *targetBind = rig->bones[boneIndex].bind_pos;
    for (uint32_t p = 0u; p < rig->num_parts; ++p)
    {
        float pos[3]{};
        if (!QR_PhysicsCore_GetRagdollPartWorldPos(entnum, p, pos))
        {
            continue;
        }
        bool duplicate = false;
        for (const PartSample &s : samples)
        {
            const double dx = s.b[0] - pos[0];
            const double dy = s.b[1] - pos[1];
            const double dz = s.b[2] - pos[2];
            if (dx * dx + dy * dy + dz * dz < 0.04)
            {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
        {
            continue;
        }
        const qr_bone_t &partBone = rig->bones[rig->parts[p].bone_index];
        PartSample sample{};
        for (int k = 0; k < 3; ++k)
        {
            sample.a[k] = partBone.bind_pos[k];
            sample.b[k] = pos[k];
        }
        const double dx = sample.a[0] - targetBind[0];
        const double dy = sample.a[1] - targetBind[1];
        const double dz = sample.a[2] - targetBind[2];
        sample.w = 1.0 / (1.0 + (dx * dx + dy * dy + dz * dz) / 3600.0);
        samples.push_back(sample);
    }
    if (samples.size() < 2u)
    {
        return 0;
    }

    double ca[3]{}, cb[3]{}, wsum = 0.0;
    for (const PartSample &s : samples)
    {
        wsum += s.w;
        for (int k = 0; k < 3; ++k)
        {
            ca[k] += s.a[k] * s.w;
            cb[k] += s.b[k] * s.w;
        }
    }
    if (wsum <= 1e-6)
    {
        return 0;
    }
    for (int k = 0; k < 3; ++k)
    {
        ca[k] /= wsum;
        cb[k] /= wsum;
    }

    double S[3][3]{};
    for (const PartSample &s : samples)
    {
        double da[3], db[3];
        for (int k = 0; k < 3; ++k)
        {
            da[k] = s.a[k] - ca[k];
            db[k] = s.b[k] - cb[k];
        }
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c)
            {
                S[r][c] += s.w * da[r] * db[c];
            }
        }
    }
    const double Sxx = S[0][0], Sxy = S[0][1], Sxz = S[0][2];
    const double Syx = S[1][0], Syy = S[1][1], Syz = S[1][2];
    const double Szx = S[2][0], Szy = S[2][1], Szz = S[2][2];
    double N[4][4] = {
        { Sxx + Syy + Szz, Syz - Szy, Szx - Sxz, Sxy - Syx },
        { Syz - Szy, Sxx - Syy - Szz, Sxy + Syx, Szx + Sxz },
        { Szx - Sxz, Sxy + Syx, -Sxx + Syy - Szz, Syz + Szy },
        { Sxy - Syx, Szx + Sxz, Syz + Szy, -Sxx - Syy + Szz },
    };
    double q[4]{};
    SolveSymmetric4x4Eigen(N, q);
    const double qlen = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (qlen < 1e-9)
    {
        return 0;
    }
    for (int i = 0; i < 4; ++i)
    {
        q[i] /= qlen;
    }
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const double R[3][3] = {
        { 1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - w * z), 2.0 * (x * z + w * y) },
        { 2.0 * (x * y + w * z), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - w * x) },
        { 2.0 * (x * z - w * y), 2.0 * (y * z + w * x), 1.0 - 2.0 * (x * x + y * y) },
    };
    float kmat[12]{};
    for (int r = 0; r < 3; ++r)
    {
        for (int c = 0; c < 3; ++c)
        {
            kmat[r * 4 + c] = static_cast<float>(R[r][c]);
        }
    }
    for (int r = 0; r < 3; ++r)
    {
        kmat[r * 4 + 3] = static_cast<float>(cb[r] -
            (R[r][0] * ca[0] + R[r][1] * ca[1] + R[r][2] * ca[2]));
    }
    float bindMat[12]{};
    QR_Rig_Mat34FromPosQuat(rig->bones[boneIndex].bind_pos, rig->bones[boneIndex].bind_quat, bindMat);
    QR_Rig_Mat34Mul(kmat, bindMat, outMat12);
    return 1;
}

void Bridge_ApplyExplosion(const float posQu[3], float radiusQu, float damage, int allowDismember)
{
    if (!g_initialized || !posQu)
    {
        return;
    }
    const ChunkSpawnSnapshot before = SnapshotChunkSpawns();
    QR_PhysicsCore_ApplyExplosion(posQu, radiusQu, damage, allowDismember, nullptr, 0);
    EmitNewChunkBloodBursts(before);
}

int Bridge_ApplyHitRay(const float startQu[3], const float endQu[3], float radiusQu, float damage,
                       int ignoreEntnum, int weaponClass, int hasQuad, uint32_t cutSeed,
                       int allowDismember)
{
    if (!g_initialized || !startQu || !endQu)
    {
        return 0;
    }
    qr_physics_hit_ray_desc_t desc{};
    for (int k = 0; k < 3; ++k)
    {
        desc.start_qu[k] = startQu[k];
        desc.end_qu[k] = endQu[k];
    }
    desc.radius_qu = radiusQu;
    desc.damage = damage;
    desc.ignore_entnum = ignoreEntnum;
    desc.weapon_class = weaponClass;
    desc.has_quad = hasQuad;
    desc.cut_seed = cutSeed;
    desc.allow_dismember = allowDismember;
    const ChunkSpawnSnapshot before = SnapshotChunkSpawns();
    const int result = QR_PhysicsCore_ApplyHitRay(&desc, nullptr);
    EmitNewChunkBloodBursts(before);
    return result;
}

const qrayGamePhysics_t g_gameBridge = {
    QRAY_GAME_PHYSICS_API_VERSION,
    &Bridge_SpawnRagdoll,
    &Bridge_SpawnDismemberedChunks,
    &Bridge_RetireRagdoll,
    &Bridge_IsRagdollActive,
    &Bridge_ResolveKill,
    &Bridge_GetRagdollBoneTransform,
    &Bridge_ApplyExplosion,
    &Bridge_ApplyHitRay,
};

void Cmd_QrayPhysicsStats_f(const idCmdArgs &)
{
    if (!common)
    {
        return;
    }
    if (!g_initialized)
    {
        common->Printf("QuakeRay Physics: not initialized\n");
        return;
    }

    qr_physics_stats_t st{};
    QR_PhysicsCore_GetStats(&st);
    common->Printf("QuakeRay Physics: enabled=%d worldTris=%zu ragdolls=%u(awake=%u,sleep=%u) kinematic=%u chunks=%u(dyn=%u,sleep=%u)\n",
                   r_qrayPhysics.GetBool() ? 1 : 0, g_worldTris,
                   st.active_ragdolls, st.awake_ragdolls, st.sleeping_ragdolls,
                   st.kinematic_brushes, st.active_chunks, st.dynamic_chunks, st.sleeping_chunks);
}

void EmitChunkBloodBurst(const float originQu[3], const float dir[3], float scale)
{
    if (!originQu || !std::isfinite(originQu[0]) || !std::isfinite(originQu[1]) ||
        !std::isfinite(originQu[2]) || !std::isfinite(scale) || scale <= 0.0f)
    {
        return;
    }
    static const float kUp[3] = { 0.0f, 0.0f, 1.0f };
    float forward[3] = { 0.0f, 0.0f, 1.0f };
    if (dir)
    {
        const float lenSq = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
        if (std::isfinite(lenSq) && lenSq > 1e-8f)
        {
            std::copy_n(dir, 3, forward);
        }
    }
    QrayGameplayFx_SpawnBurst("gameplay/bloodimpact", originQu, forward, kUp, scale);
}

// Blood from Jolt gore chunks: chunk spawn bursts are emitted from the bridge
// spawn calls, and world impacts spawn liquid blood droplets plus persistent RT
// blood stains through the surface-stain journal.
void ProcessChunkBloodEvents(void)
{
    static const float kUp[3] = { 0.0f, 0.0f, 1.0f };
    const bool stainEnabled = QrayStains_IsEnabled();
    int burstBudget = kMaxChunkBloodBurstsPerFrame;
    int stainBudget = stainEnabled ? kMaxChunkBloodStainsPerFrame : 0;
    int probeBudget = kMaxChunkBloodProbesPerFrame;
    qr_chunk_impact_t impact{};
    while (QR_PhysicsCore_PopChunkImpact(&impact))
    {
        if (impact.is_weapon_prop)
        {
            continue;
        }
        if (burstBudget <= 0 && stainBudget <= 0)
        {
            continue;
        }

        const float speed = std::clamp(std::isfinite(impact.speed_m_s) ? impact.speed_m_s : 0.0f,
                                       0.0f, 30.0f);
        float hitPoint[3] = { impact.pos_qu[0], impact.pos_qu[1], impact.pos_qu[2] };
        float hitNormal[3] = { kUp[0], kUp[1], kUp[2] };
        bool haveSurface = false;
        if (probeBudget > 0 && (burstBudget > 0 || (stainBudget > 0 && !impact.in_liquid)))
        {
            haveSurface = QrayStains_ProbeStaticSurface(impact.pos_qu, hitPoint, hitNormal);
            --probeBudget;
        }

        if (burstBudget > 0)
        {
            float scale = std::clamp(0.70f + speed * 0.10f, 0.70f, 1.50f);
            if (impact.is_heavy_remnant)
            {
                scale *= 1.15f;
            }
            if (impact.bounce_index > 0)
            {
                scale *= 0.60f;
            }
            if (impact.in_liquid)
            {
                scale *= 0.70f;
            }
            EmitChunkBloodBurst(hitPoint, hitNormal, scale);
            --burstBudget;
        }

        if (haveSurface && stainBudget > 0 && !impact.in_liquid)
        {
            float radiusMeters =
                std::clamp(0.07f + speed * 0.025f + (impact.is_heavy_remnant ? 0.04f : 0.0f),
                           0.07f, 0.30f);
            if (impact.bounce_index > 0)
            {
                radiusMeters *= 0.70f;
            }
            uint32_t seed = g_chunkBloodSeedCounter++;
            if (g_chunkBloodSeedCounter == 0u)
            {
                g_chunkBloodSeedCounter = 1u;
            }
            seed ^= static_cast<uint32_t>(impact.chunk_seq) * 0x9E3779B9u;
            seed ^= static_cast<uint32_t>(impact.bounce_index + 1) * 0x85EBCA6Bu;
            const float opacityScale = (impact.bounce_index > 0) ? 0.65f : 0.95f;
            if (QrayStains_StampBloodSplat(hitPoint, hitNormal, radiusMeters, seed, opacityScale))
            {
                --stainBudget;
            }
        }
    }
}

void AppendChunkView(const qr_chunk_render_t &chunk, uint64_t baseId)
{
    if (!chunk.active)
    {
        return;
    }
    RagdollRigAsset *asset = FindRagdollAssetByKey(chunk.model_key);
    CollectedChunkView collected;
    collected.view.transform = chunk.transform;
    const auto skinIt = g_entitySkinOverrides.find(chunk.skinnum);
    if (skinIt != g_entitySkinOverrides.end())
    {
        const EntitySkinOverride &overrideInfo = skinIt->second;
        collected.view.entityNum = overrideInfo.entityNum;
        collected.view.skinName =
            overrideInfo.skinName.empty() ? nullptr : overrideInfo.skinName.c_str();
        collected.view.customShaderName = overrideInfo.customShaderName.empty()
                                              ? nullptr
                                              : overrideInfo.customShaderName.c_str();
        std::copy_n(overrideInfo.origin, 3, collected.view.ownerOrigin);
        std::copy_n(overrideInfo.axis, 9, collected.view.ownerAxis);
        std::copy_n(overrideInfo.shaderParms, 12, collected.view.ownerShaderParms);
        collected.view.ownerTimeGroup = overrideInfo.timeGroup;
        collected.view.ownerAllowSurfaceInViewID = overrideInfo.allowSurfaceInViewID;
        collected.view.ownerSuppressSurfaceInViewID = overrideInfo.suppressSurfaceInViewID;
        collected.view.ownerWeaponDepthHack = overrideInfo.weaponDepthHack;
    }

    auto appendSurface = [&](const qr_chunk_surf_render_t &surf, uint32_t surfaceIndex,
                             const char *materialName, bool meatCap)
    {
        if (!surf.vertices || !surf.indices || surf.num_vertices == 0u || surf.num_indices < 3u)
        {
            return;
        }
        QrayChunkSurfaceView view{};
        view.uniqueID = baseId | static_cast<uint64_t>(meatCap ? 0x1FFu : (surfaceIndex & 0xFFu));
        view.materialName = materialName;
        view.vertices = surf.vertices;
        view.numVertices = surf.num_vertices;
        view.indices = surf.indices;
        view.numIndices = surf.num_indices;
        view.meatCap = meatCap;
        collected.surfaces.push_back(view);
    };

    const char *fallbackMaterial =
        (asset && !asset->surfaces.empty()) ? asset->surfaces[0].materialName.c_str() : nullptr;
    for (uint32_t s = 0u; s < chunk.num_surfaces && chunk.surfaces; ++s)
    {
        const char *materialName = fallbackMaterial;
        if (asset && s < asset->surfaces.size() && !asset->surfaces[s].materialName.empty())
        {
            materialName = asset->surfaces[s].materialName.c_str();
        }
        appendSurface(chunk.surfaces[s], s, materialName, false);
    }
    appendSurface(chunk.meat_cap, 0xFFu, kQrayMeatMaterialName, true);

    if (collected.surfaces.empty())
    {
        return;
    }
    collected.view.surfaces = collected.surfaces.data();
    collected.view.numSurfaces = static_cast<uint32_t>(collected.surfaces.size());
    g_chunkViews.push_back(std::move(collected));
}

void CollectChunkViews(void)
{
    g_chunkViews.clear();

    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) && chunk.active)
        {
            const uint64_t baseId =
                0x7100000000000000ull | (static_cast<uint64_t>(chunk.slot_id & 0xFFFFu) << 9);
            AppendChunkView(chunk, baseId);
        }
    }

    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) && chunk.active)
        {
            const uint64_t baseId =
                0x7200000000000000ull | (static_cast<uint64_t>(chunk.slot_id & 0xFFFFFFFFFFull) << 9);
            AppendChunkView(chunk, baseId);
        }
    }
}

} // namespace

void QrayPhysics_Init(void)
{
    if (g_initialized)
    {
        return;
    }

    QR_DismemberPresets_Init();

    qr_physics_config_t cfg{};
    cfg.meters_per_unit = 1.0f / kEditorUnitsPerMeter;
    cfg.weapon_impulse_scale = &QrayWeaponImpulseScale;
    cfg.compute_sever_count = &QrayComputeSeverCount;
    cfg.classify_hit = &QrayClassifyHit;
    QR_PhysicsCore_InitEx(&cfg);
    g_initialized = true;
    g_worldTris = 0;

    if (!g_cmdRegistered && cmdSystem)
    {
        cmdSystem->AddCommand("qray_physics_stats", Cmd_QrayPhysicsStats_f, CMD_FL_RENDERER,
                              "print QuakeRay Jolt physics and dismemberment stats");
        g_cmdRegistered = true;
    }
}

void QrayPhysics_Shutdown(void)
{
    if (!g_initialized)
    {
        return;
    }
    g_activeRagdolls.clear();
    g_entitySkinOverrides.clear();
    g_nextEntitySkinToken = 1;
    g_chunkViews.clear();
    QR_PhysicsCore_Shutdown();
    g_ragdollRigs.clear();
    QR_DismemberPresets_Clear();
    g_initialized = false;
    g_worldTris = 0;
}

void QrayPhysics_OnWorldLoaded(const EditorScene &scene)
{
    if (!g_initialized)
    {
        return;
    }
    g_entitySkinOverrides.clear();
    g_nextEntitySkinToken = 1;

    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    uint32_t baseVert = 0;

    for (const EditorSurface &surf : scene.surfaces)
    {
        if (surf.kind == EditorSurfaceKind::Sky || surf.isOverlayOnly ||
            surf.vertices.empty() || surf.indices.size() < 3u)
        {
            continue;
        }
        const size_t nVerts = surf.vertices.size();
        for (const QrVertex &v : surf.vertices)
        {
            const float px = std::isfinite(v.position[0]) ? v.position[0] : 0.0f;
            const float py = std::isfinite(v.position[1]) ? v.position[1] : 0.0f;
            const float pz = std::isfinite(v.position[2]) ? v.position[2] : 0.0f;
            xyz.push_back(px);
            xyz.push_back(py);
            xyz.push_back(pz);
        }
        for (size_t i = 0; i + 2 < surf.indices.size(); i += 3)
        {
            const uint32_t i0 = surf.indices[i + 0];
            const uint32_t i1 = surf.indices[i + 1];
            const uint32_t i2 = surf.indices[i + 2];
            if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts)
            {
                continue;
            }
            indices.push_back(baseVert + i0);
            indices.push_back(baseVert + i1);
            indices.push_back(baseVert + i2);
        }
        baseVert += static_cast<uint32_t>(nVerts);
    }

    if (indices.size() < 3u || baseVert == 0u)
    {
        g_worldTris = 0;
        return;
    }

    qr_mesh_desc_t desc{};
    desc.vertices_xyz = xyz.data();
    desc.num_vertices = baseVert;
    desc.indices = indices.data();
    desc.num_indices = static_cast<uint32_t>(indices.size());
    QR_PhysicsCore_SetWorldMesh(&desc);
    g_worldTris = indices.size() / 3u;
}

void QrayPhysics_OnWorldFreed(void)
{
    if (!g_initialized)
    {
        return;
    }
    g_activeRagdolls.clear();
    g_entitySkinOverrides.clear();
    g_nextEntitySkinToken = 1;
    g_chunkViews.clear();
    QR_PhysicsCore_ClearDynamic();
    g_worldTris = 0;
}

void AppendWireEdge(std::vector<QrVertex> &verts, std::vector<uint32_t> &indices,
                    const float p0Qu[3], const float p1Qu[3], uint32_t packedColor)
{
    const uint32_t base = static_cast<uint32_t>(verts.size());
    QrVertex v0{};
    v0.position[0] = EditorMetersLength(p0Qu[0]);
    v0.position[1] = EditorMetersLength(p0Qu[1]);
    v0.position[2] = EditorMetersLength(p0Qu[2]);
    v0.packedColor = packedColor;
    QrVertex v1{};
    v1.position[0] = EditorMetersLength(p1Qu[0]);
    v1.position[1] = EditorMetersLength(p1Qu[1]);
    v1.position[2] = EditorMetersLength(p1Qu[2]);
    v1.packedColor = packedColor;
    verts.push_back(v0);
    verts.push_back(v1);
    indices.push_back(base + 0u);
    indices.push_back(base + 1u);
}

void UploadDebugColliderWireframes(QrInstance inst, QrMaterial fallbackMat)
{
    if (!g_drawCollisionBoxes || !inst || fallbackMat == QR_NO_MATERIAL)
    {
        return;
    }

    uint32_t totalCols = 0u;
    uint32_t totalEdges = 0u;
    qr_physics_debug_query_t countQ{};
    countQ.category_mask = QR_PHYS_DEBUG_ALL;
    countQ.out_total_colliders = &totalCols;
    countQ.out_total_hull_edges = &totalEdges;
    QR_PhysicsCore_CollectDebugColliders(&countQ);
    if (totalCols == 0u)
    {
        return;
    }

    std::vector<qr_physics_debug_collider_t> cols(totalCols);
    std::vector<qr_physics_debug_segment_t> edges(std::max<uint32_t>(totalEdges, 1u));
    qr_physics_debug_query_t fillQ{};
    fillQ.category_mask = QR_PHYS_DEBUG_ALL;
    fillQ.colliders = cols.data();
    fillQ.max_colliders = totalCols;
    fillQ.hull_edges = edges.data();
    fillQ.max_hull_edges = static_cast<uint32_t>(edges.size());
    fillQ.out_total_colliders = &totalCols;
    fillQ.out_total_hull_edges = &totalEdges;
    const uint32_t count = QR_PhysicsCore_CollectDebugColliders(&fillQ);
    if (count == 0u)
    {
        return;
    }

    static std::vector<QrVertex> lineVerts;
    static std::vector<uint32_t> lineIndices;
    lineVerts.clear();
    lineIndices.clear();

    constexpr uint32_t kWireColor = 0xFF40FF40u;
    static constexpr int kBoxEdges[12][2] = {
        { 0, 1 }, { 1, 3 }, { 3, 2 }, { 2, 0 },
        { 4, 5 }, { 5, 7 }, { 7, 6 }, { 6, 4 },
        { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 },
    };

    for (uint32_t i = 0u; i < count; ++i)
    {
        const qr_physics_debug_collider_t &c = cols[i];
        if (c.num_hull_edges > 0u &&
            c.first_hull_edge + c.num_hull_edges <= edges.size())
        {
            for (uint32_t e = 0u; e < c.num_hull_edges; ++e)
            {
                const qr_physics_debug_segment_t &seg = edges[c.first_hull_edge + e];
                AppendWireEdge(lineVerts, lineIndices, seg.p0_qu, seg.p1_qu, kWireColor);
            }
            continue;
        }
        const float *bmin = c.bounds_min_qu;
        const float *bmax = c.bounds_max_qu;
        const float corners[8][3] = {
            { bmin[0], bmin[1], bmin[2] }, { bmax[0], bmin[1], bmin[2] },
            { bmin[0], bmax[1], bmin[2] }, { bmax[0], bmax[1], bmin[2] },
            { bmin[0], bmin[1], bmax[2] }, { bmax[0], bmin[1], bmax[2] },
            { bmin[0], bmax[1], bmax[2] }, { bmax[0], bmax[1], bmax[2] },
        };
        for (const auto &edge : kBoxEdges)
        {
            AppendWireEdge(lineVerts, lineIndices, corners[edge[0]], corners[edge[1]], kWireColor);
        }
    }

    if (lineIndices.size() < 2u)
    {
        return;
    }

    QrRasterizedGeometryUploadInfo upload{};
    upload.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_DEFAULT;
    upload.vertexCount = static_cast<uint32_t>(lineVerts.size());
    upload.pVertices = lineVerts.data();
    upload.indexCount = static_cast<uint32_t>(lineIndices.size());
    upload.pIndices = lineIndices.data();
    upload.transform.matrix[0][0] = 1.0f;
    upload.transform.matrix[1][1] = 1.0f;
    upload.transform.matrix[2][2] = 1.0f;
    upload.color = { { 1.0f, 1.0f, 1.0f, 1.0f } };
    upload.texCoordScale[0] = 1.0f;
    upload.texCoordScale[1] = 1.0f;
    upload.material = fallbackMat;
    upload.blendFuncSrc = QR_BLEND_FACTOR_SRC_ALPHA;
    upload.blendFuncDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    upload.pipelineState = QR_RASTERIZED_GEOMETRY_STATE_FORCE_LINE_LIST |
                           QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST |
                           QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE;
    qrUploadRasterizedGeometry(inst, &upload, nullptr, nullptr);
}

void QrayPhysics_StepAndUpload(float dtSec)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        return;
    }

    QrInstance inst = QrayBackend_GetInstance();
    const QrMaterial fallbackMat = QrayBackend_GetWhiteMaterial();

    qr_physics_stats_t st{};
    QR_PhysicsCore_GetStats(&st);
    if (st.active_ragdolls == 0u && st.active_chunks == 0u)
    {
        g_activeRagdolls.clear();
        g_chunkViews.clear();
        qr_chunk_impact_t staleImpact{};
        while (QR_PhysicsCore_PopChunkImpact(&staleImpact))
        {
        }
        UploadDebugColliderWireframes(inst, fallbackMat);
        return;
    }

    const float dt = std::clamp(dtSec, 0.001f, 0.05f);
    QR_PhysicsCore_Step(dt);
    QR_PhysicsCore_UpdateChunks(dt, QR_MAX_ACTIVE_CHUNKS);
    QR_PhysicsCore_UpdateRagdollsSkinning(QR_MAX_ACTIVE_RAGDOLLS);
    ProcessChunkBloodEvents();

    for (auto it = g_activeRagdolls.begin(); it != g_activeRagdolls.end();)
    {
        if (IsEntryRagdollRenderable(it->second))
        {
            ++it;
        }
        else
        {
            it = g_activeRagdolls.erase(it);
        }
    }

    // Chunks/ragdolls themselves are uploaded by QrayDynamics with their model materials;
    // keep the render views in sync with the simulation state updated above.
    CollectChunkViews();
    PruneEntitySkinOverrides();

    if (!inst)
    {
        return;
    }

    UploadDebugColliderWireframes(inst, fallbackMat);
}

size_t QrayPhysics_GetWorldTriangleCount(void)
{
    return g_worldTris;
}

void QrayPhysics_SetDrawCollisionBoxes(bool enabled)
{
    g_drawCollisionBoxes = enabled;
}

bool QrayPhysics_GetDrawCollisionBoxes(void)
{
    return g_drawCollisionBoxes;
}

const qrayGamePhysics_t *QrayPhysics_GetGameBridge(void)
{
    return &g_gameBridge;
}

bool QrayPhysics_IsEntityRagdoll(int entityNum)
{
    if (!g_initialized)
    {
        return false;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entityNum);
    if (!entry)
    {
        return false;
    }
    return IsEntryRagdollRenderable(*entry);
}

uint32_t QrayPhysics_GetRagdollSurfaceCount(int entityNum)
{
    if (!g_initialized)
    {
        return 0u;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entityNum);
    if (!entry || !entry->asset)
    {
        return 0u;
    }
    qr_ragdoll_render_t render{};
    if (!QR_PhysicsCore_GetRagdollRender(entityNum, entry->asset, &render) || !render.active)
    {
        return 0u;
    }
    if (render.is_severed)
    {
        uint32_t count = QR_PhysicsCore_GetSeveredRagdollSurfaceCount(entityNum, entry->asset);
        qr_chunk_surf_render_t cap{};
        if (QR_PhysicsCore_GetSeveredRagdollCap(entityNum, entry->asset, &cap))
        {
            ++count;
        }
        return count;
    }
    if (!render.vertices || render.num_vertices == 0u)
    {
        return 0u;
    }
    return static_cast<uint32_t>(entry->asset->surfaces.size());
}

bool QrayPhysics_GetRagdollSurface(int entityNum, uint32_t surfaceIndex, QrayRagdollSurface *out)
{
    if (out)
    {
        *out = QrayRagdollSurface{};
    }
    if (!g_initialized || !out)
    {
        return false;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entityNum);
    if (!entry || !entry->asset || entry->asset->surfaces.empty())
    {
        return false;
    }
    const RagdollRigAsset &asset = *entry->asset;
    qr_ragdoll_render_t render{};
    if (!QR_PhysicsCore_GetRagdollRender(entityNum, entry->asset, &render) || !render.active)
    {
        return false;
    }
    for (int k = 0; k < 3; ++k)
    {
        out->offsetQu[k] = render.pelvis_world_qu[k];
    }

    if (render.is_severed)
    {
        const uint32_t severedCount =
            QR_PhysicsCore_GetSeveredRagdollSurfaceCount(entityNum, entry->asset);
        if (surfaceIndex < severedCount)
        {
            qr_chunk_surf_render_t surf{};
            if (!QR_PhysicsCore_GetSeveredRagdollSurface(entityNum, entry->asset, surfaceIndex, &surf) ||
                !surf.vertices || !surf.indices || surf.num_indices < 3u)
            {
                return false;
            }
            const size_t metaIndex = std::min<size_t>(surfaceIndex, asset.surfaces.size() - 1u);
            out->meshIndex = asset.surfaces[metaIndex].meshIndex;
            out->materialName = asset.surfaces[metaIndex].materialName.c_str();
            out->vertices = surf.vertices;
            out->numVertices = surf.num_vertices;
            out->indices = surf.indices;
            out->numIndices = surf.num_indices;
            out->meatCap = false;
            return true;
        }
        if (surfaceIndex == severedCount)
        {
            qr_chunk_surf_render_t cap{};
            if (!QR_PhysicsCore_GetSeveredRagdollCap(entityNum, entry->asset, &cap) ||
                !cap.vertices || !cap.indices || cap.num_indices < 3u)
            {
                return false;
            }
            out->meshIndex = asset.surfaces[0].meshIndex;
            out->materialName = kQrayMeatMaterialName;
            out->vertices = cap.vertices;
            out->numVertices = cap.num_vertices;
            out->indices = cap.indices;
            out->numIndices = cap.num_indices;
            out->meatCap = true;
            return true;
        }
        return false;
    }

    if (!render.vertices || surfaceIndex >= asset.surfaces.size())
    {
        return false;
    }
    const RigSurfaceMeta &meta = asset.surfaces[surfaceIndex];
    if (static_cast<size_t>(meta.firstVert) + meta.numVerts > render.num_vertices)
    {
        return false;
    }
    out->meshIndex = meta.meshIndex;
    out->materialName = meta.materialName.c_str();
    out->vertices = render.vertices + meta.firstVert;
    out->numVertices = meta.numVerts;
    out->indices = meta.indices.data();
    out->numIndices = static_cast<uint32_t>(meta.indices.size());
    out->meatCap = false;
    return true;
}

uint32_t QrayPhysics_GetChunkViewCount(void)
{
    return static_cast<uint32_t>(g_chunkViews.size());
}

bool QrayPhysics_GetChunkView(uint32_t index, QrayChunkView *out)
{
    if (out)
    {
        *out = QrayChunkView{};
    }
    if (!out || index >= g_chunkViews.size())
    {
        return false;
    }
    *out = g_chunkViews[index].view;
    return true;
}
