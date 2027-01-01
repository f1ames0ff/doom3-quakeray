#include "D3Proc.h"

#include "Assets.h"
#include "D3Decl.h"
#include "D3ImageDecoder.h"
#include "D3Material.h"
#include "D3Model.h"
#include "D3SpatialHelpers.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{

constexpr uint32_t kMaxWorldClusters = 8192u;
std::vector<D3ProcMapEntityHint> g_lastProcMapEntityHints;

std::string ToLowerAscii(std::string s)
{
    for (char &ch : s)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool ContainsInsensitive(std::string_view s, std::string_view needle)
{
    if (needle.empty() || s.size() < needle.size())
    {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= s.size(); ++i)
    {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j)
        {
            if (std::tolower(static_cast<unsigned char>(s[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j])))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            return true;
        }
    }
    return false;
}

uint8_t ClassifyD3SurfaceFlags(const EditorSurface &surf)
{
    uint8_t flags = 0u;
    if (surf.kind == EditorSurfaceKind::Sky)
    {
        flags |= D3SurfFlag_Sky;
    }
    else if (surf.kind == EditorSurfaceKind::Water || surf.kind == EditorSurfaceKind::Slime ||
             surf.kind == EditorSurfaceKind::Lava)
    {
        flags |= D3SurfFlag_Liquid;
    }
    else if (surf.kind == EditorSurfaceKind::Fence)
    {
        flags |= D3SurfFlag_AlphaTested;
    }
    if (surf.kind == EditorSurfaceKind::Teleport || ContainsInsensitive(surf.textureName, "glass") ||
        ContainsInsensitive(surf.textureName, "window"))
    {
        flags |= D3SurfFlag_Glass;
    }
    return flags;
}

bool SurfaceExcludedByRayFilter(uint8_t surfFlags, uint32_t filterFlags)
{
    if ((filterFlags & D3RayFilter_IgnoreSky) && (surfFlags & D3SurfFlag_Sky))
    {
        return true;
    }
    if ((filterFlags & D3RayFilter_IgnoreLiquids) && (surfFlags & D3SurfFlag_Liquid))
    {
        return true;
    }
    if ((filterFlags & D3RayFilter_IgnoreGlass) && (surfFlags & D3SurfFlag_Glass))
    {
        return true;
    }
    if ((filterFlags & D3RayFilter_IgnoreAlphaTested) && (surfFlags & D3SurfFlag_AlphaTested))
    {
        return true;
    }
    return false;
}

bool StartsWithInsensitive(std::string_view s, std::string_view prefix)
{
    if (s.size() < prefix.size())
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i])))
        {
            return false;
        }
    }
    return true;
}

bool EndsWithInsensitive(std::string_view s, std::string_view suffix)
{
    if (s.size() < suffix.size())
    {
        return false;
    }
    return StartsWithInsensitive(s.substr(s.size() - suffix.size()), suffix);
}

class TextCursor
{
public:
    TextCursor(const char *data, size_t size) : m_data(data), m_size(size) {}

    bool NextToken(std::string_view &out, bool &outQuoted)
    {
        outQuoted = false;
        while (m_pos < m_size)
        {
            const char c = m_data[m_pos];
            if (std::isspace(static_cast<unsigned char>(c)))
            {
                ++m_pos;
                continue;
            }
            if (c == '/' && m_pos + 1 < m_size && m_data[m_pos + 1] == '/')
            {
                m_pos += 2;
                while (m_pos < m_size && m_data[m_pos] != '\n')
                {
                    ++m_pos;
                }
                continue;
            }
            if (c == '/' && m_pos + 1 < m_size && m_data[m_pos + 1] == '*')
            {
                m_pos += 2;
                while (m_pos + 1 < m_size && !(m_data[m_pos] == '*' && m_data[m_pos + 1] == '/'))
                {
                    ++m_pos;
                }
                m_pos = std::min(m_size, m_pos + 2);
                continue;
            }
            break;
        }

        if (m_pos >= m_size)
        {
            out = {};
            return false;
        }

        const char c = m_data[m_pos];
        if (c == '"')
        {
            ++m_pos;
            const size_t start = m_pos;
            while (m_pos < m_size && m_data[m_pos] != '"')
            {
                if (m_data[m_pos] == '\\' && m_pos + 1 < m_size && m_data[m_pos + 1] == '"')
                {
                    m_pos += 2;
                }
                else
                {
                    ++m_pos;
                }
            }
            out = std::string_view(m_data + start, m_pos - start);
            if (m_pos < m_size && m_data[m_pos] == '"')
            {
                ++m_pos;
            }
            outQuoted = true;
            return true;
        }

        if (c == '{' || c == '}' || c == '(' || c == ')')
        {
            out = std::string_view(m_data + m_pos, 1);
            ++m_pos;
            return true;
        }

        const size_t start = m_pos;
        while (m_pos < m_size)
        {
            const char ch = m_data[m_pos];
            if (std::isspace(static_cast<unsigned char>(ch)) || ch == '{' || ch == '}' ||
                ch == '(' || ch == ')' || ch == '"')
            {
                break;
            }
            if (ch == '/' && m_pos + 1 < m_size && (m_data[m_pos + 1] == '/' || m_data[m_pos + 1] == '*'))
            {
                break;
            }
            ++m_pos;
        }
        out = std::string_view(m_data + start, m_pos - start);
        return true;
    }

    bool NextToken(std::string_view &out)
    {
        bool q = false;
        return NextToken(out, q);
    }

    bool Expect(std::string_view expected)
    {
        std::string_view tok;
        return NextToken(tok) && tok == expected;
    }

    bool NextFloat(float &outVal)
    {
        std::string_view tok;
        if (!NextToken(tok))
        {
            return false;
        }
        std::string buf(tok);
        outVal = std::strtof(buf.c_str(), nullptr);
        return true;
    }

    bool NextInt(int32_t &outVal)
    {
        std::string_view tok;
        if (!NextToken(tok))
        {
            return false;
        }
        std::string buf(tok);
        outVal = static_cast<int32_t>(std::strtol(buf.c_str(), nullptr, 10));
        return true;
    }

