#pragma once

#include <qray/qray.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Pure C++20 order-preserving raster effect batcher.
// Shared between QrayEffects.cpp (live dhewm3 upload) and D3ParityTests.cpp (unit tests).

struct D3ScreenRect
{
    float minU = 0.0f;
    float minV = 0.0f;
    float maxU = 0.0f;
    float maxV = 0.0f;
    bool isEmpty = true;
    bool isFullScreen = false;
};

inline bool D3ScreenRectsOverlap(const D3ScreenRect &a, const D3ScreenRect &b)
{
    if (a.isEmpty || b.isEmpty)
    {
        return false;
    }
    if (a.isFullScreen || b.isFullScreen)
    {
        return true;
    }
    return a.minU <= b.maxU && a.maxU >= b.minU && a.minV <= b.maxV && a.maxV >= b.minV;
}

inline bool D3ScreenRectContains(const D3ScreenRect &outer, const D3ScreenRect &inner)
{
    if (outer.isFullScreen || inner.isEmpty)
    {
        return true;
    }
    if (outer.isEmpty || inner.isFullScreen)
    {
        return false;
    }
    return outer.minU <= inner.minU && outer.maxU >= inner.maxU &&
           outer.minV <= inner.minV && outer.maxV >= inner.maxV;
}

inline void ExpandD3ScreenRect(D3ScreenRect &dst, const D3ScreenRect &src)
{
    if (src.isEmpty)
    {
        return;
    }
    if (src.isFullScreen)
    {
        dst.isEmpty = false;
        dst.isFullScreen = true;
        return;
    }
    if (dst.isEmpty)
    {
        dst = src;
        return;
    }
    if (dst.isFullScreen)
    {
        return;
    }
    dst.minU = std::min(dst.minU, src.minU);
    dst.minV = std::min(dst.minV, src.minV);
    dst.maxU = std::max(dst.maxU, src.maxU);
    dst.maxV = std::max(dst.maxV, src.maxV);
}

inline D3ScreenRect ComputeD3ProjectedScreenRect(const float camOrigin[3],
                                                const float camForward[3],
                                                const float camRight[3],
                                                const float camUp[3],
                                                const std::vector<std::array<float, 3>> &worldPts,
                                                const std::vector<uint32_t> &indices)
{
    if (!camOrigin || !camForward || !camRight || !camUp || worldPts.empty() || indices.empty())
    {
        return D3ScreenRect{};
    }

    constexpr float kMinZ = 1e-2f;
    constexpr float kPad = 1e-3f;

    bool anyFront = false;
    bool anyBehind = false;
    float minU = 0.0f;
    float minV = 0.0f;
    float maxU = 0.0f;
    float maxV = 0.0f;

    for (uint32_t idx : indices)
    {
        if (idx >= worldPts.size())
        {
            continue;
        }
        const auto &wp = worldPts[idx];
        const float dx = wp[0] - camOrigin[0];
        const float dy = wp[1] - camOrigin[1];
        const float dz = wp[2] - camOrigin[2];
        const float cz = dx * camForward[0] + dy * camForward[1] + dz * camForward[2];
        if (!std::isfinite(cz) || cz <= kMinZ)
        {
            anyBehind = true;
            continue;
        }
        const float cx = dx * camRight[0] + dy * camRight[1] + dz * camRight[2];
        const float cy = dx * camUp[0] + dy * camUp[1] + dz * camUp[2];
        const float u = cx / cz;
        const float v = cy / cz;
        if (!std::isfinite(u) || !std::isfinite(v))
        {
            anyBehind = true;
            continue;
        }
        if (!anyFront)
        {
            minU = maxU = u;
            minV = maxV = v;
            anyFront = true;
        }
        else
        {
            minU = std::min(minU, u);
            maxU = std::max(maxU, u);
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
        }
    }

    if (!anyFront)
    {
        return D3ScreenRect{};
    }
    if (anyBehind)
    {
        D3ScreenRect barrier;
        barrier.isEmpty = false;
        barrier.isFullScreen = true;
        return barrier;
    }

    D3ScreenRect rect;
    rect.minU = minU - kPad;
    rect.minV = minV - kPad;
    rect.maxU = maxU + kPad;
    rect.maxV = maxV + kPad;
    rect.isEmpty = false;
    rect.isFullScreen = false;
    return rect;
}

enum class D3BlendCommute : uint8_t
{
    None = 0,
    Additive = 1,
    Multiplicative = 2,
};

