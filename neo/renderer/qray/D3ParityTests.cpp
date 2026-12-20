#include "Assets.h"
#include "D3DynamicWinding.h"
#include "D3EditorAdapter.h"
#include "D3FrontendPolicy.h"
#include "D3ImageDecoder.h"
#include "D3Material.h"
#include "D3Model.h"
#include "D3Proc.h"
#include "D3QrayParamRegistry.h"
#include "D3RasterBatcher.h"
#include "EditorDtalPipeline.h"
#include "EditorMaterial.h"
#include "EditorOverlayPipeline.h"
#include "EditorSession.h"
#include "EditorSettings.h"
#include "Scene.h"

#include <qray/audio_acoustics.h>
#include <qray/effects_policy.h>
#include <qray/mesh_cut.h>
#include <qray/physics.h>
#include <qray/rig.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

int gFailures = 0;

void Expect(bool cond, const std::string &label)
{
    if (!cond)
    {
        std::cerr << "[FAIL] " << label << "\n";
        ++gFailures;
    }
    else
    {
        std::cout << "[PASS] " << label << "\n";
    }
}

void WriteBe16(std::vector<uint8_t> &buf, uint16_t v)
{
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void WriteBe32(std::vector<uint8_t> &buf, uint32_t v)
{
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void WriteBeFloat(std::vector<uint8_t> &buf, float f)
{
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    WriteBe32(buf, u);
}

void WriteIffChunk(std::vector<uint8_t> &dst, const char tag[4], const std::vector<uint8_t> &payload)
{
    dst.insert(dst.end(), tag, tag + 4);
    WriteBe32(dst, static_cast<uint32_t>(payload.size()));
    dst.insert(dst.end(), payload.begin(), payload.end());
    if (payload.size() & 1u)
    {
        dst.push_back(0u);
    }
}

std::vector<uint8_t> BuildSyntheticSolidTga2x2(uint8_t r, uint8_t g, uint8_t b)
{
    std::vector<uint8_t> tga(18, 0u);
    tga[2] = 2u;  // Uncompressed RGB
    tga[12] = 2u; // width = 2
    tga[14] = 2u; // height = 2
    tga[16] = 24u;
    tga[17] = 0x20u; // top-down
    for (int i = 0; i < 4; ++i)
    {
        tga.push_back(b);
        tga.push_back(g);
        tga.push_back(r);
    }
    return tga;
}

std::vector<uint8_t> BuildSyntheticTga2x2()
{
    std::vector<uint8_t> tga(18, 0u);
    tga[2] = 2u;  // Uncompressed RGB
    tga[12] = 2u; // width = 2
    tga[14] = 2u; // height = 2
    tga[16] = 24u;
    tga[17] = 0x20u; // top-down
    // BGR pixels: Red, Green, Blue, White
    const uint8_t px[12] = {
        0, 0, 255,   // red
        0, 255, 0,   // green
        255, 0, 0,   // blue
        255, 255, 255
    };
    tga.insert(tga.end(), px, px + 12);
    return tga;
}

std::vector<uint8_t> BuildSyntheticHeightTga4x4()
{
    std::vector<uint8_t> tga(18, 0u);
    tga[2] = 11u; // RLE grayscale
    tga[12] = 4u;
    tga[14] = 4u;
    tga[16] = 8u;
    tga[17] = 0x20u;
    // RLE packet: row 0 = 64, row 1 = 128, row 2 = 255, row 3 = 128
    const uint8_t rle[] = {
        0x83, 64,
        0x83, 128,
        0x83, 255,
        0x83, 128,
    };
    tga.insert(tga.end(), rle, rle + sizeof(rle));
    return tga;
}

std::vector<uint8_t> BuildSyntheticLwoBoxFace()
{
    // Single Z+ quad in LightWave space (X=right, Y=up -> becomes Z in D3, Z=depth -> becomes Y in D3)
    // Vertices in Doom 3 desired CCW XY plane (+Z): (0,0,0), (10,0,0), (10,10,0), (0,10,0)
    // In LightWave (X, Z, Y) before swizzle (x, z, y): (0,0,0), (0,0,10), (10,0,10), (10,0,0) -> CW in LW -> CCW after swizzle + reverse!
    std::vector<uint8_t> body;

    std::vector<uint8_t> tags;
    const char surfName[] = "textures/test/brick";
    tags.insert(tags.end(), surfName, surfName + sizeof(surfName)); // includes '\0' (even: 20 bytes)
    WriteIffChunk(body, "TAGS", tags);

    std::vector<uint8_t> pnts;
    const float coords[4][3] = {
        { 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 10.0f },
        { 10.0f, 0.0f, 10.0f },
        { 10.0f, 0.0f, 0.0f },
    };
    for (int i = 0; i < 4; ++i)
    {
        WriteBeFloat(pnts, coords[i][0]);
        WriteBeFloat(pnts, coords[i][1]);
        WriteBeFloat(pnts, coords[i][2]);
    }
    WriteIffChunk(body, "PNTS", pnts);

    std::vector<uint8_t> pols;
    const char faceTag[4] = { 'F', 'A', 'C', 'E' };
    pols.insert(pols.end(), faceTag, faceTag + 4);
    WriteBe16(pols, 4u);
    WriteBe16(pols, 0u);
    WriteBe16(pols, 1u);
    WriteBe16(pols, 2u);
    WriteBe16(pols, 3u);
    WriteIffChunk(body, "POLS", pols);

    std::vector<uint8_t> ptag;
    const char surfTag[4] = { 'S', 'U', 'R', 'F' };
    ptag.insert(ptag.end(), surfTag, surfTag + 4);
    WriteBe16(ptag, 0u); // poly 0
    WriteBe16(ptag, 0u); // tag 0
    WriteIffChunk(body, "PTAG", ptag);

    std::vector<uint8_t> vmap;
    const char uvTag[4] = { 'T', 'X', 'U', 'V' };
    vmap.insert(vmap.end(), uvTag, uvTag + 4);
    WriteBe16(vmap, 2u);
    const char uvName[] = "UV";
    vmap.insert(vmap.end(), uvName, uvName + sizeof(uvName));
    if ((sizeof(uvName)) & 1u)
    {
        vmap.push_back(0u);
    }
    for (uint16_t i = 0; i < 4; ++i)
    {
        WriteBe16(vmap, i);
        WriteBeFloat(vmap, (i >= 2) ? 1.0f : 0.0f);
        WriteBeFloat(vmap, (i == 1 || i == 2) ? 1.0f : 0.0f);
    }
    WriteIffChunk(body, "VMAP", vmap);

    std::vector<uint8_t> form;
    const char fTag[4] = { 'F', 'O', 'R', 'M' };
    const char lwo2[4] = { 'L', 'W', 'O', '2' };
    form.insert(form.end(), fTag, fTag + 4);
    WriteBe32(form, static_cast<uint32_t>(4u + body.size()));
    form.insert(form.end(), lwo2, lwo2 + 4);
    form.insert(form.end(), body.begin(), body.end());
    return form;
}

bool WriteFileBytes(const std::filesystem::path &path, const void *data, size_t size)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary);
    if (!f)
    {
        return false;
    }
    f.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
    return f.good();
}

std::vector<uint8_t> BuildSyntheticRgbaTga(uint32_t w, uint32_t h, const std::vector<uint8_t> &rgba,
                                           bool withAlpha)
{
    std::vector<uint8_t> tga(18, 0u);
    tga[2] = 2u; // Uncompressed truecolor
    tga[12] = static_cast<uint8_t>(w & 0xFFu);
    tga[13] = static_cast<uint8_t>((w >> 8) & 0xFFu);
    tga[14] = static_cast<uint8_t>(h & 0xFFu);
    tga[15] = static_cast<uint8_t>((h >> 8) & 0xFFu);
    tga[16] = withAlpha ? 32u : 24u;
    tga[17] = withAlpha ? 0x28u : 0x20u; // top-down
    const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    tga.reserve(18u + pxCount * (withAlpha ? 4u : 3u));
    for (size_t i = 0; i < pxCount; ++i)
    {
        tga.push_back(rgba[i * 4u + 2u]); // B
        tga.push_back(rgba[i * 4u + 1u]); // G
        tga.push_back(rgba[i * 4u + 0u]); // R
        if (withAlpha)
        {
            tga.push_back(rgba[i * 4u + 3u]); // A
        }
    }
    return tga;
}

std::string ToLowerAsciiStr(const std::string &s)
{
    std::string out = s;
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool ContainsAsciiInsensitive(const std::string &haystack, const std::string &needle)
{
    return ToLowerAsciiStr(haystack).find(ToLowerAsciiStr(needle)) != std::string::npos;
}

size_t CountRedPixels(const std::vector<uint8_t> &rgba)
{
    size_t count = 0;
    for (size_t i = 0; i + 3u < rgba.size(); i += 4u)
    {
        if (rgba[i + 0u] > 200u && rgba[i + 1u] < 50u && rgba[i + 2u] < 50u)
        {
            ++count;
        }
    }
    return count;
}

size_t CountMagentaPixels(const std::vector<uint8_t> &rgba)
{
    size_t count = 0;
    for (size_t i = 0; i + 3u < rgba.size(); i += 4u)
    {
        if (rgba[i + 0u] > 200u && rgba[i + 1u] < 50u && rgba[i + 2u] > 200u)
        {
            ++count;
        }
    }
    return count;
}

void SkyFacePixelDir(int face, int x, int y, int size, float outDir[3])
{
    // Exact mapping used by QuakeRaySDK EditorSceneRuntime::UploadSkyboxGeometry
    // (kSkyTexOrder = {0, 2, 1, 3, 4, 5}, kStToVec).
    const float denom = static_cast<float>(std::max(1, size - 1));
    const float s = -1.0f + 2.0f * static_cast<float>(x) / denom;
    const float t = 1.0f - 2.0f * static_cast<float>(y) / denom;
    switch (face)
    {
    case 0: // +X
        outDir[0] = 1.0f;
        outDir[1] = -s;
        outDir[2] = t;
        break;
    case 1: // +Y
        outDir[0] = s;
        outDir[1] = 1.0f;
        outDir[2] = t;
        break;
    case 2: // -X
        outDir[0] = -1.0f;
        outDir[1] = s;
        outDir[2] = t;
        break;
    case 3: // -Y
        outDir[0] = -s;
        outDir[1] = -1.0f;
        outDir[2] = t;
        break;
    case 4: // +Z
        outDir[0] = -t;
        outDir[1] = -s;
        outDir[2] = 1.0f;
        break;
    default: // -Z (face 5)
        outDir[0] = t;
        outDir[1] = -s;
        outDir[2] = -1.0f;
        break;
    }
}

void SkyDirToRgb(const float dir[3], uint8_t outRgb[3])
{
    const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    const float inv = (len > 1e-6f) ? (1.0f / len) : 0.0f;
    for (int c = 0; c < 3; ++c)
    {
        const float v = 128.0f + 115.0f * (dir[c] * inv);
        outRgb[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
    }
}

std::vector<uint8_t> TransformCameraFaceToDoom3Native(int slot, const std::vector<uint8_t> &src,
                                                      int size)
{
    // Exact forward transform from Doom 3 R_LoadCubeImages (Image_files.cpp:978-1001).
    const size_t n = static_cast<size_t>(size);
    std::vector<uint8_t> dst(n * n * 4u, 255u);
    for (size_t y = 0; y < n; ++y)
    {
        for (size_t x = 0; x < n; ++x)
        {
            size_t sx = x;
            size_t sy = y;
            if (slot == 0 || slot == 4 || slot == 5)
            {
                sx = y;
                sy = x;
            }
            else if (slot == 1)
            {
                sy = n - 1u - y;
            }
            else if (slot == 2)
            {
                sx = n - 1u - y;
                sy = n - 1u - x;
            }
            else if (slot == 3)
            {
                sx = n - 1u - x;
            }
            std::memcpy(&dst[(y * n + x) * 4u], &src[(sy * n + sx) * 4u], 4u);
        }
    }
    return dst;
}

double SkyEdgeDiff(const std::vector<uint8_t> &a, int ax0, int ay0, int adx, int ady,
                   const std::vector<uint8_t> &b, int bx0, int by0, int bdx, int bdy, int size)
{
    double sum = 0.0;
    for (int k = 0; k < size; ++k)
    {
        const size_t ia = (static_cast<size_t>(ay0 + k * ady) * static_cast<size_t>(size) +
                           static_cast<size_t>(ax0 + k * adx)) *
                          4u;
        const size_t ib = (static_cast<size_t>(by0 + k * bdy) * static_cast<size_t>(size) +
                           static_cast<size_t>(bx0 + k * bdx)) *
                          4u;
        for (int c = 0; c < 3; ++c)
        {
            sum += std::abs(static_cast<int>(a[ia + c]) - static_cast<int>(b[ib + c]));
        }
    }
    return sum / (static_cast<double>(size) * 3.0);
}

void ComputeSkySeamDiffs(const std::array<std::vector<uint8_t>, 6> &f, uint32_t size,
                         std::array<double, 12> &outDiffs)
{
    const int n = static_cast<int>(size);
    const int m = n - 1;
    // 4 horizontal seams: +X/-Y, -Y/-X, -X/+Y, +Y/+X
    outDiffs[0] = SkyEdgeDiff(f[0], m, 0, 0, 1, f[3], 0, 0, 0, 1, n);
    outDiffs[1] = SkyEdgeDiff(f[3], m, 0, 0, 1, f[2], 0, 0, 0, 1, n);
    outDiffs[2] = SkyEdgeDiff(f[2], m, 0, 0, 1, f[1], 0, 0, 0, 1, n);
    outDiffs[3] = SkyEdgeDiff(f[1], m, 0, 0, 1, f[0], 0, 0, 0, 1, n);
    // 4 upper (+Z, face 4) seams
    outDiffs[4] = SkyEdgeDiff(f[0], 0, 0, 1, 0, f[4], 0, m, 1, 0, n);
    outDiffs[5] = SkyEdgeDiff(f[2], 0, 0, 1, 0, f[4], m, 0, -1, 0, n);
    outDiffs[6] = SkyEdgeDiff(f[1], 0, 0, 1, 0, f[4], 0, 0, 0, 1, n);
    outDiffs[7] = SkyEdgeDiff(f[3], 0, 0, 1, 0, f[4], m, m, 0, -1, n);
    // 4 lower (-Z, face 5) seams
    outDiffs[8] = SkyEdgeDiff(f[0], 0, m, 1, 0, f[5], 0, 0, 1, 0, n);
    outDiffs[9] = SkyEdgeDiff(f[2], 0, m, 1, 0, f[5], m, m, -1, 0, n);
    outDiffs[10] = SkyEdgeDiff(f[1], 0, m, 1, 0, f[5], 0, m, 0, -1, n);
    outDiffs[11] = SkyEdgeDiff(f[3], 0, m, 1, 0, f[5], m, 0, 0, 1, n);
}

struct WindingStats
{
    size_t inconsistentEdges = 0;
    double signedVolume = 0.0;
    size_t positiveNormalDots = 0;
    size_t validTris = 0;
};

WindingStats AnalyzeMeshWinding(const std::vector<QrVertex> &verts,
                                const std::vector<uint32_t> &indices, size_t startOffset,
                                size_t stride)
{
    WindingStats st{};
    std::map<std::pair<uint32_t, uint32_t>, int> dirEdges;
    for (size_t t = startOffset; t + 2u < indices.size(); t += stride)
    {
        const uint32_t i0 = indices[t + 0u];
        const uint32_t i1 = indices[t + 1u];
        const uint32_t i2 = indices[t + 2u];
        if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size())
        {
            continue;
        }
        const uint32_t tri[3] = { i0, i1, i2 };
        for (int e = 0; e < 3; ++e)
        {
            const std::pair<uint32_t, uint32_t> de{ tri[e], tri[(e + 1) % 3] };
            if (++dirEdges[de] > 1)
            {
                ++st.inconsistentEdges;
            }
        }
        const float *p0 = verts[i0].position;
        const float *p1 = verts[i1].position;
        const float *p2 = verts[i2].position;
        const double cx = static_cast<double>(p1[1]) * p2[2] - static_cast<double>(p1[2]) * p2[1];
        const double cy = static_cast<double>(p1[2]) * p2[0] - static_cast<double>(p1[0]) * p2[2];
        const double cz = static_cast<double>(p1[0]) * p2[1] - static_cast<double>(p1[1]) * p2[0];
        st.signedVolume += (p0[0] * cx + p0[1] * cy + p0[2] * cz) / 6.0;

        const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
        const float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
        float fn[3]{};
        d3dyn::Cross3(e1, e2, fn);
        if (fn[0] * fn[0] + fn[1] * fn[1] + fn[2] * fn[2] > 1e-12f)
        {
            ++st.validTris;
            const float avgN[3] = {
                verts[i0].normal[0] + verts[i1].normal[0] + verts[i2].normal[0],
                verts[i0].normal[1] + verts[i1].normal[1] + verts[i2].normal[1],
                verts[i0].normal[2] + verts[i1].normal[2] + verts[i2].normal[2],
            };
            if (fn[0] * avgN[0] + fn[1] * avgN[1] + fn[2] * avgN[2] > 0.0f)
            {
                ++st.positiveNormalDots;
            }
        }
    }
    return st;
}

void RunSyntheticTests()
{
    std::cout << "=== Synthetic Parity Tests ===\n";

    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "qray_d3_parity_test_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    const std::vector<uint8_t> tga2x2 = BuildSyntheticTga2x2();
    const std::vector<uint8_t> specTga = BuildSyntheticSolidTga2x2(220u, 220u, 220u);
    const std::vector<uint8_t> heightTga = BuildSyntheticHeightTga4x4();
    Expect(WriteFileBytes(tmpDir / "textures/test/brick_d.tga", tga2x2.data(), tga2x2.size()),
           "write synthetic brick_d.tga");
    Expect(WriteFileBytes(tmpDir / "textures/test/brick_s.tga", specTga.data(), specTga.size()),
           "write synthetic brick_s.tga");
    Expect(WriteFileBytes(tmpDir / "textures/test/brick_h.tga", heightTga.data(), heightTga.size()),
           "write synthetic brick_h.tga");

    const std::string mtrText = R"(
table testTable { clamp { 0, 1 } }
skin testSkin { * textures/test/brick }

textures/test/brick
{
    diffusemap textures/test/brick_d.tga
    bumpmap addnormals(textures/test/brick_h.tga, heightmap(textures/test/brick_h.tga, 4))
    specularmap makealpha(textures/test/brick_d.tga)
}

textures/test/metal
{
    diffusemap textures/test/brick_d.tga
    specularmap textures/test/brick_s.tga
}

textures/test/foliage
{
    twoSided
    {
        blend diffusemap
        map textures/test/brick_d.tga
        alphaTest 0.5
    }
}

textures/test/scorch
{
    DECAL_MACRO
    translucent
    {
        blend filter
        map textures/test/brick_d.tga
    }
}

textures/common/caulk
{
    noDraw
}
)";
    Expect(WriteFileBytes(tmpDir / "materials/test.mtr", mtrText.data(), mtrText.size()),
           "write synthetic test.mtr");

    const std::vector<uint8_t> lwoBytes = BuildSyntheticLwoBoxFace();
    Expect(WriteFileBytes(tmpDir / "models/test/quad.lwo", lwoBytes.data(), lwoBytes.size()),
           "write synthetic quad.lwo");

    const std::string aseText = R"(*3DSMAX_ASCIIEXPORT 200
*MATERIAL_LIST {
    *MATERIAL_COUNT 1
    *MATERIAL 0 {
        *MATERIAL_NAME "brick"
        *MAP_DIFFUSE {
            *BITMAP "W:\doom\base\textures\test\brick.tga"
        }
    }
}
*GEOMOBJECT {
    *NODE_NAME "Box01"
    *MATERIAL_REF 0
    *MESH {
        *MESH_NUMVERTEX 3
        *MESH_NUMFACES 1
        *MESH_VERTEX_LIST {
            *MESH_VERTEX 0 0 0 0
            *MESH_VERTEX 1 16 0 0
            *MESH_VERTEX 2 0 16 0
        }
        *MESH_FACE_LIST {
            *MESH_FACE 0: A: 0 B: 1 C: 2
        }
        *MESH_NUMTVERTEX 3
        *MESH_TVERTLIST {
            *MESH_TVERT 0 0 0 0
            *MESH_TVERT 1 1 0 0
            *MESH_TVERT 2 0 1 0
        }
        *MESH_TFACELIST {
            *MESH_TFACE 0 0 1 2
        }
    }
}
)";
    Expect(WriteFileBytes(tmpDir / "models/test/tri.ase", aseText.data(), aseText.size()),
           "write synthetic tri.ase");

    // Synthetic .proc: CW floor (+Z normal), twoSided quad, helper caulk quad, overlay decal quad
    const std::string procText = R"(mapProcFile003

model { "_area0" 4
  { "textures/test/brick" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 0 64 0 0 1 0 0 1 ) ( 64 0 0 1 0 0 0 1 )
    0 1 2
  }
  { "textures/test/foliage" 3 3
    ( 0 0 32 0 0 0 0 1 ) ( 0 32 32 0 1 0 0 1 ) ( 32 0 32 1 0 0 0 1 )
    0 1 2
  }
  { "textures/common/caulk" 3 3
    ( 0 0 10 0 0 0 0 1 ) ( 0 10 10 0 1 0 0 1 ) ( 10 0 10 1 0 0 0 1 )
    0 1 2
  }
  { "textures/test/scorch" 3 3
    ( 4 4 1 0 0 0 0 1 ) ( 4 20 1 0 1 0 0 1 ) ( 20 4 1 1 0 0 0 1 )
    0 1 2
  }
}

interAreaPortals { 1 0 }

nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
    Expect(WriteFileBytes(tmpDir / "maps/test_room.proc", procText.data(), procText.size()),
           "write synthetic test_room.proc");

    const std::string mapText = R"(
{
"classname" "worldspawn"
}
{
"classname" "info_player_start"
"origin" "16 16 0"
"angle" "90"
}
{
"classname" "light"
"origin" "16 16 48"
"light_center" "0 0 -16"
"light_radius" "200 200 200"
"_color" "1 0.5 0.25"
}
)";
    Expect(WriteFileBytes(tmpDir / "maps/test_room.map", mapText.data(), mapText.size()),
           "write synthetic test_room.map");

    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());

    // Test image decoders & programs
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    std::string resolved;
    Expect(LoadD3ImageFromAssets(&assets, "textures/test/brick_d", rgba, w, h, resolved) &&
               w == 2 && h == 2 && rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 0,
           "TGA 24-bit decode orientation & BGR->RGB");
    Expect(LoadD3ImageFromAssets(&assets, "heightmap(textures/test/brick_h, 4)", rgba, w, h, resolved) &&
               w == 4 && h == 4 && rgba[2] > 128,
           "RLE grayscale TGA + heightmap() normal output");
    Expect(LoadD3ImageFromAssets(&assets, "makealpha(textures/test/brick_d)", rgba, w, h, resolved) &&
               rgba[0] == 255 && rgba[1] == 255 && rgba[2] == 255 && rgba[3] == 85,
           "makealpha() sets RGB=255 and A=avg");
    Expect(LoadD3ImageFromAssets(&assets, "_flat", rgba, w, h, resolved) &&
               rgba[0] == 128 && rgba[1] == 128 && rgba[2] == 255,
           "_flat builtin image");

    // Test material parser
    D3MaterialLibrary matLib;
    Expect(matLib.LoadFromAssets(&assets) && matLib.Count() >= 4, "synthetic .mtr library parsed");
    const D3MaterialDef brick = matLib.ResolveOrImplicit("textures/test/brick");
    const D3MaterialDef foliage = matLib.ResolveOrImplicit("textures/test/foliage");
    const D3MaterialDef scorch = matLib.ResolveOrImplicit("textures/test/scorch");
    const D3MaterialDef caulk = matLib.ResolveOrImplicit("textures/common/caulk");
    const D3MaterialDef metal = matLib.ResolveOrImplicit("textures/test/metal");
    Expect(!brick.IsOverlayOnly() && !brick.bumpMap.empty() && !brick.specularMap.empty(),
           "brick material traced with bump+spec");
    Expect(foliage.twoSided && foliage.hasAlphaTest && !foliage.IsOverlayOnly(),
           "foliage material twoSided+alphaTest");
    Expect(scorch.isDecal && scorch.IsOverlayOnly(), "decal classified as overlay-only");
    Expect(caulk.IsHelperNoDraw(), "caulk classified as helper noDraw");
    {
        EditorTexture metalTex;
        bool hasNonZeroMetal = false;
        if (BuildD3EditorTexture(&assets, metal, metalTex) &&
            metalTex.metallicMask.size() == size_t(metalTex.width) * metalTex.height &&
            metalTex.roughnessMask.size() == size_t(metalTex.width) * metalTex.height)
        {
            for (uint8_t m : metalTex.metallicMask)
            {
                if (m > 0u)
                {
                    hasNonZeroMetal = true;
                    break;
                }
            }
        }
        Expect(hasNonZeroMetal, "BuildD3EditorTexture populates roughnessMask & metallicMask from specularMap");
    }

    // Test preview models via SDK entry point
    EditorPreviewModel lwoPreview;
    std::string modelErr;
    Expect(LoadEditorPreviewModel("models/test/quad.lwo", assets, nullptr, lwoPreview, modelErr) &&
               !lwoPreview.frames.empty() && lwoPreview.frames[0].indices.size() == 6 &&
               !lwoPreview.surfaceTextures.empty(),
           "LoadEditorPreviewModel loads synthetic LWO2 quad with textures");

    EditorPreviewModel asePreview;
    Expect(LoadEditorPreviewModel("models/test/tri.ase", assets, nullptr, asePreview, modelErr) &&
               !asePreview.frames.empty() && asePreview.frames[0].indices.size() == 3,
           "LoadEditorPreviewModel loads synthetic ASE with Windows *BITMAP normalization");

    // Test .proc + .map loading via LoadEditorSceneBspMemory
    std::vector<uint8_t> procBytes;
    Expect(assets.ReadFile("maps/test_room.proc", procBytes) && IsDoom3ProcMemory(procBytes),
           "synthetic .proc identified");

    EditorScene scene;
    EditorSceneLoadOptions opt;
    opt.assets = &assets;
    opt.parseBspLights = false;
    std::string sceneErr;
    Expect(LoadEditorSceneBspMemory(procBytes, "maps/test_room.proc", nullptr, scene, sceneErr, opt),
           "LoadEditorSceneBspMemory succeeds on synthetic .proc");
    Expect(scene.usesExternalLightingModel, "usesExternalLightingModel is set");
    Expect(scene.lights.empty(), "parseBspLights=false leaves scene.lights empty (Pitfall 3)");
    Expect(scene.hasCamera && std::fabs(scene.cameraPosition[2] - 64.0f) < 1e-3f &&
               std::fabs(scene.cameraYawDegrees - 90.0f) < 1e-3f,
           "info_player_start camera extracted with +64Z");
    size_t tracedCount = 0;
    size_t overlayProxyCount = 0;
    for (const EditorSurface &s : scene.surfaces)
    {
        if (s.isOverlayOnly)
        {
            ++overlayProxyCount;
        }
        else
        {
            ++tracedCount;
        }
    }
    Expect(tracedCount == 2u && overlayProxyCount == 1u && scene.overlaySurfaces.size() == 1u,
           "helper caulk stripped, decals routed to overlaySurfaces with pickable isOverlayOnly proxy");

    // Check twoSided surface (foliage) has 2 triangles with opposite normals & CCW winding
    bool foundFoliageTwoSided = false;
    for (const EditorSurface &s : scene.surfaces)
    {
        if (s.textureName == "textures/test/foliage")
        {
            foundFoliageTwoSided = (s.faces.size() == 2 &&
                                    std::fabs(s.faces[0].normal[2] + s.faces[1].normal[2]) < 1e-4f);
        }
        for (const EditorSurfaceFace &f : s.faces)
        {
            const float e1[3] = {
                f.positions[1].data[0] - f.positions[0].data[0],
                f.positions[1].data[1] - f.positions[0].data[1],
                f.positions[1].data[2] - f.positions[0].data[2],
            };
            const float e2[3] = {
                f.positions[2].data[0] - f.positions[0].data[0],
                f.positions[2].data[1] - f.positions[0].data[1],
                f.positions[2].data[2] - f.positions[0].data[2],
            };
            const float cx = e1[1] * e2[2] - e1[2] * e2[1];
            const float cy = e1[2] * e2[0] - e1[0] * e2[2];
            const float cz = e1[0] * e2[1] - e1[1] * e2[0];
            const float d = cx * f.normal[0] + cy * f.normal[1] + cz * f.normal[2];
            Expect(d > 0.0f, "face CCW geometric normal matches vertex normal: " + s.textureName);
        }
    }
    Expect(foundFoliageTwoSided, "twoSided foliage duplicated with opposite normals");

    // Test BSP tree leaf lookup & cluster bounds
    Expect(scene.worldClusters.numLeafs == 2 && scene.worldClusters.mins.size() == 3,
           "worldClusters identity sizing matches BuildWorldClustersIdentity");
    const float openPt[3] = { 16.0f, 16.0f, 32.0f };
    const float solidPt[3] = { 16.0f, 16.0f, -10.0f };
    Expect(FindEditorSceneLeafAtPoint(scene, openPt) == 1 &&
               FindEditorSceneLeafAtPoint(scene, solidPt) == 0,
           "FindEditorSceneLeafAtPoint distinguishes open area 0 (leaf 1) and solid (leaf 0)");

    // Test CPU ProbeD3EditorSceneRay
    {
        D3SceneProbeHit hitDown;
        const float orgTop[3] = { 8.0f, 8.0f, 64.0f };
        const float dirDown[3] = { 0.0f, 0.0f, -1.0f };
        const bool okDown = ProbeD3EditorSceneRay(scene, orgTop, dirDown, 256.0f, hitDown);
        Expect(okDown && std::fabs(hitDown.distanceUnits - 32.0f) < 1e-2f &&
                   hitDown.textureName == "textures/test/foliage" &&
                   hitDown.camCluster == 1 && hitDown.hitCluster == 1,
               "ProbeD3EditorSceneRay hits synthetic foliage surface with cluster 1");

        D3SceneProbeHit hitFloor;
        const float orgMid[3] = { 8.0f, 8.0f, 16.0f };
        const bool okFloor = ProbeD3EditorSceneRay(scene, orgMid, dirDown, 256.0f, hitFloor);
        Expect(okFloor && std::fabs(hitFloor.distanceUnits - 16.0f) < 1e-2f &&
                   hitFloor.textureName == "textures/test/brick" &&
                   hitFloor.camCluster == 1 && hitFloor.hitCluster == 1,
               "ProbeD3EditorSceneRay hits synthetic brick floor at 16u");

        D3SceneProbeHit hitMiss;
        const float dirHoriz[3] = { 1.0f, 0.0f, 0.0f };
        const bool okMiss = ProbeD3EditorSceneRay(scene, orgTop, dirHoriz, 256.0f, hitMiss);
        Expect(!okMiss && hitMiss.camCluster == 1,
               "ProbeD3EditorSceneRay reports clean miss while preserving camCluster");
    }

    // Test ExtractEditorSceneBspLightsMemory
    std::vector<EditorLight> extracted;
    Expect(ExtractEditorSceneBspLightsMemory(procBytes, "maps/test_room.proc", scene, extracted,
                                             sceneErr, opt) &&
               extracted.size() == 1 && extracted[0].cluster == 1u &&
               extracted[0].hasOffset && std::fabs(extracted[0].offset[2] + 16.0f) < 1e-3f,
           "ExtractEditorSceneBspLightsMemory resolves light + light_center offset into cluster 1");

    // Regression: .proc loaded under a .bsp alias still finds companion .map,
    // and unrelated root dirs without materials/ do not break material discovery.
    EditorAssetSource wideAssets;
    wideAssets.AddDirectory(std::filesystem::temp_directory_path().string());
    wideAssets.AddDirectory(tmpDir.string());
    D3MaterialLibrary wideLib;
    Expect(wideLib.LoadFromAssets(&wideAssets) && wideLib.Count() >= 4,
           "D3MaterialLibrary skips unrelated dirs without materials/");

    EditorScene aliasScene;
    EditorSceneLoadOptions aliasOpt;
    aliasOpt.assets = &wideAssets;
    aliasOpt.parseBspLights = false;
    Expect(LoadEditorSceneBspMemory(procBytes, "maps/test_room.bsp", nullptr, aliasScene, sceneErr,
                                    aliasOpt) &&
               aliasScene.hasCamera,
           "companion .map resolves when .proc loaded as .bsp alias");
    std::vector<EditorLight> aliasLights;
    Expect(ExtractEditorSceneBspLightsMemory(procBytes, "maps/test_room.bsp", aliasScene,
                                             aliasLights, sceneErr, aliasOpt) &&
               aliasLights.size() == 1,
           "ExtractEditorSceneBspLightsMemory finds .map under .bsp alias");

    {
        std::string safe;
        Expect(SanitizeD3ScreenshotPath("screenshots/shot00001.tga", safe) &&
                   safe == "screenshots/shot00001.tga",
               "SanitizeD3ScreenshotPath accepts standard screenshot relative path");
        Expect(SanitizeD3ScreenshotPath("maps/game/mars_city1/textures/objective1.tga", safe) &&
                   safe == "maps/game/mars_city1/textures/objective1.tga",
               "SanitizeD3ScreenshotPath accepts objective capture relative path");
        Expect(SanitizeD3ScreenshotPath("screenshots\\shot.png", safe) &&
                   safe == "screenshots/shot.png",
               "SanitizeD3ScreenshotPath normalizes backslashes");
        Expect(!SanitizeD3ScreenshotPath("../evil.tga", safe) && safe.empty(),
               "SanitizeD3ScreenshotPath rejects parent traversal");
        Expect(!SanitizeD3ScreenshotPath("a\\..\\..\\b.tga", safe) && safe.empty(),
               "SanitizeD3ScreenshotPath rejects backslash parent traversal");
        Expect(!SanitizeD3ScreenshotPath("C:evil.tga", safe) && safe.empty(),
               "SanitizeD3ScreenshotPath rejects colon / drive qualifier");
        Expect(!SanitizeD3ScreenshotPath("/etc/passwd", safe) && safe.empty(),
               "SanitizeD3ScreenshotPath rejects leading slash absolute path");
        Expect(!SanitizeD3ScreenshotPath("\\Windows\\win.ini", safe) && safe.empty(),
               "SanitizeD3ScreenshotPath rejects leading backslash absolute path");
        Expect(!SanitizeD3ScreenshotPath("", safe) && safe.empty(),
               "SanitizeD3ScreenshotPath rejects empty string");
    }

    std::filesystem::remove_all(tmpDir, ec);
}