    void SkipBracedBlock()
    {
        std::string_view tok;
        bool q = false;
        if (!NextToken(tok, q) || q || tok != "{")
        {
            return;
        }
        int depth = 1;
        while (depth > 0 && NextToken(tok, q))
        {
            if (q)
            {
                continue;
            }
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
};

struct ProcVertex
{
    float pos[3];
    float uv[2];
    float normal[3];
};

struct ProcSurface
{
    std::string materialName;
    std::vector<ProcVertex> verts;
    std::vector<uint32_t> indices;
};

struct ProcModel
{
    std::string name;
    int32_t areaIndex = -1; // >= 0 for _areaN
    std::vector<ProcSurface> surfaces;
};

struct ProcParsedData
{
    std::vector<ProcModel> models;
    std::vector<std::vector<int32_t>> areaAdjacency;
    std::vector<EditorBspNode> nodes;
    int32_t numAreas = 0;
};

bool ParseProcSurface(TextCursor &cur, ProcSurface &outSurf)
{
    if (!cur.Expect("{"))
    {
        return false;
    }
    std::string_view matTok;
    if (!cur.NextToken(matTok))
    {
        return false;
    }
    outSurf.materialName = NormalizeD3MaterialName(std::string(matTok));

    int32_t numVerts = 0, numIndices = 0;
    if (!cur.NextInt(numVerts) || !cur.NextInt(numIndices) || numVerts < 0 || numIndices < 0)
    {
        return false;
    }

    outSurf.verts.resize(static_cast<size_t>(numVerts));
    for (int32_t v = 0; v < numVerts; ++v)
    {
        if (!cur.Expect("("))
        {
            return false;
        }
        ProcVertex &pv = outSurf.verts[static_cast<size_t>(v)];
        if (!cur.NextFloat(pv.pos[0]) || !cur.NextFloat(pv.pos[1]) || !cur.NextFloat(pv.pos[2]) ||
            !cur.NextFloat(pv.uv[0]) || !cur.NextFloat(pv.uv[1]) ||
            !cur.NextFloat(pv.normal[0]) || !cur.NextFloat(pv.normal[1]) || !cur.NextFloat(pv.normal[2]) ||
            !cur.Expect(")"))
        {
            return false;
        }
    }

    outSurf.indices.resize(static_cast<size_t>(numIndices));
    for (int32_t i = 0; i < numIndices; ++i)
    {
        int32_t idx = 0;
        if (!cur.NextInt(idx))
        {
            return false;
        }
        outSurf.indices[static_cast<size_t>(i)] = static_cast<uint32_t>(std::max(0, idx));
    }

    return cur.Expect("}");
}

bool ParseProcModel(TextCursor &cur, ProcModel &outModel)
{
    if (!cur.Expect("{"))
    {
        return false;
    }
    std::string_view nameTok;
    if (!cur.NextToken(nameTok))
    {
        return false;
    }
    outModel.name = std::string(nameTok);
    if (StartsWithInsensitive(outModel.name, "_area") && outModel.name.size() > 5)
    {
        outModel.areaIndex = std::atoi(outModel.name.c_str() + 5);
    }

    int32_t numSurfs = 0;
    if (!cur.NextInt(numSurfs) || numSurfs < 0)
    {
        return false;
    }

    outModel.surfaces.reserve(static_cast<size_t>(numSurfs));
    for (int32_t s = 0; s < numSurfs; ++s)
    {
        ProcSurface surf;
        if (!ParseProcSurface(cur, surf))
        {
            return false;
        }
        outModel.surfaces.push_back(std::move(surf));
    }
    return cur.Expect("}");
}

bool ParseProcPortals(TextCursor &cur, ProcParsedData &out)
{
    if (!cur.Expect("{"))
    {
        return false;
    }
    int32_t numAreas = 0, numIap = 0;
    if (!cur.NextInt(numAreas) || !cur.NextInt(numIap) || numAreas < 0 || numIap < 0)
    {
        return false;
    }
    out.numAreas = std::max(out.numAreas, numAreas);
    if (static_cast<size_t>(out.numAreas) > out.areaAdjacency.size())
    {
        out.areaAdjacency.resize(static_cast<size_t>(out.numAreas));
    }
    for (int32_t p = 0; p < numIap; ++p)
    {
        int32_t numPts = 0, a0 = 0, a1 = 0;
        if (!cur.NextInt(numPts) || !cur.NextInt(a0) || !cur.NextInt(a1))
        {
            return false;
        }
        if (a0 >= 0 && a1 >= 0 && static_cast<size_t>(a0) < out.areaAdjacency.size() &&
            static_cast<size_t>(a1) < out.areaAdjacency.size())
        {
            out.areaAdjacency[static_cast<size_t>(a0)].push_back(a1);
            out.areaAdjacency[static_cast<size_t>(a1)].push_back(a0);
        }
        for (int32_t k = 0; k < numPts; ++k)
        {
            float dummy = 0.0f;
            if (!cur.Expect("(") || !cur.NextFloat(dummy) || !cur.NextFloat(dummy) ||
                !cur.NextFloat(dummy) || !cur.Expect(")"))
            {
                return false;
            }
        }
    }
    return cur.Expect("}");
}

bool ParseProcNodes(TextCursor &cur, ProcParsedData &out)
{
    if (!cur.Expect("{"))
    {
        return false;
    }
    int32_t numNodes = 0;
    if (!cur.NextInt(numNodes) || numNodes < 0)
    {
        return false;
    }
    out.nodes.resize(static_cast<size_t>(numNodes));
    for (int32_t i = 0; i < numNodes; ++i)
    {
        float a = 0.0f, b = 0.0f, c = 0.0f, d = 0.0f;
        int32_t posChild = 0, negChild = 0;
        if (!cur.Expect("(") || !cur.NextFloat(a) || !cur.NextFloat(b) || !cur.NextFloat(c) ||
            !cur.NextFloat(d) || !cur.Expect(")") || !cur.NextInt(posChild) || !cur.NextInt(negChild))
        {
            return false;
        }
        EditorBspNode &node = out.nodes[static_cast<size_t>(i)];
        node.normal[0] = a;
        node.normal[1] = b;
        node.normal[2] = c;
        node.distance = -d;

        auto mapChild = [&](int32_t raw) -> int32_t
        {
            if (raw > 0)
            {
                return raw;
            }
            if (raw == 0)
            {
                return -1; // solid leaf 0 -> -( -1 + 1 ) == 0
            }
            const int32_t area = -1 - raw;
            out.numAreas = std::max(out.numAreas, area + 1);
            const int32_t leaf = area + 1;
            return -(leaf + 1);
        };
        node.children[0] = mapChild(posChild);
        node.children[1] = mapChild(negChild);
    }
    return cur.Expect("}");
}

bool ParseProcBuffer(const uint8_t *data, size_t size, ProcParsedData &out, std::string &error)
{
    TextCursor cur(reinterpret_cast<const char *>(data), size);
    std::string_view header;
    if (!cur.NextToken(header) || !StartsWithInsensitive(header, "mapProcFile"))
    {
        error = "Missing mapProcFile header";
        return false;
    }

    std::string_view tok;
    bool quoted = false;
    while (cur.NextToken(tok, quoted))
    {
        if (quoted)
        {
            continue;
        }
        if (tok == "model")
        {
            ProcModel m;
            if (!ParseProcModel(cur, m))
            {
                error = "Malformed model block in .proc";
                return false;
            }
            if (m.areaIndex >= 0)
            {
                out.numAreas = std::max(out.numAreas, m.areaIndex + 1);
            }
            out.models.push_back(std::move(m));
        }
        else if (tok == "shadowModel")
        {
            cur.SkipBracedBlock();
        }
        else if (tok == "interAreaPortals")
        {
            if (!ParseProcPortals(cur, out))
            {
                error = "Malformed interAreaPortals block in .proc";
                return false;
            }
        }
        else if (tok == "nodes")
        {
            if (!ParseProcNodes(cur, out))
            {
                error = "Malformed nodes block in .proc";
                return false;
            }
        }
    }
    return !out.models.empty();
}

struct MapEntity
{
    std::unordered_map<std::string, std::string> kv;

    std::string Get(const char *key) const
    {
        auto it = kv.find(key);
        return (it != kv.end()) ? it->second : std::string();
    }

    bool Has(const char *key) const { return kv.find(key) != kv.end(); }
};

void ParseVec3String(const std::string &s, float out[3], float def0 = 0.0f, float def1 = 0.0f,
                     float def2 = 0.0f)
{
    out[0] = def0;
    out[1] = def1;
    out[2] = def2;
    if (s.empty())
    {
        return;
    }
    std::sscanf(s.c_str(), "%f %f %f", &out[0], &out[1], &out[2]);
}

bool ParseDoom3RotationOrAngle(const MapEntity &ent, float outMat[3][3],
                               bool preferLightRotation = false)
{
    // Doom 3 idMat3: rows are local X, Y, Z basis axes in world space.
    outMat[0][0] = 1.0f; outMat[0][1] = 0.0f; outMat[0][2] = 0.0f;
    outMat[1][0] = 0.0f; outMat[1][1] = 1.0f; outMat[1][2] = 0.0f;
    outMat[2][0] = 0.0f; outMat[2][1] = 0.0f; outMat[2][2] = 1.0f;

    std::string rotStr;
    if (preferLightRotation)
    {
        rotStr = ent.Get("light_rotation");
    }
    if (rotStr.empty())
    {
        rotStr = ent.Get("rotation");
    }
    if (!rotStr.empty())
    {
        float m[9]{};
        if (std::sscanf(rotStr.c_str(), "%f %f %f %f %f %f %f %f %f", &m[0], &m[1], &m[2], &m[3],
                        &m[4], &m[5], &m[6], &m[7], &m[8]) == 9)
        {
            outMat[0][0] = m[0]; outMat[0][1] = m[1]; outMat[0][2] = m[2];
            outMat[1][0] = m[3]; outMat[1][1] = m[4]; outMat[1][2] = m[5];
            outMat[2][0] = m[6]; outMat[2][1] = m[7]; outMat[2][2] = m[8];
            return true;
        }
    }

    const std::string angleStr = ent.Get("angle");
    if (!angleStr.empty())
    {
        const float deg = std::strtof(angleStr.c_str(), nullptr);
        const float rad = deg * (3.14159265358979323846f / 180.0f);
        const float c = std::cos(rad);
        const float s = std::sin(rad);
        outMat[0][0] = c;  outMat[0][1] = s;  outMat[0][2] = 0.0f;
        outMat[1][0] = -s; outMat[1][1] = c;  outMat[1][2] = 0.0f;
        outMat[2][0] = 0.0f; outMat[2][1] = 0.0f; outMat[2][2] = 1.0f;
        return true;
    }

    const std::string anglesStr = ent.Get("angles");
    if (!anglesStr.empty())
    {
        float pitch = 0.0f, yaw = 0.0f, roll = 0.0f;
        if (std::sscanf(anglesStr.c_str(), "%f %f %f", &pitch, &yaw, &roll) >= 2)
        {
            constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
            const float sp = std::sin(pitch * kDegToRad);
            const float cp = std::cos(pitch * kDegToRad);
            const float sy = std::sin(yaw * kDegToRad);
            const float cy = std::cos(yaw * kDegToRad);
            const float sr = std::sin(roll * kDegToRad);
            const float cr = std::cos(roll * kDegToRad);
            outMat[0][0] = cp * cy;
            outMat[0][1] = cp * sy;
            outMat[0][2] = -sp;
            outMat[1][0] = sr * sp * cy + cr * -sy;
            outMat[1][1] = sr * sp * sy + cr * cy;
            outMat[1][2] = sr * cp;
            outMat[2][0] = cr * sp * cy + -sr * -sy;
            outMat[2][1] = cr * sp * sy + -sr * cy;
            outMat[2][2] = cr * cp;
            return true;
        }
    }
    return false;
}

std::string ReplaceProcOrBspWithMap(const std::string &path)
{
    const std::string lower = ToLowerAscii(path);
    for (const char *ext : { ".proc", ".bsp" })
    {
        const size_t extLen = std::strlen(ext);
        const size_t dot = lower.rfind(ext);
        if (dot != std::string::npos && dot + extLen == lower.size())
        {
            std::string out = path;
            out.replace(dot, extLen, ".map");
            return out;
        }
    }
    return {};
}

std::string DeriveCompanionMapPath(const std::string &sourceName)
{
    return ReplaceProcOrBspWithMap(NormalizeEditorAssetPath(sourceName));
}

bool LoadCompanionMapBytes(const std::string &sourceName, const EditorSceneLoadOptions &options,
                           std::vector<uint8_t> &outBytes)
{
    outBytes.clear();
    const std::string mapPath = DeriveCompanionMapPath(sourceName);
    if (mapPath.empty())
    {
        return false;
    }

    if (options.assets && options.assets->ReadFile(mapPath, outBytes) && !outBytes.empty())
    {
        return true;
    }

    // Try maps/... suffix if sourceName was an absolute disk path inside a mod/base directory
    const std::string lower = ToLowerAscii(mapPath);
    const size_t mapsPos = lower.rfind("maps/");
    if (options.assets && mapsPos != std::string::npos)
    {
        if (options.assets->ReadFile(mapPath.substr(mapsPos), outBytes) && !outBytes.empty())
        {
            return true;
        }
    }

    const std::string diskPath = ReplaceProcOrBspWithMap(sourceName);
    std::error_code ec;
    if (!diskPath.empty() && std::filesystem::is_regular_file(diskPath, ec))
    {
        std::ifstream f(diskPath, std::ios::binary);
        if (f)
        {
            f.seekg(0, std::ios::end);
            const std::streamoff sz = f.tellg();
            if (sz > 0)
            {
                outBytes.resize(static_cast<size_t>(sz));
                f.seekg(0, std::ios::beg);
                f.read(reinterpret_cast<char *>(outBytes.data()), sz);
                return !outBytes.empty();
            }
        }
    }
    return false;
}

std::vector<MapEntity> ParseCompanionMapEntities(const std::vector<uint8_t> &bytes)
{
    std::vector<MapEntity> entities;
    if (bytes.empty())
    {
        return entities;
    }

    TextCursor cur(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    std::string_view tok;
    bool quoted = false;
    while (cur.NextToken(tok, quoted))
    {
        if (quoted || tok != "{")
        {
            continue;
        }
        MapEntity ent;
        while (cur.NextToken(tok, quoted))
        {
            if (!quoted && tok == "}")
            {
                break;
            }
            if (!quoted && tok == "{")
            {
                // Primitive (brushDef3 / patchDef2 / patchDef3 / plain brush)
                int depth = 1;
                while (depth > 0 && cur.NextToken(tok, quoted))
                {
                    if (!quoted && tok == "{")
                    {
                        ++depth;
                    }
                    else if (!quoted && tok == "}")
                    {
                        --depth;
                    }
                }
                continue;
            }
            if (quoted)
            {
                const std::string key = ToLowerAscii(std::string(tok));
                std::string_view valTok;
                bool valQuoted = false;
                if (cur.NextToken(valTok, valQuoted))
                {
                    ent.kv[key] = std::string(valTok);
                }
            }
        }
        if (!ent.kv.empty())
        {
            entities.push_back(std::move(ent));
        }
    }
    return entities;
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

void Normalize3(float v[3])
{
    const float lenSq = Dot3(v, v);
    if (lenSq > 1e-12f && std::isfinite(lenSq))
    {
        const float inv = 1.0f / std::sqrt(lenSq);
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
    }
    else
    {
        v[0] = 0.0f;
        v[1] = 0.0f;
        v[2] = 1.0f;
    }
}

uint32_t LeafToCluster(const EditorWorldClusters &wc, int32_t leaf)
{
    if (leaf <= 0 || static_cast<size_t>(leaf) >= wc.leafCluster.size())
    {
        return 0u;
    }
    return wc.leafCluster[static_cast<size_t>(leaf)];
}

uint32_t ResolvePointClusterFromScene(const EditorScene &scene, const float pos[3],
                                      const float normal[3])
{
    if (scene.nodes.empty() || scene.worldClusters.numLeafs == 0u)
    {
        return 0u;
    }
    for (float ofs : { 0.01f, 1.0f, 8.0f })
    {
        const float probe[3] = {
            pos[0] + ofs * normal[0],
            pos[1] + ofs * normal[1],
            pos[2] + ofs * normal[2],
        };
        const int32_t leaf = FindEditorSceneLeafAtPoint(scene, probe);
        if (leaf > 0)
        {
            const uint32_t c = LeafToCluster(scene.worldClusters, leaf);
            if (c != 0u)
            {
                return c;
            }
        }
    }
    const int32_t directLeaf = FindEditorSceneLeafAtPoint(scene, pos);
    return LeafToCluster(scene.worldClusters, directLeaf);
}

struct SkyboxFaceFamily
{
    const char *suffixes[6];
    bool isNativeCubeMap;
};

bool TryLoadSkyboxFamily(const EditorAssetSource *assets, const std::string &cubeMapBase,
                         const SkyboxFaceFamily &family,
                         std::array<std::vector<uint8_t>, 6> &outFaces, uint32_t outW[6],
                         uint32_t outH[6], uint32_t &outTargetSize)
{
    outTargetSize = 0u;
    for (int f = 0; f < 6; ++f)
    {
        auto &faceRgba = outFaces[static_cast<size_t>(f)];
        faceRgba.clear();
        outW[f] = 0u;
        outH[f] = 0u;
        std::string resolved;
        const std::string candidate = cubeMapBase + family.suffixes[f];
        if (!LoadD3ImageFromAssets(assets, candidate, faceRgba, outW[f], outH[f], resolved) ||
            outW[f] == 0u || outH[f] == 0u ||
            faceRgba.size() < static_cast<size_t>(outW[f]) * outH[f] * 4u)
        {
            return false;
        }
        outTargetSize = std::max(outTargetSize, std::max(outW[f], outH[f]));
    }
    return outTargetSize > 0u;
}

void TransformNativeCubeFaceToSkyboxSlot(int slot, std::vector<uint8_t> &rgba, uint32_t size)
{
    const size_t n = static_cast<size_t>(size);
    if (n == 0u || rgba.size() < n * n * 4u)
    {
        return;
    }
    std::vector<uint8_t> dst(n * n * 4u);
    for (size_t y = 0; y < n; ++y)
    {
        for (size_t x = 0; x < n; ++x)
        {
            size_t sx = x;
            size_t sy = y;
            switch (slot)
            {
            case 0: // +X (_px -> _forward): transpose
            case 4: // +Z (_pz -> _up): transpose
            case 5: // -Z (_nz -> _down): transpose
                sx = y;
                sy = x;
                break;
            case 1: // +Y (_py -> _left): vertical flip
                sx = x;
                sy = n - 1u - y;
                break;
            case 2: // -X (_nx -> _back): flipH + flipV + transpose
                sx = n - 1u - y;
                sy = n - 1u - x;
                break;
            case 3: // -Y (_ny -> _right): horizontal flip
                sx = n - 1u - x;
                sy = y;
                break;
            default:
                break;
            }
            std::memcpy(&dst[(y * n + x) * 4u], &rgba[(sy * n + sx) * 4u], 4u);
        }
    }
    rgba = std::move(dst);
}

void PopulateSkyboxFromMaterial(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                                EditorScene &scene)
{
    if (scene.generatedSkyboxSize > 0u || !assets)
    {
        return;
    }
    if (!matDef.skyCubeMap.empty() && scene.skyboxName.empty())
    {
        scene.skyboxName = matDef.skyCubeMap;
    }
    if (matDef.skyCubeMap.empty())
    {
        return;
    }

    // QuakeRaySDK maps generatedSkyboxFaces[0..5] (Quake [rt, bk, lf, ft, up, dn]) to
    // world axes [+X, +Y, -X, -Y, +Z, -Z]. Try coherent 6-face suffix families in order:
    //   1. Doom 3 CF_CAMERA (cameraCubeMap: _forward/_left/_back/_right/_up/_down)
    //   2. Quake skybox (_rt/_bk/_lf/_ft/_up/_dn)
    //   3. Doom 3 CF_NATIVE (cubeMap: _px/_py/_nx/_ny/_pz/_nz, inverted to CF_CAMERA space)
    static constexpr SkyboxFaceFamily kFamilies[3] = {
        { { "_forward", "_left", "_back", "_right", "_up", "_down" }, false },
        { { "_rt", "_bk", "_lf", "_ft", "_up", "_dn" }, false },
        { { "_px", "_py", "_nx", "_ny", "_pz", "_nz" }, true },
    };

    std::array<std::vector<uint8_t>, 6> rawFaces;
    uint32_t faceW[6]{};
    uint32_t faceH[6]{};
    uint32_t targetSize = 0u;
    bool loadedFamily = false;
    bool isNativeCubeMap = false;

    for (const SkyboxFaceFamily &family : kFamilies)
    {
        if (TryLoadSkyboxFamily(assets, matDef.skyCubeMap, family, rawFaces, faceW, faceH,
                                targetSize))
        {
            loadedFamily = true;
            isNativeCubeMap = family.isNativeCubeMap;
            break;
        }
    }

    if (!loadedFamily || targetSize == 0u)
    {
        return;
    }

    double sumR = 0.0;
    double sumG = 0.0;
    double sumB = 0.0;
    uint64_t pxTotal = 0;
    for (int f = 0; f < 6; ++f)
    {
        auto &dstFace = scene.generatedSkyboxFaces[static_cast<size_t>(f)];
        if (faceW[f] != targetSize || faceH[f] != targetSize)
        {
            ResampleD3Rgba8(rawFaces[static_cast<size_t>(f)], static_cast<int>(faceW[f]),
                            static_cast<int>(faceH[f]), static_cast<int>(targetSize),
                            static_cast<int>(targetSize), dstFace);
        }
        else
        {
            dstFace = std::move(rawFaces[static_cast<size_t>(f)]);
        }
        if (isNativeCubeMap)
        {
            TransformNativeCubeFaceToSkyboxSlot(f, dstFace, targetSize);
        }
        const size_t pxCount = static_cast<size_t>(targetSize) * targetSize;
        for (size_t i = 0; i < pxCount; ++i)
        {
            sumR += dstFace[i * 4 + 0];
            sumG += dstFace[i * 4 + 1];
            sumB += dstFace[i * 4 + 2];
        }
        pxTotal += pxCount;
    }
    scene.generatedSkyboxSize = targetSize;
    if (pxTotal > 0u)
    {
        const double inv = 1.0 / (static_cast<double>(pxTotal) * 255.0);
        scene.skyFlatColor[0] = static_cast<float>(sumR * inv);
        scene.skyFlatColor[1] = static_cast<float>(sumG * inv);
        scene.skyFlatColor[2] = static_cast<float>(sumB * inv);
        scene.hasSkyFlatColor = true;
    }
}

void AppendCheckedFaceToSurface(EditorSurface &dst, const QrVertex (&triVerts)[3],
                                const float avgNormal[3], uint32_t cluster)
{
    EditorSurfaceFace face;
    std::memcpy(face.normal, avgNormal, sizeof(float) * 3u);
    face.cluster = cluster;
    face.firstIndex = static_cast<uint32_t>(dst.indices.size());
    face.indexCount = 3u;
    face.positions.resize(3u);
    face.texCoords.resize(3u);

    const uint32_t surfBase = static_cast<uint32_t>(dst.vertices.size());
    for (int k = 0; k < 3; ++k)
    {
        QrVertex v = triVerts[k];
        v.cluster = cluster;
        dst.vertices.push_back(v);
        dst.indices.push_back(surfBase + static_cast<uint32_t>(k));

        face.positions[static_cast<size_t>(k)] = {
            v.position[0],
            v.position[1],
            v.position[2],
        };
        face.texCoords[static_cast<size_t>(k)] = {
            v.texCoord[0],
            v.texCoord[1],
        };
    }
    dst.faces.push_back(std::move(face));
}

class SceneBuilder
{
public:
    SceneBuilder(EditorScene &scene, const EditorAssetSource *assets,
                 std::shared_ptr<const D3MaterialLibrary> matLib)
        : m_scene(scene), m_assets(assets), m_matLib(std::move(matLib))
    {
    }

    int32_t EnsureMaterialTexture(const D3MaterialDef &matDef)
    {
        const auto it = m_texIndexByMat.find(matDef.name);
        if (it != m_texIndexByMat.end())
        {
            return it->second;
        }

        EditorTexture tex;
        BuildD3EditorTexture(m_assets, matDef, tex);
        const int32_t idx = static_cast<int32_t>(m_scene.textures.size());
        m_scene.textures.push_back(std::move(tex));
        m_texIndexByMat[matDef.name] = idx;
        return idx;
    }

    D3MaterialDef ResolveMaterial(const std::string &rawName)
    {
        if (m_matLib)
        {
            return m_matLib->ResolveOrImplicit(rawName);
        }
        D3MaterialDef def;
        def.name = NormalizeD3MaterialName(rawName);
        def.diffuseMap = def.name;
        return def;
    }

    void AppendTriangles(const std::string &materialName, const QrVertex *verts, size_t vertCount,
                         const uint32_t *indices, size_t indexCount, const float offset[3],
                         const float rot[3][3], bool hasTransform, bool reverseCwToCcw,
                         int32_t knownAreaIndex)
    {
        if (vertCount == 0 || indexCount < 3)
        {
            return;
        }
        const D3MaterialDef matDef = ResolveMaterial(materialName);
        if (matDef.IsHelperNoDraw() || matDef.IsFakeLightFlare() || matDef.spectrum != 0 ||
            matDef.IsCurrentRenderDistortionOnly())
        {
            return;
        }

        EnsureMaterialTexture(matDef);

        if (matDef.isSky)
        {
            PopulateSkyboxFromMaterial(m_assets, matDef, m_scene);
            if (knownAreaIndex >= 0 && static_cast<size_t>(knownAreaIndex + 1) < m_areaHasSky.size())
            {
                m_areaHasSky[static_cast<size_t>(knownAreaIndex + 1)] = 1u;
            }
        }

        float det = 1.0f;
        if (hasTransform)
        {
            det = rot[0][0] * (rot[1][1] * rot[2][2] - rot[1][2] * rot[2][1]) -
                  rot[0][1] * (rot[1][0] * rot[2][2] - rot[1][2] * rot[2][0]) +
                  rot[0][2] * (rot[1][0] * rot[2][1] - rot[1][1] * rot[2][0]);
        }
        const bool flipWindingForNegDet = (det < 0.0f);
        const bool baseSwap = reverseCwToCcw ^ flipWindingForNegDet;

        auto xformVert = [&](const QrVertex &src) -> QrVertex
        {
            QrVertex dst = src;
            if (hasTransform)
            {
                dst.position[0] = rot[0][0] * src.position[0] + rot[1][0] * src.position[1] +
                                  rot[2][0] * src.position[2] + offset[0];
                dst.position[1] = rot[0][1] * src.position[0] + rot[1][1] * src.position[1] +
                                  rot[2][1] * src.position[2] + offset[1];
                dst.position[2] = rot[0][2] * src.position[0] + rot[1][2] * src.position[1] +
                                  rot[2][2] * src.position[2] + offset[2];
                TransformD3RowBasisNormalInverseTranspose(rot, src.normal, dst.normal);
            }
            if (!std::isfinite(dst.position[0]) || !std::isfinite(dst.position[1]) ||
                !std::isfinite(dst.position[2]))
            {
                dst.position[0] = dst.position[1] = dst.position[2] = 0.0f;
            }
            return dst;
        };

        if (matDef.IsOverlayOnly())
        {
            std::string overlayKey = matDef.name;
            if (knownAreaIndex >= 0)
            {
                overlayKey += '#';
                overlayKey += std::to_string(knownAreaIndex);
            }
            else if (indexCount > 0 && indices[0] < vertCount)
            {
                const QrVertex v0 = xformVert(verts[indices[0]]);
                const int gx = static_cast<int>(std::floor(v0.position[0] / 512.0f));
                const int gy = static_cast<int>(std::floor(v0.position[1] / 512.0f));
                const int gz = static_cast<int>(std::floor(v0.position[2] / 512.0f));
                overlayKey += "@cell:" + std::to_string(gx) + "," + std::to_string(gy) + "," +
                              std::to_string(gz);
            }
            EditorOverlaySurface &ov = AcquireOverlaySurface(matDef, overlayKey);
            EditorSurface &proxy = AcquireSceneSurface(matDef, true);
            const size_t copies = matDef.twoSided ? 2u : 1u;
            for (size_t pass = 0; pass < copies; ++pass)
            {
                const bool negate = (pass == 1u);
                const bool swapTri = baseSwap ^ negate;
                for (size_t t = 0; t + 2 < indexCount; t += 3)
                {
                    const uint32_t rawIdx[3] = {
                        indices[t + 0],
                        indices[t + (swapTri ? 2 : 1)],
                        indices[t + (swapTri ? 1 : 2)],
                    };
                    if (rawIdx[0] >= vertCount || rawIdx[1] >= vertCount || rawIdx[2] >= vertCount)
                    {
                        continue;
                    }
                    const uint32_t outBase = static_cast<uint32_t>(ov.vertices.size());
                    QrVertex triVerts[3];
                    float centroid[3] = { 0.0f, 0.0f, 0.0f };
                    float avgNormal[3] = { 0.0f, 0.0f, 0.0f };
                    for (int k = 0; k < 3; ++k)
                    {
                        QrVertex v = xformVert(verts[rawIdx[k]]);
                        if (negate)
                        {
                            v.normal[0] = -v.normal[0];
                            v.normal[1] = -v.normal[1];
                            v.normal[2] = -v.normal[2];
                        }
                        if (knownAreaIndex >= 0)
                        {
                            v.cluster = LeafToCluster(m_scene.worldClusters, knownAreaIndex + 1);
                        }
                        ov.vertices.push_back(v);
                        ov.indices.push_back(outBase + static_cast<uint32_t>(k));

                        triVerts[k] = v;
                        centroid[0] += v.position[0] * (1.0f / 3.0f);
                        centroid[1] += v.position[1] * (1.0f / 3.0f);
                        centroid[2] += v.position[2] * (1.0f / 3.0f);
                        avgNormal[0] += v.normal[0];
                        avgNormal[1] += v.normal[1];
                        avgNormal[2] += v.normal[2];
                    }

                    const float e1[3] = {
                        triVerts[1].position[0] - triVerts[0].position[0],
                        triVerts[1].position[1] - triVerts[0].position[1],
                        triVerts[1].position[2] - triVerts[0].position[2],
                    };
                    const float e2[3] = {
                        triVerts[2].position[0] - triVerts[0].position[0],
                        triVerts[2].position[1] - triVerts[0].position[1],
                        triVerts[2].position[2] - triVerts[0].position[2],
                    };
                    float geoN[3]{};
                    Cross3(e1, e2, geoN);
                    const bool validGeoN = (Dot3(geoN, geoN) >= 1e-8f);
                    if (Dot3(avgNormal, avgNormal) < 1e-8f)
                    {
                        if (!validGeoN)
                        {
                            continue;
                        }
                        avgNormal[0] = geoN[0];
                        avgNormal[1] = geoN[1];
                        avgNormal[2] = geoN[2];
                    }
                    Normalize3(avgNormal);
                    if (Dot3(geoN, avgNormal) < -1e-4f)
                    {
                        std::swap(triVerts[1], triVerts[2]);
                    }

                    // Offset only the editor pick proxy slightly outward along its normal so
                    // coplanar decals win 3D viewport LMB picking before enabled == false.
                    constexpr float kOverlayPickBiasUnits = 0.05f;
                    for (int k = 0; k < 3; ++k)
                    {
                        triVerts[k].position[0] += avgNormal[0] * kOverlayPickBiasUnits;
                        triVerts[k].position[1] += avgNormal[1] * kOverlayPickBiasUnits;
                        triVerts[k].position[2] += avgNormal[2] * kOverlayPickBiasUnits;
                    }

                    const uint32_t cluster =
                        (knownAreaIndex >= 0)
                            ? LeafToCluster(m_scene.worldClusters, knownAreaIndex + 1)
                            : ResolvePointClusterFromScene(m_scene, centroid, avgNormal);
                    AppendCheckedFaceToSurface(proxy, triVerts, avgNormal, cluster);
                }
            }
            return;
        }

        EditorSurface &surf = AcquireSceneSurface(matDef, false);
        const size_t copies = matDef.twoSided ? 2u : 1u;

        for (size_t pass = 0; pass < copies; ++pass)
        {
            const bool negate = (pass == 1u);
            const bool swapTri = baseSwap ^ negate;
            for (size_t t = 0; t + 2 < indexCount; t += 3)
            {
                const uint32_t rawIdx[3] = {
                    indices[t + 0],
                    indices[t + (swapTri ? 2 : 1)],
                    indices[t + (swapTri ? 1 : 2)],
                };
                if (rawIdx[0] >= vertCount || rawIdx[1] >= vertCount || rawIdx[2] >= vertCount)
                {
                    continue;
                }

                QrVertex triVerts[3];
                float centroid[3] = { 0.0f, 0.0f, 0.0f };
                float avgNormal[3] = { 0.0f, 0.0f, 0.0f };
                for (int k = 0; k < 3; ++k)
                {
                    triVerts[k] = xformVert(verts[rawIdx[k]]);
                    if (negate)
                    {
                        triVerts[k].normal[0] = -triVerts[k].normal[0];
                        triVerts[k].normal[1] = -triVerts[k].normal[1];
                        triVerts[k].normal[2] = -triVerts[k].normal[2];
                    }
                    centroid[0] += triVerts[k].position[0] * (1.0f / 3.0f);
                    centroid[1] += triVerts[k].position[1] * (1.0f / 3.0f);
                    centroid[2] += triVerts[k].position[2] * (1.0f / 3.0f);
                    avgNormal[0] += triVerts[k].normal[0];
                    avgNormal[1] += triVerts[k].normal[1];
                    avgNormal[2] += triVerts[k].normal[2];
                }
                Normalize3(avgNormal);

                if (matDef.IsLitDiffuseCutoutDecal())
                {
                    constexpr float kCutoutDecalBiasUnits = 0.04f;
                    for (int k = 0; k < 3; ++k)
                    {
                        triVerts[k].position[0] += avgNormal[0] * kCutoutDecalBiasUnits;
                        triVerts[k].position[1] += avgNormal[1] * kCutoutDecalBiasUnits;
                        triVerts[k].position[2] += avgNormal[2] * kCutoutDecalBiasUnits;
                    }
                }

                // Ensure CCW geometric winding matches vertex normals
                const float e1[3] = {
                    triVerts[1].position[0] - triVerts[0].position[0],
                    triVerts[1].position[1] - triVerts[0].position[1],
                    triVerts[1].position[2] - triVerts[0].position[2],
                };
                const float e2[3] = {
                    triVerts[2].position[0] - triVerts[0].position[0],
                    triVerts[2].position[1] - triVerts[0].position[1],
                    triVerts[2].position[2] - triVerts[0].position[2],
                };
                float geoN[3]{};
                Cross3(e1, e2, geoN);
                if (Dot3(geoN, avgNormal) < -1e-4f)
                {
                    std::swap(triVerts[1], triVerts[2]);
                }

                const uint32_t cluster =
                    (knownAreaIndex >= 0)
                        ? LeafToCluster(m_scene.worldClusters, knownAreaIndex + 1)
                        : ResolvePointClusterFromScene(m_scene, centroid, avgNormal);

                if (matDef.isSky && knownAreaIndex < 0)
                {
                    SetD3ClusterSkyVisBit(m_scene.worldClusters.skyVis, cluster);
                }

                AppendCheckedFaceToSurface(surf, triVerts, avgNormal, cluster);

                const uint32_t sceneBase = static_cast<uint32_t>(m_scene.vertices.size());
                for (int k = 0; k < 3; ++k)
                {
                    triVerts[k].cluster = cluster;
                    m_scene.vertices.push_back(triVerts[k]);
                    m_scene.indices.push_back(sceneBase + static_cast<uint32_t>(k));
                    ExpandSceneBounds(triVerts[k].position);
                }
            }
        }
    }

    void AllocateSkyFlags(size_t clusterCount) { m_areaHasSky.assign(clusterCount, 0u); }
    const std::vector<uint8_t> &SkyClusters() const { return m_areaHasSky; }

private:
    static EditorSurfaceKind ClassifySurfaceKind(const D3MaterialDef &matDef)
    {
        if (matDef.isSky)
        {
            return EditorSurfaceKind::Sky;
        }
        if (matDef.isWater)
        {
            return EditorSurfaceKind::Water;
        }
        if (matDef.hasAlphaTest || matDef.IsLitDiffuseCutoutDecal())
        {
            return EditorSurfaceKind::Fence;
        }
        return EditorSurfaceKind::Opaque;
    }

    EditorSurface &AcquireSceneSurface(const D3MaterialDef &matDef, bool isOverlayProxy)
    {
        const auto it = m_surfIndexByMat.find(matDef.name);
        if (it != m_surfIndexByMat.end())
        {
            return m_scene.surfaces[it->second];
        }
        EditorSurface surf;
        surf.textureName = matDef.name;
        surf.texture = EnsureMaterialTexture(matDef);
        surf.kind = ClassifySurfaceKind(matDef);
        surf.hasAuthoredNormals = true;
        surf.isCutoutUnderlay = !isOverlayProxy && matDef.hasAlphaTest;
        surf.isOverlayOnly = isOverlayProxy;
        const size_t idx = m_scene.surfaces.size();
        m_scene.surfaces.push_back(std::move(surf));
        m_surfIndexByMat[matDef.name] = idx;
        return m_scene.surfaces[idx];
    }

    EditorOverlaySurface &AcquireOverlaySurface(const D3MaterialDef &matDef,
                                                const std::string &overlayKey)
    {
        const auto it = m_overlayIndexByKey.find(overlayKey);
        if (it != m_overlayIndexByKey.end())
        {
            return m_scene.overlaySurfaces[it->second];
        }
        const EditorTexture *cachedTex = nullptr;
        const auto texIt = m_texIndexByMat.find(matDef.name);
        if (texIt != m_texIndexByMat.end() && texIt->second >= 0 &&
            static_cast<size_t>(texIt->second) < m_scene.textures.size())
        {
            cachedTex = &m_scene.textures[static_cast<size_t>(texIt->second)];
        }
        EditorOverlaySurface ov;
        ov.shaderName = matDef.name;
        ov.twoSided = matDef.twoSided;
        if (cachedTex != nullptr && !cachedTex->shaderStages.empty())
        {
            ov.stages = cachedTex->shaderStages;
        }
        else
        {
            ov.stages.push_back(BuildD3OverlayStage(m_assets, matDef, cachedTex));
        }
        ov.baseStageIndex = 0u;
        ov.firstOverlayStage = 0u;
        ov.endOverlayStage = ov.stages.size();
        const size_t idx = m_scene.overlaySurfaces.size();
        m_scene.overlaySurfaces.push_back(std::move(ov));
        m_overlayIndexByKey[overlayKey] = idx;
        return m_scene.overlaySurfaces[idx];
    }

    void ExpandSceneBounds(const float p[3])
    {
        if (!m_scene.hasBounds)
        {
            m_scene.hasBounds = true;
            std::memcpy(m_scene.boundsMin, p, sizeof(float) * 3);
            std::memcpy(m_scene.boundsMax, p, sizeof(float) * 3);
            return;
        }
        for (int a = 0; a < 3; ++a)
        {
            m_scene.boundsMin[a] = std::min(m_scene.boundsMin[a], p[a]);
            m_scene.boundsMax[a] = std::max(m_scene.boundsMax[a], p[a]);
        }
    }

    EditorScene &m_scene;
    const EditorAssetSource *m_assets = nullptr;
    std::shared_ptr<const D3MaterialLibrary> m_matLib;
    std::unordered_map<std::string, int32_t> m_texIndexByMat;
    std::unordered_map<std::string, size_t> m_surfIndexByMat;
    std::unordered_map<std::string, size_t> m_overlayIndexByKey;
    std::vector<uint8_t> m_areaHasSky;
};

void BuildWorldClustersFromProc(const ProcParsedData &proc, EditorScene &scene)
{
    int32_t totalAreas = proc.numAreas;
    if (!proc.nodes.empty() && totalAreas == 0)
    {
        totalAreas = 1;
    }
    if (totalAreas <= 0)
    {
        return;
    }

    const uint32_t rawLeafCount = static_cast<uint32_t>(totalAreas + 1);
    const uint32_t cappedClusterCount =
        std::min<uint32_t>(kMaxWorldClusters, rawLeafCount + 1u);

    EditorWorldClusters &wc = scene.worldClusters;
    wc.numLeafs = rawLeafCount;
    wc.mins.assign(cappedClusterCount, QrFloat3D{ { 1e30f, 1e30f, 1e30f } });
    wc.maxs.assign(cappedClusterCount, QrFloat3D{ { -1e30f, -1e30f, -1e30f } });
    wc.flags.assign(cappedClusterCount, 0u);
    wc.contents.assign(rawLeafCount, -1); // CONTENTS_EMPTY
    wc.leafCluster.resize(rawLeafCount);
    wc.skyVis.assign((cappedClusterCount + 7u) / 8u, 0u);

    wc.contents[0] = -2; // CONTENTS_SOLID
    wc.leafCluster[0] = 0u;
    wc.flags[0] = QR_WORLD_CLUSTER_SOLID_BIT;
    wc.flags[cappedClusterCount - 1u] = QR_WORLD_CLUSTER_SOLID_BIT;

    const uint32_t usableNonSolidMax = cappedClusterCount - 2u;
    for (uint32_t leaf = 1u; leaf < rawLeafCount; ++leaf)
    {
        if (leaf <= usableNonSolidMax)
        {
            wc.leafCluster[leaf] = leaf;
        }
        else
        {
            wc.leafCluster[leaf] = 1u + ((leaf - 1u) % std::max(1u, usableNonSolidMax));
        }
    }

    float allMin[3] = { 1e30f, 1e30f, 1e30f };
    float allMax[3] = { -1e30f, -1e30f, -1e30f };
    bool anyAreaVert = false;
    std::vector<bool> clusterHasVert(cappedClusterCount, false);

    for (const ProcModel &m : proc.models)
    {
        if (m.areaIndex < 0)
        {
            continue;
        }
        const uint32_t cluster = LeafToCluster(wc, m.areaIndex + 1);
        for (const ProcSurface &surf : m.surfaces)
        {
            for (const ProcVertex &pv : surf.verts)
            {
                anyAreaVert = true;
                clusterHasVert[cluster] = true;
                for (int a = 0; a < 3; ++a)
                {
                    allMin[a] = std::min(allMin[a], pv.pos[a]);
                    allMax[a] = std::max(allMax[a], pv.pos[a]);
                    wc.mins[cluster].data[a] = std::min(wc.mins[cluster].data[a], pv.pos[a]);
                    wc.maxs[cluster].data[a] = std::max(wc.maxs[cluster].data[a], pv.pos[a]);
                }
            }
        }
    }

    if (!anyAreaVert)
    {
        allMin[0] = allMin[1] = allMin[2] = -64.0f;
        allMax[0] = allMax[1] = allMax[2] = 64.0f;
    }

    for (uint32_t c = 0; c < cappedClusterCount; ++c)
    {
        if (!clusterHasVert[c] || c == 0u || c == cappedClusterCount - 1u)
        {
            std::memcpy(wc.mins[c].data, allMin, sizeof(allMin));
            std::memcpy(wc.maxs[c].data, allMax, sizeof(allMax));
        }
    }
}

void FinalizeSkyClusterVisibility(const ProcParsedData &proc, const std::vector<uint8_t> &areaSkyFlags,
                                  EditorWorldClusters &wc)
{
    if (wc.skyVis.empty())
    {
        return;
    }
    bool anySky = false;
    for (size_t i = 1; i < areaSkyFlags.size() && i < wc.leafCluster.size(); ++i)
    {
        if (areaSkyFlags[i])
        {
            const uint32_t c = wc.leafCluster[i];
            SetD3ClusterSkyVisBit(wc.skyVis, c);
            anySky = true;
            const size_t areaIdx = i - 1u;
            if (areaIdx < proc.areaAdjacency.size())
            {
                for (int32_t adjArea : proc.areaAdjacency[areaIdx])
                {
                    if (adjArea >= 0 && static_cast<size_t>(adjArea + 1) < wc.leafCluster.size())
                    {
                        SetD3ClusterSkyVisBit(wc.skyVis,
                                              wc.leafCluster[static_cast<size_t>(adjArea + 1)]);
                    }
                }
            }
        }
    }
    // Cluster 0 holds fallback/unclustered geometry; on maps with sky surfaces it keeps sky
    // visibility so unclustered outdoor geometry still sees the sky, while completely indoor
    // maps stay all-zero.
    if (anySky)
    {
        SetD3ClusterSkyVisBit(wc.skyVis, 0u);
    }
}

void ResolveDoom3LightTransform(const MapEntity &ent, float outBasePos[3], float outRot[3][3],
                                bool &outHasRot, float outOffset[3], bool &outHasOffset)
{
    const std::string originStr =
        (ent.Has("light_origin") && !ent.Get("light_origin").empty()) ? ent.Get("light_origin")
                                                                     : ent.Get("origin");
    ParseVec3String(originStr, outBasePos, 0.0f, 0.0f, 0.0f);
    outHasRot = ParseDoom3RotationOrAngle(ent, outRot, true);

    outOffset[0] = outOffset[1] = outOffset[2] = 0.0f;
    outHasOffset = false;
    const std::string centerStr = ent.Get("light_center");
    if (!centerStr.empty())
    {
        float localCenter[3]{};
        ParseVec3String(centerStr, localCenter, 0.0f, 0.0f, 0.0f);
        if (outHasRot)
        {
            for (int j = 0; j < 3; ++j)
            {
                outOffset[j] = outRot[0][j] * localCenter[0] + outRot[1][j] * localCenter[1] +
                               outRot[2][j] * localCenter[2];
            }
        }
        else
        {
            std::memcpy(outOffset, localCenter, sizeof(localCenter));
        }
        if (Dot3(outOffset, outOffset) > 1e-4f)
        {
            outHasOffset = true;
        }
    }
}

std::string DictGetStr(const std::unordered_map<std::string, std::string> &dict, const char *key)
{
    const auto it = dict.find(key);
    return it != dict.end() ? it->second : std::string();
}

bool ContainsInsensitiveProc(const std::string &hay, const char *needle)
{
    return ToLowerAscii(hay).find(needle) != std::string::npos;
}

bool IsDynamicD3LightEntity(const MapEntity &ent,
                            const std::unordered_map<std::string, std::string> &resolvedDict,
                            const std::unordered_set<std::string> &targetedNames,
                            const std::unordered_set<std::string> &scriptNames)
{
    if (!ent.Get("bind").empty())
    {
        return true;
    }
    const std::string healthStr = DictGetStr(resolvedDict, "health");
    if (!healthStr.empty() && std::atoi(healthStr.c_str()) > 0)
    {
        return true;
    }
    if (!DictGetStr(resolvedDict, "broken").empty())
    {
        return true;
    }
    const std::string sShader = DictGetStr(resolvedDict, "s_shader");
    if (!sShader.empty())
    {
        return true;
    }
    const std::string tex = ent.Get("texture");
    if (ContainsInsensitiveProc(tex, "flicker") || ContainsInsensitiveProc(tex, "strobe") ||
        ContainsInsensitiveProc(tex, "pulse") || ContainsInsensitiveProc(tex, "breakable") ||
        ContainsInsensitiveProc(sShader, "flicker") || ContainsInsensitiveProc(sShader, "strobe") ||
        ContainsInsensitiveProc(sShader, "pulse") || ContainsInsensitiveProc(sShader, "breakable"))
    {
        return true;
    }
    const std::string nm = ToLowerAscii(ent.Get("name"));
    return !nm.empty() && (targetedNames.count(nm) != 0u || scriptNames.count(nm) != 0u);
}

std::unordered_map<std::string, std::string> ResolveMapEntityDict(
    const MapEntity &ent, const std::shared_ptr<const D3DeclLibrary> &declLib)
{
    if (!declLib)
    {
        return ent.kv;
    }
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(ent.kv.size());
    for (const auto &kv : ent.kv)
    {
        pairs.emplace_back(kv.first, kv.second);
    }
    return declLib->ResolveEntityDict(ent.Get("classname"), pairs);
}

void AppendLightFromEntity(const MapEntity &ent, const EditorScene &scene,
                           const std::shared_ptr<const D3MaterialLibrary> &matLib,
                           const std::shared_ptr<const D3DeclLibrary> &declLib,
                           const std::unordered_set<std::string> &targetedNames,
                           const std::unordered_set<std::string> &scriptNames,
                           std::vector<EditorLight> &outLights)
{
    if (ent.Get("start_off") == "1" || ent.Get("hide") == "1" || ent.Get("parallel") == "1")
    {
        return;
    }

    const std::string texNorm = NormalizeD3MaterialName(ent.Get("texture"));
    const D3MaterialDef *matDef = (matLib && !texNorm.empty()) ? matLib->Find(texNorm) : nullptr;
    if (texNorm.rfind("fogs/", 0) == 0 ||
        (matDef && (matDef->isFogLight || matDef->isBlendLight || matDef->spectrum != 0)))
    {
        return;
    }

    const bool isAmbient =
        (matDef && matDef->isAmbientLight) || texNorm.find("ambient") != std::string::npos;
    const float ambientFactor = isAmbient ? 0.28f : 1.0f;

    float tint[3] = { 1.0f, 1.0f, 1.0f };
    if (ent.Has("_color"))
    {
        ParseVec3String(ent.Get("_color"), tint, 1.0f, 1.0f, 1.0f);
    }
    const float maxCh = std::max({ tint[0], tint[1], tint[2], 0.0f });
    if (maxCh < 1e-4f)
    {
        return;
    }
    const float normTint[3] = {
        std::max(0.0f, tint[0]) / maxCh,
        std::max(0.0f, tint[1]) / maxCh,
        std::max(0.0f, tint[2]) / maxCh,
    };

    const bool hasTarget = ent.Has("light_target") && !ent.Get("light_target").empty();
    const bool hasRight = ent.Has("light_right") && !ent.Get("light_right").empty();
    const bool hasUp = ent.Has("light_up") && !ent.Get("light_up").empty();
    if ((hasTarget || hasRight || hasUp) != (hasTarget && hasRight && hasUp))
    {
        return;
    }

    const std::unordered_map<std::string, std::string> resolvedDict =
        ResolveMapEntityDict(ent, declLib);

    EditorLight light;
    light.className = "light";
    light.entityName = ent.Get("name");
    light.dynamicEntity = IsDynamicD3LightEntity(ent, resolvedDict, targetedNames, scriptNames);

    float rot[3][3]{};
    bool hasRot = false;
    float centerOffset[3]{};
    bool hasCenterOffset = false;
    ResolveDoom3LightTransform(ent, light.position, rot, hasRot, centerOffset, hasCenterOffset);
    SetEditorLightTint(light, normTint);

    if (hasTarget && hasRight && hasUp)
    {
        float tgt[3]{};
        float rightVec[3]{};
        float upVec[3]{};
        ParseVec3String(ent.Get("light_target"), tgt);
        ParseVec3String(ent.Get("light_right"), rightVec);
        ParseVec3String(ent.Get("light_up"), upVec);

        float dir[3] = { tgt[0], tgt[1], tgt[2] };
        if (hasRot)
        {
            for (int j = 0; j < 3; ++j)
            {
                dir[j] = rot[0][j] * tgt[0] + rot[1][j] * tgt[1] + rot[2][j] * tgt[2];
            }
        }
        const float targetLen = std::sqrt(Dot3(dir, dir));
        if (targetLen > 1e-6f && std::isfinite(targetLen))
        {
            const float inv = 1.0f / targetLen;
            dir[0] *= inv;
            dir[1] *= inv;
            dir[2] *= inv;
        }
        else
        {
            dir[0] = 1.0f;
            dir[1] = 0.0f;
            dir[2] = 0.0f;
        }

        const float rightLen = std::sqrt(Dot3(rightVec, rightVec));
        const float upLen = std::sqrt(Dot3(upVec, upVec));
        const float coneExtent = std::max(rightLen, upLen);
        constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
        const float outerDeg = std::clamp(
            std::atan2(std::max(1.0f, coneExtent), std::max(1.0f, targetLen)) * kRadToDeg,
            5.0f, 83.0f);
        const float innerDeg = outerDeg * 0.65f;
        const float reachM = std::max(64.0f, targetLen) / kEditorUnitsPerMeter;

        light.spot = true;
        std::memcpy(light.direction, dir, sizeof(dir));
        light.angleInner = innerDeg;
        light.angleOuter = outerDeg;
        ClampEditorLightCone(light);
        light.radius = std::clamp(targetLen * 0.015f, 1.2f, 5.6f);
        SetEditorLightIntensity(light, 6.0f * reachM * reachM * maxCh * ambientFactor);
    }
    else
    {
        std::memcpy(light.offset, centerOffset, sizeof(centerOffset));
        light.hasOffset = hasCenterOffset;

        float lightRadiusVec[3]{};
        const std::string radiusStr = ent.Get("light_radius");
        if (!radiusStr.empty())
        {
            ParseVec3String(radiusStr, lightRadiusVec, 300.0f, 300.0f, 300.0f);
        }
        else
        {
            const float r = ent.Has("light") ? std::strtof(ent.Get("light").c_str(), nullptr) : 300.0f;
            lightRadiusVec[0] = lightRadiusVec[1] = lightRadiusVec[2] = (r > 0.0f ? r : 300.0f);
        }
        const float avgRadius = std::max(
            16.0f, (std::fabs(lightRadiusVec[0]) + std::fabs(lightRadiusVec[1]) +
                    std::fabs(lightRadiusVec[2])) /
                       3.0f);
        const float avgRMeters = avgRadius / kEditorUnitsPerMeter;
        light.radius = std::clamp(avgRadius * 0.03f, 1.6f, 7.2f);
        SetEditorLightIntensity(light, 5.0f * avgRMeters * avgRMeters * maxCh * ambientFactor);
    }

    const float effPos[3] = {
        light.position[0] + (light.hasOffset ? light.offset[0] : 0.0f),
        light.position[1] + (light.hasOffset ? light.offset[1] : 0.0f),
        light.position[2] + (light.hasOffset ? light.offset[2] : 0.0f),
    };
    light.cluster = ResolveEditorLightCluster(scene, effPos);
    outLights.push_back(light);
}

bool IsDoom3MapLightEntity(const MapEntity &ent)
{
    const std::string cls = ToLowerAscii(ent.Get("classname"));
    if (cls == "light")
    {
        return true;
    }
    if (cls.rfind("light_", 0) != 0)
    {
        return false;
    }
    return ent.Has("light_radius") || ent.Has("light") || ent.Has("light_target") ||
           ent.Has("light_center") || ent.Has("light_origin");
}

void AppendLightsFromEntities(const std::vector<MapEntity> &entities, const EditorScene &scene,
                              const std::shared_ptr<const D3MaterialLibrary> &matLib,
                              const std::shared_ptr<const D3DeclLibrary> &declLib,
                              const std::unordered_set<std::string> &targetedNames,
                              const std::unordered_set<std::string> &scriptNames,
                              std::vector<EditorLight> &outLights)
{
    for (const MapEntity &ent : entities)
    {
        if (IsDoom3MapLightEntity(ent))
        {
            AppendLightFromEntity(ent, scene, matLib, declLib, targetedNames, scriptNames,
                                  outLights);
        }
    }
}

// Map FX points (func_emitter / func_fx / func_smoke) shown in the editor's FX marker list so
// each one can be replaced with an authored emitter preset.
void AppendD3FxMarkers(const std::vector<MapEntity> &entities, EditorScene &scene)
{
    scene.spriteMarkers.clear();
    for (const MapEntity &ent : entities)
    {
        const std::string cls = ToLowerAscii(ent.Get("classname"));
        std::string asset;
        if (cls == "func_emitter")
        {
            asset = ent.Get("model");
        }
        else if (cls == "func_fx")
        {
            asset = ent.Get("fx");
        }
        else if (cls == "func_smoke")
        {
            asset = ent.Get("smoke");
        }
        else
        {
            continue;
        }
        if (asset.empty() || !ent.Has("origin"))
        {
            continue;
        }

        EditorSpriteMarker marker;
        marker.className = ent.Get("classname");
        marker.spriteModel = asset;
        marker.groupTag = asset;
        ParseVec3String(ent.Get("origin"), marker.origin);

        float rot[3][3];
        if (ParseDoom3RotationOrAngle(ent, rot))
        {
            // Local Z (up) axis is the emission direction.
            marker.direction[0] = rot[2][0];
            marker.direction[1] = rot[2][1];
            marker.direction[2] = rot[2][2];
        }
        scene.spriteMarkers.push_back(std::move(marker));
    }
}

void PopulateProcGeometryFromVerts(const ProcSurface &surf, std::vector<QrVertex> &outVerts)
{
    outVerts.resize(surf.verts.size());
    for (size_t i = 0; i < surf.verts.size(); ++i)
    {
        const ProcVertex &pv = surf.verts[i];
        QrVertex &v = outVerts[i];
        v = QrVertex{};
        v.position[0] = pv.pos[0];
        v.position[1] = pv.pos[1];
        v.position[2] = pv.pos[2];
        v.normal[0] = pv.normal[0];
        v.normal[1] = pv.normal[1];
        v.normal[2] = pv.normal[2];
        v.texCoord[0] = pv.uv[0];
        v.texCoord[1] = pv.uv[1];
        v.packedColor = 0xFFFFFFFFu;
    }
}

bool IsScriptIdentStart(unsigned char ch)
{
    return std::isalpha(ch) != 0 || ch == '_';
}

bool IsScriptIdentChar(unsigned char ch)
{
    return std::isalnum(ch) != 0 || ch == '_';
}

void ScanScriptEntityTokens(const std::vector<uint8_t> &bytes,
                            std::unordered_set<std::string> &outNames,
                            std::vector<std::string> *outIncludes = nullptr)
{
    const size_t n = bytes.size();
    const char *raw = reinterpret_cast<const char *>(bytes.data());
    for (size_t i = 0; i < n; ++i)
    {
        const unsigned char ch = bytes[i];
        if (ch == '/' && i + 1 < n)
        {
            if (bytes[i + 1] == '/')
            {
                i += 2;
                while (i < n && bytes[i] != '\n')
                {
                    ++i;
                }
                continue;
            }
            if (bytes[i + 1] == '*')
            {
                i += 2;
                while (i + 1 < n && !(bytes[i] == '*' && bytes[i + 1] == '/'))
                {
                    ++i;
                }
                i = (i + 1 < n) ? (i + 1) : n;
                continue;
            }
        }

        if (outIncludes != nullptr && ch == '#' && i + 8 < n &&
            (i == 0 || !IsScriptIdentChar(bytes[i - 1])) &&
            StartsWithInsensitive(std::string_view(raw + i, n - i), "#include") &&
            std::isspace(static_cast<unsigned char>(bytes[i + 8])))
        {
            size_t k = i + 8;
            while (k < n && (bytes[k] == ' ' || bytes[k] == '\t' || bytes[k] == '\r'))
            {
                ++k;
            }
            if (k < n && bytes[k] == '"')
            {
                ++k;
                const size_t start = k;
                while (k < n && bytes[k] != '"' && bytes[k] != '\n' && bytes[k] != '\r')
                {
                    ++k;
                }
                if (k < n && bytes[k] == '"' && k > start)
                {
                    std::string inc = NormalizeEditorAssetPath(std::string(raw + start, k - start));
                    if (!inc.empty())
                    {
                        outIncludes->push_back(std::move(inc));
                    }
                }
                i = k;
                continue;
            }
        }

        if (ch == '"')
        {
            ++i;
            while (i < n && bytes[i] != '"' && bytes[i] != '\n')
            {
                if (bytes[i] == '\\' && i + 1 < n)
                {
                    ++i;
                }
                ++i;
            }
            continue;
        }

        if (ch != '$' || i + 1 >= n)
        {
            continue;
        }
        size_t j = i + 1;
        while (j < n && IsScriptIdentChar(bytes[j]))
        {
            ++j;
        }
        if (j > i + 1)
        {
            std::string lower = ToLowerAscii(std::string(raw + i + 1, j - (i + 1)));
            if (lower != "null" && lower != "null_entity" &&
                lower != "player1" && lower != "world")
            {
                outNames.insert(std::move(lower));
            }
        }
        i = j - 1;
    }
}

std::string ExtractMapStem(const std::string &sourceName)
{
    std::string norm = ToLowerAscii(NormalizeEditorAssetPath(sourceName));
    for (const char *ext : { ".proc", ".bsp" })
    {
        if (EndsWithInsensitive(norm, ext))
        {
            norm.resize(norm.size() - std::strlen(ext));
            break;
        }
    }
    const size_t slash = norm.find_last_of('/');
    return (slash != std::string::npos) ? norm.substr(slash + 1u) : norm;
}

std::string StripUnderscores(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s)
    {
        if (c != '_')
        {
            out.push_back(c);
        }
    }
    return out;
}

bool TryParseScriptNamespace(const std::string &val, std::string &outNs)
{
    const size_t sep = val.find("::");
    if (sep == std::string::npos || sep == 0 || sep + 2 >= val.size())
    {
        return false;
    }
    if (val.find("::", sep + 2) != std::string::npos)
    {
        return false;
    }
    auto isValidIdent = [](std::string_view part) -> bool {
        if (part.empty() || !IsScriptIdentStart(static_cast<unsigned char>(part[0])))
        {
            return false;
        }
        for (size_t i = 1; i < part.size(); ++i)
        {
            if (!IsScriptIdentChar(static_cast<unsigned char>(part[i])))
            {
                return false;
            }
        }
        return true;
    };
    const std::string_view nsView(val.data(), sep);
    const std::string_view fnView(val.data() + sep + 2, val.size() - (sep + 2));
    if (!isValidIdent(nsView) || !isValidIdent(fnView))
    {
        return false;
    }
    outNs = ToLowerAscii(std::string(nsView));
    return true;
}

std::unordered_set<std::string> CollectMapReferencedScriptNamespaces(
    const std::vector<MapEntity> &entities)
{
    std::unordered_set<std::string> out;
    std::string ns;
    for (const MapEntity &ent : entities)
    {
        for (const auto &kv : ent.kv)
        {
            if (TryParseScriptNamespace(kv.second, ns))
            {
                out.insert(ns);
            }
        }
    }
    return out;
}

bool HasUnderscoreDelimitedToken(const std::string &haystack, const std::string &token)
{
    if (token.empty() || haystack.size() < token.size())
    {
        return false;
    }
    size_t pos = 0;
    while ((pos = haystack.find(token, pos)) != std::string::npos)
    {
        const bool leftOk = (pos == 0 || haystack[pos - 1] == '_');
        const size_t endPos = pos + token.size();
        const bool rightOk = (endPos == haystack.size() || haystack[endPos] == '_');
        if (leftOk && rightOk)
        {
            return true;
        }
        pos += 1;
    }
    return false;
}

bool ShouldScanScriptForMap(const std::string &scriptPath,
                            const std::string &mapStem,
                            const std::string &compactMapStem,
                            const std::unordered_set<std::string> &referencedNamespaces)
{
    std::string lower = ToLowerAscii(NormalizeEditorAssetPath(scriptPath));
    if (!EndsWithInsensitive(lower, ".script"))
    {
        return false;
    }
    lower.resize(lower.size() - 7u);
    const size_t slash = lower.find_last_of('/');
    const std::string scriptStem =
        (slash != std::string::npos) ? lower.substr(slash + 1u) : lower;
    if (scriptStem.empty())
    {
        return false;
    }

    for (const std::string &ns : referencedNamespaces)
    {
        if (scriptStem == ns ||
            (scriptStem.size() > ns.size() &&
             scriptStem.compare(0, ns.size(), ns) == 0 &&
             scriptStem[ns.size()] == '_'))
        {
            return true;
        }
    }

    if (mapStem.empty())
    {
        return false;
    }

    const std::string prefixed = "map_" + mapStem;
    if (scriptStem == prefixed ||
        (scriptStem.size() > prefixed.size() &&
         scriptStem.compare(0, prefixed.size(), prefixed) == 0 &&
         scriptStem[prefixed.size()] == '_'))
    {
        return true;
    }

    if (scriptStem.rfind("map_", 0) == 0 && !compactMapStem.empty())
    {
        const std::string afterMap = scriptStem.substr(4u);
        if (StripUnderscores(afterMap) == compactMapStem)
        {
            return true;
        }
        if (afterMap.size() > compactMapStem.size() &&
            afterMap.compare(0, compactMapStem.size(), compactMapStem) == 0 &&
            afterMap[compactMapStem.size()] == '_')
        {
            return true;
        }
    }

    if (scriptStem.rfind("ai_", 0) == 0)
    {
        if (HasUnderscoreDelimitedToken(scriptStem, mapStem) ||
            (!compactMapStem.empty() && HasUnderscoreDelimitedToken(scriptStem, compactMapStem)))
        {
            return true;
        }
    }

    return false;
}

bool IsTargetLinkKey(const std::string &key)
{
    if (key == "bind" || key == "killtarget" || key == "target")
    {
        return true;
    }
    if (key.rfind("target", 0) == 0 && key.size() > 6)
    {
        for (size_t i = 6; i < key.size(); ++i)
        {
            if (!std::isdigit(static_cast<unsigned char>(key[i])))
            {
                return false;
            }
        }
        return true;
    }
    return false;
}

std::unordered_set<std::string> CollectTargetedEntityNames(const std::vector<MapEntity> &entities)
{
    std::unordered_set<std::string> out;
    for (const MapEntity &ent : entities)
    {
        for (const auto &kv : ent.kv)
        {
            if (!kv.second.empty() && IsTargetLinkKey(kv.first))
            {
                out.insert(ToLowerAscii(kv.second));
            }
        }
    }
    return out;
}

std::string ReplaceProcOrBspWithScript(const std::string &path)
{
    const std::string lower = ToLowerAscii(path);
    for (const char *ext : { ".proc", ".bsp" })
    {
        const size_t extLen = std::strlen(ext);
        const size_t dot = lower.rfind(ext);
        if (dot != std::string::npos && dot + extLen == lower.size())
        {
            std::string out = path;
            out.replace(dot, extLen, ".script");
            return out;
        }
    }
    return {};
}

std::unordered_set<std::string> CollectScriptReferencedEntityNames(
    const std::string &sourceName, const std::vector<MapEntity> &entities,
    const EditorSceneLoadOptions &options)
{
    std::unordered_set<std::string> out;
    std::unordered_set<std::string> visited;
    std::vector<std::string> pendingVfsPaths;
    std::vector<std::string> includesScratch;
    std::vector<uint8_t> bytes;

    auto enqueueVfs = [&](const std::string &rawPath) {
        const std::string norm = ToLowerAscii(NormalizeEditorAssetPath(rawPath));
        if (!norm.empty() && visited.insert(norm).second)
        {
            pendingVfsPaths.push_back(norm);
        }
    };

    auto scanBytes = [&](const std::vector<uint8_t> &buf) {
        if (buf.empty())
        {
            return;
        }
        includesScratch.clear();
        ScanScriptEntityTokens(buf, out, &includesScratch);
        for (const std::string &inc : includesScratch)
        {
            enqueueVfs(inc);
        }
    };

    // 1. Companion <map>.script (VFS path, maps/ suffix if absolute disk path, or disk file).
    const std::string companion = NormalizeEditorAssetPath(ReplaceProcOrBspWithScript(sourceName));
    bool loadedCompanion = false;
    if (!companion.empty() && options.assets)
    {
        if (options.assets->ReadFile(companion, bytes))
        {
            visited.insert(ToLowerAscii(companion));
            scanBytes(bytes);
            loadedCompanion = true;
        }
        else
        {
            const std::string lowerComp = ToLowerAscii(companion);
            const size_t mapsPos = lowerComp.rfind("maps/");
            if (mapsPos != std::string::npos)
            {
                const std::string relComp = companion.substr(mapsPos);
                if (options.assets->ReadFile(relComp, bytes))
                {
                    visited.insert(ToLowerAscii(relComp));
                    scanBytes(bytes);
                    loadedCompanion = true;
                }
            }
        }
    }
    if (!loadedCompanion)
    {
        const std::string diskScript = ReplaceProcOrBspWithScript(sourceName);
        std::error_code ec;
        if (!diskScript.empty() && std::filesystem::is_regular_file(diskScript, ec))
        {
            std::ifstream f(diskScript, std::ios::binary | std::ios::ate);
            if (f)
            {
                const std::streamoff sz = f.tellg();
                if (sz > 0)
                {
                    bytes.resize(static_cast<size_t>(sz));
                    f.seekg(0, std::ios::beg);
                    if (f.read(reinterpret_cast<char *>(bytes.data()), sz))
                    {
                        scanBytes(bytes);
                    }
                }
            }
        }
    }

    // 2. Narrowed map-relevant script/*.script files plus their transitive #includes.
    if (options.assets)
    {
        const std::string mapStem = ExtractMapStem(sourceName);
        const std::string compactMapStem = StripUnderscores(mapStem);
        const std::unordered_set<std::string> referencedNamespaces =
            CollectMapReferencedScriptNamespaces(entities);

        std::vector<EditorAssetCatalogEntry> scriptFiles;
        options.assets->ListFilesWithPrefixAndExtension("script/", ".script", scriptFiles);
        for (const EditorAssetCatalogEntry &entry : scriptFiles)
        {
            if (ShouldScanScriptForMap(entry.path, mapStem, compactMapStem, referencedNamespaces))
            {
                enqueueVfs(entry.path);
            }
        }

        while (!pendingVfsPaths.empty())
        {
            const std::string path = std::move(pendingVfsPaths.back());
            pendingVfsPaths.pop_back();
            if (options.assets->ReadFile(path, bytes) && !bytes.empty())
            {
                scanBytes(bytes);
            }
        }
    }
    return out;
}

bool HasEntityShaderParmKey(const MapEntity &ent)
{
    for (const auto &kv : ent.kv)
    {
        if (kv.first.rfind("shaderparm", 0) == 0)
        {
            return true;
        }
    }
    return false;
}

bool IsImmutableD3FuncStatic(const MapEntity &ent,
                             const std::unordered_set<std::string> &targetedNames,
                             const std::unordered_set<std::string> &scriptNames)
{
    if (ToLowerAscii(ent.Get("classname")) != "func_static")
    {
        return false;
    }
    if (ent.Get("model").empty() || ent.Get("inline") == "1" ||
        ent.Get("hide") == "1" || ent.Get("start_off") == "1")
    {
        return false;
    }
    if (!ent.Get("bind").empty() || !ent.Get("skin").empty() ||
        !ent.Get("referenceshader").empty() || !ent.Get("gui").empty() ||
        !ent.Get("gui2").empty() || !ent.Get("gui3").empty() ||
        HasEntityShaderParmKey(ent))
    {
        return false;
    }
    if (ent.Has("_color"))
    {
        float tint[3] = { 1.0f, 1.0f, 1.0f };
        ParseVec3String(ent.Get("_color"), tint, 1.0f, 1.0f, 1.0f);
        if (std::max({ tint[0], tint[1], tint[2] }) < 0.02f)
        {
            return false;
        }
    }
    const std::string nm = ToLowerAscii(ent.Get("name"));
    if (!nm.empty() && (targetedNames.count(nm) != 0 || scriptNames.count(nm) != 0))
    {
        return false;
    }
    return true;
}

struct D3ResolvedEntityVisual
{
    std::string className;
    std::string entityName;
    std::string modelKey;      // raw model key (for namedSubmodels lookup)
    std::string modelPath;     // resolved mesh path (.lwo/.ase/.md5mesh) or inline submodel key
    std::string skinName;
    std::string animName;
    std::string bindTarget;
    std::string bindJoint;
    bool isInlineProc = false;
    bool isExternalModel = false;
    bool isMd5Mesh = false;
    bool isVisual = false;
    bool isLightEntity = false;
    bool isDynamic = false;
    bool isBakeableStatic = false;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float d3Rot[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
    EditorEntityCategory category = EditorEntityCategory::Environment;
    std::unordered_map<std::string, std::string> dict;
};

std::string PickPreferredD3AnimAlias(const D3ModelDecl &decl)
{
    if (decl.anims.empty())
    {
        return {};
    }
    for (const D3ModelAnimDecl &a : decl.anims)
    {
        if (ToLowerAscii(a.alias) == "af_pose")
        {
            return a.alias;
        }
    }
    for (const D3ModelAnimDecl &a : decl.anims)
    {
        if (ToLowerAscii(a.alias) == "idle")
        {
            return a.alias;
        }
    }
    return decl.anims[0].alias;
}

void CopyTransposedD3Rot(const float d3Rot[3][3], float outColRot[3][3])
{
    for (int r = 0; r < 3; ++r)
    {
        for (int c = 0; c < 3; ++c)
        {
            outColRot[r][c] = d3Rot[c][r];
        }
    }
}

bool IsD3EditorIgnoredEntityClass(const std::string &cls)
{
    return cls == "worldspawn" || cls == "func_emitter" || cls == "func_fx" ||
           cls == "func_smoke" || StartsWithInsensitive(cls, "trigger_") ||
           StartsWithInsensitive(cls, "info_");
}

D3ResolvedEntityVisual ResolveD3EntityVisual(
    const MapEntity &ent,
    const std::unordered_map<std::string, const ProcModel *> &namedSubmodels,
    const std::shared_ptr<const D3DeclLibrary> &declLib,
    const std::shared_ptr<const D3MaterialLibrary> &matLib,
    const std::unordered_set<std::string> &targetedNames,
    const std::unordered_set<std::string> &scriptNames)
{
    D3ResolvedEntityVisual res;
    res.className = ent.Get("classname");
    const std::string cls = ToLowerAscii(res.className);
    res.entityName = ent.Get("name");
    res.bindTarget = ent.Get("bind");
    res.bindJoint = ent.Get("bindtojoint");
    res.isLightEntity = IsDoom3MapLightEntity(ent);
    res.dict = ResolveMapEntityDict(ent, declLib);
    res.category = ClassifyD3EntityCategory(res.className, res.dict);
    ParseVec3String(ent.Get("origin"), res.origin);
    ParseDoom3RotationOrAngle(ent, res.d3Rot);

    if (IsD3EditorIgnoredEntityClass(cls) || ent.Get("hide") == "1" || ent.Get("start_off") == "1")
    {
        return res;
    }

    const std::string entModel = ent.Get("model");
    const std::string dictModel = DictGetStr(res.dict, "model");
    res.modelKey = !entModel.empty() ? entModel : dictModel;
    res.skinName = ent.Get("skin");

    if (declLib && !res.modelKey.empty())
    {
        D3ModelDecl modelDecl;
        if (declLib->ResolveModelDecl(res.modelKey, modelDecl))
        {
            if (!modelDecl.mesh.empty())
            {
                res.modelPath = modelDecl.mesh;
            }
            if (res.skinName.empty() && !modelDecl.skin.empty())
            {
                res.skinName = modelDecl.skin;
            }
            res.animName = PickPreferredD3AnimAlias(modelDecl);
        }
    }
    if (res.modelPath.empty() && !res.modelKey.empty())
    {
        res.modelPath = NormalizeEditorAssetPath(res.modelKey);
    }

    if (!res.modelKey.empty())
    {
        const auto subIt = namedSubmodels.find(ToLowerAscii(res.modelKey));
        if (subIt != namedSubmodels.end())
        {
            bool hasVisible = false;
            for (const ProcSurface &ps : subIt->second->surfaces)
            {
                const D3MaterialDef def = matLib ? matLib->ResolveOrImplicit(ps.materialName)
                                                 : D3MaterialDef{ ps.materialName, ps.materialName };
                if (!def.IsHelperNoDraw())
                {
                    hasVisible = true;
                    break;
                }
            }
            if (hasVisible)
            {
                res.isInlineProc = true;
                res.isVisual = true;
            }
        }
    }
    if (!res.isVisual && !res.modelPath.empty())
    {
        const std::string normLower = ToLowerAscii(res.modelPath);
        if (EndsWithInsensitive(normLower, ".md5mesh"))
        {
            res.isExternalModel = true;
            res.isMd5Mesh = true;
            res.isVisual = true;
        }
        else if (EndsWithInsensitive(normLower, ".lwo") || EndsWithInsensitive(normLower, ".ase"))
        {
            res.isExternalModel = true;
            res.isVisual = true;
        }
    }

    if (!res.isVisual)
    {
        return res;
    }

    const std::string nm = ToLowerAscii(res.entityName);
    const bool isTargetedOrScripted =
        !nm.empty() && (targetedNames.count(nm) != 0u || scriptNames.count(nm) != 0u);
    const std::string healthStr = DictGetStr(res.dict, "health");
    const bool isBreakable =
        (!healthStr.empty() && std::atoi(healthStr.c_str()) > 0) ||
        !DictGetStr(res.dict, "broken").empty();
    const bool isDynamicLight =
        res.isLightEntity && IsDynamicD3LightEntity(ent, res.dict, targetedNames, scriptNames);

    const bool isStaticClass = (cls == "func_static") || res.isLightEntity;
    const bool hasInlineMerged = (ent.Get("inline") == "1");
    res.isBakeableStatic = isStaticClass && !hasInlineMerged && !res.isMd5Mesh &&
                           res.bindTarget.empty() && !isTargetedOrScripted && !isBreakable &&
                           !isDynamicLight && !HasEntityShaderParmKey(ent) &&
                           ent.Get("gui").empty() && ent.Get("gui2").empty() &&
                           ent.Get("gui3").empty();
    res.isDynamic = !res.isBakeableStatic;
    return res;
}

bool IsD3EntityClassDynamicOnlyForExternal(const std::string &clsLower)
{
    return StartsWithInsensitive(clsLower, "moveable_") ||
           StartsWithInsensitive(clsLower, "item_") ||
           StartsWithInsensitive(clsLower, "ammo_") ||
           StartsWithInsensitive(clsLower, "weapon_") ||
           StartsWithInsensitive(clsLower, "powerup_") ||
           StartsWithInsensitive(clsLower, "monster_") ||
           StartsWithInsensitive(clsLower, "char_") ||
           StartsWithInsensitive(clsLower, "npc_") ||
           StartsWithInsensitive(clsLower, "env_ragdoll") ||
           clsLower == "func_fracture";
}

bool IsD3EditorBakedExternalClass(const std::string &clsLower)
{
    return clsLower == "func_static" || clsLower == "func_mover" || clsLower == "func_door" ||
           clsLower == "func_rotating" || clsLower == "func_plat";
}

const D3ParsedModel &GetCachedExternalD3Model(
    const EditorAssetSource *assets, const std::string &normModel,
    std::unordered_map<std::string, D3ParsedModel> &cachedModels)
{
    auto cacheIt = cachedModels.find(normModel);
    if (cacheIt != cachedModels.end())
    {
        return cacheIt->second;
    }
    D3ParsedModel parsed;
    std::string modelErr;
    if (assets)
    {
        LoadD3ModelFromAssets(assets, normModel, parsed, modelErr);
    }
    return cachedModels.emplace(normModel, std::move(parsed)).first->second;
}

void BakeStaticMapEntities(
    const std::vector<MapEntity> &entities,
    const std::unordered_map<std::string, const ProcModel *> &namedSubmodels,
    const EditorSceneLoadOptions &options, const std::string &sourceName,
    bool includeAllInline, SceneBuilder *builder,
    std::vector<D3BakedStaticEntity> *outBaked,
    const std::shared_ptr<const D3DeclLibrary> &declLib = nullptr,
    std::vector<D3ResolvedEntityVisual> *outResolved = nullptr,
    std::vector<uint8_t> *outBakedFlags = nullptr,
    const std::shared_ptr<const D3MaterialLibrary> &matLib = nullptr)
{
    const std::unordered_set<std::string> targetedNames = CollectTargetedEntityNames(entities);
    const std::unordered_set<std::string> scriptNames =
        CollectScriptReferencedEntityNames(sourceName, entities, options);

    if (outResolved != nullptr)
    {
        outResolved->clear();
        outResolved->reserve(entities.size());
    }
    if (outBakedFlags != nullptr)
    {
        outBakedFlags->assign(entities.size(), 0u);
    }

    std::unordered_map<std::string, D3ParsedModel> cachedModels;
    std::vector<QrVertex> scratchVerts;
    for (size_t entIdx = 0u; entIdx < entities.size(); ++entIdx)
    {
        const MapEntity &ent = entities[entIdx];
        if (!includeAllInline)
        {
            if (!IsImmutableD3FuncStatic(ent, targetedNames, scriptNames))
            {
                continue;
            }
            const std::string modelKey = ent.Get("model");
            float origin[3]{};
            ParseVec3String(ent.Get("origin"), origin);
            float rot[3][3]{};
            ParseDoom3RotationOrAngle(ent, rot);

            const auto subIt = namedSubmodels.find(ToLowerAscii(modelKey));
            if (subIt != namedSubmodels.end())
            {
                if (builder)
                {
                    for (const ProcSurface &surf : subIt->second->surfaces)
                    {
                        PopulateProcGeometryFromVerts(surf, scratchVerts);
                        builder->AppendTriangles(surf.materialName, scratchVerts.data(),
                                                 scratchVerts.size(), surf.indices.data(),
                                                 surf.indices.size(), origin, rot, true, true, -1);
                    }
                }
                if (outBaked && !subIt->second->surfaces.empty())
                {
                    D3BakedStaticEntity baked;
                    baked.normalizedModel = NormalizeEditorAssetPath(modelKey);
                    std::memcpy(baked.origin, origin, sizeof(origin));
                    std::memcpy(baked.rot, rot, sizeof(rot));
                    outBaked->push_back(std::move(baked));
                }
                continue;
            }
            if (ent.Get("inline") == "1" || !options.assets)
            {
                continue;
            }
            const std::string normModel = NormalizeEditorAssetPath(modelKey);
            if (!EndsWithInsensitive(normModel, ".lwo") && !EndsWithInsensitive(normModel, ".ase"))
            {
                continue;
            }
            const D3ParsedModel &placedModel =
                GetCachedExternalD3Model(options.assets, normModel, cachedModels);
            if (builder)
            {
                for (const D3ParsedModelSection &sec : placedModel.sections)
                {
                    builder->AppendTriangles(sec.materialName, sec.vertices.data(),
                                             sec.vertices.size(), sec.indices.data(),
                                             sec.indices.size(), origin, rot, true, false, -1);
                }
            }
            if (outBaked && !placedModel.sections.empty())
            {
                D3BakedStaticEntity baked;
                baked.normalizedModel = normModel;
                std::memcpy(baked.origin, origin, sizeof(origin));
                std::memcpy(baked.rot, rot, sizeof(rot));
                outBaked->push_back(std::move(baked));
            }
            continue;
        }

        D3ResolvedEntityVisual vis =
            ResolveD3EntityVisual(ent, namedSubmodels, declLib, matLib, targetedNames, scriptNames);
        if (outResolved != nullptr)
        {
            outResolved->push_back(std::move(vis));
        }
    }

    if (!includeAllInline || outResolved == nullptr)
    {
        return;
    }

    std::unordered_map<std::string, size_t> nameToIdx;
    nameToIdx.reserve(entities.size());
    for (size_t i = 0u; i < entities.size(); ++i)
    {
        const std::string nm = ToLowerAscii(entities[i].Get("name"));
        if (!nm.empty())
        {
            nameToIdx.emplace(nm, i);
        }
    }

    auto hasDynamicBindAncestor = [&](size_t startIdx) -> bool {
        size_t cur = startIdx;
        std::unordered_set<size_t> visited;
        while (visited.insert(cur).second)
        {
            const D3ResolvedEntityVisual &rv = (*outResolved)[cur];
            const std::string clsLower = ToLowerAscii(rv.className);
            if (rv.isMd5Mesh || IsD3EntityClassDynamicOnlyForExternal(clsLower))
            {
                return true;
            }
            if (rv.isLightEntity && !rv.isBakeableStatic)
            {
                return true;
            }
            const std::string bindName = ToLowerAscii(rv.bindTarget);
            if (bindName.empty())
            {
                break;
            }
            const auto it = nameToIdx.find(bindName);
            if (it == nameToIdx.end())
            {
                break;
            }
            cur = it->second;
        }
        return false;
    };

    for (size_t entIdx = 0u; entIdx < entities.size(); ++entIdx)
    {
        const MapEntity &ent = entities[entIdx];
        const D3ResolvedEntityVisual &vis = (*outResolved)[entIdx];
        if (!vis.isVisual || builder == nullptr)
        {
            continue;
        }
        if (vis.isInlineProc)
        {
            const auto subIt = namedSubmodels.find(ToLowerAscii(vis.modelKey));
            if (subIt != namedSubmodels.end())
            {
                for (const ProcSurface &surf : subIt->second->surfaces)
                {
                    const std::string matName =
                        (declLib && !vis.skinName.empty())
                            ? declLib->RemapSkinMaterial(vis.skinName, surf.materialName)
                            : surf.materialName;
                    PopulateProcGeometryFromVerts(surf, scratchVerts);
                    builder->AppendTriangles(matName, scratchVerts.data(), scratchVerts.size(),
                                             surf.indices.data(), surf.indices.size(), vis.origin,
                                             vis.d3Rot, true, true, -1);
                }
                if (outBakedFlags != nullptr)
                {
                    (*outBakedFlags)[entIdx] = 1u;
                }
            }
            continue;
        }

        if (!vis.isExternalModel || vis.isMd5Mesh || options.assets == nullptr ||
            ent.Get("inline") == "1")
        {
            continue;
        }
        const std::string clsLower = ToLowerAscii(vis.className);
        const bool eligibleClass =
            IsD3EditorBakedExternalClass(clsLower) || (vis.isLightEntity && vis.isBakeableStatic);
        if (!eligibleClass || hasDynamicBindAncestor(entIdx))
        {
            continue;
        }

        const D3ParsedModel &placedModel =
            GetCachedExternalD3Model(options.assets, vis.modelPath, cachedModels);
        for (const D3ParsedModelSection &sec : placedModel.sections)
        {
            const std::string matName =
                (declLib && !vis.skinName.empty())
                    ? declLib->RemapSkinMaterial(vis.skinName, sec.materialName)
                    : sec.materialName;
            builder->AppendTriangles(matName, sec.vertices.data(), sec.vertices.size(),
                                     sec.indices.data(), sec.indices.size(), vis.origin,
                                     vis.d3Rot, true, false, -1);
        }
        if (outBakedFlags != nullptr && !placedModel.sections.empty())
        {
            (*outBakedFlags)[entIdx] = 1u;
        }
    }
}

void BuildD3LevelEntities(const std::vector<MapEntity> &entities,
                          const std::vector<D3ResolvedEntityVisual> &resolved,
                          const std::vector<uint8_t> &bakedFlags,
                          EditorScene &scene)
{
    scene.levelEntities.clear();
    if (entities.size() != resolved.size())
    {
        return;
    }

    std::unordered_map<std::string, size_t> indexByName;
    indexByName.reserve(entities.size());
    for (size_t i = 0u; i < entities.size(); ++i)
    {
        const std::string nm = ToLowerAscii(entities[i].Get("name"));
        if (!nm.empty())
        {
            indexByName.emplace(nm, i);
        }
    }

    // Walk bind links transitively to find the highest visual ancestor (e.g. skip func_mover
    // roots like swinglight_mover that carry no visible mesh).
    auto findRootVisual = [&](size_t startIdx) -> size_t {
        size_t bestVisual = startIdx;
        size_t cur = startIdx;
        std::unordered_set<size_t> visited;
        while (visited.insert(cur).second)
        {
            const std::string bindName = ToLowerAscii(entities[cur].Get("bind"));
            if (bindName.empty())
            {
                break;
            }
            const auto it = indexByName.find(bindName);
            if (it == indexByName.end())
            {
                break;
            }
            cur = it->second;
            if (resolved[cur].isVisual)
            {
                bestVisual = cur;
            }
        }
        return bestVisual;
    };

    std::unordered_map<size_t, size_t> groupIndexByRoot;
    std::vector<size_t> rootOrder;
    std::vector<std::vector<size_t>> groupMembers;

    for (size_t i = 0u; i < resolved.size(); ++i)
    {
        if (!resolved[i].isVisual)
        {
            continue;
        }
        const size_t rootIdx = findRootVisual(i);
        auto it = groupIndexByRoot.find(rootIdx);
        if (it == groupIndexByRoot.end())
        {
            const size_t gIdx = rootOrder.size();
            groupIndexByRoot.emplace(rootIdx, gIdx);
            rootOrder.push_back(rootIdx);
            groupMembers.emplace_back();
            groupMembers.back().push_back(rootIdx);
            if (i != rootIdx)
            {
                groupMembers.back().push_back(i);
            }
        }
        else if (i != rootIdx)
        {
            groupMembers[it->second].push_back(i);
        }
    }

    scene.levelEntities.reserve(rootOrder.size());
    for (size_t g = 0u; g < rootOrder.size(); ++g)
    {
        const size_t rootIdx = rootOrder[g];
        const D3ResolvedEntityVisual &rootVis = resolved[rootIdx];
        const std::vector<size_t> &members = groupMembers[g];

        // Check if any ancestor above root is non-visual (like swinglight_mover) -> still dynamic.
        const bool boundToNonVisualParent = !rootVis.bindTarget.empty();
        bool anyDynamic = rootVis.isDynamic || boundToNonVisualParent || (members.size() > 1u);
        for (size_t mIdx : members)
        {
            if (resolved[mIdx].isDynamic || bakedFlags[mIdx] == 0u)
            {
                anyDynamic = true;
            }
        }

        EditorLevelEntity outEnt;
        outEnt.name = !rootVis.entityName.empty() ? rootVis.entityName : rootVis.className;
        outEnt.className = rootVis.className;
        outEnt.category = rootVis.category;
        outEnt.isDynamic = anyDynamic;
        outEnt.bakedIntoWorld = !anyDynamic && (bakedFlags[rootIdx] != 0u);
        std::memcpy(outEnt.origin, rootVis.origin, sizeof(outEnt.origin));
        CopyTransposedD3Rot(rootVis.d3Rot, outEnt.rotation);
        if (rootVis.isLightEntity)
        {
            outEnt.linkedLightEntityName = rootVis.entityName;
        }

        outEnt.parts.reserve(members.size());
        for (size_t mIdx : members)
        {
            const D3ResolvedEntityVisual &mv = resolved[mIdx];
            EditorLevelEntityPart part;
            part.name = !mv.entityName.empty() ? mv.entityName : mv.className;
            part.modelPath = mv.isExternalModel ? mv.modelPath : std::string();
            part.skinName = mv.skinName;
            part.animName = mv.animName;
            part.bindJoint = mv.bindJoint;
            if (mv.isLightEntity)
            {
                part.linkedLightEntityName = mv.entityName;
                if (outEnt.linkedLightEntityName.empty())
                {
                    outEnt.linkedLightEntityName = mv.entityName;
                }
            }
            std::memcpy(part.origin, mv.origin, sizeof(part.origin));
            CopyTransposedD3Rot(mv.d3Rot, part.rotation);
            part.scale = 1.0f;
            part.hasAuthoredNormals = true;
            part.hidden = (anyDynamic && bakedFlags[mIdx] != 0u) || mv.isInlineProc;
            outEnt.parts.push_back(std::move(part));
        }

        // Prefer LightFixture category if an assembly carries any bound light entity part.
        if (!outEnt.linkedLightEntityName.empty())
        {
            outEnt.category = EditorEntityCategory::LightFixture;
        }
        scene.levelEntities.push_back(std::move(outEnt));
    }
}

} // namespace

const std::vector<D3ProcMapEntityHint> &GetLastD3ProcMapEntityHints(void)
{
    return g_lastProcMapEntityHints;
}

bool IsDoom3ProcMemory(const std::vector<uint8_t> &bytes)
{
    if (bytes.size() < 11)
    {
        return false;
    }
    size_t i = 0;
    while (i < bytes.size() && std::isspace(static_cast<unsigned char>(bytes[i])))
    {
        ++i;
    }
    if (bytes.size() - i < 11)
    {
        return false;
    }
    const std::string_view prefix(reinterpret_cast<const char *>(bytes.data() + i),
                                  std::min<size_t>(bytes.size() - i, 16));
    return StartsWithInsensitive(prefix, "mapProcFile");
}

bool LoadD3ProcSceneMemory(const std::vector<uint8_t> &bytes, const std::string &sourceName,
                           EditorScene &scene, std::string &error,
                           const EditorSceneLoadOptions &options)
{
    scene = EditorScene{};
    scene.usesExternalLightingModel = true;
    g_lastProcMapEntityHints.clear();

    if (!IsDoom3ProcMemory(bytes))
    {
        error = "Not a Doom 3 .proc file";
        return false;
    }

    ProcParsedData proc;
    if (!ParseProcBuffer(bytes.data(), bytes.size(), proc, error))
    {
        return false;
    }

    scene.nodes = proc.nodes;
    BuildWorldClustersFromProc(proc, scene);

    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(options.assets);
    SceneBuilder builder(scene, options.assets, matLib);
    builder.AllocateSkyFlags(scene.worldClusters.leafCluster.size());

    if (options.assets)
    {
        std::vector<std::string> predecodeExprs;
        std::unordered_set<std::string> seenMats;
        for (const ProcModel &m : proc.models)
        {
            for (const ProcSurface &surf : m.surfaces)
            {
                const D3MaterialDef matDef = builder.ResolveMaterial(surf.materialName);
                if (matDef.name.empty() || !seenMats.insert(matDef.name).second)
                {
                    continue;
                }
                if (matDef.IsHelperNoDraw() || matDef.IsFakeLightFlare() || matDef.spectrum != 0 ||
                    matDef.IsCurrentRenderDistortionOnly())
                {
                    continue;
                }
                const std::string primaryExpr = matDef.PreferredAlbedoExpr();
                if (!primaryExpr.empty())
                {
                    predecodeExprs.push_back(primaryExpr);
                }
                if (!matDef.editorImage.empty() && matDef.editorImage != primaryExpr)
                {
                    predecodeExprs.push_back(matDef.editorImage);
                }
                if (!matDef.name.empty() && matDef.name != primaryExpr)
                {
                    predecodeExprs.push_back(matDef.name);
                }
                if (!matDef.emissiveMap.empty())
                {
                    predecodeExprs.push_back(matDef.emissiveMap);
                }
                if (matDef.isSky && !matDef.skyCubeMap.empty())
                {
                    static constexpr const char *kSkySuffixes[3][6] = {
                        { "_forward", "_left", "_back", "_right", "_up", "_down" },
                        { "_rt", "_bk", "_lf", "_ft", "_up", "_dn" },
                        { "_px", "_py", "_nx", "_ny", "_pz", "_nz" },
                    };
                    for (const auto &family : kSkySuffixes)
                    {
                        for (const char *suffix : family)
                        {
                            predecodeExprs.push_back(matDef.skyCubeMap + suffix);
                        }
                    }
                }
            }
        }
        if (!predecodeExprs.empty())
        {
            PredecodeD3ImagesForLevelLoad(options.assets, predecodeExprs);
        }
    }

    std::unordered_map<std::string, const ProcModel *> namedSubmodels;
    for (const ProcModel &m : proc.models)
    {
        if (m.areaIndex < 0)
        {
            namedSubmodels[ToLowerAscii(m.name)] = &m;
        }
    }

    const float identOrigin[3] = { 0.0f, 0.0f, 0.0f };
    const float identRot[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };

    // 1. Append static _area* world geometry
    std::vector<QrVertex> scratchVerts;
    for (const ProcModel &m : proc.models)
    {
        if (m.areaIndex < 0)
        {
            continue;
        }
        for (const ProcSurface &surf : m.surfaces)
        {
            PopulateProcGeometryFromVerts(surf, scratchVerts);
            builder.AppendTriangles(surf.materialName, scratchVerts.data(), scratchVerts.size(),
                                    surf.indices.data(), surf.indices.size(), identOrigin, identRot,
                                    false, true, m.areaIndex);
        }
    }

    FinalizeSkyClusterVisibility(proc, builder.SkyClusters(), scene.worldClusters);

    // 2. Parse companion .map (spawn camera, inline submodels / static props, optional lights)
    std::vector<uint8_t> mapBytes;
    if (LoadCompanionMapBytes(sourceName, options, mapBytes))
    {
        const std::vector<MapEntity> entities = ParseCompanionMapEntities(mapBytes);

        std::unordered_set<std::string> hintSeen;
        for (const MapEntity &ent : entities)
        {
            const std::string cls = ToLowerAscii(ent.Get("classname"));
            const std::string mdl = ToLowerAscii(ent.Get("model"));
            if (cls.empty() && mdl.empty())
            {
                continue;
            }
            const std::string key = cls + "|" + mdl;
            if (hintSeen.insert(key).second)
            {
                g_lastProcMapEntityHints.push_back({ cls, mdl });
            }
        }

        // Find player start camera
        for (const MapEntity &ent : entities)
        {
            if (ToLowerAscii(ent.Get("classname")) == "info_player_start")
            {
                ParseVec3String(ent.Get("origin"), scene.cameraPosition);
                scene.cameraPosition[2] += 64.0f;
                const std::string ang = ent.Get("angle");
                scene.cameraYawDegrees = ang.empty() ? 0.0f : std::strtof(ang.c_str(), nullptr);
                scene.hasCamera = true;
                break;
            }
        }

        const std::shared_ptr<const D3DeclLibrary> declLib = GetCachedD3DeclLibrary(options.assets);
        std::vector<D3ResolvedEntityVisual> resolvedEntities;
        std::vector<uint8_t> bakedFlags;
        BakeStaticMapEntities(entities, namedSubmodels, options, sourceName,
                              options.includeInlineSubmodels, &builder, nullptr, declLib,
                              options.includeInlineSubmodels ? &resolvedEntities : nullptr,
                              options.includeInlineSubmodels ? &bakedFlags : nullptr, matLib);
        if (options.includeInlineSubmodels)
        {
            BuildD3LevelEntities(entities, resolvedEntities, bakedFlags, scene);
        }

        AppendD3FxMarkers(entities, scene);

        // Strict Pitfall 3/4 compliance: populate scene.lights ONLY when parseBspLights == true
        if (options.parseBspLights)
        {
            const std::unordered_set<std::string> targetedNames =
                CollectTargetedEntityNames(entities);
            const std::unordered_set<std::string> scriptNames =
                CollectScriptReferencedEntityNames(sourceName, entities, options);
            AppendLightsFromEntities(entities, scene, matLib, declLib, targetedNames, scriptNames,
                                     scene.lights);
            scene.bspLights = scene.lights;
            scene.bspLightsExtracted = true;
            scene.bspLightsMultiplayer = options.multiplayer;
        }
    }

    if (scene.surfaces.empty() && scene.overlaySurfaces.empty())
    {
        error = "Doom 3 .proc scene produced no visible geometry";
        return false;
    }

    MergeCoplanarEmissiveFaces(scene);

    if (!scene.hasCamera && scene.hasBounds)
    {
        scene.cameraPosition[0] = 0.5f * (scene.boundsMin[0] + scene.boundsMax[0]);
        scene.cameraPosition[1] = 0.5f * (scene.boundsMin[1] + scene.boundsMax[1]);
        scene.cameraPosition[2] = 0.5f * (scene.boundsMin[2] + scene.boundsMax[2]);
        scene.cameraYawDegrees = 0.0f;
        scene.hasCamera = true;
    }

    return true;
}

bool ExtractD3ProcLightsMemory(const std::vector<uint8_t> &bytes, const std::string &sourceName,
                               const EditorScene &scene, std::vector<EditorLight> &outLights,
                               std::string &error, const EditorSceneLoadOptions &options)
{
    outLights.clear();
    if (!IsDoom3ProcMemory(bytes))
    {
        error = "Not a Doom 3 .proc file";
        return false;
    }

    std::vector<uint8_t> mapBytes;
    if (!LoadCompanionMapBytes(sourceName, options, mapBytes))
    {
        return true; // No companion .map -> 0 extracted lights, not a hard failure
    }

    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(options.assets);
    const std::shared_ptr<const D3DeclLibrary> declLib = GetCachedD3DeclLibrary(options.assets);
    const std::vector<MapEntity> entities = ParseCompanionMapEntities(mapBytes);
    const std::unordered_set<std::string> targetedNames = CollectTargetedEntityNames(entities);
    const std::unordered_set<std::string> scriptNames =
        CollectScriptReferencedEntityNames(sourceName, entities, options);
    AppendLightsFromEntities(entities, scene, matLib, declLib, targetedNames, scriptNames,
                             outLights);
    return true;
}

bool ExtractD3MapLightSpawnDescsMemory(const std::vector<uint8_t> &bytes,
                                      const std::string &sourceName,
                                      const EditorSceneLoadOptions &options,
                                      std::vector<D3MapLightSpawnDesc> &outDescs)
{
    outDescs.clear();
    if (!IsDoom3ProcMemory(bytes))
    {
        return false;
    }

    std::vector<uint8_t> mapBytes;
    if (!LoadCompanionMapBytes(sourceName, options, mapBytes))
    {
        return true;
    }

    const std::shared_ptr<const D3DeclLibrary> declLib = GetCachedD3DeclLibrary(options.assets);
    const std::vector<MapEntity> entities = ParseCompanionMapEntities(mapBytes);
    const std::unordered_set<std::string> targetedNames = CollectTargetedEntityNames(entities);
    const std::unordered_set<std::string> scriptNames =
        CollectScriptReferencedEntityNames(sourceName, entities, options);

    for (const MapEntity &ent : entities)
    {
        if (!IsDoom3MapLightEntity(ent) || ent.Get("parallel") == "1")
        {
            continue;
        }
        D3MapLightSpawnDesc desc;
        desc.entityName = ent.Get("name");
        desc.className = ent.Get("classname");
        desc.startOff = (ent.Get("start_off") == "1");
        desc.hidden = (ent.Get("hide") == "1");

        bool hasRot = false;
        ResolveDoom3LightTransform(ent, desc.origin, desc.spawnRot, hasRot, desc.offset,
                                   desc.hasOffset);

        float tint[3] = { 1.0f, 1.0f, 1.0f };
        if (ent.Has("_color"))
        {
            ParseVec3String(ent.Get("_color"), tint, 1.0f, 1.0f, 1.0f);
        }
        desc.colorPeak = std::max({ tint[0], tint[1], tint[2], 0.0f });

        float radiusVec[3]{};
        const std::string radiusStr = ent.Get("light_radius");
        if (!radiusStr.empty())
        {
            ParseVec3String(radiusStr, radiusVec, 300.0f, 300.0f, 300.0f);
        }
        else
        {
            const float r = ent.Has("light") ? std::strtof(ent.Get("light").c_str(), nullptr) : 300.0f;
            radiusVec[0] = radiusVec[1] = radiusVec[2] = (r > 0.0f ? r : 300.0f);
        }
        desc.radiusAvg = std::max(
            16.0f, (std::fabs(radiusVec[0]) + std::fabs(radiusVec[1]) + std::fabs(radiusVec[2])) /
                       3.0f);

        const std::unordered_map<std::string, std::string> resolvedDict =
            ResolveMapEntityDict(ent, declLib);
        desc.dynamicEntity = IsDynamicD3LightEntity(ent, resolvedDict, targetedNames, scriptNames);
        outDescs.push_back(std::move(desc));
    }
    return true;
}

bool ExtractD3ProcStaticMapLightOriginsMemory(const std::vector<uint8_t> &bytes,
                                             const std::string &sourceName,
                                             const EditorSceneLoadOptions &options,
                                             std::vector<std::array<float, 3>> &outOrigins)
{
    outOrigins.clear();
    if (!IsDoom3ProcMemory(bytes))
    {
        return false;
    }

    std::vector<uint8_t> mapBytes;
    if (!LoadCompanionMapBytes(sourceName, options, mapBytes))
    {
        return true;
    }

    const std::vector<MapEntity> entities = ParseCompanionMapEntities(mapBytes);
    for (const MapEntity &ent : entities)
    {
        if (!IsDoom3MapLightEntity(ent) || ent.Get("parallel") == "1")
        {
            continue;
        }
        std::array<float, 3> basePos{};
        float rot[3][3]{};
        bool hasRot = false;
        float offset[3]{};
        bool hasOffset = false;
        ResolveDoom3LightTransform(ent, basePos.data(), rot, hasRot, offset, hasOffset);
        outOrigins.push_back(basePos);
        if (hasOffset)
        {
            outOrigins.push_back({ basePos[0] + offset[0], basePos[1] + offset[1], basePos[2] + offset[2] });
        }
    }
    return true;
}

bool ExtractD3ImmutableStaticEntitiesMemory(const std::vector<uint8_t> &bytes,
                                            const std::string &sourceName,
                                            const EditorSceneLoadOptions &options,
                                            std::vector<D3BakedStaticEntity> &outEntities)
{
    outEntities.clear();
    if (!IsDoom3ProcMemory(bytes))
    {
        return false;
    }

    ProcParsedData proc;
    std::string error;
    if (!ParseProcBuffer(bytes.data(), bytes.size(), proc, error))
    {
        return false;
    }

    std::unordered_map<std::string, const ProcModel *> namedSubmodels;
    for (const ProcModel &m : proc.models)
    {
        if (m.areaIndex < 0)
        {
            namedSubmodels[ToLowerAscii(m.name)] = &m;
        }
    }

    std::vector<uint8_t> mapBytes;
    if (!LoadCompanionMapBytes(sourceName, options, mapBytes))
    {
        return true;
    }

    const std::vector<MapEntity> entities = ParseCompanionMapEntities(mapBytes);
    BakeStaticMapEntities(entities, namedSubmodels, options, sourceName, false, nullptr,
                          &outEntities);
    return true;
}

bool IsBakedD3EntityMatch(const std::vector<D3BakedStaticEntity> &candidates,
                          const float origin[3], const float rot[3][3])
{
    if (!origin || !rot)
    {
        return false;
    }
    constexpr float kOriginTol = 0.15f;
    constexpr float kRotTol = 1.0e-3f;
    for (const D3BakedStaticEntity &c : candidates)
    {
        if (std::fabs(c.origin[0] - origin[0]) > kOriginTol ||
            std::fabs(c.origin[1] - origin[1]) > kOriginTol ||
            std::fabs(c.origin[2] - origin[2]) > kOriginTol)
        {
            continue;
        }
        bool rotMatch = true;
        for (int r = 0; r < 3 && rotMatch; ++r)
        {
            for (int col = 0; col < 3; ++col)
            {
                if (std::fabs(c.rot[r][col] - rot[r][col]) > kRotTol)
                {
                    rotMatch = false;
                    break;
                }
            }
        }
        if (rotMatch)
        {
            return true;
        }
    }
    return false;
}

namespace
{

static_assert(sizeof(D3BvhNode) == 32u);

constexpr uint32_t kBvhLeafMaxTris = 4u;
constexpr uint32_t kBvhMaxDepth = 60u;
constexpr size_t kBvhNumBins = 8u;
constexpr float kBvhTriPad = 1e-3f;

struct BvhTriBuildInfo
{
    float bmin[3] = { 0.0f, 0.0f, 0.0f };
    float bmax[3] = { 0.0f, 0.0f, 0.0f };
    float centroid[3] = { 0.0f, 0.0f, 0.0f };
};

struct BvhSahBin
{
    float bmin[3] = { 1e30f, 1e30f, 1e30f };
    float bmax[3] = { -1e30f, -1e30f, -1e30f };
    uint32_t count = 0u;
};

float HalfSurfaceArea(const float bmin[3], const float bmax[3])
{
    const float dx = std::max(0.0f, bmax[0] - bmin[0]);
    const float dy = std::max(0.0f, bmax[1] - bmin[1]);
    const float dz = std::max(0.0f, bmax[2] - bmin[2]);
    return dx * dy + dy * dz + dz * dx;
}

void ExpandBounds(float bmin[3], float bmax[3], const float addMin[3], const float addMax[3])
{
    for (int a = 0; a < 3; ++a)
    {
        bmin[a] = std::min(bmin[a], addMin[a]);
        bmax[a] = std::max(bmax[a], addMax[a]);
    }
}

void BuildBvhNode(std::vector<D3BvhNode> &nodes,
                  const std::vector<BvhTriBuildInfo> &triInfos,
                  std::vector<uint32_t> &primIndices,
                  uint32_t nodeIdx,
                  uint32_t first,
                  uint32_t count,
                  uint32_t depth)
{
    float nodeMin[3] = { 1e30f, 1e30f, 1e30f };
    float nodeMax[3] = { -1e30f, -1e30f, -1e30f };
    float centMin[3] = { 1e30f, 1e30f, 1e30f };
    float centMax[3] = { -1e30f, -1e30f, -1e30f };
    for (uint32_t i = 0u; i < count; ++i)
    {
        const BvhTriBuildInfo &tb = triInfos[primIndices[first + i]];
        ExpandBounds(nodeMin, nodeMax, tb.bmin, tb.bmax);
        for (int a = 0; a < 3; ++a)
        {
            centMin[a] = std::min(centMin[a], tb.centroid[a]);
            centMax[a] = std::max(centMax[a], tb.centroid[a]);
        }
    }

    std::memcpy(nodes[nodeIdx].bmin, nodeMin, sizeof(nodeMin));
    std::memcpy(nodes[nodeIdx].bmax, nodeMax, sizeof(nodeMax));

    if (count <= kBvhLeafMaxTris || depth >= kBvhMaxDepth)
    {
        nodes[nodeIdx].leftFirst = first;
        nodes[nodeIdx].triCount = count;
        return;
    }

    const float parentArea = HalfSurfaceArea(nodeMin, nodeMax);
    const float leafCost = (parentArea > 1e-12f) ? (parentArea * static_cast<float>(count)) : 1e30f;

    int bestAxis = -1;
    float bestSplitPos = 0.0f;
    float bestCost = 1e30f;

    for (int axis = 0; axis < 3; ++axis)
    {
        const float extent = centMax[axis] - centMin[axis];
        if (extent <= 1e-5f)
        {
            continue;
        }

        BvhSahBin bins[kBvhNumBins]{};
        const float scale = static_cast<float>(kBvhNumBins) / extent;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const BvhTriBuildInfo &tb = triInfos[primIndices[first + i]];
            size_t bIdx = static_cast<size_t>((tb.centroid[axis] - centMin[axis]) * scale);
            if (bIdx >= kBvhNumBins)
            {
                bIdx = kBvhNumBins - 1u;
            }
            ++bins[bIdx].count;
            ExpandBounds(bins[bIdx].bmin, bins[bIdx].bmax, tb.bmin, tb.bmax);
        }

        float rightMin[kBvhNumBins - 1][3];
        float rightMax[kBvhNumBins - 1][3];
        uint32_t rightCounts[kBvhNumBins - 1]{};
        float rMin[3] = { 1e30f, 1e30f, 1e30f };
        float rMax[3] = { -1e30f, -1e30f, -1e30f };
        uint32_t rCount = 0u;
        for (int b = static_cast<int>(kBvhNumBins) - 1; b >= 1; --b)
        {
            if (bins[b].count > 0u)
            {
                ExpandBounds(rMin, rMax, bins[b].bmin, bins[b].bmax);
                rCount += bins[b].count;
            }
            std::memcpy(rightMin[b - 1], rMin, sizeof(rMin));
            std::memcpy(rightMax[b - 1], rMax, sizeof(rMax));
            rightCounts[b - 1] = rCount;
        }

        float lMin[3] = { 1e30f, 1e30f, 1e30f };
        float lMax[3] = { -1e30f, -1e30f, -1e30f };
        uint32_t lCount = 0u;
        const float binWidth = extent / static_cast<float>(kBvhNumBins);
        for (size_t b = 0u; b + 1u < kBvhNumBins; ++b)
        {
            if (bins[b].count > 0u)
            {
                ExpandBounds(lMin, lMax, bins[b].bmin, bins[b].bmax);
                lCount += bins[b].count;
            }
            const uint32_t rc = rightCounts[b];
            if (lCount == 0u || rc == 0u)
            {
                continue;
            }
            const float cost = 0.125f * parentArea +
                               HalfSurfaceArea(lMin, lMax) * static_cast<float>(lCount) +
                               HalfSurfaceArea(rightMin[b], rightMax[b]) * static_cast<float>(rc);
            if (cost < bestCost)
            {
                bestCost = cost;
                bestAxis = axis;
                bestSplitPos = centMin[axis] + static_cast<float>(b + 1u) * binWidth;
            }
        }
    }

    uint32_t leftCount = 0u;
    if (bestAxis >= 0 && (count > 16u || bestCost < leafCost))
    {
        auto midIt = std::partition(
            primIndices.begin() + first,
            primIndices.begin() + first + count,
            [&](uint32_t pi) { return triInfos[pi].centroid[bestAxis] < bestSplitPos; });
        leftCount = static_cast<uint32_t>(midIt - (primIndices.begin() + first));
    }
    else if (count <= 16u)
    {
        nodes[nodeIdx].leftFirst = first;
        nodes[nodeIdx].triCount = count;
        return;
    }

    if (leftCount == 0u || leftCount == count)
    {
        if (count <= 16u)
        {
            nodes[nodeIdx].leftFirst = first;
            nodes[nodeIdx].triCount = count;
            return;
        }
        leftCount = count / 2u;
    }

    const uint32_t leftIdx = static_cast<uint32_t>(nodes.size());
    nodes.resize(static_cast<size_t>(leftIdx) + 2u);
    nodes[nodeIdx].leftFirst = leftIdx;
    nodes[nodeIdx].triCount = 0u;

    BuildBvhNode(nodes, triInfos, primIndices, leftIdx, first, leftCount, depth + 1u);
    BuildBvhNode(nodes, triInfos, primIndices, leftIdx + 1u, first + leftCount, count - leftCount,
                 depth + 1u);
}

bool RayIntersectsBvhNode(const float origin[3], const float rd[3], const float invDir[3],
                          const D3BvhNode &node, float maxT, float &outTNear)
{
    float tmin = 0.0f;
    float tmax = maxT;
    for (int a = 0; a < 3; ++a)
    {
        if (std::fabs(rd[a]) <= 1e-8f)
        {
            if (origin[a] < node.bmin[a] || origin[a] > node.bmax[a])
            {
                return false;
            }
            continue;
        }
        const float t1 = (node.bmin[a] - origin[a]) * invDir[a];
        const float t2 = (node.bmax[a] - origin[a]) * invDir[a];
        const float tLo = std::min(t1, t2);
        const float tHi = std::max(t1, t2);
        tmin = std::max(tmin, tLo);
        tmax = std::min(tmax, tHi);
        if (tmin > tmax)
        {
            return false;
        }
    }
    if (tmax < 0.0f)
    {
        return false;
    }
    outTNear = tmin;
    return true;
}

bool IntersectRayTriangle(const float origin[3], const float rd[3], const float v0[3],
                          const float e1[3], const float e2[3], float bestT, bool foundHit,
                          float &outT)
{
    float h[3]{};
    Cross3(rd, e2, h);
    const float a = Dot3(e1, h);
    if (std::fabs(a) < 1e-6f)
    {
        return false;
    }
    const float f = 1.0f / a;
    const float s[3] = {
        origin[0] - v0[0],
        origin[1] - v0[1],
        origin[2] - v0[2],
    };
    const float u = f * Dot3(s, h);
    if (u < 0.0f || u > 1.0f)
    {
        return false;
    }
    float q[3]{};
    Cross3(s, e1, q);
    const float v = f * Dot3(rd, q);
    if (v < 0.0f || (u + v) > 1.0f)
    {
        return false;
    }
    const float t = f * Dot3(e2, q);
    if (t <= 0.01f || t > bestT || (t == bestT && !foundHit))
    {
        return false;
    }
    outT = t;
    return true;
}

int32_t LeafClusterOrNeg(const EditorScene &scene, int32_t leaf)
{
    if (leaf < 0 || static_cast<size_t>(leaf) >= scene.worldClusters.leafCluster.size())
    {
        return -1;
    }
    return static_cast<int32_t>(scene.worldClusters.leafCluster[static_cast<size_t>(leaf)]);
}

void PopulateD3ProbeHit(const EditorScene &scene, const float originUnits[3], const float rd[3],
                        float t, uint32_t surfaceIndex, const float e1[3], const float e2[3],
                        bool skipLeafLookup, D3SceneProbeHit &outHit)
{
    outHit.hit = true;
    outHit.distanceUnits = t;
    outHit.hitPoint[0] = originUnits[0] + rd[0] * t;
    outHit.hitPoint[1] = originUnits[1] + rd[1] * t;
    outHit.hitPoint[2] = originUnits[2] + rd[2] * t;

    float gn[3]{};
    Cross3(e1, e2, gn);
    Normalize3(gn);
    if (Dot3(gn, rd) > 0.0f)
    {
        gn[0] = -gn[0];
        gn[1] = -gn[1];
        gn[2] = -gn[2];
    }
    outHit.hitNormal[0] = gn[0];
    outHit.hitNormal[1] = gn[1];
    outHit.hitNormal[2] = gn[2];
    outHit.surfaceIndex = surfaceIndex;

    const EditorSurface &surf = scene.surfaces[surfaceIndex];
    outHit.textureName = surf.textureName;
    outHit.isSky = (surf.kind == EditorSurfaceKind::Sky);
    outHit.isWater = (surf.kind == EditorSurfaceKind::Water ||
                      surf.kind == EditorSurfaceKind::Slime ||
                      surf.kind == EditorSurfaceKind::Lava);
    outHit.isAlphaTested = (surf.kind == EditorSurfaceKind::Fence);
    const std::string lowerTex = ToLowerAscii(surf.textureName);
    outHit.isGlass = (surf.kind == EditorSurfaceKind::Teleport ||
                      lowerTex.find("glass") != std::string::npos ||
                      lowerTex.find("window") != std::string::npos);
    outHit.isEmissive =
        (surf.texture >= 0 && static_cast<size_t>(surf.texture) < scene.textures.size())
            ? scene.textures[static_cast<size_t>(surf.texture)].isEmissiveShader
            : false;

    if (!skipLeafLookup)
    {
        const float pushed[3] = {
            outHit.hitPoint[0] + outHit.hitNormal[0] * 0.5f,
            outHit.hitPoint[1] + outHit.hitNormal[1] * 0.5f,
            outHit.hitPoint[2] + outHit.hitNormal[2] * 0.5f,
        };
        outHit.hitLeaf = FindEditorSceneLeafAtPoint(scene, pushed);
        outHit.hitCluster = LeafClusterOrNeg(scene, outHit.hitLeaf);
    }
}

bool ProbeD3EditorSceneRayImpl(const EditorScene &scene, const D3SceneRayAccelerator *accel,
                               const float originUnits[3], const float dir[3],
                               float maxDistUnits, D3SceneProbeHit &outHit, bool skipLeafLookup,
                               uint32_t filterFlags)
{
    outHit = D3SceneProbeHit{};
    if (!originUnits || !dir || maxDistUnits <= 0.0f)
    {
        return false;
    }

    const float dirLen = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (dirLen <= 1e-6f || !std::isfinite(dirLen))
    {
        return false;
    }
    const float invLen = 1.0f / dirLen;
    const float rd[3] = { dir[0] * invLen, dir[1] * invLen, dir[2] * invLen };
    const float invDir[3] = {
        (std::fabs(rd[0]) > 1e-8f) ? (1.0f / rd[0]) : ((rd[0] < 0.0f) ? -1e8f : 1e8f),
        (std::fabs(rd[1]) > 1e-8f) ? (1.0f / rd[1]) : ((rd[1] < 0.0f) ? -1e8f : 1e8f),
        (std::fabs(rd[2]) > 1e-8f) ? (1.0f / rd[2]) : ((rd[2] < 0.0f) ? -1e8f : 1e8f),
    };

    if (!skipLeafLookup)
    {
        outHit.camLeaf = FindEditorSceneLeafAtPoint(scene, originUnits);
        outHit.camCluster = LeafClusterOrNeg(scene, outHit.camLeaf);
    }

    bool useAccel = false;
    if (accel && accel->built && accel->surfacesPtr == scene.surfaces.data() &&
        accel->surfaceCount == scene.surfaces.size())
    {
        size_t totalIndices = 0u;
        for (const EditorSurface &surf : scene.surfaces)
        {
            totalIndices += surf.indices.size();
        }
        useAccel = (totalIndices == accel->totalIndexCount);
    }
    const bool useAccelFlags = useAccel && accel->surfaceFlags.size() == scene.surfaces.size();

    float bestT = maxDistUnits;
    uint32_t bestSurfIdx = 0u;
    float bestE1[3] = { 0.0f, 0.0f, 0.0f };
    float bestE2[3] = { 0.0f, 0.0f, 0.0f };
    bool foundHit = false;

    if (useAccel)
    {
        if (accel->nodes.empty())
        {
            return false;
        }
        float rootTNear = 0.0f;
        if (!RayIntersectsBvhNode(originUnits, rd, invDir, accel->nodes[0], maxDistUnits, rootTNear))
        {
            return false;
        }

        struct BvhStackEntry
        {
            uint32_t nodeIdx;
            float tNear;
        };
        BvhStackEntry stack[64];
        int sp = 0;

        uint32_t nodeIdx = 0u;
        for (;;)
        {
            const D3BvhNode &node = accel->nodes[nodeIdx];
            if (node.triCount > 0u)
            {
                const uint32_t end = node.leftFirst + node.triCount;
                for (uint32_t ti = node.leftFirst; ti < end; ++ti)
                {
                    const D3BvhTriangle &tri = accel->triangles[ti];
                    if (filterFlags != D3RayFilter_None)
                    {
                        const uint8_t sFlags =
                            (useAccelFlags && tri.surfaceIndex < accel->surfaceFlags.size())
                                ? accel->surfaceFlags[tri.surfaceIndex]
                                : ClassifyD3SurfaceFlags(scene.surfaces[tri.surfaceIndex]);
                        if (SurfaceExcludedByRayFilter(sFlags, filterFlags))
                        {
                            continue;
                        }
                    }
                    float t = 0.0f;
                    if (IntersectRayTriangle(originUnits, rd, tri.v0, tri.e1, tri.e2,
                                             bestT, foundHit, t))
                    {
                        if (t < bestT || !foundHit || tri.surfaceIndex < bestSurfIdx)
                        {
                            bestT = t;
                            bestSurfIdx = tri.surfaceIndex;
                            std::memcpy(bestE1, tri.e1, sizeof(bestE1));
                            std::memcpy(bestE2, tri.e2, sizeof(bestE2));
                            foundHit = true;
                        }
                    }
                }
            }
            else
            {
                const uint32_t leftIdx = node.leftFirst;
                const uint32_t rightIdx = node.leftFirst + 1u;
                float leftTNear = 0.0f;
                float rightTNear = 0.0f;
                const bool hitLeft = RayIntersectsBvhNode(
                    originUnits, rd, invDir, accel->nodes[leftIdx], bestT, leftTNear);
                const bool hitRight = RayIntersectsBvhNode(
                    originUnits, rd, invDir, accel->nodes[rightIdx], bestT, rightTNear);

                if (hitLeft && hitRight)
                {
                    uint32_t nearChild = leftIdx;
                    uint32_t farChild = rightIdx;
                    float farTNear = rightTNear;
                    if (rightTNear < leftTNear)
                    {
                        nearChild = rightIdx;
                        farChild = leftIdx;
                        farTNear = leftTNear;
                    }
                    if (sp < 64)
                    {
                        stack[sp++] = BvhStackEntry{ farChild, farTNear };
                    }
                    nodeIdx = nearChild;
                    continue;
                }
                if (hitLeft || hitRight)
                {
                    nodeIdx = hitLeft ? leftIdx : rightIdx;
                    continue;
                }
            }

            bool popped = false;
            while (sp > 0)
            {
                const BvhStackEntry entry = stack[--sp];
                if (entry.tNear <= bestT)
                {
                    nodeIdx = entry.nodeIdx;
                    popped = true;
                    break;
                }
            }
            if (!popped)
            {
                break;
            }
        }
    }
    else
    {
        for (size_t sIdx = 0; sIdx < scene.surfaces.size(); ++sIdx)
        {
            const EditorSurface &surf = scene.surfaces[sIdx];
            if (surf.isOverlayOnly)
            {
                continue;
            }
            if (filterFlags != D3RayFilter_None)
            {
                const uint8_t surfFlags = ClassifyD3SurfaceFlags(surf);
                if (SurfaceExcludedByRayFilter(surfFlags, filterFlags))
                {
                    continue;
                }
            }
            const size_t nVerts = surf.vertices.size();
            const size_t nIdx = surf.indices.size();
            for (size_t k = 0; k + 2 < nIdx; k += 3)
            {
                const uint32_t i0 = surf.indices[k + 0];
                const uint32_t i1 = surf.indices[k + 1];
                const uint32_t i2 = surf.indices[k + 2];
                if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts)
                {
                    continue;
                }
                const float *v0 = surf.vertices[i0].position;
                const float *v1 = surf.vertices[i1].position;
                const float *v2 = surf.vertices[i2].position;
                const float e1[3] = { v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2] };
                const float e2[3] = { v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2] };

                float t = 0.0f;
                if (IntersectRayTriangle(originUnits, rd, v0, e1, e2, bestT, foundHit, t))
                {
                    if (t < bestT || !foundHit || static_cast<uint32_t>(sIdx) < bestSurfIdx)
                    {
                        bestT = t;
                        bestSurfIdx = static_cast<uint32_t>(sIdx);
                        std::memcpy(bestE1, e1, sizeof(bestE1));
                        std::memcpy(bestE2, e2, sizeof(bestE2));
                        foundHit = true;
                    }
                }
            }
        }
    }

