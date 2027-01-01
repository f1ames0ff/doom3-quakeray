#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/DeclManager.h"
#include "framework/FileSystem.h"
#include "framework/QrayGamePhysics.h"
#include "cm/CollisionModel.h"
#include "idlib/math/Math.h"
#include "renderer/Material.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayGameplayFx.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayPhysicsPure.h"
#include "renderer/qray/QrayScene.h"
#include "renderer/qray/D3Model.h"
#include "sound/sound.h"

#include <EditorSceneRuntime.h>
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
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

idCVar r_qrayPhysics("r_qrayPhysics", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                     "enable QuakeRay Jolt physics core & dismemberment bridge");
idCVar r_qrayPhysicsObjects("r_qrayPhysicsObjects", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                            "Enable Jolt rigid-body physics for Doom 3 level objects");
idCVar r_qrayDismember("r_qrayDismember", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                       "enable QuakeRay progressive dismemberment and limb severing");
idCVar r_qrayDismemberPath("r_qrayDismemberPath", "", CVAR_RENDERER | CVAR_ARCHIVE,
                           "optional override path to qray.dismember.yaml");
idCVar r_qrayImpulseScale("r_qrayImpulseScale", "1.0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                          "master multiplier for QuakeRay ragdoll and gore impulse");
idCVar r_qrayImpulsePistol("r_qrayImpulsePistol", "0.45", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                           "QuakeRay ragdoll impulse scale for pistol / generic bullets");
idCVar r_qrayImpulseMachinegun("r_qrayImpulseMachinegun", "0.45", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                               "QuakeRay ragdoll impulse scale for machinegun");
idCVar r_qrayImpulseChaingun("r_qrayImpulseChaingun", "0.50", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                             "QuakeRay ragdoll impulse scale for chaingun");
idCVar r_qrayImpulseMelee("r_qrayImpulseMelee", "0.55", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                          "QuakeRay ragdoll impulse scale for melee / fist / chainsaw");
idCVar r_qrayImpulsePlasma("r_qrayImpulsePlasma", "0.65", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                           "QuakeRay ragdoll impulse scale for plasma gun");
idCVar r_qrayImpulseShotgun("r_qrayImpulseShotgun", "0.50", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                            "QuakeRay ragdoll impulse scale for shotgun");
idCVar r_qrayImpulseShotgunDouble("r_qrayImpulseShotgunDouble", "0.65", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                                  "QuakeRay ragdoll impulse scale for RoE double shotgun");
idCVar r_qrayImpulseGrenade("r_qrayImpulseGrenade", "0.65", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                            "QuakeRay ragdoll impulse scale for hand grenades");
idCVar r_qrayImpulseRocket("r_qrayImpulseRocket", "0.75", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                           "QuakeRay ragdoll impulse scale for rocket launcher");
idCVar r_qrayImpulseBfg("r_qrayImpulseBfg", "0.90", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT,
                        "QuakeRay ragdoll impulse scale for BFG");

namespace
{

bool g_initialized = false;
bool g_cmdRegistered = false;
bool g_drawCollisionBoxes = false;
bool g_gameDrivenStepping = false;
size_t g_worldTris = 0;
std::unordered_map<uint32_t, std::array<float, 3>> g_activeRigidHandles;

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
constexpr int kMaxChunkSpawnBurstsPerCall = 8;
constexpr int kMaxChunkSoundsPerFrame = 4;
constexpr size_t kPhysicsSoundEmitterPoolSize = 8u;

struct LiquidBox
{
    float minsQu[3] = { 0.0f, 0.0f, 0.0f };
    float maxsQu[3] = { 0.0f, 0.0f, 0.0f };
};

struct PendingCrushEvent
{
    int entnum = -1;
    float posQu[3] = { 0.0f, 0.0f, 0.0f };
};

struct ChunkTrailState
{
    bool valid = false;
    uint32_t slotId = 0u;
    const void *modelKey = nullptr;
    float prevPosQu[3] = { 0.0f, 0.0f, 0.0f };
};

struct CapBleedState
{
    bool active = false;
    float durationSec = 0.0f;
    float elapsedSec = 0.0f;
    float nextEmitSec = 0.0f;
    float emitIntervalSec = 0.045f;
    uint32_t rng = 1u;
};

struct RagdollBleedState
{
    bool valid = false;
    bool wasSevered = false;
    uint32_t lastSeverGen = 0u;
    CapBleedState bleed{};
};

struct ChunkBleedSlotState
{
    bool seen = false;
    uint32_t slotId = 0u;
    const void *modelKey = nullptr;
    CapBleedState bleed{};
};

struct FrozenChunkBleedState
{
    const void *modelKey = nullptr;
    CapBleedState bleed{};
};

std::unordered_map<std::string, std::unique_ptr<RagdollRigAsset>> g_ragdollRigs;
std::unordered_map<int, ActiveRagdoll> g_activeRagdolls;
std::unordered_map<int, EntitySkinOverride> g_entitySkinOverrides;
int g_nextEntitySkinToken = 1;
std::vector<CollectedChunkView> g_chunkViews;
std::array<ChunkTrailState, QR_MAX_ACTIVE_CHUNKS> g_chunkTrails{};
std::unordered_map<int, RagdollBleedState> g_ragdollBleeds;
std::array<ChunkBleedSlotState, QR_MAX_ACTIVE_CHUNKS> g_chunkBleeds{};
std::unordered_map<uint32_t, FrozenChunkBleedState> g_frozenChunkBleeds;
uint32_t g_bleedRngCounter = 0x9E3779B9u;
std::vector<QrayLiquidIsland> g_staticLiquidIslands;
std::vector<LiquidBox> g_gameLiquidBoxes;
std::deque<PendingCrushEvent> g_pendingCrushedForGame;
std::array<idSoundEmitter *, kPhysicsSoundEmitterPoolSize> g_soundEmitters{};
idSoundWorld *g_soundEmitterWorld = nullptr;
size_t g_nextSoundEmitter = 0u;
uint32_t g_fleshSoundCounter = 0u;
uint64_t g_chunkFrozenEpoch = 1ull;
int g_cmWaterState = 0; // 0 = unchecked, 1 = model 0 has CONTENTS_WATER, -1 = unavailable / no water
bool g_wasPhysicsEnabled = true;

bool QrayPointInLiquid(const float posQu[3]);
void CollectChunkViews(void);
void BumpChunkFrozenEpoch(void);
void ResetChunkTrailStates(void);
void ResetSeverBleedStates(void);
void ShutdownPhysicsAudioEmitters(void);

void ResetDynamicPhysicsHostState(void)
{
    ShutdownPhysicsAudioEmitters();
    g_activeRagdolls.clear();
    g_activeRigidHandles.clear();
    g_gameDrivenStepping = false;
    g_chunkViews.clear();
    g_entitySkinOverrides.clear();
    g_nextEntitySkinToken = 1;
    g_pendingCrushedForGame.clear();
    ResetChunkTrailStates();
    ResetSeverBleedStates();
    BumpChunkFrozenEpoch();
    QR_PhysicsCore_ClearDynamic();
    QR_PhysicsCore_ResetFrozenStaticPromotion();
}

void BumpChunkFrozenEpoch(void)
{
    g_chunkFrozenEpoch = (g_chunkFrozenEpoch + 1ull) & 0x1FFull;
    if (g_chunkFrozenEpoch == 0ull)
    {
        g_chunkFrozenEpoch = 1ull;
    }
}

void ResetLiquidQueryCache(void)
{
    g_staticLiquidIslands.clear();
    g_gameLiquidBoxes.clear();
    g_cmWaterState = 0;
}

void ResetChunkTrailStates(void)
{
    g_chunkTrails.fill(ChunkTrailState{});
}

void ResetSeverBleedStates(void)
{
    g_ragdollBleeds.clear();
    g_chunkBleeds.fill(ChunkBleedSlotState{});
    g_frozenChunkBleeds.clear();
}

uint32_t NextBleedRand(uint32_t &state)
{
    if (state == 0u)
    {
        state = 0xA341316Cu;
    }
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

float BleedRand01(uint32_t &state)
{
    return static_cast<float>(NextBleedRand(state) & 0xFFFFu) / 65535.0f;
}

void StartCapBleed(CapBleedState &bleed, uint32_t seed)
{
    bleed = CapBleedState{};
    bleed.active = true;
    bleed.rng = seed ? seed : 0x1234567u;
    // Random 1-3 seconds of continuous blood pouring after a limb is severed.
    bleed.durationSec = QrayGameplayFx_ScaleBleedDuration(BleedRand01(bleed.rng));
    bleed.emitIntervalSec = 0.035f + BleedRand01(bleed.rng) * 0.025f;
    bleed.elapsedSec = 0.0f;
    bleed.nextEmitSec = 0.0f;
}

bool NormalizeBleedDir3(const float in[3], float out[3])
{
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (!std::isfinite(lenSq) || lenSq < 1e-8f)
    {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = -1.0f;
        return false;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    out[0] = in[0] * inv;
    out[1] = in[1] * inv;
    out[2] = in[2] * inv;
    return true;
}

bool ComputeRagdollCapCentroid(const float pelvisWorldQu[3], const qr_chunk_surf_render_t &cap,
                               float outPosQu[3], float outNormalQu[3])
{
    if (!pelvisWorldQu || !cap.vertices || cap.num_vertices == 0u)
    {
        return false;
    }
    float localSum[3] = { 0.0f, 0.0f, 0.0f };
    float normSum[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < cap.num_vertices; ++i)
    {
        const QrVertex &v = cap.vertices[i];
        if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) ||
            !std::isfinite(v.position[2]))
        {
            continue;
        }
        localSum[0] += v.position[0];
        localSum[1] += v.position[1];
        localSum[2] += v.position[2];
        if (std::isfinite(v.normal[0]) && std::isfinite(v.normal[1]) && std::isfinite(v.normal[2]))
        {
            normSum[0] += v.normal[0];
            normSum[1] += v.normal[1];
            normSum[2] += v.normal[2];
        }
        ++count;
    }
    if (count == 0u)
    {
        return false;
    }
    const float inv = 1.0f / static_cast<float>(count);
    const float localC[3] = { localSum[0] * inv, localSum[1] * inv, localSum[2] * inv };
    outPosQu[0] = pelvisWorldQu[0] + localC[0];
    outPosQu[1] = pelvisWorldQu[1] + localC[1];
    outPosQu[2] = pelvisWorldQu[2] + localC[2];
    float n[3] = { normSum[0], normSum[1], normSum[2] };
    if (!NormalizeBleedDir3(n, n))
    {
        NormalizeBleedDir3(localC, n);
    }
    if (n[0] * localC[0] + n[1] * localC[1] + n[2] * localC[2] < 0.0f)
    {
        n[0] = -n[0];
        n[1] = -n[1];
        n[2] = -n[2];
    }
    outNormalQu[0] = n[0];
    outNormalQu[1] = n[1];
    outNormalQu[2] = n[2];
    return true;
}

bool ComputeChunkCapCentroid(const qr_chunk_render_t &chunk, float outPosQu[3], float outNormalQu[3])
{
    if (!chunk.meat_cap.vertices || chunk.meat_cap.num_vertices == 0u)
    {
        return false;
    }
    float localSum[3] = { 0.0f, 0.0f, 0.0f };
    float normSum[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < chunk.meat_cap.num_vertices; ++i)
    {
        const QrVertex &v = chunk.meat_cap.vertices[i];
        if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) ||
            !std::isfinite(v.position[2]))
        {
            continue;
        }
        localSum[0] += v.position[0];
        localSum[1] += v.position[1];
        localSum[2] += v.position[2];
        if (std::isfinite(v.normal[0]) && std::isfinite(v.normal[1]) && std::isfinite(v.normal[2]))
        {
            normSum[0] += v.normal[0];
            normSum[1] += v.normal[1];
            normSum[2] += v.normal[2];
        }
        ++count;
    }
    if (count == 0u)
    {
        return false;
    }
    const float inv = 1.0f / static_cast<float>(count);
    const float localC[3] = { localSum[0] * inv, localSum[1] * inv, localSum[2] * inv };
    const float ln[3] = { normSum[0] * inv, normSum[1] * inv, normSum[2] * inv };
    const QrTransform &xf = chunk.transform;
    outPosQu[0] = xf.matrix[0][0] * localC[0] + xf.matrix[0][1] * localC[1] +
                  xf.matrix[0][2] * localC[2] + chunk.curr_pos_qu[0];
    outPosQu[1] = xf.matrix[1][0] * localC[0] + xf.matrix[1][1] * localC[1] +
                  xf.matrix[1][2] * localC[2] + chunk.curr_pos_qu[1];
    outPosQu[2] = xf.matrix[2][0] * localC[0] + xf.matrix[2][1] * localC[1] +
                  xf.matrix[2][2] * localC[2] + chunk.curr_pos_qu[2];
    float wn[3] = {
        xf.matrix[0][0] * ln[0] + xf.matrix[0][1] * ln[1] + xf.matrix[0][2] * ln[2],
        xf.matrix[1][0] * ln[0] + xf.matrix[1][1] * ln[1] + xf.matrix[1][2] * ln[2],
        xf.matrix[2][0] * ln[0] + xf.matrix[2][1] * ln[1] + xf.matrix[2][2] * ln[2],
    };
    const float worldFromCom[3] = {
        outPosQu[0] - chunk.curr_pos_qu[0],
        outPosQu[1] - chunk.curr_pos_qu[1],
        outPosQu[2] - chunk.curr_pos_qu[2],
    };
    if (!NormalizeBleedDir3(wn, wn))
    {
        NormalizeBleedDir3(worldFromCom, wn);
    }
    if (wn[0] * worldFromCom[0] + wn[1] * worldFromCom[1] + wn[2] * worldFromCom[2] < 0.0f)
    {
        wn[0] = -wn[0];
        wn[1] = -wn[1];
        wn[2] = -wn[2];
    }
    outNormalQu[0] = wn[0];
    outNormalQu[1] = wn[1];
    outNormalQu[2] = wn[2];
    return true;
}

