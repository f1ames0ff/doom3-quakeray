#ifndef __QRAY_PHYSICS_PURE_H__
#define __QRAY_PHYSICS_PURE_H__

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <Scene.h>
#include <qray/qray.h>
#include <qray/rig.h>

// Pure host-side physics helpers shared by QrayPhysics.cpp and parity tests.
// Header-only so qray_d3_parity_tests can verify them without engine globals.

inline uint64_t QrayComputeChunkMeshKey(bool isFrozen, uint64_t frozenEpoch, uint32_t slotId,
                                        uint32_t surfTag)
{
    // Dynamic chunk slots are reused (0..95) and must not populate the persistent BLAS cache.
    // Frozen chunks use monotonic SDK IDs combined with a host epoch so clears/map reloads never
    // collide with stale instanced BLAS entries in ASManager.
    if (!isFrozen)
    {
        return 0ull;
    }
    constexpr uint64_t kFrozenPrefix = 0x7300000000000000ull;
    const uint64_t epochBits = (frozenEpoch & 0x1FFull) << 41;
    const uint64_t slotBits = (static_cast<uint64_t>(slotId) & 0xFFFFFFFFull) << 9;
    const uint64_t tagBits = static_cast<uint64_t>(surfTag) & 0x1FFull;
    return kFrozenPrefix | epochBits | slotBits | tagBits;
}

struct QrayLiquidTriangle
{
    float a[2] = { 0.0f, 0.0f };
    float b[2] = { 0.0f, 0.0f };
    float c[2] = { 0.0f, 0.0f };
};

struct QrayLiquidIsland
{
    float mins[3] = { 0.0f, 0.0f, 0.0f };
    float maxs[3] = { 0.0f, 0.0f, 0.0f };
    bool thinPlane = false;
    bool hasAreaTriangles = false;
    std::vector<QrayLiquidTriangle> tris;
};

namespace qray_phys_detail
{

inline bool PointInTriangle2D(float x, float y, const QrayLiquidTriangle &t)
{
    const float v0x = t.c[0] - t.a[0];
    const float v0y = t.c[1] - t.a[1];
    const float v1x = t.b[0] - t.a[0];
    const float v1y = t.b[1] - t.a[1];
    const float v2x = x - t.a[0];
    const float v2y = y - t.a[1];
    const float den = v0x * v1y - v1x * v0y;
    if (std::fabs(den) < 1e-6f)
    {
        return false;
    }
    const float invDen = 1.0f / den;
    const float u = (v2x * v1y - v1x * v2y) * invDen;
    const float v = (v0x * v2y - v2x * v0y) * invDen;
    constexpr float kEdgeEps = 1e-3f;
    return u >= -kEdgeEps && v >= -kEdgeEps && (u + v) <= 1.0f + kEdgeEps;
}

inline void SolveSymmetric4x4Eigen(double N[4][4], double outVec[4])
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

} // namespace qray_phys_detail