    if (!foundHit)
    {
        return false;
    }

    PopulateD3ProbeHit(scene, originUnits, rd, bestT, bestSurfIdx, bestE1, bestE2,
                       skipLeafLookup, outHit);
    return true;
}

} // namespace

void BuildD3SceneRayAccelerator(const EditorScene &scene, D3SceneRayAccelerator &outAccel)
{
    outAccel.surfacesPtr = scene.surfaces.data();
    outAccel.surfaceCount = scene.surfaces.size();
    outAccel.totalIndexCount = 0u;
    outAccel.nodes.clear();
    outAccel.triangles.clear();
    outAccel.surfaceFlags.resize(scene.surfaces.size());
    outAccel.built = true;

    std::vector<D3BvhTriangle> rawTris;
    std::vector<BvhTriBuildInfo> triInfos;
    for (size_t sIdx = 0; sIdx < scene.surfaces.size(); ++sIdx)
    {
        const EditorSurface &surf = scene.surfaces[sIdx];
        outAccel.totalIndexCount += surf.indices.size();
        outAccel.surfaceFlags[sIdx] = ClassifyD3SurfaceFlags(surf);
        if (surf.isOverlayOnly)
        {
            continue;
        }
        const size_t nVerts = surf.vertices.size();
        const size_t nIdx = surf.indices.size();
        for (size_t k = 0; k + 2 < nIdx; k += 3)
        {
            const uint32_t i0 = surf.indices[k + 0];
            const uint32_t i1 = surf.indices[k + 1];
            const uint32_t i2 = surf.indices[k + 2];
            if (i0 >= nVerts || i1 >= nVerts || i2 >= nVerts)
            {
                continue;
            }
            const float *v0 = surf.vertices[i0].position;
            const float *v1 = surf.vertices[i1].position;
            const float *v2 = surf.vertices[i2].position;
            if (!std::isfinite(v0[0]) || !std::isfinite(v0[1]) || !std::isfinite(v0[2]) ||
                !std::isfinite(v1[0]) || !std::isfinite(v1[1]) || !std::isfinite(v1[2]) ||
                !std::isfinite(v2[0]) || !std::isfinite(v2[1]) || !std::isfinite(v2[2]))
            {
                continue;
            }

            D3BvhTriangle tri{};
            std::memcpy(tri.v0, v0, sizeof(tri.v0));
            tri.e1[0] = v1[0] - v0[0];
            tri.e1[1] = v1[1] - v0[1];
            tri.e1[2] = v1[2] - v0[2];
            tri.e2[0] = v2[0] - v0[0];
            tri.e2[1] = v2[1] - v0[1];
            tri.e2[2] = v2[2] - v0[2];
            tri.surfaceIndex = static_cast<uint32_t>(sIdx);
            rawTris.push_back(tri);

            BvhTriBuildInfo info{};
            for (int a = 0; a < 3; ++a)
            {
                const float lo = std::min(v0[a], std::min(v1[a], v2[a]));
                const float hi = std::max(v0[a], std::max(v1[a], v2[a]));
                info.bmin[a] = lo - kBvhTriPad;
                info.bmax[a] = hi + kBvhTriPad;
                info.centroid[a] = 0.5f * (lo + hi);
            }
            triInfos.push_back(info);
        }
    }

    if (rawTris.empty())
    {
        return;
    }

    std::vector<uint32_t> primIndices(rawTris.size());
    for (uint32_t i = 0u; i < static_cast<uint32_t>(rawTris.size()); ++i)
    {
        primIndices[i] = i;
    }

    outAccel.nodes.reserve(rawTris.size() * 2u);
    outAccel.nodes.emplace_back();
    BuildBvhNode(outAccel.nodes, triInfos, primIndices, 0u, 0u,
                 static_cast<uint32_t>(primIndices.size()), 0u);

    outAccel.triangles.resize(primIndices.size());
    for (size_t i = 0; i < primIndices.size(); ++i)
    {
        outAccel.triangles[i] = rawTris[primIndices[i]];
    }
}