void WriteSyntheticBugTestAssets(const std::filesystem::path &tmpDir)
{
    // 4x4 red-bordered qer_editorimage vs clean black+gray _d.tga (alphabet4 pattern)
    std::vector<uint8_t> alphaEdRgba(4u * 4u * 4u, 255u);
    std::vector<uint8_t> alphaDiffRgba(4u * 4u * 4u, 0u);
    for (uint32_t y = 0; y < 4u; ++y)
    {
        for (uint32_t x = 0; x < 4u; ++x)
        {
            const size_t o = (y * 4u + x) * 4u;
            const bool border = (x == 0u || y == 0u || x == 3u || y == 3u);
            alphaEdRgba[o + 0] = 255u;
            alphaEdRgba[o + 1] = border ? 0u : 255u;
            alphaEdRgba[o + 2] = border ? 0u : 255u;
            alphaEdRgba[o + 3] = 255u;

            alphaDiffRgba[o + 0] = border ? 0u : 170u;
            alphaDiffRgba[o + 1] = border ? 0u : 170u;
            alphaDiffRgba[o + 2] = border ? 0u : 170u;
            alphaDiffRgba[o + 3] = 255u;
        }
    }
    const auto alphaEdTga = BuildSyntheticRgbaTga(4, 4, alphaEdRgba, false);
    const auto alphaDiffTga = BuildSyntheticRgbaTga(4, 4, alphaDiffRgba, false);
    WriteFileBytes(tmpDir / "textures/decals/test_alpha4.tga", alphaEdTga.data(), alphaEdTga.size());
    WriteFileBytes(tmpDir / "textures/decals/test_alpha4_d.tga", alphaDiffTga.data(), alphaDiffTga.size());

    // 32-bit translucent decal with real alpha
    std::vector<uint8_t> alpha32Rgba(2u * 2u * 4u, 0u);
    alpha32Rgba[0] = 180u; alpha32Rgba[1] = 180u; alpha32Rgba[2] = 180u; alpha32Rgba[3] = 255u;
    alpha32Rgba[4] = 0u;   alpha32Rgba[5] = 0u;   alpha32Rgba[6] = 0u;   alpha32Rgba[7] = 0u;
    alpha32Rgba[8] = 0u;   alpha32Rgba[9] = 0u;   alpha32Rgba[10] = 0u;  alpha32Rgba[11] = 0u;
    alpha32Rgba[12] = 90u; alpha32Rgba[13] = 100u; alpha32Rgba[14] = 110u; alpha32Rgba[15] = 200u;
    const auto alpha32Tga = BuildSyntheticRgbaTga(2, 2, alpha32Rgba, true);
    WriteFileBytes(tmpDir / "textures/decals/test_alpha32_d.tga", alpha32Tga.data(), alpha32Tga.size());

    // Fanvent: hot-magenta editorimage vs clean neutral-grey cutout diffuse
    const auto magentaTga = BuildSyntheticSolidTga2x2(255u, 0u, 255u);
    std::vector<uint8_t> fanDiffRgba(2u * 2u * 4u, 0u);
    for (size_t i = 0; i < 4u; ++i)
    {
        fanDiffRgba[i * 4u + 0] = 90u;
        fanDiffRgba[i * 4u + 1] = 92u;
        fanDiffRgba[i * 4u + 2] = 90u;
        fanDiffRgba[i * 4u + 3] = (i < 2u) ? 255u : 0u;
    }
    const auto fanDiffTga = BuildSyntheticRgbaTga(2, 2, fanDiffRgba, true);
    const auto flatNormTga = BuildSyntheticSolidTga2x2(128u, 128u, 255u);
    WriteFileBytes(tmpDir / "textures/decals/test_fanvent.tga", magentaTga.data(), magentaTga.size());
    WriteFileBytes(tmpDir / "textures/decals/test_fanvent_d.tga", fanDiffTga.data(), fanDiffTga.size());
    WriteFileBytes(tmpDir / "textures/decals/test_fanvent_local.tga", flatNormTga.data(), flatNormTga.size());

    // Mirror, glass, NPC clothes, burnaway fire, bioscanner diffuse + red LED add
    const auto mirrorTga = BuildSyntheticSolidTga2x2(180u, 185u, 190u);
    const auto glassTga = BuildSyntheticSolidTga2x2(140u, 175u, 190u);
    const auto npcTga = BuildSyntheticSolidTga2x2(100u, 110u, 120u);
    const auto dis2Tga = BuildSyntheticSolidTga2x2(255u, 120u, 0u);
    const auto bioDiffTga = BuildSyntheticSolidTga2x2(72u, 70u, 66u);
    std::vector<uint8_t> bioAddRgba(2u * 2u * 4u, 0u);
    bioAddRgba[0] = 244u; bioAddRgba[1] = 0u; bioAddRgba[2] = 0u; bioAddRgba[3] = 255u;
    const auto bioAddTga = BuildSyntheticRgbaTga(2, 2, bioAddRgba, false);

    WriteFileBytes(tmpDir / "textures/test/mirror_grime.tga", mirrorTga.data(), mirrorTga.size());
    WriteFileBytes(tmpDir / "textures/test/glass_ed.tga", glassTga.data(), glassTga.size());
    WriteFileBytes(tmpDir / "models/test/npc_d.tga", npcTga.data(), npcTga.size());
    WriteFileBytes(tmpDir / "models/monsters/spectre/dis2.tga", dis2Tga.data(), dis2Tga.size());
    WriteFileBytes(tmpDir / "models/test/bioscanner_d.tga", bioDiffTga.data(), bioDiffTga.size());
    WriteFileBytes(tmpDir / "models/test/bioscanner_add.tga", bioAddTga.data(), bioAddTga.size());

    const std::string mtrText = R"(
textures/test/mirror_top
{
    solid
    noshadows
    mirror
    {
        blend gl_dst_color, gl_zero
        map textures/test/mirror_grime.tga
    }
}

textures/test/mirror_stage
{
    {
        mirrorRenderMap 256 256
        blend blend
        map textures/test/mirror_grime.tga
    }
}

textures/test/glass_haze
{
    twosided
    translucent
    glass
    qer_editorimage textures/test/glass_ed.tga
    {
        vertexProgram heatHaze.vfp
        fragmentProgram heatHaze.vfp
        fragmentMap 0 _currentRender
    }
    {
        maskcolor
        map makealpha(textures/test/glass_ed.tga)
    }
    {
        blend gl_dst_alpha, gl_one
        cubeMap env/gen2
        texgen reflect
    }
}

models/test/beaker
{
    glass
    translucent
    {
        blend add
        map textures/test/glass_ed.tga
    }
}

textures/sfx/test_vp1
{
    translucent
    {
        vertexProgram heatHaze.vfp
        fragmentProgram heatHaze.vfp
        fragmentMap 0 _currentRender
    }
    {
        blend add
        map textures/test/glass_ed.tga
    }
}

textures/decals/test_glass_crack
{
    DECAL_MACRO
    translucent
    {
        blend filter
        map textures/test/glass_ed.tga
    }
}

textures/decals/test_alpha4
{
    qer_editorimage textures/decals/test_alpha4.tga
    DECAL_MACRO
    noShadows
    twoSided
    translucent
    {
        colored
        blend diffuseMap
        map textures/decals/test_alpha4_d.tga
    }
}

textures/decals/test_alpha32
{
    DECAL_MACRO
    translucent
    {
        blend blend
        map textures/decals/test_alpha32_d.tga
    }
}

textures/decals/test_fanvent
{
    qer_editorimage textures/decals/test_fanvent.tga
    twoSided
    noshadows
    translucent
    {
        blend diffusemap
        map textures/decals/test_fanvent_d.tga
        alphaTest 0.25
    }
    bumpmap textures/decals/test_fanvent_local.tga
    specularmap textures/decals/test_fanvent_d.tga
}

models/test/npc_burnaway
{
    {
        if parm7
        privatePolygonOffset -1
        blend add
        map models/monsters/spectre/dis2.tga
        alphaTest 0.05 + 0.3 * (time - parm7)
    }
    {
        if ( parm7 > 0 )
        blend gl_one, gl_one
        map models/monsters/spectre/dis2.tga
    }
    {
        if parm5
        blend add
        map models/monsters/spectre/dis2.tga
    }
    {
        if ( parm6 == 1 )
        blend add
        map models/monsters/spectre/dis2.tga
    }
    {
        if ( global0 != 0 )
        blend add
        map models/monsters/spectre/dis2.tga
    }
    {
        blend gl_zero, gl_one
        map models/monsters/spectre/dis2.tga
        alphaTest 0.5
    }
    {
        if ( parm6 == 0 )
        blend diffusemap
        map models/test/npc_d.tga
    }
    bumpmap textures/decals/test_fanvent_local.tga
}

models/test/bioscanner
{
    diffusemap models/test/bioscanner_d.tga
    bumpmap textures/decals/test_fanvent_local.tga
    {
        blend add
        map models/test/bioscanner_add.tga
        colored
    }
}
)";
    WriteFileBytes(tmpDir / "materials/bugs.mtr", mtrText.data(), mtrText.size());

    const std::string procText = R"(mapProcFile003

model { "_area0" 5
  { "textures/test/mirror_top" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 0 32 0 0 1 0 0 1 ) ( 32 0 0 1 0 0 0 1 )
    0 1 2
  }
  { "textures/test/glass_haze" 3 3
    ( 0 0 16 0 0 0 0 1 ) ( 0 32 16 0 1 0 0 1 ) ( 32 0 16 1 0 0 0 1 )
    0 1 2
  }
  { "textures/decals/test_alpha4" 3 3
    ( 0 0 32 0 0 0 0 1 ) ( 0 32 32 0 1 0 0 1 ) ( 32 0 32 1 0 0 0 1 )
    0 1 2
  }
  { "textures/decals/test_alpha32" 3 3
    ( 0 0 48 0 0 0 0 1 ) ( 0 32 48 0 1 0 0 1 ) ( 32 0 48 1 0 0 0 1 )
    0 1 2
  }
  { "textures/decals/test_fanvent" 3 3
    ( 0 0 64 0 0 0 0 1 ) ( 0 32 64 0 1 0 0 1 ) ( 32 0 64 1 0 0 0 1 )
    0 1 2
  }
}

interAreaPortals { 1 0 }

nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
    WriteFileBytes(tmpDir / "maps/test_bugs.proc", procText.data(), procText.size());
}

void RunSyntheticMaterialAndImageBugTests(const EditorAssetSource &assets,
                                          const D3MaterialLibrary &matLib)
{
    // #9 Mirrors
    const D3MaterialDef *mirTop = matLib.Find("textures/test/mirror_top");
    const D3MaterialDef *mirStage = matLib.Find("textures/test/mirror_stage");
    Expect(mirTop && mirTop->isMirror && !mirTop->IsOverlayOnly(),
           "synthetic #9 top-level mirror isMirror && !IsOverlayOnly");
    Expect(mirStage && mirStage->isMirror && !mirStage->IsOverlayOnly(),
           "synthetic #9 mirrorRenderMap stage sets isMirror && !IsOverlayOnly");
    if (mirTop)
    {
        EditorTexture mirTex;
        Expect(BuildD3EditorTexture(&assets, *mirTop, mirTex) && mirTex.isMirrorShader &&
                   !mirTex.isNonTracedOverlay,
               "synthetic #9 mirror BuildD3EditorTexture sets isMirrorShader && !isNonTracedOverlay");
    }

    // #10 Glass vs heatHaze vs glass decal
    const D3MaterialDef *glassHaze = matLib.Find("textures/test/glass_haze");
    const D3MaterialDef *beaker = matLib.Find("models/test/beaker");
    const D3MaterialDef *vp1 = matLib.Find("textures/sfx/test_vp1");
    const D3MaterialDef *crack = matLib.Find("textures/decals/test_glass_crack");
    Expect(glassHaze && glassHaze->isGlass && !glassHaze->IsOverlayOnly() &&
               glassHaze->PreferredAlbedoExpr() == "textures/test/glass_ed.tga",
           "synthetic #10 heatHaze+maskcolor glass resolves editorImage and isGlass && !IsOverlayOnly");
    Expect(beaker && beaker->isGlass && !beaker->IsOverlayOnly(),
           "synthetic #10 glass keyword without 'glass' in name classifies isGlass");
    Expect(vp1 && !vp1->isGlass && vp1->IsOverlayOnly(),
           "synthetic #10 genuine heatHaze particle is !isGlass && IsOverlayOnly");
    Expect(crack && crack->isDecal && !crack->isGlass,
           "synthetic #10 glass decal is isDecal && !isGlass");

    // #11 Luma-alpha unit helpers
    {
        std::vector<uint8_t> px = {
            0, 0, 0, 255,       // black -> floor 0
            6, 5, 4, 255,       // <= 6 -> floor 0
            170, 170, 170, 255, // mid-gray -> 0 < A < 255
            255, 255, 255, 255, // white -> A == 255
        };
        Expect(!D3RgbaHasTransparentAlpha(px), "synthetic #11 opaque RGBA has !D3RgbaHasTransparentAlpha");
        ApplyD3LumaAlpha(px);
        Expect(D3RgbaHasTransparentAlpha(px) && px[3] == 0u && px[7] == 0u &&
                   px[11] > 50u && px[11] < 200u && px[15] == 255u,
               "synthetic #11 ApplyD3LumaAlpha clears black floor and maps peak to linear alpha");
    }

    // #14 Burnaway & gl_zero,gl_one no-draw
    const D3MaterialDef *npc = matLib.Find("models/test/npc_burnaway");
    bool npcHasActiveDis2 = false;
    if (npc)
    {
        for (const D3MaterialStage &s : npc->stages)
        {
            if (!s.isNoDraw && ContainsAsciiInsensitive(s.mapExpr, "dis2"))
            {
                npcHasActiveDis2 = true;
            }
        }
    }
    Expect(npc && !npc->hasAlphaTest && !npc->IsOverlayOnly() &&
               npc->diffuseMap == "models/test/npc_d.tga" &&
               npc->PreferredAlbedoExpr() == "models/test/npc_d.tga" && !npcHasActiveDis2,
           "synthetic #14 burnaway if parm7/parm5/parm6/global0 + gl_zero,gl_one skipped, diffuse kept");

    // #15 Fanvent & Bioscanner LEDs
    const D3MaterialDef *fan = matLib.Find("textures/decals/test_fanvent");
    Expect(fan && !fan->IsOverlayOnly() && fan->hasAlphaTest &&
               fan->diffuseMap == "textures/decals/test_fanvent_d.tga" &&
               fan->bumpMap == "textures/decals/test_fanvent_local.tga" &&
               fan->PreferredAlbedoExpr() == "textures/decals/test_fanvent_d.tga",
           "synthetic #15 fanvent cutout classified as traced alphaTest with diffuse+bump");
    if (fan)
    {
        EditorTexture fanTex;
        Expect(BuildD3EditorTexture(&assets, *fan, fanTex) &&
                   CountMagentaPixels(fanTex.rgba) == 0u,
               "synthetic #15 fanvent BuildD3EditorTexture has 0 magenta pixels");
    }

    const D3MaterialDef *bio = matLib.Find("models/test/bioscanner");
    if (bio)
    {
        EditorTexture bioTex;
        bool hasRedLed = false;
        if (BuildD3EditorTexture(&assets, *bio, bioTex) && !bioTex.fullbright.empty())
        {
            for (size_t i = 0; i < bioTex.fullbright.size(); ++i)
            {
                if (bioTex.fullbright[i] > 200u && bioTex.rgba[i * 4u + 0u] > 200u &&
                    bioTex.rgba[i * 4u + 1u] < 80u && bioTex.rgba[i * 4u + 2u] < 80u)
                {
                    hasRedLed = true;
                }
            }
        }
        Expect(hasRedLed, "synthetic #15 bioscanner preserves red LED texels in albedo+fullbright");
    }
}

void RunSyntheticProcBugTests(const EditorAssetSource &assets)
{
    std::vector<uint8_t> procBytes;
    Expect(assets.ReadFile("maps/test_bugs.proc", procBytes), "read synthetic test_bugs.proc");
    EditorScene scene;
    EditorSceneLoadOptions opt;
    opt.assets = &assets;
    opt.parseBspLights = false;
    std::string err;
    Expect(LoadEditorSceneBspMemory(procBytes, "maps/test_bugs.proc", nullptr, scene, err, opt),
           "LoadEditorSceneBspMemory succeeds on synthetic test_bugs.proc");

    bool mirrorTraced = false, glassNotFence = false, fanventTracedClean = false;
    bool alpha4TracedCutout = false, alpha4PixelsOk = false;
    for (const EditorSurface &s : scene.surfaces)
    {
        if (s.textureName == "textures/test/mirror_top" && s.texture >= 0 &&
            static_cast<size_t>(s.texture) < scene.textures.size())
        {
            const EditorTexture &t = scene.textures[static_cast<size_t>(s.texture)];
            mirrorTraced = t.isMirrorShader && !t.isNonTracedOverlay;
        }
        else if (s.textureName == "textures/test/glass_haze")
        {
            glassNotFence = (s.kind == EditorSurfaceKind::Opaque);
        }
        else if (s.textureName == "textures/decals/test_fanvent" && s.texture >= 0 &&
                 static_cast<size_t>(s.texture) < scene.textures.size())
        {
            const EditorTexture &t = scene.textures[static_cast<size_t>(s.texture)];
            fanventTracedClean =
                (s.kind == EditorSurfaceKind::Fence) && (CountMagentaPixels(t.rgba) == 0u);
        }
        else if (s.textureName == "textures/decals/test_alpha4" && s.texture >= 0 &&
                 static_cast<size_t>(s.texture) < scene.textures.size())
        {
            const EditorTexture &t = scene.textures[static_cast<size_t>(s.texture)];
            alpha4TracedCutout = (s.kind == EditorSurfaceKind::Fence) && !s.isOverlayOnly &&
                                 !s.isCutoutUnderlay && !t.isNonTracedOverlay;
            alpha4PixelsOk = (t.width == 4u && t.height == 4u && CountRedPixels(t.rgba) == 0u &&
                              t.rgba[3] == 0u &&
                              t.rgba[(1u * 4u + 1u) * 4u + 3u] == 255u &&
                              t.rgba[(1u * 4u + 1u) * 4u + 0u] >= 170u &&
                              t.rgba[(1u * 4u + 1u) * 4u + 0u] <= 235u);
        }
    }
    Expect(mirrorTraced, "synthetic #9 mirror_top in scene.surfaces with isMirrorShader");
    Expect(glassNotFence, "synthetic #10 glass_haze in scene.surfaces with kind != Fence");
    Expect(fanventTracedClean, "synthetic #15 test_fanvent in scene.surfaces (Fence) with 0 magenta");

    bool mirrorInOverlay = false, fanventInOverlay = false, alpha4InOverlay = false;
    bool alpha32Ok = false;
    for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
    {
        if (ov.shaderName == "textures/test/mirror_top")
        {
            mirrorInOverlay = true;
        }
        if (ov.shaderName == "textures/decals/test_fanvent")
        {
            fanventInOverlay = true;
        }
        if (ov.shaderName == "textures/decals/test_alpha4")
        {
            alpha4InOverlay = true;
        }
        if (ov.shaderName == "textures/decals/test_alpha32" && !ov.stages.empty())
        {
            const EditorOverlayStage &st = ov.stages[0];
            alpha32Ok = (st.map == "textures/decals/test_alpha32_d.tga" &&
                         st.blendSrc == QR_BLEND_FACTOR_SRC_ALPHA &&
                         st.blendDst == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA && !st.additive);
        }
    }
    Expect(!mirrorInOverlay, "synthetic #9 mirror_top NOT in overlaySurfaces");
    Expect(!fanventInOverlay, "synthetic #15 test_fanvent NOT in overlaySurfaces");
    Expect(!alpha4InOverlay && alpha4TracedCutout && alpha4PixelsOk,
           "synthetic #11 test_alpha4 is traced lit Fence cutout (0 red, A==0 bg, A==255 fg)");
    Expect(alpha32Ok,
           "synthetic #11 32-bit translucent decal preserves real alpha + SRC_ALPHA/ONE_MINUS_SRC_ALPHA");
}

void RunSyntheticLiveStagePickerTests()
{
    // #14/#15 PickD3LiveFallbackStageIndex: SL_DIFFUSE beats SL_AMBIENT; skip inactive/no-draw/masked
    const D3LiveStageDesc bioStages[4] = {
        { D3LiveStageLighting::Ambient, true, true, false, false },  // bioscanner_add.tga
        { D3LiveStageLighting::Bump, true, true, false, false },     // bioscanner_local.tga
        { D3LiveStageLighting::Diffuse, true, true, false, false },  // bioscanner_d.tga
        { D3LiveStageLighting::Specular, true, true, false, false }, // bioscanner_s.tga
    };
    Expect(PickD3LiveFallbackStageIndex(bioStages, 4) == 2,
           "synthetic #15 PickD3LiveFallbackStageIndex prefers SL_DIFFUSE over SL_AMBIENT");

    const D3LiveStageDesc npcStages[4] = {
        { D3LiveStageLighting::Ambient, true, false, false, false }, // if parm7 dis2 (inactive)
        { D3LiveStageLighting::Ambient, true, true, true, false },   // gl_zero,gl_one no-draw
        { D3LiveStageLighting::Ambient, true, true, false, true },   // color-masked
        { D3LiveStageLighting::Ambient, true, true, false, false },  // valid ambient fallback
    };
    Expect(PickD3LiveFallbackStageIndex(npcStages, 4) == 3,
           "synthetic #14 PickD3LiveFallbackStageIndex skips inactive, gl_zero/gl_one, and color-masked stages");

    const D3LiveStageDesc noneStages[2] = {
        { D3LiveStageLighting::Bump, true, true, false, false },
        { D3LiveStageLighting::Diffuse, false, true, false, false },
    };
    Expect(PickD3LiveFallbackStageIndex(noneStages, 2) == -1,
           "synthetic #14 PickD3LiveFallbackStageIndex returns -1 when no valid stage exists");
}

void RunSyntheticWindingAndNormalsTests()
{
    // #12 Closed watertight bent-knuckle prism (3 rings x 4 verts = 12 verts, 20 tris)
    const float ringPts[12][3] = {
        { 0.0f, -1.0f, -1.0f }, { 0.0f, 1.0f, -1.0f },  { 0.0f, 1.0f, 1.0f },  { 0.0f, -1.0f, 1.0f },
        { 2.0f, -1.0f, -1.0f }, { 2.0f, 1.0f, -1.0f },  { 4.0f, 1.0f, 1.0f },  { 4.0f, -1.0f, 1.0f },
        { 1.0f, -1.0f, -4.0f }, { 1.0f, 1.0f, -4.0f },  { 3.0f, 1.0f, -3.0f }, { 3.0f, -1.0f, -3.0f },
    };
    std::vector<QrVertex> verts(12);
    for (size_t i = 0; i < 12u; ++i)
    {
        verts[i].position[0] = ringPts[i][0];
        verts[i].position[1] = ringPts[i][1];
        verts[i].position[2] = ringPts[i][2];
        // Adversarial unsmoothedTangents normals pointing inward at bent knuckle
        verts[i].normal[0] = -ringPts[i][0];
        verts[i].normal[1] = -ringPts[i][1];
        verts[i].normal[2] = -ringPts[i][2];
        d3dyn::Normalize3(verts[i].normal);
    }

    // Build Doom 3 CW indices (swap i1,i2 from outward CCW)
    std::vector<int> cwIdx;
    auto pushCcwAsCw = [&](int a, int b, int c)
    {
        cwIdx.push_back(a);
        cwIdx.push_back(c);
        cwIdx.push_back(b);
    };
    // Proximal cap (-X), Segment 0 sides, Segment 1 sides, Distal cap
    pushCcwAsCw(0, 2, 1);
    pushCcwAsCw(0, 3, 2);
    for (int seg = 0; seg < 2; ++seg)
    {
        const int a = seg * 4;
        const int b = (seg + 1) * 4;
        for (int k = 0; k < 4; ++k)
        {
            const int k1 = (k + 1) & 3;
            pushCcwAsCw(a + k, a + k1, b + k1);
            pushCcwAsCw(a + k, b + k1, b + k);
        }
    }
    pushCcwAsCw(8, 9, 10);
    pushCcwAsCw(8, 10, 11);

    // 1) det > 0, front-sided
    std::vector<uint32_t> ccw;
    BuildD3DynamicCcwIndices(cwIdx.data(), cwIdx.size(), verts.size(), +1.0f, false, false, ccw);
    const WindingStats stBefore = AnalyzeMeshWinding(verts, ccw, 0u, 3u);
    ComputeD3DynamicSmoothNormals(verts, verts.size(), cwIdx.data(), cwIdx.size(),
                                  static_cast<const int *>(nullptr), 0u, ccw, false);
    const WindingStats stPos = AnalyzeMeshWinding(verts, ccw, 0u, 3u);
    Expect(stBefore.inconsistentEdges == 0u && stBefore.signedVolume > 10.0 &&
               stPos.inconsistentEdges == 0u && stPos.signedVolume > 10.0 &&
               stPos.positiveNormalDots == stPos.validTris,
           "synthetic #12 bent-knuckle det>0: 100% consistent CCW, volume>0, all face dots>0");

    // 2) det < 0 (X-reflected positions)
    std::vector<QrVertex> negVerts = verts;
    for (QrVertex &v : negVerts)
    {
        v.position[0] = -v.position[0];
    }
    std::vector<uint32_t> ccwNeg;
    BuildD3DynamicCcwIndices(cwIdx.data(), cwIdx.size(), negVerts.size(), -1.0f, false, false, ccwNeg);
    ComputeD3DynamicSmoothNormals(negVerts, negVerts.size(), cwIdx.data(), cwIdx.size(),
                                  static_cast<const int *>(nullptr), 0u, ccwNeg, false);
    const WindingStats stNeg = AnalyzeMeshWinding(negVerts, ccwNeg, 0u, 3u);
    Expect(stNeg.inconsistentEdges == 0u && stNeg.signedVolume > 10.0 &&
               stNeg.positiveNormalDots == stNeg.validTris,
           "synthetic #12 bent-knuckle det<0: 100% consistent CCW, volume>0, all face dots>0");

    // 3) backSided (reversed input winding as in CT_BACK_SIDED)
    std::vector<int> backInput = cwIdx;
    for (size_t t = 0; t + 2u < backInput.size(); t += 3u)
    {
        std::swap(backInput[t + 1u], backInput[t + 2u]);
    }
    std::vector<uint32_t> ccwBack;
    BuildD3DynamicCcwIndices(backInput.data(), backInput.size(), verts.size(), +1.0f, true, false,
                             ccwBack);
    const WindingStats stBack = AnalyzeMeshWinding(verts, ccwBack, 0u, 3u);
    Expect(stBack.inconsistentEdges == 0u && stBack.signedVolume > 10.0,
           "synthetic #12 bent-knuckle backSided: 100% consistent CCW & volume>0");

    // 4) twoSided + silIndexes UV-seam weld
    std::vector<QrVertex> twoVerts = verts;
    twoVerts.insert(twoVerts.end(), verts.begin(), verts.end());
    std::vector<uint32_t> ccwTwo;
    BuildD3DynamicCcwIndices(cwIdx.data(), cwIdx.size(), verts.size(), +1.0f, false, true, ccwTwo);
    ComputeD3DynamicSmoothNormals(twoVerts, verts.size(), cwIdx.data(), cwIdx.size(),
                                  static_cast<const int *>(nullptr), 0u, ccwTwo, true);
    const WindingStats stFront = AnalyzeMeshWinding(twoVerts, ccwTwo, 0u, 6u);
    const WindingStats stBackHalf = AnalyzeMeshWinding(twoVerts, ccwTwo, 3u, 6u);
    bool backNegated = true;
    for (size_t i = 0; i < verts.size(); ++i)
    {
        for (int c = 0; c < 3; ++c)
        {
            if (std::fabs(twoVerts[i].normal[c] + twoVerts[verts.size() + i].normal[c]) > 1e-4f)
            {
                backNegated = false;
            }
        }
    }
    Expect(ccwTwo.size() == cwIdx.size() * 2u && stFront.signedVolume > 10.0 &&
               stBackHalf.signedVolume < -10.0 && backNegated,
           "synthetic #12 bent-knuckle twoSided: opposite front/back volumes & negated back normals");
}