inline void QrayBuildLiquidIslands(const EditorSurface &surf, std::vector<QrayLiquidIsland> &out)
{
    const size_t nVerts = surf.vertices.size();
    if (nVerts == 0u || surf.indices.size() < 3u)
    {
        return;
    }

    struct QuantKey
    {
        int64_t x, y, z;
        bool operator==(const QuantKey &o) const { return x == o.x && y == o.y && z == o.z; }
    };
    struct QuantHash
    {
        size_t operator()(const QuantKey &k) const noexcept
        {
            size_t h = static_cast<size_t>(k.x) * 73856093u;
            h ^= static_cast<size_t>(k.y) * 19349663u;
            h ^= static_cast<size_t>(k.z) * 83492791u;
            return h;
        }
    };

    std::vector<uint32_t> parent(nVerts);
    for (size_t i = 0u; i < nVerts; ++i)
    {
        parent[i] = static_cast<uint32_t>(i);
    }
    auto findRoot = [&](uint32_t v)
    {
        while (parent[v] != v)
        {
            parent[v] = parent[parent[v]];
            v = parent[v];
        }
        return v;
    };
    auto unite = [&](uint32_t a, uint32_t b)
    {
        const uint32_t ra = findRoot(a);
        const uint32_t rb = findRoot(b);
        if (ra != rb)
        {
            parent[rb] = ra;
        }
    };

    std::unordered_map<QuantKey, uint32_t, QuantHash> weldedByPos;
    weldedByPos.reserve(nVerts);
    std::vector<uint8_t> vertFinite(nVerts, 0u);
    for (size_t i = 0u; i < nVerts; ++i)
    {
        const QrVertex &v = surf.vertices[i];
        if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) ||
            !std::isfinite(v.position[2]))
        {
            continue;
        }
        vertFinite[i] = 1u;
        const QuantKey qk{ static_cast<int64_t>(std::llround(v.position[0] * 4.0f)),
                           static_cast<int64_t>(std::llround(v.position[1] * 4.0f)),
                           static_cast<int64_t>(std::llround(v.position[2] * 4.0f)) };
        const auto ins = weldedByPos.emplace(qk, static_cast<uint32_t>(i));
        if (!ins.second)
        {
            unite(static_cast<uint32_t>(i), ins.first->second);
        }
    }

    struct TriIdx
    {
        uint32_t i[3];
    };
    std::vector<TriIdx> validTris;
    validTris.reserve(surf.indices.size() / 3u);
    for (size_t i = 0u; i + 2 < surf.indices.size(); i += 3u)
    {
        const uint32_t i0 = surf.indices[i + 0u];
        const uint32_t i1 = surf.indices[i + 1u];
        const uint32_t i2 = surf.indices[i + 2u];
        if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts ||
            !vertFinite[i0] || !vertFinite[i1] || !vertFinite[i2])
        {
            continue;
        }
        unite(i0, i1);
        unite(i1, i2);
        validTris.push_back({ { i0, i1, i2 } });
    }
    if (validTris.empty())
    {
        return;
    }

    std::unordered_map<uint32_t, size_t> islandByRoot;
    std::vector<std::vector<TriIdx>> islandTris;
    const size_t baseIsland = out.size();
    for (size_t t = 0u; t < validTris.size(); ++t)
    {
        const uint32_t root = findRoot(validTris[t].i[0]);
        auto it = islandByRoot.find(root);
        size_t idx = 0u;
        if (it == islandByRoot.end())
        {
            idx = out.size() - baseIsland;
            islandByRoot.emplace(root, idx);
            out.emplace_back();
            islandTris.emplace_back();
            QrayLiquidIsland &q = out.back();
            q.mins[0] = q.mins[1] = q.mins[2] = 1e30f;
            q.maxs[0] = q.maxs[1] = q.maxs[2] = -1e30f;
        }
        else
        {
            idx = it->second;
        }
        islandTris[idx].push_back(validTris[t]);
        QrayLiquidIsland &island = out[baseIsland + idx];
        for (int k = 0; k < 3; ++k)
        {
            const QrVertex &v = surf.vertices[validTris[t].i[k]];
            for (int a = 0; a < 3; ++a)
            {
                island.mins[a] = std::min(island.mins[a], v.position[a]);
                island.maxs[a] = std::max(island.maxs[a], v.position[a]);
            }
        }
    }

    for (size_t local = 0u; local < islandTris.size(); ++local)
    {
        QrayLiquidIsland &island = out[baseIsland + local];
        island.thinPlane = (island.maxs[2] - island.mins[2]) < 8.0f;
        if (island.thinPlane)
        {
            island.mins[2] -= 128.0f;
        }
        island.tris.clear();
        island.tris.reserve(islandTris[local].size());
        for (const TriIdx &ti : islandTris[local])
        {
            const float *p0 = surf.vertices[ti.i[0]].position;
            const float *p1 = surf.vertices[ti.i[1]].position;
            const float *p2 = surf.vertices[ti.i[2]].position;
            const float area2 = (p1[0] - p0[0]) * (p2[1] - p0[1]) -
                                (p2[0] - p0[0]) * (p1[1] - p0[1]);
            if (std::fabs(area2) > 1e-3f)
            {
                QrayLiquidTriangle lt{};
                lt.a[0] = p0[0]; lt.a[1] = p0[1];
                lt.b[0] = p1[0]; lt.b[1] = p1[1];
                lt.c[0] = p2[0]; lt.c[1] = p2[1];
                island.tris.push_back(lt);
                island.hasAreaTriangles = true;
            }
        }
    }
}

