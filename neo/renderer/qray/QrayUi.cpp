#include "sys/platform.h"
#include "framework/Common.h"
#include "renderer/tr_local.h"
#include "renderer/Image.h"
#include "renderer/Cinematic.h"
#include "renderer/VertexCache.h"
#include "renderer/qray/QrayBackend.h"

#include <qray/qray.h>
#include "libs/imgui/imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace
{

struct QrayImGuiBackendState
{
    std::unordered_set<QrMaterial> ownedMaterials;
    std::vector<QrVertex> viewVertsScratch;
    std::vector<uint32_t> viewIndicesScratch;
    std::vector<QrVertex> imguiVertsScratch;
    std::vector<uint32_t> imguiIndicesScratch;
};

QrayImGuiBackendState g_imguiState;

uint32_t PackRgba8(float r, float g, float b, float a)
{
    auto clampU8 = [](float v) -> uint32_t {
        const float clamped = std::clamp(v, 0.0f, 1.0f);
        return static_cast<uint32_t>(clamped * 255.0f + 0.5f);
    };
    return (clampU8(r)) | (clampU8(g) << 8) | (clampU8(b) << 16) | (clampU8(a) << 24);
}

QrBlendFactor MapSrcBlend(int stateBits)
{
    switch (stateBits & GLS_SRCBLEND_BITS)
    {
    case GLS_SRCBLEND_ZERO:
        return QR_BLEND_FACTOR_ZERO;
    case GLS_SRCBLEND_ONE:
        return QR_BLEND_FACTOR_ONE;
    case GLS_SRCBLEND_DST_COLOR:
        return QR_BLEND_FACTOR_DST_COLOR;
    case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
        return QR_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case GLS_SRCBLEND_SRC_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case GLS_SRCBLEND_ALPHA_SATURATE:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_SRCBLEND_DST_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    default:
        return QR_BLEND_FACTOR_ONE;
    }
}

QrBlendFactor MapDstBlend(int stateBits)
{
    switch (stateBits & GLS_DSTBLEND_BITS)
    {
    case GLS_DSTBLEND_ZERO:
        return QR_BLEND_FACTOR_ZERO;
    case GLS_DSTBLEND_ONE:
        return QR_BLEND_FACTOR_ONE;
    case GLS_DSTBLEND_SRC_COLOR:
        return QR_BLEND_FACTOR_SRC_COLOR;
    case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case GLS_DSTBLEND_SRC_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case GLS_DSTBLEND_DST_ALPHA:
        return QR_BLEND_FACTOR_SRC_ALPHA;
    case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:
        return QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    default:
        return QR_BLEND_FACTOR_ZERO;
    }
}

QrRect2D ConvertGlScissorToVulkan(const idScreenRect &vp, const idScreenRect &sc,
                                  int fbWidth, int fbHeight)
{
    const int x0 = std::clamp(vp.x1 + sc.x1, 0, fbWidth);
    const int x1 = std::clamp(vp.x1 + sc.x2 + 1, x0, fbWidth);
    const int yBottom = vp.y1 + sc.y1;
    const int yTop = vp.y1 + sc.y2 + 1;
    const int vkY0 = std::clamp(fbHeight - yTop, 0, fbHeight);
    const int vkY1 = std::clamp(fbHeight - yBottom, vkY0, fbHeight);
    return {
        x0,
        vkY0,
        static_cast<uint32_t>(x1 - x0),
        static_cast<uint32_t>(vkY1 - vkY0),
    };
}

void UpdateImGuiTexture(QrInstance inst, ImTextureData *tex)
{
    if (!inst || !tex)
    {
        return;
    }

    if (tex->Status == ImTextureStatus_WantCreate)
    {
        const void *pixels = tex->GetPixels();
        if (!pixels || tex->Width <= 0 || tex->Height <= 0)
        {
            return;
        }
        QrMaterialCreateInfo createInfo{};
        createInfo.flags = QR_MATERIAL_CREATE_UPDATEABLE_BIT |
                           QR_MATERIAL_CREATE_DONT_GENERATE_MIPMAPS_BIT;
        createInfo.size = { static_cast<uint32_t>(tex->Width), static_cast<uint32_t>(tex->Height) };
        createInfo.textures.pDataAlbedoAlpha = pixels;
        createInfo.pRelativePath = "_imgui_atlas";
        createInfo.filter = QR_SAMPLER_FILTER_LINEAR;
        createInfo.addressModeU = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        createInfo.addressModeV = QR_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

        QrMaterial mat = QR_NULL_HANDLE;
        if (qrCreateMaterial(inst, &createInfo, &mat) == QR_SUCCESS && mat != QR_NULL_HANDLE)
        {
            g_imguiState.ownedMaterials.insert(mat);
            tex->SetTexID(static_cast<ImTextureID>(static_cast<uintptr_t>(mat)));
            tex->SetStatus(ImTextureStatus_OK);
        }
    }
    else if (tex->Status == ImTextureStatus_WantUpdates)
    {
        QrMaterial mat = static_cast<QrMaterial>(static_cast<uintptr_t>(tex->GetTexID()));
        const QrExtent2D ext = { static_cast<uint32_t>(tex->Width), static_cast<uint32_t>(tex->Height) };
        if (mat != QR_NULL_HANDLE &&
            qrCanUpdateMaterialContents(inst, mat, ext) == QR_SUCCESS)
        {
            QrMaterialUpdateInfo updateInfo{};
            updateInfo.target = mat;
            updateInfo.textures.pDataAlbedoAlpha = tex->GetPixels();
            if (qrUpdateMaterialContents(inst, &updateInfo) == QR_SUCCESS)
            {
                tex->SetStatus(ImTextureStatus_OK);
                return;
            }
        }
        if (mat != QR_NULL_HANDLE)
        {
            qrDestroyMaterial(inst, mat);
            g_imguiState.ownedMaterials.erase(mat);
            tex->SetTexID(ImTextureID_Invalid);
        }
        tex->SetStatus(ImTextureStatus_WantCreate);
        UpdateImGuiTexture(inst, tex);
    }
    else if (tex->Status == ImTextureStatus_WantDestroy)
    {
        QrMaterial mat = static_cast<QrMaterial>(static_cast<uintptr_t>(tex->GetTexID()));
        if (mat != QR_NULL_HANDLE)
        {
            qrDestroyMaterial(inst, mat);
            g_imguiState.ownedMaterials.erase(mat);
        }
        tex->SetTexID(ImTextureID_Invalid);
        tex->SetStatus(ImTextureStatus_Destroyed);
    }
}

void FillIdentityTransform(QrTransform &tx)
{
    std::memset(&tx, 0, sizeof(tx));
    tx.matrix[0][0] = 1.0f;
    tx.matrix[1][1] = 1.0f;
    tx.matrix[2][2] = 1.0f;
}

} // namespace