void RunSyntheticSkyboxTests()
{
    const std::filesystem::path skyDir =
        std::filesystem::temp_directory_path() / "qray_d3_parity_sky_tmp";
    std::error_code ec;
    std::filesystem::remove_all(skyDir, ec);
    std::filesystem::create_directories(skyDir, ec);

    constexpr int kSz = 16;
    const char *camSuffixes[6] = { "_forward", "_left", "_back", "_right", "_up", "_down" };
    const char *natSuffixes[6] = { "_px", "_py", "_nx", "_ny", "_pz", "_nz" };

    std::array<std::vector<uint8_t>, 6> camFaces;
    for (int f = 0; f < 6; ++f)
    {
        camFaces[static_cast<size_t>(f)].resize(static_cast<size_t>(kSz) * kSz * 4u, 255u);
        for (int y = 0; y < kSz; ++y)
        {
            for (int x = 0; x < kSz; ++x)
            {
                float dir[3]{};
                uint8_t rgb[3]{};
                SkyFacePixelDir(f, x, y, kSz, dir);
                SkyDirToRgb(dir, rgb);
                const size_t o = (static_cast<size_t>(y) * kSz + static_cast<size_t>(x)) * 4u;
                camFaces[static_cast<size_t>(f)][o + 0] = rgb[0];
                camFaces[static_cast<size_t>(f)][o + 1] = rgb[1];
                camFaces[static_cast<size_t>(f)][o + 2] = rgb[2];
                camFaces[static_cast<size_t>(f)][o + 3] = 255u;
            }
        }
        const auto camTga = BuildSyntheticRgbaTga(kSz, kSz, camFaces[static_cast<size_t>(f)], false);
        WriteFileBytes(skyDir / ("env/testcam" + std::string(camSuffixes[f]) + ".tga"),
                       camTga.data(), camTga.size());

        const auto natRgba = TransformCameraFaceToDoom3Native(f, camFaces[static_cast<size_t>(f)], kSz);
        const auto natTga = BuildSyntheticRgbaTga(kSz, kSz, natRgba, false);
        WriteFileBytes(skyDir / ("env/testnat" + std::string(natSuffixes[f]) + ".tga"),
                       natTga.data(), natTga.size());
    }

    const std::string skyMtr = R"(
textures/skies/testcam
{
    noShadows
    {
        forceOpaque
        cameraCubeMap env/testcam
        texgen skybox
    }
}

textures/skies/testnat
{
    noShadows
    {
        forceOpaque
        cubeMap env/testnat
        texgen skybox
    }
}
)";
    WriteFileBytes(skyDir / "materials/skytest.mtr", skyMtr.data(), skyMtr.size());

    auto makeSkyProc = [](const std::string &matName) -> std::string
    {
        return "mapProcFile003\n\nmodel { \"_area0\" 1\n  { \"" + matName +
               "\" 3 3\n    ( 0 0 0 0 0 0 0 1 ) ( 0 32 0 0 1 0 0 1 ) ( 32 0 0 1 0 0 0 1 )\n"
               "    0 1 2\n  }\n}\ninterAreaPortals { 1 0 }\nnodes { 1\n  ( 0 0 1 0 ) -1 0\n}\n";
    };
    const std::string camProc = makeSkyProc("textures/skies/testcam");
    const std::string natProc = makeSkyProc("textures/skies/testnat");
    WriteFileBytes(skyDir / "maps/skycam.proc", camProc.data(), camProc.size());
    WriteFileBytes(skyDir / "maps/skynat.proc", natProc.data(), natProc.size());

    EditorAssetSource assets;
    assets.AddDirectory(skyDir.string());
    EditorSceneLoadOptions opt;
    opt.assets = &assets;
    opt.parseBspLights = false;

    std::vector<uint8_t> camBytes, natBytes;
    EditorScene camScene, natScene;
    std::string err;
    Expect(assets.ReadFile("maps/skycam.proc", camBytes) &&
               LoadEditorSceneBspMemory(camBytes, "maps/skycam.proc", nullptr, camScene, err, opt) &&
               camScene.generatedSkyboxSize == static_cast<uint32_t>(kSz),
           "synthetic #13 CF_CAMERA skybox loaded with size 16");
    Expect(assets.ReadFile("maps/skynat.proc", natBytes) &&
               LoadEditorSceneBspMemory(natBytes, "maps/skynat.proc", nullptr, natScene, err, opt) &&
               natScene.generatedSkyboxSize == static_cast<uint32_t>(kSz),
           "synthetic #13 CF_NATIVE skybox loaded with size 16");

    std::array<double, 12> camDiffs{}, natDiffs{};
    ComputeSkySeamDiffs(camScene.generatedSkyboxFaces, camScene.generatedSkyboxSize, camDiffs);
    ComputeSkySeamDiffs(natScene.generatedSkyboxFaces, natScene.generatedSkyboxSize, natDiffs);
    double camMax = 0.0, natMax = 0.0;
    for (int i = 0; i < 12; ++i)
    {
        camMax = std::max(camMax, camDiffs[static_cast<size_t>(i)]);
        natMax = std::max(natMax, natDiffs[static_cast<size_t>(i)]);
    }
    bool exactMatch = true;
    for (int f = 0; f < 6; ++f)
    {
        if (camScene.generatedSkyboxFaces[static_cast<size_t>(f)] != camFaces[static_cast<size_t>(f)] ||
            natScene.generatedSkyboxFaces[static_cast<size_t>(f)] != camFaces[static_cast<size_t>(f)])
        {
            exactMatch = false;
        }
    }
    Expect(camMax < 1.0 && natMax < 1.0 && exactMatch,
           "synthetic #13 CF_CAMERA & CF_NATIVE match exact world orientation & 12-edge continuity (<1.0)");

    std::filesystem::remove_all(skyDir, ec);
}

void RunSyntheticBugRegressionSuite()
{
    std::cout << "\n=== Synthetic Bug Regression Tests (#9-#15) ===\n";
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "qray_d3_parity_bugs_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    WriteSyntheticBugTestAssets(tmpDir);
    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());
    D3MaterialLibrary matLib;
    Expect(matLib.LoadFromAssets(&assets), "synthetic bug .mtr library loaded");

    RunSyntheticMaterialAndImageBugTests(assets, matLib);
    RunSyntheticProcBugTests(assets);
    RunSyntheticLiveStagePickerTests();
    RunSyntheticWindingAndNormalsTests();
    RunSyntheticSkyboxTests();

    std::filesystem::remove_all(tmpDir, ec);
}

void RunRealMirrorAndGlassMaterialChecks(const D3MaterialLibrary &matLib)
{
    // #9 Real Doom 3 mirrors
    for (const char *mirName : { "textures/washroom/mirror", "textures/common/mirror",
                                 "textures/hell/stone2fx", "textures/sfx/clearreflect" })
    {
        const D3MaterialDef *m = matLib.Find(mirName);
        Expect(m && m->isMirror && !m->IsOverlayOnly(),
               std::string("real #9 mirror ") + mirName + " isMirror && !IsOverlayOnly");
    }

    // #10 Real Doom 3 glass vs non-glass exclusions
    for (const char *glassName : { "textures/glass/glass1", "textures/glass/glass2",
                                   "textures/glass/outdoor_glass1", "textures/glass/breakyglass1",
                                   "textures/sfx/vpalphaglass", "textures/sfx/mc_medglass",
                                   "textures/sfx/chiglass1blue", "textures/sfx/monitor_glass2",
                                   "models/mapobjects/lab/beaker/beaker" })
    {
        const D3MaterialDef *m = matLib.Find(glassName);
        Expect(m && m->isGlass && !m->IsOverlayOnly(),
               std::string("real #10 glass ") + glassName + " isGlass && !IsOverlayOnly");
    }
    const D3MaterialDef *glass1 = matLib.Find("textures/glass/glass1");
    const D3MaterialDef *outGlass1 = matLib.Find("textures/glass/outdoor_glass1");
    Expect(glass1 && !ContainsAsciiInsensitive(glass1->PreferredAlbedoExpr(), "makealpha") &&
               glass1->PreferredAlbedoExpr() == "textures/glass/glass1",
           "real #10 glass1 PreferredAlbedoExpr resolves color/editor image (not makealpha)");
    Expect(outGlass1 && outGlass1->PreferredAlbedoExpr() == "textures/glass/outdoor_glass1fx",
           "real #10 outdoor_glass1 PreferredAlbedoExpr resolves outdoor_glass1fx");

    for (const char *nonGlass : { "textures/sfx/vp1", "textures/sfx/vp1particle",
                                  "textures/sfx/vpring1", "textures/sfx/vpsphere",
                                  "textures/sfx/vpfan", "textures/decals/glass_crack1",
                                  "models/monsters/cherub/wing", "gui/glass" })
    {
        const D3MaterialDef *m = matLib.Find(nonGlass);
        Expect(m && !m->isGlass, std::string("real #10 non-glass ") + nonGlass + " has !isGlass");
    }
}

void RunRealBurnawayFanventBioscannerChecks(const EditorAssetSource &assets,
                                            const D3MaterialLibrary &matLib)
{
    // #14 Real Doom 3 NPC & monster burnaway materials
    for (const char *npcName : { "models/characters/male_npc/security/security",
                                 "models/characters/male_npc/security/dsecurity",
                                 "models/characters/male_npc/marine/marine",
                                 "models/characters/male_npc/marine/marine2",
                                 "models/characters/male_npc/suit/suit",
                                 "models/characters/male_npc/labcoat/labcoat",
                                 "models/characters/male_npc/soldier/soldier",
                                 "models/characters/male_npc/jumpsuit/jumpsuit",
                                 "models/characters/male_npc/hazmat/hazmat",
                                 "models/monsters/zombie/zombie01/zback01",
                                 "models/monsters/zombie/zombie01/zback01b" })
    {
        const D3MaterialDef *m = matLib.Find(npcName);
        const bool isZombieBackOverlay = ContainsAsciiInsensitive(npcName, "zback01");
        bool hasBurnStage = false;
        if (m)
        {
            const std::string albedo = m->PreferredAlbedoExpr();
            if (ContainsAsciiInsensitive(albedo, "dis2") ||
                ContainsAsciiInsensitive(albedo, "global_dis"))
            {
                hasBurnStage = true;
            }
            for (const D3MaterialStage &s : m->stages)
            {
                if (ContainsAsciiInsensitive(s.mapExpr, "dis2") ||
                    ContainsAsciiInsensitive(s.mapExpr, "global_dis"))
                {
                    hasBurnStage = true;
                }
            }
        }
        const bool overlayOk = isZombieBackOverlay ? true : (m && !m->IsOverlayOnly());
        Expect(m && !m->hasAlphaTest && overlayOk && !hasBurnStage,
               std::string("real #14 ") + npcName + " !hasAlphaTest & zero dis2/global_dis");
    }

    // #15 Real Doom 3 fanvent cutout
    const D3MaterialDef *fan = matLib.Find("textures/decals/fanvent");
    Expect(fan && !fan->IsOverlayOnly() && fan->hasAlphaTest &&
               fan->diffuseMap == "textures/decals/fanvent_d.tga" &&
               fan->bumpMap == "textures/decals/fanvent_local.tga",
           "real #15 textures/decals/fanvent !IsOverlayOnly, hasAlphaTest, diffuse+bump");
    if (fan)
    {
        EditorTexture fanTex;
        Expect(BuildD3EditorTexture(&assets, *fan, fanTex) &&
                   CountMagentaPixels(fanTex.rgba) == 0u,
               "real #15 fanvent BuildD3EditorTexture has 0 magenta pixels");
    }

    // #15 Real Doom 3 bioscanner / bioscannereye / monitor1 diffuse + fullbright + red LEDs
    struct PropExpect
    {
        const char *name;
        const char *expectedDiffuse;
        double minAvgLuma;
    };
    const PropExpect props[] = {
        { "models/mapobjects/mcity/bioscanner/bioscanner",
          "models/mapobjects/mcity/bioscanner/bioscanner_d.tga", 60.0 },
        { "models/mapobjects/mcity/bioscanner/bioscannereye",
          "models/mapobjects/mcity/bioscanner/bioscannereye_d.tga", 60.0 },
        { "models/mapobjects/filler/monitor1", "models/mapobjects/filler/monitor_d.tga", 20.0 },
    };
    for (const PropExpect &prop : props)
    {
        const D3MaterialDef *m = matLib.Find(prop.name);
        EditorTexture tex;
        const bool built = (m != nullptr) && BuildD3EditorTexture(&assets, *m, tex) &&
                           !tex.rgba.empty() && !tex.fullbright.empty();
        double sumLuma = 0.0;
        size_t nonBlackCount = 0;
        size_t fbNonZero = 0;
        size_t redLedCount = 0;
        const size_t pxCount = tex.rgba.size() / 4u;
        if (built)
        {
            for (size_t i = 0; i < pxCount; ++i)
            {
                const uint8_t r = tex.rgba[i * 4u + 0u];
                const uint8_t g = tex.rgba[i * 4u + 1u];
                const uint8_t b = tex.rgba[i * 4u + 2u];
                sumLuma += 0.299 * r + 0.587 * g + 0.114 * b;
                if (std::max(r, std::max(g, b)) > 16u)
                {
                    ++nonBlackCount;
                }
                if (i < tex.fullbright.size() && tex.fullbright[i] > 16u)
                {
                    ++fbNonZero;
                }
                if (i < tex.fullbright.size() && tex.fullbright[i] > 200u && r > 200u && g < 80u &&
                    b < 80u)
                {
                    ++redLedCount;
                }
            }
            sumLuma /= static_cast<double>(std::max<size_t>(1u, pxCount));
        }
        Expect(built && m->diffuseMap == prop.expectedDiffuse && sumLuma > prop.minAvgLuma &&
                   nonBlackCount > pxCount / 2u && fbNonZero > 0u,
               std::string("real #15 ") + prop.name + " non-black diffuse & fullbright");
        if (std::string(prop.name) == "models/mapobjects/mcity/bioscanner/bioscanner")
        {
            Expect(redLedCount > 0u,
                   "real #15 bioscanner retains saturated red LED texels (R>200, G<80, B<80)");
        }
    }
}

void RunRealMarsCitySceneChecks(const EditorAssetSource &assets, const std::string &mapRel,
                                const EditorScene &scene)
{
    if (mapRel == "maps/game/mars_city1.proc" || mapRel == "maps/game/mars_city2.proc")
    {
        // #9 Restroom mirror in scene.surfaces, NOT overlaySurfaces
        bool mirInSurf = false, mirInOverlay = false;
        for (const EditorSurface &s : scene.surfaces)
        {
            if (s.textureName == "textures/washroom/mirror" && s.texture >= 0 &&
                static_cast<size_t>(s.texture) < scene.textures.size())
            {
                const EditorTexture &t = scene.textures[static_cast<size_t>(s.texture)];
                mirInSurf = t.isMirrorShader && !t.isNonTracedOverlay;
            }
        }
        for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
        {
            if (ov.shaderName == "textures/washroom/mirror")
            {
                mirInOverlay = true;
            }
        }
        Expect(mirInSurf && !mirInOverlay,
               mapRel + " #9 textures/washroom/mirror in scene.surfaces (isMirrorShader), not overlays");
    }

    if (mapRel != "maps/game/mars_city1.proc")
    {
        return;
    }

    // #10 Static glass surfaces in mars_city1 are not Fence
    size_t glassSurfChecked = 0;
    bool allGlassNotFence = true;
    bool fanventInSurfClean = false, fanventInOverlay = false;
    for (const EditorSurface &s : scene.surfaces)
    {
        if (s.textureName == "textures/sfx/mc_medglass" ||
            s.textureName == "textures/sfx/vpalphaglass")
        {
            ++glassSurfChecked;
            if (s.kind == EditorSurfaceKind::Fence)
            {
                allGlassNotFence = false;
            }
        }
        if (s.textureName == "textures/decals/fanvent" && s.texture >= 0 &&
            static_cast<size_t>(s.texture) < scene.textures.size())
        {
            const EditorTexture &t = scene.textures[static_cast<size_t>(s.texture)];
            fanventInSurfClean =
                (s.kind == EditorSurfaceKind::Fence) && (CountMagentaPixels(t.rgba) == 0u);
        }
    }
    Expect(glassSurfChecked >= 2u && allGlassNotFence,
           "mars_city1 #10 static glass surfaces classify as != Fence");

    // #11 Wall sign / painted diffuse decals classify as traced lit Fence cutouts (not unlit glowing overlays)
    for (const char *decalName : { "textures/decals/alphabet4", "textures/decals/military_logo",
                                   "textures/decals/mixom1", "textures/decals/sentry_spot" })
    {
        bool foundInSurf = false;
        bool inOverlay = false;
        const EditorTexture *decalTex = nullptr;
        for (const EditorSurface &s : scene.surfaces)
        {
            if (s.textureName == decalName && s.texture >= 0 &&
                static_cast<size_t>(s.texture) < scene.textures.size())
            {
                const EditorTexture &t = scene.textures[static_cast<size_t>(s.texture)];
                foundInSurf = (s.kind == EditorSurfaceKind::Fence) && !s.isOverlayOnly &&
                              !s.isCutoutUnderlay && !t.isNonTracedOverlay;
                decalTex = &t;
            }
        }
        for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
        {
            if (ov.shaderName == decalName)
            {
                inOverlay = true;
            }
        }
        Expect(foundInSurf && !inOverlay,
               std::string("mars_city1 #11 ") + decalName +
                   " classified as traced lit Fence cutout (not unlit overlaySurface)");
        if (foundInSurf && std::string(decalName) == "textures/decals/alphabet4" &&
            decalTex != nullptr)
        {
            size_t zeroAlpha = 0, solidFg = 0;
            for (size_t i = 0; i + 3u < decalTex->rgba.size(); i += 4u)
            {
                if (decalTex->rgba[i + 3u] == 0u)
                {
                    ++zeroAlpha;
                }
                else if (decalTex->rgba[i + 3u] == 255u)
                {
                    ++solidFg;
                }
            }
            Expect(decalTex->width > 0u && decalTex->height > 0u &&
                       CountRedPixels(decalTex->rgba) == 0u &&
                       zeroAlpha > (decalTex->rgba.size() / 8u) && solidFg > 100u,
                   "mars_city1 #11 alphabet4 cutout texture: 0 red, A==0 bg, A==255 painted glyph strokes");
        }
    }
    for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
    {
        if (ov.shaderName == "textures/decals/fanvent")
        {
            fanventInOverlay = true;
        }
    }
    Expect(fanventInSurfClean && !fanventInOverlay,
           "mars_city1 #15 textures/decals/fanvent in scene.surfaces (0 magenta), not overlays");

    // #13 Skybox (env/cloudy): size == 512, all 8 horizontal + upper (+Z) seam diffs < 6.0
    bool skyPopulated = (scene.generatedSkyboxSize == 512u);
    for (int f = 0; f < 6; ++f)
    {
        if (scene.generatedSkyboxFaces[static_cast<size_t>(f)].size() != 512u * 512u * 4u)
        {
            skyPopulated = false;
        }
    }
    double maxUpper8 = 999.0;
    if (skyPopulated)
    {
        std::array<double, 12> diffs{};
        ComputeSkySeamDiffs(scene.generatedSkyboxFaces, scene.generatedSkyboxSize, diffs);
        maxUpper8 = 0.0;
        for (int i = 0; i < 8; ++i)
        {
            maxUpper8 = std::max(maxUpper8, diffs[static_cast<size_t>(i)]);
        }
        std::cout << "  mars_city1 skybox env/cloudy max upper/horiz seam diff=" << maxUpper8
                  << "\n";
    }
    Expect(skyPopulated && maxUpper8 < 6.0,
           "mars_city1 #13 env/cloudy skybox size==512 & all 8 horiz+upper seams < 6.0");
}

void RunRealSuitWindingChecks(const EditorAssetSource &assets)
{
    std::vector<uint8_t> bytes;
    D3ParsedModel parsed;
    D3ParsedMd5Rig rig;
    std::string err;
    const bool loaded = assets.ReadFile("models/md5/chars/suit.md5mesh", bytes) &&
                        LoadD3Md5MeshMemory(reinterpret_cast<const char *>(bytes.data()),
                                            bytes.size(), "models/md5/chars/suit.md5mesh", parsed,
                                            &rig, err) &&
                        !parsed.sections.empty() && !rig.meshes.empty();
    Expect(loaded, "real #12 LoadD3Md5MeshMemory loads models/md5/chars/suit.md5mesh");
    if (!loaded)
    {
        return;
    }

    // D3Md5Mesh::indices is reversed CCW; convert back to Doom 3 CW for BuildD3DynamicCcwIndices
    const D3ParsedModelSection &sec = parsed.sections[0];
    std::vector<uint32_t> cwIdx = sec.indices;
    for (size_t t = 0; t + 2u < cwIdx.size(); t += 3u)
    {
        std::swap(cwIdx[t + 1u], cwIdx[t + 2u]);
    }

    // Seed adversarial inward normals to verify winding helper never flips triangles & smooth normals fix them
    std::vector<QrVertex> verts = sec.vertices;
    for (QrVertex &v : verts)
    {
        v.normal[0] = -v.normal[0];
        v.normal[1] = -v.normal[1];
        v.normal[2] = -v.normal[2];
    }

    std::vector<uint32_t> ccw;
    BuildD3DynamicCcwIndices(cwIdx.data(), cwIdx.size(), verts.size(), +1.0f, false, false, ccw);
    ComputeD3DynamicSmoothNormals(verts, verts.size(), cwIdx.data(), cwIdx.size(),
                                  static_cast<const uint32_t *>(nullptr), 0u, ccw, false);
    const WindingStats stPos = AnalyzeMeshWinding(verts, ccw, 0u, 3u);

    std::vector<QrVertex> negVerts = verts;
    for (QrVertex &v : negVerts)
    {
        v.position[0] = -v.position[0];
    }
    std::vector<uint32_t> ccwNeg;
    BuildD3DynamicCcwIndices(cwIdx.data(), cwIdx.size(), negVerts.size(), -1.0f, false, false, ccwNeg);
    ComputeD3DynamicSmoothNormals(negVerts, negVerts.size(), cwIdx.data(), cwIdx.size(),
                                  static_cast<const uint32_t *>(nullptr), 0u, ccwNeg, false);
    const WindingStats stNeg = AnalyzeMeshWinding(negVerts, ccwNeg, 0u, 3u);

    std::vector<uint32_t> ccwBack;
    BuildD3DynamicCcwIndices(sec.indices.data(), sec.indices.size(), verts.size(), +1.0f, true, false,
                             ccwBack);
    const WindingStats stBack = AnalyzeMeshWinding(verts, ccwBack, 0u, 3u);

    std::vector<QrVertex> twoVerts = verts;
    twoVerts.insert(twoVerts.end(), verts.begin(), verts.end());
    std::vector<uint32_t> ccwTwo;
    BuildD3DynamicCcwIndices(cwIdx.data(), cwIdx.size(), verts.size(), +1.0f, false, true, ccwTwo);
    ComputeD3DynamicSmoothNormals(twoVerts, verts.size(), cwIdx.data(), cwIdx.size(),
                                  static_cast<const uint32_t *>(nullptr), 0u, ccwTwo, true);
    const WindingStats stTwoF = AnalyzeMeshWinding(twoVerts, ccwTwo, 0u, 6u);
    const WindingStats stTwoB = AnalyzeMeshWinding(twoVerts, ccwTwo, 3u, 6u);

    std::cout << "  suit.md5mesh winding: inc=" << stPos.inconsistentEdges
              << " vol=" << stPos.signedVolume << " posDots=" << stPos.positiveNormalDots << "/"
              << stPos.validTris << "\n";
    Expect(ccw == sec.indices && stPos.inconsistentEdges == 0u && stPos.signedVolume > 3000.0 &&
               stPos.positiveNormalDots == stPos.validTris,
           "real #12 suit.md5mesh det>0: 0 inconsistent edges, vol>3000, 100% positive face dots");
    Expect(stNeg.inconsistentEdges == 0u && stNeg.signedVolume > 3000.0 &&
               stNeg.positiveNormalDots == stNeg.validTris,
           "real #12 suit.md5mesh det<0: 0 inconsistent edges, vol>3000, 100% positive face dots");
    Expect(stBack.inconsistentEdges == 0u && stBack.signedVolume > 3000.0 &&
               stTwoF.signedVolume > 3000.0 && stTwoB.signedVolume < -3000.0,
           "real #12 suit.md5mesh backSided & twoSided preserve consistent manifold volumes");
}