void StepCapBleeding(CapBleedState &bleed, float dt, const float posQu[3], const float outwardQu[3],
                     const float velQu[3], int &burstBudget)
{
    if (!bleed.active)
    {
        return;
    }
    bleed.elapsedSec += dt;
    if (bleed.elapsedSec >= bleed.durationSec)
    {
        bleed.active = false;
        return;
    }
    if (burstBudget <= 0)
    {
        if (bleed.nextEmitSec < bleed.elapsedSec)
        {
            bleed.nextEmitSec = bleed.elapsedSec;
        }
        return;
    }
    const bool inLiquid = QrayPointInLiquid(posQu);
    float velDir[3] = { 0.0f, 0.0f, 0.0f };
    float velWeight = 0.0f;
    if (velQu)
    {
        const float speed = std::sqrt(velQu[0] * velQu[0] + velQu[1] * velQu[1] +
                                      velQu[2] * velQu[2]);
        if (std::isfinite(speed) && speed > 1.0f)
        {
            NormalizeBleedDir3(velQu, velDir);
            velWeight = std::min(0.35f, speed / 280.0f);
        }
    }

    int guard = 0;
    while (bleed.elapsedSec >= bleed.nextEmitSec && bleed.active && guard++ < 2 && burstBudget > 0)
    {
        bleed.nextEmitSec += bleed.emitIntervalSec * (0.8f + 0.4f * BleedRand01(bleed.rng));
        float dir[3] = {
            outwardQu[0] * 0.28f + velDir[0] * velWeight + (BleedRand01(bleed.rng) - 0.5f) * 0.32f,
            outwardQu[1] * 0.28f + velDir[1] * velWeight + (BleedRand01(bleed.rng) - 0.5f) * 0.32f,
            -1.0f + velDir[2] * velWeight + (BleedRand01(bleed.rng) - 0.5f) * 0.22f,
        };
        NormalizeBleedDir3(dir, dir);
        const int mainCount = 1 + static_cast<int>(BleedRand01(bleed.rng) * 2.2f);
        const int fineCount = 1 + static_cast<int>(BleedRand01(bleed.rng) * 1.8f);
        QrayGameplayFx_SpawnBloodStream(posQu, dir, mainCount, 18.0f, 62.0f, true, inLiquid);
        QrayGameplayFx_SpawnBloodStream(posQu, dir, fineCount, 28.0f, 85.0f, false, inLiquid);
        --burstBudget;
    }
}

void UpdateSeverBleeding(float dt)
{
    if (dt <= 0.0f)
    {
        return;
    }
    int burstBudget = 12;
    const uint32_t frameSalt = NextBleedRand(g_bleedRngCounter);

    // 1. Severed ragdoll bodies (remaining torso stump with cut cap).
    for (auto it = g_activeRagdolls.begin(); it != g_activeRagdolls.end(); ++it)
    {
        const int entnum = it->first;
        const ActiveRagdoll &entry = it->second;
        qr_ragdoll_render_t render{};
        if (!entry.asset ||
            QR_PhysicsCore_GetRagdollRender(entnum, entry.asset, &render) == 0 || !render.active)
        {
            g_ragdollBleeds.erase(entnum);
            continue;
        }
        RagdollBleedState &st = g_ragdollBleeds[entnum];
        const bool newlySevered =
            render.is_severed != 0 &&
            (!st.valid || !st.wasSevered || st.lastSeverGen != render.sever_gen);
        st.valid = true;
        st.wasSevered = (render.is_severed != 0);
        st.lastSeverGen = render.sever_gen;
        if (newlySevered)
        {
            const uint32_t seed = (static_cast<uint32_t>(entnum + 1) * 2654435761u) ^
                                  (render.sever_gen * 2246822519u) ^ frameSalt;
            StartCapBleed(st.bleed, seed ? seed : (frameSalt | 1u));
        }
        if (st.bleed.active && render.is_severed)
        {
            qr_chunk_surf_render_t cap{};
            if (QR_PhysicsCore_GetSeveredRagdollCap(entnum, entry.asset, &cap) == 1 &&
                cap.vertices && cap.num_vertices > 0u && cap.num_indices >= 3u)
            {
                float capPos[3]{};
                float capNormal[3]{};
                if (ComputeRagdollCapCentroid(render.pelvis_world_qu, cap, capPos, capNormal))
                {
                    StepCapBleeding(st.bleed, dt, capPos, capNormal, nullptr, burstBudget);
                }
            }
        }
    }

    // 2. Active dynamic chunks with meat caps (severed limbs / dismembered pieces).
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        ChunkBleedSlotState &st = g_chunkBleeds[slot];
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) == 0 || !chunk.active ||
            chunk.is_weapon_prop)
        {
            st = ChunkBleedSlotState{};
            continue;
        }
        const bool hasCap = chunk.meat_cap.vertices && chunk.meat_cap.num_vertices > 0u &&
                            chunk.meat_cap.num_indices >= 3u;
        const bool sameChunk = st.seen && st.slotId == chunk.slot_id &&
                               st.modelKey == chunk.model_key;
        if (!sameChunk)
        {
            st = ChunkBleedSlotState{};
            st.seen = true;
            st.slotId = chunk.slot_id;
            st.modelKey = chunk.model_key;
            if (hasCap && chunk.age_sec <= 0.5)
            {
                const uint32_t ptrBits =
                    static_cast<uint32_t>(reinterpret_cast<uintptr_t>(chunk.model_key));
                const uint32_t seed = (chunk.slot_id * 2654435761u) ^ ptrBits ^ (frameSalt * 33u + 7u);
                StartCapBleed(st.bleed, seed ? seed : (frameSalt | 1u));
            }
        }
        if (hasCap && st.bleed.active)
        {
            float capPos[3]{};
            float capNormal[3]{};
            if (ComputeChunkCapCentroid(chunk, capPos, capNormal))
            {
                const float invDt = 1.0f / std::max(dt, 0.001f);
                const float vel[3] = {
                    (chunk.curr_pos_qu[0] - chunk.prev_pos_qu[0]) * invDt,
                    (chunk.curr_pos_qu[1] - chunk.prev_pos_qu[1]) * invDt,
                    (chunk.curr_pos_qu[2] - chunk.prev_pos_qu[2]) * invDt,
                };
                StepCapBleeding(st.bleed, dt, capPos, capNormal, vel, burstBudget);
            }
        }
    }

    // 3. Frozen chunks (settled limbs/remnants that froze while still within their bleed window).
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) == 0 || !chunk.active ||
            chunk.is_weapon_prop)
        {
            continue;
        }
        const bool hasCap = chunk.meat_cap.vertices && chunk.meat_cap.num_vertices > 0u &&
                            chunk.meat_cap.num_indices >= 3u;
        if (!hasCap)
        {
            continue;
        }
        auto fit = g_frozenChunkBleeds.find(chunk.slot_id);
        if (fit == g_frozenChunkBleeds.end())
        {
            FrozenChunkBleedState fresh{};
            fresh.modelKey = chunk.model_key;
            const uint32_t ptrBits =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(chunk.model_key));
            const uint32_t seed = (chunk.slot_id * 2654435761u) ^ ptrBits ^ (frameSalt * 17u + 3u);
            StartCapBleed(fresh.bleed, seed ? seed : (frameSalt | 1u));
            fit = g_frozenChunkBleeds.emplace(chunk.slot_id, fresh).first;
        }
        FrozenChunkBleedState &st = fit->second;
        if (st.modelKey != chunk.model_key)
        {
            st.modelKey = chunk.model_key;
            const uint32_t ptrBits =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(chunk.model_key));
            const uint32_t seed = (chunk.slot_id * 2654435761u) ^ ptrBits ^ (frameSalt * 17u + 3u);
            StartCapBleed(st.bleed, seed ? seed : (frameSalt | 1u));
        }
        if (st.bleed.active)
        {
            float capPos[3]{};
            float capNormal[3]{};
            if (ComputeChunkCapCentroid(chunk, capPos, capNormal))
            {
                StepCapBleeding(st.bleed, dt, capPos, capNormal, nullptr, burstBudget);
            }
        }
    }
    if (!g_frozenChunkBleeds.empty() && frozenCount == 0u)
    {
        g_frozenChunkBleeds.clear();
    }
}

void UpdateChunkBloodTrails(void)
{
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        ChunkTrailState &state = g_chunkTrails[slot];
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) == 0 || !chunk.active)
        {
            state.valid = false;
            continue;
        }
        if (chunk.is_weapon_prop || chunk.sleeping || chunk.age_sec >= 2.2)
        {
            state.valid = false;
            continue;
        }
        const bool sameChunk = state.valid && state.slotId == chunk.slot_id &&
                               state.modelKey == chunk.model_key;
        if (sameChunk)
        {
            const bool heavy = (chunk.num_surfaces > 1u) || (chunk.meat_cap.num_vertices > 24u);
            QrayGameplayFx_SpawnGibTrail(state.prevPosQu, chunk.curr_pos_qu, heavy,
                                         QrayPointInLiquid(chunk.curr_pos_qu));
        }
        state.valid = true;
        state.slotId = chunk.slot_id;
        state.modelKey = chunk.model_key;
        std::copy_n(chunk.curr_pos_qu, 3, state.prevPosQu);
    }
}

void EmitChunkBloodBurst(const float originQu[3], const float dir[3], float scale);

void ShutdownPhysicsAudioEmitters(void)
{
    for (idSoundEmitter *&em : g_soundEmitters)
    {
        if (em)
        {
            em->Free(true);
            em = nullptr;
        }
    }
    g_soundEmitterWorld = nullptr;
    g_nextSoundEmitter = 0u;
}

void PlayPhysicsWorldSound(const float posQu[3], const char *shaderName, float volumeDbOffset)
{
    if (!soundSystem || !declManager || !shaderName || shaderName[0] == '\0' || !posQu ||
        !std::isfinite(posQu[0]) || !std::isfinite(posQu[1]) || !std::isfinite(posQu[2]))
    {
        return;
    }
    idSoundWorld *sw = soundSystem->GetPlayingSoundWorld();
    if (!sw || sw->IsPaused())
    {
        return;
    }
    if (g_soundEmitterWorld != sw)
    {
        ShutdownPhysicsAudioEmitters();
        g_soundEmitterWorld = sw;
    }
    const idSoundShader *shader = declManager->FindSound(shaderName, false);
    if (!shader)
    {
        return;
    }
    idSoundEmitter *&em = g_soundEmitters[g_nextSoundEmitter];
    g_nextSoundEmitter = (g_nextSoundEmitter + 1u) % kPhysicsSoundEmitterPoolSize;
    if (!em)
    {
        em = sw->AllocSoundEmitter();
    }
    if (!em)
    {
        return;
    }
    const soundShaderParms_t *baseParms = shader->GetParms();
    soundShaderParms_t parms = baseParms ? *baseParms : soundShaderParms_t{};
    parms.volume += volumeDbOffset;
    const idVec3 origin(posQu[0], posQu[1], posQu[2]);
    em->UpdateEmitter(origin, 0, &parms);
    const float diversity = static_cast<float>((g_fleshSoundCounter++) & 0xFFu) / 256.0f;
    em->StartSound(shader, SCHANNEL_ANY, diversity, 0);
}

bool ReadFileToString(const std::string &osPath, std::string &out)
{
    out.clear();
    if (osPath.empty())
    {
        return false;
    }
    std::ifstream f(osPath, std::ios::binary | std::ios::ate);
    if (!f)
    {
        return false;
    }
    const std::streamsize sz = f.tellg();
    if (sz <= 0 || sz > 16 * 1024 * 1024)
    {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(out.data(), sz))
    {
        out.clear();
        return false;
    }
    return true;
}

bool ReadVfsFileToString(const char *relPath, std::string &out)
{
    out.clear();
    if (!fileSystem || !relPath || relPath[0] == '\0')
    {
        return false;
    }
    void *buf = nullptr;
    const int len = fileSystem->ReadFile(relPath, &buf, nullptr);
    if (len <= 0 || !buf)
    {
        if (buf)
        {
            fileSystem->FreeFile(buf);
        }
        return false;
    }
    out.assign(static_cast<const char *>(buf), static_cast<size_t>(len));
    fileSystem->FreeFile(buf);
    return true;
}