inline bool QrayPointInLiquidIslands(const float posQu[3], const std::vector<QrayLiquidIsland> &islands)
{
    if (!posQu)
    {
        return false;
    }
    constexpr float kEps = 0.01f;
    for (const QrayLiquidIsland &island : islands)
    {
        if (posQu[0] < island.mins[0] - kEps || posQu[0] > island.maxs[0] + kEps ||
            posQu[1] < island.mins[1] - kEps || posQu[1] > island.maxs[1] + kEps ||
            posQu[2] < island.mins[2] - kEps || posQu[2] > island.maxs[2] + kEps)
        {
            continue;
        }
        if (!island.hasAreaTriangles)
        {
            return true;
        }
        for (const QrayLiquidTriangle &tri : island.tris)
        {
            if (qray_phys_detail::PointInTriangle2D(posQu[0], posQu[1], tri))
            {
                return true;
            }
        }
    }
    return false;
}

inline int QrayResolveBonePhysPart(const qr_rig_t *rig, int boneIndex)
{
    if (!rig || boneIndex < 0 || static_cast<uint32_t>(boneIndex) >= rig->num_bones ||
        rig->num_parts == 0u)
    {
        return -1;
    }
    const int directPart = static_cast<int>(rig->bones[boneIndex].phys_part);
    if (directPart >= 0 && static_cast<uint32_t>(directPart) < rig->num_parts)
    {
        return directPart;
    }
    // Non-physical joints (e.g. Doom 3 separate head_joint bones with zero weights on the body mesh)
    // follow their nearest physical ancestor recorded in follow_bone / parent.
    const int followBone = static_cast<int>(rig->bones[boneIndex].follow_bone);
    if (followBone >= 0 && static_cast<uint32_t>(followBone) < rig->num_bones)
    {
        const int followPart = static_cast<int>(rig->bones[followBone].phys_part);
        if (followPart >= 0 && static_cast<uint32_t>(followPart) < rig->num_parts)
        {
            return followPart;
        }
    }
    int cur = static_cast<int>(rig->bones[boneIndex].parent);
    for (uint32_t step = 0u; step < rig->num_bones && cur >= 0 &&
                             static_cast<uint32_t>(cur) < rig->num_bones; ++step)
    {
        const int p = static_cast<int>(rig->bones[cur].phys_part);
        if (p >= 0 && static_cast<uint32_t>(p) < rig->num_parts)
        {
            return p;
        }
        cur = static_cast<int>(rig->bones[cur].parent);
    }
    return -1;
}