void RunRealDoom3Checks()
{
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        std::cout << "[SKIP] /home/user/Games/Doom 3/base/pak000.pk4 not found\n";
        return;
    }

    std::cout << "\n=== Real Doom 3 Asset Parity Tests ===\n";
    EditorAssetSource assets;
    MountEditorGameDirectory(assets, d3Base.string());

    const auto matLib = GetCachedD3MaterialLibrary(&assets);
    std::cout << "Parsed Doom 3 materials: " << (matLib ? matLib->Count() : 0) << "\n";
    Expect(matLib && matLib->Count() > 1000, "Doom 3 base .mtr count > 1000");
    if (matLib)
    {
        const D3MaterialDef *bulletDecal = matLib->Find("textures/decals/bulleth02");
        const D3MaterialDef *poof = matLib->Find("textures/particles/barrelpoof");
        const D3MaterialDef *blackSmoke = matLib->Find("textures/particles/blacksmokepuff");
        const D3MaterialDef *entGui = matLib->Find("textures/common/entitygui");
        const D3MaterialDef *guiStatic = matLib->Find("gui/static");
        const D3MaterialDef *glass1 = matLib->Find("textures/glass/glass1");
        const D3MaterialDef *glass2 = matLib->Find("textures/glass/glass2");
        const D3MaterialDef *oppressive = matLib->Find("textures/decals/p_oppressive");
        const D3MaterialDef *marsSky = matLib->Find("textures/skies/marssky");
        const D3MaterialDef *duffyBolt3 = matLib->Find("textures/particles/duffybolt3");
        const D3MaterialDef *bulb03 = matLib->Find("textures/base_light/bulb03");
        Expect(bulletDecal && bulletDecal->isDecal && bulletDecal->IsOverlayOnly(),
               "Doom 3 bulleth02 classified as decal overlay");
        Expect(poof && poof->IsOverlayOnly() && blackSmoke && blackSmoke->IsOverlayOnly(),
               "Doom 3 smoke particles classified as overlay-only");
        Expect(entGui && entGui->IsHelperNoDraw(),
               "Doom 3 textures/common/entitygui classified as helper noDraw");
        Expect(guiStatic != nullptr, "Doom 3 gui/static material parsed");
        Expect(glass1 && !glass1->isSky && glass1->isGlass,
               "Doom 3 textures/glass/glass1 isGlass && !isSky");
        Expect(glass2 && !glass2->isSky && glass2->isGlass,
               "Doom 3 textures/glass/glass2 isGlass && !isSky");
        Expect(oppressive && !oppressive->isSky,
               "Doom 3 textures/decals/p_oppressive has !isSky");
        Expect(marsSky && marsSky->isSky,
               "Doom 3 textures/skies/marssky classified as isSky");
        Expect(duffyBolt3 && duffyBolt3->IsOverlayOnly(),
               "Doom 3 pure additive textures/particles/duffybolt3 classified as overlay-only");
        Expect(bulb03 && bulb03->isLightFixtureNoShadow,
               "Doom 3 textures/base_light/bulb03 classified as isLightFixtureNoShadow");
        RunRealMirrorAndGlassMaterialChecks(*matLib);
        RunRealBurnawayFanventBioscannerChecks(assets, *matLib);
    }

    std::vector<EditorAssetCatalogEntry> lwoModels, aseModels;
    assets.ListFilesWithPrefixAndExtension("models/", ".lwo", lwoModels);
    assets.ListFilesWithPrefixAndExtension("models/", ".ase", aseModels);
    std::cout << "Discovered models: LWO=" << lwoModels.size() << " ASE=" << aseModels.size() << "\n";
    Expect(lwoModels.size() > 100 && aseModels.size() > 50, "Doom 3 LWO/ASE catalog discovered");

    if (!lwoModels.empty())
    {
        EditorPreviewModel pm;
        std::string err;
        const bool ok = LoadEditorPreviewModel(lwoModels.front().path, assets, nullptr, pm, err);
        std::cout << "Sample LWO: " << lwoModels.front().path << " -> " << (ok ? "ok" : err) << "\n";
        Expect(ok && !pm.frames.empty() && !pm.frames[0].vertices.empty() &&
                   !pm.surfaceTextures.empty(),
               "LoadEditorPreviewModel loads real Doom 3 .lwo");
    }

    if (!aseModels.empty())
    {
        EditorPreviewModel pm;
        std::string err;
        bool loadedAny = false;
        for (size_t i = 0; i < std::min<size_t>(aseModels.size(), 10); ++i)
        {
            if (LoadEditorPreviewModel(aseModels[i].path, assets, nullptr, pm, err) &&
                !pm.frames.empty() && !pm.frames[0].vertices.empty())
            {
                std::cout << "Sample ASE: " << aseModels[i].path
                          << " verts=" << pm.frames[0].vertices.size()
                          << " textures=" << pm.surfaceTextures.size() << "\n";
                loadedAny = true;
                break;
            }
        }
        Expect(loadedAny, "LoadEditorPreviewModel loads real Doom 3 .ase");
    }

    for (const char *mapRel :
         { "maps/game/mars_city1.proc", "maps/game/mars_city2.proc", "maps/game/admin.proc" })
    {
        std::vector<uint8_t> bytes;
        if (!assets.ReadFile(mapRel, bytes))
        {
            Expect(false, std::string("ReadFile ") + mapRel);
            continue;
        }
        EditorScene scene;
        EditorSceneLoadOptions opt;
        opt.assets = &assets;
        opt.parseBspLights = false;
        std::string err;
        const bool ok = LoadEditorSceneBspMemory(bytes, mapRel, nullptr, scene, err, opt);
        std::cout << mapRel << ": ok=" << ok << " surfs=" << scene.surfaces.size()
                  << " overlays=" << scene.overlaySurfaces.size()
                  << " texs=" << scene.textures.size()
                  << " verts=" << scene.vertices.size()
                  << " nodes=" << scene.nodes.size()
                  << " clusters=" << scene.worldClusters.mins.size()
                  << " lights=" << scene.lights.size()
                  << " skybox=" << scene.skyboxName
                  << (ok ? "" : (" err=" + err)) << "\n";

        Expect(ok, std::string("LoadEditorSceneBspMemory ") + mapRel);
        Expect(scene.surfaces.size() > 50, std::string(mapRel) + " traced surfaces > 50");
        Expect(!scene.overlaySurfaces.empty(), std::string(mapRel) + " overlaySurfaces non-empty");
        Expect(scene.textures.size() > 20, std::string(mapRel) + " textures > 20");
        Expect(scene.worldClusters.numLeafs > 1 && scene.worldClusters.mins.size() <= 8192u,
               std::string(mapRel) + " worldClusters <= 8192");
        Expect(scene.lights.empty(), std::string(mapRel) + " parseBspLights=false -> 0 lights");
        Expect(scene.hasCamera, std::string(mapRel) + " has spawn camera");

        if (std::string(mapRel) == "maps/game/admin.proc")
        {
            const bool zeroSkyVis = std::all_of(scene.worldClusters.skyVis.begin(),
                                                scene.worldClusters.skyVis.end(),
                                                [](uint8_t v) { return v == 0u; });
            Expect(scene.skyboxName.empty(),
                   std::string(mapRel) + " indoor map has empty skyboxName");
            Expect(zeroSkyVis,
                   std::string(mapRel) + " indoor map has zero skyVis clusters");
        }
        else if (std::string(mapRel) == "maps/game/mars_city2.proc")
        {
            const int32_t spawnLeaf = FindEditorSceneLeafAtPoint(scene, scene.cameraPosition);
            const uint32_t spawnCluster =
                (spawnLeaf > 0 && static_cast<size_t>(spawnLeaf) < scene.worldClusters.leafCluster.size())
                    ? scene.worldClusters.leafCluster[static_cast<size_t>(spawnLeaf)]
                    : 0u;
            const size_t skyClusterCount = static_cast<size_t>(std::count_if(
                scene.worldClusters.skyVis.begin(), scene.worldClusters.skyVis.end(),
                [](uint8_t v) { return v != 0u; }));
            Expect(!scene.skyboxName.empty(),
                   "maps/game/mars_city2.proc keeps legitimate outdoor commoutside skybox");
            Expect(spawnCluster != 0u &&
                       spawnCluster < scene.worldClusters.skyVis.size() &&
                       scene.worldClusters.skyVis[spawnCluster] == 0u,
                   "maps/game/mars_city2.proc indoor spawn cluster has skyVis == 0");
            Expect(skyClusterCount < scene.worldClusters.skyVis.size() / 4u,
                   "maps/game/mars_city2.proc indoor rooms not polluted with skyVis");
        }

        bool hasToolSurface = false;
        bool hasNan = false;
        size_t ccwOk = 0, ccwBad = 0;
        for (const EditorSurface &s : scene.surfaces)
        {
            if (IsDoom3ToolNoDrawMaterialName(s.textureName))
            {
                hasToolSurface = true;
            }
            for (const QrVertex &v : s.vertices)
            {
                if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) ||
                    !std::isfinite(v.position[2]))
                {
                    hasNan = true;
                }
            }
            for (const EditorSurfaceFace &f : s.faces)
            {
                const float e1[3] = {
                    f.positions[1].data[0] - f.positions[0].data[0],
                    f.positions[1].data[1] - f.positions[0].data[1],
                    f.positions[1].data[2] - f.positions[0].data[2],
                };
                const float e2[3] = {
                    f.positions[2].data[0] - f.positions[0].data[0],
                    f.positions[2].data[1] - f.positions[0].data[1],
                    f.positions[2].data[2] - f.positions[0].data[2],
                };
                const float cx = e1[1] * e2[2] - e1[2] * e2[1];
                const float cy = e1[2] * e2[0] - e1[0] * e2[2];
                const float cz = e1[0] * e2[1] - e1[1] * e2[0];
                const float area2 = std::sqrt(cx * cx + cy * cy + cz * cz);
                if (area2 < 1e-4f)
                {
                    continue;
                }
                const float d = cx * f.normal[0] + cy * f.normal[1] + cz * f.normal[2];
                if (d >= 0.0f)
                {
                    ++ccwOk;
                }
                else
                {
                    ++ccwBad;
                }
            }
        }
        std::cout << "  CCW check: ok=" << ccwOk << " bad=" << ccwBad << "\n";
        Expect(!hasToolSurface, std::string(mapRel) + " zero tool helper surfaces");
        Expect(!hasNan, std::string(mapRel) + " zero NaN vertex positions");
        Expect(ccwOk > 100 && ccwBad == 0, std::string(mapRel) + " 100% CCW triangle winding");

        std::vector<EditorLight> extractedLights;
        const bool lOk =
            ExtractEditorSceneBspLightsMemory(bytes, mapRel, scene, extractedLights, err, opt);
        size_t resolvedClusters = 0;
        for (const EditorLight &l : extractedLights)
        {
            if (l.cluster != QR_CLUSTER_NONE && l.cluster != 0u)
            {
                ++resolvedClusters;
            }
        }
        std::cout << "  Extracted lights: " << extractedLights.size()
                  << " non-solid clusters: " << resolvedClusters << "\n";
        Expect(lOk && extractedLights.size() > 20 && resolvedClusters > extractedLights.size() / 2,
               std::string(mapRel) + " ExtractEditorSceneBspLightsMemory > 20 & clustered");

        {
            const float yawRad = scene.cameraYawDegrees * 3.14159265f / 180.0f;
            const float fwdDir[3] = { std::cos(yawRad), std::sin(yawRad), 0.0f };
            const float downDir[3] = { 0.0f, 0.0f, -1.0f };
            D3SceneProbeHit fwdHit;
            D3SceneProbeHit downHit;
            const bool okFwd = ProbeD3EditorSceneRay(scene, scene.cameraPosition, fwdDir, 32768.0f, fwdHit);
            const bool okDown = ProbeD3EditorSceneRay(scene, scene.cameraPosition, downDir, 32768.0f, downHit);
            Expect(okDown && downHit.distanceUnits > 0.0f && std::isfinite(downHit.distanceUnits) &&
                       !downHit.textureName.empty() && downHit.hitCluster >= 0,
                   std::string(mapRel) + " ProbeD3EditorSceneRay downward hit valid");
            Expect(!okFwd || (fwdHit.distanceUnits > 0.0f && std::isfinite(fwdHit.distanceUnits) &&
                              !fwdHit.textureName.empty() && fwdHit.hitCluster >= 0),
                   std::string(mapRel) + " ProbeD3EditorSceneRay forward check consistent");

            if (std::string(mapRel) == "maps/game/mars_city1.proc")
            {
                D3SceneRayAccelerator accel;
                const auto bvhT0 = std::chrono::steady_clock::now();
                BuildD3SceneRayAccelerator(scene, accel);
                const auto bvhT1 = std::chrono::steady_clock::now();
                const double bvhBuildMs =
                    std::chrono::duration<double, std::milli>(bvhT1 - bvhT0).count();
                Expect(accel.built && accel.nodes.size() > 16u && accel.triangles.size() > 1000u,
                       "mars_city1 flat BVH built with >16 nodes and >1000 triangles");

                D3SceneProbeHit fastDown;
                const bool okFastDown = ProbeD3EditorSceneRayFast(
                    scene, accel, scene.cameraPosition, downDir, 32768.0f, fastDown, false);
                Expect(okFastDown == okDown &&
                           std::fabs(fastDown.distanceUnits - downHit.distanceUnits) < 1e-3f &&
                           fastDown.surfaceIndex == downHit.surfaceIndex,
                       "ProbeD3EditorSceneRayFast matches ProbeD3EditorSceneRay on mars_city1");

                D3SceneProbeHit fastFwd;
                const bool okFastFwd = ProbeD3EditorSceneRayFast(
                    scene, accel, scene.cameraPosition, fwdDir, 32768.0f, fastFwd, false);
                Expect(okFastFwd == okFwd &&
                           (!okFwd || (std::fabs(fastFwd.distanceUnits - fwdHit.distanceUnits) < 1e-3f &&
                                       fastFwd.surfaceIndex == fwdHit.surfaceIndex)),
                       "ProbeD3EditorSceneRayFast forward matches ProbeD3EditorSceneRay on mars_city1");

                float distsM[QR_AUDIO_PROBE_RAYS]{};
                int isSky[QR_AUDIO_PROBE_RAYS]{};
                bool allAudioRaysMatch = true;
                const auto fastT0 = std::chrono::steady_clock::now();
                for (int r = 0; r < QR_AUDIO_PROBE_RAYS; ++r)
                {
                    float rdir[3]{};
                    qrAudioGetProbeRayDir(r, rdir);
                    D3SceneProbeHit ahit;
                    if (ProbeD3EditorSceneRayFast(scene, accel, scene.cameraPosition, rdir,
                                                  1040.0f, ahit, true))
                    {
                        distsM[r] = ahit.distanceUnits / 40.0f;
                        isSky[r] = ahit.isSky ? 1 : 0;
                    }
                    else
                    {
                        distsM[r] = 24.0f;
                        isSky[r] = 0;
                    }
                }
                const auto fastT1 = std::chrono::steady_clock::now();
                const double fastMs =
                    std::chrono::duration<double, std::milli>(fastT1 - fastT0).count();

                const auto slowT0 = std::chrono::steady_clock::now();
                for (int r = 0; r < QR_AUDIO_PROBE_RAYS; ++r)
                {
                    float rdir[3]{};
                    qrAudioGetProbeRayDir(r, rdir);
                    D3SceneProbeHit ahitFast;
                    D3SceneProbeHit ahitSlow;
                    const bool okFast = ProbeD3EditorSceneRayFast(
                        scene, accel, scene.cameraPosition, rdir, 1040.0f, ahitFast, true);
                    const bool okSlow = ProbeD3EditorSceneRay(
                        scene, scene.cameraPosition, rdir, 1040.0f, ahitSlow);
                    if (okFast != okSlow ||
                        (okFast && (std::fabs(ahitFast.distanceUnits - ahitSlow.distanceUnits) >= 1e-3f ||
                                    ahitFast.surfaceIndex != ahitSlow.surfaceIndex ||
                                    ahitFast.isSky != ahitSlow.isSky)))
                    {
                        allAudioRaysMatch = false;
                        break;
                    }
                }
                const auto slowT1 = std::chrono::steady_clock::now();
                const double slowMs =
                    std::chrono::duration<double, std::milli>(slowT1 - slowT0).count();
                std::cout << "  Flat BVH mars_city1: tris=" << accel.triangles.size()
                          << " nodes=" << accel.nodes.size()
                          << " build=" << bvhBuildMs << "ms"
                          << " rays(" << QR_AUDIO_PROBE_RAYS << "): fast=" << fastMs
                          << "ms vs brute=" << slowMs << "ms\n";
                Expect(allAudioRaysMatch,
                       "All QR_AUDIO_PROBE_RAYS flat BVH probes match brute-force on mars_city1");

                QrAudioRoomProbe audioProbe{};
                qrAudioCombineRoomHits(distsM, isSky, QR_AUDIO_PROBE_RAYS, &audioProbe);
                Expect(audioProbe.valid == 1 && audioProbe.mean_dist_m > 0.0f,
                       "qray::audio qrAudioCombineRoomHits valid at mars_city1 spawn");

                std::vector<float> xyz;
                std::vector<uint32_t> triIdx;
                uint32_t vBase = 0;
                for (const EditorSurface &s : scene.surfaces)
                {
                    if (s.kind == EditorSurfaceKind::Sky || s.isOverlayOnly ||
                        s.vertices.empty() || s.indices.size() < 3u)
                    {
                        continue;
                    }
                    for (const QrVertex &v : s.vertices)
                    {
                        xyz.push_back(v.position[0]);
                        xyz.push_back(v.position[1]);
                        xyz.push_back(v.position[2]);
                    }
                    for (size_t k = 0; k + 2 < s.indices.size(); k += 3)
                    {
                        const uint32_t i0 = s.indices[k + 0];
                        const uint32_t i1 = s.indices[k + 1];
                        const uint32_t i2 = s.indices[k + 2];
                        if (i0 < s.vertices.size() && i1 < s.vertices.size() &&
                            i2 < s.vertices.size())
                        {
                            triIdx.push_back(vBase + i0);
                            triIdx.push_back(vBase + i1);
                            triIdx.push_back(vBase + i2);
                        }
                    }
                    vBase += static_cast<uint32_t>(s.vertices.size());
                }
                qr_physics_config_t pcfg{};
                pcfg.meters_per_unit = 0.025f;
                QR_PhysicsCore_InitEx(&pcfg);
                qr_mesh_desc_t pmesh{};
                pmesh.vertices_xyz = xyz.data();
                pmesh.num_vertices = vBase;
                pmesh.indices = triIdx.data();
                pmesh.num_indices = static_cast<uint32_t>(triIdx.size());
                QR_PhysicsCore_SetWorldMesh(&pmesh);
                QR_PhysicsCore_Step(1.0f / 60.0f);
                qr_physics_stats_t pstats{};
                QR_PhysicsCore_GetStats(&pstats);
                QR_PhysicsCore_Shutdown();
                Expect(vBase > 1000u && triIdx.size() > 3000u && pstats.active_ragdolls == 0u,
                       "qray::physics world mesh load and step on real mars_city1");
            }
        }
        RunRealMarsCitySceneChecks(assets, mapRel, scene);
    }

    RunRealSuitWindingChecks(assets);

    // Real Doom 3 .md5mesh + qray::dismember rig & capped slice check
    std::vector<EditorAssetCatalogEntry> md5Models;
    assets.ListFilesWithPrefixAndExtension("models/", ".md5mesh", md5Models);
    std::cout << "Discovered MD5 meshes: " << md5Models.size() << "\n";
    Expect(md5Models.size() > 20, "Doom 3 MD5Mesh catalog discovered");

    std::string chosenMd5;
    for (const EditorAssetCatalogEntry &e : md5Models)
    {
        if (e.path.find("mpplayer.md5mesh") != std::string::npos)
        {
            chosenMd5 = e.path;
            break;
        }
    }
    std::vector<uint8_t> md5Bytes;
    D3ParsedModel md5Parsed;
    D3ParsedMd5Rig md5Rig;
    std::string md5Err;
    bool md5Loaded = false;
    auto tryLoadMd5 = [&](const std::string &path) -> bool
    {
        if (path.empty() || !assets.ReadFile(path, md5Bytes) || md5Bytes.empty())
        {
            return false;
        }
        return LoadD3Md5MeshMemory(reinterpret_cast<const char *>(md5Bytes.data()), md5Bytes.size(),
                                   path, md5Parsed, &md5Rig, md5Err) &&
               md5Rig.joints.size() >= 10u;
    };
    md5Loaded = tryLoadMd5(chosenMd5);
    if (!md5Loaded)
    {
        for (size_t i = 0; i < md5Models.size() && i < 30u; ++i)
        {
            if (tryLoadMd5(md5Models[i].path))
            {
                chosenMd5 = md5Models[i].path;
                md5Loaded = true;
                break;
            }
        }
    }
    std::cout << "Sample MD5Mesh: " << chosenMd5 << " joints=" << md5Rig.joints.size()
              << " sections=" << md5Parsed.sections.size() << "\n";
    Expect(md5Loaded && md5Rig.joints.size() >= 10u && !md5Parsed.sections.empty(),
           "LoadD3Md5MeshMemory loads real Doom 3 .md5mesh");

    if (md5Loaded)
    {
        bool md5Nan = false;
        for (const D3ParsedModelSection &sec : md5Parsed.sections)
        {
            for (const QrVertex &v : sec.vertices)
            {
                if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) ||
                    !std::isfinite(v.position[2]))
                {
                    md5Nan = true;
                }
            }
        }
        Expect(!md5Nan, "MD5Mesh vertices contain zero NaNs");

        EditorPreviewModel md5Preview;
        std::string previewErr;
        Expect(LoadEditorPreviewModel(chosenMd5, assets, nullptr, md5Preview, previewErr) &&
                   !md5Preview.frames.empty() && !md5Preview.frames[0].vertices.empty(),
               "LoadEditorPreviewModel loads real Doom 3 .md5mesh");

        qr_rig_t *rig = BuildD3Md5QrRig(md5Rig);
        Expect(rig != nullptr && rig->num_bones >= 10u && rig->num_parts >= 1u &&
                   rig->is_native_md5 == 1u,
               "BuildD3Md5QrRig builds native MD5 QR rig");

        if (rig)
        {
            uint8_t *serBuf = nullptr;
            size_t serSize = 0;
            const int serOk = QR_Rig_Serialize(rig, &serBuf, &serSize);
            qr_rig_t *deser = serOk ? QR_Rig_Deserialize(serBuf, serSize,
                                                         rig->mesh_topology_hash,
                                                         rig->num_vbo_verts)
                                    : nullptr;
            Expect(serOk != 0 && serBuf != nullptr && deser != nullptr &&
                       deser->num_bones == rig->num_bones &&
                       deser->num_parts == rig->num_parts,
                   "QR_Rig_Serialize/QR_Rig_Deserialize round-trip matches");
            QR_Rig_Free(deser);
            QR_Rig_FreeBuffer(serBuf);

            std::vector<QrVertex> templateVerts;
            std::vector<qr_cut_surf_in_t> cutSurfs;
            uint32_t firstV = 0;
            for (const D3ParsedModelSection &sec : md5Parsed.sections)
            {
                templateVerts.insert(templateVerts.end(), sec.vertices.begin(), sec.vertices.end());
                qr_cut_surf_in_t cs{};
                cs.first_vert = firstV;
                cs.num_verts = static_cast<uint32_t>(sec.vertices.size());
                cs.num_indices = static_cast<uint32_t>(sec.indices.size());
                cs.local_indices = sec.indices.data();
                cutSurfs.push_back(cs);
                firstV += cs.num_verts;
            }
            const float meatBox[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
            qr_cut_mesh_in_t cutIn{};
            cutIn.rig = rig;
            cutIn.template_verts = templateVerts.data();
            cutIn.num_template_verts = static_cast<uint32_t>(templateVerts.size());
            cutIn.surfaces = cutSurfs.data();
            cutIn.num_surfaces = static_cast<uint32_t>(cutSurfs.size());
            std::memcpy(cutIn.meat_uv_box, meatBox, sizeof(meatBox));

            qr_cut_piece_t initialPiece{};
            const int buildOk = QR_MeshCut_BuildInitialPiece(&cutIn, &initialPiece);
            Expect(buildOk != 0 && initialPiece.num_surfaces > 0u,
                   "QR_MeshCut_BuildInitialPiece succeeds on MD5 mesh");

            if (buildOk != 0)
            {
                qr_cut_plane_def_t plane{};
                plane.pos[0] = 0.5f * (md5Parsed.boundsMin[0] + md5Parsed.boundsMax[0]);
                plane.pos[1] = 0.5f * (md5Parsed.boundsMin[1] + md5Parsed.boundsMax[1]);
                plane.pos[2] = 0.5f * (md5Parsed.boundsMin[2] + md5Parsed.boundsMax[2]);
                plane.normal[0] = 0.0f;
                plane.normal[1] = 0.0f;
                plane.normal[2] = 1.0f;
                plane.half_size[0] = 128.0f;
                plane.half_size[1] = 128.0f;
                plane.depth = 128.0f;

                qr_cut_piece_t kept{}, detached{};
                const int sliceOk =
                    QR_MeshCut_SliceByBoundedPlane(rig, &initialPiece, &plane, meatBox,
                                                   &kept, &detached);
                auto hasTriangles = [](const qr_cut_piece_t &p) -> bool
                {
                    for (uint32_t s = 0; s < p.num_surfaces; ++s)
                    {
                        if (p.surfaces && p.surfaces[s].num_indices >= 3u)
                        {
                            return true;
                        }
                    }
                    return false;
                };
                Expect(sliceOk != 0 && hasTriangles(kept) && hasTriangles(detached),
                       "QR_MeshCut_SliceByBoundedPlane produces non-empty kept and detached pieces");
                QR_MeshCut_FreePiece(&kept);
                QR_MeshCut_FreePiece(&detached);
                QR_MeshCut_FreePiece(&initialPiece);
            }
            QR_Rig_Free(rig);
        }
    }
}

void RunPlayerReflectionHelperChecks()
{
    std::cout << "\n=== Player Reflection & FPV Shadow Helper Checks ===\n";

    Expect(ClassifyD3EntityVisibility(true, 0, 0, 1) == QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON,
           "weaponDepthHack entity -> FIRST_PERSON");
    Expect(ClassifyD3EntityVisibility(false, 1, 0, 1) == QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON,
           "allowSurfaceInViewID == viewId -> FIRST_PERSON");
    Expect(ClassifyD3EntityVisibility(false, 0, 1, 1) ==
               QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON_VIEWER,
           "suppressSurfaceInViewID == viewId -> FIRST_PERSON_VIEWER");
    Expect(ClassifyD3EntityVisibility(false, 0, 1, 0) == QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0,
           "suppressSurfaceInViewID == 1 with viewId == 0 -> WORLD_0");
    Expect(ClassifyD3EntityVisibility(false, 0, 2, 1) == QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0,
           "suppressSurfaceInViewID == 2 (other MP player) with viewId == 1 -> WORLD_0");
    Expect(ClassifyD3EntityVisibility(false, 0, 0, 1) == QR_GEOMETRY_VISIBILITY_TYPE_WORLD_0,
           "normal NPC (allow=0, suppress=0) -> WORLD_0");
    Expect(ClassifyD3EntityVisibility(false, 1, 1, 1) == QR_GEOMETRY_VISIBILITY_TYPE_FIRST_PERSON,
           "allowSurfaceInViewID wins when both allow and suppress match viewId");

    Expect(!ShouldPrepareD3FirstPersonViewerEntity(true, 0, 1, 1),
           "static world model excluded from FPV prep");
    Expect(!ShouldPrepareD3FirstPersonViewerEntity(false, 0, 1, 0),
           "viewId == 0 (third-person/cutscene) excluded from FPV prep");
    Expect(!ShouldPrepareD3FirstPersonViewerEntity(false, 0, 0, 1),
           "NPC (suppress == 0) excluded from FPV prep");
    Expect(ShouldPrepareD3FirstPersonViewerEntity(false, 0, 1, 1),
           "player body/head/world-weapon included in FPV prep");
    Expect(!ShouldPrepareD3FirstPersonViewerEntity(false, 2, 1, 1),
           "foreign allowSurfaceInViewID entity excluded from FPV prep");

    D3FpvShadowIgnoreCandidate cand{};
    ConsiderD3FpvShadowIgnoreLight(cand, false, true, 500.0f, 1001ull);
    Expect(!cand.valid, "non-FPV world light ignored");

    ConsiderD3FpvShadowIgnoreLight(cand, true, false, 0.0f, 1002ull);
    ConsiderD3FpvShadowIgnoreLight(cand, true, false, -5.0f, 1003ull);
    ConsiderD3FpvShadowIgnoreLight(cand, true, false, std::numeric_limits<float>::quiet_NaN(), 1004ull);
    ConsiderD3FpvShadowIgnoreLight(cand, true, false, 10.0f, 0ull);
    Expect(!cand.valid, "zero/negative/NaN power or zero uniqueID ignored");

    ConsiderD3FpvShadowIgnoreLight(cand, true, false, 2.5f, 2001ull);
    Expect(cand.valid && !cand.isSpotlight && cand.uniqueID == 2001ull,
           "weak point guiLight/nozzleGlow accepted when alone");

    ConsiderD3FpvShadowIgnoreLight(cand, true, false, 18.0f, 2002ull);
    Expect(cand.valid && !cand.isSpotlight && cand.uniqueID == 2002ull,
           "brighter point muzzleFlash overrides weaker point light");

    ConsiderD3FpvShadowIgnoreLight(cand, true, true, 12.0f, 3001ull);
    Expect(cand.valid && cand.isSpotlight && cand.uniqueID == 3001ull,
           "projected flashlight spotlight overrides brighter point light");

    ConsiderD3FpvShadowIgnoreLight(cand, true, false, 999.0f, 2003ull);
    Expect(cand.uniqueID == 3001ull,
           "brighter point light does not replace active spotlight");

    ConsiderD3FpvShadowIgnoreLight(cand, true, true, 40.0f, 3002ull);
    Expect(cand.uniqueID == 3002ull,
           "brighter spotlight overrides dimmer spotlight");
}

std::vector<EditorLevelLight> ConvertEditorLightsToLevelLights(const std::vector<EditorLight> &lights)
{
    std::vector<EditorLevelLight> levelLights;
    levelLights.reserve(lights.size());
    for (const EditorLight &l : lights)
    {
        EditorLevelLight el;
        std::copy_n(l.position, 3, el.origin);
        el.hasOffset = l.hasOffset;
        std::copy_n(l.offset, 3, el.offset);
        std::copy_n(l.tint, 3, el.color);
        std::copy_n(l.direction, 3, el.direction);
        el.className = "light";
        el.radius = l.radius / kEditorUnitsPerMeter;
        el.intensity = EditorLightPower(l);
        el.spot = l.spot;
        el.angleInner = l.angleInner;
        el.angleOuter = l.angleOuter;
        el.style = l.style;
        el.enabled = l.enabled;
        levelLights.push_back(el);
    }
    return levelLights;
}

void RunEditorStandardLightBindingTests()
{
    std::cout << "\n=== Editor <-> Game Standard Light Binding Tests ===\n";

    // 1. Synthetic material flags (fogLight / blendLight / ambientLight)
    const std::string mtrText = R"(
lights/test_fog {
    fogLight
    {
        map lights/squarelight1.tga
    }
}
lights/test_blend {
    blendLight
    {
        map lights/squarelight1.tga
    }
}
lights/test_ambient {
    ambientLight
    {
        map lights/ambientlightnfo.tga
    }
}
)";
    D3MaterialLibrary matLib;
    Expect(matLib.ParseMtrBuffer(mtrText.data(), mtrText.size()),
           "parse synthetic light shader flags .mtr");
    const D3MaterialDef *fogDef = matLib.Find("lights/test_fog");
    const D3MaterialDef *blendDef = matLib.Find("lights/test_blend");
    const D3MaterialDef *ambDef = matLib.Find("lights/test_ambient");
    Expect(fogDef && fogDef->isFogLight && !fogDef->isBlendLight,
           "fogLight parsed on D3MaterialDef");
    Expect(blendDef && blendDef->isBlendLight && !blendDef->isFogLight,
           "blendLight parsed on D3MaterialDef");
    Expect(ambDef && ambDef->isAmbientLight && !ambDef->isFogLight,
           "ambientLight parsed on D3MaterialDef");

    // 2. Synthetic .proc + .map light extraction rules
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "d3_editor_std_lights_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    WriteFileBytes(tmpDir / "materials/test_lights.mtr", mtrText.data(), mtrText.size());

    const std::string procText = R"(mapProcFile003

model { "_area0" 1
  { "textures/test/brick" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 0 64 0 0 1 0 0 1 ) ( 64 0 0 1 0 0 0 1 )
    0 1 2
  }
}