std::string JoinOsPath(const char *base, const char *mod, const char *file)
{
    if (!base || base[0] == '\0' || !file || file[0] == '\0')
    {
        return "";
    }
    std::string p(base);
    if (!p.empty() && p.back() != '/' && p.back() != '\\')
    {
        p.push_back('/');
    }
    if (mod && mod[0] != '\0')
    {
        p += mod;
        if (p.back() != '/' && p.back() != '\\')
        {
            p.push_back('/');
        }
    }
    p += file;
    return p;
}

void BindPresetToRigAsset(RagdollRigAsset &asset)
{
    asset.hasPreset = false;
    asset.preset = qr_dismember_preset_t{};
    if (!asset.rig)
    {
        return;
    }
    char normName[64]{};
    QR_DismemberPresets_NormalizeModelName(asset.path.c_str(), normName, sizeof(normName));
    const qr_dismember_preset_t *preset =
        QR_DismemberPresets_Find(normName, asset.rig->mesh_topology_hash);
    if (!preset)
    {
        preset = QR_DismemberPresets_Find(normName, 0ull);
    }
    if (preset)
    {
        asset.preset = *preset;
        asset.hasPreset = true;
    }
}

void ReloadDismemberPresets(void)
{
    if (!g_initialized)
    {
        return;
    }
    QR_DismemberPresets_Clear();

    const char *basePath = cvarSystem ? cvarSystem->GetCVarString("fs_basepath") : "";
    const char *savePath = cvarSystem ? cvarSystem->GetCVarString("fs_savepath") : "";
    const char *fsGame = cvarSystem ? cvarSystem->GetCVarString("fs_game") : "";
    const bool hasActiveMod = fsGame && fsGame[0] != '\0' && idStr::Icmp(fsGame, "base") != 0;

    std::string baseYaml;
    if (ReadFileToString(JoinOsPath(basePath, "base", "qray.dismember.yaml"), baseYaml) ||
        ReadFileToString(JoinOsPath(savePath, "base", "qray.dismember.yaml"), baseYaml) ||
        (!hasActiveMod && ReadVfsFileToString("qray.dismember.yaml", baseYaml)))
    {
        QR_DismemberPresets_LoadYamlBuffer(baseYaml.data(), baseYaml.size(), 0u);
    }

    if (hasActiveMod)
    {
        std::string modYaml;
        if (ReadFileToString(JoinOsPath(basePath, fsGame, "qray.dismember.yaml"), modYaml) ||
            ReadFileToString(JoinOsPath(savePath, fsGame, "qray.dismember.yaml"), modYaml) ||
            ReadVfsFileToString("qray.dismember.yaml", modYaml))
        {
            if (modYaml != baseYaml)
            {
                QR_DismemberPresets_LoadYamlBuffer(modYaml.data(), modYaml.size(), 1u);
            }
        }
    }

    const char *overridePath = r_qrayDismemberPath.GetString();
    if (overridePath && overridePath[0] != '\0')
    {
        std::string overrideYaml;
        if (ReadFileToString(overridePath, overrideYaml))
        {
            QR_DismemberPresets_LoadYamlBuffer(overrideYaml.data(), overrideYaml.size(), 1u);
        }
    }

    for (auto &kv : g_ragdollRigs)
    {
        if (kv.second)
        {
            BindPresetToRigAsset(*kv.second);
        }
    }
}

void EraseActiveRagdollAndToken(int entnum)
{
    const auto it = g_activeRagdolls.find(entnum);
    if (it == g_activeRagdolls.end())
    {
        return;
    }
    const int oldToken = it->second.skinToken;
    g_activeRagdolls.erase(it);
    if (oldToken <= 0)
    {
        return;
    }
    bool referencedByChunk = false;
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) != 0 && chunk.active != 0 &&
            chunk.skinnum == oldToken)
        {
            referencedByChunk = true;
            break;
        }
    }
    if (!referencedByChunk)
    {
        const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
        for (uint32_t i = 0u; i < frozenCount; ++i)
        {
            qr_chunk_render_t chunk{};
            if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0 &&
                chunk.skinnum == oldToken)
            {
                referencedByChunk = true;
                break;
            }
        }
    }
    if (!referencedByChunk)
    {
        g_entitySkinOverrides.erase(oldToken);
    }
}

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
        EmitChunkBloodBurst(chunk.curr_pos_qu, kUp, 1.0f);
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
        EmitChunkBloodBurst(chunk.curr_pos_qu, kUp, 1.0f);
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
    const float master = std::max(0.0f, r_qrayImpulseScale.GetFloat());
    float perWeapon = QrayDefaultWeaponImpulseScale(weaponClass);
    switch (weaponClass)
    {
    case QRAY_WPN_BULLET:
        perWeapon = r_qrayImpulsePistol.GetFloat();
        break;
    case QRAY_WPN_MACHINEGUN:
        perWeapon = r_qrayImpulseMachinegun.GetFloat();
        break;
    case QRAY_WPN_CHAINGUN:
        perWeapon = r_qrayImpulseChaingun.GetFloat();
        break;
    case QRAY_WPN_SHOTGUN:
        perWeapon = r_qrayImpulseShotgun.GetFloat();
        break;
    case QRAY_WPN_SHOTGUN_DOUBLE:
        perWeapon = r_qrayImpulseShotgunDouble.GetFloat();
        break;
    case QRAY_WPN_PLASMA:
        perWeapon = r_qrayImpulsePlasma.GetFloat();
        break;
    case QRAY_WPN_MELEE:
        perWeapon = r_qrayImpulseMelee.GetFloat();
        break;
    case QRAY_WPN_GRENADE:
        perWeapon = r_qrayImpulseGrenade.GetFloat();
        break;
    case QRAY_WPN_EXPLOSIVE:
        perWeapon = r_qrayImpulseRocket.GetFloat();
        break;
    case QRAY_WPN_FULL:
        perWeapon = r_qrayImpulseBfg.GetFloat();
        break;
    default:
        break;
    }
    return master * std::max(0.0f, perWeapon);
}

int QrayComputeSeverCount(int weaponClass, float damage, uint32_t, int isLarge, int hasQuad,
                          int remainingParts, void *)
{
    if (remainingParts <= 0 || !QrayIsDismemberWeaponClass(weaponClass))
    {
        return 0;
    }
    const float scaledDamage = damage * (hasQuad ? 2.0f : 1.0f);
    int severCount = 0;
    switch (weaponClass)
    {
    case QRAY_WPN_SHOTGUN_DOUBLE:
        severCount = (scaledDamage >= 120.0f) ? 3 : 2;
        break;
    case QRAY_WPN_SHOTGUN:
        severCount = (scaledDamage >= 90.0f) ? 2 : 1;
        break;
    case QRAY_WPN_PLASMA:
        severCount = (scaledDamage >= 60.0f) ? 2 : (scaledDamage >= 10.0f) ? 1 : 0;
        break;
    case QRAY_WPN_EXPLOSIVE:
    case QRAY_WPN_GRENADE:
        severCount = 4;
        break;
    case QRAY_WPN_FULL:
        severCount = remainingParts;
        break;
    default:
        return 0;
    }
    if (isLarge && weaponClass != QRAY_WPN_FULL)
    {
        severCount = std::min(severCount, 2);
    }
    return std::min(severCount, remainingParts);
}

uint32_t QrayClassifyHit(int weaponClass, float damage, int hasQuad, void *)
{
    (void)damage;
    (void)hasQuad;
    // Doom 3 has no nail-gun / stake weapons, so wall pinning is completely disabled (PHYS-10 N/A).
    uint32_t flags = 0u;
    if (!QrayIsDismemberWeaponClass(weaponClass))
    {
        return flags;
    }
    if (weaponClass == QRAY_WPN_EXPLOSIVE || weaponClass == QRAY_WPN_GRENADE)
    {
        flags |= QR_PHYSICS_HIT_EXPLOSION | QR_PHYSICS_HIT_HEAVY_SEVER;
    }
    else if (weaponClass == QRAY_WPN_FULL || weaponClass == QRAY_WPN_SHOTGUN_DOUBLE ||
             weaponClass == QRAY_WPN_SHOTGUN || weaponClass == QRAY_WPN_PLASMA)
    {
        flags |= QR_PHYSICS_HIT_HEAVY_SEVER;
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

    BindPresetToRigAsset(*asset);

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
    else if (in->jointMats12 && in->numJoints > 0 && common)
    {
        common->Warning("QuakeRay Physics: joint count mismatch for '%s' (%d vs rig %u); using bind pose",
                        asset->path.c_str(), in->numJoints, static_cast<unsigned>(rig->num_bones));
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

    desc.impulse.has_impulse = in->hasImpulse ? 1 : 0;
    desc.impulse.is_explosion = in->isExplosion ? 1 : 0;
    desc.impulse.is_direct_hit = in->isDirectHit ? 1 : 0;
    desc.impulse.damage = in->damage;
    const bool presetNoGib = asset->hasPreset && asset->preset.tier_override == QR_TIER_OVR_NOGIB;
    const bool weaponCanDismember = QrayIsDismemberWeaponClass(in->weaponClass) != 0;
    const bool dismemberEnabled = r_qrayDismember.GetBool() && !presetNoGib && weaponCanDismember;
    const int severCount = (fullDismember || !dismemberEnabled)
                               ? 0
                               : std::max(0, in->severCount > 0 ? in->severCount : (in->severLimb ? 1 : 0));
    // Direct-hit ragdoll spawn already multiplies by QrayWeaponImpulseScale inside the SDK.
    // Explosions and full chunk launches only read desc.impulse_scale, so apply QrayWeaponImpulseScale once here.
    const float rawScale = (in->impulseScale > 0.0f) ? in->impulseScale : 1.0f;
    const bool usesSpawnImpulseScaleOnly = fullDismember || (in->isExplosion && !in->isDirectHit);
    desc.impulse_scale = usesSpawnImpulseScaleOnly
                             ? (rawScale * QrayWeaponImpulseScale(in->weaponClass, nullptr))
                             : rawScale;
    desc.impulse.sever_limb = (severCount > 0) ? 1 : 0;
    desc.impulse.dismember_zone = fullDismember ? QR_DISMEMBER_FULL
                                                : std::clamp(in->dismemberZone, 0, 2);
    desc.impulse.cut_seed = in->cutSeed ? in->cutSeed
                                        : (static_cast<uint32_t>(in->entnum) * 747796405u + 1u);
    desc.impulse.allow_gib = (in->allowGib && dismemberEnabled) ? 1 : 0;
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
    int tierHint = in->tierHint;
    if (asset->hasPreset)
    {
        if (asset->preset.tier_override == QR_TIER_OVR_LARGE)
        {
            tierHint = 2;
        }
        else if (asset->preset.tier_override == QR_TIER_OVR_NORMAL)
        {
            tierHint = 1;
        }
    }
    desc.tier_hint = tierHint;
    desc.disable_post_death_dismember = (in->disablePostDeathDismember || presetNoGib) ? 1 : 0;
    desc.allow_wall_pin = 0; // Doom 3 has no wall-pinning weapons (PHYS-10 N/A)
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

    if (g_activeRagdolls.find(in->entnum) != g_activeRagdolls.end())
    {
        EraseActiveRagdollAndToken(in->entnum);
        QR_PhysicsCore_RetireRagdoll(in->entnum);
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
    if (desc.sever_closest_limb > 0)
    {
        QrayGameplayFx_SpawnBlood(desc.impulse.hit_pos_qu, desc.impulse.hit_dir, nullptr, 48,
                                  QrayPointInLiquid(desc.impulse.hit_pos_qu), true);
    }

    ActiveRagdoll entry;
    entry.entnum = in->entnum;
    entry.skinToken = ownerToken;
    entry.asset = asset;
    g_activeRagdolls[in->entnum] = entry;
    return 1;
}

int Bridge_SpawnDismemberedChunks(const qrayGameRagdollSpawn_t *in)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !r_qrayDismember.GetBool() || !in ||
        !in->modelPath)
    {
        return 0;
    }
    RagdollRigAsset *asset = GetOrLoadRagdollAsset(in->modelPath);
    if (!asset || !asset->rig)
    {
        return 0;
    }
    if (asset->hasPreset && asset->preset.tier_override == QR_TIER_OVR_NOGIB)
    {
        return 0;
    }
    if (g_activeRagdolls.find(in->entnum) != g_activeRagdolls.end())
    {
        EraseActiveRagdollAndToken(in->entnum);
        QR_PhysicsCore_RetireRagdoll(in->entnum);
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
    if (severableParts == 0u || !ctx->monsterAllowsGib || !r_qrayDismember.GetBool() ||
        !QrayIsDismemberWeaponClass(ctx->weaponClass) ||
        (asset->hasPreset && asset->preset.tier_override == QR_TIER_OVR_NOGIB))
    {
        return 1;
    }

    bool isLarge = ctx->totalMassKg >= 350.0f || ctx->modelRadiusQu >= 115.0f;
    if (asset->hasPreset)
    {
        if (asset->preset.tier_override == QR_TIER_OVR_LARGE)
        {
            isLarge = true;
        }
        else if (asset->preset.tier_override == QR_TIER_OVR_NORMAL)
        {
            isLarge = false;
        }
    }
    // Single source of truth shared with the SDK callback (Quad doubles the damage).
    int desired = QrayComputeSeverCount(ctx->weaponClass, ctx->damage, 0u, isLarge ? 1 : 0,
                                        ctx->hasQuad, static_cast<int>(severableParts), nullptr);
    if (ctx->isExplosion && desired < 4)
    {
        desired = isLarge ? 2 : 4;
        desired = std::min(desired, static_cast<int>(severableParts));
    }
    if (desired <= 0)
    {
        return 1;
    }

    const int totalSeverable = static_cast<int>(severableParts);
    // Quake-style gib rule: per-monster health threshold, explosions and "full" weapons always gib.
    const float gibThreshold = (ctx->gibHealth < 0.0f) ? ctx->gibHealth : -20.0f;
    const bool fullAllowed = ctx->isExplosion || ctx->weaponClass == QRAY_WPN_FULL ||
                             ctx->healthAfter < gibThreshold;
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
    EraseActiveRagdollAndToken(entnum);
    QR_PhysicsCore_RetireRagdoll(entnum);
}

int Bridge_IsRagdollActive(int entnum)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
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
        EraseActiveRagdollAndToken(entnum);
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

bool IsBonePartSevered(int entnum, const ActiveRagdoll &entry, int boneIndex)
{
    if (!entry.asset || !entry.asset->rig || boneIndex < 0)
    {
        return false;
    }
    const qr_rig_t *rig = entry.asset->rig;
    if (static_cast<uint32_t>(boneIndex) >= rig->num_bones)
    {
        return false;
    }
    const int partIdx = QrayResolveBonePhysPart(rig, boneIndex);
    if (partIdx <= 0 || static_cast<uint32_t>(partIdx) >= rig->num_parts)
    {
        return false;
    }
    qr_ragdoll_render_t render{};
    if (!QR_PhysicsCore_GetRagdollRender(entnum, entry.asset, &render) || !render.active ||
        !render.is_severed)
    {
        return false;
    }
    float partPos[3]{};
    float pelvisPos[3]{};
    if (!QR_PhysicsCore_GetRagdollPartWorldPos(entnum, static_cast<uint32_t>(partIdx), partPos) ||
        !QR_PhysicsCore_GetRagdollPartWorldPos(entnum, 0u, pelvisPos))
    {
        return true;
    }
    const qr_bone_t &partBone = rig->bones[rig->parts[partIdx].bone_index];
    const qr_bone_t &rootBone = rig->bones[rig->parts[0].bone_index];
    const float bdx = partBone.bind_pos[0] - rootBone.bind_pos[0];
    const float bdy = partBone.bind_pos[1] - rootBone.bind_pos[1];
    const float bdz = partBone.bind_pos[2] - rootBone.bind_pos[2];
    const float bindDistSq = bdx * bdx + bdy * bdy + bdz * bdz;
    const float wdx = partPos[0] - pelvisPos[0];
    const float wdy = partPos[1] - pelvisPos[1];
    const float wdz = partPos[2] - pelvisPos[2];
    const float worldDistSq = wdx * wdx + wdy * wdy + wdz * wdz;
    // SDK GetRagdollPartWorldPos falls back to body 0 (pelvis) when part_to_body[p] < 0.
    return bindDistSq > 1.0f && worldDistSq < 1e-4f;
}

int Bridge_IsRagdollPartSevered(int entnum, const char *boneName)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !boneName || !boneName[0])
    {
        return 0;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entnum);
    if (!entry || !entry->asset || !entry->asset->rig)
    {
        return 0;
    }
    const qr_rig_t *rig = entry->asset->rig;
    for (uint32_t b = 0u; b < rig->num_bones; ++b)
    {
        if (EqualBoneName(rig->bones[b].name, boneName))
        {
            return IsBonePartSevered(entnum, *entry, static_cast<int>(b)) ? 1 : 0;
        }
    }
    return 0;
}

