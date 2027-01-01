#include "D3Model.h"

#include "Assets.h"
#include "D3Decl.h"
#include "D3Material.h"
#include "QrayPhysicsPure.h"
#include <qray/rig.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace
{

std::string ToLowerAscii(std::string s)
{
    for (char &ch : s)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool EndsWithInsensitive(const std::string &s, const char *suffix)
{
    const size_t suffixLen = std::strlen(suffix);
    if (s.size() < suffixLen)
    {
        return false;
    }
    const std::string tail = ToLowerAscii(s.substr(s.size() - suffixLen));
    return tail == suffix;
}

uint16_t ReadBe16(const uint8_t *p)
{
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

uint32_t ReadBe32(const uint8_t *p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

float ReadBeFloat(const uint8_t *p)
{
    const uint32_t u = ReadBe32(p);
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

constexpr uint32_t MakeTag(char a, char b, char c, char d)
{
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}

bool ReadVx(const uint8_t *buf, size_t end, size_t &pos, uint32_t &outIdx)
{
    if (pos + 2 > end)
    {
        return false;
    }
    const uint16_t hi = ReadBe16(buf + pos);
    if ((hi & 0xFF00u) == 0xFF00u)
    {
        if (pos + 4 > end)
        {
            return false;
        }
        outIdx = ReadBe32(buf + pos) & 0x00FFFFFFu;
        pos += 4;
    }
    else
    {
        outIdx = hi;
        pos += 2;
    }
    return true;
}

std::string ReadEvenPaddedCString(const uint8_t *buf, size_t end, size_t &pos)
{
    std::string out;
    while (pos < end && buf[pos] != '\0')
    {
        out.push_back(static_cast<char>(buf[pos]));
        ++pos;
    }
    if (pos < end && buf[pos] == '\0')
    {
        ++pos;
    }
    // Even byte padding (relative length including null must be even, so odd count needs +1 pad)
    if ((out.size() + 1u) % 2u != 0u && pos < end)
    {
        ++pos;
    }
    return out;
}

void Cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

float Dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

bool Normalize3(float v[3])
{
    const float lenSq = Dot3(v, v);
    if (lenSq <= 1e-12f || !std::isfinite(lenSq))
    {
        v[0] = 0.0f;
        v[1] = 0.0f;
        v[2] = 1.0f;
        return false;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
    return true;
}

void ComputeModelBounds(D3ParsedModel &model)
{
    model.hasBounds = false;
    for (int a = 0; a < 3; ++a)
    {
        model.boundsMin[a] = 1e30f;
        model.boundsMax[a] = -1e30f;
    }
    for (const D3ParsedModelSection &sec : model.sections)
    {
        for (const QrVertex &v : sec.vertices)
        {
            model.hasBounds = true;
            for (int a = 0; a < 3; ++a)
            {
                model.boundsMin[a] = std::min(model.boundsMin[a], v.position[a]);
                model.boundsMax[a] = std::max(model.boundsMax[a], v.position[a]);
            }
        }
    }
    if (!model.hasBounds)
    {
        for (int a = 0; a < 3; ++a)
        {
            model.boundsMin[a] = 0.0f;
            model.boundsMax[a] = 0.0f;
        }
    }
}

QrVertex MakeModelVertex(const float pos[3], const float normal[3], float u, float v)
{
    QrVertex vert{};
    vert.position[0] = pos[0];
    vert.position[1] = pos[1];
    vert.position[2] = pos[2];
    vert.normal[0] = normal[0];
    vert.normal[1] = normal[1];
    vert.normal[2] = normal[2];
    vert.texCoord[0] = u;
    vert.texCoord[1] = v;
    vert.packedColor = 0xFFFFFFFFu;
    vert.cluster = 0u;
    return vert;
}

std::string NormalizeAseBitmapPath(const std::string &raw)
{
    std::string p = NormalizeEditorAssetPath(raw);
    const std::string lower = ToLowerAscii(p);
    for (const char *anchor : { "/base/", "/d3xp/", "base/", "d3xp/" })
    {
        const size_t len = std::strlen(anchor);
        if (anchor[0] == '/')
        {
            const size_t pos = lower.rfind(anchor);
            if (pos != std::string::npos)
            {
                p = p.substr(pos + len);
                break;
            }
        }
        else if (lower.rfind(anchor, 0) == 0)
        {
            p = p.substr(len);
            break;
        }
    }
    return NormalizeD3MaterialName(p);
}

struct LwoPoint3
{
    float p[3];
};

struct LwoUv2
{
    float u = 0.0f;
    float v = 0.0f;
};

struct LwoPolygon
{
    std::vector<uint32_t> verts;
    uint16_t surfTag = 0;
};

struct LwoSurfInfo
{
    float maxSmoothCos = -1.0f; // cos(89.5 deg) ~ 0.0087, allow negative default ~ 100 deg unless SMAN overrides
};

void ParseLwo2SurfaceChunk(const uint8_t *buf, size_t start, size_t end,
                           std::unordered_map<std::string, LwoSurfInfo> &surfInfoByName)
{
    size_t pos = start;
    const std::string name = ReadEvenPaddedCString(buf, end, pos);
    (void)ReadEvenPaddedCString(buf, end, pos); // source name

    LwoSurfInfo info;
    info.maxSmoothCos = std::cos(89.5f * 3.14159265f / 180.0f);

    while (pos + 6 <= end)
    {
        const uint32_t subTag = ReadBe32(buf + pos);
        const uint16_t subLen = ReadBe16(buf + pos + 4);
        pos += 6;
        const size_t subEnd = std::min(end, pos + subLen);
        if (subTag == MakeTag('S', 'M', 'A', 'N') && pos + 4 <= subEnd)
        {
            const float angleRad = ReadBeFloat(buf + pos);
            if (std::isfinite(angleRad) && angleRad >= 0.0f)
            {
                info.maxSmoothCos = (angleRad >= 3.14f) ? -1.0f : std::cos(angleRad);
            }
        }
        pos = subEnd + (subLen & 1u);
    }
    if (!name.empty())
    {
        surfInfoByName[ToLowerAscii(name)] = info;
    }
}

uint64_t MakePolyVertKey(uint32_t polyIdx, uint32_t ptIdx)
{
    return (static_cast<uint64_t>(polyIdx) << 32) | static_cast<uint64_t>(ptIdx);
}

void FinalizeSmoothNormalsAndEmitLwo(const std::vector<LwoPoint3> &points,
                                     const std::vector<LwoPolygon> &polys,
                                     const std::vector<std::string> &tags,
                                     const std::unordered_map<uint32_t, LwoUv2> &vmapUvs,
                                     const std::unordered_map<uint64_t, LwoUv2> &vmadUvs,
                                     const std::unordered_map<std::string, LwoSurfInfo> &surfInfo,
                                     const std::string &modelPath, D3ParsedModel &outModel)
{
    struct TriRef
    {
        uint32_t polyIdx = 0;
        uint32_t idx[3]{}; // Already reversed to CCW
        float faceNormal[3]{};
        float area = 0.0f;
        uint16_t surfTag = 0;
    };

    std::vector<TriRef> tris;
    tris.reserve(polys.size());

    // Build point-to-tri adjacency for smoothing normals
    std::vector<std::vector<size_t>> pointTris(points.size());

    for (uint32_t pIdx = 0; pIdx < polys.size(); ++pIdx)
    {
        const LwoPolygon &poly = polys[pIdx];
        if (poly.verts.size() < 3)
        {
            continue;
        }
        const uint32_t i0 = poly.verts[0];
        for (size_t k = 1; k + 1 < poly.verts.size(); ++k)
        {
            // Reverse winding (0, k+1, k) after LightWave (x,z,y) swizzle -> CCW outward in right-handed space.
            const uint32_t i1 = poly.verts[k + 1];
            const uint32_t i2 = poly.verts[k];
            if (i0 >= points.size() || i1 >= points.size() || i2 >= points.size())
            {
                continue;
            }
            const float *p0 = points[i0].p;
            const float *p1 = points[i1].p;
            const float *p2 = points[i2].p;
            const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
            const float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
            TriRef tri;
            tri.polyIdx = pIdx;
            tri.idx[0] = i0;
            tri.idx[1] = i1;
            tri.idx[2] = i2;
            tri.surfTag = poly.surfTag;
            Cross3(e1, e2, tri.faceNormal);
            const float len = std::sqrt(Dot3(tri.faceNormal, tri.faceNormal));
            if (len > 1e-8f)
            {
                tri.area = len;
                tri.faceNormal[0] /= len;
                tri.faceNormal[1] /= len;
                tri.faceNormal[2] /= len;
            }
            else
            {
                tri.faceNormal[0] = 0.0f;
                tri.faceNormal[1] = 0.0f;
                tri.faceNormal[2] = 1.0f;
            }
            const size_t tIdx = tris.size();
            tris.push_back(tri);
            pointTris[i0].push_back(tIdx);
            pointTris[i1].push_back(tIdx);
            pointTris[i2].push_back(tIdx);
        }
    }

    // Group triangles by surface tag preserving tag order
    std::unordered_map<uint16_t, size_t> tagToSecIdx;
    auto resolveTagName = [&](uint16_t tagIdx) -> std::string
    {
        if (tagIdx < tags.size() && !tags[tagIdx].empty())
        {
            return tags[tagIdx];
        }
        return NormalizeD3MaterialName(modelPath);
    };

    for (size_t tIdx = 0; tIdx < tris.size(); ++tIdx)
    {
        const TriRef &tri = tris[tIdx];
        auto itSec = tagToSecIdx.find(tri.surfTag);
        if (itSec == tagToSecIdx.end())
        {
            const std::string surfName = resolveTagName(tri.surfTag);
            D3ParsedModelSection sec;
            sec.surfaceName = surfName;
            sec.materialName = NormalizeD3MaterialName(surfName);
            tagToSecIdx[tri.surfTag] = outModel.sections.size();
            outModel.sections.push_back(std::move(sec));
            itSec = tagToSecIdx.find(tri.surfTag);
        }
        D3ParsedModelSection &sec = outModel.sections[itSec->second];

        float maxSmoothCos = 0.0087f; // ~89.5 deg default
        const auto sIt = surfInfo.find(sec.materialName);
        if (sIt != surfInfo.end())
        {
            maxSmoothCos = sIt->second.maxSmoothCos;
        }

        const uint32_t baseVertex = static_cast<uint32_t>(sec.vertices.size());
        for (int c = 0; c < 3; ++c)
        {
            const uint32_t ptIdx = tri.idx[c];
            float smooth[3] = {
                tri.faceNormal[0] * std::max(tri.area, 1e-4f),
                tri.faceNormal[1] * std::max(tri.area, 1e-4f),
                tri.faceNormal[2] * std::max(tri.area, 1e-4f),
            };
            for (size_t adjIdx : pointTris[ptIdx])
            {
                if (adjIdx == tIdx)
                {
                    continue;
                }
                const TriRef &adj = tris[adjIdx];
                if (adj.surfTag != tri.surfTag)
                {
                    continue;
                }
                if (Dot3(tri.faceNormal, adj.faceNormal) >= maxSmoothCos)
                {
                    const float w = std::max(adj.area, 1e-4f);
                    smooth[0] += adj.faceNormal[0] * w;
                    smooth[1] += adj.faceNormal[1] * w;
                    smooth[2] += adj.faceNormal[2] * w;
                }
            }
            Normalize3(smooth);

            float u = 0.0f, v = 0.0f;
            const auto vmadIt = vmadUvs.find(MakePolyVertKey(tri.polyIdx, ptIdx));
            if (vmadIt != vmadUvs.end())
            {
                u = vmadIt->second.u;
                v = vmadIt->second.v;
            }
            else
            {
                const auto vmapIt = vmapUvs.find(ptIdx);
                if (vmapIt != vmapUvs.end())
                {
                    u = vmapIt->second.u;
                    v = vmapIt->second.v;
                }
            }
            sec.vertices.push_back(MakeModelVertex(points[ptIdx].p, smooth, u, v));
            sec.indices.push_back(baseVertex + static_cast<uint32_t>(c));
        }
    }
}

struct AseMaterialData
{
    std::string materialName;
    float uOffset = 0.0f;
    float vOffset = 0.0f;
    float uTiling = 1.0f;
    float vTiling = 1.0f;
    float angle = 0.0f;
};

struct AseFaceData
{
    uint32_t verts[3]{};
    uint32_t tVerts[3]{};
    float faceNormal[3]{};
    float vertNormals[3][3]{};
    bool hasFaceNormal = false;
    bool hasVertNormals = false;
};

struct AseMeshData
{
    int materialRef = 0;
    float transform[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
    std::vector<LwoPoint3> verts;
    std::vector<LwoUv2> tVerts;
    std::vector<AseFaceData> faces;
};

class AseLexer
{
public:
    AseLexer(const char *data, size_t size, bool skipSlashComments = false)
        : m_data(data), m_size(size), m_skipSlashComments(skipSlashComments) {}

    bool NextToken(std::string &out, bool restOfLine = false)
    {
        for (;;)
        {
            while (m_pos < m_size && static_cast<unsigned char>(m_data[m_pos]) <= 32)
            {
                ++m_pos;
            }
            if (m_skipSlashComments && !restOfLine && m_pos + 1 < m_size &&
                m_data[m_pos] == '/' && m_data[m_pos + 1] == '/')
            {
                SkipRestOfLine();
                continue;
            }
            break;
        }
        if (m_pos >= m_size)
        {
            return false;
        }
        if (m_data[m_pos] == '"' && !restOfLine)
        {
            ++m_pos;
            out.clear();
            while (m_pos < m_size && m_data[m_pos] != '"' && m_data[m_pos] != '\n' && m_data[m_pos] != '\r')
            {
                out.push_back(m_data[m_pos++]);
            }
            if (m_pos < m_size && m_data[m_pos] == '"')
            {
                ++m_pos;
            }
            return true;
        }
        out.clear();
        while (m_pos < m_size)
        {
            const char c = m_data[m_pos];
            if (restOfLine)
            {
                if (c == '\n' || c == '\r')
                {
                    break;
                }
            }
            else if (static_cast<unsigned char>(c) <= 32)
            {
                break;
            }
            out.push_back(c);
            ++m_pos;
        }
        return !out.empty();
    }

    float NextFloat(float fallback = 0.0f)
    {
        std::string tok;
        if (!NextToken(tok))
        {
            return fallback;
        }
        return std::strtof(tok.c_str(), nullptr);
    }

    int NextInt(int fallback = 0)
    {
        std::string tok;
        if (!NextToken(tok))
        {
            return fallback;
        }
        return std::atoi(tok.c_str());
    }

    void SkipRestOfLine()
    {
        while (m_pos < m_size && m_data[m_pos] != '\n' && m_data[m_pos] != '\r')
        {
            ++m_pos;
        }
    }

    void SkipBracedBlock()
    {
        std::string tok;
        if (!NextToken(tok))
        {
            return;
        }
        if (tok != "{")
        {
            return;
        }
        int depth = 1;
        while (depth > 0 && NextToken(tok))
        {
            if (tok == "{")
            {
                ++depth;
            }
            else if (tok == "}")
            {
                --depth;
            }
        }
    }

private:
    const char *m_data = nullptr;
    size_t m_size = 0;
    size_t m_pos = 0;
    bool m_skipSlashComments = false;
};

void ParseAseMapDiffuse(AseLexer &lex, AseMaterialData &mat)
{
    std::string tok;
    if (!lex.NextToken(tok) || tok != "{")
    {
        return;
    }
    int depth = 1;
    while (depth > 0 && lex.NextToken(tok))
    {
        if (tok == "{")
        {
            ++depth;
        }
        else if (tok == "}")
        {
            --depth;
        }
        else if (tok == "*BITMAP")
        {
            std::string path;
            if (lex.NextToken(path))
            {
                mat.materialName = NormalizeAseBitmapPath(path);
            }
        }
        else if (tok == "*UVW_U_OFFSET")
        {
            mat.uOffset = lex.NextFloat(0.0f);
        }
        else if (tok == "*UVW_V_OFFSET")
        {
            mat.vOffset = lex.NextFloat(0.0f);
        }
        else if (tok == "*UVW_U_TILING")
        {
            mat.uTiling = lex.NextFloat(1.0f);
        }
        else if (tok == "*UVW_V_TILING")
        {
            mat.vTiling = lex.NextFloat(1.0f);
        }
        else if (tok == "*UVW_ANGLE")
        {
            mat.angle = lex.NextFloat(0.0f);
        }
    }
}

void ParseAseMaterialBlock(AseLexer &lex, AseMaterialData &mat)
{
    std::string tok;
    if (!lex.NextToken(tok) || tok != "{")
    {
        return;
    }
    int depth = 1;
    while (depth > 0 && lex.NextToken(tok))
    {
        if (tok == "{")
        {
            ++depth;
        }
        else if (tok == "}")
        {
            --depth;
        }
        else if (tok == "*MAP_DIFFUSE" && depth == 1)
        {
            ParseAseMapDiffuse(lex, mat);
        }
        else if (tok == "*SUBMATERIAL" && mat.materialName.empty())
        {
            // Keep parsing inside submaterial if top-level material had no diffuse map yet
            (void)lex.NextToken(tok);
            AseMaterialData sub;
            ParseAseMaterialBlock(lex, sub);
            if (!sub.materialName.empty())
            {
                mat = sub;
            }
        }
    }
}

void ParseAseMaterialList(AseLexer &lex, std::vector<AseMaterialData> &mats)
{
    std::string tok;
    if (!lex.NextToken(tok) || tok != "{")
    {
        return;
    }
    int depth = 1;
    while (depth > 0 && lex.NextToken(tok))
    {
        if (tok == "{")
        {
            ++depth;
        }
        else if (tok == "}")
        {
            --depth;
        }
        else if (tok == "*MATERIAL")
        {
            const int idx = std::max(0, lex.NextInt(0));
            if (static_cast<size_t>(idx) >= mats.size())
            {
                mats.resize(static_cast<size_t>(idx) + 1u);
            }
            ParseAseMaterialBlock(lex, mats[static_cast<size_t>(idx)]);
        }
    }
}

void ParseAseMesh(AseLexer &lex, AseMeshData &mesh)
{
    std::string tok;
    if (!lex.NextToken(tok) || tok != "{")
    {
        return;
    }
    int depth = 1;
    while (depth > 0 && lex.NextToken(tok))
    {
        if (tok == "{")
        {
            ++depth;
        }
        else if (tok == "}")
        {
            --depth;
        }
        else if (tok == "*MESH_NUMVERTEX")
        {
            const int n = std::max(0, lex.NextInt(0));
            mesh.verts.resize(static_cast<size_t>(n));
        }
        else if (tok == "*MESH_NUMFACES")
        {
            const int n = std::max(0, lex.NextInt(0));
            mesh.faces.resize(static_cast<size_t>(n));
        }
        else if (tok == "*MESH_NUMTVERTEX")
        {
            const int n = std::max(0, lex.NextInt(0));
            mesh.tVerts.resize(static_cast<size_t>(n));
        }
        else if (tok == "*MESH_VERTEX_LIST")
        {
            if (!lex.NextToken(tok) || tok != "{")
            {
                continue;
            }
            while (lex.NextToken(tok) && tok != "}")
            {
                if (tok == "*MESH_VERTEX")
                {
                    const int idx = lex.NextInt(-1);
                    const float x = lex.NextFloat();
                    const float y = lex.NextFloat();
                    const float z = lex.NextFloat();
                    if (idx >= 0)
                    {
                        if (static_cast<size_t>(idx) >= mesh.verts.size())
                        {
                            mesh.verts.resize(static_cast<size_t>(idx) + 1u);
                        }
                        mesh.verts[static_cast<size_t>(idx)] = { { x, y, z } };
                    }
                }
            }
        }
        else if (tok == "*MESH_FACE_LIST")
        {
            if (!lex.NextToken(tok) || tok != "{")
            {
                continue;
            }
            while (lex.NextToken(tok) && tok != "}")
            {
                if (tok == "*MESH_FACE")
                {
                    std::string faceLabel;
                    lex.NextToken(faceLabel); // e.g. "0:"
                    const int fIdx = std::atoi(faceLabel.c_str());
                    lex.NextToken(tok); // "A:"
                    const int a = lex.NextInt(0);
                    lex.NextToken(tok); // "B:"
                    const int b = lex.NextInt(0);
                    lex.NextToken(tok); // "C:"
                    const int c = lex.NextInt(0);
                    lex.SkipRestOfLine();
                    if (fIdx >= 0)
                    {
                        if (static_cast<size_t>(fIdx) >= mesh.faces.size())
                        {
                            mesh.faces.resize(static_cast<size_t>(fIdx) + 1u);
                        }
                        // Preserve native ASE 3DS CCW vertex order (a, b, c) for QuakeRay!
                        mesh.faces[static_cast<size_t>(fIdx)].verts[0] = static_cast<uint32_t>(std::max(0, a));
                        mesh.faces[static_cast<size_t>(fIdx)].verts[1] = static_cast<uint32_t>(std::max(0, b));
                        mesh.faces[static_cast<size_t>(fIdx)].verts[2] = static_cast<uint32_t>(std::max(0, c));
                    }
                }
            }
        }
        else if (tok == "*MESH_TVERTLIST")
        {
            if (!lex.NextToken(tok) || tok != "{")
            {
                continue;
            }
            while (lex.NextToken(tok) && tok != "}")
            {
                if (tok == "*MESH_TVERT")
                {
                    const int idx = lex.NextInt(-1);
                    const float u = lex.NextFloat();
                    const float v = lex.NextFloat();
                    (void)lex.NextFloat(); // w
                    if (idx >= 0)
                    {
                        if (static_cast<size_t>(idx) >= mesh.tVerts.size())
                        {
                            mesh.tVerts.resize(static_cast<size_t>(idx) + 1u);
                        }
                        mesh.tVerts[static_cast<size_t>(idx)] = { u, 1.0f - v };
                    }
                }
            }
        }
        else if (tok == "*MESH_TFACELIST")
        {
            if (!lex.NextToken(tok) || tok != "{")
            {
                continue;
            }
            while (lex.NextToken(tok) && tok != "}")
            {
                if (tok == "*MESH_TFACE")
                {
                    const int fIdx = lex.NextInt(-1);
                    const int a = lex.NextInt(0);
                    const int b = lex.NextInt(0);
                    const int c = lex.NextInt(0);
                    if (fIdx >= 0 && static_cast<size_t>(fIdx) < mesh.faces.size())
                    {
                        mesh.faces[static_cast<size_t>(fIdx)].tVerts[0] = static_cast<uint32_t>(std::max(0, a));
                        mesh.faces[static_cast<size_t>(fIdx)].tVerts[1] = static_cast<uint32_t>(std::max(0, b));
                        mesh.faces[static_cast<size_t>(fIdx)].tVerts[2] = static_cast<uint32_t>(std::max(0, c));
                    }
                }
            }
        }
        else if (tok == "*MESH_NORMALS")
        {
            if (!lex.NextToken(tok) || tok != "{")
            {
                continue;
            }
            int curFace = -1;
            int vertSlot = 0;
            while (lex.NextToken(tok) && tok != "}")
            {
                if (tok == "*MESH_FACENORMAL")
                {
                    curFace = lex.NextInt(-1);
                    const float nx = lex.NextFloat();
                    const float ny = lex.NextFloat();
                    const float nz = lex.NextFloat();
                    vertSlot = 0;
                    if (curFace >= 0 && static_cast<size_t>(curFace) < mesh.faces.size())
                    {
                        float rn[3] = {
                            nx * mesh.transform[0][0] + ny * mesh.transform[1][0] + nz * mesh.transform[2][0],
                            nx * mesh.transform[0][1] + ny * mesh.transform[1][1] + nz * mesh.transform[2][1],
                            nx * mesh.transform[0][2] + ny * mesh.transform[1][2] + nz * mesh.transform[2][2],
                        };
                        Normalize3(rn);
                        std::memcpy(mesh.faces[static_cast<size_t>(curFace)].faceNormal, rn, sizeof(rn));
                        mesh.faces[static_cast<size_t>(curFace)].hasFaceNormal = true;
                    }
                }
                else if (tok == "*MESH_VERTEXNORMAL")
                {
                    const int vIdx = lex.NextInt(-1);
                    const float nx = lex.NextFloat();
                    const float ny = lex.NextFloat();
                    const float nz = lex.NextFloat();
                    if (curFace >= 0 && static_cast<size_t>(curFace) < mesh.faces.size())
                    {
                        AseFaceData &f = mesh.faces[static_cast<size_t>(curFace)];
                        int slot = -1;
                        for (int k = 0; k < 3; ++k)
                        {
                            if (static_cast<int>(f.verts[k]) == vIdx)
                            {
                                slot = k;
                                break;
                            }
                        }
                        if (slot < 0 && vertSlot < 3)
                        {
                            slot = vertSlot;
                        }
                        ++vertSlot;
                        if (slot >= 0 && slot < 3)
                        {
                            float rn[3] = {
                                nx * mesh.transform[0][0] + ny * mesh.transform[1][0] + nz * mesh.transform[2][0],
                                nx * mesh.transform[0][1] + ny * mesh.transform[1][1] + nz * mesh.transform[2][1],
                                nx * mesh.transform[0][2] + ny * mesh.transform[1][2] + nz * mesh.transform[2][2],
                            };
                            Normalize3(rn);
                            std::memcpy(f.vertNormals[slot], rn, sizeof(rn));
                            f.hasVertNormals = true;
                        }
                    }
                }
            }
        }
        else if (tok == "*MESH_CVERTLIST" || tok == "*MESH_CFACELIST" ||
                 tok == "*MESH_MAPPINGCHANNEL")
        {
            lex.SkipBracedBlock();
        }
    }
}

void ParseAseGeomObject(AseLexer &lex, std::vector<AseMeshData> &meshes)
{
    std::string tok;
    if (!lex.NextToken(tok) || tok != "{")
    {
        return;
    }
    AseMeshData mesh;
    bool hasMesh = false;
    int depth = 1;
    while (depth > 0 && lex.NextToken(tok))
    {
        if (tok == "{")
        {
            ++depth;
        }
        else if (tok == "}")
        {
            --depth;
        }
        else if (tok == "*NODE_TM")
        {
            if (!lex.NextToken(tok) || tok != "{")
            {
                continue;
            }
            int tmDepth = 1;
            while (tmDepth > 0 && lex.NextToken(tok))
            {
                if (tok == "{")
                {
                    ++tmDepth;
                }
                else if (tok == "}")
                {
                    --tmDepth;
                }
                else if (tok == "*TM_ROW0")
                {
                    mesh.transform[0][0] = lex.NextFloat(1.0f);
                    mesh.transform[0][1] = lex.NextFloat(0.0f);
                    mesh.transform[0][2] = lex.NextFloat(0.0f);
                }
                else if (tok == "*TM_ROW1")
                {
                    mesh.transform[1][0] = lex.NextFloat(0.0f);
                    mesh.transform[1][1] = lex.NextFloat(1.0f);
                    mesh.transform[1][2] = lex.NextFloat(0.0f);
                }
                else if (tok == "*TM_ROW2")
                {
                    mesh.transform[2][0] = lex.NextFloat(0.0f);
                    mesh.transform[2][1] = lex.NextFloat(0.0f);
                    mesh.transform[2][2] = lex.NextFloat(1.0f);
                }
            }
        }
        else if (tok == "*MESH")
        {
            hasMesh = true;
            ParseAseMesh(lex, mesh);
        }
        else if (tok == "*MATERIAL_REF")
        {
            mesh.materialRef = std::max(0, lex.NextInt(0));
        }
        else if (tok == "*TM_ANIMATION" || tok == "*MESH_ANIMATION")
        {
            lex.SkipBracedBlock();
        }
    }
    if (hasMesh && !mesh.verts.empty() && !mesh.faces.empty())
    {
        meshes.push_back(std::move(mesh));
    }
}

void EmitAseMeshSections(const std::vector<AseMaterialData> &mats, const std::vector<AseMeshData> &meshes,
                         const std::string &modelPath, D3ParsedModel &outModel)
{
    std::unordered_map<std::string, size_t> secByMat;

    for (const AseMeshData &mesh : meshes)
    {
        AseMaterialData mat;
        if (mesh.materialRef >= 0 && static_cast<size_t>(mesh.materialRef) < mats.size())
        {
            mat = mats[static_cast<size_t>(mesh.materialRef)];
        }
        if (mat.materialName.empty())
        {
            mat.materialName = NormalizeD3MaterialName(modelPath);
        }

        auto secIt = secByMat.find(mat.materialName);
        if (secIt == secByMat.end())
        {
            D3ParsedModelSection sec;
            sec.surfaceName = mat.materialName;
            sec.materialName = mat.materialName;
            secByMat[mat.materialName] = outModel.sections.size();
            outModel.sections.push_back(std::move(sec));
            secIt = secByMat.find(mat.materialName);
        }
        D3ParsedModelSection &sec = outModel.sections[secIt->second];

        const float uOffset = -mat.uOffset;
        const float vOffset = mat.vOffset;
        const float uTiling = (mat.uTiling != 0.0f) ? mat.uTiling : 1.0f;
        const float vTiling = (mat.vTiling != 0.0f) ? mat.vTiling : 1.0f;
        const float sinA = std::sin(mat.angle);
        const float cosA = std::cos(mat.angle);

        // Precompute fallback smooth vertex normals if ASE omits *MESH_NORMALS
        std::vector<LwoPoint3> smoothAccum(mesh.verts.size(), { { 0.0f, 0.0f, 0.0f } });
        for (const AseFaceData &f : mesh.faces)
        {
            if (f.verts[0] >= mesh.verts.size() || f.verts[1] >= mesh.verts.size() ||
                f.verts[2] >= mesh.verts.size())
            {
                continue;
            }
            const float *p0 = mesh.verts[f.verts[0]].p;
            const float *p1 = mesh.verts[f.verts[1]].p;
            const float *p2 = mesh.verts[f.verts[2]].p;
            const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
            const float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
            float fn[3]{};
            Cross3(e1, e2, fn);
            for (int k = 0; k < 3; ++k)
            {
                smoothAccum[f.verts[k]].p[0] += fn[0];
                smoothAccum[f.verts[k]].p[1] += fn[1];
                smoothAccum[f.verts[k]].p[2] += fn[2];
            }
        }

        for (const AseFaceData &f : mesh.faces)
        {
            if (f.verts[0] >= mesh.verts.size() || f.verts[1] >= mesh.verts.size() ||
                f.verts[2] >= mesh.verts.size())
            {
                continue;
            }

            uint32_t vOrder[3] = { 0, 1, 2 };
            const float *p0 = mesh.verts[f.verts[0]].p;
            const float *p1 = mesh.verts[f.verts[1]].p;
            const float *p2 = mesh.verts[f.verts[2]].p;
            const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
            const float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
            float geoNormal[3]{};
            Cross3(e1, e2, geoNormal);
            if (f.hasFaceNormal && Dot3(geoNormal, f.faceNormal) < -1e-4f)
            {
                std::swap(vOrder[1], vOrder[2]);
            }

            const uint32_t baseVertex = static_cast<uint32_t>(sec.vertices.size());
            for (int c = 0; c < 3; ++c)
            {
                const uint32_t srcSlot = vOrder[c];
                const uint32_t vIdx = f.verts[srcSlot];
                float n[3]{};
                if (f.hasVertNormals)
                {
                    std::memcpy(n, f.vertNormals[srcSlot], sizeof(n));
                }
                else
                {
                    std::memcpy(n, smoothAccum[vIdx].p, sizeof(n));
                }
                Normalize3(n);

                float u = 0.0f, v = 0.0f;
                if (!mesh.tVerts.empty())
                {
                    const uint32_t tIdx = f.tVerts[srcSlot];
                    if (tIdx < mesh.tVerts.size())
                    {
                        const float tu = mesh.tVerts[tIdx].u * uTiling + uOffset;
                        const float tv = mesh.tVerts[tIdx].v * vTiling + vOffset;
                        u = tu * cosA + tv * sinA;
                        v = -tu * sinA + tv * cosA;
                    }
                }
                sec.vertices.push_back(MakeModelVertex(mesh.verts[vIdx].p, n, u, v));
                sec.indices.push_back(baseVertex + static_cast<uint32_t>(c));
            }
        }
    }
}

void AppendTwoSidedBackfaces(std::vector<QrVertex> &verts, std::vector<uint32_t> &indices)
{
    const size_t origVertCount = verts.size();
    const size_t origIdxCount = indices.size();
    verts.reserve(origVertCount * 2u);
    indices.reserve(origIdxCount * 2u);

    for (size_t i = 0; i < origVertCount; ++i)
    {
        QrVertex back = verts[i];
        back.normal[0] = -back.normal[0];
        back.normal[1] = -back.normal[1];
        back.normal[2] = -back.normal[2];
        verts.push_back(back);
    }
    for (size_t i = 0; i + 2 < origIdxCount; i += 3)
    {
        indices.push_back(static_cast<uint32_t>(origVertCount) + indices[i + 0]);
        indices.push_back(static_cast<uint32_t>(origVertCount) + indices[i + 2]);
        indices.push_back(static_cast<uint32_t>(origVertCount) + indices[i + 1]);
    }
}

bool ExpectToken(AseLexer &lex, const char *expected)
{
    std::string tok;
    return lex.NextToken(tok) && tok == expected;
}

void ComputeMd5BindMat(const float pos[3], const float qxyz[3], D3Md5Joint &outJoint)
{
    const float qx = qxyz[0];
    const float qy = qxyz[1];
    const float qz = qxyz[2];
    const float ww = 1.0f - (qx * qx + qy * qy + qz * qz);
    const float qw = (ww > 0.0f) ? std::sqrt(ww) : 0.0f;

    outJoint.pos[0] = pos[0];
    outJoint.pos[1] = pos[1];
    outJoint.pos[2] = pos[2];
    outJoint.quat[0] = -qx;
    outJoint.quat[1] = -qy;
    outJoint.quat[2] = -qz;
    outJoint.quat[3] = qw;

    const float x2 = qx + qx;
    const float y2 = qy + qy;
    const float z2 = qz + qz;
    const float xx = qx * x2;
    const float xy = qx * y2;
    const float xz = qx * z2;
    const float yy = qy * y2;
    const float yz = qy * z2;
    const float zz = qz * z2;
    const float wx = qw * x2;
    const float wy = qw * y2;
    const float wz = qw * z2;

    // Matches idJointMat::SetRotation(q.ToMat3()) + idJointMat::SetTranslation(t).
    outJoint.bindMat12[0] = 1.0f - (yy + zz);
    outJoint.bindMat12[1] = xy + wz;
    outJoint.bindMat12[2] = xz - wy;
    outJoint.bindMat12[3] = pos[0];
    outJoint.bindMat12[4] = xy - wz;
    outJoint.bindMat12[5] = 1.0f - (xx + zz);
    outJoint.bindMat12[6] = yz + wx;
    outJoint.bindMat12[7] = pos[1];
    outJoint.bindMat12[8] = xz + wy;
    outJoint.bindMat12[9] = yz - wx;
    outJoint.bindMat12[10] = 1.0f - (xx + yy);
    outJoint.bindMat12[11] = pos[2];
}

bool ParseMd5JointsBlock(AseLexer &lex, int expectedJoints, std::vector<D3Md5Joint> &outJoints)
{
    if (!ExpectToken(lex, "{"))
    {
        return false;
    }
    outJoints.clear();
    if (expectedJoints > 0)
    {
        outJoints.reserve(static_cast<size_t>(expectedJoints));
    }

    std::string tok;
    while (lex.NextToken(tok))
    {
        if (tok == "}")
        {
            return true;
        }
        D3Md5Joint joint;
        joint.name = tok;
        joint.parent = lex.NextInt(-1);

        float pos[3]{};
        if (!ExpectToken(lex, "("))
        {
            return false;
        }
        pos[0] = lex.NextFloat(0.0f);
        pos[1] = lex.NextFloat(0.0f);
        pos[2] = lex.NextFloat(0.0f);
        if (!ExpectToken(lex, ")"))
        {
            return false;
        }

        float qxyz[3]{};
        if (!ExpectToken(lex, "("))
        {
            return false;
        }
        qxyz[0] = lex.NextFloat(0.0f);
        qxyz[1] = lex.NextFloat(0.0f);
        qxyz[2] = lex.NextFloat(0.0f);
        if (!ExpectToken(lex, ")"))
        {
            return false;
        }

        ComputeMd5BindMat(pos, qxyz, joint);
        outJoints.push_back(std::move(joint));
    }
    return false;
}

bool ParseMd5MeshBlock(AseLexer &lex, D3Md5Mesh &outMesh)
{
    if (!ExpectToken(lex, "{"))
    {
        return false;
    }
    std::string tok;
    while (lex.NextToken(tok))
    {
        if (tok == "}")
        {
            return true;
        }
        if (tok == "shader")
        {
            std::string shaderRaw;
            if (lex.NextToken(shaderRaw))
            {
                outMesh.shader = NormalizeD3MaterialName(shaderRaw);
            }
        }
        else if (tok == "numverts")
        {
            const int n = std::max(0, lex.NextInt(0));
            outMesh.verts.reserve(static_cast<size_t>(n));
        }
        else if (tok == "vert")
        {
            const int vIdx = lex.NextInt(-1);
            if (!ExpectToken(lex, "("))
            {
                return false;
            }
            const float u = lex.NextFloat(0.0f);
            const float v = lex.NextFloat(0.0f);
            if (!ExpectToken(lex, ")"))
            {
                return false;
            }
            const int firstW = std::max(0, lex.NextInt(0));
            const int numW = std::max(0, lex.NextInt(0));
            if (vIdx >= 0 && vIdx < (1 << 20))
            {
                const size_t idx = static_cast<size_t>(vIdx);
                if (idx >= outMesh.verts.size())
                {
                    outMesh.verts.resize(idx + 1u);
                }
                D3Md5Vert &vert = outMesh.verts[idx];
                vert.uv[0] = u;
                vert.uv[1] = v;
                vert.firstWeight = static_cast<uint32_t>(firstW);
                vert.numWeights = static_cast<uint32_t>(numW);
            }
        }
        else if (tok == "numtris")
        {
            const int n = std::max(0, lex.NextInt(0));
            outMesh.indices.reserve(static_cast<size_t>(n) * 3u);
        }
        else if (tok == "tri")
        {
            (void)lex.NextInt(0);
            const int a = lex.NextInt(-1);
            const int b = lex.NextInt(-1);
            const int c = lex.NextInt(-1);
            if (a >= 0 && b >= 0 && c >= 0)
            {
                // Reverse Doom 3 CW triangles to QuakeRay CCW winding.
                outMesh.indices.push_back(static_cast<uint32_t>(a));
                outMesh.indices.push_back(static_cast<uint32_t>(c));
                outMesh.indices.push_back(static_cast<uint32_t>(b));
            }
        }
        else if (tok == "numweights")
        {
            const int n = std::max(0, lex.NextInt(0));
            outMesh.weights.reserve(static_cast<size_t>(n));
        }
        else if (tok == "weight")
        {
            const int wIdx = lex.NextInt(-1);
            const int j = std::max(0, lex.NextInt(0));
            const float bias = lex.NextFloat(0.0f);
            if (!ExpectToken(lex, "("))
            {
                return false;
            }
            const float wx = lex.NextFloat(0.0f);
            const float wy = lex.NextFloat(0.0f);
            const float wz = lex.NextFloat(0.0f);
            if (!ExpectToken(lex, ")"))
            {
                return false;
            }
            if (wIdx >= 0 && wIdx < (1 << 22))
            {
                const size_t idx = static_cast<size_t>(wIdx);
                if (idx >= outMesh.weights.size())
                {
                    outMesh.weights.resize(idx + 1u);
                }
                D3Md5Weight &wt = outMesh.weights[idx];
                wt.joint = static_cast<uint32_t>(j);
                wt.bias = bias;
                wt.pos[0] = wx;
                wt.pos[1] = wy;
                wt.pos[2] = wz;
            }
        }
        else if (tok == "{")
        {
            int depth = 1;
            std::string skip;
            while (depth > 0 && lex.NextToken(skip))
            {
                if (skip == "{")
                {
                    ++depth;
                }
                else if (skip == "}")
                {
                    --depth;
                }
            }
        }
    }
    return false;
}

void FinalizeMd5MeshSection(const std::vector<D3Md5Joint> &joints, size_t meshIndex,
                            D3Md5Mesh &mesh, D3ParsedModel &outModel)
{
    const size_t nVerts = mesh.verts.size();
    const size_t nWeights = mesh.weights.size();
    const size_t nJoints = joints.size();
    if (nVerts == 0u || mesh.indices.size() < 3u)
    {
        return;
    }

    for (D3Md5Vert &v : mesh.verts)
    {
        float p[3] = { 0.0f, 0.0f, 0.0f };
        for (uint32_t w = 0; w < v.numWeights; ++w)
        {
            const size_t wIdx = static_cast<size_t>(v.firstWeight) + static_cast<size_t>(w);
            if (wIdx >= nWeights)
            {
                break;
            }
            const D3Md5Weight &wt = mesh.weights[wIdx];
            if (wt.joint >= nJoints)
            {
                continue;
            }
            const float *m = joints[wt.joint].bindMat12;
            const float lx = m[0] * wt.pos[0] + m[1] * wt.pos[1] + m[2] * wt.pos[2] + m[3];
            const float ly = m[4] * wt.pos[0] + m[5] * wt.pos[1] + m[6] * wt.pos[2] + m[7];
            const float lz = m[8] * wt.pos[0] + m[9] * wt.pos[1] + m[10] * wt.pos[2] + m[11];
            p[0] += lx * wt.bias;
            p[1] += ly * wt.bias;
            p[2] += lz * wt.bias;
        }
        v.bindPos[0] = p[0];
        v.bindPos[1] = p[1];
        v.bindPos[2] = p[2];
    }

    std::vector<uint32_t> cleanIndices;
    cleanIndices.reserve(mesh.indices.size());
    std::vector<LwoPoint3> normals(nVerts, LwoPoint3{ { 0.0f, 0.0f, 0.0f } });

    for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3)
    {
        const uint32_t i0 = mesh.indices[i + 0];
        const uint32_t i1 = mesh.indices[i + 1];
        const uint32_t i2 = mesh.indices[i + 2];
        if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts)
        {
            continue;
        }
        cleanIndices.push_back(i0);
        cleanIndices.push_back(i1);
        cleanIndices.push_back(i2);

        const float *p0 = mesh.verts[i0].bindPos;
        const float *p1 = mesh.verts[i1].bindPos;
        const float *p2 = mesh.verts[i2].bindPos;
        const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
        const float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
        float fn[3]{};
        Cross3(e1, e2, fn);
        for (uint32_t k : { i0, i1, i2 })
        {
            normals[k].p[0] += fn[0];
            normals[k].p[1] += fn[1];
            normals[k].p[2] += fn[2];
        }
    }
    mesh.indices.swap(cleanIndices);
    if (mesh.indices.size() < 3u)
    {
        return;
    }

    D3ParsedModelSection sec;
    sec.surfaceName = "md5_mesh_" + std::to_string(meshIndex);
    sec.materialName = mesh.shader;
    sec.vertices.reserve(nVerts);
    for (size_t v = 0; v < nVerts; ++v)
    {
        float n[3] = { normals[v].p[0], normals[v].p[1], normals[v].p[2] };
        Normalize3(n);
        sec.vertices.push_back(MakeModelVertex(mesh.verts[v].bindPos, n,
                                               mesh.verts[v].uv[0], mesh.verts[v].uv[1]));
    }
    sec.indices = mesh.indices;
    outModel.sections.push_back(std::move(sec));
}

} // namespace

bool LoadD3LwoMemory(const uint8_t *data, size_t size, const std::string &path,
                     D3ParsedModel &outModel, std::string &outError)
{
    outModel = D3ParsedModel{};
    outModel.path = path;

    if (!data || size < 12)
    {
        outError = "LWO file too small";
        return false;
    }
    const uint32_t formTag = ReadBe32(data);
    const uint32_t formType = ReadBe32(data + 8);
    if (formTag != MakeTag('F', 'O', 'R', 'M') ||
        (formType != MakeTag('L', 'W', 'O', '2') && formType != MakeTag('L', 'W', 'O', 'B')))
    {
        outError = "Not an LWO2/LWOB IFF file";
        return false;
    }

    const bool isLwob = (formType == MakeTag('L', 'W', 'O', 'B'));
    const uint32_t declaredEnd = ReadBe32(data + 4) + 8u;
    const size_t streamEnd = std::min<size_t>(size, declaredEnd);

    std::vector<std::string> tags;
    std::vector<LwoPoint3> points;
    std::vector<LwoPolygon> polys;
    std::unordered_map<uint32_t, LwoUv2> vmapUvs;
    std::unordered_map<uint64_t, LwoUv2> vmadUvs;
    std::unordered_map<std::string, LwoSurfInfo> surfInfo;

    // Layer 0 only, matching ConvertLWOToModelSurfaces
    int layerIndex = 0;
    bool skipCurrentLayerGeom = false;
    size_t pos = 12;

    while (pos + 8 <= streamEnd)
    {
        const uint32_t ckTag = ReadBe32(data + pos);
        const uint32_t ckLen = ReadBe32(data + pos + 4);
        pos += 8;
        const size_t ckEnd = std::min(streamEnd, pos + ckLen);

        if (ckTag == MakeTag('L', 'A', 'Y', 'R'))
        {
            if (layerIndex > 0 && !polys.empty())
            {
                skipCurrentLayerGeom = true;
            }
            ++layerIndex;
        }
        else if (ckTag == MakeTag('T', 'A', 'G', 'S') || ckTag == MakeTag('S', 'R', 'F', 'S'))
        {
            size_t p = pos;
            while (p < ckEnd)
            {
                tags.push_back(ReadEvenPaddedCString(data, ckEnd, p));
            }
        }
        else if (ckTag == MakeTag('S', 'U', 'R', 'F') && !isLwob)
        {
            ParseLwo2SurfaceChunk(data, pos, ckEnd, surfInfo);
        }
        else if (ckTag == MakeTag('P', 'N', 'T', 'S') && !skipCurrentLayerGeom)
        {
            for (size_t p = pos; p + 12 <= ckEnd; p += 12)
            {
                // Doom 3 swizzle: (x, y, z) -> (x, z, y)
                const float x = ReadBeFloat(data + p + 0);
                const float y = ReadBeFloat(data + p + 8);
                const float z = ReadBeFloat(data + p + 4);
                points.push_back({ { x, y, z } });
            }
        }
        else if (ckTag == MakeTag('V', 'M', 'A', 'P') && !skipCurrentLayerGeom && !isLwob)
        {
            if (pos + 6 <= ckEnd)
            {
                const uint32_t vmType = ReadBe32(data + pos);
                const uint16_t dim = ReadBe16(data + pos + 4);
                size_t p = pos + 6;
                (void)ReadEvenPaddedCString(data, ckEnd, p);
                if (vmType == MakeTag('T', 'X', 'U', 'V') && dim >= 2)
                {
                    while (p < ckEnd)
                    {
                        uint32_t pt = 0;
                        if (!ReadVx(data, ckEnd, p, pt) || p + size_t(dim) * 4u > ckEnd)
                        {
                            break;
                        }
                        const float u = ReadBeFloat(data + p + 0);
                        const float v = ReadBeFloat(data + p + 4);
                        vmapUvs[pt] = { u, 1.0f - v };
                        p += size_t(dim) * 4u;
                    }
                }
            }
        }
        else if (ckTag == MakeTag('V', 'M', 'A', 'D') && !skipCurrentLayerGeom && !isLwob)
        {
            if (pos + 6 <= ckEnd)
            {
                const uint32_t vmType = ReadBe32(data + pos);
                const uint16_t dim = ReadBe16(data + pos + 4);
                size_t p = pos + 6;
                (void)ReadEvenPaddedCString(data, ckEnd, p);
                if (vmType == MakeTag('T', 'X', 'U', 'V') && dim >= 2)
                {
                    while (p < ckEnd)
                    {
                        uint32_t pt = 0, polyIdx = 0;
                        if (!ReadVx(data, ckEnd, p, pt) || !ReadVx(data, ckEnd, p, polyIdx) ||
                            p + size_t(dim) * 4u > ckEnd)
                        {
                            break;
                        }
                        const float u = ReadBeFloat(data + p + 0);
                        const float v = ReadBeFloat(data + p + 4);
                        vmadUvs[MakePolyVertKey(polyIdx, pt)] = { u, 1.0f - v };
                        p += size_t(dim) * 4u;
                    }
                }
            }
        }
        else if (ckTag == MakeTag('P', 'O', 'L', 'S') && !skipCurrentLayerGeom)
        {
            if (isLwob)
            {
                size_t p = pos;
                while (p + 2 <= ckEnd)
                {
                    const uint16_t nVerts = ReadBe16(data + p);
                    p += 2;
                    if (p + size_t(nVerts) * 2u + 2u > ckEnd)
                    {
                        break;
                    }
                    LwoPolygon poly;
                    poly.verts.resize(nVerts);
                    for (uint16_t k = 0; k < nVerts; ++k)
                    {
                        poly.verts[k] = ReadBe16(data + p);
                        p += 2;
                    }
                    const int16_t surfIdx = static_cast<int16_t>(ReadBe16(data + p));
                    p += 2;
                    poly.surfTag = (surfIdx > 0) ? static_cast<uint16_t>(surfIdx - 1) : 0u;
                    polys.push_back(std::move(poly));
                    if (surfIdx < 0 && p + 2 <= ckEnd)
                    {
                        const uint16_t detailCount = ReadBe16(data + p);
                        p += 2 + size_t(detailCount) * 2u; // skip LWOB detail polygons
                    }
                }
            }
            else if (pos + 4 <= ckEnd)
            {
                const uint32_t polyType = ReadBe32(data + pos);
                if (polyType == MakeTag('F', 'A', 'C', 'E'))
                {
                    size_t p = pos + 4;
                    while (p + 2 <= ckEnd)
                    {
                        const uint16_t nAndFlags = ReadBe16(data + p);
                        p += 2;
                        const uint16_t nVerts = nAndFlags & 0x03FFu;
                        LwoPolygon poly;
                        poly.verts.reserve(nVerts);
                        bool ok = true;
                        for (uint16_t k = 0; k < nVerts; ++k)
                        {
                            uint32_t vIdx = 0;
                            if (!ReadVx(data, ckEnd, p, vIdx))
                            {
                                ok = false;
                                break;
                            }
                            poly.verts.push_back(vIdx);
                        }
                        if (!ok)
                        {
                            break;
                        }
                        polys.push_back(std::move(poly));
                    }
                }
            }
        }
        else if (ckTag == MakeTag('P', 'T', 'A', 'G') && !skipCurrentLayerGeom && !isLwob)
        {
            if (pos + 4 <= ckEnd && ReadBe32(data + pos) == MakeTag('S', 'U', 'R', 'F'))
            {
                size_t p = pos + 4;
                while (p < ckEnd)
                {
                    uint32_t polyIdx = 0;
                    if (!ReadVx(data, ckEnd, p, polyIdx) || p + 2 > ckEnd)
                    {
                        break;
                    }
                    const uint16_t tagIdx = ReadBe16(data + p);
                    p += 2;
                    if (polyIdx < polys.size())
                    {
                        polys[polyIdx].surfTag = tagIdx;
                    }
                }
            }
        }

        pos = ckEnd + (ckLen & 1u);
    }

    if (points.empty() || polys.empty())
    {
        outError = "LWO contains no geometry: " + path;
        return false;
    }

    FinalizeSmoothNormalsAndEmitLwo(points, polys, tags, vmapUvs, vmadUvs, surfInfo, path, outModel);
    ComputeModelBounds(outModel);
    return !outModel.sections.empty();
}

bool LoadD3AseMemory(const char *data, size_t size, const std::string &path,
                     D3ParsedModel &outModel, std::string &outError)
{
    outModel = D3ParsedModel{};
    outModel.path = path;

    if (!data || size == 0)
    {
        outError = "ASE buffer is empty";
        return false;
    }

    AseLexer lex(data, size);
    std::string tok;
    if (!lex.NextToken(tok) || tok != "*3DSMAX_ASCIIEXPORT")
    {
        outError = "Not an ASE file";
        return false;
    }

    std::vector<AseMaterialData> mats;
    std::vector<AseMeshData> meshes;
    while (lex.NextToken(tok))
    {
        if (tok == "*MATERIAL_LIST")
        {
            ParseAseMaterialList(lex, mats);
        }
        else if (tok == "*GEOMOBJECT")
        {
            ParseAseGeomObject(lex, meshes);
        }
        else if (tok == "*SCENE" || tok == "*CAMERAOBJECT" || tok == "*LIGHTOBJECT" ||
                 tok == "*HELPEROBJECT" || tok == "*GROUP")
        {
            lex.SkipBracedBlock();
        }
    }

    if (meshes.empty())
    {
        outError = "ASE contains no geometry: " + path;
        return false;
    }

    EmitAseMeshSections(mats, meshes, path, outModel);
    ComputeModelBounds(outModel);
    return !outModel.sections.empty();
}

bool LoadD3Md5MeshMemory(const char *data, size_t size, const std::string &path,
                         D3ParsedModel &outModel, D3ParsedMd5Rig *outRig,
                         std::string &outError)
{
    outModel = D3ParsedModel{};
    outModel.path = path;
    if (outRig)
    {
        *outRig = D3ParsedMd5Rig{};
        outRig->path = path;
    }

    if (!data || size == 0)
    {
        outError = "MD5Mesh buffer is empty";
        return false;
    }

    AseLexer lex(data, size, true);
    std::string tok;
    if (!lex.NextToken(tok) || tok != "MD5Version")
    {
        outError = "Not a Doom 3 .md5mesh file";
        return false;
    }
    const int version = lex.NextInt(0);
    if (version != 10)
    {
        outError = "Unsupported MD5Version: " + std::to_string(version);
        return false;
    }

    int expectedJoints = 0;
    std::vector<D3Md5Joint> joints;
    std::vector<D3Md5Mesh> meshes;

    while (lex.NextToken(tok))
    {
        if (tok == "commandline")
        {
            std::string dummy;
            lex.NextToken(dummy);
        }
        else if (tok == "numJoints")
        {
            expectedJoints = std::max(0, lex.NextInt(0));
        }
        else if (tok == "numMeshes")
        {
            const int mCount = std::max(0, lex.NextInt(0));
            meshes.reserve(static_cast<size_t>(mCount));
        }
        else if (tok == "joints")
        {
            if (!ParseMd5JointsBlock(lex, expectedJoints, joints))
            {
                outError = "Failed parsing joints block in " + path;
                return false;
            }
        }
        else if (tok == "mesh")
        {
            D3Md5Mesh mesh;
            if (!ParseMd5MeshBlock(lex, mesh))
            {
                outError = "Failed parsing mesh block in " + path;
                return false;
            }
            meshes.push_back(std::move(mesh));
        }
    }

    if (joints.empty() || meshes.empty())
    {
        outError = "MD5Mesh contains no joints or meshes: " + path;
        return false;
    }

    for (size_t i = 0; i < meshes.size(); ++i)
    {
        FinalizeMd5MeshSection(joints, i, meshes[i], outModel);
    }
    ComputeModelBounds(outModel);

    if (outModel.sections.empty())
    {
        outError = "MD5Mesh has no valid sections: " + path;
        return false;
    }

    if (outRig)
    {
        outRig->joints = std::move(joints);
        outRig->meshes = std::move(meshes);
    }
    return true;
}

namespace
{

qr_rig_t *BuildD3Md5QrRigInternal(const D3ParsedMd5Rig &md5, const float *poseMats12,
                                  uint32_t poseNumJoints, bool secondPose)
{
    if (md5.joints.empty() || md5.joints.size() > QR_MAX_RIG_BONES ||
        md5.meshes.empty() || md5.meshes.size() > 256u)
    {
        return nullptr;
    }

    const size_t numJoints = md5.joints.size();
    std::vector<std::string> canonNames(numJoints);
    std::vector<qr_md5_joint_in_t> jointsIn(numJoints);
    std::vector<float> poses((secondPose ? 2u : 1u) * numJoints * 12u, 0.0f);
    for (size_t j = 0; j < numJoints; ++j)
    {
        canonNames[j] = QrayCanonicalizeD3BoneName(md5.joints[j].name.c_str());
        jointsIn[j].name = canonNames[j].c_str();
        jointsIn[j].parent = md5.joints[j].parent;
        jointsIn[j].bind_mat12 = md5.joints[j].bindMat12;
        std::memcpy(&poses[j * 12u], md5.joints[j].bindMat12, sizeof(float) * 12u);
        if (secondPose)
        {
            if (poseMats12 && poseNumJoints == numJoints)
            {
                std::memcpy(&poses[(size_t)numJoints * 12u + j * 12u],
                            poseMats12 + j * 12u, sizeof(float) * 12u);
            }
            else
            {
                std::memcpy(&poses[(size_t)numJoints * 12u + j * 12u],
                            md5.joints[j].bindMat12, sizeof(float) * 12u);
            }
        }
    }

    std::vector<std::vector<qr_md5_vert_in_t>> meshVerts;
    std::vector<std::vector<qr_md5_weight_in_t>> meshWeights;
    std::vector<qr_md5_surf_in_t> surfsIn;
    meshVerts.reserve(md5.meshes.size());
    meshWeights.reserve(md5.meshes.size());
    surfsIn.reserve(md5.meshes.size());

    uint32_t runningVerts = 0;
    for (const D3Md5Mesh &m : md5.meshes)
    {
        if (m.verts.empty() || m.indices.size() < 3u || m.weights.empty())
        {
            continue;
        }
        std::vector<qr_md5_vert_in_t> vertsIn(m.verts.size());
        for (size_t v = 0; v < m.verts.size(); ++v)
        {
            vertsIn[v].first_weight = m.verts[v].firstWeight;
            vertsIn[v].num_weights = m.verts[v].numWeights;
            vertsIn[v].bind_pos[0] = m.verts[v].bindPos[0];
            vertsIn[v].bind_pos[1] = m.verts[v].bindPos[1];
            vertsIn[v].bind_pos[2] = m.verts[v].bindPos[2];
        }
        std::vector<qr_md5_weight_in_t> weightsIn(m.weights.size());
        for (size_t w = 0; w < m.weights.size(); ++w)
        {
            weightsIn[w].joint = m.weights[w].joint;
            weightsIn[w].bias = m.weights[w].bias;
        }

        meshVerts.push_back(std::move(vertsIn));
        meshWeights.push_back(std::move(weightsIn));

        qr_md5_surf_in_t surf{};
        surf.first_vert = runningVerts;
        surf.num_verts = static_cast<uint32_t>(meshVerts.back().size());
        surf.num_indices = static_cast<uint32_t>(m.indices.size());
        surf.local_indices = m.indices.data();
        surf.verts = meshVerts.back().data();
        surf.num_weights = static_cast<uint32_t>(meshWeights.back().size());
        surf.weights = meshWeights.back().data();
        surfsIn.push_back(surf);

        runningVerts += surf.num_verts;
    }

    if (surfsIn.empty() || runningVerts == 0u)
    {
        return nullptr;
    }

    const char *poseNames[2] = { "bind", "current" };
    qr_md5_build_desc_t desc{};
    desc.num_joints = static_cast<uint32_t>(jointsIn.size());
    desc.joints = jointsIn.data();
    desc.num_surfaces = static_cast<uint32_t>(surfsIn.size());
    desc.surfaces = surfsIn.data();
    desc.num_vbo_verts = runningVerts;
    desc.num_poses = secondPose ? 2u : 1u;
    desc.pose_mats12 = poses.data();
    desc.pose_names = poseNames;

    qr_rig_t *rig = QR_Rig_BuildFromMD5(&desc);
    if (rig)
    {
        QR_Rig_ApplyDefaultPartRules(rig);
        const uint32_t restoreCount = std::min<uint32_t>(rig->num_bones, static_cast<uint32_t>(numJoints));
        for (uint32_t j = 0u; j < restoreCount; ++j)
        {
            std::strncpy(rig->bones[j].name, md5.joints[j].name.c_str(), sizeof(rig->bones[j].name) - 1u);
            rig->bones[j].name[sizeof(rig->bones[j].name) - 1u] = '\0';
        }
    }
    return rig;
}

} // namespace

qr_rig_t *BuildD3Md5QrRig(const D3ParsedMd5Rig &md5)
{
    return BuildD3Md5QrRigInternal(md5, nullptr, 0u, false);
}

qr_rig_t *BuildD3Md5QrRigPosed(const D3ParsedMd5Rig &md5, const float *poseMats12, uint32_t poseNumJoints)
{
    return BuildD3Md5QrRigInternal(md5, poseMats12, poseNumJoints, true);
}

bool LoadD3ModelMemory(const std::vector<uint8_t> &bytes, const std::string &path,
                       D3ParsedModel &outModel, std::string &outError)
{
    if (EndsWithInsensitive(path, ".lwo"))
    {
        return LoadD3LwoMemory(bytes.data(), bytes.size(), path, outModel, outError);
    }
    if (EndsWithInsensitive(path, ".ase"))
    {
        return LoadD3AseMemory(reinterpret_cast<const char *>(bytes.data()), bytes.size(), path,
                               outModel, outError);
    }
    if (EndsWithInsensitive(path, ".md5mesh"))
    {
        return LoadD3Md5MeshMemory(reinterpret_cast<const char *>(bytes.data()), bytes.size(),
                                   path, outModel, nullptr, outError);
    }
    outError = "Unsupported Doom 3 static model extension: " + path;
    return false;
}

bool LoadD3ModelFromAssets(const EditorAssetSource *assets, const std::string &modelPath,
                           D3ParsedModel &outModel, std::string &outError)
{
    if (!assets)
    {
        outError = "Missing asset source";
        return false;
    }
    const std::string norm = NormalizeEditorAssetPath(modelPath);
    std::vector<uint8_t> bytes;
    if (!assets->ReadFile(norm, bytes) || bytes.empty())
    {
        outError = "Unable to read Doom 3 model: " + norm;
        return false;
    }
    return LoadD3ModelMemory(bytes, norm, outModel, outError);
}

bool LoadD3Md5RigFromAssets(const EditorAssetSource *assets, const std::string &modelPath,
                            D3ParsedMd5Rig &outRig, std::string &outError)
{
    if (!assets)
    {
        outError = "Missing asset source";
        return false;
    }
    const std::string norm = NormalizeEditorAssetPath(modelPath);
    std::vector<uint8_t> bytes;
    if (!assets->ReadFile(norm, bytes) || bytes.empty())
    {
        outError = "Unable to read Doom 3 model: " + norm;
        return false;
    }
    D3ParsedModel parsed;
    if (!LoadD3Md5MeshMemory(reinterpret_cast<const char *>(bytes.data()), bytes.size(),
                             norm, parsed, &outRig, outError))
    {
        return false;
    }
    return !outRig.joints.empty() && !outRig.meshes.empty();
}

bool CanLoadD3PreviewModel(const std::string &modelPath, const EditorAssetSource &assets)
{
    const std::string norm = NormalizeEditorAssetPath(modelPath);
    if (!EndsWithInsensitive(norm, ".lwo") && !EndsWithInsensitive(norm, ".ase") &&
        !EndsWithInsensitive(norm, ".md5mesh"))
    {
        return false;
    }
    return assets.Exists(norm);
}

namespace
{

void MulJointMat12(const float parent[12], const float child[12], float out[12])
{
    for (int r = 0; r < 3; ++r)
    {
        for (int c = 0; c < 3; ++c)
        {
            out[r * 4 + c] = parent[r * 4 + 0] * child[0 * 4 + c] +
                             parent[r * 4 + 1] * child[1 * 4 + c] +
                             parent[r * 4 + 2] * child[2 * 4 + c];
        }
        out[r * 4 + 3] = parent[r * 4 + 0] * child[0 * 4 + 3] +
                         parent[r * 4 + 1] * child[1 * 4 + 3] +
                         parent[r * 4 + 2] * child[2 * 4 + 3] +
                         parent[r * 4 + 3];
    }
}

void CopyJointPoseFromMd5Joints(const std::vector<D3Md5Joint> &joints,
                                std::vector<EditorPreviewModelJointPose> &outPoses)
{
    outPoses.clear();
    outPoses.reserve(joints.size());
    for (const D3Md5Joint &j : joints)
    {
        EditorPreviewModelJointPose jp;
        jp.name = j.name;
        jp.origin[0] = j.bindMat12[3];
        jp.origin[1] = j.bindMat12[7];
        jp.origin[2] = j.bindMat12[11];
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c)
            {
                jp.rotation[r][c] = j.bindMat12[r * 4 + c];
            }
        }
        outPoses.push_back(std::move(jp));
    }
}

bool ParseMd5HierarchyBlock(AseLexer &lex, std::vector<D3Md5AnimJoint> &outHierarchy)
{
    if (!ExpectToken(lex, "{"))
    {
        return false;
    }
    outHierarchy.clear();
    std::string tok;
    while (lex.NextToken(tok))
    {
        if (tok == "}")
        {
            return true;
        }
        D3Md5AnimJoint j;
        j.name = tok;
        j.parent = lex.NextInt(-1);
        j.flags = static_cast<uint32_t>(std::max(0, lex.NextInt(0)));
        j.startIndex = static_cast<uint32_t>(std::max(0, lex.NextInt(0)));
        outHierarchy.push_back(std::move(j));
    }
    return false;
}

bool ParseMd5BaseframeBlock(AseLexer &lex, std::vector<D3Md5AnimJoint> &hierarchy)
{
    if (!ExpectToken(lex, "{"))
    {
        return false;
    }
    size_t idx = 0u;
    std::string tok;
    while (lex.NextToken(tok))
    {
        if (tok == "}")
        {
            return true;
        }
        if (tok != "(")
        {
            continue;
        }
        const float tx = lex.NextFloat(0.0f);
        const float ty = lex.NextFloat(0.0f);
        const float tz = lex.NextFloat(0.0f);
        if (!ExpectToken(lex, ")") || !ExpectToken(lex, "("))
        {
            return false;
        }
        const float qx = lex.NextFloat(0.0f);
        const float qy = lex.NextFloat(0.0f);
        const float qz = lex.NextFloat(0.0f);
        if (!ExpectToken(lex, ")"))
        {
            return false;
        }
        if (idx < hierarchy.size())
        {
            hierarchy[idx].basePos[0] = tx;
            hierarchy[idx].basePos[1] = ty;
            hierarchy[idx].basePos[2] = tz;
            hierarchy[idx].baseQuat[0] = qx;
            hierarchy[idx].baseQuat[1] = qy;
            hierarchy[idx].baseQuat[2] = qz;
        }
        ++idx;
    }
    return false;
}

bool SkipMd5AnimBlock(AseLexer &lex)
{
    if (!ExpectToken(lex, "{"))
    {
        return false;
    }
    int depth = 1;
    std::string tok;
    while (depth > 0 && lex.NextToken(tok))
    {
        if (tok == "{")
        {
            ++depth;
        }
        else if (tok == "}")
        {
            --depth;
        }
    }
    return depth == 0;
}

void EvaluateMd5AnimFrame(const D3Md5Anim &anim, size_t frameIdx,
                          std::vector<D3Md5Joint> &outJoints)
{
    const size_t n = anim.hierarchy.size();
    outJoints.resize(n);
    const std::vector<float> &comp = anim.frames[frameIdx];
    for (size_t i = 0u; i < n; ++i)
    {
        const D3Md5AnimJoint &hj = anim.hierarchy[i];
        float pos[3] = { hj.basePos[0], hj.basePos[1], hj.basePos[2] };
        float qxyz[3] = { hj.baseQuat[0], hj.baseQuat[1], hj.baseQuat[2] };
        size_t offset = hj.startIndex;
        if ((hj.flags & 1u) != 0u && offset < comp.size()) { pos[0] = comp[offset++]; }
        if ((hj.flags & 2u) != 0u && offset < comp.size()) { pos[1] = comp[offset++]; }
        if ((hj.flags & 4u) != 0u && offset < comp.size()) { pos[2] = comp[offset++]; }
        if ((hj.flags & 8u) != 0u && offset < comp.size()) { qxyz[0] = comp[offset++]; }
        if ((hj.flags & 16u) != 0u && offset < comp.size()) { qxyz[1] = comp[offset++]; }
        if ((hj.flags & 32u) != 0u && offset < comp.size()) { qxyz[2] = comp[offset++]; }

        D3Md5Joint localJoint;
        localJoint.name = hj.name;
        localJoint.parent = hj.parent;
        ComputeMd5BindMat(pos, qxyz, localJoint);

        D3Md5Joint &dst = outJoints[i];
        dst.name = hj.name;
        dst.parent = hj.parent;
        if (hj.parent >= 0 && static_cast<size_t>(hj.parent) < i)
        {
            MulJointMat12(outJoints[static_cast<size_t>(hj.parent)].bindMat12,
                          localJoint.bindMat12, dst.bindMat12);
        }
        else
        {
            std::memcpy(dst.bindMat12, localJoint.bindMat12, sizeof(dst.bindMat12));
        }
    }
}

void PopulatePreviewSectionOverlay(const EditorAssetSource &assets, const D3MaterialDef &matDef,
                                   const EditorTexture *cachedTex,
                                   EditorPreviewModelSection &outSec)
{
    if (!matDef.IsOverlayOnly())
    {
        return;
    }
    outSec.usesOverlay = true;
    outSec.baseStageIndex = 0u;
    if (cachedTex != nullptr && !cachedTex->shaderStages.empty())
    {
        outSec.stages = cachedTex->shaderStages;
    }
    else
    {
        outSec.stages.push_back(BuildD3OverlayStage(&assets, matDef, cachedTex));
    }
}

bool BuildPreviewFrameFromParsedModel(const D3ParsedModel &parsed,
                                      const EditorAssetSource &assets,
                                      const std::shared_ptr<const D3MaterialLibrary> &matLib,
                                      std::unordered_map<std::string, size_t> &texIndexByMat,
                                      EditorPreviewModel &outModel,
                                      EditorPreviewModelFrame &outFrame,
                                      std::unordered_set<std::string> &outUniqueMats)
{
    float boundsMin[3] = { 1e30f, 1e30f, 1e30f };
    float boundsMax[3] = { -1e30f, -1e30f, -1e30f };
    bool anyVert = false;

    for (const D3ParsedModelSection &sec : parsed.sections)
    {
        if (sec.vertices.empty() || sec.indices.empty())
        {
            continue;
        }
        const D3MaterialDef matDef =
            matLib ? matLib->ResolveOrImplicit(sec.materialName)
                   : D3MaterialDef{ sec.materialName, sec.materialName };
        if (matDef.IsHelperNoDraw())
        {
            continue;
        }

        EditorPreviewModelSection outSec;
        outSec.surfaceName = sec.surfaceName;
        outSec.materialName = matDef.name;
        outSec.shaderName = matDef.name;
        outSec.alphaTested = matDef.hasAlphaTest || matDef.IsLitDiffuseCutoutDecal();
        outSec.twoSided = matDef.twoSided;
        outSec.isNonTracedOverlay = matDef.IsOverlayOnly();
        outSec.tracedBase = !outSec.isNonTracedOverlay;
        outSec.vertices = sec.vertices;
        outSec.indices = sec.indices;

        if (matDef.twoSided)
        {
            AppendTwoSidedBackfaces(outSec.vertices, outSec.indices);
        }

        const uint32_t baseVert = static_cast<uint32_t>(outFrame.vertices.size());
        for (const QrVertex &v : outSec.vertices)
        {
            outFrame.vertices.push_back(v);
            anyVert = true;
            for (int a = 0; a < 3; ++a)
            {
                boundsMin[a] = std::min(boundsMin[a], v.position[a]);
                boundsMax[a] = std::max(boundsMax[a], v.position[a]);
            }
        }
        for (uint32_t idx : outSec.indices)
        {
            outFrame.indices.push_back(baseVert + idx);
        }

        const EditorTexture *cachedTex = nullptr;
        auto texIt = texIndexByMat.find(matDef.name);
        if (texIt == texIndexByMat.end())
        {
            EditorTexture tex;
            BuildD3EditorTexture(&assets, matDef, tex);
            const size_t newIdx = outModel.surfaceTextures.size();
            outModel.surfaceTextures.push_back(std::move(tex));
            texIt = texIndexByMat.emplace(matDef.name, newIdx).first;
        }
        cachedTex = &outModel.surfaceTextures[texIt->second];
        PopulatePreviewSectionOverlay(assets, matDef, cachedTex, outSec);
        outUniqueMats.insert(matDef.name);
        outFrame.sections.push_back(std::move(outSec));
    }

    if (!anyVert || outFrame.sections.empty())
    {
        return false;
    }
    for (int a = 0; a < 3; ++a)
    {
        outFrame.center[a] = 0.5f * (boundsMin[a] + boundsMax[a]);
    }
    const float dx = boundsMax[0] - boundsMin[0];
    const float dy = boundsMax[1] - boundsMin[1];
    const float dz = boundsMax[2] - boundsMin[2];
    outFrame.radius = std::max(1.0f, 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz));
    return true;
}

void AppendD3PreviewSkinPresets(const EditorAssetSource &assets,
                                const std::shared_ptr<const D3MaterialLibrary> &matLib,
                                const std::shared_ptr<const D3DeclLibrary> &declLib,
                                const std::unordered_set<std::string> &uniqueMats,
                                std::unordered_map<std::string, size_t> &texIndexByMat,
                                EditorPreviewModel &outModel)
{
    if (!declLib || outModel.frames.empty())
    {
        return;
    }
    const std::vector<const D3SkinDecl *> skins =
        declLib->FindSkinsMatchingMaterials(outModel.path, uniqueMats);
    if (skins.empty())
    {
        return;
    }
    EditorPreviewModelSkinPreset defPreset;
    defPreset.name = "default";
    outModel.skinPresets.push_back(std::move(defPreset));

    const auto &sections = outModel.frames[0].sections;
    for (const D3SkinDecl *skin : skins)
    {
        EditorPreviewModelSkinPreset preset;
        preset.name = skin->name;
        for (const EditorPreviewModelSection &sec : sections)
        {
            const std::string remapped =
                declLib->RemapSkinMaterial(skin->name, sec.materialName);
            if (remapped.empty())
            {
                continue;
            }
            const D3MaterialDef remDef = matLib ? matLib->ResolveOrImplicit(remapped)
                                                : D3MaterialDef{ remapped, remapped };
            if (remDef.IsHelperNoDraw() || IsDoom3ToolNoDrawMaterialName(remDef.name))
            {
                outModel.hiddenMaterials.insert(ToLowerAscii(remDef.name));
                preset.surfaceMaterials[ToLowerAscii(sec.surfaceName)] = remDef.name;
                continue;
            }
            if (texIndexByMat.find(remDef.name) == texIndexByMat.end())
            {
                EditorTexture tex;
                BuildD3EditorTexture(&assets, remDef, tex);
                const size_t newIdx = outModel.surfaceTextures.size();
                outModel.surfaceTextures.push_back(std::move(tex));
                texIndexByMat.emplace(remDef.name, newIdx);
            }
            preset.surfaceMaterials[ToLowerAscii(sec.surfaceName)] = remDef.name;
        }
        outModel.skinPresets.push_back(std::move(preset));
    }
}

void AppendD3PreviewMd5Animations(const D3ParsedMd5Rig &rig,
                                  const EditorAssetSource &assets,
                                  const std::shared_ptr<const D3MaterialLibrary> &matLib,
                                  const std::shared_ptr<const D3DeclLibrary> &declLib,
                                  const std::unordered_map<std::string, size_t> &texIndexByMat,
                                  EditorPreviewModel &outModel)
{
    if (!declLib || rig.joints.empty() || rig.meshes.empty())
    {
        return;
    }
    const std::vector<D3ModelDecl> decls = declLib->FindModelDeclsForMesh(rig.path);
    if (decls.empty())
    {
        return;
    }

    constexpr size_t kMaxAnimClips = 24u;
    constexpr size_t kMaxAnimFrames = 120u;
    std::unordered_set<std::string> seenPaths;
    std::vector<D3ModelAnimDecl> animList;
    for (const D3ModelDecl &d : decls)
    {
        for (const D3ModelAnimDecl &a : d.anims)
        {
            if (animList.size() >= kMaxAnimClips)
            {
                break;
            }
            if (seenPaths.insert(a.path).second)
            {
                animList.push_back(a);
            }
        }
        if (animList.size() >= kMaxAnimClips)
        {
            break;
        }
    }
    if (animList.empty())
    {
        return;
    }

    outModel.frames[0].name = "bind_pose";
    std::vector<D3Md5Joint> poseJoints;

    for (const D3ModelAnimDecl &animDecl : animList)
    {
        D3Md5Anim anim;
        std::string animErr;
        if (!LoadD3Md5AnimFromAssets(&assets, animDecl.path, anim, animErr) ||
            anim.frames.empty() || anim.hierarchy.size() != rig.joints.size())
        {
            continue;
        }

        EditorPreviewModelFrame clipFrame;
        clipFrame.name = animDecl.alias;
        const float stepSeconds = 1.0f / std::max(1.0f, anim.frameRate);
        const size_t frameCount = std::min(anim.frames.size(), kMaxAnimFrames);
        clipFrame.groupPoses.reserve(frameCount);

        for (size_t fi = 0u; fi < frameCount; ++fi)
        {
            EvaluateMd5AnimFrame(anim, fi, poseJoints);
            D3ParsedModel posedModel;
            posedModel.path = rig.path;
            for (size_t mi = 0u; mi < rig.meshes.size(); ++mi)
            {
                D3Md5Mesh meshCopy = rig.meshes[mi];
                FinalizeMd5MeshSection(poseJoints, mi, meshCopy, posedModel);
            }

            EditorPreviewModelGroupPose gp;
            gp.name = animDecl.alias + "_" + std::to_string(fi);
            gp.intervalSeconds = stepSeconds;
            CopyJointPoseFromMd5Joints(poseJoints, gp.joints);

            float boundsMin[3] = { 1e30f, 1e30f, 1e30f };
            float boundsMax[3] = { -1e30f, -1e30f, -1e30f };
            bool anyVert = false;
            for (const D3ParsedModelSection &sec : posedModel.sections)
            {
                if (sec.vertices.empty() || sec.indices.empty())
                {
                    continue;
                }
                const D3MaterialDef matDef =
                    matLib ? matLib->ResolveOrImplicit(sec.materialName)
                           : D3MaterialDef{ sec.materialName, sec.materialName };
                if (matDef.IsHelperNoDraw())
                {
                    continue;
                }
                EditorPreviewModelSection outSec;
                outSec.surfaceName = sec.surfaceName;
                outSec.materialName = matDef.name;
                outSec.shaderName = matDef.name;
                outSec.alphaTested = matDef.hasAlphaTest || matDef.IsLitDiffuseCutoutDecal();
                outSec.twoSided = matDef.twoSided;
                outSec.isNonTracedOverlay = matDef.IsOverlayOnly();
                outSec.tracedBase = !outSec.isNonTracedOverlay;
                outSec.vertices = sec.vertices;
                outSec.indices = sec.indices;
                if (matDef.twoSided)
                {
                    AppendTwoSidedBackfaces(outSec.vertices, outSec.indices);
                }
                const uint32_t baseVert = static_cast<uint32_t>(gp.vertices.size());
                for (const QrVertex &v : outSec.vertices)
                {
                    gp.vertices.push_back(v);
                    anyVert = true;
                    for (int a = 0; a < 3; ++a)
                    {
                        boundsMin[a] = std::min(boundsMin[a], v.position[a]);
                        boundsMax[a] = std::max(boundsMax[a], v.position[a]);
                    }
                }
                for (uint32_t idx : outSec.indices)
                {
                    gp.indices.push_back(baseVert + idx);
                }
                const auto texIt = texIndexByMat.find(matDef.name);
                const EditorTexture *cachedTex =
                    (texIt != texIndexByMat.end()) ? &outModel.surfaceTextures[texIt->second]
                                                   : nullptr;
                PopulatePreviewSectionOverlay(assets, matDef, cachedTex, outSec);
                gp.sections.push_back(std::move(outSec));
            }
            if (!anyVert || gp.sections.empty())
            {
                continue;
            }
            for (int a = 0; a < 3; ++a)
            {
                gp.center[a] = 0.5f * (boundsMin[a] + boundsMax[a]);
            }
            const float dx = boundsMax[0] - boundsMin[0];
            const float dy = boundsMax[1] - boundsMin[1];
            const float dz = boundsMax[2] - boundsMin[2];
            gp.radius = std::max(1.0f, 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz));
            if (clipFrame.sections.empty())
            {
                clipFrame.vertices = gp.vertices;
                clipFrame.indices = gp.indices;
                clipFrame.sections = gp.sections;
                clipFrame.joints = gp.joints;
                std::memcpy(clipFrame.center, gp.center, sizeof(clipFrame.center));
                clipFrame.radius = gp.radius;
            }
            clipFrame.groupPoses.push_back(std::move(gp));
        }

        if (!clipFrame.groupPoses.empty())
        {
            outModel.frames.push_back(std::move(clipFrame));
        }
    }
}

} // namespace