interAreaPortals { 1 0 }
nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
    // Standard point light at origin (10,20,30) overridden by light_origin (100,200,40),
    // light_rotation = 90 deg yaw (0 1 0 / -1 0 0 / 0 0 1), light_center (10 0 0) -> offset (0,10,0).
    // Ambient light at same radius (200) for 0.28x ratio check.
    // Spotlight with |target|=200, |right|=50, |up|=50 -> atan2(50, 200) ~ 14.036 deg != 45.
    // Filtered out: start_off=1, cinematic=1, parallel=1, fogs/basicfog, lights/test_blend, dark _color=0 0 0.
    const std::string mapText = R"(
{
"classname" "worldspawn"
}
{
"classname" "light"
"origin" "10 20 30"
"light_origin" "100 200 40"
"light_rotation" "0 1 0 -1 0 0 0 0 1"
"light_center" "10 0 0"
"light_radius" "200 200 200"
"_color" "1 1 1"
}
{
"classname" "light"
"origin" "300 0 40"
"light_radius" "200 200 200"
"_color" "1 1 1"
"texture" "lights/test_ambient"
}
{
"classname" "light"
"origin" "50 50 50"
"light_rotation" "0 1 0 -1 0 0 0 0 1"
"light_target" "200 0 0"
"light_right" "0 50 0"
"light_up" "0 0 25"
"_color" "0.8 0.9 1.0"
}
{
"classname" "light"
"origin" "0 0 10"
"start_off" "1"
}
{
"classname" "light"
"origin" "0 0 20"
"cinematic" "1"
}
{
"classname" "light"
"origin" "0 0 30"
"parallel" "1"
"light_center" "0 0 1"
}
{
"classname" "light"
"origin" "0 0 40"
"texture" "fogs/basicfog"
}
{
"classname" "light"
"origin" "0 0 50"
"texture" "lights/test_blend"
}
{
"classname" "light"
"origin" "0 0 60"
"_color" "0 0 0"
}
)";
    WriteFileBytes(tmpDir / "maps/test_lights.proc", procText.data(), procText.size());
    WriteFileBytes(tmpDir / "maps/test_lights.map", mapText.data(), mapText.size());

    EditorAssetSource synAssets;
    synAssets.AddDirectory(tmpDir.string());
    std::vector<uint8_t> synProcBytes(procText.begin(), procText.end());
    EditorScene synScene;
    std::string err;
    EditorSceneLoadOptions loadOpts;
    loadOpts.assets = &synAssets;
    loadOpts.parseBspLights = false;
    Expect(LoadD3ProcSceneMemory(synProcBytes, "maps/test_lights.proc", synScene, err, loadOpts) &&
               synScene.lights.empty(),
           "LoadD3ProcSceneMemory with parseBspLights=false leaves scene.lights empty");

    std::vector<EditorLight> extracted;
    Expect(ExtractD3ProcLightsMemory(synProcBytes, "maps/test_lights.proc", synScene, extracted,
                                     err, loadOpts) &&
               extracted.size() == 3u,
           "ExtractD3ProcLightsMemory filters fog/blend/parallel/cinematic/start_off/black -> 3 lights");

    if (extracted.size() == 3u)
    {
        const EditorLight &pt = extracted[0];
        const EditorLight &amb = extracted[1];
        const EditorLight &sp = extracted[2];
        Expect(pt.className == "light" && amb.className == "light" && sp.className == "light",
               "all extracted lights carry className == 'light'");
        Expect(std::fabs(pt.position[0] - 100.0f) < 1e-3f &&
                   std::fabs(pt.position[1] - 200.0f) < 1e-3f &&
                   std::fabs(pt.position[2] - 40.0f) < 1e-3f,
               "light_origin overrides origin");
        Expect(pt.hasOffset && std::fabs(pt.offset[0]) < 1e-3f &&
                   std::fabs(pt.offset[1] - 10.0f) < 1e-3f &&
                   std::fabs(pt.offset[2]) < 1e-3f,
               "light_rotation rotates light_center offset");
        const float ratio = amb.intensity / std::max(1e-6f, pt.intensity);
        Expect(std::fabs(ratio - 0.28f) < 1e-3f,
               "ambientLight intensity scaled by 0.28x vs standard point light");
        const float expectedOuter = std::atan2(50.0f, 200.0f) * (180.0f / 3.14159265358979323846f);
        Expect(sp.spot && std::fabs(sp.direction[0]) < 1e-3f &&
                   std::fabs(sp.direction[1] - 1.0f) < 1e-3f &&
                   std::fabs(sp.angleOuter - expectedOuter) < 0.05f &&
                   std::fabs(sp.angleInner - expectedOuter * 0.65f) < 0.05f,
               "spotlight direction rotated & cone angles derived from target/right/up");
    }

    std::vector<std::array<float, 3>> staticOrigins;
    Expect(ExtractD3ProcStaticMapLightOriginsMemory(synProcBytes, "maps/test_lights.proc", loadOpts,
                                                    staticOrigins) &&
               staticOrigins.size() >= 3u,
           "ExtractD3ProcStaticMapLightOriginsMemory collects static map light origins");
    bool foundCenterShifted = false;
    bool foundParallel = false;
    for (const auto &o : staticOrigins)
    {
        if (std::fabs(o[0] - 100.0f) < 1e-2f && std::fabs(o[1] - 210.0f) < 1e-2f &&
            std::fabs(o[2] - 40.0f) < 1e-2f)
        {
            foundCenterShifted = true;
        }
        if (std::fabs(o[0]) < 1e-2f && std::fabs(o[1]) < 1e-2f && std::fabs(o[2] - 30.0f) < 1e-2f)
        {
            foundParallel = true;
        }
    }
    Expect(foundCenterShifted && !foundParallel,
           "static map origins include center-shifted position and skip parallel sky light");

    std::filesystem::remove_all(tmpDir, ec);

    // 3. BuildD3PlayLevelCommand resolves game/<map> cleanly
    const EditorFormatAdapter *adapter = GetEditorFormatAdapter();
    Expect(adapter && adapter->buildPlayLevelCommand != nullptr,
           "D3 editor format adapter registered buildPlayLevelCommand");
    if (adapter && adapter->buildPlayLevelCommand)
    {
        EditorPlayLevelRequest req;
        req.executableDir = "/home/user/repos/doom3-quakeray/build/release";
        req.scenePath = "/home/user/repos/doom3-quakeray/build/release/editor_maps/maps/game/mars_city1.bsp";
        req.levelName = "mars_city1";
        EditorLaunchCommand cmd;
        std::string playErr;
        const bool ok = adapter->buildPlayLevelCommand(req, cmd, playErr);
        std::string mapArg;
        bool hasQrayBackend = false;
        for (size_t i = 0; i + 1 < cmd.arguments.size(); ++i)
        {
            if (cmd.arguments[i] == "+map")
            {
                mapArg = cmd.arguments[i + 1];
            }
            if (cmd.arguments[i] == "r_backend" && cmd.arguments[i + 1] == "qray")
            {
                hasQrayBackend = true;
            }
        }
        Expect(!ok || (mapArg == "game/mars_city1" && hasQrayBackend),
               "BuildD3PlayLevelCommand resolves maps/game/mars_city1.bsp -> +map game/mars_city1 + r_backend qray");
    }

    // 4. Real Doom 3 mars_city1 extraction + YAML roundtrip
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }

    EditorAssetSource d3Assets;
    MountEditorGameDirectory(d3Assets, d3Base.string());
    std::vector<uint8_t> mcBytes;
    if (!d3Assets.ReadFile("maps/game/mars_city1.proc", mcBytes))
    {
        Expect(false, "read maps/game/mars_city1.proc for light binding check");
        return;
    }
    EditorScene mcScene;
    EditorSceneLoadOptions mcOpts;
    mcOpts.assets = &d3Assets;
    mcOpts.parseBspLights = false;
    Expect(LoadD3ProcSceneMemory(mcBytes, "maps/game/mars_city1.proc", mcScene, err, mcOpts),
           "load mars_city1.proc for light extraction test");

    std::vector<EditorLight> mcLights;
    Expect(ExtractD3ProcLightsMemory(mcBytes, "maps/game/mars_city1.proc", mcScene, mcLights, err,
                                     mcOpts),
           "ExtractD3ProcLightsMemory on mars_city1");
    std::cout << "  mars_city1 extracted standard lights=" << mcLights.size() << "\n";

    bool allClassLight = true;
    bool hasNonDefaultSpotCone = false;
    for (const EditorLight &l : mcLights)
    {
        if (l.className != "light")
        {
            allClassLight = false;
        }
        if (l.spot && std::fabs(l.angleOuter - 45.0f) > 0.25f)
        {
            hasNonDefaultSpotCone = true;
        }
    }
    Expect(mcLights.size() > 350u && mcLights.size() < 445u && allClassLight &&
               hasNonDefaultSpotCone,
           "mars_city1 extracted ~420 filtered lights, all className=='light', real spot cones");

    if (adapter && adapter->buildPlayLevelCommand)
    {
        EditorPlayLevelRequest req;
        req.executableDir = "/home/user/repos/doom3-quakeray/build/release";
        req.gameDir = d3Base.string();
        req.scenePath = "/tmp/mars_city1.bsp";
        req.levelName = "mars_city1";
        EditorLaunchCommand cmd;
        std::string playErr;
        if (adapter->buildPlayLevelCommand(req, cmd, playErr))
        {
            std::string mapArg;
            for (size_t i = 0; i + 1 < cmd.arguments.size(); ++i)
            {
                if (cmd.arguments[i] == "+map")
                {
                    mapArg = cmd.arguments[i + 1];
                }
            }
            Expect(mapArg == "game/mars_city1",
                   "BuildD3PlayLevelCommand gameDir VFS fallback resolves mars_city1 -> game/mars_city1");
        }
    }

    const std::vector<EditorLevelLight> yamlLights = ConvertEditorLightsToLevelLights(mcLights);

    const std::string yamlFull =
        RenderEditorLevelSection("mars_city1", EditorLevelSky{}, EditorLevelFog{}, yamlLights, false);
    EditorLevelDocument docFull;
    docFull.LoadFromText(yamlFull);
    const auto readFull = docFull.ReadLevel("mars_city1");
    Expect(readFull.present && readFull.hasLights &&
               readFull.lights.size() == mcLights.size() &&
               HasSavedStandardLightsBlock(readFull.lights),
           "qray.lights.yaml round-trip preserves all mars_city1 standard 'light' entries");

    const std::string yamlEmpty =
        RenderEditorLevelSection("mars_city1", EditorLevelSky{}, EditorLevelFog{}, {}, true);
    EditorLevelDocument docEmpty;
    docEmpty.LoadFromText(yamlEmpty);
    const auto readEmpty = docEmpty.ReadLevel("mars_city1");
    Expect(readEmpty.present && readEmpty.hasLights && readEmpty.lights.empty() &&
               HasSavedStandardLightsBlock(readEmpty.lights),
           "explicit empty lights: [] block marks HasSavedStandardLightsBlock == true");
}

int ExportLightsYamlCli(const std::string &gameDir, const std::string &procAssetPath,
                        const std::string &outYamlPath)
{
    EditorAssetSource assets;
    MountEditorGameDirectory(assets, gameDir);

    std::vector<uint8_t> procBytes;
    if (!assets.ReadFile(procAssetPath, procBytes))
    {
        std::cerr << "ERROR: unable to read '" << procAssetPath << "' from '" << gameDir << "'\n";
        return 1;
    }

    EditorScene scene;
    EditorSceneLoadOptions opts;
    opts.assets = &assets;
    opts.parseBspLights = false;
    std::string err;
    if (!LoadD3ProcSceneMemory(procBytes, procAssetPath, scene, err, opts))
    {
        std::cerr << "ERROR: LoadD3ProcSceneMemory failed: " << err << "\n";
        return 1;
    }

    std::vector<EditorLight> lights;
    if (!ExtractD3ProcLightsMemory(procBytes, procAssetPath, scene, lights, err, opts))
    {
        std::cerr << "ERROR: ExtractD3ProcLightsMemory failed: " << err << "\n";
        return 1;
    }

    const std::vector<EditorLevelLight> levelLights = ConvertEditorLightsToLevelLights(lights);

    std::string baseKey = std::filesystem::path(procAssetPath).stem().string();
    for (char &ch : baseKey)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    const std::string section = RenderEditorLevelSection(baseKey, EditorLevelSky{},
                                                         EditorLevelFog{}, levelLights, true);
    const std::string docText = "# QuakeRay Doom 3 Lights\n" + section;
    if (!WriteEditorFile(outYamlPath, docText, err))
    {
        std::cerr << "ERROR: WriteEditorFile('" << outYamlPath << "') failed: " << err << "\n";
        return 1;
    }
    std::cout << "Exported " << levelLights.size() << " standard 'light' entries for '" << baseKey
              << "' -> " << outYamlPath << "\n";
    return 0;
}

void RunFakeLightFlareFilterTests()
{
    std::cout << "\n=== Fake Light Flare & Quadratic Fallback Filter Tests ===\n";

    // 1. Synthetic .mtr deform classification
    const std::string mtrText = R"(
textures/sfx/test_flare {
    translucent
    deform flare 16
    {
        blend add
        map _quadratic
    }
}
textures/sfx/defaultflare {
    deform sprite
    {
        blend add
        map textures/sfx/defaultflare.tga
    }
}
models/weapons/test_fireball {
    deform sprite
    {
        blend add
        map models/weapons/test_fireball.tga
    }
}
)";
    D3MaterialLibrary matLib;
    Expect(matLib.ParseMtrBuffer(mtrText.data(), mtrText.size()),
           "parse synthetic deform flare/sprite .mtr");

    const D3MaterialDef *flareDef = matLib.Find("textures/sfx/test_flare");
    const D3MaterialDef *defFlare = matLib.Find("textures/sfx/defaultflare");
    const D3MaterialDef *fireDef = matLib.Find("models/weapons/test_fireball");
    Expect(flareDef && flareDef->isFlareDeform && flareDef->IsFakeLightFlare(),
           "deform flare material classified as IsFakeLightFlare");
    Expect(defFlare && defFlare->isSpriteDeform && defFlare->IsFakeLightFlare(),
           "textures/sfx/defaultflare deform sprite classified as IsFakeLightFlare");
    Expect(fireDef && fireDef->isSpriteDeform && !fireDef->IsFakeLightFlare(),
           "real weapon/particle sprite NOT filtered as fake light flare");

    // 2. _quadratic built-in radial quadratic falloff decoder
    EditorAssetSource dummyAssets;
    std::vector<uint8_t> quadRgba;
    uint32_t qw = 0, qh = 0;
    std::string qResolved;
    const bool quadOk =
        LoadD3ImageFromAssets(&dummyAssets, "_quadratic", quadRgba, qw, qh, qResolved);
    const size_t tl = 0u;
    const size_t tr = 31u * 4u;
    const size_t bl = (31u * 32u) * 4u;
    const size_t br = (31u * 32u + 31u) * 4u;
    const size_t mid = (16u * 32u + 16u) * 4u;
    Expect(quadOk && qw == 32u && qh == 32u && quadRgba.size() == 32u * 32u * 4u &&
               quadRgba[mid] > 240u && quadRgba[tl] == 0u && quadRgba[tr] == 0u &&
               quadRgba[bl] == 0u && quadRgba[br] == 0u,
           "_quadratic decodes as 32x32 radial falloff (bright center, zero corners)");

    // 3. Real Doom 3 mars_city1 with includeInlineSubmodels = true (editor mode)
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }

    EditorAssetSource assets;
    MountEditorGameDirectory(assets, d3Base.string());
    std::vector<uint8_t> mcBytes;
    if (!assets.ReadFile("maps/game/mars_city1.proc", mcBytes))
    {
        Expect(false, "read mars_city1.proc for fake flare filter test");
        return;
    }

    EditorScene scene;
    EditorSceneLoadOptions opts;
    opts.assets = &assets;
    opts.includeInlineSubmodels = true;
    opts.parseBspLights = false;
    std::string err;
    Expect(LoadD3ProcSceneMemory(mcBytes, "maps/game/mars_city1.proc", scene, err, opts),
           "LoadD3ProcSceneMemory mars_city1 with includeInlineSubmodels=true");

    auto isBlockedFlareName = [](const std::string &n) -> bool
    {
        return n == "textures/sfx/flare" || n == "textures/sfx/flaresizeable" ||
               n == "textures/sfx/defaultflare";
    };

    size_t leakedSurfaceFlares = 0;
    size_t leakedOverlayFlares = 0;
    bool hasSterLight = false;
    bool hasStrip3 = false;
    bool hasStrip6Break = false;
    bool hasAlphabet4 = false;
    bool hasStain01 = false;

    for (const EditorSurface &s : scene.surfaces)
    {
        if (isBlockedFlareName(s.textureName))
        {
            ++leakedSurfaceFlares;
        }
        if (s.textureName == "textures/base_light/sterlightdecal" && !s.faces.empty())
        {
            hasSterLight = true;
        }
        if (s.textureName == "textures/base_light/striplight3" && !s.faces.empty())
        {
            hasStrip3 = true;
        }
        if (s.textureName == "textures/base_light/striplight6_break" && !s.faces.empty())
        {
            hasStrip6Break = true;
        }
        if (s.textureName == "textures/decals/alphabet4" && !s.isOverlayOnly &&
            s.kind == EditorSurfaceKind::Fence && !s.faces.empty())
        {
            hasAlphabet4 = true;
        }
    }
    for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
    {
        if (isBlockedFlareName(ov.shaderName))
        {
            ++leakedOverlayFlares;
        }
        if (ov.shaderName == "textures/decals/stain01")
        {
            hasStain01 = true;
        }
    }

    Expect(leakedSurfaceFlares == 0u && leakedOverlayFlares == 0u,
           "mars_city1 editor scene contains ZERO flare/flaresizeable/defaultflare quads");
    Expect(hasSterLight && hasStrip3 && hasStrip6Break,
           "mars_city1 real pickable lamp fixtures (sterlightdecal/striplight3/striplight6_break) present with faces");
    Expect(hasAlphabet4 && hasStain01,
           "mars_city1 real alphabet4 (traced Fence cutout) and stain01 (overlaySurface) present");
}

bool RayTriangleIntersectTest(const float origin[3], const float dir[3], const float a[3],
                              const float b[3], const float c[3], float &outDist)
{
    const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    const float e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
    const float pvec[3] = {
        dir[1] * e2[2] - dir[2] * e2[1],
        dir[2] * e2[0] - dir[0] * e2[2],
        dir[0] * e2[1] - dir[1] * e2[0],
    };
    const float det = e1[0] * pvec[0] + e1[1] * pvec[1] + e1[2] * pvec[2];
    if (std::fabs(det) < 1e-9f)
    {
        return false;
    }
    const float inv = 1.0f / det;
    const float tvec[3] = { origin[0] - a[0], origin[1] - a[1], origin[2] - a[2] };
    const float u = (tvec[0] * pvec[0] + tvec[1] * pvec[1] + tvec[2] * pvec[2]) * inv;
    if (u < 0.0f || u > 1.0f)
    {
        return false;
    }
    const float qvec[3] = {
        tvec[1] * e1[2] - tvec[2] * e1[1],
        tvec[2] * e1[0] - tvec[0] * e1[2],
        tvec[0] * e1[1] - tvec[1] * e1[0],
    };
    const float v = (dir[0] * qvec[0] + dir[1] * qvec[1] + dir[2] * qvec[2]) * inv;
    if (v < 0.0f || u + v > 1.0f)
    {
        return false;
    }
    const float dist = (e2[0] * qvec[0] + e2[1] * qvec[1] + e2[2] * qvec[2]) * inv;
    if (dist <= 0.0f)
    {
        return false;
    }
    outDist = dist;
    return true;
}

bool PickSceneFaceForTest(const EditorScene &scene, const float origin[3], const float dir[3],
                          const EditorMaterialTable &materials, int32_t &outSurface,
                          float &outDistance)
{
    outSurface = -1;
    outDistance = 0.0f;
    for (size_t s = 0; s < scene.surfaces.size(); ++s)
    {
        const EditorSurface &surf = scene.surfaces[s];
        if (!materials.For(surf).enabled)
        {
            continue;
        }
        for (const EditorSurfaceFace &face : surf.faces)
        {
            if (face.positions.size() < 3u)
            {
                continue;
            }
            const float *hub = face.positions[0].data;
            for (size_t k = 1u; k + 1u < face.positions.size(); ++k)
            {
                float dist = 0.0f;
                if (RayTriangleIntersectTest(origin, dir, hub, face.positions[k].data,
                                             face.positions[k + 1u].data, dist) &&
                    (outSurface < 0 || dist < outDistance))
                {
                    outSurface = static_cast<int32_t>(s);
                    outDistance = dist;
                }
            }
        }
    }
    return outSurface >= 0;
}

void RunEditableDecalOverlayTests()
{
    std::cout << "\n--- Running Editable Decal & Overlay Tests ---\n";

    // 1. Synthetic coplanar decal on wall: pickable proxy + stage metadata + enable toggle + RayProbe ignore
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "d3_editable_decal_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "materials", ec);
    std::filesystem::create_directories(tmpDir / "maps", ec);
    std::filesystem::create_directories(tmpDir / "textures/test", ec);
    std::filesystem::create_directories(tmpDir / "textures/decals", ec);

    const std::vector<uint8_t> wallTga = BuildSyntheticSolidTga2x2(180u, 180u, 180u);
    const std::vector<uint8_t> signTga = BuildSyntheticSolidTga2x2(255u, 200u, 40u);
    WriteFileBytes(tmpDir / "textures/test/wall_d.tga", wallTga.data(), wallTga.size());
    WriteFileBytes(tmpDir / "textures/decals/sign_d.tga", signTga.data(), signTga.size());

    const std::string mtrText = R"(
textures/test/wall
{
    diffusemap textures/test/wall_d
}
textures/decals/sign
{
    DECAL_MACRO
    translucent
    {
        blend add
        map textures/decals/sign_d
    }
}
)";
    WriteFileBytes(tmpDir / "materials/test_decal.mtr", mtrText.data(), mtrText.size());

    // Wall quad at Z=0 [0..64, 0..64], coplanar decal quad at Z=0 [16..48, 16..48] (both CW -> +Z)
    const std::string procText = R"(mapProcFile003

model { "_area0" 2
  { "textures/test/wall" 4 6
    ( 0 0 0 0 0 0 0 1 ) ( 0 64 0 0 1 0 0 1 ) ( 64 64 0 1 1 0 0 1 ) ( 64 0 0 1 0 0 0 1 )
    0 1 2 0 2 3
  }
  { "textures/decals/sign" 4 6
    ( 16 16 0 0 0 0 0 1 ) ( 16 48 0 0 1 0 0 1 ) ( 48 48 0 1 1 0 0 1 ) ( 48 16 0 1 0 0 0 1 )
    0 1 2 0 2 3
  }
}

interAreaPortals { 1 0 }

nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
    WriteFileBytes(tmpDir / "maps/test_editable_decal.proc", procText.data(), procText.size());

    EditorAssetSource synAssets;
    synAssets.AddDirectory(tmpDir.string());
    EditorScene synScene;
    EditorSceneLoadOptions synOpts;
    synOpts.assets = &synAssets;
    synOpts.parseBspLights = false;
    std::string synErr;
    Expect(LoadD3ProcSceneMemory(
               std::vector<uint8_t>(procText.begin(), procText.end()),
               "maps/test_editable_decal.proc", synScene, synErr, synOpts),
           "synthetic coplanar decal .proc loads cleanly");

    const EditorSurface *signSurf = nullptr;
    const EditorSurface *wallSurf = nullptr;
    for (const EditorSurface &s : synScene.surfaces)
    {
        if (s.textureName == "textures/decals/sign")
        {
            signSurf = &s;
        }
        else if (s.textureName == "textures/test/wall")
        {
            wallSurf = &s;
        }
    }
    const EditorOverlaySurface *signOv =
        (!synScene.overlaySurfaces.empty() &&
         synScene.overlaySurfaces[0].shaderName == "textures/decals/sign")
            ? &synScene.overlaySurfaces[0]
            : nullptr;
    const EditorTexture *signTex =
        (signSurf && signSurf->texture >= 0 &&
         static_cast<size_t>(signSurf->texture) < synScene.textures.size())
            ? &synScene.textures[static_cast<size_t>(signSurf->texture)]
            : nullptr;

    Expect(signOv != nullptr && signOv->stages.size() == 1u && signOv->baseStageIndex == 0u,
           "synthetic decal emits EditorOverlaySurface with baseStageIndex=0");
    Expect(signSurf != nullptr && signSurf->isOverlayOnly && !signSurf->faces.empty() &&
               wallSurf != nullptr && !wallSurf->isOverlayOnly,
           "synthetic decal emits isOverlayOnly=true pick proxy alongside traced wall");
    Expect(signTex != nullptr && signTex->isNonTracedOverlay &&
               signTex->shaderStages.size() == 1u && signTex->baseStageIndex == 0u,
           "synthetic decal EditorTexture carries isNonTracedOverlay + shaderStages[0]");

    EditorMaterialTable synMats;
    synMats.Rebuild(synScene);
    const int32_t signMatIdx = synMats.IndexOf("textures/decals/sign");
    Expect(signMatIdx >= 0, "EditorMaterialTable::Rebuild includes isOverlayOnly decal material");

    const float rayOrigin[3] = { 32.0f, 32.0f, 16.0f };
    const float rayDir[3] = { 0.0f, 0.0f, -1.0f };
    int32_t hitSurf = -1;
    float hitDist = 0.0f;
    Expect(PickSceneFaceForTest(synScene, rayOrigin, rayDir, synMats, hitSurf, hitDist) &&
               hitSurf >= 0 &&
               synScene.surfaces[static_cast<size_t>(hitSurf)].textureName == "textures/decals/sign",
           "Pick ray hits coplanar decal proxy BEFORE wall when enabled == true");

    if (signMatIdx >= 0)
    {
        synMats.At(static_cast<size_t>(signMatIdx)).enabled = false;
    }
    Expect(PickSceneFaceForTest(synScene, rayOrigin, rayDir, synMats, hitSurf, hitDist) &&
               hitSurf >= 0 &&
               synScene.surfaces[static_cast<size_t>(hitSurf)].textureName == "textures/test/wall",
           "Pick ray passes through to wall behind decal when enabled == false");

    D3SceneProbeHit probeSlow, probeFast;
    D3SceneRayAccelerator synAccel;
    BuildD3SceneRayAccelerator(synScene, synAccel);
    Expect(ProbeD3EditorSceneRay(synScene, rayOrigin, rayDir, 1024.0f, probeSlow) &&
               probeSlow.textureName == "textures/test/wall" &&
               ProbeD3EditorSceneRayFast(synScene, synAccel, rayOrigin, rayDir, 1024.0f, probeFast, false) &&
               probeFast.textureName == "textures/test/wall",
           "ProbeD3EditorSceneRay and Fast ignore isOverlayOnly proxy and hit traced wall");

    EditorMaterialsDocument yamlDoc;
    Expect(yamlDoc.LoadFromText(
               "qray_materials:\n"
               "  - name: textures/decals/sign\n"
               "    enabled: false\n"
               "    base_factor: 0.5\n"
               "    disabled_stages: 1\n"),
           "load synthetic qray_materials yaml");
    EditorMaterialParams docParams;
    Expect(yamlDoc.ReadMaterial("textures/decals/sign", docParams) && !docParams.enabled &&
               std::fabs(docParams.baseFactor - 0.5f) < 1e-4f && docParams.disabledStagesMask == 1u,
           "EditorMaterialsDocument::ReadMaterial decodes enabled/base_factor/disabled_stages on decal");

    std::filesystem::remove_all(tmpDir, ec);

    // 2. Real mars_city1.proc validation
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }

    EditorAssetSource d3Assets;
    MountEditorGameDirectory(d3Assets, d3Base.string());
    std::vector<uint8_t> mcBytes;
    if (!d3Assets.ReadFile("maps/game/mars_city1.proc", mcBytes))
    {
        Expect(false, "read mars_city1.proc for editable decal test");
        return;
    }

    EditorScene mcScene;
    EditorSceneLoadOptions mcOpts;
    mcOpts.assets = &d3Assets;
    mcOpts.includeInlineSubmodels = true;
    mcOpts.parseBspLights = false;
    std::string mcErr;
    Expect(LoadD3ProcSceneMemory(mcBytes, "maps/game/mars_city1.proc", mcScene, mcErr, mcOpts),
           "LoadD3ProcSceneMemory mars_city1 (editable decal suite)");

    size_t mcTracedCount = 0;
    size_t mcProxyCount = 0;
    bool allProxiesHaveFaces = true;
    const EditorSurface *alpha4Surf = nullptr;
    const EditorSurface *stain01Surf = nullptr;
    for (const EditorSurface &s : mcScene.surfaces)
    {
        if (s.isOverlayOnly)
        {
            ++mcProxyCount;
            if (s.faces.empty())
            {
                allProxiesHaveFaces = false;
            }
        }
        else
        {
            ++mcTracedCount;
        }
        if (s.textureName == "textures/decals/alphabet4")
        {
            alpha4Surf = &s;
        }
        else if (s.textureName == "textures/decals/stain01")
        {
            stain01Surf = &s;
        }
    }

    Expect(mcTracedCount >= 390u && mcProxyCount >= 10u && allProxiesHaveFaces,
           "mars_city1 strips leaked collision/remap tool surfaces while keeping traced world & decal proxies");

    const bool alpha4CutoutReady = [&]() -> bool
    {
        if (!alpha4Surf || alpha4Surf->isOverlayOnly || alpha4Surf->isCutoutUnderlay ||
            alpha4Surf->kind != EditorSurfaceKind::Fence || alpha4Surf->faces.empty() ||
            alpha4Surf->texture < 0 ||
            static_cast<size_t>(alpha4Surf->texture) >= mcScene.textures.size())
        {
            return false;
        }
        return !mcScene.textures[static_cast<size_t>(alpha4Surf->texture)].isNonTracedOverlay;
    }();
    auto texReadyForOverlay = [&](const EditorSurface *surf) -> bool
    {
        if (!surf || !surf->isOverlayOnly || surf->faces.empty() || surf->texture < 0 ||
            static_cast<size_t>(surf->texture) >= mcScene.textures.size())
        {
            return false;
        }
        const EditorTexture &t = mcScene.textures[static_cast<size_t>(surf->texture)];
        return t.isNonTracedOverlay && !t.shaderStages.empty() && t.baseStageIndex == 0u;
    };
    Expect(alpha4CutoutReady && texReadyForOverlay(stain01Surf),
           "mars_city1 alphabet4 is traced lit Fence cutout and stain01 has isOverlayOnly proxy + shaderStages");

    EditorMaterialTable mcMats;
    mcMats.Rebuild(mcScene);
    const int32_t alpha4MatIdx = mcMats.IndexOf("textures/decals/alphabet4");
    const int32_t stain01MatIdx = mcMats.IndexOf("textures/decals/stain01");
    const bool zeroFlareMats =
        mcMats.IndexOf("textures/sfx/flare") < 0 &&
        mcMats.IndexOf("textures/sfx/flaresizeable") < 0 &&
        mcMats.IndexOf("textures/sfx/defaultflare") < 0;
    Expect(alpha4MatIdx >= 0 && stain01MatIdx >= 0 && zeroFlareMats,
           "mars_city1 EditorMaterialTable includes decals (alphabet4, stain01) and zero fake flares");

    auto testDecalPickPassThrough = [&](const EditorSurface *surf, int32_t matIdx,
                                        const char *matName, bool requireProbeIgnoreProxy) -> bool
    {
        if (surf == nullptr || matIdx < 0)
        {
            return false;
        }
        for (const EditorSurfaceFace &f : surf->faces)
        {
            if (f.positions.size() < 3u)
            {
                continue;
            }
            const float nx = f.normal[0];
            const float ny = f.normal[1];
            const float nz = f.normal[2];
            if ((nx * nx + ny * ny + nz * nz) < 0.5f)
            {
                continue;
            }
            const float cx =
                (f.positions[0].data[0] + f.positions[1].data[0] + f.positions[2].data[0]) *
                (1.0f / 3.0f);
            const float cy =
                (f.positions[0].data[1] + f.positions[1].data[1] + f.positions[2].data[1]) *
                (1.0f / 3.0f);
            const float cz =
                (f.positions[0].data[2] + f.positions[1].data[2] + f.positions[2].data[2]) *
                (1.0f / 3.0f);
            const float org[3] = { cx + nx * 16.0f, cy + ny * 16.0f, cz + nz * 16.0f };
            const float dir[3] = { -nx, -ny, -nz };

            int32_t pickedBefore = -1;
            float distBefore = 0.0f;
            if (!PickSceneFaceForTest(mcScene, org, dir, mcMats, pickedBefore, distBefore) ||
                pickedBefore < 0 ||
                mcScene.surfaces[static_cast<size_t>(pickedBefore)].textureName != matName)
            {
                continue;
            }

            mcMats.At(static_cast<size_t>(matIdx)).enabled = false;
            int32_t pickedAfter = -1;
            float distAfter = 0.0f;
            const bool hitBehind =
                PickSceneFaceForTest(mcScene, org, dir, mcMats, pickedAfter, distAfter) &&
                pickedAfter >= 0 &&
                mcScene.surfaces[static_cast<size_t>(pickedAfter)].textureName != matName;
            mcMats.At(static_cast<size_t>(matIdx)).enabled = true;
            if (!hitBehind)
            {
                continue;
            }

            if (requireProbeIgnoreProxy)
            {
                D3SceneProbeHit behindProbe;
                if (!ProbeD3EditorSceneRay(mcScene, org, dir, 1024.0f, behindProbe) ||
                    behindProbe.textureName == matName ||
                    mcScene.surfaces[behindProbe.surfaceIndex].isOverlayOnly)
                {
                    continue;
                }
            }
            return true;
        }
        return false;
    };

    Expect(testDecalPickPassThrough(alpha4Surf, alpha4MatIdx, "textures/decals/alphabet4", false),
           "mars_city1 real alphabet4 (+0.04u) picks before wall and passes through when disabled");
    Expect(testDecalPickPassThrough(stain01Surf, stain01MatIdx, "textures/decals/stain01", true),
           "mars_city1 real stain01 overlay picks before wall, passes through when disabled, and ProbeRay ignores proxy");
}