int Bridge_IsDeathAnimName(const char *animName)
{
    if (!animName || !animName[0])
    {
        return 0;
    }
    return QR_Rig_IsDeathFrameName(animName) != 0 ? 1 : 0;
}

int Bridge_GetRagdollBoneTransform(int entnum, const char *boneName, float outMat12[12])
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !boneName || !outMat12)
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
    if (boneIndex < 0 || IsBonePartSevered(entnum, *entry, boneIndex))
    {
        return 0;
    }

    qr_ragdoll_render_t render{};
    const bool haveRender =
        QR_PhysicsCore_GetRagdollRender(entnum, entry->asset, &render) != 0 && render.active != 0;
    const uint32_t numParts = std::min<uint32_t>(rig->num_parts, 64u);
    std::array<std::array<float, 3>, 64> partWorldQu{};
    std::array<uint8_t, 64> partValid{};
    float pelvisPos[3]{};
    const bool havePelvis = QR_PhysicsCore_GetRagdollPartWorldPos(entnum, 0u, pelvisPos) != 0;
    for (uint32_t p = 0u; p < numParts; ++p)
    {
        float pos[3]{};
        if (!QR_PhysicsCore_GetRagdollPartWorldPos(entnum, p, pos))
        {
            continue;
        }
        partWorldQu[p][0] = pos[0];
        partWorldQu[p][1] = pos[1];
        partWorldQu[p][2] = pos[2];
        bool severed = false;
        if (p > 0u && havePelvis && haveRender && render.is_severed)
        {
            const qr_bone_t &pb = rig->bones[rig->parts[p].bone_index];
            const qr_bone_t &rb = rig->bones[rig->parts[0].bone_index];
            const float bdx = pb.bind_pos[0] - rb.bind_pos[0];
            const float bdy = pb.bind_pos[1] - rb.bind_pos[1];
            const float bdz = pb.bind_pos[2] - rb.bind_pos[2];
            const float wdx = pos[0] - pelvisPos[0];
            const float wdy = pos[1] - pelvisPos[1];
            const float wdz = pos[2] - pelvisPos[2];
            if ((bdx * bdx + bdy * bdy + bdz * bdz) > 1.0f &&
                (wdx * wdx + wdy * wdy + wdz * wdz) < 1e-4f)
            {
                severed = true;
            }
        }
        if (!severed)
        {
            partValid[p] = 1u;
        }
    }
    return QrayComputeRagdollBoneMat12(rig, boneIndex,
                                       reinterpret_cast<const float (*)[3]>(partWorldQu.data()),
                                       partValid.data(), outMat12)
               ? 1
               : 0;
}

int Bridge_ApplyExplosion(const float posQu[3], float radiusQu, float damage, int weaponClass,
                          int hasQuad, int allowDismember, int affectRigidBodies,
                          qrayGameExplosionResult_t *out)
{
    if (out)
    {
        std::memset(out, 0, sizeof(*out));
    }
    if (!g_initialized || !r_qrayPhysics.GetBool() || !posQu)
    {
        return 0;
    }
    const bool dismemberOk = allowDismember != 0 && r_qrayDismember.GetBool() &&
                             QrayIsDismemberWeaponClass(weaponClass) != 0;
    qr_physics_explosion_desc_t desc{};
    std::copy_n(posQu, 3, desc.pos_qu);
    desc.radius_qu = radiusQu;
    desc.damage = damage;
    desc.weapon_class = (weaponClass != QRAY_WPN_UNKNOWN) ? weaponClass : QRAY_WPN_EXPLOSIVE;
    desc.has_quad = hasQuad ? 1 : 0;
    desc.allow_dismember = dismemberOk ? 1 : 0;
    desc.affect_rigid_bodies = affectRigidBodies ? 1 : 0;

    int retiredEnts[QRAY_MAX_RETIRED_ENTS]{};
    float severPosQu[QRAY_MAX_SEVER_POS][3]{};
    int severCount = 0;
    qr_physics_explosion_out_t sdkOut{};
    sdkOut.retired_ents = retiredEnts;
    sdkOut.sever_pos_qu = severPosQu;
    sdkOut.sever_count = &severCount;
    sdkOut.max_retired = QRAY_MAX_RETIRED_ENTS;
    sdkOut.max_sever_pos = QRAY_MAX_SEVER_POS;

    const ChunkSpawnSnapshot before = SnapshotChunkSpawns();
    const int retiredCount = std::clamp(QR_PhysicsCore_ApplyExplosionEx(&desc, &sdkOut), 0, QRAY_MAX_RETIRED_ENTS);
    EmitNewChunkBloodBursts(before);

    for (int i = 0; i < retiredCount; ++i)
    {
        EraseActiveRagdollAndToken(retiredEnts[i]);
    }
    const int clampedSevers = std::clamp(severCount, 0, QRAY_MAX_SEVER_POS);
    const int soundLimit = std::min(clampedSevers, 4);
    for (int i = 0; i < clampedSevers; ++i)
    {
        QrayGameplayFx_SpawnBlood(severPosQu[i], nullptr, nullptr, 48,
                                  QrayPointInLiquid(severPosQu[i]), true);
        if (i < soundLimit)
        {
            PlayPhysicsWorldSound(severPosQu[i], "sound_giblets", -2.0f);
        }
    }
    if (out)
    {
        out->retiredCount = retiredCount;
        std::copy_n(retiredEnts, retiredCount, out->retiredEnts);
        out->severCount = clampedSevers;
        for (int i = 0; i < clampedSevers; ++i)
        {
            std::copy_n(severPosQu[i], 3, out->severPosQu[i]);
        }
    }
    return retiredCount;
}

int Bridge_ApplyHitRay(const float startQu[3], const float endQu[3], float radiusQu, float damage,
                       int ignoreEntnum, int weaponClass, int hasQuad, uint32_t cutSeed,
                       int allowDismember, qrayGameHitRayResult_t *out)
{
    if (out)
    {
        std::memset(out, 0, sizeof(*out));
        out->hitEntnum = -1;
    }
    if (!g_initialized || !r_qrayPhysics.GetBool() || !startQu || !endQu)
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
    desc.allow_dismember = (allowDismember != 0 && r_qrayDismember.GetBool() &&
                            QrayIsDismemberWeaponClass(weaponClass) != 0)
                               ? 1
                               : 0;

    int hitEntnum = -1;
    int retiredEnts[QRAY_MAX_RETIRED_ENTS]{};
    int retiredCount = 0;
    float hitPosQu[3] = { endQu[0], endQu[1], endQu[2] };
    int severed = 0;
    qr_physics_hit_ray_out_t sdkOut{};
    sdkOut.hit_entnum = &hitEntnum;
    sdkOut.retired_ents = retiredEnts;
    sdkOut.retired_count = &retiredCount;
    sdkOut.hit_pos_qu = hitPosQu;
    sdkOut.severed = &severed;
    sdkOut.max_retired = QRAY_MAX_RETIRED_ENTS;

    const ChunkSpawnSnapshot before = SnapshotChunkSpawns();
    const int result = QR_PhysicsCore_ApplyHitRay(&desc, &sdkOut);
    EmitNewChunkBloodBursts(before);

    if (result)
    {
        const int clampedRetired = std::clamp(retiredCount, 0, QRAY_MAX_RETIRED_ENTS);
        for (int i = 0; i < clampedRetired; ++i)
        {
            EraseActiveRagdollAndToken(retiredEnts[i]);
        }
        float dir[3] = { endQu[0] - startQu[0], endQu[1] - startQu[1], endQu[2] - startQu[2] };
        QrayGameplayFx_SpawnBlood(hitPosQu, dir, nullptr, severed ? 48 : 14,
                                  QrayPointInLiquid(hitPosQu), true);
        PlayPhysicsWorldSound(hitPosQu, severed ? "sound_giblets" : "bullet_impact_flesh", severed ? -2.0f : -6.0f);
        if (out)
        {
            out->hitEntnum = hitEntnum;
            out->severed = severed;
            std::copy_n(hitPosQu, 3, out->hitPosQu);
            out->retiredCount = clampedRetired;
            std::copy_n(retiredEnts, clampedRetired, out->retiredEnts);
        }
    }
    return result;
}

void Bridge_SyncKinematicBrushes(const qrayGameBrush_t *brushes, int count, float dt)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || count < 0 || (count > 0 && !brushes))
    {
        return;
    }
    static std::vector<qr_kinematic_sync_t> sync;
    sync.clear();
    sync.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        const qrayGameBrush_t &b = brushes[i];
        qr_kinematic_sync_t k{};
        k.brush_key = b.key;
        if (b.verticesXyz && b.numVertices > 0 && b.indices && b.numIndices >= 3)
        {
            k.mesh.vertices_xyz = b.verticesXyz;
            k.mesh.num_vertices = static_cast<uint32_t>(b.numVertices);
            k.mesh.indices = b.indices;
            k.mesh.num_indices = static_cast<uint32_t>(b.numIndices);
        }
        std::copy_n(b.origin, 3, k.origin_qu);
        std::copy_n(b.anglesDeg, 3, k.angles_deg);
        k.user_tag = b.entnum;
        k.is_static = b.isStatic ? 1 : 0;
        if (b.hasAxis != 0)
        {
            k.has_quat = 1;
            QrayD3AxisToQuatXYZW(b.axis, k.quat_xyzw);
        }
        sync.push_back(k);
    }
    QR_PhysicsCore_SyncKinematicBrushes(sync.data(), static_cast<uint32_t>(sync.size()),
                                        std::clamp(dt, 0.001f, 0.05f));
}