bool LoadD3Md5AnimMemory(const char *data, size_t size, const std::string &path,
                         D3Md5Anim &outAnim, std::string &outError)
{
    outAnim = D3Md5Anim{};
    outAnim.path = path;
    if (data == nullptr || size == 0u)
    {
        outError = "MD5Anim buffer is empty";
        return false;
    }

    AseLexer lex(data, size, true);
    std::string tok;
    if (!lex.NextToken(tok) || tok != "MD5Version")
    {
        outError = "Not a Doom 3 .md5anim file";
        return false;
    }
    const int version = lex.NextInt(0);
    if (version != 10)
    {
        outError = "Unsupported MD5Anim version: " + std::to_string(version);
        return false;
    }

    int numFrames = 0;
    while (lex.NextToken(tok))
    {
        if (tok == "commandline")
        {
            std::string dummy;
            lex.NextToken(dummy);
        }
        else if (tok == "numFrames")
        {
            numFrames = std::max(0, lex.NextInt(0));
            outAnim.frames.resize(static_cast<size_t>(std::min(numFrames, 120)));
        }
        else if (tok == "numJoints")
        {
            (void)lex.NextInt(0);
        }
        else if (tok == "frameRate")
        {
            outAnim.frameRate = std::max(1.0f, lex.NextFloat(24.0f));
        }
        else if (tok == "numAnimatedComponents")
        {
            outAnim.numAnimatedComponents = static_cast<uint32_t>(std::max(0, lex.NextInt(0)));
        }
        else if (tok == "hierarchy")
        {
            if (!ParseMd5HierarchyBlock(lex, outAnim.hierarchy))
            {
                outError = "Failed parsing hierarchy block in " + path;
                return false;
            }
        }
        else if (tok == "bounds")
        {
            if (!SkipMd5AnimBlock(lex))
            {
                outError = "Failed skipping bounds block in " + path;
                return false;
            }
        }
        else if (tok == "baseframe")
        {
            if (!ParseMd5BaseframeBlock(lex, outAnim.hierarchy))
            {
                outError = "Failed parsing baseframe block in " + path;
                return false;
            }
        }
        else if (tok == "frame")
        {
            const int fIdx = lex.NextInt(-1);
            if (!ExpectToken(lex, "{"))
            {
                outError = "Failed parsing frame block in " + path;
                return false;
            }
            std::vector<float> vals;
            vals.reserve(outAnim.numAnimatedComponents);
            std::string vTok;
            while (lex.NextToken(vTok))
            {
                if (vTok == "}")
                {
                    break;
                }
                vals.push_back(std::strtof(vTok.c_str(), nullptr));
            }
            if (fIdx >= 0 && static_cast<size_t>(fIdx) < outAnim.frames.size())
            {
                outAnim.frames[static_cast<size_t>(fIdx)] = std::move(vals);
            }
        }
    }

    if (outAnim.hierarchy.empty() || outAnim.frames.empty())
    {
        outError = "MD5Anim has no hierarchy or frames: " + path;
        return false;
    }
    return true;
}