void RunInvisibleCollisionMeshFilterTests()
{
    std::cout << "\n--- Running Invisible Collision / Zero-Stage Filter Tests ---\n";

    // 1. Synthetic .mtr classification checks
    const std::string mtrText = R"(
textures/common/collision
{
    qer_editorimage textures/common/collision.tga
    noshadows
    collision
}
textures/common/clip_plusmovables
{
    qer_editorimage textures/common/clipplus.tga
    noimpact
    nonsolid
    noshadows
}
textures/gui/remap1
{
    qer_editorimage guisurfs/guisurfaceremap.tga
    discrete
}
textures/custom/empty_helper
{
    noshadows
}
textures/test/heat_haze
{
    translucent
    {
        vertexProgram heatHaze.vfp
        fragmentProgram heatHaze.vfp
        fragmentMap 0 _currentRender
    }
}
)";
    D3MaterialLibrary matLib;
    Expect(matLib.ParseMtrBuffer(mtrText.data(), mtrText.size()),
           "parse synthetic collision/remap/empty/heatHaze .mtr");

    const D3MaterialDef *colDef = matLib.Find("textures/common/collision");
    const D3MaterialDef *clipDef = matLib.Find("textures/common/clip_plusmovables");
    const D3MaterialDef *remapDef = matLib.Find("textures/gui/remap1");
    const D3MaterialDef *emptyDef = matLib.Find("textures/custom/empty_helper");
    const D3MaterialDef *hazeDef = matLib.Find("textures/test/heat_haze");
    const D3MaterialDef implicitDef = matLib.ResolveOrImplicit("models/custom/unlisted_prop");

    Expect(colDef && colDef->HasZeroRenderStages() && colDef->IsHelperNoDraw(),
           "textures/common/collision filtered as HasZeroRenderStages + IsHelperNoDraw");
    Expect(clipDef && clipDef->HasZeroRenderStages() && clipDef->IsHelperNoDraw(),
           "textures/common/clip_plusmovables filtered as HasZeroRenderStages + IsHelperNoDraw");
    Expect(remapDef && remapDef->HasZeroRenderStages() && remapDef->IsHelperNoDraw(),
           "textures/gui/remap1 filtered as HasZeroRenderStages + IsHelperNoDraw");
    Expect(emptyDef && emptyDef->HasZeroRenderStages() && emptyDef->IsHelperNoDraw(),
           "0-stage custom helper material filtered by HasZeroRenderStages + IsHelperNoDraw");
    Expect(hazeDef && hazeDef->hasAnyStageBlock && !hazeDef->HasZeroRenderStages() &&
               !hazeDef->IsHelperNoDraw(),
           "heatHaze with _currentRender stage block NOT misclassified as zero-stage helper");
    Expect(!implicitDef.HasZeroRenderStages() && !implicitDef.IsHelperNoDraw(),
           "implicit fallback texture material preserved (!IsHelperNoDraw)");

    // 2. Real Doom 3 & RoE (d3xp) model previews + level checks
    const std::filesystem::path d3Root = "/home/user/Games/Doom 3";
    const std::filesystem::path d3Base = d3Root / "base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }

    EditorAssetSource d3Assets;
    MountEditorGameDirectory(d3Assets, d3Base.string());
    if (std::filesystem::exists(d3Root / "d3xp" / "pak000.pk4"))
    {
        MountEditorGameDirectory(d3Assets, (d3Root / "d3xp").string());
    }

    auto checkPreviewClean = [&](const char *modelPath, const char *label)
    {
        EditorPreviewModel pm;
        std::string err;
        const bool ok = LoadEditorPreviewModel(modelPath, d3Assets, nullptr, pm, err);
        bool anyToolSection = false;
        if (!pm.frames.empty())
        {
            for (const EditorPreviewModelSection &sec : pm.frames[0].sections)
            {
                if (IsDoom3ToolNoDrawMaterialName(sec.materialName))
                {
                    anyToolSection = true;
                }
            }
        }
        bool anyToolTex = false;
        for (const EditorTexture &tex : pm.surfaceTextures)
        {
            if (IsDoom3ToolNoDrawMaterialName(tex.name))
            {
                anyToolTex = true;
            }
        }
        Expect(ok && !pm.frames.empty() && !pm.frames[0].indices.empty() &&
                   !pm.frames[0].sections.empty() && !anyToolSection && !anyToolTex,
               std::string(label) + ": loads visible geometry with ZERO collision/tool sections");
    };

    checkPreviewClean("models/mapobjects/filler/ktable.lwo", "real ktable.lwo preview");
    if (std::filesystem::exists(d3Root / "d3xp" / "pak000.pk4"))
    {
        checkPreviewClean("models/items/cell_ammo/d3xp_cells_large.lwo",
                          "real d3xp_cells_large.lwo preview");
    }

    for (const char *mapRel :
         { "maps/game/mars_city1.proc", "maps/game/mars_city2.proc", "maps/game/admin.proc" })
    {
        std::vector<uint8_t> bytes;
        if (!d3Assets.ReadFile(mapRel, bytes))
        {
            Expect(false, std::string("read ") + mapRel);
            continue;
        }
        EditorScene scene;
        EditorSceneLoadOptions opts;
        opts.assets = &d3Assets;
        opts.includeInlineSubmodels = true;
        opts.parseBspLights = false;
        std::string err;
        const bool ok = LoadD3ProcSceneMemory(bytes, mapRel, scene, err, opts);
        bool leakedHelper = false;
        for (const EditorSurface &s : scene.surfaces)
        {
            if (IsDoom3ToolNoDrawMaterialName(s.textureName))
            {
                leakedHelper = true;
            }
        }
        for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
        {
            if (IsDoom3ToolNoDrawMaterialName(ov.shaderName))
            {
                leakedHelper = true;
            }
        }
        EditorMaterialTable mats;
        mats.Rebuild(scene);
        const bool leakedInMatTable =
            mats.IndexOf("textures/common/collision") >= 0 ||
            mats.IndexOf("textures/common/clip_plusmovables") >= 0 ||
            mats.IndexOf("textures/gui/remap1") >= 0;
        Expect(ok && !leakedHelper && !leakedInMatTable,
               std::string(mapRel) + " (editor mode) ZERO collision/clip/remap helper surfaces");
    }
}

void RunEditorBrightnessAndSignCutoutParityTests()
{
    std::cout << "\n--- Running Editor Brightness & Lit Sign Cutout Parity Tests ---\n";

    // 1. config.cfg -> ApplyEditorConfigText -> BuildEditorFrameParams parity
    {
        EditorRenderSettings s{};
        EditorSunState sun{};
        const std::string cfgText = R"(
rt_truelight "1"
rt_emis_mapboost "30"
rt_emis_light_intensity "2"
rt_exposure_bias "0"
rt_tonemap "1"
rt_upscale_fsr4 "3"
rt_bloom_intensity "0.4"
rt_restir "1"
rt_restir_adaptive "1"
rt_restir_candidates "24"
rt_emissive_nee "1"
rt_model_lights "1"
rt_physical_sky "1"
rt_physical_sun "1"
rt_sky_sun "1"
rt_sky_sun_pitch "32.076"
rt_sky_sun_yaw "356.547"
)";
        const int applied = ApplyEditorConfigText(cfgText, s, sun);
        Expect(applied >= 16 && std::fabs(s.truelight - 1.0f) < 1e-4f &&
                   std::fabs(s.emissionMapBoost - 30.0f) < 1e-4f &&
                   std::fabs(s.emissionLightIntensity - 2.0f) < 1e-4f &&
                   std::fabs(s.exposureBias) < 1e-4f && s.tonemapType == QR_TONEMAP_MODE_Q2RTX &&
                   s.upscaleFsr4 == 3 && s.skyType == QR_SKY_TYPE_PROCEDURAL && sun.enabled &&
                   s.restirAdaptive && s.emissiveNee,
               "config.cfg ApplyEditorConfigText restores truelight=1, emisBoost=30, expBias=0, fsr4=3, restirAdaptive, emissiveNee, procedural sun");

        const float sunDir[3] = { 0.0f, 0.0f, -1.0f };
        const float moonDir[3] = { 0.0f, 0.0f, 1.0f };
        const float viewer[3] = { 0.0f, 0.0f, 0.0f };
        EditorFrameParams fp{};
        BuildEditorFrameParams(s, sunDir, moonDir, 0.0f, 16.0f, viewer, nullptr, fp);
        const float expectedMinLum = s.autoExposure ? 0.08f : 0.25f;
        Expect(std::fabs(fp.tonemap.minAdaptedLuminance - expectedMinLum) < 1e-6f &&
                   std::fabs(fp.textures.emissionMapBoost - 60.0f) < 1e-3f &&
                   fp.tonemap.tonemapType == QR_TONEMAP_MODE_Q2RTX &&
                   fp.illumination.restirAdaptive == 1u,
               "BuildEditorFrameParams preserves SDK minAdaptedLuminance (0.08/0.25), scaled emissionMapBoost=60, and restirAdaptive");
    }

    // 2. Dynamic mesh (func_static / .lwo) is_light DTAL emission test
    {
        EditorRenderSettings s{};
        s.truelight = 1.0f;
        s.modelLights = true;
        s.dtalModelBudget = 16;
        s.dtalModelMaxPolys = 8;
        s.emissionLightIntensity = 2.0f;

        EditorMaterialParams p{};
        p.enabled = true;
        p.luma = true;
        p.lightBrightness = 0.53f;

        EditorMaterialEmission em{};
        em.valid = true;
        em.uniform = true;
        em.mean = 1.0f;
        em.meanBase = 1.0f;
        em.color[0] = 0.8f;
        em.color[1] = 0.85f;
        em.color[2] = 0.9f;

        std::vector<QrVertex> verts(4);
        verts[0].position[0] = 0.0f;  verts[0].position[1] = 0.0f;  verts[0].position[2] = 64.0f;
        verts[1].position[0] = 64.0f; verts[1].position[1] = 0.0f;  verts[1].position[2] = 64.0f;
        verts[2].position[0] = 64.0f; verts[2].position[1] = 64.0f; verts[2].position[2] = 64.0f;
        verts[3].position[0] = 0.0f;  verts[3].position[1] = 64.0f; verts[3].position[2] = 64.0f;
        for (QrVertex &v : verts)
        {
            v.normal[2] = -1.0f;
        }
        verts[0].texCoord[0] = 0.0f; verts[0].texCoord[1] = 0.0f;
        verts[1].texCoord[0] = 1.0f; verts[1].texCoord[1] = 0.0f;
        verts[2].texCoord[0] = 1.0f; verts[2].texCoord[1] = 1.0f;
        verts[3].texCoord[0] = 0.0f; verts[3].texCoord[1] = 1.0f;
        const std::vector<uint32_t> indices = { 0, 1, 2, 0, 2, 3 };

        int32_t budget = s.dtalModelBudget;
        uint64_t nextId = 0x6000000000000000ull;
        EditorDynamicMeshDtalRequest req{};
        req.settings = &s;
        req.params = &p;
        req.lightMaterial = QR_NO_MATERIAL;
        req.emission = em;
        req.vertices = &verts;
        req.indices = &indices;
        req.cluster = 0u;
        req.budgetRemaining = &budget;
        req.nextUniqueId = &nextId;

        std::vector<EditorEmissiveLight> dynLights;
        BuildEditorDynamicMeshAreaLights(req, dynLights);
        Expect(!dynLights.empty() && dynLights[0].power > 0.0f && budget < s.dtalModelBudget,
               "BuildEditorDynamicMeshAreaLights emits non-empty positive area lights for dynamic is_light surfaces");

        // 2b. Projector + light shafts preservation on sterlightdecal-style soffit fixture
        EditorMaterialParams proj{};
        proj.enabled = true;
        proj.luma = true;
        proj.lightBrightness = 0.96f;
        proj.lightFocus = 60.0f;
        proj.lightFocusSoft = 57.8f;
        proj.lightProjector = true;
        proj.lightShafts = true;
        proj.lightShaftsPower = 0.27f;
        proj.lightShaftsDistance = 10.0f;

        int32_t projBudget = s.dtalModelBudget;
        uint64_t projId = 0x6000000000000100ull;
        EditorDynamicMeshDtalRequest projReq = req;
        projReq.params = &proj;
        projReq.budgetRemaining = &projBudget;
        projReq.nextUniqueId = &projId;
        std::vector<EditorEmissiveLight> projLights;
        BuildEditorDynamicMeshAreaLights(projReq, projLights);
        Expect(!projLights.empty() && projLights[0].info.projector > 0.5f &&
                   projLights[0].info.angleOuter > 0.0f && projLights[0].info.lightShafts == 1u &&
                   std::fabs(projLights[0].info.lightShaftsPower - 0.27f) < 1e-3f &&
                   std::fabs(projLights[0].info.lightShaftsDistance - 10.0f) < 1e-3f,
               "BuildEditorDynamicMeshAreaLights preserves projector focus & light shafts on sterlightdecal");

        // 2c. EditorSurfaceUsesDtalLighting gating for isLightFixtureNoShadow fixtures
        Expect(EditorSurfaceUsesDtalLighting(1.0f, proj) && proj.lightBrightness > 0.0f,
               "EditorSurfaceUsesDtalLighting enables authored DTAL sterlightdecal when truelight=1");
        Expect(!EditorSurfaceUsesDtalLighting(0.0f, proj),
               "EditorSurfaceUsesDtalLighting disables authored DTAL when truelight=0");
        EditorMaterialParams nonDtalBulb{};
        nonDtalBulb.enabled = true;
        nonDtalBulb.luma = false;
        Expect(!EditorSurfaceUsesDtalLighting(1.0f, nonDtalBulb),
               "EditorSurfaceUsesDtalLighting keeps legacy bulb03 rasterized when luma=false");
    }

    // 3. IsLitDiffuseCutoutDecal classification matrix on real Doom 3 materials
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }

    EditorAssetSource d3Assets;
    MountEditorGameDirectory(d3Assets, d3Base.string());
    const auto matLib = GetCachedD3MaterialLibrary(&d3Assets);
    if (!matLib)
    {
        Expect(false, "load D3MaterialLibrary for IsLitDiffuseCutoutDecal matrix");
        return;
    }

    for (const char *litSignMat : { "textures/decals/alphabet4", "textures/decals/arrow1",
                                    "textures/decals/military_logo", "textures/decals/mixom1",
                                    "textures/decals/sentry_spot" })
    {
        const D3MaterialDef *def = matLib->Find(litSignMat);
        Expect(def != nullptr && def->IsLitDiffuseCutoutDecal() && !def->IsOverlayOnly(),
               std::string(litSignMat) + " classifies as IsLitDiffuseCutoutDecal && !IsOverlayOnly");
    }
    for (const char *nonCutoutMat :
         { "textures/decals/stain01", "textures/decals/glass_crack1",
           "textures/decals/p_inspirational", "textures/decals/fanvent",
           "textures/decals/military_logo2", "textures/hell/pentastic1_spectrum" })
    {
        const D3MaterialDef *def = matLib->Find(nonCutoutMat);
        Expect(def != nullptr && !def->IsLitDiffuseCutoutDecal(),
               std::string(nonCutoutMat) + " is NOT misclassified as IsLitDiffuseCutoutDecal");
    }
}

void RunImmutableFuncStaticTests()
{
    std::cout << "=== Immutable func_static Baking Tests ===\n";

    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "qray_d3_static_bake_test_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    const std::vector<uint8_t> whiteTga = BuildSyntheticSolidTga2x2(200u, 200u, 200u);
    WriteFileBytes(tmpDir / "textures/test/bake_common.tga", whiteTga.data(), whiteTga.size());

    const std::string mtrText = R"(
textures/test/mat_area
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_inline
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_bound
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_hidden
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_startoff
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_targeted
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_scripted
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_black_noparm
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_gui
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_skin
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_shaderparm
{
    diffusemap textures/test/bake_common.tga
}
textures/test/mat_mover
{
    diffusemap textures/test/bake_common.tga
}
textures/test/brick
{
    diffusemap textures/test/bake_common.tga
}
)";
    WriteFileBytes(tmpDir / "materials/static_bake.mtr", mtrText.data(), mtrText.size());

    const std::vector<uint8_t> lwoBytes = BuildSyntheticLwoBoxFace();
    WriteFileBytes(tmpDir / "models/test/quad.lwo", lwoBytes.data(), lwoBytes.size());

    const std::string scriptText = R"(
void main()
{
    $scripted_prop.hide();
}
)";
    WriteFileBytes(tmpDir / "script/map_test_static_bake.script", scriptText.data(),
                   scriptText.size());

    auto makeTriModel = [](const char *name, const char *mat, float z) -> std::string
    {
        return std::string("model { \"") + name + "\" 1\n  { \"" + mat + "\" 3 3\n" +
               "    ( 0 0 " + std::to_string(int(z)) + " 0 0 0 0 1 ) " +
               "( 0 16 " + std::to_string(int(z)) + " 0 1 0 0 1 ) " +
               "( 16 0 " + std::to_string(int(z)) + " 1 0 0 0 1 )\n" +
               "    0 1 2\n  }\n}\n\n";
    };

    std::string procText = "mapProcFile003\n\n";
    procText += makeTriModel("_area0", "textures/test/mat_area", 0.0f);
    procText += makeTriModel("prop_inline", "textures/test/mat_inline", 4.0f);
    procText += makeTriModel("prop_bound", "textures/test/mat_bound", 8.0f);
    procText += makeTriModel("prop_hidden", "textures/test/mat_hidden", 12.0f);
    procText += makeTriModel("prop_startoff", "textures/test/mat_startoff", 16.0f);
    procText += makeTriModel("prop_targeted", "textures/test/mat_targeted", 20.0f);
    procText += makeTriModel("prop_scripted", "textures/test/mat_scripted", 24.0f);
    procText += makeTriModel("prop_black_noparm", "textures/test/mat_black_noparm", 28.0f);
    procText += makeTriModel("prop_gui", "textures/test/mat_gui", 32.0f);
    procText += makeTriModel("prop_skin", "textures/test/mat_skin", 36.0f);
    procText += makeTriModel("prop_shaderparm", "textures/test/mat_shaderparm", 40.0f);
    procText += makeTriModel("prop_mover", "textures/test/mat_mover", 44.0f);
    procText += "interAreaPortals { 1 0 }\n\nnodes { 1\n  ( 0 0 1 0 ) -1 0\n}\n";
    WriteFileBytes(tmpDir / "maps/test_static_bake.proc", procText.data(), procText.size());

    const std::string mapText = R"(
{
"classname" "worldspawn"
}
{
"classname" "info_player_start"
"origin" "8 8 0"
}
{
"classname" "func_static"
"name" "immutable_inline"
"model" "prop_inline"
"origin" "10 20 0"
"_color" "0.8 0.2 0.1"
}
{
"classname" "func_static"
"name" "immutable_lwo"
"model" "models/test/quad.lwo"
"origin" "40 50 0"
"angle" "90"
}
{
"classname" "func_static"
"name" "bound_prop"
"model" "prop_bound"
"origin" "0 0 0"
"bind" "mover_ent"
}
{
"classname" "func_static"
"name" "hidden_prop"
"model" "prop_hidden"
"origin" "0 0 0"
"hide" "1"
}
{
"classname" "func_static"
"name" "startoff_prop"
"model" "prop_startoff"
"origin" "0 0 0"
"start_off" "1"
}
{
"classname" "func_static"
"name" "targeted_prop"
"model" "prop_targeted"
"origin" "0 0 0"
}
{
"classname" "trigger_once"
"name" "trig1"
"target" "targeted_prop"
}
{
"classname" "func_static"
"name" "scripted_prop"
"model" "prop_scripted"
"origin" "0 0 0"
}
{
"classname" "func_static"
"name" "black_noparm_prop"
"model" "prop_black_noparm"
"origin" "0 0 0"
"_color" "0 0 0"
}
{
"classname" "func_static"
"name" "gui_prop"
"model" "prop_gui"
"origin" "0 0 0"
"gui" "guis/test.gui"
}
{
"classname" "func_static"
"name" "skin_prop"
"model" "prop_skin"
"origin" "0 0 0"
"skin" "skins/test"
}
{
"classname" "func_static"
"name" "shaderparm_prop"
"model" "prop_shaderparm"
"origin" "0 0 0"
"shaderparm3" "1"
}
{
"classname" "func_mover"
"name" "mover_ent"
"model" "prop_mover"
"origin" "0 0 0"
}
)";
    WriteFileBytes(tmpDir / "maps/test_static_bake.map", mapText.data(), mapText.size());

    EditorAssetSource assets;
    MountEditorGameDirectory(assets, tmpDir.string());
    std::vector<uint8_t> procBytes;
    Expect(assets.ReadFile("maps/test_static_bake.proc", procBytes),
           "read synthetic test_static_bake.proc");

    EditorSceneLoadOptions optsGame;
    optsGame.assets = &assets;
    optsGame.includeInlineSubmodels = false;
    optsGame.parseBspLights = false;

    EditorScene sceneGame;
    std::string err;
    Expect(LoadD3ProcSceneMemory(procBytes, "maps/test_static_bake.proc", sceneGame, err, optsGame),
           "LoadD3ProcSceneMemory test_static_bake (game includeInlineSubmodels=false)");

    auto hasSurfaceTex = [](const EditorScene &s, const char *tex) -> bool
    {
        for (const EditorSurface &surf : s.surfaces)
        {
            if (surf.textureName == tex && !surf.faces.empty())
            {
                return true;
            }
        }
        return false;
    };

    Expect(hasSurfaceTex(sceneGame, "textures/test/mat_area"),
           "game scene keeps _area0 worldspawn geometry");
    Expect(hasSurfaceTex(sceneGame, "textures/test/mat_inline"),
           "game scene bakes immutable inline func_static even with includeInlineSubmodels=false");
    Expect(hasSurfaceTex(sceneGame, "textures/test/brick"),
           "game scene bakes immutable .lwo func_static even with includeInlineSubmodels=false");
    Expect(!hasSurfaceTex(sceneGame, "textures/test/mat_bound") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_hidden") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_startoff") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_targeted") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_scripted") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_black_noparm") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_gui") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_skin") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_shaderparm") &&
               !hasSurfaceTex(sceneGame, "textures/test/mat_mover"),
           "dynamic func_static variants and func_mover stay unbaked");

    std::vector<D3BakedStaticEntity> baked;
    Expect(ExtractD3ImmutableStaticEntitiesMemory(procBytes, "maps/test_static_bake.proc",
                                                  optsGame, baked) &&
               baked.size() == 2u,
           "ExtractD3ImmutableStaticEntitiesMemory returns exactly the 2 baked entities");

    const float identRot[3][3] = {
        { 1.0f, 0.0f, 0.0f },
        { 0.0f, 1.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f },
    };
    const float yaw90Rot[3][3] = {
        { 0.0f, 1.0f, 0.0f },
        { -1.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f },
    };
    const float posInline[3] = { 10.0f, 20.0f, 0.0f };
    const float posLwo[3] = { 40.0f, 50.0f, 0.0f };
    const float posMoved[3] = { 45.0f, 50.0f, 0.0f };
    Expect(IsBakedD3EntityMatch(baked, posInline, identRot),
           "IsBakedD3EntityMatch matches baked inline func_static transform");
    Expect(IsBakedD3EntityMatch(baked, posLwo, yaw90Rot),
           "IsBakedD3EntityMatch matches baked rotated .lwo func_static transform");
    Expect(!IsBakedD3EntityMatch(baked, posMoved, yaw90Rot),
           "IsBakedD3EntityMatch rejects displaced position");
    Expect(!IsBakedD3EntityMatch(baked, posLwo, identRot),
           "IsBakedD3EntityMatch rejects mismatched rotation matrix");

    EditorSceneLoadOptions optsEditor = optsGame;
    optsEditor.includeInlineSubmodels = true;
    EditorScene sceneEditor;
    Expect(LoadD3ProcSceneMemory(procBytes, "maps/test_static_bake.proc", sceneEditor, err,
                                 optsEditor) &&
               hasSurfaceTex(sceneEditor, "textures/test/mat_bound") &&
               hasSurfaceTex(sceneEditor, "textures/test/mat_mover"),
           "editor includeInlineSubmodels=true behavior preserved");

    std::filesystem::remove_all(tmpDir, ec);

    // Narrower .script filtering, #include recursion, comment skipping, and .map namespace matching
    {
        const std::filesystem::path tmpNarrow =
            std::filesystem::temp_directory_path() / "d3_narrow_script_test";
        std::filesystem::remove_all(tmpNarrow, ec);

        WriteFileBytes(tmpNarrow / "textures/test/bake_common.tga", whiteTga.data(), whiteTga.size());
        WriteFileBytes(tmpNarrow / "materials/narrow_bake.mtr", mtrText.data(), mtrText.size());

        const std::string otherScript = "void main() { $other_map_prop.hide(); }\n";
        WriteFileBytes(tmpNarrow / "script/map_other_level.script",
                       otherScript.data(), otherScript.size());

        const std::string incHelperScript = "void helper_fn() { $included_prop.hide(); }\n";
        WriteFileBytes(tmpNarrow / "script/inc_helper.script",
                       incHelperScript.data(), incHelperScript.size());

        const std::string commentedIncScript = "void ignored_fn() { $commented_inc_prop.hide(); }\n";
        WriteFileBytes(tmpNarrow / "script/commented_inc.script",
                       commentedIncScript.data(), commentedIncScript.size());

        const std::string compMapScript = R"(
#include "script/inc_helper.script"
// #include "script/commented_inc.script"
/*
#include "script/commented_inc.script"
$commented_line_prop.hide();
*/
void main()
{
    // $commented_line_prop.hide();
}
)";
        WriteFileBytes(tmpNarrow / "maps/test_narrow_bake.script",
                       compMapScript.data(), compMapScript.size());

        const std::string aliasScript = "namespace map_alias_ns { void setup() { $alias_ns_prop.hide(); } }\n";
        WriteFileBytes(tmpNarrow / "script/map_alias_ns.script",
                       aliasScript.data(), aliasScript.size());

        const std::string aliasSubScript = "namespace map_alias_ns { void lift() { $alias_sub_prop.hide(); } }\n";
        WriteFileBytes(tmpNarrow / "script/map_alias_ns_lift.script",
                       aliasSubScript.data(), aliasSubScript.size());

        const std::string aiMapScript = "void ai_fn() { $ai_npc_prop.hide(); }\n";
        WriteFileBytes(tmpNarrow / "script/ai_test_narrow_bake_npc.script",
                       aiMapScript.data(), aiMapScript.size());

        const std::string aiMonsterScript = "void monster_fn() { $ai_imp_prop.hide(); }\n";
        WriteFileBytes(tmpNarrow / "script/ai_monster_imp.script",
                       aiMonsterScript.data(), aiMonsterScript.size());

        const std::string mc1Script = "namespace map_marscity1 { void setup() { $mc1_prop.hide(); } }\n";
        WriteFileBytes(tmpNarrow / "script/map_marscity1.script",
                       mc1Script.data(), mc1Script.size());

        const std::string mc2Script = "namespace map_marscity2 { void setup() { $mc2_prop.hide(); } }\n";
        WriteFileBytes(tmpNarrow / "script/map_marscity2.script",
                       mc2Script.data(), mc2Script.size());

        std::string narrowProc = "mapProcFile003\n\n";
        narrowProc += makeTriModel("_area0", "textures/test/mat_area", 0.0f);
        narrowProc += makeTriModel("p_other", "textures/test/mat_inline", 4.0f);
        narrowProc += makeTriModel("p_inc", "textures/test/mat_inline", 8.0f);
        narrowProc += makeTriModel("p_cinc", "textures/test/mat_inline", 12.0f);
        narrowProc += makeTriModel("p_cline", "textures/test/mat_inline", 16.0f);
        narrowProc += makeTriModel("p_alias", "textures/test/mat_inline", 20.0f);
        narrowProc += makeTriModel("p_aliassub", "textures/test/mat_inline", 24.0f);
        narrowProc += makeTriModel("p_ainpc", "textures/test/mat_inline", 28.0f);
        narrowProc += makeTriModel("p_aiimp", "textures/test/mat_inline", 32.0f);
        narrowProc += "interAreaPortals { 1 0 }\n\nnodes { 1\n  ( 0 0 1 0 ) -1 0\n}\n";
        WriteFileBytes(tmpNarrow / "maps/test_narrow_bake.proc",
                       narrowProc.data(), narrowProc.size());

        const std::string narrowMap = R"(
{
"classname" "worldspawn"
}
{
"classname" "info_player_start"
"origin" "8 8 0"
}
{
"classname" "trigger_once"
"name" "trig_alias"
"call" "map_alias_ns::setup"
}
{
"classname" "func_static"
"name" "other_map_prop"
"model" "p_other"
"origin" "10 0 0"
}
{
"classname" "func_static"
"name" "included_prop"
"model" "p_inc"
"origin" "20 0 0"
}
{
"classname" "func_static"
"name" "commented_inc_prop"
"model" "p_cinc"
"origin" "30 0 0"
}
{
"classname" "func_static"
"name" "commented_line_prop"
"model" "p_cline"
"origin" "40 0 0"
}
{
"classname" "func_static"
"name" "alias_ns_prop"
"model" "p_alias"
"origin" "50 0 0"
}
{
"classname" "func_static"
"name" "alias_sub_prop"
"model" "p_aliassub"
"origin" "60 0 0"
}
{
"classname" "func_static"
"name" "ai_npc_prop"
"model" "p_ainpc"
"origin" "70 0 0"
}
{
"classname" "func_static"
"name" "ai_imp_prop"
"model" "p_aiimp"
"origin" "80 0 0"
}
)";
        WriteFileBytes(tmpNarrow / "maps/test_narrow_bake.map",
                       narrowMap.data(), narrowMap.size());

        std::string compactProc = "mapProcFile003\n\n";
        compactProc += makeTriModel("_area0", "textures/test/mat_area", 0.0f);
        compactProc += makeTriModel("p_mc1", "textures/test/mat_inline", 4.0f);
        compactProc += makeTriModel("p_mc2", "textures/test/mat_inline", 8.0f);
        compactProc += "interAreaPortals { 1 0 }\n\nnodes { 1\n  ( 0 0 1 0 ) -1 0\n}\n";
        WriteFileBytes(tmpNarrow / "maps/mars_city1.proc",
                       compactProc.data(), compactProc.size());

        const std::string compactMap = R"(
{
"classname" "worldspawn"
}
{
"classname" "func_static"
"name" "mc1_prop"
"model" "p_mc1"
"origin" "10 0 0"
}
{
"classname" "func_static"
"name" "mc2_prop"
"model" "p_mc2"
"origin" "20 0 0"
}
)";
        WriteFileBytes(tmpNarrow / "maps/mars_city1.map",
                       compactMap.data(), compactMap.size());

        EditorAssetSource narrowAssets;
        MountEditorGameDirectory(narrowAssets, tmpNarrow.string());

        EditorSceneLoadOptions narrowOpts;
        narrowOpts.assets = &narrowAssets;
        narrowOpts.includeInlineSubmodels = false;
        narrowOpts.parseBspLights = false;

        std::vector<uint8_t> narrowProcBytes;
        Expect(narrowAssets.ReadFile("maps/test_narrow_bake.proc", narrowProcBytes),
               "read synthetic test_narrow_bake.proc");
        std::vector<D3BakedStaticEntity> narrowBaked;
        Expect(ExtractD3ImmutableStaticEntitiesMemory(
                   narrowProcBytes, "maps/test_narrow_bake.proc", narrowOpts, narrowBaked),
               "ExtractD3ImmutableStaticEntitiesMemory succeeds for narrow script test");

        auto hasModel = [](const std::vector<D3BakedStaticEntity> &list, const char *m) -> bool {
            for (const D3BakedStaticEntity &b : list)
            {
                if (b.normalizedModel == m)
                {
                    return true;
                }
            }
            return false;
        };
        Expect(hasModel(narrowBaked, "p_other") &&
                   hasModel(narrowBaked, "p_cinc") &&
                   hasModel(narrowBaked, "p_cline") &&
                   hasModel(narrowBaked, "p_aiimp") &&
                   narrowBaked.size() == 4u,
               "unrelated map script, commented #include/token, and monster script do not block baking");
        Expect(!hasModel(narrowBaked, "p_inc") &&
                   !hasModel(narrowBaked, "p_alias") &&
                   !hasModel(narrowBaked, "p_aliassub") &&
                   !hasModel(narrowBaked, "p_ainpc"),
               "companion #include, .map call namespace, namespace_sub, and map AI script block baking");

        std::vector<uint8_t> compactProcBytes;
        Expect(narrowAssets.ReadFile("maps/mars_city1.proc", compactProcBytes),
               "read synthetic compact stem mars_city1.proc");
        std::vector<D3BakedStaticEntity> compactBaked;
        Expect(ExtractD3ImmutableStaticEntitiesMemory(
                   compactProcBytes, "maps/mars_city1.proc", narrowOpts, compactBaked) &&
                   compactBaked.size() == 1u &&
                   hasModel(compactBaked, "p_mc2") &&
                   !hasModel(compactBaked, "p_mc1"),
               "compact stem matches script/map_marscity1.script and ignores script/map_marscity2.script");

        std::filesystem::remove_all(tmpNarrow, ec);
    }

    // Optional read-only check against real Doom 3 mars_city1 if installed.
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        EditorAssetSource d3Assets;
        MountEditorGameDirectory(d3Assets, d3Base.string());
        std::vector<uint8_t> mcBytes;
        if (d3Assets.ReadFile("maps/game/mars_city1.proc", mcBytes))
        {
            EditorSceneLoadOptions mcOpts;
            mcOpts.assets = &d3Assets;
            mcOpts.includeInlineSubmodels = false;
            mcOpts.parseBspLights = false;
            std::vector<D3BakedStaticEntity> mcBaked;
            const bool okBaked = ExtractD3ImmutableStaticEntitiesMemory(
                mcBytes, "maps/game/mars_city1.proc", mcOpts, mcBaked);
            bool hasSkoverhang = false;
            for (const D3BakedStaticEntity &b : mcBaked)
            {
                if (b.normalizedModel.find("skoverhang") != std::string::npos)
                {
                    hasSkoverhang = true;
                    break;
                }
            }
            Expect(okBaked && mcBaked.size() > 400u && hasSkoverhang,
                   "mars_city1 bakes >400 immutable func_static entities incl. skoverhang");
        }
    }
}