inline bool QrayComputeRagdollBoneMat12(const qr_rig_t *rig, int boneIndex,
                                        const float (*partWorldQu)[3], const uint8_t *partValid,
                                        float outMat12[12])
{
    if (!rig || !partWorldQu || !partValid || !outMat12 ||
        boneIndex < 0 || static_cast<uint32_t>(boneIndex) >= rig->num_bones ||
        rig->num_parts == 0u)
    {
        return false;
    }
    const int targetPart = QrayResolveBonePhysPart(rig, boneIndex);
    if (targetPart < 0 || static_cast<uint32_t>(targetPart) >= rig->num_parts ||
        !partValid[targetPart])
    {
        return false;
    }
    const int rootPart = targetPart;
    const float *partBind = rig->bones[rig->parts[rootPart].bone_index].bind_pos;
    const float *partWorld = partWorldQu[rootPart];

    std::vector<int> partDist(rig->num_parts, -1);
    partDist[rootPart] = 0;
    for (int pass = 0; pass < 8; ++pass)
    {
        bool changed = false;
        for (uint32_t p = 0u; p < rig->num_parts; ++p)
        {
            const int pp = static_cast<int>(rig->parts[p].parent_part);
            if (partDist[p] < 0 && pp >= 0 && static_cast<uint32_t>(pp) < rig->num_parts &&
                partDist[pp] >= 0)
            {
                partDist[p] = partDist[pp] + 1;
                changed = true;
            }
            else if (partDist[p] >= 0 && pp >= 0 && static_cast<uint32_t>(pp) < rig->num_parts &&
                     (partDist[pp] < 0 || partDist[pp] > partDist[p] + 1))
            {
                partDist[pp] = partDist[p] + 1;
                changed = true;
            }
        }
        if (!changed)
        {
            break;
        }
    }

    struct PartSample
    {
        double a[3];
        double b[3];
        double w;
    };
    auto collectSamples = [&](int maxDist, std::vector<PartSample> &out)
    {
        out.clear();
        for (uint32_t p = 0u; p < rig->num_parts && p < 256u; ++p)
        {
            if (!partValid[p] || partDist[p] < 0 || (maxDist > 0 && partDist[p] > maxDist))
            {
                continue;
            }
            const qr_bone_t &partBone = rig->bones[rig->parts[p].bone_index];
            PartSample sample{};
            for (int k = 0; k < 3; ++k)
            {
                sample.a[k] = partBone.bind_pos[k];
                sample.b[k] = partWorldQu[p][k];
            }
            const double dx = sample.a[0] - partBind[0];
            const double dy = sample.a[1] - partBind[1];
            const double dz = sample.a[2] - partBind[2];
            const double localBoost = (maxDist > 0) ? 4.0 : 1.0;
            sample.w = localBoost / (1.0 + (dx * dx + dy * dy + dz * dz) / 400.0);
            out.push_back(sample);
        }
    };

    std::vector<PartSample> samples;
    collectSamples(2, samples);
    if (samples.size() < 4u)
    {
        std::vector<PartSample> allSamples;
        collectSamples(0, allSamples);
        if (allSamples.size() > samples.size())
        {
            samples.swap(allSamples);
        }
    }
    if (samples.size() < 2u)
    {
        return false;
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
        return false;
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
    qray_phys_detail::SolveSymmetric4x4Eigen(N, q);
    const double qlen = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (qlen < 1e-9)
    {
        return false;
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
        kmat[r * 4 + 3] = static_cast<float>(
            static_cast<double>(partWorld[r]) -
            (R[r][0] * partBind[0] + R[r][1] * partBind[1] + R[r][2] * partBind[2]));
    }
    float bindMat[12]{};
    QR_Rig_Mat34FromPosQuat(rig->bones[boneIndex].bind_pos, rig->bones[boneIndex].bind_quat, bindMat);
    QR_Rig_Mat34Mul(kmat, bindMat, outMat12);
    return true;
}

// Maps Doom 3 MD5 bone names onto QuakeRaySDK's canonical naming convention before
// QR_Rig_BuildFromMD5 runs so fingers/ribs/orbit helpers are excluded, clavicles collapse,
// Shoulders stays a physical upper-chest capsule, elbows/knees get HINGE limits, and
// R* limbs get right-side tags. Original names are restored right after rig build.
inline std::string QrayCanonicalizeD3BoneName(const char *origName)
{
    if (!origName || !origName[0])
    {
        return "";
    }
    const std::string orig(origName);
    std::string lo;
    lo.reserve(orig.size());
    for (unsigned char c : orig)
    {
        lo.push_back(static_cast<char>(std::tolower(c)));
    }

    static constexpr const char *kMicroKeywords[] = {
        "fing",        "index",     "thumb",     "pinky",    "ring",      "lmid",
        "rmid",        "ball",      "toe",       "palm",     "carp",      "rib",
        "belly",       "_orbit",    "shldrpad",  "shldrfront", "bicep",   "tricep",
        "upmuscle",    "loarm_reg", "lrip",      "rrip",     "brow",      "lolid",
        "uplid",       "eyelid",    "eye_focus", "eyecontrol", "mouth",   "cheek",
        "nostril",     "smile",     "sneer",     "tongue",   "tounge",    "lip",
        "drool",       "saliva",    "forehead",  "chin",     "nose",      "vomit",
        "swallow",     "headtop",   "head_tracking", "neck_fat", "shirt", "sleeve",
        "pant",        "boob",      "tit",       "uproll",   "husk",      "hose_",
        "barrel",      "eject",     "flash",     "chair",    "pipe",      "shield",
        "pistol",      "flare",     "fx",        "breath",   "control",   "spinner",
        "rot",
    };
    if (lo == "head2" || lo == "face")
    {
        return "finger_" + orig;
    }
    for (const char *kw : kMicroKeywords)
    {
        if (lo.find(kw) != std::string::npos)
        {
            return "finger_" + orig;
        }
    }

    if (lo == "lshldr" || lo == "lshoulder" || lo == "lclavicle")
    {
        return "clavicle_l";
    }
    if (lo == "rshldr" || lo == "rshoulder" || lo == "rclavicle")
    {
        return "clavicle_r";
    }
    if (lo == "shoulders" || lo == "shldrs" || lo == "frontshoulders")
    {
        return "spine_upper";
    }

    const bool isRight = (lo[0] == 'r');
    if (lo.find("loarm") != std::string::npos || lo.find("forearm") != std::string::npos ||
        lo.find("elbow") != std::string::npos)
    {
        return isRight ? "lower_arm_r" : "lower_arm_l";
    }
    if (lo.find("uparm") != std::string::npos)
    {
        return isRight ? "upper_arm_r" : "upper_arm_l";
    }
    if (lo.find("loleg") != std::string::npos || lo.find("knee") != std::string::npos)
    {
        return isRight ? "lower_leg_r" : "lower_leg_l";
    }
    if (lo.find("upleg") != std::string::npos)
    {
        return isRight ? "upper_leg_r" : "upper_leg_l";
    }
    if (lo == "loneck" || lo == "baseneck")
    {
        return "neck_lo";
    }
    return orig;
}

// Doom 3 idMat3 uses row-vector multiplication (world = local * axis), so axis[0..2]
// are the columns of the standard column-vector rotation matrix R (R[r][c] = axis9[c*3+r]).
inline void QrayD3AxisToQuatXYZW(const float axis9[9], float outQuat[4])
{
    if (!outQuat)
    {
        return;
    }
    if (!axis9)
    {
        outQuat[0] = 0.0f;
        outQuat[1] = 0.0f;
        outQuat[2] = 0.0f;
        outQuat[3] = 1.0f;
        return;
    }
    const float m00 = axis9[0], m01 = axis9[3], m02 = axis9[6];
    const float m10 = axis9[1], m11 = axis9[4], m12 = axis9[7];
    const float m20 = axis9[2], m21 = axis9[5], m22 = axis9[8];
    const float tr = m00 + m11 + m22;
    float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
    if (tr > 0.0f)
    {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        qw = 0.25f * s;
        qx = (m21 - m12) / s;
        qy = (m02 - m20) / s;
        qz = (m10 - m01) / s;
    }
    else if (m00 > m11 && m00 > m22)
    {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        qw = (m21 - m12) / s;
        qx = 0.25f * s;
        qy = (m01 + m10) / s;
        qz = (m02 + m20) / s;
    }
    else if (m11 > m22)
    {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        qw = (m02 - m20) / s;
        qx = (m01 + m10) / s;
        qy = 0.25f * s;
        qz = (m12 + m21) / s;
    }
    else
    {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        qw = (m10 - m01) / s;
        qx = (m02 + m20) / s;
        qy = (m12 + m21) / s;
        qz = 0.25f * s;
    }
    const float lenSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (lenSq > 1.0e-12f && std::isfinite(lenSq))
    {
        const float invLen = 1.0f / std::sqrt(lenSq);
        outQuat[0] = qx * invLen;
        outQuat[1] = qy * invLen;
        outQuat[2] = qz * invLen;
        outQuat[3] = qw * invLen;
    }
    else
    {
        outQuat[0] = 0.0f;
        outQuat[1] = 0.0f;
        outQuat[2] = 0.0f;
        outQuat[3] = 1.0f;
    }
}

inline void QrayQuatXYZWToD3Axis(const float quat[4], float outAxis9[9])
{
    if (!outAxis9)
    {
        return;
    }
    if (!quat)
    {
        outAxis9[0] = 1.0f; outAxis9[1] = 0.0f; outAxis9[2] = 0.0f;
        outAxis9[3] = 0.0f; outAxis9[4] = 1.0f; outAxis9[5] = 0.0f;
        outAxis9[6] = 0.0f; outAxis9[7] = 0.0f; outAxis9[8] = 1.0f;
        return;
    }
    float x = quat[0], y = quat[1], z = quat[2], w = quat[3];
    const float lenSq = x * x + y * y + z * z + w * w;
    if (lenSq > 1.0e-12f && std::isfinite(lenSq))
    {
        const float invLen = 1.0f / std::sqrt(lenSq);
        x *= invLen; y *= invLen; z *= invLen; w *= invLen;
    }
    else
    {
        x = 0.0f; y = 0.0f; z = 0.0f; w = 1.0f;
    }
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    // Columns of R stored into Doom 3 axis[0], axis[1], axis[2]
    outAxis9[0] = 1.0f - 2.0f * (yy + zz);
    outAxis9[1] = 2.0f * (xy + wz);
    outAxis9[2] = 2.0f * (xz - wy);

    outAxis9[3] = 2.0f * (xy - wz);
    outAxis9[4] = 1.0f - 2.0f * (xx + zz);
    outAxis9[5] = 2.0f * (yz + wx);

    outAxis9[6] = 2.0f * (xz + wy);
    outAxis9[7] = 2.0f * (yz - wx);
    outAxis9[8] = 1.0f - 2.0f * (xx + yy);
}

inline float QrayComputeRigidBodyMassKg(float d3Mass, bool isDebris)
{
    const float scaled = (std::isfinite(d3Mass) && d3Mass > 0.0f) ? (d3Mass * 0.375f) : 10.0f;
    return isDebris ? std::clamp(scaled, 0.3f, 25.0f) : std::clamp(scaled, 0.5f, 300.0f);
}

inline void QrayMapRigidBodyMaterial(float contactFriction, float bouncyness,
                                     float linearFriction, float angularFriction,
                                     bool isBarrel,
                                     float &outFriction, float &outRestitution,
                                     float &outLinDamp, float &outAngDamp)
{
    outFriction = std::clamp(0.45f + contactFriction * 0.5f, 0.35f, 0.95f);
    outRestitution = std::clamp(bouncyness * 0.35f, 0.02f, 0.55f);
    outLinDamp = std::clamp(linearFriction * 0.15f, 0.04f, 0.40f);
    outAngDamp = isBarrel ? 0.08f : std::clamp(angularFriction * 0.25f, 0.08f, 0.60f);
}

struct QraySkinOverrideSnapshot
{
    int32_t token = 0;
    int32_t entityNum = -1;
    std::string skinName;
    std::string customShaderName;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float axis[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    float shaderParms[12] = {};
    int32_t timeGroup = 0;
    int32_t allowSurfaceInViewID = 0;
    int32_t suppressSurfaceInViewID = 0;
    uint8_t weaponDepthHack = 0u;
};

struct QrayPhysicsHostSnapshot
{
    int32_t nextEntitySkinToken = 1;
    std::vector<QraySkinOverrideSnapshot> skinOverrides;
    std::vector<uint8_t> sdkBlob;
};

namespace qray_phys_detail
{

inline constexpr uint32_t kHostSnapshotMagic = 0x44335150u; // 'D3QP'
inline constexpr uint32_t kHostSnapshotVersion = 1u;
inline constexpr uint32_t kHostSnapshotMaxOverrides = 8192u;
inline constexpr uint32_t kHostSnapshotMaxStringLen = 512u;
inline constexpr size_t   kHostSnapshotMaxBytes = 64u * 1024u * 1024u;

inline void AppendBytes(std::vector<uint8_t> &buf, const void *src, size_t n, bool &ok)
{
    if (!ok || n == 0u)
    {
        return;
    }
    if (buf.size() + n > kHostSnapshotMaxBytes)
    {
        ok = false;
        return;
    }
    const auto *p = static_cast<const uint8_t *>(src);
    buf.insert(buf.end(), p, p + n);
}

inline void AppendU32(std::vector<uint8_t> &buf, uint32_t v, bool &ok)
{
    const uint8_t b[4] = {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu),
        static_cast<uint8_t>((v >> 16) & 0xFFu),
        static_cast<uint8_t>((v >> 24) & 0xFFu),
    };
    AppendBytes(buf, b, 4u, ok);
}

inline void AppendI32(std::vector<uint8_t> &buf, int32_t v, bool &ok)
{
    AppendU32(buf, static_cast<uint32_t>(v), ok);
}

inline void AppendF32Array(std::vector<uint8_t> &buf, const float *arr, size_t n, bool &ok)
{
    for (size_t i = 0u; i < n; ++i)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &arr[i], sizeof(bits));
        AppendU32(buf, bits, ok);
    }
}