int Bridge_HasActiveBodies(void)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        return 0;
    }
    qr_physics_stats_t st{};
    QR_PhysicsCore_GetStats(&st);
    return (st.active_ragdolls != 0u || st.active_chunks != 0u || st.active_rigid_bodies != 0u) ? 1 : 0;
}

int Bridge_HasKinematicBrush(uint64_t key)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        return 0;
    }
    return QR_PhysicsCore_HasKinematicBrush(key);
}

void Bridge_WakeRagdollsInBox(const float minsQu[3], const float maxsQu[3])
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !minsQu || !maxsQu)
    {
        return;
    }
    QR_PhysicsCore_WakeRagdollsInBox(minsQu, maxsQu);
}

int Bridge_PopCrushedRagdoll(int *outEntnum, float outPosQu[3])
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || g_pendingCrushedForGame.empty())
    {
        return 0;
    }
    const PendingCrushEvent ev = g_pendingCrushedForGame.front();
    g_pendingCrushedForGame.pop_front();
    if (outEntnum)
    {
        *outEntnum = ev.entnum;
    }
    if (outPosQu)
    {
        std::copy_n(ev.posQu, 3, outPosQu);
    }
    return 1;
}

void Bridge_SyncLiquidVolumes(const qrayGameLiquidBox_t *boxes, int count)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        g_gameLiquidBoxes.clear();
        return;
    }
    g_gameLiquidBoxes.clear();
    if (!boxes || count <= 0)
    {
        return;
    }
    const int clamped = std::min(count, 256);
    g_gameLiquidBoxes.reserve(static_cast<size_t>(clamped));
    for (int i = 0; i < clamped; ++i)
    {
        LiquidBox b;
        std::copy_n(boxes[i].minsQu, 3, b.minsQu);
        std::copy_n(boxes[i].maxsQu, 3, b.maxsQu);
        g_gameLiquidBoxes.push_back(b);
    }
}

const char *SnapshotModelKeyToId(const void *modelKey, void *)
{
    const RagdollRigAsset *asset = FindRagdollAssetByKey(modelKey);
    return asset ? asset->path.c_str() : nullptr;
}

int SnapshotResolveModel(const char *modelId, int, qr_physics_resolved_model_t *outModel, void *)
{
    if (!outModel || !modelId || modelId[0] == '\0')
    {
        return 0;
    }
    RagdollRigAsset *asset = GetOrLoadRagdollAsset(modelId);
    if (!asset || !asset->rig)
    {
        return 0;
    }
    *outModel = qr_physics_resolved_model_t{};
    outModel->model_key = asset;
    outModel->rig = asset->rig;
    outModel->template_verts = asset->templateVerts.data();
    outModel->num_template_verts = static_cast<uint32_t>(asset->templateVerts.size());
    outModel->surfaces = asset->cutSurfaces.data();
    outModel->num_surfaces = static_cast<uint32_t>(asset->cutSurfaces.size());
    outModel->ref_positions_xyz = asset->refPositions.empty() ? nullptr : asset->refPositions.data();
    outModel->preset = asset->hasPreset ? &asset->preset : nullptr;
    return 1;
}

void SnapshotOnRagdollRestored(int entnum, const void *modelKey, int skinnum, void *)
{
    RagdollRigAsset *asset = FindRagdollAssetByKey(modelKey);
    if (!asset || entnum < 0)
    {
        return;
    }
    ActiveRagdoll entry;
    entry.entnum = entnum;
    entry.skinToken = skinnum;
    entry.asset = asset;
    g_activeRagdolls[entnum] = entry;
}

void SeedRestoredBleedAndTrailStates(void)
{
    ResetChunkTrailStates();
    ResetSeverBleedStates();
    for (const auto &kv : g_activeRagdolls)
    {
        qr_ragdoll_render_t render{};
        if (kv.second.asset &&
            QR_PhysicsCore_GetRagdollRender(kv.first, kv.second.asset, &render) != 0 &&
            render.active != 0)
        {
            RagdollBleedState st{};
            st.valid = true;
            st.wasSevered = (render.is_severed != 0);
            st.lastSeverGen = render.sever_gen;
            st.bleed.active = false;
            g_ragdollBleeds[kv.first] = st;
        }
    }
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) != 0 && chunk.active != 0)
        {
            ChunkBleedSlotState bst{};
            bst.seen = true;
            bst.slotId = chunk.slot_id;
            bst.modelKey = chunk.model_key;
            bst.bleed.active = false;
            g_chunkBleeds[slot] = bst;

            ChunkTrailState tst{};
            tst.valid = true;
            tst.slotId = chunk.slot_id;
            tst.modelKey = chunk.model_key;
            std::copy_n(chunk.curr_pos_qu, 3, tst.prevPosQu);
            g_chunkTrails[slot] = tst;
        }
    }
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0)
        {
            FrozenChunkBleedState fst{};
            fst.modelKey = chunk.model_key;
            fst.bleed.active = false;
            g_frozenChunkBleeds[chunk.slot_id] = fst;
        }
    }
}

void Bridge_ClearDynamic(void)
{
    if (!g_initialized)
    {
        return;
    }
    ResetDynamicPhysicsHostState();
}

int Bridge_SaveState(uint8_t **outData, int *outSize)
{
    if (outData)
    {
        *outData = nullptr;
    }
    if (outSize)
    {
        *outSize = 0;
    }
    if (!outData || !outSize)
    {
        return 0;
    }
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        return 1;
    }

    uint8_t *sdkBuf = nullptr;
    size_t sdkSize = 0u;
    if (!QR_PhysicsCore_SerializeState(&SnapshotModelKeyToId, nullptr, &sdkBuf, &sdkSize))
    {
        return 0;
    }

    std::unordered_set<int> usedTokens;
    usedTokens.reserve(g_activeRagdolls.size() * 2u + 16u);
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
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) != 0 && chunk.active != 0 && chunk.skinnum > 0)
        {
            usedTokens.insert(chunk.skinnum);
        }
    }
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0 && chunk.skinnum > 0)
        {
            usedTokens.insert(chunk.skinnum);
        }
    }

    QrayPhysicsHostSnapshot snap;
    snap.nextEntitySkinToken = g_nextEntitySkinToken;
    for (int token : usedTokens)
    {
        const auto it = g_entitySkinOverrides.find(token);
        if (it == g_entitySkinOverrides.end())
        {
            continue;
        }
        const EntitySkinOverride &src = it->second;
        QraySkinOverrideSnapshot ov;
        ov.token = token;
        ov.entityNum = src.entityNum;
        ov.skinName = src.skinName;
        ov.customShaderName = src.customShaderName;
        std::copy_n(src.origin, 3, ov.origin);
        std::copy_n(src.axis, 9, ov.axis);
        std::copy_n(src.shaderParms, 12, ov.shaderParms);
        ov.timeGroup = src.timeGroup;
        ov.allowSurfaceInViewID = src.allowSurfaceInViewID;
        ov.suppressSurfaceInViewID = src.suppressSurfaceInViewID;
        ov.weaponDepthHack = src.weaponDepthHack ? 1u : 0u;
        snap.skinOverrides.push_back(std::move(ov));
    }
    if (sdkBuf && sdkSize > 0u)
    {
        snap.sdkBlob.assign(sdkBuf, sdkBuf + sdkSize);
    }
    QR_PhysicsCore_FreeSnapshot(sdkBuf);

    std::vector<uint8_t> packed;
    if (!QrayPackPhysicsHostSnapshot(snap, packed) || packed.size() > static_cast<size_t>(INT32_MAX))
    {
        return 0;
    }
    auto *copy = static_cast<uint8_t *>(std::malloc(packed.size()));
    if (!copy)
    {
        return 0;
    }
    std::memcpy(copy, packed.data(), packed.size());
    *outData = copy;
    *outSize = static_cast<int>(packed.size());
    return 1;
}

void Bridge_FreeSavedState(uint8_t *data)
{
    std::free(data);
}

int Bridge_RestoreState(const uint8_t *data, int size)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        return 0;
    }
    if (!data || size <= 0)
    {
        ResetDynamicPhysicsHostState();
        return 1;
    }

    QrayPhysicsHostSnapshot snap;
    if (!QrayUnpackPhysicsHostSnapshot(data, static_cast<size_t>(size), snap))
    {
        return 0;
    }

    ResetDynamicPhysicsHostState();
    int maxRestoredToken = 0;
    for (const QraySkinOverrideSnapshot &src : snap.skinOverrides)
    {
        if (src.token <= 0)
        {
            continue;
        }
        EntitySkinOverride dst;
        dst.entityNum = src.entityNum;
        dst.skinName = src.skinName;
        dst.customShaderName = src.customShaderName;
        std::copy_n(src.origin, 3, dst.origin);
        std::copy_n(src.axis, 9, dst.axis);
        std::copy_n(src.shaderParms, 12, dst.shaderParms);
        dst.timeGroup = src.timeGroup;
        dst.allowSurfaceInViewID = src.allowSurfaceInViewID;
        dst.suppressSurfaceInViewID = src.suppressSurfaceInViewID;
        dst.weaponDepthHack = (src.weaponDepthHack != 0u);
        g_entitySkinOverrides[src.token] = std::move(dst);
        maxRestoredToken = std::max(maxRestoredToken, src.token);
    }
    g_nextEntitySkinToken = std::max(1, std::max(snap.nextEntitySkinToken, maxRestoredToken + 1));

    if (!snap.sdkBlob.empty())
    {
        if (!QR_PhysicsCore_DeserializeState(snap.sdkBlob.data(), snap.sdkBlob.size(),
                                             &SnapshotResolveModel, &SnapshotOnRagdollRestored, nullptr))
        {
            ResetDynamicPhysicsHostState();
            return 0;
        }
    }
    SeedRestoredBleedAndTrailStates();
    BumpChunkFrozenEpoch();
    CollectChunkViews();
    return 1;
}

bool PointInLiquidBoxList(const float posQu[3], const std::vector<LiquidBox> &boxes)
{
    for (const LiquidBox &b : boxes)
    {
        if (posQu[0] >= b.minsQu[0] && posQu[0] <= b.maxsQu[0] &&
            posQu[1] >= b.minsQu[1] && posQu[1] <= b.maxsQu[1] &&
            posQu[2] >= b.minsQu[2] && posQu[2] <= b.maxsQu[2])
        {
            return true;
        }
    }
    return false;
}

int ProbeWorldClusterAtPoint(const float posQu[3])
{
    if (!posQu || !std::isfinite(posQu[0]) || !std::isfinite(posQu[1]) || !std::isfinite(posQu[2]))
    {
        return 0;
    }
    const EditorScene &scene = QrayScene_GetRuntime().scene;
    if (scene.nodes.empty() || scene.worldClusters.leafCluster.empty())
    {
        return 0;
    }
    const float probes[2][3] = {
        { posQu[0], posQu[1], posQu[2] + 4.0f },
        { posQu[0], posQu[1], posQu[2] },
    };
    for (const auto &pt : probes)
    {
        const int32_t leaf = FindEditorSceneLeafAtPoint(scene, pt);
        if (leaf > 0 && static_cast<size_t>(leaf) < scene.worldClusters.leafCluster.size())
        {
            const uint32_t c = scene.worldClusters.leafCluster[static_cast<size_t>(leaf)];
            if (c != 0u)
            {
                return static_cast<int>(c);
            }
        }
    }
    return 0;
}

bool QrayPointInLiquid(const float posQu[3])
{
    if (!posQu || !std::isfinite(posQu[0]) || !std::isfinite(posQu[1]) || !std::isfinite(posQu[2]))
    {
        return false;
    }
    if (collisionModelManager)
    {
        if (g_cmWaterState == 0)
        {
            int modelContents = 0;
            if (collisionModelManager->GetModelContents(0, modelContents))
            {
                g_cmWaterState = ((modelContents & CONTENTS_WATER) != 0) ? 1 : -1;
            }
            else
            {
                g_cmWaterState = -1;
            }
        }
        if (g_cmWaterState > 0)
        {
            static const idTraceModel kWaterProbeTrm(
                idBounds(idVec3(-1.0f, -1.0f, -1.0f), idVec3(1.0f, 1.0f, 1.0f)));
            const idVec3 p(posQu[0], posQu[1], posQu[2]);
            if ((collisionModelManager->Contents(p, &kWaterProbeTrm, mat3_identity, CONTENTS_WATER, 0,
                                                 vec3_origin, mat3_identity) & CONTENTS_WATER) != 0)
            {
                return true;
            }
        }
    }
    return PointInLiquidBoxList(posQu, g_gameLiquidBoxes) ||
           QrayPointInLiquidIslands(posQu, g_staticLiquidIslands);
}