inline D3BlendCommute ClassifyD3BlendCommutativity(QrRasterizedGeometryStateFlags pipelineState,
                                                   QrBlendFactor srcBlend,
                                                   QrBlendFactor dstBlend)
{
    if ((pipelineState & QR_RASTERIZED_GEOMETRY_STATE_DEPTH_WRITE) != 0u ||
        (pipelineState & QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE) == 0u)
    {
        return D3BlendCommute::None;
    }
    if (dstBlend == QR_BLEND_FACTOR_ONE &&
        (srcBlend == QR_BLEND_FACTOR_ONE ||
         srcBlend == QR_BLEND_FACTOR_SRC_ALPHA ||
         srcBlend == QR_BLEND_FACTOR_SRC_COLOR))
    {
        return D3BlendCommute::Additive;
    }
    if ((srcBlend == QR_BLEND_FACTOR_DST_COLOR && dstBlend == QR_BLEND_FACTOR_ZERO) ||
        (srcBlend == QR_BLEND_FACTOR_ZERO &&
         (dstBlend == QR_BLEND_FACTOR_SRC_COLOR ||
          dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR ||
          dstBlend == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)))
    {
        return D3BlendCommute::Multiplicative;
    }
    return D3BlendCommute::None;
}

inline uint32_t CanonicalFloatBits(float v)
{
    if (v == 0.0f)
    {
        v = 0.0f; // Normalize -0.0f to +0.0f
    }
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

struct D3RasterBatchKey
{
    QrMaterial material = QR_NO_MATERIAL;
    QrRasterizedGeometryStateFlags pipelineState = 0u;
    QrBlendFactor blendFuncSrc = QR_BLEND_FACTOR_ONE;
    QrBlendFactor blendFuncDst = QR_BLEND_FACTOR_ZERO;
    uint32_t colorBits[4] = { 0u, 0u, 0u, 0u };
    bool hasLitSmokeLook = false;

    bool operator==(const D3RasterBatchKey &other) const
    {
        return material == other.material &&
               pipelineState == other.pipelineState &&
               blendFuncSrc == other.blendFuncSrc &&
               blendFuncDst == other.blendFuncDst &&
               colorBits[0] == other.colorBits[0] &&
               colorBits[1] == other.colorBits[1] &&
               colorBits[2] == other.colorBits[2] &&
               colorBits[3] == other.colorBits[3] &&
               hasLitSmokeLook == other.hasLitSmokeLook;
    }
};

inline D3RasterBatchKey MakeD3RasterBatchKey(QrMaterial mat,
                                             QrRasterizedGeometryStateFlags state,
                                             QrBlendFactor src,
                                             QrBlendFactor dst,
                                             const float color[4],
                                             bool hasLitSmokeLook = false)
{
    D3RasterBatchKey key;
    key.material = mat;
    key.pipelineState = state;
    key.blendFuncSrc = src;
    key.blendFuncDst = dst;
    key.hasLitSmokeLook = hasLitSmokeLook;
    if (color)
    {
        for (int i = 0; i < 4; ++i)
        {
            key.colorBits[i] = CanonicalFloatBits(color[i]);
        }
    }
    return key;
}

struct D3RasterBatch
{
    D3RasterBatchKey key;
    float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    D3BlendCommute commute = D3BlendCommute::None;
    D3ScreenRect unionRect;
    std::vector<D3ScreenRect> itemRects;
    bool useUnionOnly = false;
    std::vector<QrVertex> vertices;
    std::vector<uint32_t> indices;
};

/// Order-preserving batcher that merges compatible world raster draws without
/// breaking painter's order across overlapping screen-space regions.
class D3RasterBatcher
{
public:
    static constexpr uint32_t kMaxBatchVertices = 65536u;
    // 16,384 triangles: stays safely below SDK MAX_FTE_TRIANGLES_PER_DRAW (32,768).
    static constexpr uint32_t kMaxBatchIndices = 49152u;
    static constexpr size_t kMaxTrackedRectsPerBatch = 128u;

    void ResetPass()
    {
        for (size_t i = 0; i < activeBatchCount_; ++i)
        {
            batches_[i].vertices.clear();
            batches_[i].indices.clear();
            batches_[i].itemRects.clear();
            batches_[i].unionRect = D3ScreenRect{};
            batches_[i].useUnionOnly = false;
        }
        activeBatchCount_ = 0u;
        submittedDraws_ = 0u;
    }

    void ReleaseMemory()
    {
        batches_.clear();
        batches_.shrink_to_fit();
        activeBatchCount_ = 0u;
        submittedDraws_ = 0u;
    }

    void Submit(const D3RasterBatchKey &key,
                const float color[4],
                const D3ScreenRect &screenRect,
                const QrVertex *verts,
                uint32_t vertCount,
                const uint32_t *indices,
                uint32_t indexCount)
    {
        if (!verts || !indices || vertCount == 0u || indexCount < 3u)
        {
            return;
        }
        ++submittedDraws_;

        const D3BlendCommute itemCommute =
            ClassifyD3BlendCommutativity(key.pipelineState, key.blendFuncSrc, key.blendFuncDst);

        int targetBatch = -1;
        if (vertCount <= kMaxBatchVertices && indexCount <= kMaxBatchIndices)
        {
            for (int j = static_cast<int>(activeBatchCount_) - 1; j >= 0; --j)
            {
                const D3RasterBatch &b = batches_[static_cast<size_t>(j)];
                if (b.key == key &&
                    (b.vertices.size() + vertCount <= kMaxBatchVertices) &&
                    (b.indices.size() + indexCount <= kMaxBatchIndices))
                {
                    targetBatch = j;
                }
                if (Conflicts(b, itemCommute, screenRect))
                {
                    break;
                }
            }
        }

        if (targetBatch < 0)
        {
            if (activeBatchCount_ == batches_.size())
            {
                batches_.emplace_back();
            }
            targetBatch = static_cast<int>(activeBatchCount_++);
            D3RasterBatch &fresh = batches_[static_cast<size_t>(targetBatch)];
            fresh.key = key;
            if (color)
            {
                std::memcpy(fresh.color, color, sizeof(fresh.color));
            }
            else
            {
                fresh.color[0] = fresh.color[1] = fresh.color[2] = fresh.color[3] = 1.0f;
            }
            fresh.commute = itemCommute;
            fresh.unionRect = D3ScreenRect{};
            fresh.itemRects.clear();
            fresh.useUnionOnly = false;
            fresh.vertices.clear();
            fresh.indices.clear();
        }

        D3RasterBatch &batch = batches_[static_cast<size_t>(targetBatch)];
        const uint32_t baseVertex = static_cast<uint32_t>(batch.vertices.size());
        batch.vertices.insert(batch.vertices.end(), verts, verts + vertCount);
        const size_t oldIdxSize = batch.indices.size();
        batch.indices.resize(oldIdxSize + indexCount);
        for (uint32_t k = 0; k < indexCount; ++k)
        {
            batch.indices[oldIdxSize + k] = baseVertex + indices[k];
        }

        ExpandD3ScreenRect(batch.unionRect, screenRect);
        if (!screenRect.isEmpty && !batch.useUnionOnly)
        {
            if (screenRect.isFullScreen)
            {
                batch.useUnionOnly = true;
                batch.itemRects.clear();
            }
            else if (batch.itemRects.empty() ||
                     !D3ScreenRectContains(batch.itemRects.back(), screenRect))
            {
                if (batch.itemRects.size() < kMaxTrackedRectsPerBatch)
                {
                    batch.itemRects.push_back(screenRect);
                }
                else
                {
                    batch.useUnionOnly = true;
                    batch.itemRects.clear();
                }
            }
        }
    }

    template <typename UploadFn>
    void Flush(UploadFn &&uploadFn)
    {
        for (size_t i = 0; i < activeBatchCount_; ++i)
        {
            const D3RasterBatch &batch = batches_[i];
            if (!batch.indices.empty())
            {
                uploadFn(batch);
            }
        }
        ResetPass();
    }

    size_t GetActiveBatchCount() const { return activeBatchCount_; }
    uint32_t GetSubmittedDrawCount() const { return submittedDraws_; }

private:
    static bool BatchOverlapsRect(const D3RasterBatch &b, const D3ScreenRect &r)
    {
        if (!D3ScreenRectsOverlap(b.unionRect, r))
        {
            return false;
        }
        if (b.useUnionOnly || b.unionRect.isFullScreen || r.isFullScreen)
        {
            return true;
        }
        for (const D3ScreenRect &ir : b.itemRects)
        {
            if (D3ScreenRectsOverlap(ir, r))
            {
                return true;
            }
        }
        return false;
    }

    static bool Conflicts(const D3RasterBatch &b, D3BlendCommute itemCommute,
                          const D3ScreenRect &itemRect)
    {
        if (itemCommute != D3BlendCommute::None && b.commute == itemCommute)
        {
            return false;
        }
        return BatchOverlapsRect(b, itemRect);
    }

    std::vector<D3RasterBatch> batches_;
    size_t activeBatchCount_ = 0u;
    uint32_t submittedDraws_ = 0u;
};