inline void AppendString(std::vector<uint8_t> &buf, const std::string &s, bool &ok)
{
    if (s.size() > kHostSnapshotMaxStringLen)
    {
        ok = false;
        return;
    }
    AppendU32(buf, static_cast<uint32_t>(s.size()), ok);
    AppendBytes(buf, s.data(), s.size(), ok);
}

inline bool ConsumeBytes(const uint8_t *data, size_t size, size_t &pos, void *dst, size_t n, bool &ok)
{
    if (!ok || n > size - pos)
    {
        ok = false;
        return false;
    }
    if (n > 0u)
    {
        std::memcpy(dst, data + pos, n);
    }
    pos += n;
    return true;
}

inline uint32_t ConsumeU32(const uint8_t *data, size_t size, size_t &pos, bool &ok)
{
    uint8_t b[4]{};
    if (!ConsumeBytes(data, size, pos, b, 4u, ok))
    {
        return 0u;
    }
    return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
           (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
}

inline int32_t ConsumeI32(const uint8_t *data, size_t size, size_t &pos, bool &ok)
{
    return static_cast<int32_t>(ConsumeU32(data, size, pos, ok));
}

inline void ConsumeF32Array(const uint8_t *data, size_t size, size_t &pos, float *arr, size_t n, bool &ok)
{
    for (size_t i = 0u; i < n; ++i)
    {
        const uint32_t bits = ConsumeU32(data, size, pos, ok);
        std::memcpy(&arr[i], &bits, sizeof(arr[i]));
    }
}

inline std::string ConsumeString(const uint8_t *data, size_t size, size_t &pos, bool &ok)
{
    const uint32_t len = ConsumeU32(data, size, pos, ok);
    if (!ok || len > kHostSnapshotMaxStringLen || len > size - pos)
    {
        ok = false;
        return {};
    }
    std::string s(len, '\0');
    if (len > 0u)
    {
        ConsumeBytes(data, size, pos, s.data(), len, ok);
    }
    return s;
}

} // namespace qray_phys_detail