bool ProbeD3EditorSceneRay(const EditorScene &scene, const float originUnits[3],
                           const float dir[3], float maxDistUnits, D3SceneProbeHit &outHit,
                           uint32_t filterFlags)
{
    return ProbeD3EditorSceneRayImpl(scene, nullptr, originUnits, dir, maxDistUnits, outHit, false,
                                     filterFlags);
}

bool ProbeD3EditorSceneRayFast(const EditorScene &scene, const D3SceneRayAccelerator &accel,
                               const float originUnits[3], const float dir[3],
                               float maxDistUnits, D3SceneProbeHit &outHit,
                               bool skipLeafLookup, uint32_t filterFlags)
{
    return ProbeD3EditorSceneRayImpl(scene, &accel, originUnits, dir, maxDistUnits, outHit,
                                     skipLeafLookup, filterFlags);
}

float D3SrgbToLinear(float c)
{
    if (!std::isfinite(c) || c <= 0.0f)
    {
        return 0.0f;
    }
    if (c <= 0.04045f)
    {
        return c / 12.92f;
    }
    return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

bool BuildD3VulkanCubemapFaces(const EditorScene &scene,
                               std::array<std::vector<uint8_t>, 6> &outFaces,
                               uint32_t &outSideSize)
{
    outSideSize = 0;
    for (std::vector<uint8_t> &face : outFaces)
    {
        face.clear();
    }

    const uint32_t size = scene.generatedSkyboxSize;
    if (size == 0u)
    {
        return false;
    }
    const size_t n = static_cast<size_t>(size);
    const size_t expectedBytes = n * n * 4u;
    for (int slot = 0; slot < 6; ++slot)
    {
        if (scene.generatedSkyboxFaces[static_cast<size_t>(slot)].size() < expectedBytes)
        {
            return false;
        }
    }

    // QuakeRay skybox slots [0..5] = [+X, +Y, -X, -Y, +Z, -Z] -> Vulkan QrCubemapFaceData
    // [+X, -X, +Y, -Y, +Z, -Z]. Each per-face mapping is an involution, so the same
    // reorientation used by TransformNativeCubeFaceToSkyboxSlot maps slot -> Vulkan face.
    static constexpr int kVulkanFaceForSlot[6] = { 0, 2, 1, 3, 4, 5 };
    for (int slot = 0; slot < 6; ++slot)
    {
        const int vkFace = kVulkanFaceForSlot[slot];
        const std::vector<uint8_t> &src = scene.generatedSkyboxFaces[static_cast<size_t>(slot)];
        std::vector<uint8_t> &dst = outFaces[static_cast<size_t>(vkFace)];
        dst.resize(expectedBytes);
        for (size_t y = 0; y < n; ++y)
        {
            for (size_t x = 0; x < n; ++x)
            {
                size_t sx = x;
                size_t sy = y;
                switch (slot)
                {
                case 0: // +X: transpose
                case 4: // +Z: transpose
                case 5: // -Z: transpose
                    sx = y;
                    sy = x;
                    break;
                case 1: // +Y: vertical flip
                    sx = x;
                    sy = n - 1u - y;
                    break;
                case 2: // -X: horizontal + vertical flip + transpose
                    sx = n - 1u - y;
                    sy = n - 1u - x;
                    break;
                case 3: // -Y: horizontal flip
                    sx = n - 1u - x;
                    sy = y;
                    break;
                default:
                    break;
                }
                const size_t dstOfs = (y * n + x) * 4u;
                const size_t srcOfs = (sy * n + sx) * 4u;
                dst[dstOfs + 0u] = src[srcOfs + 0u];
                dst[dstOfs + 1u] = src[srcOfs + 1u];
                dst[dstOfs + 2u] = src[srcOfs + 2u];
                dst[dstOfs + 3u] = 255u;
            }
        }
    }
    outSideSize = size;
    return true;
}

bool ComputeD3SkyboxBrightPoint(const EditorScene &scene, float lumaThreshold,
                                float outDir[3], float outLinearRgb[3])
{
    static constexpr int kSkyTexOrder[6] = { 0, 2, 1, 3, 4, 5 };
    static constexpr int kStToVec[6][3] = {
        { 3, -1, 2 },  { -3, 1, 2 },  { 1, 3, 2 },
        { -1, -3, 2 }, { -2, -1, 3 }, { 2, -1, -3 },
    };

    const uint32_t size = scene.generatedSkyboxSize;
    if (size == 0u)
    {
        return false;
    }
    const size_t n = static_cast<size_t>(size);
    const size_t expectedBytes = n * n * 4u;
    const float threshold = std::clamp(std::isfinite(lumaThreshold) ? lumaThreshold : 0.0f, 0.0f, 1.0f);
    const size_t step = std::max<size_t>(1u, n / 64u);

    bool hasUpper = false;
    bool hasAny = false;
    float bestUpperLum = -1.0f;
    float bestAnyLum = -1.0f;
    float bestUpperDir[3] = { 0.0f, 0.0f, 1.0f };
    float bestAnyDir[3] = { 0.0f, 0.0f, 1.0f };
    float bestUpperRgb[3] = { 1.0f, 1.0f, 1.0f };
    float bestAnyRgb[3] = { 1.0f, 1.0f, 1.0f };

    for (int axis = 0; axis < 6; ++axis)
    {
        const int face = kSkyTexOrder[axis];
        const std::vector<uint8_t> &rgba = scene.generatedSkyboxFaces[static_cast<size_t>(face)];
        if (rgba.size() < expectedBytes)
        {
            continue;
        }
        for (size_t row = 0; row < n; row += step)
        {
            const float t = 1.0f - (2.0f * (static_cast<float>(row) + 0.5f) / static_cast<float>(n));
            for (size_t col = 0; col < n; col += step)
            {
                const float s = (2.0f * (static_cast<float>(col) + 0.5f) / static_cast<float>(n)) - 1.0f;
                const float b[3] = { s, t, 1.0f };
                float dir[3] = { 0.0f, 0.0f, 1.0f };
                for (int j = 0; j < 3; ++j)
                {
                    const int k = kStToVec[axis][j];
                    const int axisIdx = std::clamp((k < 0 ? -k : k) - 1, 0, 2);
                    dir[j] = (k < 0) ? -b[axisIdx] : b[axisIdx];
                }
                const float lenSq = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
                if (lenSq <= 1e-8f)
                {
                    continue;
                }
                const float invLen = 1.0f / std::sqrt(lenSq);
                dir[0] *= invLen;
                dir[1] *= invLen;
                dir[2] *= invLen;

                const size_t ofs = (row * n + col) * 4u;
                const float lr = D3SrgbToLinear(static_cast<float>(rgba[ofs + 0u]) / 255.0f);
                const float lg = D3SrgbToLinear(static_cast<float>(rgba[ofs + 1u]) / 255.0f);
                const float lb = D3SrgbToLinear(static_cast<float>(rgba[ofs + 2u]) / 255.0f);
                const float lum = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
                if (lum <= threshold)
                {
                    continue;
                }
                if (lum > bestAnyLum)
                {
                    bestAnyLum = lum;
                    hasAny = true;
                    std::memcpy(bestAnyDir, dir, sizeof(dir));
                    bestAnyRgb[0] = lr;
                    bestAnyRgb[1] = lg;
                    bestAnyRgb[2] = lb;
                }
                if (dir[2] > 0.02f && lum > bestUpperLum)
                {
                    bestUpperLum = lum;
                    hasUpper = true;
                    std::memcpy(bestUpperDir, dir, sizeof(dir));
                    bestUpperRgb[0] = lr;
                    bestUpperRgb[1] = lg;
                    bestUpperRgb[2] = lb;
                }
            }
        }
    }

    if (hasUpper)
    {
        std::memcpy(outDir, bestUpperDir, sizeof(bestUpperDir));
        std::memcpy(outLinearRgb, bestUpperRgb, sizeof(bestUpperRgb));
        return true;
    }
    if (hasAny)
    {
        std::memcpy(outDir, bestAnyDir, sizeof(bestAnyDir));
        std::memcpy(outLinearRgb, bestAnyRgb, sizeof(bestAnyRgb));
        return true;
    }
    return false;
}

bool BuildD3MetricFogVolume(const D3FogLightInput &input, QrFogVolume &outVolume)
{
    outVolume = {};
    if (!input.valid)
    {
        return false;
    }

    constexpr float kUnitsPerMeter = 40.0f;
    for (int axis = 0; axis < 3; ++axis)
    {
        float lo = std::min(input.minsUnits[axis], input.maxsUnits[axis]);
        float hi = std::max(input.minsUnits[axis], input.maxsUnits[axis]);
        if (!std::isfinite(lo) || !std::isfinite(hi))
        {
            return false;
        }
        if (hi - lo < 1e-3f)
        {
            hi = lo + 1.0f;
        }
        outVolume.pointA.data[axis] = lo / kUnitsPerMeter;
        outVolume.pointB.data[axis] = hi / kUnitsPerMeter;
    }

    // Doom 3 R_FogImage decay: step[256] *= 0.982f per radius bin (DEFAULT_FOG_DISTANCE = 500u).
    // alpha(d) = 1 - 0.982^(255 * d / fogDist) => exponential rate k = 255 * -ln(0.982) / fogDist.
    // QrFogVolume stores half-extinction distance (density = ln(2) / halfExtinctionDistance).
    const float fogDistUnits =
        (std::isfinite(input.fogDistanceUnits) && input.fogDistanceUnits > 1.0f)
            ? input.fogDistanceUnits
            : 500.0f;
    constexpr float kLn2 = 0.6931471805599453f;
    const float decayPerStep = -std::log(0.982f);
    const float halfExtinctionMeters =
        fogDistUnits * (kLn2 / (255.0f * decayPerStep)) / kUnitsPerMeter;
    outVolume.halfExtinctionDistance = std::max(0.05f, halfExtinctionMeters);

    for (int c = 0; c < 3; ++c)
    {
        const float v =
            std::isfinite(input.colorRgb[c]) ? std::clamp(input.colorRgb[c], 0.0f, 1.0f) : 0.0f;
        outVolume.color.data[c] = D3SrgbToLinear(v);
    }
    outVolume.softface = (input.softface >= 1u && input.softface <= 6u) ? input.softface : 0u;
    return true;
}

void SelectTopD3FogVolumes(const std::vector<D3FogLightInput> &inputs,
                           const float viewerPosUnits[3],
                           std::vector<QrFogVolume> &outVolumes,
                           uint32_t maxCount)
{
    outVolumes.clear();
    if (inputs.empty() || maxCount == 0u)
    {
        return;
    }
    const uint32_t limit = std::min<uint32_t>(
        maxCount, static_cast<uint32_t>(QR_MAX_FOG_VOLUMES));

    struct RankedFog
    {
        float distSq = 0.0f;
        uint64_t sortKey = 0ull;
        size_t index = 0;
    };
    std::vector<RankedFog> ranked;
    ranked.reserve(inputs.size());
    for (size_t i = 0; i < inputs.size(); ++i)
    {
        if (!inputs[i].valid)
        {
            continue;
        }
        float distSq = 0.0f;
        for (int a = 0; a < 3; ++a)
        {
            const float lo = std::min(inputs[i].minsUnits[a], inputs[i].maxsUnits[a]);
            const float hi = std::max(inputs[i].minsUnits[a], inputs[i].maxsUnits[a]);
            const float v = viewerPosUnits ? viewerPosUnits[a] : 0.0f;
            const float d = (v < lo) ? (lo - v) : ((v > hi) ? (v - hi) : 0.0f);
            distSq += d * d;
        }
        ranked.push_back(RankedFog{ distSq, inputs[i].sortKey, i });
    }

    std::sort(ranked.begin(), ranked.end(),
              [](const RankedFog &a, const RankedFog &b) {
                  if (a.distSq != b.distSq)
                  {
                      return a.distSq < b.distSq;
                  }
                  if (a.sortKey != b.sortKey)
                  {
                      return a.sortKey < b.sortKey;
                  }
                  return a.index < b.index;
              });

    const size_t take = std::min<size_t>(ranked.size(), limit);
    outVolumes.reserve(take);
    for (size_t i = 0; i < take; ++i)
    {
        QrFogVolume vol{};
        if (BuildD3MetricFogVolume(inputs[ranked[i].index], vol))
        {
            outVolumes.push_back(vol);
        }
    }
}

bool ExtractD3ProcFogVolumesMemory(const std::vector<uint8_t> &bytes,
                                   const std::string &sourceName,
                                   const EditorSceneLoadOptions &options,
                                   const float viewerPosUnits[3],
                                   std::vector<QrFogVolume> &outVolumes,
                                   uint32_t maxCount)
{
    outVolumes.clear();
    if (!IsDoom3ProcMemory(bytes))
    {
        return false;
    }

    std::vector<uint8_t> mapBytes;
    if (!LoadCompanionMapBytes(sourceName, options, mapBytes))
    {
        return true;
    }

    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(options.assets);
    const std::vector<MapEntity> entities = ParseCompanionMapEntities(mapBytes);
    std::vector<D3FogLightInput> inputs;
    uint64_t orderIdx = 0ull;

    for (const MapEntity &ent : entities)
    {
        ++orderIdx;
        if (ToLowerAscii(ent.Get("classname")) != "light")
        {
            continue;
        }
        if (ent.Get("start_off") == "1" || ent.Get("hide") == "1" || ent.Get("parallel") == "1")
        {
            continue;
        }
        const std::string texNorm = NormalizeD3MaterialName(ent.Get("texture"));
        if (texNorm.rfind("fogs/", 0) != 0)
        {
            continue;
        }
        const D3MaterialDef *matDef = matLib ? matLib->Find(texNorm) : nullptr;
        if (matDef != nullptr)
        {
            if (!matDef->isFogLight || matDef->isBlendLight || matDef->spectrum != 0)
            {
                continue;
            }
        }
        else
        {
            // Fallback when no material library is mounted: skip known blendLight fog entries.
            if (texNorm == "fogs/pitfog" || texNorm == "fogs/sentest" || texNorm == "fogs/filter" ||
                texNorm.rfind("fogs/glare", 0) == 0)
            {
                continue;
            }
        }

        D3FogLightInput input{};
        float tint[3] = { 1.0f, 1.0f, 1.0f };
        if (ent.Has("_color"))
        {
            ParseVec3String(ent.Get("_color"), tint, 1.0f, 1.0f, 1.0f);
            const float scale =
                (tint[0] > 1.0f || tint[1] > 1.0f || tint[2] > 1.0f) ? (1.0f / 255.0f) : 1.0f;
            for (int c = 0; c < 3; ++c)
            {
                input.colorRgb[c] =
                    std::clamp(std::isfinite(tint[c]) ? tint[c] * scale : 0.0f, 0.0f, 1.0f);
            }
        }
        else
        {
            input.colorRgb[0] = input.colorRgb[1] = input.colorRgb[2] = 1.0f;
        }

        float fogDist = 500.0f;
        if (ent.Has("shaderParm3") && !ent.Get("shaderParm3").empty())
        {
            const float parsed = std::strtof(ent.Get("shaderParm3").c_str(), nullptr);
            if (std::isfinite(parsed) && parsed > 1.0f)
            {
                fogDist = parsed;
            }
        }
        input.fogDistanceUnits = fogDist;
        input.softface = (texNorm.find("pitfog") != std::string::npos) ? 6u : 0u;

        float basePos[3]{};
        float rot[3][3]{};
        bool hasRot = false;
        float centerOffset[3]{};
        bool hasCenterOffset = false;
        ResolveDoom3LightTransform(ent, basePos, rot, hasRot, centerOffset, hasCenterOffset);

        float lightRadiusVec[3]{};
        const std::string radiusStr = ent.Get("light_radius");
        if (!radiusStr.empty())
        {
            ParseVec3String(radiusStr, lightRadiusVec, 300.0f, 300.0f, 300.0f);
        }
        else
        {
            const float r = ent.Has("light") ? std::strtof(ent.Get("light").c_str(), nullptr) : 300.0f;
            lightRadiusVec[0] = lightRadiusVec[1] = lightRadiusVec[2] = (r > 0.0f ? r : 300.0f);
        }
        const float rx = std::fabs(lightRadiusVec[0]);
        const float ry = std::fabs(lightRadiusVec[1]);
        const float rz = std::fabs(lightRadiusVec[2]);
        float center[3] = { basePos[0], basePos[1], basePos[2] };
        if (hasCenterOffset)
        {
            center[0] += centerOffset[0];
            center[1] += centerOffset[1];
            center[2] += centerOffset[2];
        }
        if (!hasRot)
        {
            input.minsUnits[0] = center[0] - rx;
            input.minsUnits[1] = center[1] - ry;
            input.minsUnits[2] = center[2] - rz;
            input.maxsUnits[0] = center[0] + rx;
            input.maxsUnits[1] = center[1] + ry;
            input.maxsUnits[2] = center[2] + rz;
        }
        else
        {
            float mins[3] = { 1e30f, 1e30f, 1e30f };
            float maxs[3] = { -1e30f, -1e30f, -1e30f };
            for (int sx = -1; sx <= 1; sx += 2)
            {
                for (int sy = -1; sy <= 1; sy += 2)
                {
                    for (int sz = -1; sz <= 1; sz += 2)
                    {
                        const float lx = static_cast<float>(sx) * rx;
                        const float ly = static_cast<float>(sy) * ry;
                        const float lz = static_cast<float>(sz) * rz;
                        for (int a = 0; a < 3; ++a)
                        {
                            const float wp = center[a] + rot[0][a] * lx + rot[1][a] * ly +
                                             rot[2][a] * lz;
                            mins[a] = std::min(mins[a], wp);
                            maxs[a] = std::max(maxs[a], wp);
                        }
                    }
                }
            }
            for (int a = 0; a < 3; ++a)
            {
                input.minsUnits[a] = mins[a];
                input.maxsUnits[a] = maxs[a];
            }
        }
        input.sortKey = orderIdx;
        input.valid = true;
        inputs.push_back(input);
    }

    SelectTopD3FogVolumes(inputs, viewerPosUnits, outVolumes, maxCount);
    return true;
}

namespace
{

bool MatchProcFaceVertex(const QrFloat3D &p0, const QrFloat2D &uv0,
                         const QrFloat3D &p1, const QrFloat2D &uv1)
{
    const float dx = p0.data[0] - p1.data[0];
    const float dy = p0.data[1] - p1.data[1];
    const float dz = p0.data[2] - p1.data[2];
    if ((dx * dx + dy * dy + dz * dz) > (1.0e-2f * 1.0e-2f))
    {
        return false;
    }
    return std::fabs(uv0.data[0] - uv1.data[0]) <= 1.0e-4f &&
           std::fabs(uv0.data[1] - uv1.data[1]) <= 1.0e-4f;
}

bool TryMergeEmissiveTrianglePair(const EditorSurfaceFace &a, const EditorSurfaceFace &b,
                                  EditorSurfaceFace &outQuad)
{
    if (a.positions.size() != 3u || a.texCoords.size() != 3u || a.indexCount != 3u ||
        b.positions.size() != 3u || b.texCoords.size() != 3u || b.indexCount != 3u)
    {
        return false;
    }
    if (a.cluster != b.cluster || a.aliasInstanceId != b.aliasInstanceId)
    {
        return false;
    }
    const float nDot =
        a.normal[0] * b.normal[0] + a.normal[1] * b.normal[1] + a.normal[2] * b.normal[2];
    if (nDot <= 0.999f)
    {
        return false;
    }

    int matchB[3] = { -1, -1, -1 };
    int sharedCount = 0;
    for (int ia = 0; ia < 3; ++ia)
    {
        for (int ib = 0; ib < 3; ++ib)
        {
            if (MatchProcFaceVertex(a.positions[ia], a.texCoords[ia],
                                    b.positions[ib], b.texCoords[ib]))
            {
                matchB[ia] = ib;
                ++sharedCount;
                break;
            }
        }
    }
    if (sharedCount != 2)
    {
        return false;
    }

    int unsharedA = -1;
    for (int ia = 0; ia < 3; ++ia)
    {
        if (matchB[ia] < 0)
        {
            unsharedA = ia;
            break;
        }
    }
    if (unsharedA < 0)
    {
        return false;
    }
    const int s0a = (unsharedA + 1) % 3;
    const int s1a = (unsharedA + 2) % 3;
    const int s0b = matchB[s0a];
    const int s1b = matchB[s1a];
    const int unsharedB = 3 - s0b - s1b;
    // Shared edge must run in opposite winding order in b (s1b -> s0b) for consistent normal.
    if ((s1b + 1) % 3 != s0b)
    {
        return false;
    }

    const QrFloat3D p[4] = {
        a.positions[unsharedA], a.positions[s0a], b.positions[unsharedB], a.positions[s1a]
    };
    const QrFloat2D uv[4] = {
        a.texCoords[unsharedA], a.texCoords[s0a], b.texCoords[unsharedB], a.texCoords[s1a]
    };

    // Strict convexity + winding check against triangle normal.
    for (int k = 0; k < 4; ++k)
    {
        const QrFloat3D &prev = p[k];
        const QrFloat3D &curr = p[(k + 1) & 3];
        const QrFloat3D &next = p[(k + 2) & 3];
        const float e1x = curr.data[0] - prev.data[0];
        const float e1y = curr.data[1] - prev.data[1];
        const float e1z = curr.data[2] - prev.data[2];
        const float e2x = next.data[0] - curr.data[0];
        const float e2y = next.data[1] - curr.data[1];
        const float e2z = next.data[2] - curr.data[2];
        const float cx = e1y * e2z - e1z * e2y;
        const float cy = e1z * e2x - e1x * e2z;
        const float cz = e1x * e2y - e1y * e2x;
        const float turn = cx * a.normal[0] + cy * a.normal[1] + cz * a.normal[2];
        if (!(turn > 1.0e-4f))
        {
            return false;
        }
    }

    // Affine UV consistency check using the 2x2 Gram matrix of triangle a.
    const float u1x = p[1].data[0] - p[0].data[0];
    const float u1y = p[1].data[1] - p[0].data[1];
    const float u1z = p[1].data[2] - p[0].data[2];
    const float u2x = p[3].data[0] - p[0].data[0];
    const float u2y = p[3].data[1] - p[0].data[1];
    const float u2z = p[3].data[2] - p[0].data[2];
    const float dx = p[2].data[0] - p[0].data[0];
    const float dy = p[2].data[1] - p[0].data[1];
    const float dz = p[2].data[2] - p[0].data[2];

    const float g00 = u1x * u1x + u1y * u1y + u1z * u1z;
    const float g01 = u1x * u2x + u1y * u2y + u1z * u2z;
    const float g11 = u2x * u2x + u2y * u2y + u2z * u2z;
    const float det = g00 * g11 - g01 * g01;
    if (std::fabs(det) <= 1.0e-6f)
    {
        return false;
    }
    const float r0 = dx * u1x + dy * u1y + dz * u1z;
    const float r1 = dx * u2x + dy * u2y + dz * u2z;
    const float alpha = (g11 * r0 - g01 * r1) / det;
    const float beta = (g00 * r1 - g01 * r0) / det;

    const float predU =
        uv[0].data[0] + alpha * (uv[1].data[0] - uv[0].data[0]) + beta * (uv[3].data[0] - uv[0].data[0]);
    const float predV =
        uv[0].data[1] + alpha * (uv[1].data[1] - uv[0].data[1]) + beta * (uv[3].data[1] - uv[0].data[1]);
    if (std::fabs(predU - uv[2].data[0]) > 1.0e-3f || std::fabs(predV - uv[2].data[1]) > 1.0e-3f)
    {
        return false;
    }

    outQuad = EditorSurfaceFace{};
    std::memcpy(outQuad.normal, a.normal, sizeof(float) * 3u);
    outQuad.cluster = a.cluster;
    outQuad.aliasInstanceId = a.aliasInstanceId;
    outQuad.positions.assign(p, p + 4);
    outQuad.texCoords.assign(uv, uv + 4);
    return true;
}

struct ProcQuantPosKey
{
    int64_t x = 0;
    int64_t y = 0;
    int64_t z = 0;

    bool operator==(const ProcQuantPosKey &o) const
    {
        return x == o.x && y == o.y && z == o.z;
    }
    bool operator<(const ProcQuantPosKey &o) const
    {
        if (x != o.x)
        {
            return x < o.x;
        }
        if (y != o.y)
        {
            return y < o.y;
        }
        return z < o.z;
    }
};

ProcQuantPosKey MakeProcQuantPosKey(const QrFloat3D &p)
{
    return ProcQuantPosKey{
        static_cast<int64_t>(std::llround(static_cast<double>(p.data[0]) * 100.0)),
        static_cast<int64_t>(std::llround(static_cast<double>(p.data[1]) * 100.0)),
        static_cast<int64_t>(std::llround(static_cast<double>(p.data[2]) * 100.0)),
    };
}

struct ProcUndirectedEdgeKey
{
    ProcQuantPosKey a;
    ProcQuantPosKey b;

    bool operator==(const ProcUndirectedEdgeKey &o) const
    {
        return a == o.a && b == o.b;
    }
};

struct ProcUndirectedEdgeHash
{
    size_t operator()(const ProcUndirectedEdgeKey &k) const noexcept
    {
        size_t h = 1469598103934665603ULL;
        auto mix = [&](int64_t v) {
            h ^= static_cast<size_t>(v);
            h *= 1099511628211ULL;
        };
        mix(k.a.x);
        mix(k.a.y);
        mix(k.a.z);
        mix(k.b.x);
        mix(k.b.y);
        mix(k.b.z);
        return h;
    }
};

ProcUndirectedEdgeKey MakeProcUndirectedEdgeKey(const ProcQuantPosKey &p0,
                                                const ProcQuantPosKey &p1)
{
    return (p1 < p0) ? ProcUndirectedEdgeKey{ p1, p0 } : ProcUndirectedEdgeKey{ p0, p1 };
}

struct ProcFaceUvBasis
{
    QrFloat3D origin{};
    QrFloat2D uvOrigin{};
    float u1[3]{};
    float u2[3]{};
    float g00 = 0.0f;
    float g01 = 0.0f;
    float g11 = 0.0f;
    float det = 0.0f;
    float du1 = 0.0f;
    float dv1 = 0.0f;
    float du2 = 0.0f;
    float dv2 = 0.0f;
    bool valid = false;
};

ProcFaceUvBasis BuildProcFaceUvBasis(const EditorSurfaceFace &f)
{
    ProcFaceUvBasis b;
    if (f.positions.size() != 3u || f.texCoords.size() != 3u)
    {
        return b;
    }
    b.origin = f.positions[0];
    b.uvOrigin = f.texCoords[0];
    for (int k = 0; k < 3; ++k)
    {
        b.u1[k] = f.positions[1].data[k] - b.origin.data[k];
        b.u2[k] = f.positions[2].data[k] - b.origin.data[k];
    }
    b.g00 = b.u1[0] * b.u1[0] + b.u1[1] * b.u1[1] + b.u1[2] * b.u1[2];
    b.g01 = b.u1[0] * b.u2[0] + b.u1[1] * b.u2[1] + b.u1[2] * b.u2[2];
    b.g11 = b.u2[0] * b.u2[0] + b.u2[1] * b.u2[1] + b.u2[2] * b.u2[2];
    b.det = b.g00 * b.g11 - b.g01 * b.g01;
    if (std::fabs(b.det) <= 1.0e-6f)
    {
        return b;
    }
    b.du1 = f.texCoords[1].data[0] - b.uvOrigin.data[0];
    b.dv1 = f.texCoords[1].data[1] - b.uvOrigin.data[1];
    b.du2 = f.texCoords[2].data[0] - b.uvOrigin.data[0];
    b.dv2 = f.texCoords[2].data[1] - b.uvOrigin.data[1];
    b.valid = true;
    return b;
}

bool MatchesProcUvBasis(const ProcFaceUvBasis &b, const QrFloat3D &p, const QrFloat2D &uv)
{
    if (!b.valid)
    {
        return false;
    }
    const float dx = p.data[0] - b.origin.data[0];
    const float dy = p.data[1] - b.origin.data[1];
    const float dz = p.data[2] - b.origin.data[2];
    const float r0 = dx * b.u1[0] + dy * b.u1[1] + dz * b.u1[2];
    const float r1 = dx * b.u2[0] + dy * b.u2[1] + dz * b.u2[2];
    const float alpha = (b.g11 * r0 - b.g01 * r1) / b.det;
    const float beta = (b.g00 * r1 - b.g01 * r0) / b.det;
    const float predU = b.uvOrigin.data[0] + alpha * b.du1 + beta * b.du2;
    const float predV = b.uvOrigin.data[1] + alpha * b.dv1 + beta * b.dv2;
    return std::fabs(predU - uv.data[0]) <= 1.0e-3f &&
           std::fabs(predV - uv.data[1]) <= 1.0e-3f;
}

bool FacesAreCoplanarUvNeighbors(const EditorSurfaceFace &seed, const ProcFaceUvBasis &basis,
                                 const EditorSurfaceFace &cur, const EditorSurfaceFace &cand)
{
    if (cand.positions.size() != 3u || cand.texCoords.size() != 3u || cand.indexCount != 3u ||
        cand.cluster != seed.cluster || cand.aliasInstanceId != seed.aliasInstanceId)
    {
        return false;
    }
    const float nDot =
        seed.normal[0] * cand.normal[0] + seed.normal[1] * cand.normal[1] +
        seed.normal[2] * cand.normal[2];
    if (nDot <= 0.999f)
    {
        return false;
    }
    const float planeDist = std::fabs(
        seed.normal[0] * (cand.positions[0].data[0] - seed.positions[0].data[0]) +
        seed.normal[1] * (cand.positions[0].data[1] - seed.positions[0].data[1]) +
        seed.normal[2] * (cand.positions[0].data[2] - seed.positions[0].data[2]));
    if (planeDist > 0.05f)
    {
        return false;
    }
    int matchCand[3] = { -1, -1, -1 };
    int shared = 0;
    for (int ia = 0; ia < 3; ++ia)
    {
        for (int ib = 0; ib < 3; ++ib)
        {
            if (MatchProcFaceVertex(cur.positions[ia], cur.texCoords[ia],
                                    cand.positions[ib], cand.texCoords[ib]))
            {
                matchCand[ia] = ib;
                ++shared;
                break;
            }
        }
    }
    if (shared != 2)
    {
        return false;
    }
    int unsharedCur = -1;
    for (int ia = 0; ia < 3; ++ia)
    {
        if (matchCand[ia] < 0)
        {
            unsharedCur = ia;
            break;
        }
    }
    if (unsharedCur < 0)
    {
        return false;
    }
    const int s0b = matchCand[(unsharedCur + 1) % 3];
    const int s1b = matchCand[(unsharedCur + 2) % 3];
    if ((s1b + 1) % 3 != s0b)
    {
        return false;
    }
    for (int k = 0; k < 3; ++k)
    {
        if (!MatchesProcUvBasis(basis, cand.positions[k], cand.texCoords[k]))
        {
            return false;
        }
    }
    return true;
}

bool TryBuildConvexFaceFromComponent(const std::vector<EditorSurfaceFace> &faces,
                                     const std::vector<size_t> &comp,
                                     EditorSurfaceFace &outPoly)
{
    if (comp.size() < 2u)
    {
        return false;
    }

    struct HalfEdge
    {
        ProcQuantPosKey k0;
        ProcQuantPosKey k1;
        QrFloat3D p0;
        QrFloat2D uv0;
        bool cancelled = false;
    };
    std::vector<HalfEdge> edges;
    edges.reserve(comp.size() * 3u);
    for (size_t fi : comp)
    {
        const EditorSurfaceFace &f = faces[fi];
        for (int k = 0; k < 3; ++k)
        {
            const int kn = (k + 1) % 3;
            edges.push_back(HalfEdge{
                MakeProcQuantPosKey(f.positions[k]),
                MakeProcQuantPosKey(f.positions[kn]),
                f.positions[k],
                f.texCoords[k],
                false,
            });
        }
    }

    for (size_t i = 0; i < edges.size(); ++i)
    {
        if (edges[i].cancelled)
        {
            continue;
        }
        for (size_t j = i + 1u; j < edges.size(); ++j)
        {
            if (!edges[j].cancelled &&
                edges[i].k0 == edges[j].k1 && edges[i].k1 == edges[j].k0)
            {
                edges[i].cancelled = true;
                edges[j].cancelled = true;
                break;
            }
        }
    }

    std::vector<const HalfEdge *> boundary;
    boundary.reserve(edges.size());
    for (const HalfEdge &e : edges)
    {
        if (!e.cancelled)
        {
            boundary.push_back(&e);
        }
    }
    if (boundary.size() < 3u)
    {
        return false;
    }

    std::vector<const HalfEdge *> loop;
    loop.reserve(boundary.size());
    std::vector<uint8_t> used(boundary.size(), 0u);
    loop.push_back(boundary[0]);
    used[0] = 1u;
    while (loop.size() < boundary.size())
    {
        const ProcQuantPosKey &need = loop.back()->k1;
        size_t matchIdx = boundary.size();
        for (size_t j = 0; j < boundary.size(); ++j)
        {
            if (!used[j] && boundary[j]->k0 == need)
            {
                if (matchIdx != boundary.size())
                {
                    return false; // Branching boundary vertex
                }
                matchIdx = j;
            }
        }
        if (matchIdx == boundary.size())
        {
            return false; // Disconnected loop / hole
        }
        used[matchIdx] = 1u;
        loop.push_back(boundary[matchIdx]);
    }
    if (!(loop.back()->k1 == loop.front()->k0))
    {
        return false;
    }

    // Strip collinear intermediate vertices (dmap T-junctions) to recover minimal quad/polygon.
    std::vector<QrFloat3D> pts;
    std::vector<QrFloat2D> uvs;
    pts.reserve(loop.size());
    uvs.reserve(loop.size());
    for (const HalfEdge *e : loop)
    {
        pts.push_back(e->p0);
        uvs.push_back(e->uv0);
    }

    const float *n = faces[comp[0]].normal;
    bool removedAny = true;
    while (removedAny && pts.size() >= 4u)
    {
        removedAny = false;
        for (size_t i = 0; i < pts.size(); ++i)
        {
            const size_t prev = (i + pts.size() - 1u) % pts.size();
            const size_t next = (i + 1u) % pts.size();
            const float e1[3] = {
                pts[i].data[0] - pts[prev].data[0],
                pts[i].data[1] - pts[prev].data[1],
                pts[i].data[2] - pts[prev].data[2],
            };
            const float e2[3] = {
                pts[next].data[0] - pts[i].data[0],
                pts[next].data[1] - pts[i].data[1],
                pts[next].data[2] - pts[i].data[2],
            };
            const float len1 = std::sqrt(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]);
            const float len2 = std::sqrt(e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2]);
            const float dot12 = e1[0] * e2[0] + e1[1] * e2[1] + e1[2] * e2[2];
            const float c[3] = {
                e1[1] * e2[2] - e1[2] * e2[1],
                e1[2] * e2[0] - e1[0] * e2[2],
                e1[0] * e2[1] - e1[1] * e2[0],
            };
            const float cLen = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
            if (len1 > 1.0e-5f && len2 > 1.0e-5f && dot12 > 0.0f &&
                cLen <= 1.0e-4f * len1 * len2)
            {
                pts.erase(pts.begin() + static_cast<std::ptrdiff_t>(i));
                uvs.erase(uvs.begin() + static_cast<std::ptrdiff_t>(i));
                removedAny = true;
                break;
            }
        }
    }

    if (pts.size() < 3u || pts.size() > 8u)
    {
        return false;
    }

    // Strict convexity + CCW check against component normal.
    for (size_t k = 0; k < pts.size(); ++k)
    {
        const QrFloat3D &p0 = pts[k];
        const QrFloat3D &p1 = pts[(k + 1u) % pts.size()];
        const QrFloat3D &p2 = pts[(k + 2u) % pts.size()];
        const float e1x = p1.data[0] - p0.data[0];
        const float e1y = p1.data[1] - p0.data[1];
        const float e1z = p1.data[2] - p0.data[2];
        const float e2x = p2.data[0] - p1.data[0];
        const float e2y = p2.data[1] - p1.data[1];
        const float e2z = p2.data[2] - p1.data[2];
        const float cx = e1y * e2z - e1z * e2y;
        const float cy = e1z * e2x - e1x * e2z;
        const float cz = e1x * e2y - e1y * e2x;
        if (!((cx * n[0] + cy * n[1] + cz * n[2]) > 1.0e-4f))
        {
            return false;
        }
    }

    outPoly = EditorSurfaceFace{};
    std::memcpy(outPoly.normal, n, sizeof(float) * 3u);
    outPoly.cluster = faces[comp[0]].cluster;
    outPoly.aliasInstanceId = faces[comp[0]].aliasInstanceId;
    outPoly.positions = std::move(pts);
    outPoly.texCoords = std::move(uvs);
    return true;
}

} // namespace