void QrayUi_SubmitViewDef(const void *rawViewDef)
{
    QrInstance inst = QrayBackend_GetInstance();
    const viewDef_t *vd = static_cast<const viewDef_t *>(rawViewDef);
    if (!inst || !vd || vd->numDrawSurfs <= 0 || !vd->drawSurfs)
    {
        return;
    }

    const int fbWidth = std::max(1, glConfig.vidWidth);
    const int fbHeight = std::max(1, glConfig.vidHeight);

    const viewDef_t *prevViewDef = backEnd.viewDef;
    backEnd.viewDef = vd;

    const idScreenRect &vp = vd->viewport;
    const float vpX = static_cast<float>(std::clamp<int>(vp.x1, 0, fbWidth));
    const float vpW = static_cast<float>(std::max<int>(1, vp.x2 + 1 - vp.x1));
    const float vpH = static_cast<float>(std::max<int>(1, vp.y2 + 1 - vp.y1));
    const float vpY = static_cast<float>(std::clamp<int>(fbHeight - (vp.y2 + 1), 0, fbHeight));

    const QrViewport viewport = { vpX, vpY, vpW, vpH, 0.0f, 1.0f };

    // Vulkan Y-down orthographic projection for Doom 3's 640x480 GUI virtual space.
    const float proj[16] = {
        2.0f / static_cast<float>(SCREEN_WIDTH), 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f / static_cast<float>(SCREEN_HEIGHT), 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
    };

    std::vector<QrVertex> &qrVerts = g_imguiState.viewVertsScratch;
    std::vector<uint32_t> &qrIndices = g_imguiState.viewIndicesScratch;

    for (int i = 0; i < vd->numDrawSurfs; ++i)
    {
        const drawSurf_t *surf = vd->drawSurfs[i];
        if (!surf || !surf->geo || !surf->material)
        {
            continue;
        }
        const srfTriangles_t *tri = surf->geo;
        const idMaterial *shader = surf->material;
        if (tri->numVerts <= 0 || tri->numIndexes <= 0 || !shader->HasAmbient())
        {
            continue;
        }

        const idDrawVert *srcVerts = tri->verts;
        if (!srcVerts && tri->ambientCache)
        {
            srcVerts = static_cast<const idDrawVert *>(vertexCache.Position(tri->ambientCache));
        }
        if (!srcVerts || !tri->indexes)
        {
            continue;
        }

        const float *regs = surf->shaderRegisters;
        if (!regs)
        {
            continue;
        }

        const QrRect2D scissor = ConvertGlScissorToVulkan(vp, surf->scissorRect, fbWidth, fbHeight);
        if (scissor.width == 0 || scissor.height == 0)
        {
            continue;
        }

        const cullType_t cullType = shader->GetCullType();
        qrIndices.clear();
        qrIndices.reserve(static_cast<size_t>(tri->numIndexes));
        for (int k = 0; k + 2 < tri->numIndexes; k += 3)
        {
            const uint32_t i0 = static_cast<uint32_t>(tri->indexes[k + 0]);
            const uint32_t i1 = static_cast<uint32_t>(tri->indexes[k + 1]);
            const uint32_t i2 = static_cast<uint32_t>(tri->indexes[k + 2]);
            if (i0 >= static_cast<uint32_t>(tri->numVerts) ||
                i1 >= static_cast<uint32_t>(tri->numVerts) ||
                i2 >= static_cast<uint32_t>(tri->numVerts))
            {
                continue;
            }
            if (cullType != CT_TWO_SIDED)
            {
                const idVec3 &p0 = srcVerts[i0].xyz;
                const idVec3 &p1 = srcVerts[i1].xyz;
                const idVec3 &p2 = srcVerts[i2].xyz;
                const float area2 =
                    (p1.x - p0.x) * (p2.y - p0.y) - (p1.y - p0.y) * (p2.x - p0.x);
                if ((cullType == CT_FRONT_SIDED && area2 <= 0.0f) ||
                    (cullType == CT_BACK_SIDED && area2 >= 0.0f))
                {
                    continue;
                }
            }
            qrIndices.push_back(i0);
            qrIndices.push_back(i1);
            qrIndices.push_back(i2);
        }
        if (qrIndices.size() < 3u)
        {
            continue;
        }

        bool hasMaskAlpha = false;
        float maskAlpha = 1.0f;
        for (int s = 0; s < shader->GetNumStages(); ++s)
        {
            const shaderStage_t *pStage = shader->GetStage(s);
            if (!pStage || pStage->lighting != SL_AMBIENT || pStage->newStage != nullptr)
            {
                continue;
            }
            if (regs[pStage->conditionRegister] == 0.0f)
            {
                continue;
            }
            const int blendBits = pStage->drawStateBits & (GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS);
            if (blendBits == (GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE))
            {
                continue;
            }

            float stageColor[4] = {
                regs[pStage->color.registers[0]],
                regs[pStage->color.registers[1]],
                regs[pStage->color.registers[2]],
                regs[pStage->color.registers[3]],
            };
            if ((pStage->drawStateBits & GLS_COLORMASK) == GLS_COLORMASK)
            {
                hasMaskAlpha = true;
                maskAlpha = std::clamp(std::isfinite(stageColor[3]) ? stageColor[3] : 1.0f, 0.0f, 1.0f);
                continue;
            }
            if (pStage->texture.texgen == TG_REFLECT_CUBE ||
                pStage->texture.texgen == TG_DIFFUSE_CUBE ||
                pStage->texture.texgen == TG_SKYBOX_CUBE ||
                pStage->texture.texgen == TG_WOBBLESKY_CUBE)
            {
                continue;
            }
            if (!pStage->texture.cinematic && pStage->texture.image != nullptr)
            {
                const idImage *imgCheck = pStage->texture.image;
                if (imgCheck->type == TT_CUBIC ||
                    imgCheck == globalImages->scratchImage ||
                    imgCheck == globalImages->scratchImage2 ||
                    imgCheck == globalImages->currentRenderImage ||
                    imgCheck == globalImages->currentDepthImage)
                {
                    continue;
                }
            }

            const int srcBits = pStage->drawStateBits & GLS_SRCBLEND_BITS;
            const int dstBits = pStage->drawStateBits & GLS_DSTBLEND_BITS;
            const bool usesDstAlpha =
                srcBits == GLS_SRCBLEND_DST_ALPHA ||
                srcBits == GLS_SRCBLEND_ONE_MINUS_DST_ALPHA ||
                dstBits == GLS_DSTBLEND_DST_ALPHA ||
                dstBits == GLS_DSTBLEND_ONE_MINUS_DST_ALPHA;
            if (usesDstAlpha && hasMaskAlpha)
            {
                stageColor[3] = std::min(stageColor[3], maskAlpha);
            }

            const QrBlendFactor srcBlend = MapSrcBlend(pStage->drawStateBits);
            const QrBlendFactor dstBlend = MapDstBlend(pStage->drawStateBits);
            if (blendBits == (GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE) &&
                stageColor[0] <= 0.0f && stageColor[1] <= 0.0f && stageColor[2] <= 0.0f)
            {
                continue;
            }
            if (srcBlend == QR_BLEND_FACTOR_SRC_ALPHA &&
                (dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA ||
                 dstBlend == QR_BLEND_FACTOR_ONE) &&
                stageColor[3] <= 0.0f)
            {
                continue;
            }

            idImage *img = nullptr;
            if (pStage->texture.cinematic)
            {
                if (r_skipDynamicTextures.GetBool())
                {
                    img = globalImages->defaultImage;
                }
                else
                {
                    const int cinMs = static_cast<int>(1000.0f * (vd->floatTime + vd->renderView.shaderParms[11]));
                    const cinData_t cin = pStage->texture.cinematic->ImageForTime(cinMs);
                    if (cin.image && globalImages->cinematicImage)
                    {
                        globalImages->cinematicImage->UploadScratch(cin.image, cin.imageWidth, cin.imageHeight);
                        img = globalImages->cinematicImage;
                    }
                    else
                    {
                        img = globalImages->blackImage;
                    }
                }
            }
            else
            {
                img = pStage->texture.image;
            }

            const QrMaterial mat = QrayBackend_EnsureImageMaterial(img);
            if (mat == QR_NULL_HANDLE)
            {
                continue;
            }

            float texMat[16]{};
            if (pStage->texture.hasMatrix)
            {
                RB_GetShaderTextureMatrix(regs, &pStage->texture, texMat);
            }

            qrVerts.resize(static_cast<size_t>(tri->numVerts));
            for (int v = 0; v < tri->numVerts; ++v)
            {
                const idDrawVert &dv = srcVerts[v];
                QrVertex &qv = qrVerts[static_cast<size_t>(v)];
                std::memset(&qv, 0, sizeof(qv));

                qv.position[0] = dv.xyz.x;
                qv.position[1] = dv.xyz.y;
                qv.position[2] = dv.xyz.z;
                qv.normal[2] = 1.0f;

                float u = dv.st.x;
                float w = dv.st.y;
                if (pStage->texture.hasMatrix)
                {
                    const float nu = texMat[0] * u + texMat[4] * w + texMat[12];
                    const float nw = texMat[1] * u + texMat[5] * w + texMat[13];
                    u = nu;
                    w = nw;
                }
                qv.texCoord[0] = u;
                qv.texCoord[1] = w;

                float vr = 1.0f;
                float vg = 1.0f;
                float vb = 1.0f;
                float va = 1.0f;
                if (pStage->vertexColor == SVC_MODULATE)
                {
                    vr = dv.color[0] / 255.0f;
                    vg = dv.color[1] / 255.0f;
                    vb = dv.color[2] / 255.0f;
                    va = dv.color[3] / 255.0f;
                }
                else if (pStage->vertexColor == SVC_INVERSE_MODULATE)
                {
                    vr = 1.0f - (dv.color[0] / 255.0f);
                    vg = 1.0f - (dv.color[1] / 255.0f);
                    vb = 1.0f - (dv.color[2] / 255.0f);
                    va = dv.color[3] / 255.0f;
                }

                qv.packedColor = PackRgba8(stageColor[0] * vr, stageColor[1] * vg,
                                           stageColor[2] * vb, stageColor[3] * va);
            }

            QrRasterizedGeometryUploadInfo uploadInfo{};
            uploadInfo.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_SWAPCHAIN;
            uploadInfo.vertexCount = static_cast<uint32_t>(qrVerts.size());
            uploadInfo.pVertices = qrVerts.data();
            uploadInfo.indexCount = static_cast<uint32_t>(qrIndices.size());
            uploadInfo.pIndices = qrIndices.data();
            FillIdentityTransform(uploadInfo.transform);
            uploadInfo.color = { { 1.0f, 1.0f, 1.0f, 1.0f } };
            uploadInfo.texCoordScale[0] = 1.0f;
            uploadInfo.texCoordScale[1] = 1.0f;
            uploadInfo.material = mat;

            uploadInfo.blendFuncSrc = srcBlend;
            uploadInfo.blendFuncDst = dstBlend;
            uploadInfo.pipelineState = 0;
            if (pStage->hasAlphaTest && !pStage->ignoreAlphaTest)
            {
                uploadInfo.pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_ALPHA_TEST;
            }
            if (srcBlend != QR_BLEND_FACTOR_ONE || dstBlend != QR_BLEND_FACTOR_ZERO ||
                (pStage->hasAlphaTest && !pStage->ignoreAlphaTest))
            {
                uploadInfo.pipelineState |= QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE;
            }
            uploadInfo.scissor = scissor;

            qrUploadRasterizedGeometry(inst, &uploadInfo, proj, &viewport);
        }
    }

    backEnd.viewDef = prevViewDef;
}