inline bool QrayPackPhysicsHostSnapshot(const QrayPhysicsHostSnapshot &snap, std::vector<uint8_t> &out)
{
    using namespace qray_phys_detail;
    out.clear();
    if (snap.skinOverrides.size() > kHostSnapshotMaxOverrides || snap.sdkBlob.size() > kHostSnapshotMaxBytes)
    {
        return false;
    }
    bool ok = true;
    AppendU32(out, kHostSnapshotMagic, ok);
    AppendU32(out, kHostSnapshotVersion, ok);
    AppendI32(out, snap.nextEntitySkinToken, ok);
    AppendU32(out, static_cast<uint32_t>(snap.skinOverrides.size()), ok);
    for (const QraySkinOverrideSnapshot &ov : snap.skinOverrides)
    {
        AppendI32(out, ov.token, ok);
        AppendI32(out, ov.entityNum, ok);
        AppendString(out, ov.skinName, ok);
        AppendString(out, ov.customShaderName, ok);
        AppendF32Array(out, ov.origin, 3u, ok);
        AppendF32Array(out, ov.axis, 9u, ok);
        AppendF32Array(out, ov.shaderParms, 12u, ok);
        AppendI32(out, ov.timeGroup, ok);
        AppendI32(out, ov.allowSurfaceInViewID, ok);
        AppendI32(out, ov.suppressSurfaceInViewID, ok);
        AppendBytes(out, &ov.weaponDepthHack, 1u, ok);
    }
    AppendU32(out, static_cast<uint32_t>(snap.sdkBlob.size()), ok);
    AppendBytes(out, snap.sdkBlob.data(), snap.sdkBlob.size(), ok);
    if (!ok)
    {
        out.clear();
    }
    return ok;
}