void RunSurfaceOverrideCoordinateRemapTests()
{
    std::cout << "=== Surface Override Coordinate Remap Tests ===\n";

    EditorScene scene;
    auto addIsland = [&](const char *key, float x, float y, float z)
    {
        EditorSurfaceIsland isl;
        isl.islandKey = key;
        isl.center[0] = x;
        isl.center[1] = y;
        isl.center[2] = z;
        scene.surfaceIslands.push_back(std::move(isl));
    };
    addIsland("textures/base_light/skoverhang#99@100_-200_300", 100.2f, -199.8f, 300.1f);
    addIsland("textures/base_light/striplight3#12@500_600_700", 500.0f, 600.0f, 700.0f);
    addIsland("textures/base_light/striplight3#45@-10_20_30", -10.0f, 20.0f, 30.0f);
    addIsland("textures/base_light/exact#3@1_2_3", 1.0f, 2.0f, 3.0f);

    EditorSurfaceLevelState state;
    {
        EditorSurfaceGroup grp;
        grp.name = "lamp_off";
        grp.enabled = true;
        grp.allowDtal = false;
        state.groups.push_back(std::move(grp));
    }
    auto addOv = [&](const char *key, const char *group, bool hasEn, bool en, bool hasDtal,
                     bool dtal)
    {
        EditorSurfaceOverride ov;
        ov.key = key;
        ov.granularity = EditorSurfaceTargetGranularity::Island;
        ov.group = group;
        ov.hasEnabled = hasEn;
        ov.enabled = en;
        ov.hasAllowDtal = hasDtal;
        ov.allowDtal = dtal;
        state.overrides.push_back(std::move(ov));
    };
    addOv("textures/base_light/skoverhang#2@100_-200_300", "lamp_off", false, true, false, true);
    addOv("textures/base_light/striplight3#78@500_600_700", "", true, false, false, true);
    addOv("textures/base_light/exact#3@1_2_3", "", false, true, true, false);
    addOv("textures/base_light/far_away#1@9000_9000_9000", "", true, false, false, true);

    const size_t remapped = RemapD3SurfaceOverridesByCoordinate(scene, state, 2.5f);
    Expect(remapped == 2u &&
               state.overrides[0].key == "textures/base_light/skoverhang#99@100_-200_300" &&
               state.overrides[1].key == "textures/base_light/striplight3#12@500_600_700" &&
               state.overrides[2].key == "textures/base_light/exact#3@1_2_3" &&
               state.overrides[3].key == "textures/base_light/far_away#1@9000_9000_9000",
           "RemapD3SurfaceOverridesByCoordinate remaps stale island ordinals by prefix + coords");

    bool renderEn = true;
    bool dtalEn = true;
    const float pSk[3] = { 100.1f, -200.0f, 300.0f };
    Expect(ResolveD3SurfaceOverrideAtPosition(state, "textures/base_light/skoverhang", pSk, 2.5f,
                                               renderEn, dtalEn) &&
               renderEn && !dtalEn,
           "ResolveD3SurfaceOverrideAtPosition resolves group allowDtal=false for dynamic prop");

    const float pStrip[3] = { 500.5f, 599.5f, 700.0f };
    Expect(ResolveD3SurfaceOverrideAtPosition(state, "textures/base_light/striplight3", pStrip,
                                               2.5f, renderEn, dtalEn) &&
               !renderEn && !dtalEn,
           "ResolveD3SurfaceOverrideAtPosition resolves enabled=false culling for dynamic prop");

    const float pZero[3] = { 0.0f, 0.0f, 0.0f };
    Expect(!ResolveD3SurfaceOverrideAtPosition(state, "textures/base_light/striplight3", pZero,
                                                2.5f, renderEn, dtalEn) &&
               renderEn && dtalEn,
           "ResolveD3SurfaceOverrideAtPosition leaves distant unmatched prop enabled");

    D3SurfaceOverrideIndex ovIndex;
    BuildD3SurfaceOverrideIndex(state, ovIndex);
    bool idxRender = true;
    bool idxDtal = true;
    const bool m1 = ResolveD3SurfaceOverrideIndexed(ovIndex, "textures/base_light/skoverhang", pSk,
                                                   2.5f, idxRender, idxDtal);
    Expect(m1 && idxRender && !idxDtal,
           "ResolveD3SurfaceOverrideIndexed matches allowDtal=false");
    const bool m2 = ResolveD3SurfaceOverrideIndexed(ovIndex, "textures/base_light/striplight3",
                                                   pStrip, 2.5f, idxRender, idxDtal);
    Expect(m2 && !idxRender && !idxDtal,
           "ResolveD3SurfaceOverrideIndexed matches enabled=false");
    const bool m3 = ResolveD3SurfaceOverrideIndexed(ovIndex, "textures/base_light/striplight3",
                                                   pZero, 2.5f, idxRender, idxDtal);
    Expect(!m3 && idxRender && idxDtal,
           "ResolveD3SurfaceOverrideIndexed leaves distant unmatched prop enabled");
}

void RunDynamicUidAndFireflyPolicyTests()
{
    std::cout << "=== Dynamic UID & GI Firefly Policy Tests ===\n";

    const uint64_t s0 = ComputeD3DynamicSurfaceUid(10u, 3u);
    const uint64_t s1 = ComputeD3DynamicSurfaceUid(10u, 4u);
    const uint64_t s2 = ComputeD3DynamicSurfaceUid(11u, 3u);
    const uint64_t d0 = ComputeD3DynamicDtalUid(10u, 3u);
    const uint64_t d1 = ComputeD3DynamicDtalUid(11u, 3u);
    Expect(s0 != s1 && s0 != s2 && s0 != d0 && d0 != d1 &&
               ComputeD3DynamicSurfaceUid(10u, 3u) == s0 &&
               ComputeD3DynamicDtalUid(10u, 3u) == d0,
           "Dynamic surface & DTAL UIDs are deterministic and collision-free across entity/surface");

    D3DynamicEmissionPolicyInput base{};
    base.emitDynamicDtal = false;
    base.surfDtalEnabled = true;
    base.suppressColoredEmission = false;
    base.truelightEnabled = true;
    base.emissiveNeeEnabled = false;
    base.explicitDtal = false;
    base.hasUnauthoredAddOverlay = false;
    base.hasColorEmissive = false;
    base.hasAuthoredSelfEmission = true;
    base.isOverlayOnlyD3 = false;

    Expect(ShouldSetD3DynamicEmissionRayOnly(base),
           "Authored dynamic self-emission retains EMISSION_RAY_ONLY when unmasked");

    {
        auto p = base;
        p.hasUnauthoredAddOverlay = true;
        Expect(!ShouldSetD3DynamicEmissionRayOnly(p),
               "Un-authored _add overlay suppresses EMISSION_RAY_ONLY (anti-firefly)");
    }
    {
        auto p = base;
        p.hasAuthoredSelfEmission = false;
        Expect(!ShouldSetD3DynamicEmissionRayOnly(p),
               "Non-authored self-emission suppresses EMISSION_RAY_ONLY in truelight without NEE");
    }
    {
        auto p = base;
        p.surfDtalEnabled = false;
        Expect(!ShouldSetD3DynamicEmissionRayOnly(p),
               "Surface DTAL override disabled suppresses EMISSION_RAY_ONLY");
    }
    {
        auto p = base;
        p.emitDynamicDtal = true;
        Expect(!ShouldSetD3DynamicEmissionRayOnly(p),
               "Active DTAL emitter suppresses duplicate EMISSION_RAY_ONLY");
    }
    {
        auto p = base;
        p.suppressColoredEmission = true;
        Expect(!ShouldSetD3DynamicEmissionRayOnly(p),
               "Alpha/diffuse cutout cutout suppression clears EMISSION_RAY_ONLY");
    }
    {
        auto p = base;
        p.hasUnauthoredAddOverlay = true;
        p.emissiveNeeEnabled = true;
        Expect(ShouldSetD3DynamicEmissionRayOnly(p),
               "Emissive NEE mode re-enables EMISSION_RAY_ONLY sampling");
    }
}

void RunQrayParamRegistryCompletenessTests()
{
    std::cout << "=== Qray CVar Parameter Registry & Config Parity Tests ===\n";

    const auto &groups = GetQrayParamGroupMetas();
    const auto &registry = GetQrayParamRegistry();
    Expect(groups.size() == size_t(QrayParamGroup::Count) && groups.size() == 12u,
           "All 12 QrayParamGroup metadata entries present");
    Expect(registry.size() >= 170u, "QrayParamRegistry contains complete 1:1 editor parameter set");

    std::unordered_set<std::string> usedNames;
    std::unordered_set<std::string> usedCommands;
    for (const char *cmd : { "qray_help", "qray_groups", "qray_list", "qray_reset",
                             "qray_config", "qray_mat", "qray_light", "qray_surface_group",
                             "qray_stats", "qray_save_assets" })
    {
        usedCommands.insert(cmd);
    }

    for (const auto &g : groups)
    {
        const std::vector<const QrayParamDesc *> inGrp = GetQrayParamsInGroup(g.group);
        Expect(!inGrp.empty(), std::string("Group ") + g.name + " has at least one parameter");
        Expect(std::string_view(g.commandName).rfind("qray_", 0) == 0 &&
                   usedCommands.insert(g.commandName).second,
               std::string("Group command ") + g.commandName + " is unique");
    }

    std::unordered_set<std::string> usedEditorKeys;
    bool allNamesValid = true;
    bool allRoundTripsOk = true;
    std::string roundTripFailure;

    for (const QrayParamDesc &desc : registry)
    {
        const std::string name(desc.cvarName ? desc.cvarName : "");
        if (name.rfind("qray_", 0) != 0 || !usedNames.insert(name).second ||
            usedCommands.count(name) != 0u || FindQrayParamByName(name) != &desc)
        {
            allNamesValid = false;
            std::cerr << "[FAIL] Invalid/duplicate/colliding cvarName: " << name << "\n";
        }
        if (desc.editorKey && desc.editorKey[0] != '\0')
        {
            if (!usedEditorKeys.insert(desc.editorKey).second)
            {
                allNamesValid = false;
                std::cerr << "[FAIL] Duplicate editorKey: " << desc.editorKey << "\n";
            }
        }

        // Default round-trip
        QrayRuntimeBridgeState defState;
        const std::string defStr = FormatQrayParamDefaultValue(desc);
        QrayRuntimeBridgeState checkDef;
        if (!desc.parseAndApply || !desc.parseAndApply(defStr.c_str(), checkDef) ||
            !ValuesEqualForQrayParam(desc, defState, checkDef))
        {
            allRoundTripsOk = false;
            roundTripFailure = name + " default round-trip (" + defStr + ")";
        }

        // Non-default mutation round-trip
        std::string probe = "1";
        switch (desc.type)
        {
        case QrayParamType::Bool:
            probe = (defStr == "1") ? "0" : "1";
            break;
        case QrayParamType::Int:
        case QrayParamType::Enum:
        {
            const int cur = std::atoi(defStr.c_str());
            const int lo = int(std::lround(desc.minVal));
            const int hi = int(std::lround(desc.maxVal));
            const int alt = (cur != hi) ? hi : lo;
            probe = std::to_string(alt);
            break;
        }
        case QrayParamType::Float:
        {
            const double cur = std::atof(defStr.c_str());
            const double mid = 0.5 * (double(desc.minVal) + double(desc.maxVal));
            const double alt = (std::fabs(cur - mid) > 1e-3)
                                   ? mid
                                   : ((std::fabs(cur - desc.maxVal) > 1e-3) ? desc.maxVal
                                                                          : desc.minVal);
            probe = std::to_string(alt);
            break;
        }
        case QrayParamType::Vec3Color:
            probe = (defStr == "128 64 32") ? "64 128 192" : "128 64 32";
            break;
        case QrayParamType::Vec3Raw:
            probe = (defStr == "0.25 0.50 0.75") ? "0.15 0.35 0.55" : "0.25 0.50 0.75";
            break;
        case QrayParamType::String:
            probe = "verify_profile";
            break;
        }

        QrayRuntimeBridgeState mutState;
        if (!desc.parseAndApply(probe.c_str(), mutState))
        {
            allRoundTripsOk = false;
            roundTripFailure = name + " parse probe '" + probe + "'";
            continue;
        }
        const std::string formattedMut = desc.formatValue(mutState);
        QrayRuntimeBridgeState mutRoundTrip;
        if (!desc.parseAndApply(formattedMut.c_str(), mutRoundTrip) ||
            !ValuesEqualForQrayParam(desc, mutState, mutRoundTrip))
        {
            allRoundTripsOk = false;
            roundTripFailure = name + " mutated round-trip '" + formattedMut + "'";
        }
    }

    Expect(allNamesValid, "All qray_* param names and editorKeys are unique and non-colliding");
    Expect(allRoundTripsOk,
           allRoundTripsOk ? "All QrayParamDesc entries pass default + mutated round-trips"
                           : ("Round-trip failure: " + roundTripFailure));

    // Config serialization -> SDK ApplyEditorConfigText parity across groups
    EditorRenderSettings srcSet;
    EditorSunState srcSun;
    srcSet.truelight = 2.0f;
    srcSet.denoiser = 0.0f;
    srcSet.giLevel = 2.0f;
    srcSet.dtalClearance = 1.75f;
    srcSet.skyBrightness = 2.5f;
    srcSet.volumeType = 2;
    srcSet.tonemapType = 2; // ACES
    srcSet.upscaleFsr4 = 3; // Balanced
    srcSet.bloomIntensity = 0.22f;
    srcSet.waterSpeed = 3.5f;
    srcSet.normalMapStrength = 1.8f;
    srcSet.pauseWorld = true;
    srcSun.pitch = 42.5f;
    srcSun.yaw = 135.0f;

    const std::string cfgText = SerializeEditorSettingsToConfigText(srcSet, srcSun);
    EditorRenderSettings dstSet;
    EditorSunState dstSun;
    const int applied = ApplyEditorConfigText(cfgText, dstSet, dstSun);
    Expect(applied > 50 && std::fabs(dstSet.truelight - 2.0f) < 1e-4f &&
               std::fabs(dstSet.denoiser - 0.0f) < 1e-4f &&
               std::fabs(dstSet.giLevel - 2.0f) < 1e-4f &&
               std::fabs(dstSet.dtalClearance - 1.75f) < 1e-4f &&
               std::fabs(dstSet.skyBrightness - 2.5f) < 1e-4f &&
               dstSet.volumeType == 2 && dstSet.tonemapType == 2 && dstSet.upscaleFsr4 == 3 &&
               std::fabs(dstSet.bloomIntensity - 0.22f) < 1e-4f &&
               std::fabs(dstSet.waterSpeed - 3.5f) < 1e-4f &&
               std::fabs(dstSet.normalMapStrength - 1.8f) < 1e-4f && dstSet.pauseWorld &&
               std::fabs(dstSun.pitch - 42.5f) < 1e-3f &&
               std::fabs(dstSun.yaw - 135.0f) < 1e-3f,
           "SerializeEditorSettingsToConfigText -> ApplyEditorConfigText round-trip across groups");
}

void RunRigidInstancingHelperTests()
{
    std::cout << "\n=== Rigid Instancing & Local Mesh Cache Helper Tests ===\n";

    constexpr float kUnitsPerMeter = 40.0f;
    const float localQu[3] = { 12.5f, -7.25f, 34.0f };
    const float localM[3] = {
        localQu[0] / kUnitsPerMeter,
        localQu[1] / kUnitsPerMeter,
        localQu[2] / kUnitsPerMeter,
    };

    auto applyQrTransform = [](const QrTransform &t, const float p[3], float out[3])
    {
        for (int r = 0; r < 3; ++r)
        {
            out[r] = t.matrix[r][0] * p[0] + t.matrix[r][1] * p[1] + t.matrix[r][2] * p[2] +
                     t.matrix[r][3];
        }
    };

    auto checkMatrix = [&](const float m[16], const std::string &name)
    {
        const QrTransform qt = BuildD3InstancedTransformMeters(m, kUnitsPerMeter);
        float instWorldM[3]{};
        applyQrTransform(qt, localM, instWorldM);
        float worldQu[3]{};
        TransformD3Point(m, localQu, worldQu);
        const float maxErr = std::max({
            std::fabs(instWorldM[0] - worldQu[0] / kUnitsPerMeter),
            std::fabs(instWorldM[1] - worldQu[1] / kUnitsPerMeter),
            std::fabs(instWorldM[2] - worldQu[2] / kUnitsPerMeter),
        });
        Expect(maxErr < 1e-5f,
               "BuildD3InstancedTransformMeters parity (" + name + "): maxErr < 1e-5");
    };

    // Identity + translation (column-major)
    const float mIdentity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -1041.0f, -1160.0f, 256.0f, 1.0f,
    };
    checkMatrix(mIdentity, "identity+translation");

    // 90 deg yaw: x' = -y, y' = x, z' = z
    const float mYaw90[16] = {
        0.0f, 1.0f, 0.0f, 0.0f,
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        120.0f, -45.0f, 80.0f, 1.0f,
    };
    checkMatrix(mYaw90, "yaw90");

    // 90 deg pitch: x' = -z, y' = y, z' = x
    const float mPitch90[16] = {
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        -1.0f, 0.0f, 0.0f, 0.0f,
        10.0f, 20.0f, 30.0f, 1.0f,
    };
    checkMatrix(mPitch90, "pitch90");

    // 90 deg roll: x' = x, y' = -z, z' = y
    const float mRoll90[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, -1.0f, 0.0f, 0.0f,
        -300.0f, 500.0f, -12.0f, 1.0f,
    };
    checkMatrix(mRoll90, "roll90");

    // Oblique rotation with non-uniform positive scale + translation
    const float a = 0.6f;
    const float b = 0.8f;
    const float mOblique[16] = {
        1.5f * a, 1.5f * b, 0.0f, 0.0f,
        -0.75f * b, 0.75f * a, 0.0f, 0.0f,
        0.0f, 0.0f, 2.0f, 0.0f,
        64.0f, 128.0f, -24.0f, 1.0f,
    };
    checkMatrix(mOblique, "oblique-scaled");

    // Determinant & eligibility gates
    const float mMirrored[16] = {
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    const float detRot = ComputeD3ModelMatrixDet(mYaw90);
    const float detMir = ComputeD3ModelMatrixDet(mMirrored);
    Expect(std::fabs(detRot - 1.0f) < 1e-5f && std::fabs(detMir + 1.0f) < 1e-5f,
           "ComputeD3ModelMatrixDet returns +1 for proper rotation and -1 for mirrored scale");

    Expect(IsD3RigidInstancingEligible(true, false, false, true, detRot,
                                       QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, 0u),
           "Rigid static opaque positive-det mesh is eligible for instancing");
    Expect(IsD3RigidInstancingEligible(true, false, false, true, detRot,
                                       QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT, 0u),
           "Rigid static glass positive-det mesh is eligible for instancing");
    Expect(!IsD3RigidInstancingEligible(true, false, false, true, detMir,
                                        QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, 0u),
           "Mirrored negative-det matrix falls back to world-space upload");
    Expect(!IsD3RigidInstancingEligible(true, false, false, true, detRot,
                                        QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT, 0u) &&
               !IsD3RigidInstancingEligible(true, false, false, true, detRot,
                                            QR_GEOMETRY_PASS_THROUGH_TYPE_ACID_REFLECT_REFRACT, 0u),
           "Water/acid pass-through rejects instancing per SDK contract");
    Expect(!IsD3RigidInstancingEligible(true, false, false, true, detRot,
                                        QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE,
                                        QR_GEOMETRY_UPLOAD_TEXCOORD_TRANSFORM_BIT),
           "TEXCOORD_TRANSFORM_BIT rejects instancing per SDK contract");
    Expect(!IsD3RigidInstancingEligible(false, false, false, true, detRot,
                                        QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, 0u) &&
               !IsD3RigidInstancingEligible(true, true, false, true, detRot,
                                            QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, 0u) &&
               !IsD3RigidInstancingEligible(true, false, true, true, detRot,
                                            QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, 0u) &&
               !IsD3RigidInstancingEligible(true, false, false, false, detRot,
                                            QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, 0u),
           "Non-static / callback / deformed / replaced-geo entities reject instancing");

    // SDK PT_OPAQUE partition parity for key splitting
    Expect(IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE) &&
               IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR) &&
               IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_ONLY_REFLECT) &&
               IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_PORTAL) &&
               !IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED) &&
               !IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT) &&
               !IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT) &&
               !IsD3SdkInstancedOpaquePassThrough(QR_GEOMETRY_PASS_THROUGH_TYPE_ACID_REFLECT_REFRACT),
           "IsD3SdkInstancedOpaquePassThrough matches VertexCollectorFilterType PT_OPAQUE");

    // Gate SDK resident BLAS + TLAS instancing at kD3MinInstancedBlasTriangles (= 1u)
    Expect(!ShouldUseD3SdkInstancedBlas(0u, true) &&
               ShouldUseD3SdkInstancedBlas(kD3MinInstancedBlasTriangles, true) &&
               ShouldUseD3SdkInstancedBlas(8192u, true) &&
               !ShouldUseD3SdkInstancedBlas(8192u, false),
           "ShouldUseD3SdkInstancedBlas gates SDK TLAS instancing at kD3MinInstancedBlasTriangles");

    // Fingerprint sensitivity
    const float p0[3] = { 1.0f, 2.0f, 3.0f };
    const float p1[3] = { 4.0f, 5.0f, 6.0f };
    const float p2[3] = { 7.0f, 8.0f, 9.0f };
    const float p2Mut[3] = { 7.0f, 8.0f, 9.5f };
    const int bufA = 0;
    const int bufB = 0;
    const uint64_t fpBase = ComputeD3RigidMeshFingerprint(12, 36, &bufA, &bufB, p0, p1, p2);
    Expect(fpBase != 0ull &&
               fpBase != ComputeD3RigidMeshFingerprint(13, 36, &bufA, &bufB, p0, p1, p2) &&
               fpBase != ComputeD3RigidMeshFingerprint(12, 39, &bufA, &bufB, p0, p1, p2) &&
               fpBase != ComputeD3RigidMeshFingerprint(12, 36, &bufB, &bufB, p0, p1, p2) &&
               fpBase != ComputeD3RigidMeshFingerprint(12, 36, &bufA, &bufA, p0, p1, p2) &&
               fpBase != ComputeD3RigidMeshFingerprint(12, 36, &bufA, &bufB, p0, p1, p2Mut),
           "ComputeD3RigidMeshFingerprint changes on count, pointer, or position edits");
}

void RunEyeballAndDecalSpectrumBugTests()
{
    // 1. Eyeball deform & cutout tests (Bug #2)
    {
        struct TestVert
        {
            float xyz[3];
            float normal[3];
        };
        // Island A (cap: 2 tris at x=6.78 around (6.78, 0, 10)),
        // Island B (origin: 1 upright XZ tri centered at (6.25, 0, 10), y=0 plane),
        // Island C (focus: 1 tri at (18.25, 0, 10))
        const TestVert verts[10] = {
            { { 6.78f, -0.5f, 9.5f }, { 1.0f, 0.0f, 0.0f } },
            { { 6.78f,  0.5f, 9.5f }, { 1.0f, 0.0f, 0.0f } },
            { { 6.78f,  0.5f, 10.5f }, { 1.0f, 0.0f, 0.0f } },
            { { 6.78f, -0.5f, 10.5f }, { 1.0f, 0.0f, 0.0f } },
            // Origin marker centered at (6.25, 0, 10)
            { { 6.0f, 0.0f, 9.75f }, { 0.0f, 1.0f, 0.0f } },
            { { 6.75f, 0.0f, 10.0f }, { 0.0f, 1.0f, 0.0f } },
            { { 6.0f, 0.0f, 10.25f }, { 0.0f, 1.0f, 0.0f } },
            // Focus marker centered at (18.25, 0, 10)
            { { 18.25f, -0.1f, 9.9f }, { 1.0f, 0.0f, 0.0f } },
            { { 18.25f,  0.1f, 10.0f }, { 1.0f, 0.0f, 0.0f } },
            { { 18.25f,  0.0f, 10.1f }, { 1.0f, 0.0f, 0.0f } },
        };
        const uint32_t indices[12] = {
            0, 2, 1,  0, 3, 2, // eyeball cap
            4, 5, 6,           // origin marker
            7, 8, 9,           // focus marker
        };

        std::vector<D3EyeballOutVert> outVerts;
        std::vector<uint32_t> outRawIdx;
        const bool okEye = BuildD3EyeballDeformGeometry(verts, 10u, indices, 12u, outVerts, outRawIdx);
        bool allUvsFinite = true;
        float uMin = 1e9f, uMax = -1e9f, vMin = 1e9f, vMax = -1e9f;
        for (const D3EyeballOutVert &v : outVerts)
        {
            if (!std::isfinite(v.st[0]) || !std::isfinite(v.st[1]) || v.xyz[0] > 7.5f)
            {
                allUvsFinite = false;
            }
            uMin = std::min(uMin, v.st[0]);
            uMax = std::max(uMax, v.st[0]);
            vMin = std::min(vMin, v.st[1]);
            vMax = std::max(vMax, v.st[1]);
        }
        Expect(okEye && outVerts.size() == 4u && outRawIdx.size() == 6u && allUvsFinite &&
                   std::fabs(uMax - uMin - 1.0f) < 0.05f &&
                   std::fabs(vMax - vMin - 1.0f) < 0.05f &&
                   std::fabs(0.5f * (uMin + uMax) - 0.5f) < 0.05f &&
                   std::fabs(0.5f * (vMin + vMax) - 0.5f) < 0.05f,
               "BuildD3EyeballDeformGeometry compacts away helper islands and centers planar iris UVs");

        const uint32_t tooFew[6] = { 0, 2, 1, 4, 5, 6 };
        Expect(!BuildD3EyeballDeformGeometry(verts, 10u, tooFew, 6u, outVerts, outRawIdx),
               "BuildD3EyeballDeformGeometry rejects degenerate 2-island geometry");

        const uint8_t eyePx[12] = {
            255u, 255u, 255u, 255u, // sclera white -> alpha 0
            71u, 95u, 83u, 255u,    // green iris -> alpha 255
            0u, 0u, 0u, 255u,       // pupil black -> alpha 255
        };
        std::vector<uint8_t> cutRgba;
        std::vector<uint8_t> cutRme;
        BuildD3EyeballCutoutRgba(eyePx, 3u, cutRgba, cutRme);
        Expect(cutRgba.size() == 12u && cutRme.size() == 12u &&
                   cutRgba[3] == 0u &&
                   cutRgba[4] == 71u && cutRgba[5] == 95u && cutRgba[6] == 83u && cutRgba[7] == 255u &&
                   cutRgba[8] == 0u && cutRgba[9] == 0u && cutRgba[10] == 0u && cutRgba[11] == 255u &&
                   cutRme[0] == 20u && cutRme[2] == 0u,
               "BuildD3EyeballCutoutRgba makes white transparent while preserving glossy iris/pupil");
    }

    // 2. Non-light decal emission & spectrum filtering tests (Bugs #3 & #4)
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "qray_d3_bugfix_tests";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    std::vector<uint8_t> glowTex(2u * 2u * 4u, 0u);
    glowTex[0] = 240u; glowTex[1] = 240u; glowTex[2] = 240u; glowTex[3] = 255u;
    glowTex[4] = 0u;   glowTex[5] = 0u;   glowTex[6] = 0u;   glowTex[7] = 255u;
    glowTex[8] = 0u;   glowTex[9] = 0u;   glowTex[10] = 0u;  glowTex[11] = 255u;
    glowTex[12] = 200u; glowTex[13] = 180u; glowTex[14] = 160u; glowTex[15] = 255u;
    const auto glowTga = BuildSyntheticRgbaTga(2, 2, glowTex, false);
    const auto solidTga = BuildSyntheticSolidTga2x2(180u, 180u, 180u);
    WriteFileBytes(tmpDir / "textures/decals/alphabet3.tga", glowTga.data(), glowTga.size());
    WriteFileBytes(tmpDir / "textures/decals/stenameplate.tga", glowTga.data(), glowTga.size());
    WriteFileBytes(tmpDir / "textures/base_light/sterlightdecal_d.tga", solidTga.data(), solidTga.size());
    WriteFileBytes(tmpDir / "textures/base_light/sterlightdecal_add.tga", glowTga.data(), glowTga.size());
    WriteFileBytes(tmpDir / "textures/hell/pentastic1.tga", glowTga.data(), glowTga.size());
    WriteFileBytes(tmpDir / "textures/test/wall.tga", solidTga.data(), solidTga.size());

    const std::string mtrText = R"(
textures/decals/alphabet3
{
    DECAL_MACRO
    noshadows
    translucent
    {
        colored
        blend add
        map textures/decals/alphabet3.tga
    }
}

textures/decals/stenameplate
{
    noshadows
    twoSided
    translucent
    {
        colored
        blend add
        map textures/decals/stenameplate.tga
    }
}

textures/base_light/sterlightdecal
{
    noshadows
    {
        blend diffusemap
        map textures/base_light/sterlightdecal_d.tga
        alphaTest 0.5
    }
    {
        blend add
        map textures/base_light/sterlightdecal_add.tga
        colored
    }
}

textures/hell/pentastic1_spectrum
{
    DECAL_MACRO
    noshadows
    twoSided
    translucent
    spectrum 1
    {
        blend diffusemap
        map textures/hell/pentastic1.tga
    }
}

lights/spectrumLight
{
    spectrum 1
    {
        map lights/squarelight1.tga
        colored
        zeroClamp
    }
}

textures/test/wall
{
    diffusemap textures/test/wall.tga
}
)";
    WriteFileBytes(tmpDir / "materials/bugfixes.mtr", mtrText.data(), mtrText.size());

    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());
    D3MaterialLibrary matLib;
    Expect(matLib.LoadFromAssets(&assets), "Loaded synthetic bugfix material library");

    const D3MaterialDef *alpha3 = matLib.Find("textures/decals/alphabet3");
    const D3MaterialDef *nameplate = matLib.Find("textures/decals/stenameplate");
    const D3MaterialDef *lightFix = matLib.Find("textures/base_light/sterlightdecal");
    const D3MaterialDef *pentSpec = matLib.Find("textures/hell/pentastic1_spectrum");
    const D3MaterialDef *specLightDef = matLib.Find("lights/spectrumLight");

    Expect(alpha3 && alpha3->IsNonLightDecal() && nameplate && nameplate->IsNonLightDecal(),
           "Bug #3: non-light additive decals classify IsNonLightDecal()");
    Expect(lightFix && !lightFix->IsNonLightDecal(),
           "Bug #3: textures/base_light/* fixtures do NOT classify as IsNonLightDecal()");
    Expect(pentSpec && pentSpec->spectrum == 1 && specLightDef && specLightDef->spectrum == 1,
           "Bug #4: D3MaterialLibrary parses spectrum N on surfaces and lights");

    if (alpha3 && nameplate && lightFix)
    {
        EditorTexture texAlpha, texPlate, texFixture;
        Expect(BuildD3EditorTexture(&assets, *alpha3, texAlpha) &&
                   !texAlpha.isEmissiveShader && texAlpha.defaultEmissiveTexture.empty() &&
                   texAlpha.fullbright.empty() && texAlpha.surfaceLightValue == 0.0f &&
                   !texAlpha.shaderStages.empty() && !texAlpha.shaderStages[0].additive,
               "Bug #3: alphabet3 decal produces non-additive non-emissive luma overlay");
        Expect(BuildD3EditorTexture(&assets, *nameplate, texPlate) &&
                   !texPlate.isEmissiveShader && texPlate.defaultEmissiveTexture.empty() &&
                   texPlate.fullbright.empty() && texPlate.surfaceLightValue == 0.0f &&
                   !texPlate.shaderStages.empty() && !texPlate.shaderStages[0].additive,
               "Bug #3: stenameplate decal produces non-additive non-emissive luma overlay");
        Expect(BuildD3EditorTexture(&assets, *lightFix, texFixture) &&
                   texFixture.isEmissiveShader && !texFixture.fullbright.empty(),
               "Bug #3: textures/base_light/sterlightdecal keeps emissive fullbright intact");
    }

    // Bug #4: static .proc scene must omit spectrum != 0 pentagrams from both surfaces and overlays
    const std::string procStr = R"(mapProcFile003