bool LoadD3Md5AnimFromAssets(const EditorAssetSource *assets, const std::string &animPath,
                             D3Md5Anim &outAnim, std::string &outError)
{
    if (assets == nullptr)
    {
        outError = "No asset source mounted";
        return false;
    }
    const std::string norm = NormalizeEditorAssetPath(animPath);
    std::vector<uint8_t> bytes;
    if (!assets->ReadFile(norm, bytes) || bytes.empty())
    {
        outError = "Missing .md5anim asset: " + norm;
        return false;
    }
    return LoadD3Md5AnimMemory(reinterpret_cast<const char *>(bytes.data()), bytes.size(), norm,
                               outAnim, outError);
}

bool LoadD3PreviewModel(const std::string &modelPath, const EditorAssetSource &assets,
                        EditorPreviewModel &outModel, std::string &outError)
{
    const std::string norm = NormalizeEditorAssetPath(modelPath);
    D3ParsedModel parsed;
    D3ParsedMd5Rig rig;
    bool hasRig = false;
    if (EndsWithInsensitive(norm, ".md5mesh"))
    {
        std::vector<uint8_t> bytes;
        if (!assets.ReadFile(norm, bytes) || bytes.empty())
        {
            outError = "Missing Doom 3 model asset: " + norm;
            return false;
        }
        if (!LoadD3Md5MeshMemory(reinterpret_cast<const char *>(bytes.data()), bytes.size(), norm,
                                 parsed, &rig, outError))
        {
            return false;
        }
        hasRig = !rig.joints.empty() && !rig.meshes.empty();
    }
    else if (!LoadD3ModelFromAssets(&assets, norm, parsed, outError))
    {
        return false;
    }

    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(&assets);
    const std::shared_ptr<const D3DeclLibrary> declLib = GetCachedD3DeclLibrary(&assets);

    outModel = EditorPreviewModel{};
    outModel.path = parsed.path;

    EditorPreviewModelFrame frame;
    frame.name = "frame0";
    if (hasRig)
    {
        CopyJointPoseFromMd5Joints(rig.joints, frame.joints);
    }

    std::unordered_map<std::string, size_t> texIndexByMat;
    std::unordered_set<std::string> uniqueMats;
    if (!BuildPreviewFrameFromParsedModel(parsed, assets, matLib, texIndexByMat, outModel, frame,
                                          uniqueMats))
    {
        outError = "Doom 3 model has no visible surfaces: " + parsed.path;
        return false;
    }

    outModel.frames.push_back(std::move(frame));
    AppendD3PreviewSkinPresets(assets, matLib, declLib, uniqueMats, texIndexByMat, outModel);
    if (hasRig)
    {
        AppendD3PreviewMd5Animations(rig, assets, matLib, declLib, texIndexByMat, outModel);
    }
    outModel.hasMultiSections = !outModel.frames[0].sections.empty();
    return true;
}