inline bool QrayUnpackPhysicsHostSnapshot(const uint8_t *data, size_t size, QrayPhysicsHostSnapshot &out)
{
    using namespace qray_phys_detail;
    out = QrayPhysicsHostSnapshot{};
    if (!data || size == 0u || size > kHostSnapshotMaxBytes)
    {
        return false;
    }
    size_t pos = 0u;
    bool ok = true;
    if (ConsumeU32(data, size, pos, ok) != kHostSnapshotMagic ||
        ConsumeU32(data, size, pos, ok) != kHostSnapshotVersion)
    {
        return false;
    }
    out.nextEntitySkinToken = ConsumeI32(data, size, pos, ok);
    const uint32_t count = ConsumeU32(data, size, pos, ok);
    if (!ok || count > kHostSnapshotMaxOverrides)
    {
        return false;
    }
    out.skinOverrides.resize(count);
    for (uint32_t i = 0u; i < count; ++i)
    {
        QraySkinOverrideSnapshot &ov = out.skinOverrides[i];
        ov.token = ConsumeI32(data, size, pos, ok);
        ov.entityNum = ConsumeI32(data, size, pos, ok);
        ov.skinName = ConsumeString(data, size, pos, ok);
        ov.customShaderName = ConsumeString(data, size, pos, ok);
        ConsumeF32Array(data, size, pos, ov.origin, 3u, ok);
        ConsumeF32Array(data, size, pos, ov.axis, 9u, ok);
        ConsumeF32Array(data, size, pos, ov.shaderParms, 12u, ok);
        ov.timeGroup = ConsumeI32(data, size, pos, ok);
        ov.allowSurfaceInViewID = ConsumeI32(data, size, pos, ok);
        ov.suppressSurfaceInViewID = ConsumeI32(data, size, pos, ok);
        ConsumeBytes(data, size, pos, &ov.weaponDepthHack, 1u, ok);
        if (!ok || ov.token <= 0)
        {
            out = QrayPhysicsHostSnapshot{};
            return false;
        }
    }
    const uint32_t sdkLen = ConsumeU32(data, size, pos, ok);
    if (!ok || sdkLen > kHostSnapshotMaxBytes || sdkLen > size - pos)
    {
        out = QrayPhysicsHostSnapshot{};
        return false;
    }
    out.sdkBlob.resize(sdkLen);
    if (sdkLen > 0u)
    {
        ConsumeBytes(data, size, pos, out.sdkBlob.data(), sdkLen, ok);
    }
    if (!ok || pos != size)
    {
        out = QrayPhysicsHostSnapshot{};
        return false;
    }
    return true;
}

#endif // __QRAY_PHYSICS_PURE_H__