// Host-side environment feed (Quake host does the BSP contents + cluster test, Jolt applies forces).
void UpdateLiquidAndClusterEnvironment(void)
{
    for (const auto &kv : g_activeRagdolls)
    {
        qr_ragdoll_render_t render{};
        if (QR_PhysicsCore_GetRagdollRender(kv.second.entnum, kv.second.asset, &render) != 0 &&
            render.active != 0)
        {
            QR_PhysicsCore_SetRagdollLiquid(kv.second.entnum,
                                            QrayPointInLiquid(render.pelvis_world_qu) ? 1 : 0);
            QR_PhysicsCore_SetRagdollCluster(kv.second.entnum,
                                             ProbeWorldClusterAtPoint(render.pelvis_world_qu));
        }
    }
    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetChunkRender(slot, &chunk) != 0 && chunk.active != 0)
        {
            const int cluster = ProbeWorldClusterAtPoint(chunk.curr_pos_qu);
            QR_PhysicsCore_SetChunkEnv(slot, QrayPointInLiquid(chunk.curr_pos_qu) ? 1 : 0,
                                       cluster > 0 ? cluster : chunk.cluster);
        }
    }
    const uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
    for (uint32_t i = 0u; i < frozenCount; ++i)
    {
        qr_chunk_render_t chunk{};
        if (QR_PhysicsCore_GetFrozenChunkRender(i, &chunk) != 0 && chunk.active != 0)
        {
            const int cluster = ProbeWorldClusterAtPoint(chunk.curr_pos_qu);
            if (cluster > 0)
            {
                QR_PhysicsCore_SetFrozenChunkCluster(i, cluster);
            }
        }
    }
    for (auto &kv : g_activeRigidHandles)
    {
        qr_rigid_body_state_t rs{};
        if (QR_PhysicsCore_GetRigidBodyState(kv.first, &rs) != 0)
        {
            std::copy_n(rs.pos_qu, 3, kv.second.data());
            if (rs.is_active != 0 && rs.is_kinematic == 0)
            {
                QR_PhysicsCore_SetRigidBodyLiquid(kv.first, QrayPointInLiquid(rs.pos_qu) ? 1 : 0);
            }
        }
    }
    uint32_t promoted = 0u;
    uint32_t pending = 0u;
    uint64_t mutGen = 0ull;
    QR_PhysicsCore_GetFrozenStaticState(&promoted, &pending, &mutGen);
    if (pending > 0u)
    {
        QR_PhysicsCore_PromoteFrozenChunksToStatic();
    }
}

int Bridge_IsRigidBodiesEnabled(void)
{
    return (g_initialized && r_qrayPhysics.GetBool() && r_qrayPhysicsObjects.GetBool()) ? 1 : 0;
}

uint32_t Bridge_CreateRigidBody(const qrayGameRigidBodyDesc_t *in, float *outMassKg)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !r_qrayPhysicsObjects.GetBool() || !in)
    {
        return 0u;
    }
    const bool isDebris = (in->flags & QRAY_RIGID_FLAG_DEBRIS) != 0u;
    const float massKg = QrayComputeRigidBodyMassKg(in->d3Mass, isDebris);
    float friction = 0.65f, restitution = 0.05f, linDamp = 0.05f, angDamp = 0.1f;
    QrayMapRigidBodyMaterial(in->contactFriction, in->bouncyness, in->linearFriction, in->angularFriction,
                             in->isBarrel != 0, friction, restitution, linDamp, angDamp);

    qr_rigid_body_desc_t d{};
    d.user_tag = in->entnum;
    d.shape_type = static_cast<qr_rigid_shape_type_t>(in->shapeType);
    d.flags = in->flags;
    std::copy_n(in->origin, 3, d.pos_qu);
    QrayD3AxisToQuatXYZW(in->axis, d.quat_xyzw);
    std::copy_n(in->halfExtents, 3, d.half_extents_qu);
    std::copy_n(in->localOffset, 3, d.local_offset_qu);
    d.radius_qu = in->radius;
    d.half_height_qu = in->halfHeight;
    d.cylinder_axis = in->cylinderAxis;
    d.hull_points_local_qu = in->hullPointsLocal;
    d.num_hull_points = in->numHullPoints > 0 ? static_cast<uint32_t>(in->numHullPoints) : 0u;
    d.mass_kg = massKg;
    d.friction = friction;
    d.restitution = restitution;
    d.linear_damping = linDamp;
    d.angular_damping = angDamp;
    d.gravity_factor = in->gravityFactor;
    std::copy_n(in->linearVelocity, 3, d.lin_vel_qu);
    std::copy_n(in->angularVelocity, 3, d.ang_vel_rad);

    const uint32_t handle = QR_PhysicsCore_CreateRigidBody(&d);
    if (handle != 0u)
    {
        g_activeRigidHandles[handle] = { in->origin[0], in->origin[1], in->origin[2] };
        if (outMassKg)
        {
            *outMassKg = massKg;
        }
    }
    return handle;
}

void Bridge_DestroyRigidBody(uint32_t handle)
{
    g_activeRigidHandles.erase(handle);
    if (g_initialized && handle != 0u)
    {
        QR_PhysicsCore_DestroyRigidBody(handle);
    }
}

void Bridge_ClearRigidBodies(void)
{
    g_activeRigidHandles.clear();
    if (g_initialized)
    {
        QR_PhysicsCore_ClearRigidBodies();
    }
}

void Bridge_SetRigidBodyPose(uint32_t handle, const float origin[3], const float axis[9], int wake)
{
    if (!g_initialized || handle == 0u || !origin)
    {
        return;
    }
    float quat[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    QrayD3AxisToQuatXYZW(axis, quat);
    QR_PhysicsCore_SetRigidBodyPose(handle, origin, quat, wake);
    auto it = g_activeRigidHandles.find(handle);
    if (it != g_activeRigidHandles.end())
    {
        std::copy_n(origin, 3, it->second.data());
    }
}

void Bridge_MoveRigidBodyKinematic(uint32_t handle, const float origin[3], const float axis[9], float dt)
{
    if (!g_initialized || handle == 0u || !origin)
    {
        return;
    }
    float quat[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    QrayD3AxisToQuatXYZW(axis, quat);
    QR_PhysicsCore_MoveRigidBodyKinematic(handle, origin, quat, std::clamp(dt, 0.0005f, 0.05f));
    auto it = g_activeRigidHandles.find(handle);
    if (it != g_activeRigidHandles.end())
    {
        std::copy_n(origin, 3, it->second.data());
    }
}

void Bridge_SetRigidBodyVelocity(uint32_t handle, const float linVel[3], const float angVel[3], int wake)
{
    if (!g_initialized || handle == 0u)
    {
        return;
    }
    QR_PhysicsCore_SetRigidBodyVelocity(handle, linVel, angVel, wake);
}

void Bridge_SetRigidBodyMotion(uint32_t handle, int isKinematic)
{
    if (!g_initialized || handle == 0u)
    {
        return;
    }
    QR_PhysicsCore_SetRigidBodyMotion(handle, isKinematic);
}

void Bridge_SetRigidBodyGravityFactor(uint32_t handle, float gravityFactor)
{
    if (!g_initialized || handle == 0u)
    {
        return;
    }
    QR_PhysicsCore_SetRigidBodyGravityFactor(handle, gravityFactor);
}

void Bridge_SetRigidBodyCollisionEnabled(uint32_t handle, int enabled)
{
    if (!g_initialized || handle == 0u)
    {
        return;
    }
    QR_PhysicsCore_SetRigidBodyCollisionEnabled(handle, enabled);
}

void Bridge_SetRigidBodySleeping(uint32_t handle, int sleeping)
{
    if (!g_initialized || handle == 0u)
    {
        return;
    }
    QR_PhysicsCore_SetRigidBodySleeping(handle, sleeping);
}

void Bridge_ApplyRigidBodyImpulse(uint32_t handle, const float impulseNs[3], const float worldPoint[3])
{
    if (!g_initialized || handle == 0u || !impulseNs)
    {
        return;
    }
    QR_PhysicsCore_ApplyRigidBodyImpulse(handle, impulseNs, worldPoint);
}

void Bridge_ApplyRigidBodyForce(uint32_t handle, const float forceN[3], const float worldPoint[3])
{
    if (!g_initialized || handle == 0u || !forceN)
    {
        return;
    }
    QR_PhysicsCore_ApplyRigidBodyForce(handle, forceN, worldPoint);
}

int Bridge_GetRigidBodyState(uint32_t handle, qrayGameRigidBodyState_t *outState)
{
    if (!g_initialized || handle == 0u || !outState)
    {
        return 0;
    }
    qr_rigid_body_state_t rs{};
    if (QR_PhysicsCore_GetRigidBodyState(handle, &rs) == 0)
    {
        return 0;
    }
    std::copy_n(rs.pos_qu, 3, outState->origin);
    QrayQuatXYZWToD3Axis(rs.quat_xyzw, outState->axis);
    std::copy_n(rs.lin_vel_qu, 3, outState->linearVelocity);
    std::copy_n(rs.ang_vel_rad, 3, outState->angularVelocity);
    outState->isActive = rs.is_active;
    outState->isKinematic = rs.is_kinematic;
    outState->hasGroundContact = rs.has_ground_contact;
    return 1;
}

int Bridge_PopRigidBodyContact(qrayGameRigidBodyContact_t *outContact)
{
    if (!g_initialized)
    {
        return 0;
    }
    qr_rigid_body_contact_t c{};
    if (QR_PhysicsCore_PopRigidBodyContact(&c) == 0)
    {
        return 0;
    }
    if (outContact)
    {
        outContact->handle = c.handle;
        outContact->entnum = c.user_tag;
        outContact->otherEntnum = c.other_user_tag;
        outContact->otherIsRigidBody = c.other_is_rigid_body;
        outContact->otherIsKinematic = c.other_is_kinematic;
        std::copy_n(c.contact_pos_qu, 3, outContact->contactPos);
        std::copy_n(c.normal_into_body, 3, outContact->normalIntoBody);
        outContact->closingSpeed = c.closing_speed_qu;
    }
    return 1;
}

void Bridge_SyncKinematicActors(const qrayGameKinematicActor_t *actors, int count, float dt)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !r_qrayPhysicsObjects.GetBool() ||
        count < 0 || (count > 0 && !actors))
    {
        return;
    }
    static std::vector<qr_kinematic_actor_sync_t> sync;
    sync.clear();
    sync.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        qr_kinematic_actor_sync_t a{};
        a.actor_key = actors[i].actorKey;
        a.user_tag = actors[i].entnum;
        a.is_player = actors[i].isPlayer ? 1 : 0;
        std::copy_n(actors[i].center, 3, a.center_qu);
        std::copy_n(actors[i].halfExtents, 3, a.half_extents_qu);
        sync.push_back(a);
    }
    QR_PhysicsCore_SyncKinematicActors(sync.data(), static_cast<uint32_t>(sync.size()),
                                       std::clamp(dt, 0.0005f, 0.05f));
}

void Bridge_StepSimulation(float dtSec)
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || dtSec <= 0.0f)
    {
        return;
    }
    g_gameDrivenStepping = true;
    UpdateLiquidAndClusterEnvironment();
    QR_PhysicsCore_StepFixed(std::clamp(dtSec, 0.0005f, 0.05f));
}

void Bridge_OnMapReset(void)
{
    g_activeRigidHandles.clear();
    g_gameDrivenStepping = false;
}

int Bridge_IsBakedStaticModel(const char *modelName, const float origin[3], const float axis[9])
{
    return QrayScene_IsBakedStaticModel(modelName, origin, axis) ? 1 : 0;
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
    &Bridge_SyncKinematicBrushes,
    &Bridge_HasActiveBodies,
    &Bridge_HasKinematicBrush,
    &Bridge_WakeRagdollsInBox,
    &Bridge_PopCrushedRagdoll,
    &Bridge_IsRagdollPartSevered,
    &Bridge_IsDeathAnimName,
    &Bridge_SyncLiquidVolumes,
    &Bridge_ClearDynamic,
    &Bridge_SaveState,
    &Bridge_FreeSavedState,
    &Bridge_RestoreState,
    &Bridge_IsRigidBodiesEnabled,
    &Bridge_CreateRigidBody,
    &Bridge_DestroyRigidBody,
    &Bridge_ClearRigidBodies,
    &Bridge_SetRigidBodyPose,
    &Bridge_MoveRigidBodyKinematic,
    &Bridge_SetRigidBodyVelocity,
    &Bridge_SetRigidBodyMotion,
    &Bridge_SetRigidBodyGravityFactor,
    &Bridge_SetRigidBodyCollisionEnabled,
    &Bridge_SetRigidBodySleeping,
    &Bridge_ApplyRigidBodyImpulse,
    &Bridge_ApplyRigidBodyForce,
    &Bridge_GetRigidBodyState,
    &Bridge_PopRigidBodyContact,
    &Bridge_SyncKinematicActors,
    &Bridge_StepSimulation,
    &Bridge_OnMapReset,
    &Bridge_IsBakedStaticModel,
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
    common->Printf("QuakeRay Physics: enabled=%d objects=%d worldTris=%zu ragdolls=%u(awake=%u,sleep=%u) kinematic=%u chunks=%u(dyn=%u,sleep=%u) rigid=%u(awake=%u,sleep=%u)\n",
                   r_qrayPhysics.GetBool() ? 1 : 0, r_qrayPhysicsObjects.GetBool() ? 1 : 0, g_worldTris,
                   st.active_ragdolls, st.awake_ragdolls, st.sleeping_ragdolls,
                   st.kinematic_brushes, st.active_chunks, st.dynamic_chunks, st.sleeping_chunks,
                   st.active_rigid_bodies, st.awake_rigid_bodies, st.sleeping_rigid_bodies);
}