size_t MergeCoplanarEmissiveFaces(EditorScene &scene)
{
    size_t totalMerged = 0u;
    for (EditorSurface &surf : scene.surfaces)
    {
        if (surf.isOverlayOnly || surf.faces.size() < 2u || surf.indices.empty())
        {
            continue;
        }

        const size_t faceCount = surf.faces.size();
        std::unordered_map<ProcUndirectedEdgeKey, std::vector<size_t>, ProcUndirectedEdgeHash>
            edgeToFaces;
        edgeToFaces.reserve(faceCount * 3u);
        for (size_t fi = 0; fi < faceCount; ++fi)
        {
            const EditorSurfaceFace &f = surf.faces[fi];
            if (f.positions.size() != 3u || f.indexCount != 3u)
            {
                continue;
            }
            const ProcQuantPosKey pk[3] = {
                MakeProcQuantPosKey(f.positions[0]),
                MakeProcQuantPosKey(f.positions[1]),
                MakeProcQuantPosKey(f.positions[2]),
            };
            for (int k = 0; k < 3; ++k)
            {
                edgeToFaces[MakeProcUndirectedEdgeKey(pk[k], pk[(k + 1) % 3])].push_back(fi);
            }
        }

        std::vector<uint8_t> visited(faceCount, 0u);
        std::vector<uint32_t> newIndices;
        newIndices.reserve(surf.indices.size());
        std::vector<EditorSurfaceFace> newFaces;
        newFaces.reserve(faceCount);
        size_t surfReduction = 0u;

        auto appendSingleFace = [&](const EditorSurfaceFace &srcFace) {
            EditorSurfaceFace f = srcFace;
            if (f.indexCount > 0u &&
                static_cast<uint64_t>(f.firstIndex) + f.indexCount <= surf.indices.size())
            {
                const uint32_t newFirst = static_cast<uint32_t>(newIndices.size());
                newIndices.insert(newIndices.end(),
                                  surf.indices.begin() + f.firstIndex,
                                  surf.indices.begin() + f.firstIndex + f.indexCount);
                f.firstIndex = newFirst;
            }
            newFaces.push_back(std::move(f));
        };

        std::vector<size_t> comp;
        for (size_t i = 0; i < faceCount; ++i)
        {
            if (visited[i])
            {
                continue;
            }
            visited[i] = 1u;
            const EditorSurfaceFace &seed = surf.faces[i];
            if (seed.positions.size() != 3u || seed.indexCount != 3u)
            {
                appendSingleFace(seed);
                continue;
            }
            const ProcFaceUvBasis basis = BuildProcFaceUvBasis(seed);
            if (!basis.valid)
            {
                appendSingleFace(seed);
                continue;
            }

            comp.clear();
            comp.push_back(i);
            for (size_t q = 0; q < comp.size() && comp.size() < 64u; ++q)
            {
                const EditorSurfaceFace &cur = surf.faces[comp[q]];
                const ProcQuantPosKey pk[3] = {
                    MakeProcQuantPosKey(cur.positions[0]),
                    MakeProcQuantPosKey(cur.positions[1]),
                    MakeProcQuantPosKey(cur.positions[2]),
                };
                for (int k = 0; k < 3 && comp.size() < 64u; ++k)
                {
                    const auto it =
                        edgeToFaces.find(MakeProcUndirectedEdgeKey(pk[k], pk[(k + 1) % 3]));
                    if (it == edgeToFaces.end())
                    {
                        continue;
                    }
                    for (size_t nb : it->second)
                    {
                        if (!visited[nb] &&
                            FacesAreCoplanarUvNeighbors(seed, basis, cur, surf.faces[nb]))
                        {
                            visited[nb] = 1u;
                            comp.push_back(nb);
                            if (comp.size() >= 64u)
                            {
                                break;
                            }
                        }
                    }
                }
            }

            if (comp.size() == 1u)
            {
                appendSingleFace(seed);
                continue;
            }

            EditorSurfaceFace mergedPoly;
            bool indicesOk = true;
            for (size_t fi : comp)
            {
                const EditorSurfaceFace &cf = surf.faces[fi];
                if (static_cast<uint64_t>(cf.firstIndex) + cf.indexCount > surf.indices.size())
                {
                    indicesOk = false;
                    break;
                }
            }

            if (indicesOk && TryBuildConvexFaceFromComponent(surf.faces, comp, mergedPoly))
            {
                mergedPoly.firstIndex = static_cast<uint32_t>(newIndices.size());
                mergedPoly.indexCount = 0u;
                for (size_t fi : comp)
                {
                    const EditorSurfaceFace &cf = surf.faces[fi];
                    newIndices.insert(newIndices.end(),
                                      surf.indices.begin() + cf.firstIndex,
                                      surf.indices.begin() + cf.firstIndex + cf.indexCount);
                    mergedPoly.indexCount += cf.indexCount;
                }
                newFaces.push_back(std::move(mergedPoly));
                surfReduction += comp.size() - 1u;
                continue;
            }

            // Fallback for non-convex or >8-vert components: greedy pairwise quad merge.
            std::vector<uint8_t> paired(comp.size(), 0u);
            for (size_t aIdx = 0; aIdx < comp.size(); ++aIdx)
            {
                if (paired[aIdx])
                {
                    continue;
                }
                const EditorSurfaceFace &fa = surf.faces[comp[aIdx]];
                bool didPair = false;
                for (size_t bIdx = aIdx + 1u; bIdx < comp.size(); ++bIdx)
                {
                    if (paired[bIdx])
                    {
                        continue;
                    }
                    const EditorSurfaceFace &fb = surf.faces[comp[bIdx]];
                    EditorSurfaceFace quad;
                    if (indicesOk && TryMergeEmissiveTrianglePair(fa, fb, quad))
                    {
                        paired[aIdx] = 1u;
                        paired[bIdx] = 1u;
                        quad.firstIndex = static_cast<uint32_t>(newIndices.size());
                        quad.indexCount = fa.indexCount + fb.indexCount;
                        newIndices.insert(newIndices.end(),
                                          surf.indices.begin() + fa.firstIndex,
                                          surf.indices.begin() + fa.firstIndex + fa.indexCount);
                        newIndices.insert(newIndices.end(),
                                          surf.indices.begin() + fb.firstIndex,
                                          surf.indices.begin() + fb.firstIndex + fb.indexCount);
                        newFaces.push_back(std::move(quad));
                        ++surfReduction;
                        didPair = true;
                        break;
                    }
                }
                if (!didPair)
                {
                    appendSingleFace(fa);
                }
            }
        }

        if (surfReduction > 0u)
        {
            surf.indices.swap(newIndices);
            surf.faces.swap(newFaces);
            totalMerged += surfReduction;
        }
    }
    return totalMerged;
}
