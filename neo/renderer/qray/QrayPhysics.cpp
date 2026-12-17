#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayPhysics.h"

#include <EditorSpatial.h>
#include <Scene.h>
#include <qray/dismember_preset.h>
#include <qray/physics.h>
#include <qray/qray.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

idCVar r_qrayPhysics("r_qrayPhysics", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                     "enable QuakeRay Jolt physics core & dismemberment bridge");

namespace
{

bool g_initialized = false;
bool g_cmdRegistered = false;
bool g_drawCollisionBoxes = false;
size_t g_worldTris = 0;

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

void UploadChunkSurface(QrInstance inst, QrMaterial fallbackMat, uint64_t uid,
                        const QrTransform &transform, const qr_chunk_surf_render_t &surf,
                        std::vector<QrVertex> &scratch)
{
    if (!surf.vertices || !surf.indices || surf.num_vertices == 0u || surf.num_indices < 3u)
    {
        return;
    }
    QrGeometryUploadInfo upload{};
    upload.uniqueID = uid;
    upload.flags = 0u;
    upload.geomType = QR_GEOMETRY_TYPE_DYNAMIC;
    upload.passThroughType = QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE;
    upload.visibilityType = QR_GEOMETRY_VISIBILITY_TYPE_WORLD_1;
    upload.vertexCount = surf.num_vertices;
    upload.pVertices = surf.vertices;
    upload.indexCount = surf.num_indices;
    upload.pIndices = surf.indices;
    upload.geomMaterial.layerMaterials[0] = fallbackMat;
    upload.layerColors[0] = { { 1.0f, 1.0f, 1.0f, 1.0f } };
    upload.layerBlendingTypes[0] = QR_GEOMETRY_MATERIAL_BLEND_TYPE_OPAQUE;
    upload.defaultRoughness = 0.7f;
    upload.transform = transform;
    EditorMetersGeometry(upload, scratch);
    qrUploadGeometry(inst, &upload);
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
    QR_PhysicsCore_Shutdown();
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
        UploadDebugColliderWireframes(inst, fallbackMat);
        return;
    }

    const float dt = std::clamp(dtSec, 0.001f, 0.05f);
    QR_PhysicsCore_Step(dt);
    QR_PhysicsCore_UpdateChunks(dt, QR_MAX_ACTIVE_CHUNKS);

    if (!inst)
    {
        return;
    }
    static std::vector<QrVertex> scratch;

    for (uint32_t slot = 0u; slot < QR_MAX_ACTIVE_CHUNKS; ++slot)
    {
        qr_chunk_render_t chunk{};
        if (!QR_PhysicsCore_GetChunkRender(slot, &chunk) || !chunk.active || !chunk.surfaces)
        {
            continue;
        }
        for (uint32_t sIdx = 0u; sIdx < chunk.num_surfaces && sIdx < 250u; ++sIdx)
        {
            const uint64_t uid = 0x6200000000000000ull |
                                 (static_cast<uint64_t>(slot) << 8) |
                                 static_cast<uint64_t>(sIdx);
            UploadChunkSurface(inst, fallbackMat, uid, chunk.transform,
                               chunk.surfaces[sIdx], scratch);
        }
        if (chunk.meat_cap.vertices && chunk.meat_cap.indices && chunk.meat_cap.num_indices >= 3u)
        {
            const uint64_t capUid = 0x6200000000000000ull | (static_cast<uint64_t>(slot) << 8) | 0xFFu;
            UploadChunkSurface(inst, fallbackMat, capUid, chunk.transform,
                               chunk.meat_cap, scratch);
        }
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