void Cmd_QrayPhysicsClearRagdolls_f(const idCmdArgs &)
{
    if (!g_initialized)
    {
        return;
    }
    std::vector<int> entnums;
    entnums.reserve(g_activeRagdolls.size());
    for (const auto &kv : g_activeRagdolls)
    {
        entnums.push_back(kv.first);
    }
    for (int entnum : entnums)
    {
        EraseActiveRagdollAndToken(entnum);
    }
    g_activeRagdolls.clear();
    QR_PhysicsCore_ClearRagdollsOnly();
}

void EmitChunkBloodBurst(const float originQu[3], const float dir[3], float scale)
{
    if (!originQu || !std::isfinite(originQu[0]) || !std::isfinite(originQu[1]) ||
        !std::isfinite(originQu[2]) || !std::isfinite(scale) || scale <= 0.0f)
    {
        return;
    }
    const int count = std::clamp(static_cast<int>(std::lround(48.0f * scale)), 10, 48);
    QrayGameplayFx_SpawnBlood(originQu, dir, nullptr, count, QrayPointInLiquid(originQu), true);
}

// Blood from Jolt gore chunks: chunk spawn bursts are emitted from the bridge
// spawn calls, and world impacts spawn liquid blood droplets plus persistent RT
// blood stains through the surface-stain journal.
void ProcessChunkBloodEvents(void)
{
    static const float kUp[3] = { 0.0f, 0.0f, 1.0f };
    int burstBudget = kMaxChunkBloodBurstsPerFrame;
    int soundBudget = kMaxChunkSoundsPerFrame;
    qr_chunk_impact_t impact{};
    while (QR_PhysicsCore_PopChunkImpact(&impact))
    {
        const float speed = std::clamp(std::isfinite(impact.speed_m_s) ? impact.speed_m_s : 0.0f,
                                       0.0f, 30.0f);
        if (impact.is_weapon_prop)
        {
            if (soundBudget > 0 && speed >= 0.4f)
            {
                const float volDb = std::clamp(-14.0f + speed * 1.4f - impact.bounce_index * 3.0f -
                                                   (impact.in_liquid ? 6.0f : 0.0f),
                                               -22.0f, 0.0f);
                PlayPhysicsWorldSound(impact.pos_qu, "emetal_impacts", volDb);
                --soundBudget;
            }
            continue;
        }
        if (soundBudget > 0 && speed >= 0.35f)
        {
            static constexpr const char *kFleshShaders[3] = {
                "bullet_impact_flesh", "shotgun_impact_flesh", "fist_impact_flesh"
            };
            const char *snd = impact.is_heavy_remnant
                                  ? "bloodsplat"
                                  : kFleshShaders[(impact.chunk_seq + impact.bounce_index) % 3u];
            const float volDb = std::clamp(-12.0f + speed * 1.3f - impact.bounce_index * 3.0f -
                                               (impact.in_liquid ? 5.0f : 0.0f),
                                           -22.0f, 0.0f);
            PlayPhysicsWorldSound(impact.pos_qu, snd, volDb);
            --soundBudget;
        }
        if (burstBudget <= 0)
        {
            continue;
        }

        float scale = std::clamp(0.40f + speed * 0.06f, 0.40f, 0.85f);
        if (impact.is_heavy_remnant)
        {
            scale *= 1.15f;
        }
        if (impact.bounce_index > 0)
        {
            scale *= 0.60f;
        }
        const int impactCount = std::clamp(static_cast<int>(std::lround(24.0f * scale)), 8, 32);
        QrayGameplayFx_SpawnBlood(impact.pos_qu, nullptr, kUp, impactCount,
                                  impact.in_liquid != 0, false);
        --burstBudget;
    }
}

void AppendChunkView(const qr_chunk_render_t &chunk, uint64_t baseId, bool isFrozen)
{
    if (!chunk.active)
    {
        return;
    }
    RagdollRigAsset *asset = FindRagdollAssetByKey(chunk.model_key);
    CollectedChunkView collected;
    collected.view.transform = chunk.transform;
    collected.view.isFrozen = isFrozen;
    collected.view.cluster = (chunk.cluster > 0) ? static_cast<uint32_t>(chunk.cluster) : 0u;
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
        const uint64_t surfTag = static_cast<uint64_t>(meatCap ? 0x1FFu : (surfaceIndex & 0xFFu));
        QrayChunkSurfaceView view{};
        view.uniqueID = baseId | surfTag;
        view.meshKey = QrayComputeChunkMeshKey(isFrozen, g_chunkFrozenEpoch, chunk.slot_id,
                                               static_cast<uint32_t>(surfTag));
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
            AppendChunkView(chunk, baseId, false);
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
            AppendChunkView(chunk, baseId, true);
        }
    }
}

} // namespace

bool QrayPhysics_IsPointInLiquid(const float posQu[3])
{
    return QrayPointInLiquid(posQu);
}

bool QrayPhysics_ShouldIncludeWorldSurface(const EditorSurface &surf,
                                           const D3MaterialDef *matDef,
                                           const idMaterial *engineMat)
{
    if (surf.kind == EditorSurfaceKind::Sky || surf.kind == EditorSurfaceKind::Water ||
        surf.kind == EditorSurfaceKind::Slime || surf.kind == EditorSurfaceKind::Lava ||
        surf.kind == EditorSurfaceKind::Teleport || surf.isOverlayOnly ||
        surf.vertices.empty() || surf.indices.size() < 3u)
    {
        return false;
    }
    if (matDef && matDef->IsPhysicsNonSolid())
    {
        return false;
    }
    if (engineMat)
    {
        const int contents = engineMat->GetContentFlags();
        if ((contents & CONTENTS_SOLID) == 0 ||
            (contents & (CONTENTS_WATER | CONTENTS_TRIGGER | CONTENTS_AREAPORTAL)) != 0 ||
            engineMat->Coverage() == MC_TRANSLUCENT ||
            engineMat->GetSurfaceType() == SURFTYPE_GLASS)
        {
            return false;
        }
    }
    return true;
}

void QrayPhysics_Init(void)
{
    if (g_initialized)
    {
        return;
    }

    QR_DismemberPresets_Init();

    qr_physics_config_t cfg{};
    cfg.meters_per_unit = 1.0f / kEditorUnitsPerMeter;
    cfg.default_explosion_weapon_class = QRAY_WPN_EXPLOSIVE;
    cfg.weapon_impulse_scale = &QrayWeaponImpulseScale;
    cfg.compute_sever_count = &QrayComputeSeverCount;
    cfg.classify_hit = &QrayClassifyHit;
    QR_PhysicsCore_InitEx(&cfg);
    QR_PhysicsCore_SetDismemberEnabled(r_qrayDismember.GetBool() ? 1 : 0);
    g_initialized = true;
    g_wasPhysicsEnabled = r_qrayPhysics.GetBool();
    g_worldTris = 0;

    ReloadDismemberPresets();

    if (!g_cmdRegistered && cmdSystem)
    {
        cmdSystem->AddCommand("qray_physics_stats", Cmd_QrayPhysicsStats_f, CMD_FL_RENDERER,
                              "print QuakeRay Jolt physics and dismemberment stats");
        cmdSystem->AddCommand("qray_physics_clear_ragdolls", Cmd_QrayPhysicsClearRagdolls_f,
                              CMD_FL_RENDERER,
                              "retire all active Jolt ragdolls while keeping gore chunks");
        g_cmdRegistered = true;
    }
}

void QrayPhysics_Shutdown(void)
{
    if (!g_initialized)
    {
        return;
    }
    ShutdownPhysicsAudioEmitters();
    g_activeRagdolls.clear();
    g_activeRigidHandles.clear();
    g_gameDrivenStepping = false;
    g_entitySkinOverrides.clear();
    g_nextEntitySkinToken = 1;
    g_chunkViews.clear();
    g_pendingCrushedForGame.clear();
    ResetChunkTrailStates();
    ResetSeverBleedStates();
    ResetLiquidQueryCache();
    BumpChunkFrozenEpoch();
    QR_PhysicsCore_SetWorldMesh(nullptr);
    g_ragdollRigs.clear();
    QR_DismemberPresets_Shutdown();
    QR_PhysicsCore_Shutdown();
    g_initialized = false;
    g_worldTris = 0;
}

void QrayPhysics_OnWorldLoaded(const EditorScene &scene)
{
    if (!g_initialized)
    {
        return;
    }
    ResetDynamicPhysicsHostState();
    ResetLiquidQueryCache();

    const std::shared_ptr<const D3MaterialLibrary> matLib =
        GetCachedD3MaterialLibrary(&QrayScene_GetAssets());

    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    uint32_t baseVert = 0;

    for (const EditorSurface &surf : scene.surfaces)
    {
        const D3MaterialDef *matDef =
            matLib ? matLib->Find(NormalizeD3MaterialName(surf.textureName)) : nullptr;
        const idMaterial *engineMat =
            declManager ? declManager->FindMaterial(surf.textureName.c_str(), false) : nullptr;

        const bool isLiquidSurf =
            surf.kind == EditorSurfaceKind::Water || surf.kind == EditorSurfaceKind::Slime ||
            surf.kind == EditorSurfaceKind::Lava ||
            (matDef && (matDef->isWater || matDef->isLava)) ||
            (engineMat && (engineMat->GetContentFlags() & CONTENTS_WATER) != 0);
        if (isLiquidSurf && !surf.vertices.empty())
        {
            QrayBuildLiquidIslands(surf, g_staticLiquidIslands);
        }

        if (!QrayPhysics_ShouldIncludeWorldSurface(surf, matDef, engineMat))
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
        QR_PhysicsCore_SetWorldMesh(nullptr);
        g_worldTris = 0;
        ReloadDismemberPresets();
        return;
    }

    qr_mesh_desc_t desc{};
    desc.vertices_xyz = xyz.data();
    desc.num_vertices = baseVert;
    desc.indices = indices.data();
    desc.num_indices = static_cast<uint32_t>(indices.size());
    QR_PhysicsCore_SetWorldMesh(&desc);
    g_worldTris = indices.size() / 3u;

    ReloadDismemberPresets();
}

void QrayPhysics_OnWorldFreed(void)
{
    if (!g_initialized)
    {
        return;
    }
    ResetDynamicPhysicsHostState();
    ResetLiquidQueryCache();
    QR_PhysicsCore_SetWorldMesh(nullptr);
    g_worldTris = 0;
}