model { "_area0" 2
  { "textures/test/wall" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 0 32 0 0 1 0 0 1 ) ( 32 0 0 1 0 0 0 1 )
    0 1 2
  }
  { "textures/hell/pentastic1_spectrum" 3 3
    ( 0 0 1 0 0 0 0 1 ) ( 0 32 1 0 1 0 0 1 ) ( 32 0 1 1 0 0 0 1 )
    0 1 2
  }
}

interAreaPortals { 1 0 }

nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
    const std::vector<uint8_t> procBytes(procStr.begin(), procStr.end());
    EditorScene specScene;
    std::string err;
    EditorSceneLoadOptions opt;
    opt.assets = &assets;
    opt.parseBspLights = true;
    Expect(LoadD3ProcSceneMemory(procBytes, "maps/test_spec.proc", specScene, err, opt) &&
               specScene.surfaces.size() == 1u &&
               specScene.surfaces[0].textureName == "textures/test/wall" &&
               specScene.overlaySurfaces.empty(),
           "Bug #4: LoadD3ProcSceneMemory omits spectrum != 0 spawn decals from static surfaces & overlays");

    // Bug #4: spectrum point light attenuation helper
    D3ActiveSpectrumLight sl{};
    sl.spectrum = 1;
    sl.origin[0] = 100.0f; sl.origin[1] = 200.0f; sl.origin[2] = 0.0f;
    sl.radius[0] = 100.0f; sl.radius[1] = 100.0f; sl.radius[2] = 100.0f;
    sl.color[0] = 2.0f; sl.color[1] = 0.5f; sl.color[2] = 0.0f;

    float rgbCenter[3] = { 0.0f, 0.0f, 0.0f };
    const float pCenter[3] = { 100.0f, 200.0f, 0.0f };
    EvaluateD3SpectrumLightAtPoint(sl, pCenter, rgbCenter);

    float rgbHalf[3] = { 0.0f, 0.0f, 0.0f };
    const float pHalf[3] = { 150.0f, 200.0f, 0.0f };
    EvaluateD3SpectrumLightAtPoint(sl, pHalf, rgbHalf);

    float rgbOut[3] = { 0.0f, 0.0f, 0.0f };
    const float pOut[3] = { 210.0f, 200.0f, 0.0f };
    EvaluateD3SpectrumLightAtPoint(sl, pOut, rgbOut);

    Expect(std::fabs(rgbCenter[0] - 2.0f) < 1e-4f && std::fabs(rgbCenter[1] - 0.5f) < 1e-4f &&
               std::fabs(rgbHalf[0] - 0.5f) < 1e-4f &&
               rgbOut[0] == 0.0f && rgbOut[1] == 0.0f && rgbOut[2] == 0.0f,
           "Bug #4: EvaluateD3SpectrumLightAtPoint matches center peak, quadratic falloff, and radius cutoff");

    std::filesystem::remove_all(tmpDir, ec);
}

void RunSingleSlotWorkerTests()
{
    std::cout << "\n=== Single-Slot Acquire Worker Tests ===\n";

    D3SingleSlotWorker worker;
    Expect(!worker.IsRunning(), "worker starts stopped");

    const std::thread::id mainId = std::this_thread::get_id();
    std::thread::id executedId{};
    int inlineCount = 0;
    worker.Dispatch([&]() {
        executedId = std::this_thread::get_id();
        ++inlineCount;
    });
    Expect(inlineCount == 1 && executedId == mainId,
           "unstarted worker executes Dispatch inline on caller thread");

    worker.Start();
    Expect(worker.IsRunning(), "worker reports IsRunning() after Start()");

    std::atomic<bool> entered{ false };
    std::atomic<bool> releaseGate{ false };
    std::atomic<bool> completed{ false };
    std::thread::id asyncId{};
    worker.Dispatch([&]() {
        asyncId = std::this_thread::get_id();
        entered.store(true, std::memory_order_release);
        while (!releaseGate.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        completed.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
    }
    Expect(entered.load(std::memory_order_acquire) && !completed.load(std::memory_order_acquire),
           "main thread proceeds concurrently while dispatched task executes");
    releaseGate.store(true, std::memory_order_release);
    worker.WaitIdle();
    Expect(completed.load(std::memory_order_acquire) && asyncId != std::thread::id{} && asyncId != mainId,
           "WaitIdle joins completion on dedicated background thread");

    int seqSum = 0;
    bool inOrder = true;
    for (int i = 0; i < 20; ++i)
    {
        worker.Dispatch([&, i]() {
            if (seqSum != i)
            {
                inOrder = false;
            }
            seqSum = i + 1;
        });
        worker.WaitIdle();
    }
    Expect(inOrder && seqSum == 20, "20 sequential Dispatch/WaitIdle cycles complete in strict order");

    worker.Dispatch([]() { throw std::runtime_error("synthetic worker failure"); });
    worker.WaitIdle();
    std::atomic<int> afterThrow{ 0 };
    worker.Dispatch([&]() { afterThrow.store(42, std::memory_order_release); });
    worker.WaitIdle();
    Expect(afterThrow.load(std::memory_order_acquire) == 42,
           "exception in dispatched task does not wedge subsequent work or WaitIdle");

    worker.Stop();
    Expect(!worker.IsRunning(), "worker reports stopped after Stop()");
    worker.Stop(); // idempotent

    worker.Start();
    std::atomic<int> restarted{ 0 };
    worker.Dispatch([&]() { restarted.store(7, std::memory_order_release); });
    worker.WaitIdle();
    worker.Stop();
    Expect(restarted.load(std::memory_order_acquire) == 7 && !worker.IsRunning(),
           "worker Stop()/Start()/Stop() restart cycle completes cleanly");
}

void RunFrontendPolicyTests()
{
    std::cout << "\n=== OpenGL Frontend Skip Policy Tests ===\n";
    const D3GlFrontendPolicy qrayPolicy = ResolveD3GlFrontendPolicy(true);
    Expect(!qrayPolicy.runLightScissorsAndInteractions &&
               !qrayPolicy.runModelInteractions &&
               !qrayPolicy.runRemoveUnnecessaryViewLights &&
               !qrayPolicy.runSubViews &&
               !qrayPolicy.runGenerateAllInteractions &&
               !qrayPolicy.uploadAmbientAndIndexCache,
           "QuakeRay frontend policy disables all 6 legacy OpenGL interaction/subview/cache paths");

    const D3GlFrontendPolicy glPolicy = ResolveD3GlFrontendPolicy(false);
    Expect(glPolicy.runLightScissorsAndInteractions &&
               glPolicy.runModelInteractions &&
               glPolicy.runRemoveUnnecessaryViewLights &&
               glPolicy.runSubViews &&
               glPolicy.runGenerateAllInteractions &&
               glPolicy.uploadAmbientAndIndexCache,
           "Legacy OpenGL frontend policy keeps all 6 paths enabled");

    const D3QrayAmbientPrep regularMesh = ResolveD3QrayAmbientPrep(false, false, true, false);
    Expect(!regularMesh.deriveTangentsNoPlanes && !regularMesh.touchFallbackAmbientCache,
           "Normal mesh skips deform tangents and fallback ambientCache touch");

    const D3QrayAmbientPrep deformNeedsTangents = ResolveD3QrayAmbientPrep(true, false, true, false);
    Expect(deformNeedsTangents.deriveTangentsNoPlanes && !deformNeedsTangents.touchFallbackAmbientCache,
           "Deform mesh with uncomputed tangents requests plane-free tangent derivation");

    const D3QrayAmbientPrep deformAlreadyReady = ResolveD3QrayAmbientPrep(true, true, true, true);
    Expect(!deformAlreadyReady.deriveTangentsNoPlanes && !deformAlreadyReady.touchFallbackAmbientCache,
           "Deform mesh with cached tangents and verts skips both tangent derivation and cache touch");

    const D3QrayAmbientPrep fallbackCacheOnly = ResolveD3QrayAmbientPrep(false, false, false, true);
    Expect(!fallbackCacheOnly.deriveTangentsNoPlanes && fallbackCacheOnly.touchFallbackAmbientCache,
           "Vertexless ambientCache surface keeps ambientCache alive without deriving tangents");

    const D3QrayAmbientPrep vertexlessDeform = ResolveD3QrayAmbientPrep(true, false, false, true);
    Expect(!vertexlessDeform.deriveTangentsNoPlanes && vertexlessDeform.touchFallbackAmbientCache,
           "Vertexless deform touches ambientCache and safely skips tangent derivation");

    const D3QrayAmbientPrep emptyGeom = ResolveD3QrayAmbientPrep(false, false, false, false);
    Expect(!emptyGeom.deriveTangentsNoPlanes && !emptyGeom.touchFallbackAmbientCache,
           "Vertexless geometry without ambientCache requests neither tangents nor touch");
}

void RunRasterBatcherTests()
{
    std::cout << "\n=== Raster Effect Batcher Tests ===\n";

    auto makeQuad = [](float cx, float cy, float cz, float hw, float hh, uint32_t packedColor,
                       std::vector<QrVertex> &outVerts, std::vector<uint32_t> &outIdx,
                       std::vector<std::array<float, 3>> &outPts) {
        outVerts.resize(4u);
        outPts.resize(4u);
        const float coords[4][2] = {
            { cx - hw, cy - hh },
            { cx + hw, cy - hh },
            { cx + hw, cy + hh },
            { cx - hw, cy + hh },
        };
        for (size_t i = 0; i < 4u; ++i)
        {
            outVerts[i] = QrVertex{};
            outVerts[i].position[0] = cz;
            outVerts[i].position[1] = -coords[i][0];
            outVerts[i].position[2] = coords[i][1];
            outVerts[i].normal[2] = 1.0f;
            outVerts[i].packedColor = packedColor;
            outPts[i] = { cz, -coords[i][0], coords[i][1] };
        }
        outIdx = { 0u, 1u, 2u, 0u, 2u, 3u };
    };

    const float camOrigin[3] = { 0.0f, 0.0f, 0.0f };
    const float camForward[3] = { 1.0f, 0.0f, 0.0f };
    const float camRight[3] = { 0.0f, -1.0f, 0.0f };
    const float camUp[3] = { 0.0f, 0.0f, 1.0f };
    const float whiteColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const QrRasterizedGeometryStateFlags alphaBlendState =
        QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST | QR_RASTERIZED_GEOMETRY_STATE_BLEND_ENABLE;
    const QrRasterizedGeometryStateFlags additiveState = alphaBlendState;

    // 1. Consecutive identical-key draws merge and rebase indices
    {
        D3RasterBatcher batcher;
        const D3RasterBatchKey key = MakeD3RasterBatchKey(
            10u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        std::vector<QrVertex> verts;
        std::vector<uint32_t> idx;
        std::vector<std::array<float, 3>> pts;
        for (int q = 0; q < 3; ++q)
        {
            makeQuad(static_cast<float>(q) * 2.0f, 0.0f, 10.0f, 0.5f, 0.5f, 0xFFFFFFFFu, verts, idx, pts);
            const D3ScreenRect r = ComputeD3ProjectedScreenRect(
                camOrigin, camForward, camRight, camUp, pts, idx);
            batcher.Submit(key, whiteColor, r, verts.data(), 4u, idx.data(), 6u);
        }
        std::vector<D3RasterBatch> flushed;
        batcher.Flush([&](const D3RasterBatch &b) { flushed.push_back(b); });
        Expect(flushed.size() == 1u && flushed[0].vertices.size() == 12u &&
                   flushed[0].indices.size() == 18u && flushed[0].indices[6] == 4u &&
                   flushed[0].indices[12] == 8u,
               "Consecutive identical-key draws merge into 1 batch with rebased indices");
    }

    // 2. Multi-panel 3D GUI batching collapses 12 disjoint panels x 6 layers (72 draws) -> 5 batches
    //    while strictly preserving layer painter's order (bg < logo < font12 < highlight < scanline).
    {
        D3RasterBatcher batcher;
        const D3RasterBatchKey kBg = MakeD3RasterBatchKey(
            1u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        const D3RasterBatchKey kLogo = MakeD3RasterBatchKey(
            2u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        const D3RasterBatchKey kFont = MakeD3RasterBatchKey(
            3u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        const D3RasterBatchKey kScan = MakeD3RasterBatchKey(
            4u, additiveState, QR_BLEND_FACTOR_ONE, QR_BLEND_FACTOR_ONE, whiteColor);

        std::vector<QrVertex> verts;
        std::vector<uint32_t> idx;
        std::vector<std::array<float, 3>> pts;
        auto submitLayer = [&](const D3RasterBatchKey &k, float cx, float cy, float hw, float hh,
                               uint32_t packedColor) {
            makeQuad(cx, cy, 10.0f, hw, hh, packedColor, verts, idx, pts);
            const D3ScreenRect r = ComputeD3ProjectedScreenRect(
                camOrigin, camForward, camRight, camUp, pts, idx);
            batcher.Submit(k, whiteColor, r, verts.data(), 4u, idx.data(), 6u);
        };

        for (int p = 0; p < 12; ++p)
        {
            const float px = static_cast<float>(p % 4) * 6.0f - 9.0f;
            const float py = static_cast<float>(p / 4) * 6.0f - 6.0f;
            submitLayer(kBg, px, py, 2.0f, 2.0f, 0xFF202020u);
            submitLayer(kLogo, px - 1.0f, py + 1.0f, 0.5f, 0.5f, 0xFFFFFFFFu);
            submitLayer(kFont, px + 0.5f, py + 0.4f, 0.8f, 0.25f, 0xFF0000FFu);
            submitLayer(kFont, px + 0.5f, py - 0.4f, 0.8f, 0.25f, 0xFF00FF00u);
            submitLayer(kBg, px + 0.5f, py, 1.0f, 0.8f, 0x80FFFFFFu);
            submitLayer(kScan, px, py, 2.0f, 2.0f, 0xFF404040u);
        }

        std::vector<QrMaterial> order;
        batcher.Flush([&](const D3RasterBatch &b) { order.push_back(b.key.material); });
        Expect(batcher.GetActiveBatchCount() == 0u && order.size() == 5u &&
                   order[0] == 1u && order[1] == 2u && order[2] == 3u &&
                   order[3] == 1u && order[4] == 4u,
               "12 disjoint 3D GUI panels x 6 draws (72 raw) collapse to 5 ordered batches");
    }

    // 3. Overlapping screen rect blocks unsafe merging to preserve painter's order
    {
        D3RasterBatcher batcher;
        const D3RasterBatchKey kWall = MakeD3RasterBatchKey(
            1u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        const D3RasterBatchKey kHolo = MakeD3RasterBatchKey(
            2u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        std::vector<QrVertex> verts;
        std::vector<uint32_t> idx;
        std::vector<std::array<float, 3>> pts;

        makeQuad(0.0f, 0.0f, 10.0f, 2.0f, 2.0f, 0xFFFFFFFFu, verts, idx, pts);
        batcher.Submit(kWall, whiteColor,
                       ComputeD3ProjectedScreenRect(camOrigin, camForward, camRight, camUp, pts, idx),
                       verts.data(), 4u, idx.data(), 6u);
        makeQuad(0.0f, 0.0f, 8.0f, 1.5f, 1.5f, 0x80FFFFFFu, verts, idx, pts);
        batcher.Submit(kHolo, whiteColor,
                       ComputeD3ProjectedScreenRect(camOrigin, camForward, camRight, camUp, pts, idx),
                       verts.data(), 4u, idx.data(), 6u);
        makeQuad(0.0f, 0.0f, 6.0f, 1.0f, 1.0f, 0xFFFFFFFFu, verts, idx, pts);
        batcher.Submit(kWall, whiteColor,
                       ComputeD3ProjectedScreenRect(camOrigin, camForward, camRight, camUp, pts, idx),
                       verts.data(), 4u, idx.data(), 6u);

        std::vector<QrMaterial> order;
        batcher.Flush([&](const D3RasterBatch &b) { order.push_back(b.key.material); });
        Expect(order.size() == 3u && order[0] == 1u && order[1] == 2u && order[2] == 1u,
               "Overlapping alpha-blended barrier preserves exact painter's order");
    }

    // 4. Additive & multiplicative commutativity and DEPTH_WRITE barrier
    {
        D3RasterBatcher batcher;
        const D3RasterBatchKey kAddA = MakeD3RasterBatchKey(
            10u, additiveState, QR_BLEND_FACTOR_ONE, QR_BLEND_FACTOR_ONE, whiteColor);
        const D3RasterBatchKey kAddB = MakeD3RasterBatchKey(
            11u, additiveState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE, whiteColor);
        const D3RasterBatchKey kAlpha = MakeD3RasterBatchKey(
            12u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        const D3ScreenRect sameRect{ -0.2f, -0.2f, 0.2f, 0.2f, false, false };

        std::vector<QrVertex> verts;
        std::vector<uint32_t> idx;
        std::vector<std::array<float, 3>> pts;
        makeQuad(0.0f, 0.0f, 10.0f, 1.0f, 1.0f, 0xFFFFFFFFu, verts, idx, pts);

        batcher.Submit(kAddA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kAddB, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kAddA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        std::vector<QrMaterial> addOrder;
        batcher.Flush([&](const D3RasterBatch &b) { addOrder.push_back(b.key.material); });
        Expect(addOrder.size() == 2u && addOrder[0] == 10u && addOrder[1] == 11u,
               "Overlapping additive draws commute and merge across different additive textures");

        batcher.Submit(kAddA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kAlpha, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kAddA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        std::vector<QrMaterial> barrierOrder;
        batcher.Flush([&](const D3RasterBatch &b) { barrierOrder.push_back(b.key.material); });
        Expect(barrierOrder.size() == 3u && barrierOrder[0] == 10u &&
                   barrierOrder[1] == 12u && barrierOrder[2] == 10u,
               "Overlapping non-commutative alpha draw blocks additive reordering");

        const D3RasterBatchKey kMulA = MakeD3RasterBatchKey(
            20u, alphaBlendState, QR_BLEND_FACTOR_DST_COLOR, QR_BLEND_FACTOR_ZERO, whiteColor);
        const D3RasterBatchKey kMulB = MakeD3RasterBatchKey(
            21u, alphaBlendState, QR_BLEND_FACTOR_ZERO, QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
            whiteColor);
        batcher.Submit(kMulA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kMulB, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kMulA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        std::vector<QrMaterial> mulOrder;
        batcher.Flush([&](const D3RasterBatch &b) { mulOrder.push_back(b.key.material); });
        Expect(mulOrder.size() == 2u && mulOrder[0] == 20u && mulOrder[1] == 21u,
               "Overlapping multiplicative darken draws commute and merge");

        batcher.Submit(kMulA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kAddA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        batcher.Submit(kMulA, whiteColor, sameRect, verts.data(), 4u, idx.data(), 6u);
        std::vector<QrMaterial> mixOrder;
        batcher.Flush([&](const D3RasterBatch &b) { mixOrder.push_back(b.key.material); });
        Expect(mixOrder.size() == 3u,
               "Additive draw acts as barrier for multiplicative draw");

        const QrRasterizedGeometryStateFlags depthWriteAdd =
            additiveState | QR_RASTERIZED_GEOMETRY_STATE_DEPTH_WRITE;
        Expect(ClassifyD3BlendCommutativity(depthWriteAdd, QR_BLEND_FACTOR_ONE,
                                            QR_BLEND_FACTOR_ONE) == D3BlendCommute::None,
               "DEPTH_WRITE flag disables blend commutativity");
    }

    // 5. Projection behind/near-plane and batch capacity splitting
    {
        std::vector<std::array<float, 3>> behindPts = {
            { -5.0f, 1.0f, 0.0f }, { -5.0f, -1.0f, 0.0f }, { -5.0f, 0.0f, 1.0f }
        };
        std::vector<uint32_t> triIdx = { 0u, 1u, 2u };
        const D3ScreenRect rBehind = ComputeD3ProjectedScreenRect(
            camOrigin, camForward, camRight, camUp, behindPts, triIdx);
        Expect(rBehind.isEmpty, "Geometry strictly behind camera projects to empty screen rect");

        std::vector<std::array<float, 3>> straddlePts = {
            { -1.0f, 1.0f, 0.0f }, { 5.0f, -1.0f, 0.0f }, { 5.0f, 0.0f, 1.0f }
        };
        const D3ScreenRect rStraddle = ComputeD3ProjectedScreenRect(
            camOrigin, camForward, camRight, camUp, straddlePts, triIdx);
        Expect(!rStraddle.isEmpty && rStraddle.isFullScreen,
               "Geometry straddling near plane produces conservative full-screen barrier");

        D3RasterBatcher batcher;
        const D3RasterBatchKey kCap = MakeD3RasterBatchKey(
            30u, alphaBlendState, QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            whiteColor);
        std::vector<QrVertex> verts(102u);
        std::vector<uint32_t> idx(300u);
        for (uint32_t i = 0u; i < 300u; ++i)
        {
            idx[i] = i % 102u;
        }
        const D3ScreenRect unitRect{ -0.1f, -0.1f, 0.1f, 0.1f, false, false };
        for (int n = 0; n < 200; ++n)
        {
            batcher.Submit(kCap, whiteColor, unitRect, verts.data(), 102u, idx.data(), 300u);
        }
        size_t batchCount = 0u;
        size_t totalIndices = 0u;
        bool withinCap = true;
        batcher.Flush([&](const D3RasterBatch &b) {
            ++batchCount;
            totalIndices += b.indices.size();
            if (b.indices.size() > D3RasterBatcher::kMaxBatchIndices ||
                b.vertices.size() > D3RasterBatcher::kMaxBatchVertices)
            {
                withinCap = false;
            }
        });
        Expect(batchCount == 2u && totalIndices == 60000u && withinCap,
               "Capacity limit splits 60000 indices into 2 valid batches with zero drops");

        std::vector<uint32_t> hugeIdx(50000u, 0u);
        batcher.Submit(kCap, whiteColor, unitRect, verts.data(), 102u, hugeIdx.data(), 50000u);
        size_t hugeCount = 0u;
        size_t hugeIndices = 0u;
        batcher.Flush([&](const D3RasterBatch &b) {
            ++hugeCount;
            hugeIndices += b.indices.size();
        });
        Expect(hugeCount == 1u && hugeIndices == 50000u,
               "Single oversized draw still flushes intact without truncation");
    }
}

void RunFlatBvhRayTests()
{
    std::cout << "\n=== Flat Static BVH Ray Tests ===\n";

    EditorScene scene;
    auto makeVert = [](float x, float y, float z) -> QrVertex {
        QrVertex v{};
        v.position[0] = x;
        v.position[1] = y;
        v.position[2] = z;
        v.normal[2] = 1.0f;
        return v;
    };
    auto addQuadSurface = [&](const char *tex, EditorSurfaceKind kind, bool overlayOnly,
                              std::array<float, 3> p0, std::array<float, 3> p1,
                              std::array<float, 3> p2, std::array<float, 3> p3) {
        EditorSurface surf;
        surf.textureName = tex;
        surf.kind = kind;
        surf.isOverlayOnly = overlayOnly;
        surf.vertices = {
            makeVert(p0[0], p0[1], p0[2]),
            makeVert(p1[0], p1[1], p1[2]),
            makeVert(p2[0], p2[1], p2[2]),
            makeVert(p3[0], p3[1], p3[2]),
        };
        surf.indices = { 0u, 1u, 2u, 0u, 2u, 3u };
        scene.surfaces.push_back(std::move(surf));
    };

    // Room box [-200..200] x [-200..200] x [0..160] + slanted ramp + overlay-only proxy + degenerate tri
    addQuadSurface("textures/test/floor", EditorSurfaceKind::Opaque, false,
                   { -200, -200, 0 }, { 200, -200, 0 }, { 200, 200, 0 }, { -200, 200, 0 });
    addQuadSurface("textures/test/ceil", EditorSurfaceKind::Sky, false,
                   { -200, -200, 160 }, { -200, 200, 160 }, { 200, 200, 160 }, { 200, -200, 160 });
    addQuadSurface("textures/test/wall_px", EditorSurfaceKind::Opaque, false,
                   { 200, -200, 0 }, { 200, -200, 160 }, { 200, 200, 160 }, { 200, 200, 0 });
    addQuadSurface("textures/test/wall_nx", EditorSurfaceKind::Opaque, false,
                   { -200, -200, 0 }, { -200, 200, 0 }, { -200, 200, 160 }, { -200, -200, 160 });
    addQuadSurface("textures/test/wall_py", EditorSurfaceKind::Opaque, false,
                   { -200, 200, 0 }, { 200, 200, 0 }, { 200, 200, 160 }, { -200, 200, 160 });
    addQuadSurface("textures/test/wall_ny", EditorSurfaceKind::Opaque, false,
                   { -200, -200, 0 }, { -200, -200, 160 }, { 200, -200, 160 }, { 200, -200, 0 });
    addQuadSurface("textures/test/ramp", EditorSurfaceKind::Fence, false,
                   { 40, -60, 0 }, { 120, -60, 80 }, { 120, 60, 80 }, { 40, 60, 0 });
    addQuadSurface("textures/decals/ignored_overlay", EditorSurfaceKind::Opaque, true,
                   { 199, -100, 0 }, { 199, -100, 120 }, { 199, 100, 120 }, { 199, 100, 0 });
    {
        EditorSurface deg;
        deg.textureName = "textures/test/degenerate";
        deg.vertices = { makeVert(0, 0, 50), makeVert(0, 0, 50), makeVert(10, 0, 50) };
        deg.indices = { 0u, 1u, 2u };
        scene.surfaces.push_back(std::move(deg));
    }

    D3SceneRayAccelerator unbuilt;
    {
        const float org[3] = { 0, 0, 80 };
        const float dir[3] = { 1, 0, 0 };
        D3SceneProbeHit hSlow, hUnbuilt;
        const bool s = ProbeD3EditorSceneRay(scene, org, dir, 1000.0f, hSlow);
        const bool f = ProbeD3EditorSceneRayFast(scene, unbuilt, org, dir, 1000.0f, hUnbuilt, true);
        Expect(s && f && std::fabs(hSlow.distanceUnits - hUnbuilt.distanceUnits) < 1e-4f,
               "Unbuilt accelerator safely falls back to exact brute-force probe");
    }

    D3SceneRayAccelerator accel;
    BuildD3SceneRayAccelerator(scene, accel);
    Expect(accel.built && !accel.nodes.empty() && accel.triangles.size() == 15u,
           "BuildD3SceneRayAccelerator populates flat BVH nodes and skips overlayOnly");

    std::vector<std::array<float, 3>> dirs = {
        { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 },
    };
    for (int r = 0; r < QR_AUDIO_PROBE_RAYS; ++r)
    {
        std::array<float, 3> d{};
        qrAudioGetProbeRayDir(r, d.data());
        dirs.push_back(d);
    }

    const float origins[3][3] = {
        { 0.0f, 0.0f, 80.0f },
        { -100.0f, 50.0f, 40.0f },
        { 500.0f, 0.0f, 80.0f }, // outside box -> misses
    };
    bool allMatch = true;
    for (const auto &org : origins)
    {
        for (const auto &dir : dirs)
        {
            for (float maxDist : { 50.0f, 1024.0f })
            {
                D3SceneProbeHit hSlow, hFast;
                const bool s = ProbeD3EditorSceneRay(scene, org, dir.data(), maxDist, hSlow);
                const bool f = ProbeD3EditorSceneRayFast(scene, accel, org, dir.data(), maxDist,
                                                         hFast, false);
                if (s != f ||
                    (s && (std::fabs(hSlow.distanceUnits - hFast.distanceUnits) >= 1e-3f ||
                           hSlow.surfaceIndex != hFast.surfaceIndex ||
                           hSlow.textureName != hFast.textureName ||
                           hSlow.isSky != hFast.isSky)))
                {
                    allMatch = false;
                    break;
                }
            }
        }
    }
    Expect(allMatch, "Flat BVH matches brute-force across 420+ axis/spherical/miss/cutoff rays");

    // Empty / overlay-only scene with built accelerator
    EditorScene emptyScene;
    D3SceneRayAccelerator emptyAccel;
    BuildD3SceneRayAccelerator(emptyScene, emptyAccel);
    D3SceneProbeHit emptyHit;
    const float org0[3] = { 0, 0, 0 };
    const float dir0[3] = { 1, 0, 0 };
    Expect(!ProbeD3EditorSceneRayFast(emptyScene, emptyAccel, org0, dir0, 100.0f, emptyHit, true),
           "Built BVH on empty scene cleanly reports miss");
}

} // namespace

int main(int argc, char **argv)
{
    RegisterD3EditorFormatAdapter();
    if (argc == 5 && std::string_view(argv[1]) == "--export-lights")
    {
        return ExportLightsYamlCli(argv[2], argv[3], argv[4]);
    }
    RunSyntheticTests();
    RunSyntheticBugRegressionSuite();
    RunRealDoom3Checks();
    RunPlayerReflectionHelperChecks();
    RunEditorStandardLightBindingTests();
    RunFakeLightFlareFilterTests();
    RunEditableDecalOverlayTests();
    RunInvisibleCollisionMeshFilterTests();
    RunEditorBrightnessAndSignCutoutParityTests();
    RunImmutableFuncStaticTests();
    RunSurfaceOverrideCoordinateRemapTests();
    RunDynamicUidAndFireflyPolicyTests();
    RunQrayParamRegistryCompletenessTests();
    RunRigidInstancingHelperTests();
    RunEyeballAndDecalSpectrumBugTests();
    RunSingleSlotWorkerTests();
    RunFrontendPolicyTests();
    RunRasterBatcherTests();
    RunFlatBvhRayTests();

    if (gFailures == 0)
    {
        std::cout << "\nALL D3 PARITY TESTS PASSED\n";
        return 0;
    }
    std::cerr << "\nD3 PARITY TESTS FAILED: " << gFailures << " check(s)\n";
    return 1;
}