bool QrayUi_ImGuiInit(void)
{
    ImGuiIO &io = ImGui::GetIO();
    IMGUI_CHECKVERSION();
    io.BackendRendererName = "imgui_impl_quakeray";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    return true;
}

void QrayUi_ImGuiShutdown(void)
{
    QrayUi_DestroyGpuResources();
    if (ImGui::GetCurrentContext())
    {
        ImGuiIO &io = ImGui::GetIO();
        ImGuiPlatformIO &platformIo = ImGui::GetPlatformIO();
        io.BackendRendererName = nullptr;
        io.BackendRendererUserData = nullptr;
        io.BackendFlags &= ~ImGuiBackendFlags_RendererHasTextures;
        platformIo.ClearRendererHandlers();
    }
}

void QrayUi_DestroyGpuResources(void)
{
    QrInstance inst = QrayBackend_GetInstance();
    if (inst)
    {
        for (QrMaterial mat : g_imguiState.ownedMaterials)
        {
            if (mat != QR_NULL_HANDLE)
            {
                qrDestroyMaterial(inst, mat);
            }
        }
    }
    g_imguiState.ownedMaterials.clear();
    g_imguiState.viewVertsScratch.clear();
    g_imguiState.viewIndicesScratch.clear();
    g_imguiState.imguiVertsScratch.clear();
    g_imguiState.imguiIndicesScratch.clear();

    if (ImGui::GetCurrentContext())
    {
        for (ImTextureData *tex : ImGui::GetPlatformIO().Textures)
        {
            if (tex)
            {
                tex->SetTexID(ImTextureID_Invalid);
                tex->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
}

void QrayUi_RenderImGui(ImDrawData *drawData)
{
    QrInstance inst = QrayBackend_GetInstance();
    if (!inst || !drawData)
    {
        return;
    }

    const int fbWidth = static_cast<int>(drawData->DisplaySize.x * drawData->FramebufferScale.x);
    const int fbHeight = static_cast<int>(drawData->DisplaySize.y * drawData->FramebufferScale.y);
    if (fbWidth <= 0 || fbHeight <= 0)
    {
        return;
    }

    if (drawData->Textures != nullptr)
    {
        for (ImTextureData *tex : *drawData->Textures)
        {
            if (tex && tex->Status != ImTextureStatus_OK)
            {
                UpdateImGuiTexture(inst, tex);
            }
        }
    }

    if (drawData->CmdListsCount <= 0)
    {
        return;
    }

    const float L = drawData->DisplayPos.x;
    const float R = drawData->DisplayPos.x + drawData->DisplaySize.x;
    const float T = drawData->DisplayPos.y;
    const float B = drawData->DisplayPos.y + drawData->DisplaySize.y;
    const float invW = (R - L) != 0.0f ? (1.0f / (R - L)) : 1.0f;
    const float invH = (B - T) != 0.0f ? (1.0f / (B - T)) : 1.0f;

    const float orthoProj[16] = {
        2.0f * invW, 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f * invH, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -(R + L) * invW, -(B + T) * invH, 0.0f, 1.0f,
    };

    const QrViewport viewport = {
        0.0f,
        0.0f,
        static_cast<float>(fbWidth),
        static_cast<float>(fbHeight),
        0.0f,
        1.0f,
    };

    const ImVec2 clipOff = drawData->DisplayPos;
    const ImVec2 clipScale = drawData->FramebufferScale;

    std::vector<QrVertex> &qrVerts = g_imguiState.viewVertsScratch;
    std::vector<uint32_t> &qrIndices = g_imguiState.viewIndicesScratch;

    for (const ImDrawList *drawList : drawData->CmdLists)
    {
        if (!drawList || drawList->VtxBuffer.Size <= 0)
        {
            continue;
        }
        qrVerts.resize(static_cast<size_t>(drawList->VtxBuffer.Size));
        for (int i = 0; i < drawList->VtxBuffer.Size; ++i)
        {
            const ImDrawVert &iv = drawList->VtxBuffer[i];
            QrVertex &qv = qrVerts[static_cast<size_t>(i)];
            std::memset(&qv, 0, sizeof(qv));
            qv.position[0] = iv.pos.x;
            qv.position[1] = iv.pos.y;
            qv.position[2] = 0.0f;
            qv.normal[2] = 1.0f;
            qv.texCoord[0] = iv.uv.x;
            qv.texCoord[1] = iv.uv.y;
            qv.packedColor = iv.col;
        }

        const ImDrawIdx *idxData = drawList->IdxBuffer.Data;
        for (int cmdIdx = 0; cmdIdx < drawList->CmdBuffer.Size; ++cmdIdx)
        {
            const ImDrawCmd *pcmd = &drawList->CmdBuffer[cmdIdx];
            if (pcmd->UserCallback)
            {
                if (pcmd->UserCallback != ImDrawCallback_ResetRenderState)
                {
                    pcmd->UserCallback(drawList, pcmd);
                }
                continue;
            }
            if (pcmd->ElemCount == 0)
            {
                continue;
            }

            const int clipMinX = std::clamp(
                static_cast<int>((pcmd->ClipRect.x - clipOff.x) * clipScale.x), 0, fbWidth);
            const int clipMinY = std::clamp(
                static_cast<int>((pcmd->ClipRect.y - clipOff.y) * clipScale.y), 0, fbHeight);
            const int clipMaxX = std::clamp(
                static_cast<int>((pcmd->ClipRect.z - clipOff.x) * clipScale.x), clipMinX, fbWidth);
            const int clipMaxY = std::clamp(
                static_cast<int>((pcmd->ClipRect.w - clipOff.y) * clipScale.y), clipMinY, fbHeight);
            if (clipMaxX <= clipMinX || clipMaxY <= clipMinY)
            {
                continue;
            }

            QrMaterial mat = static_cast<QrMaterial>(static_cast<uintptr_t>(pcmd->GetTexID()));
            if (mat == QR_NULL_HANDLE)
            {
                mat = QrayBackend_GetWhiteMaterial();
            }
            if (mat == QR_NULL_HANDLE)
            {
                continue;
            }

            qrIndices.resize(static_cast<size_t>(pcmd->ElemCount));
            uint32_t minIdx = UINT32_MAX;
            uint32_t maxIdx = 0u;
            for (uint32_t k = 0; k < pcmd->ElemCount; ++k)
            {
                const uint32_t absIdx =
                    static_cast<uint32_t>(idxData[pcmd->IdxOffset + k]) + pcmd->VtxOffset;
                qrIndices[k] = absIdx;
                if (absIdx < minIdx)
                {
                    minIdx = absIdx;
                }
                if (absIdx > maxIdx)
                {
                    maxIdx = absIdx;
                }
            }
            if (minIdx > maxIdx || maxIdx >= qrVerts.size())
            {
                continue;
            }
            if (minIdx > 0u)
            {
                for (uint32_t &idx : qrIndices)
                {
                    idx -= minIdx;
                }
            }

            QrRasterizedGeometryUploadInfo uploadInfo{};
            uploadInfo.renderType = QR_RASTERIZED_GEOMETRY_RENDER_TYPE_SWAPCHAIN;
            uploadInfo.vertexCount = (maxIdx - minIdx) + 1u;
            uploadInfo.pVertices = qrVerts.data() + minIdx;
            uploadInfo.indexCount = static_cast<uint32_t>(qrIndices.size());
            uploadInfo.pIndices = qrIndices.data();
            FillIdentityTransform(uploadInfo.transform);
            uploadInfo.color = { { 1.0f, 1.0f, 1.0f, 1.0f } };
            uploadInfo.texCoordScale[0] = 1.0f;
            uploadInfo.texCoordScale[1] = 1.0f;
            uploadInfo.material = mat;
            uploadInfo.pipelineState = QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE;
            uploadInfo.blendFuncSrc = QR_BLEND_FACTOR_SRC_ALPHA;
            uploadInfo.blendFuncDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            uploadInfo.scissor = {
                clipMinX,
                clipMinY,
                static_cast<uint32_t>(clipMaxX - clipMinX),
                static_cast<uint32_t>(clipMaxY - clipMinY),
            };

            qrUploadRasterizedGeometry(inst, &uploadInfo, orthoProj, &viewport);
        }
    }
}