void QrayPhysics_OnStaticRebuild(void)
{
    g_cmWaterState = 0;
    if (g_initialized && r_qrayPhysics.GetBool())
    {
        QR_PhysicsCore_ResetFrozenStaticPromotion();
    }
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

void RotateVecByQuat(const float q[4], const float v[3], float out[3])
{
    const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    const float tx = 2.0f * (qy * v[2] - qz * v[1]);
    const float ty = 2.0f * (qz * v[0] - qx * v[2]);
    const float tz = 2.0f * (qx * v[1] - qy * v[0]);
    out[0] = v[0] + qw * tx + (qy * tz - qz * ty);
    out[1] = v[1] + qw * ty + (qz * tx - qx * tz);
    out[2] = v[2] + qw * tz + (qx * ty - qy * tx);
}

void TransformLocalPoint(const float pos[3], const float rot[4], const float local[3], float out[3])
{
    float r[3];
    RotateVecByQuat(rot, local, r);
    out[0] = pos[0] + r[0];
    out[1] = pos[1] + r[1];
    out[2] = pos[2] + r[2];
}

void AppendDebugCircle(std::vector<QrVertex> &verts, std::vector<uint32_t> &indices,
                       const float pos[3], const float rot[4],
                       const float centerLocal[3], const float axisU[3], const float axisV[3],
                       float radius, uint32_t color, int segs = 12, float maxAngleRad = 6.283185307f)
{
    for (int s = 0; s < segs; ++s)
    {
        const float a0 = maxAngleRad * static_cast<float>(s) / static_cast<float>(segs);
        const float a1 = maxAngleRad * static_cast<float>(s + 1) / static_cast<float>(segs);
        const float c0 = std::cos(a0) * radius, sn0 = std::sin(a0) * radius;
        const float c1 = std::cos(a1) * radius, sn1 = std::sin(a1) * radius;
        const float l0[3] = {
            centerLocal[0] + axisU[0] * c0 + axisV[0] * sn0,
            centerLocal[1] + axisU[1] * c0 + axisV[1] * sn0,
            centerLocal[2] + axisU[2] * c0 + axisV[2] * sn0,
        };
        const float l1[3] = {
            centerLocal[0] + axisU[0] * c1 + axisV[0] * sn1,
            centerLocal[1] + axisU[1] * c1 + axisV[1] * sn1,
            centerLocal[2] + axisU[2] * c1 + axisV[2] * sn1,
        };
        float p0[3], p1[3];
        TransformLocalPoint(pos, rot, l0, p0);
        TransformLocalPoint(pos, rot, l1, p1);
        AppendWireEdge(verts, indices, p0, p1, color);
    }
}

uint32_t DebugColliderColor(const qr_physics_debug_collider_t &c)
{
    const bool sleeping = (c.flags & QR_PHYS_DEBUG_FLAG_SLEEPING) != 0u;
    switch (c.category)
    {
    case QR_PHYS_DEBUG_CAT_RAGDOLL_PART:
        return sleeping ? 0xFF80A040u : 0xFF40FF40u; // teal (sleep) / green (awake)
    case QR_PHYS_DEBUG_CAT_CHUNK_DYNAMIC:
    case QR_PHYS_DEBUG_CAT_CHUNK_FROZEN:
        return sleeping ? 0xFF4070AAu : 0xFF40A0FFu; // orange-amber
    case QR_PHYS_DEBUG_CAT_KINEMATIC_BRUSH:
        return 0xFFFFFF40u; // cyan
    case QR_PHYS_DEBUG_CAT_RIGID_BODY:
        return sleeping ? 0xFF8080A0u : 0xFFFF80FFu; // magenta (awake) / muted (sleep)
    case QR_PHYS_DEBUG_CAT_RIGID_DEBRIS:
        return sleeping ? 0xFF606080u : 0xFF80FFFFu; // yellow (awake)
    case QR_PHYS_DEBUG_CAT_KINEMATIC_ACTOR:
        return 0xFFFFC040u; // sky blue
    default:
        return 0xFFE0E0E0u;
    }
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

    static constexpr int kBoxEdges[12][2] = {
        { 0, 1 }, { 1, 3 }, { 3, 2 }, { 2, 0 },
        { 4, 5 }, { 5, 7 }, { 7, 6 }, { 6, 4 },
        { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 },
    };
    static constexpr float kAxisX[3] = { 1.0f, 0.0f, 0.0f };
    static constexpr float kAxisY[3] = { 0.0f, 1.0f, 0.0f };
    static constexpr float kAxisZ[3] = { 0.0f, 0.0f, 1.0f };
    static constexpr float kZero[3] = { 0.0f, 0.0f, 0.0f };
    static constexpr float kPi = 3.14159265358979323846f;

    for (uint32_t i = 0u; i < count; ++i)
    {
        const qr_physics_debug_collider_t &c = cols[i];
        const uint32_t wireColor = DebugColliderColor(c);
        if (c.num_hull_edges > 0u &&
            c.first_hull_edge + c.num_hull_edges <= edges.size())
        {
            for (uint32_t e = 0u; e < c.num_hull_edges; ++e)
            {
                const qr_physics_debug_segment_t &seg = edges[c.first_hull_edge + e];
                AppendWireEdge(lineVerts, lineIndices, seg.p0_qu, seg.p1_qu, wireColor);
            }
            continue;
        }
        if (c.shape_type == QR_PHYS_DEBUG_SHAPE_CAPSULE && c.radius_qu > 0.0f)
        {
            const float top[3] = { 0.0f, c.half_height_qu, 0.0f };
            const float bot[3] = { 0.0f, -c.half_height_qu, 0.0f };
            const float negY[3] = { 0.0f, -1.0f, 0.0f };
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, top, kAxisX, kAxisZ, c.radius_qu, wireColor);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, bot, kAxisX, kAxisZ, c.radius_qu, wireColor);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, top, kAxisX, kAxisY, c.radius_qu, wireColor, 8, kPi);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, top, kAxisZ, kAxisY, c.radius_qu, wireColor, 8, kPi);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, bot, kAxisX, negY, c.radius_qu, wireColor, 8, kPi);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, bot, kAxisZ, negY, c.radius_qu, wireColor, 8, kPi);
            const float struts[4][2] = { { c.radius_qu, 0.0f }, { -c.radius_qu, 0.0f },
                                         { 0.0f, c.radius_qu }, { 0.0f, -c.radius_qu } };
            for (const auto &st : struts)
            {
                const float l0[3] = { st[0], -c.half_height_qu, st[1] };
                const float l1[3] = { st[0], c.half_height_qu, st[1] };
                float p0[3], p1[3];
                TransformLocalPoint(c.pos_qu, c.rot_quat, l0, p0);
                TransformLocalPoint(c.pos_qu, c.rot_quat, l1, p1);
                AppendWireEdge(lineVerts, lineIndices, p0, p1, wireColor);
            }
            continue;
        }
        if (c.shape_type == QR_PHYS_DEBUG_SHAPE_SPHERE && c.radius_qu > 0.0f)
        {
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, kZero, kAxisX, kAxisY, c.radius_qu, wireColor);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, kZero, kAxisX, kAxisZ, c.radius_qu, wireColor);
            AppendDebugCircle(lineVerts, lineIndices, c.pos_qu, c.rot_quat, kZero, kAxisY, kAxisZ, c.radius_qu, wireColor);
            continue;
        }
        if (c.shape_type == QR_PHYS_DEBUG_SHAPE_BOX &&
            c.half_extents_qu[0] > 0.0f && c.half_extents_qu[1] > 0.0f && c.half_extents_qu[2] > 0.0f)
        {
            const float hx = c.half_extents_qu[0], hy = c.half_extents_qu[1], hz = c.half_extents_qu[2];
            const float localCorners[8][3] = {
                { -hx, -hy, -hz }, { hx, -hy, -hz }, { -hx, hy, -hz }, { hx, hy, -hz },
                { -hx, -hy,  hz }, { hx, -hy,  hz }, { -hx, hy,  hz }, { hx, hy,  hz },
            };
            float corners[8][3];
            for (int k = 0; k < 8; ++k)
            {
                TransformLocalPoint(c.pos_qu, c.rot_quat, localCorners[k], corners[k]);
            }
            for (const auto &edge : kBoxEdges)
            {
                AppendWireEdge(lineVerts, lineIndices, corners[edge[0]], corners[edge[1]], wireColor);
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
            AppendWireEdge(lineVerts, lineIndices, corners[edge[0]], corners[edge[1]], wireColor);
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

void QrayPhysics_StepAndUpload(float dtSec, bool paused)
{
    if (!g_initialized)
    {
        return;
    }

    if (!r_qrayPhysics.GetBool())
    {
        if (g_wasPhysicsEnabled)
        {
            g_activeRagdolls.clear();
            g_activeRigidHandles.clear();
            g_gameDrivenStepping = false;
            g_chunkViews.clear();
            g_pendingCrushedForGame.clear();
            g_entitySkinOverrides.clear();
            g_nextEntitySkinToken = 1;
            ResetChunkTrailStates();
            ResetSeverBleedStates();
            QR_PhysicsCore_ClearDynamic();
            BumpChunkFrozenEpoch();
            g_wasPhysicsEnabled = false;
        }
        return;
    }
    g_wasPhysicsEnabled = true;

    if (r_qrayDismember.IsModified())
    {
        QR_PhysicsCore_SetDismemberEnabled(r_qrayDismember.GetBool() ? 1 : 0);
        r_qrayDismember.ClearModified();
    }

    QrInstance inst = QrayBackend_GetInstance();
    const QrMaterial fallbackMat = QrayBackend_GetWhiteMaterial();

    qr_physics_stats_t st{};
    QR_PhysicsCore_GetStats(&st);
    if (st.active_ragdolls == 0u && st.active_chunks == 0u && st.active_rigid_bodies == 0u)
    {
        g_activeRagdolls.clear();
        g_chunkViews.clear();
        ResetSeverBleedStates();
        qr_chunk_impact_t staleImpact{};
        while (QR_PhysicsCore_PopChunkImpact(&staleImpact))
        {
        }
        qr_wall_pin_event_t stalePin{};
        while (QR_PhysicsCore_PopWallPinEvent(&stalePin))
        {
        }
        UploadDebugColliderWireframes(inst, fallbackMat);
        return;
    }

    if (paused || dtSec <= 0.0f)
    {
        CollectChunkViews();
        PruneEntitySkinOverrides();
        UploadDebugColliderWireframes(inst, fallbackMat);
        return;
    }

    const float dt = std::clamp(dtSec, 0.00025f, 0.05f);
    if (!g_gameDrivenStepping)
    {
        UpdateLiquidAndClusterEnvironment();
        QR_PhysicsCore_Step(dt);
    }

    qr_ragdoll_crush_t crush{};
    while (QR_PhysicsCore_PopCrushedRagdoll(&crush))
    {
        // Ragdoll squeezed by a mover burst into chunks inside the SDK; add gore, stain & sound.
        const float crushBloodPos[3] = { crush.pos_qu[0], crush.pos_qu[1], crush.pos_qu[2] + 8.0f };
        QrayGameplayFx_SpawnBlood(crushBloodPos, nullptr, nullptr, 48,
                                  QrayPointInLiquid(crushBloodPos), true);
        PlayPhysicsWorldSound(crush.pos_qu, "sound_giblets", 0.0f);
        EraseActiveRagdollAndToken(crush.entnum);
        if (g_pendingCrushedForGame.size() < 64u)
        {
            PendingCrushEvent ev;
            ev.entnum = crush.entnum;
            std::copy_n(crush.pos_qu, 3, ev.posQu);
            g_pendingCrushedForGame.push_back(ev);
        }
    }

    // Wall-pinning is disabled in Doom 3 (PHYS-10 N/A); defensively drain the SDK queue.
    qr_wall_pin_event_t unusedPin{};
    while (QR_PhysicsCore_PopWallPinEvent(&unusedPin))
    {
    }

    QR_PhysicsCore_UpdateRagdollsSkinning(QR_MAX_ACTIVE_RAGDOLLS);
    QR_PhysicsCore_UpdateChunks(dt, QR_MAX_ACTIVE_CHUNKS);
    UpdateChunkBloodTrails();
    UpdateSeverBleeding(dt);
    ProcessChunkBloodEvents();

    for (auto it = g_activeRagdolls.begin(); it != g_activeRagdolls.end();)
    {
        if (IsEntryRagdollRenderable(it->second))
        {
            ++it;
        }
        else
        {
            const int deadEnt = it->first;
            ++it;
            EraseActiveRagdollAndToken(deadEnt);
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

void QrayPhysics_SetDismemberEnabled(bool enabled)
{
    r_qrayDismember.SetBool(enabled);
    r_qrayDismember.ClearModified();
    if (g_initialized)
    {
        QR_PhysicsCore_SetDismemberEnabled(enabled ? 1 : 0);
    }
}

bool QrayPhysics_GetDismemberEnabled(void)
{
    return r_qrayDismember.GetBool();
}

const qrayGamePhysics_t *QrayPhysics_GetGameBridge(void)
{
    return &g_gameBridge;
}

bool QrayPhysics_IsEntityRagdoll(int entityNum)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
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

bool QrayPhysics_GetEntityRagdollOrigin(int entityNum, float outOriginQu[3])
{
    if (!g_initialized || !r_qrayPhysics.GetBool() || !outOriginQu)
    {
        return false;
    }
    const ActiveRagdoll *entry = FindActiveRagdoll(entityNum);
    if (!entry || !entry->asset)
    {
        return false;
    }
    qr_ragdoll_render_t render{};
    if (!QR_PhysicsCore_GetRagdollRender(entityNum, entry->asset, &render) || !render.active)
    {
        return false;
    }
    for (int k = 0; k < 3; ++k)
    {
        outOriginQu[k] = render.pelvis_world_qu[k];
    }
    return true;
}

uint32_t QrayPhysics_GetRagdollSurfaceCount(int entityNum)
{
    if (!g_initialized || !r_qrayPhysics.GetBool())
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
    if (!g_initialized || !r_qrayPhysics.GetBool() || !out)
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
    if (!g_initialized || !r_qrayPhysics.GetBool())
    {
        return 0u;
    }
    return static_cast<uint32_t>(g_chunkViews.size());
}

bool QrayPhysics_GetChunkView(uint32_t index, QrayChunkView *out)
{
    if (out)
    {
        *out = QrayChunkView{};
    }
    if (!g_initialized || !r_qrayPhysics.GetBool() || !out || index >= g_chunkViews.size())
    {
        return false;
    }
    *out = g_chunkViews[index].view;
    out->surfaces = g_chunkViews[index].surfaces.data();
    return true;
}
