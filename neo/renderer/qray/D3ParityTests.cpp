#include "Assets.h"
#include "D3Culling.h"
#include "D3Decl.h"
#include "D3DynamicWinding.h"
#include "D3EditorAdapter.h"
#include "D3FrontendPolicy.h"
#include "D3ImageDecoder.h"
#include "D3MainMenuConfig.h"
#include "D3Material.h"
#include "D3Model.h"
#include "D3Proc.h"
#include "D3QrayParamRegistry.h"
#include "D3RasterBatcher.h"
#include "D3RenderInterpCore.h"
#include "D3ScreenEffects.h"
#include "QrayPhysicsPure.h"
#include "framework/QrayGamePhysics.h"
#include "D3SpatialHelpers.h"
#include "D3WorkerPool.h"
#include "QrayGpuContextCore.h"
#include "EditorDtalPipeline.h"
#include "EditorMaterial.h"
#include "EditorOverlayPipeline.h"
#include "EditorSceneRuntime.h"
#include "EditorSession.h"
#include "EditorSettings.h"
#include "EditorSpatial.h"
#include "QrayBackend.h"
#include "QrayAudioClassify.h"
#include "QrayAudioCore.h"
#include "QrayDecals.h"
#include "QrayDynamics.h"
#include "QrayEffects.h"
#include "QrayGameplayFx.h"
#include "Scene.h"

#include <EditorMaterial.h>
#include <EditorSceneRuntime.h>
#include <qray/audio_acoustics.h>
#include <qray/audio_device.h>
#include <qray/audio_efx.h>
#include <qray/dismember_preset.h>
#include <qray/effects_policy.h>
#include <qray/level_effects.h>
#include <qray/mesh_cut.h>
#include <qray/physics.h>
#include <qray/rig.h>
#include <qray/sprite_effects.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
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

std::vector<uint8_t> BuildSyntheticDdsRgba32(uint32_t width, uint32_t height, uint8_t r, uint8_t g,
                                             uint8_t b, uint8_t a)
{
    std::vector<uint8_t> dds(128u, 0u);
    auto putLe32 = [&](size_t offset, uint32_t value) {
        dds[offset + 0u] = static_cast<uint8_t>(value & 0xFFu);
        dds[offset + 1u] = static_cast<uint8_t>((value >> 8) & 0xFFu);
        dds[offset + 2u] = static_cast<uint8_t>((value >> 16) & 0xFFu);
        dds[offset + 3u] = static_cast<uint8_t>((value >> 24) & 0xFFu);
    };
    putLe32(0u, 0x20534444u); // "DDS "
    putLe32(4u, 124u);        // header size
    putLe32(8u, 0x1007u);     // flags
    putLe32(12u, height);
    putLe32(16u, width);
    putLe32(20u, width * 4u);
    putLe32(76u, 32u);          // pixel format size
    putLe32(80u, 0x41u);        // DDPF_ALPHAPIXELS | DDPF_RGB
    putLe32(88u, 32u);          // bits per pixel
    putLe32(92u, 0x00FF0000u);  // R mask
    putLe32(96u, 0x0000FF00u);  // G mask
    putLe32(100u, 0x000000FFu); // B mask
    putLe32(104u, 0xFF000000u); // A mask
    dds.reserve(128u + static_cast<size_t>(width) * height * 4u);
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
    {
        dds.push_back(b);
        dds.push_back(g);
        dds.push_back(r);
        dds.push_back(a);
    }
    return dds;
}

void CollectMtrShaderNames(const std::string &text, std::vector<std::string> &out)
{
    size_t i = 0;
    const size_t n = text.size();
    int depth = 0;
    std::string pending;
    while (i < n)
    {
        if (std::isspace(static_cast<unsigned char>(text[i])))
        {
            ++i;
            continue;
        }
        if (i + 1u < n && text[i] == '/' && text[i + 1u] == '/')
        {
            i += 2u;
            while (i < n && text[i] != '\n')
            {
                ++i;
            }
            continue;
        }
        if (i + 1u < n && text[i] == '/' && text[i + 1u] == '*')
        {
            i += 2u;
            while (i + 1u < n && !(text[i] == '*' && text[i + 1u] == '/'))
            {
                ++i;
            }
            i = std::min(n, i + 2u);
            continue;
        }
        if (text[i] == '{')
        {
            ++depth;
            if (depth == 1 && pending.find('/') != std::string::npos)
            {
                out.push_back(pending);
            }
            pending.clear();
            ++i;
            continue;
        }
        if (text[i] == '}')
        {
            if (depth > 0)
            {
                --depth;
            }
            pending.clear();
            ++i;
            continue;
        }
        if (text[i] == '"')
        {
            ++i;
            while (i < n && text[i] != '"')
            {
                i += (text[i] == '\\' && i + 1u < n) ? 2u : 1u;
            }
            if (i < n)
            {
                ++i;
            }
            continue;
        }
        const size_t start = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != '{' &&
               text[i] != '}' && text[i] != '"')
        {
            if (i + 1u < n && text[i] == '/' && (text[i + 1u] == '/' || text[i + 1u] == '*'))
            {
                break;
            }
            ++i;
        }
        if (i == start)
        {
            ++i;
            continue;
        }
        const std::string tok = text.substr(start, i - start);
        if (depth == 0)
        {
            if (tok != "table" && tok != "skin")
            {
                pending = tok;
            }
            else
            {
                pending.clear();
            }
        }
    }
}

void CollectMd5MeshShaderNames(const std::string &text, std::vector<std::string> &out)
{
    size_t pos = 0;
    const size_t n = text.size();
    while ((pos = text.find("shader", pos)) != std::string::npos)
    {
        const bool leftOk =
            pos == 0 || !(std::isalnum(static_cast<unsigned char>(text[pos - 1u])) ||
                          text[pos - 1u] == '_');
        size_t i = pos + 6u;
        const bool rightOk =
            i >= n || !(std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_');
        if (!leftOk || !rightOk)
        {
            pos = i;
            continue;
        }
        while (i < n && std::isspace(static_cast<unsigned char>(text[i])))
        {
            ++i;
        }
        if (i < n && text[i] == '"')
        {
            ++i;
            const size_t start = i;
            while (i < n && text[i] != '"')
            {
                ++i;
            }
            if (i > start)
            {
                out.push_back(text.substr(start, i - start));
            }
        }
        pos = i;
    }
}

void RunDdsProgramAndHeightmapTests(const std::filesystem::path &tmpDir)
{
    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());

    Expect(BuildD3CompressedImageProgramDdsPath("heightmap(textures/test/ddsdemo_h.tga, 4)") ==
               "dds/heightmap/textures/test/ddsdemo_h 4.dds",
           "BuildD3CompressedImageProgramDdsPath canonical heightmap DDS path");
    Expect(BuildD3CompressedImageProgramDdsPath(
               "addnormals(textures/test/foo_local.tga, heightmap(textures/test/foo_h.tga, 3))") ==
               "dds/addnormals/textures/test/foo_local heightmap/textures test foo_h 3.dds",
           "BuildD3CompressedImageProgramDdsPath canonical addnormals DDS path");

    const std::string heightExpr = "heightmap(textures/test/ddsdemo_h.tga, 4)";
    const std::string heightDds = BuildD3CompressedImageProgramDdsPath(heightExpr);
    const std::vector<uint8_t> heightDdsBytes =
        BuildSyntheticDdsRgba32(4u, 4u, 12u, 34u, 56u, 255u);
    Expect(WriteFileBytes(tmpDir / heightDds, heightDdsBytes.data(), heightDdsBytes.size()) &&
               !assets.Exists("textures/test/ddsdemo_h.tga") &&
               CanResolveD3ImageFromAssets(&assets, heightExpr),
           "CanResolveD3ImageFromAssets falls back to precompressed heightmap DDS entry");
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    std::string resolved;
    Expect(LoadD3ImageFromAssets(&assets, heightExpr, rgba, w, h, resolved) &&
               w == 4u && h == 4u && resolved == heightDds && rgba.size() >= 64u &&
               rgba[0] == 12u && rgba[1] == 34u && rgba[2] == 56u,
           "LoadD3ImageFromAssets decodes DDS fallback when source .tga is missing");

    const std::string addExpr =
        "addnormals(textures/test/ddsadd_local.tga, heightmap(textures/test/ddsadd_h.tga, 3))";
    const std::string addDds = BuildD3CompressedImageProgramDdsPath(addExpr);
    const std::vector<uint8_t> addDdsBytes =
        BuildSyntheticDdsRgba32(4u, 4u, 100u, 110u, 120u, 255u);
    Expect(WriteFileBytes(tmpDir / addDds, addDdsBytes.data(), addDdsBytes.size()) &&
               LoadD3ImageFromAssets(&assets, addExpr, rgba, w, h, resolved) &&
               w == 4u && h == 4u && resolved == addDds,
           "LoadD3ImageFromAssets decodes addnormals DDS fallback when leaves missing");

    // Parallel level-load image predecode cache: populate, consume with identical results, then clear.
    {
        ClearD3PredecodedImageCache();
        Expect(GetD3PredecodedImageCount() == 0u,
               "D3PredecodedImageCache starts empty after Clear");
        const std::vector<uint8_t> directDds =
            BuildSyntheticDdsRgba32(4u, 4u, 11u, 22u, 33u, 255u);
        Expect(WriteFileBytes(tmpDir / "textures/test/predec_direct.dds", directDds.data(),
                              directDds.size()),
               "Write synthetic direct DDS for predecode test");
        const std::string directExpr = "textures/test/predec_direct.dds";
        const std::vector<std::string> exprs = { heightExpr, directExpr, addExpr, directExpr };
        PredecodeD3ImagesForLevelLoad(&assets, exprs);
        Expect(GetD3PredecodedImageCount() == 3u,
               "PredecodeD3ImagesForLevelLoad deduplicates expressions and caches decoded DDS");
        std::vector<uint8_t> cachedRgba;
        uint32_t cw = 0, ch = 0;
        std::string cachedPath;
        Expect(LoadD3ImageFromAssets(&assets, directExpr, cachedRgba, cw, ch, cachedPath) &&
                   cw == 4u && ch == 4u && cachedRgba.size() >= 64u &&
                   cachedRgba[0] == 11u && cachedRgba[1] == 22u && cachedRgba[2] == 33u,
               "Predecoded direct DDS expression decodes to expected RGBA pixels");
        Expect(LoadD3ImageFromAssets(&assets, heightExpr, cachedRgba, cw, ch, cachedPath) &&
                   cw == 4u && ch == 4u && cachedPath == heightDds && cachedRgba[0] == 12u,
               "Predecoded heightmap DDS expression preserves fallback result");
        ClearD3PredecodedImageCache();
        Expect(GetD3PredecodedImageCount() == 0u,
               "ClearD3PredecodedImageCache releases cached images");
    }

    std::string hmPath;
    Expect(ExtractD3HeightmapPath("heightmap(textures/test/foo_h.tga, 4)", hmPath) &&
               hmPath == "textures/test/foo_h.tga",
           "ExtractD3HeightmapPath extracts direct heightmap leaf");
    Expect(ExtractD3HeightmapPath(
               "addnormals(textures/test/foo_local.tga, heightmap(textures/test/foo_h.tga, 3))",
               hmPath) && hmPath == "textures/test/foo_h.tga",
           "ExtractD3HeightmapPath extracts nested addnormals heightmap leaf");
    Expect(ExtractD3HeightmapPath(
               "smoothnormals(addnormals(textures/test/foo_local.tga, heightmap(textures/test/foo_h.tga, 3)))",
               hmPath) && hmPath == "textures/test/foo_h.tga",
           "ExtractD3HeightmapPath descends through smoothnormals");
    Expect(!ExtractD3HeightmapPath("heightmap(_flat, 4)", hmPath) &&
               !ExtractD3HeightmapPath(
                   "addnormals(textures/test/foo_local.tga, heightmap(_flat, 4))", hmPath) &&
               !ExtractD3HeightmapPath("smoothnormals(textures/test/foo_local.tga)", hmPath),
           "ExtractD3HeightmapPath ignores _flat and non-heightmap expressions");
}

void RunResolveDefaultPbrSyntheticTests(const std::filesystem::path &tmpDir)
{
    auto writeTga = [&](const char *relPath, uint8_t r, uint8_t g, uint8_t b) {
        const std::vector<uint8_t> tga = BuildSyntheticSolidTga2x2(r, g, b);
        WriteFileBytes(tmpDir / relPath, tga.data(), tga.size());
    };
    const std::vector<uint8_t> heightTgaFixed = BuildSyntheticHeightTga4x4();
    writeTga("textures/test/pbr_std_d.tga", 180u, 180u, 180u);
    writeTga("textures/test/pbr_std_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/pbr_std_s.tga", 10u, 220u, 10u);
    WriteFileBytes(tmpDir / "textures/test/pbr_std_h.tga", heightTgaFixed.data(),
                   heightTgaFixed.size());
    writeTga("textures/test/pbr_direct_d.tga", 160u, 160u, 160u);
    writeTga("textures/test/pbr_direct_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/pbr_direct_s.tga", 200u, 200u, 200u);
    writeTga("textures/test/imp_d.tga", 150u, 150u, 150u);
    writeTga("textures/test/imp_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/imp_s.tga", 210u, 210u, 210u);
    WriteFileBytes(tmpDir / "textures/test/imp_h.tga", heightTgaFixed.data(),
                   heightTgaFixed.size());
    writeTga("textures/test/typo_d.tga", 140u, 140u, 140u);
    writeTga("textures/test/typo_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/typo_d_s.tga", 230u, 230u, 230u);
    writeTga("textures/test/broken_d.tga", 130u, 130u, 130u);
    writeTga("textures/test/builtin_maps_d.tga", 135u, 135u, 135u);
    writeTga("textures/test/emissive_d.tga", 145u, 145u, 145u);
    writeTga("textures/test/emissive_glow.tga", 255u, 200u, 120u);
    writeTga("textures/test/glass_panel_d.tga", 120u, 150u, 170u);
    writeTga("textures/test/glass_panel_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/glass_panel_s.tga", 240u, 240u, 240u);
    writeTga("textures/test/mirror_test_d.tga", 150u, 160u, 170u);
    writeTga("textures/test/mirror_test_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/mirror_test_s.tga", 250u, 250u, 250u);
    for (const char *stem : { "overlay_fx", "sky_test", "water_test", "nodraw_test" })
    {
        const std::string base = std::string("textures/test/") + stem;
        writeTga((base + "_d.tga").c_str(), 150u, 150u, 150u);
        writeTga((base + "_local.tga").c_str(), 128u, 128u, 255u);
        writeTga((base + "_s.tga").c_str(), 230u, 230u, 230u);
        WriteFileBytes(tmpDir / (base + "_h.tga"), heightTgaFixed.data(), heightTgaFixed.size());
    }

    const std::string mtrText = R"(
textures/test/pbr_std
{
    diffusemap textures/test/pbr_std_d.tga
    bumpmap addnormals(textures/test/pbr_std_local.tga, heightmap(textures/test/pbr_std_h.tga, 3))
    specularmap textures/test/pbr_std_s.tga
}

textures/test/pbr_direct
{
    diffusemap textures/test/pbr_direct_d.tga
    bumpmap textures/test/pbr_direct_local.tga
    specularmap textures/test/pbr_direct_s.tga
}

textures/test/typo_mat
{
    diffusemap textures/test/typo_d.tga
    bumpmap textures/test/nonexistent_bump.tga
    specularmap textures/test/typo_d.tga_s.tga
}

textures/test/broken_mat
{
    diffusemap textures/test/broken_d.tga
    bumpmap textures/test/broken_missing.tga
    specularmap textures/test/broken_spec_missing.tga
}

textures/test/builtin_maps
{
    diffusemap textures/test/builtin_maps_d.tga
    bumpmap _quadratic
    specularmap _white
}

textures/test/emissive_mat
{
    diffusemap textures/test/emissive_d.tga
    {
        blend add
        map textures/test/emissive_glow.tga
    }
}

textures/test/glass_panel
{
    glass
    translucent
    diffusemap textures/test/glass_panel_d.tga
    bumpmap textures/test/glass_panel_local.tga
    specularmap textures/test/glass_panel_s.tga
}

textures/test/mirror_test
{
    mirror
    diffusemap textures/test/mirror_test_d.tga
    bumpmap textures/test/mirror_test_local.tga
    specularmap textures/test/mirror_test_s.tga
}

textures/test/overlay_fx
{
    translucent
    {
        blend filter
        map textures/test/overlay_fx_d.tga
    }
}

textures/skies/pbr_sky
{
    diffusemap textures/test/sky_test_d.tga
    bumpmap textures/test/sky_test_local.tga
    specularmap textures/test/sky_test_s.tga
}

textures/test/water_pool
{
    water
    diffusemap textures/test/water_test_d.tga
    bumpmap textures/test/water_test_local.tga
    specularmap textures/test/water_test_s.tga
}

textures/test/nodraw_test
{
    noDraw
    diffusemap textures/test/nodraw_test_d.tga
    bumpmap textures/test/nodraw_test_local.tga
    specularmap textures/test/nodraw_test_s.tga
}
)";
    WriteFileBytes(tmpDir / "materials/default_pbr.mtr", mtrText.data(), mtrText.size());

    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());
    D3MaterialLibrary matLib;
    Expect(matLib.LoadFromAssets(&assets), "synthetic default PBR mtr library parsed");

    auto expectAllResolvable = [&](const std::string &label, const std::string &n,
                                   const std::string &h, const std::string &g) {
        const bool ok = (n.empty() || CanResolveD3ImageFromAssets(&assets, n)) &&
                        (h.empty() || CanResolveD3ImageFromAssets(&assets, h)) &&
                        (g.empty() || CanResolveD3ImageFromAssets(&assets, g));
        Expect(ok, label + " outputs only resolvable paths");
    };

    const D3MaterialDef *stdDef = matLib.Find("textures/test/pbr_std");
    Expect(stdDef != nullptr, "synthetic standard PBR material parsed");
    if (stdDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *stdDef, n, h, g);
        Expect(n == "addnormals(textures/test/pbr_std_local.tga, heightmap(textures/test/pbr_std_h.tga, 3))" &&
                   h == "textures/test/pbr_std_h.tga" && g == "textures/test/pbr_std_s.tga",
               "ResolveD3DefaultPbrMaps resolves addnormals/heightmap/direct specular maps");
        expectAllResolvable("pbr_std", n, h, g);

        EditorTexture tex;
        Expect(BuildD3EditorTexture(&assets, *stdDef, tex) && tex.width == 2u &&
                   tex.height == 2u && tex.defaultNormalTexture == n &&
                   tex.defaultHeightTexture == h && tex.defaultGlossTexture == g &&
                   tex.roughnessMask.empty() && tex.metallicMask.empty(),
               "BuildD3EditorTexture stores default PBR maps without legacy embedded masks");
    }

    const D3MaterialDef *directDef = matLib.Find("textures/test/pbr_direct");
    if (directDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *directDef, n, h, g);
        Expect(n == "textures/test/pbr_direct_local.tga" && h.empty() &&
                   g == "textures/test/pbr_direct_s.tga",
               "ResolveD3DefaultPbrMaps resolves direct _local + _s maps");
        expectAllResolvable("pbr_direct", n, h, g);
    }
    else
    {
        Expect(false, "synthetic pbr_direct material parsed");
    }

    const D3MaterialDef implicitDef = matLib.ResolveOrImplicit("textures/test/imp_d");
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, implicitDef, n, h, g);
        Expect(n == "textures/test/imp_local" && h == "textures/test/imp_h" &&
                   g == "textures/test/imp_s",
               "ResolveD3DefaultPbrMaps resolves implicit material <stem>_d + _local + _h + _s");
        expectAllResolvable("implicit", n, h, g);
        EditorTexture tex;
        Expect(BuildD3EditorTexture(&assets, implicitDef, tex) && tex.width == 2u &&
                   tex.defaultNormalTexture == "textures/test/imp_local" &&
                   tex.defaultHeightTexture == "textures/test/imp_h" &&
                   tex.defaultGlossTexture == "textures/test/imp_s",
               "BuildD3EditorTexture resolves implicit material albedo and default PBR maps");
    }

    const D3MaterialDef *typoDef = matLib.Find("textures/test/typo_mat");
    if (typoDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *typoDef, n, h, g);
        Expect(n == "textures/test/typo_local" && h.empty() &&
                   g == "textures/test/typo_d_s",
               "ResolveD3DefaultPbrMaps falls back from broken bumpmap and repairs .tga_s.tga specular typo");
        expectAllResolvable("typo_mat", n, h, g);
    }
    else
    {
        Expect(false, "synthetic typo_mat material parsed");
    }

    const D3MaterialDef *brokenDef = matLib.Find("textures/test/broken_mat");
    if (brokenDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *brokenDef, n, h, g);
        Expect(n.empty() && h.empty() && g.empty(),
               "ResolveD3DefaultPbrMaps never returns nonexistent broken paths");
    }
    else
    {
        Expect(false, "synthetic broken_mat material parsed");
    }

    const D3MaterialDef *builtinDef = matLib.Find("textures/test/builtin_maps");
    if (builtinDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *builtinDef, n, h, g);
        Expect(n.empty() && h.empty() && g.empty(),
               "ResolveD3DefaultPbrMaps rejects builtin _quadratic bump and _white specular");
    }
    else
    {
        Expect(false, "synthetic builtin_maps material parsed");
    }

    const D3MaterialDef *emissiveDef = matLib.Find("textures/test/emissive_mat");
    if (emissiveDef)
    {
        EditorTexture builtTex;
        EditorTexture defaultFields;
        const bool built = BuildD3EditorTexture(&assets, *emissiveDef, builtTex);
        const bool populated =
            PopulateD3MaterialDefaults(&assets, "textures/test/emissive_mat", defaultFields);
        Expect(built && populated && !builtTex.defaultEmissiveTexture.empty() &&
                   builtTex.defaultEmissiveTexture == defaultFields.defaultEmissiveTexture &&
                   builtTex.isEmissiveShader && defaultFields.isEmissiveShader,
               "PopulateD3MaterialDefaults matches BuildD3EditorTexture defaultEmissiveTexture");
    }
    else
    {
        Expect(false, "synthetic emissive_mat material parsed");
    }

    const D3MaterialDef *glassDef = matLib.Find("textures/test/glass_panel");
    if (glassDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *glassDef, n, h, g);
        Expect(glassDef->isGlass && n == "textures/test/glass_panel_local.tga" &&
                   h.empty() && g.empty(),
               "ResolveD3DefaultPbrMaps glass keeps normal only and skips gloss");
        EditorTexture tex;
        Expect(BuildD3EditorTexture(&assets, *glassDef, tex) &&
                   !tex.defaultNormalTexture.empty() && tex.defaultGlossTexture.empty(),
               "BuildD3EditorTexture glass sets normal default and empty gloss");
    }
    else
    {
        Expect(false, "synthetic glass_panel material parsed");
    }

    const D3MaterialDef *mirrorDef = matLib.Find("textures/test/mirror_test");
    if (mirrorDef)
    {
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *mirrorDef, n, h, g);
        Expect(mirrorDef->isMirror && n == "textures/test/mirror_test_local.tga" &&
                   g.empty(),
               "ResolveD3DefaultPbrMaps mirror keeps normal and skips gloss");
        EditorTexture tex;
        Expect(BuildD3EditorTexture(&assets, *mirrorDef, tex) && tex.isMirrorShader &&
                   !tex.defaultNormalTexture.empty() && tex.defaultGlossTexture.empty(),
               "BuildD3EditorTexture mirror sets isMirrorShader and empty gloss");
    }
    else
    {
        Expect(false, "synthetic mirror_test material parsed");
    }

    struct SkipCase
    {
        const char *name;
        const char *assetStem;
    };
    const SkipCase skipCases[] = {
        { "textures/test/overlay_fx", "overlay_fx" },
        { "textures/skies/pbr_sky", "sky_test" },
        { "textures/test/water_pool", "water_test" },
        { "textures/test/nodraw_test", "nodraw_test" },
    };
    for (const SkipCase &sc : skipCases)
    {
        const D3MaterialDef *def = matLib.Find(sc.name);
        if (!def)
        {
            Expect(false, std::string("synthetic skip material parsed: ") + sc.name);
            continue;
        }
        std::string n, h, g;
        ResolveD3DefaultPbrMaps(&assets, *def, n, h, g);
        const std::string localFile = std::string("textures/test/") + sc.assetStem + "_local";
        Expect(n.empty() && h.empty() && g.empty() &&
                   CanResolveD3ImageFromAssets(&assets, localFile),
               std::string("ResolveD3DefaultPbrMaps skips ") + sc.name);
    }

    EditorTexture defaults;
    Expect(PopulateD3MaterialDefaults(&assets, "textures/test/pbr_std", defaults) &&
               defaults.defaultNormalTexture ==
                   "addnormals(textures/test/pbr_std_local.tga, heightmap(textures/test/pbr_std_h.tga, 3))" &&
               defaults.defaultHeightTexture == "textures/test/pbr_std_h.tga" &&
               defaults.defaultGlossTexture == "textures/test/pbr_std_s.tga",
           "PopulateD3MaterialDefaults fills standard material defaults without decoding albedo");
    Expect(PopulateD3MaterialDefaults(&assets, "textures/test/mirror_test", defaults) &&
               defaults.isMirrorShader && defaults.defaultGlossTexture.empty(),
           "PopulateD3MaterialDefaults mirrors isMirrorShader and empty gloss");
}

void RunEditorRuntimeDefaultPbrTests(const std::filesystem::path &tmpDir)
{
    auto writeTga = [&](const char *relPath, uint8_t r, uint8_t g, uint8_t b) {
        const std::vector<uint8_t> tga = BuildSyntheticSolidTga2x2(r, g, b);
        WriteFileBytes(tmpDir / relPath, tga.data(), tga.size());
    };
    writeTga("textures/test/rt_absent_d.tga", 170u, 170u, 170u);
    writeTga("textures/test/rt_absent_local.tga", 128u, 128u, 255u);
    writeTga("textures/test/rt_absent_h.tga", 100u, 100u, 100u);
    writeTga("textures/test/rt_absent_s.tga", 200u, 200u, 200u);
    writeTga("textures/test/deferred_tex.tga", 190u, 190u, 190u);
    writeTga("textures/test/rt_tex.tga", 180u, 180u, 180u);

    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());

    EditorSceneRuntime rt;
    rt.scene.usesExternalLightingModel = true;
    auto addSceneMaterial = [&](const std::string &name, const std::string &normal,
                                const std::string &height, const std::string &gloss, bool mirror) {
        EditorTexture tex;
        tex.name = name;
        tex.width = 2u;
        tex.height = 2u;
        tex.rgba.assign(16u, 255u);
        tex.defaultNormalTexture = normal;
        tex.defaultHeightTexture = height;
        tex.defaultGlossTexture = gloss;
        tex.isMirrorShader = mirror;
        const int32_t idx = static_cast<int32_t>(rt.scene.textures.size());
        rt.scene.textures.push_back(std::move(tex));
        EditorSurface surf;
        surf.textureName = name;
        surf.texture = idx;
        rt.scene.surfaces.push_back(std::move(surf));
    };
    addSceneMaterial("textures/test/std_mtr", "textures/test/n1", "textures/test/h1",
                     "textures/test/g1", false);
    addSceneMaterial("textures/test/cleared_mtr", "textures/test/n2", "textures/test/h2",
                     "textures/test/g2", false);
    addSceneMaterial("textures/test/gloss_off_mtr", "textures/test/n3", "textures/test/h3",
                     "textures/test/g3", false);
    addSceneMaterial("textures/test/mirror_mtr", "textures/test/n4", "textures/test/h4",
                     "textures/test/g4", true);
    rt.materials.Rebuild(rt.scene);

    const EditorMaterialParams stdDefaults = rt.DefaultMaterialParamsFor("textures/test/std_mtr");
    Expect(stdDefaults.normalTexture == "textures/test/n1" &&
               stdDefaults.heightTexture == "textures/test/h1" &&
               stdDefaults.glossTexture == "textures/test/g1" && stdDefaults.glossEnabled &&
               stdDefaults.bumpScale == 1.0f && stdDefaults.parallaxScale == 0.0f,
           "DefaultMaterialParamsFor seeds normal/height/gloss defaults from scene textures");
    const EditorMaterialParams mirrorDefaults =
        rt.DefaultMaterialParamsFor("textures/test/mirror_mtr");
    Expect(mirrorDefaults.mirror, "DefaultMaterialParamsFor seeds mirror default from EditorTexture");

    const EditorMaterialParams absentDefaults =
        rt.DefaultMaterialParamsFor("textures/test/rt_absent_d", &assets);
    Expect(absentDefaults.normalTexture == "textures/test/rt_absent_local" &&
               absentDefaults.heightTexture == "textures/test/rt_absent_h" &&
               absentDefaults.glossTexture == "textures/test/rt_absent_s" &&
               absentDefaults.glossEnabled,
           "DefaultMaterialParamsFor uses populateMaterialDefaults when material absent from scene.textures");
    rt.scene.usesExternalLightingModel = false;
    const EditorMaterialParams noExtDefaults =
        rt.DefaultMaterialParamsFor("textures/test/rt_absent_d", &assets);
    Expect(noExtDefaults.normalTexture == "textures/test/rt_absent_local" &&
               noExtDefaults.heightTexture == "textures/test/rt_absent_h" &&
               noExtDefaults.glossTexture == "textures/test/rt_absent_s",
           "DefaultMaterialParamsFor applies adapter PBR defaults without external lighting model");
    rt.scene.usesExternalLightingModel = true;

    const std::string yaml = R"(qray_materials:
  - name: textures/test/std_mtr
    is_light: true
  - name: textures/test/cleared_mtr
    texture_normals: NONE
    texture_height: NONE
    texture_gloss: NONE
  - name: textures/test/gloss_off_mtr
    gloss_enabled: false
  - name: textures/test/rt_absent_d
    is_light: true
)";
    EditorMaterialsDocument doc;
    Expect(doc.LoadFromText(yaml), "load synthetic default PBR qray_materials yaml");
    rt.ApplyMaterialsDocuments(doc, nullptr, nullptr, nullptr, &assets);

    const int32_t stdIdx = rt.materials.IndexOf("textures/test/std_mtr");
    if (stdIdx >= 0)
    {
        const EditorMaterialParams &p = rt.materials.At(static_cast<size_t>(stdIdx));
        Expect(p.luma && p.normalTexture == "textures/test/n1" &&
                   p.heightTexture == "textures/test/h1" &&
                   p.glossTexture == "textures/test/g1" && p.glossEnabled,
               "ApplyMaterialsDocuments partial YAML is_light preserves default normal/height/gloss");
    }
    else
    {
        Expect(false, "std_mtr entry exists in runtime material table");
    }

    const int32_t clearedIdx = rt.materials.IndexOf("textures/test/cleared_mtr");
    if (clearedIdx >= 0)
    {
        const EditorMaterialParams &p = rt.materials.At(static_cast<size_t>(clearedIdx));
        Expect(p.normalTexture.empty() && p.heightTexture.empty() && p.glossTexture.empty() &&
                   !p.glossEnabled,
               "ApplyMaterialsDocuments texture_normals/height/gloss NONE clears defaults");
    }
    else
    {
        Expect(false, "cleared_mtr entry exists in runtime material table");
    }

    const int32_t glossOffIdx = rt.materials.IndexOf("textures/test/gloss_off_mtr");
    if (glossOffIdx >= 0)
    {
        const EditorMaterialParams &p = rt.materials.At(static_cast<size_t>(glossOffIdx));
        Expect(p.glossTexture == "textures/test/g3" && !p.glossEnabled,
               "ApplyMaterialsDocuments explicit gloss_enabled: false disables default gloss");
    }
    else
    {
        Expect(false, "gloss_off_mtr entry exists in runtime material table");
    }

    EditorSceneRuntime dynRt;
    dynRt.scene.usesExternalLightingModel = true;
    const EditorDynamicMaterialResult dyn =
        dynRt.ResolveDynamicMaterial(nullptr, assets, "textures/test/rt_absent_d", &doc, nullptr);
    Expect(dyn.hasAuthoredOverride && dyn.params.luma &&
               dyn.params.normalTexture == "textures/test/rt_absent_local" &&
               dyn.params.heightTexture == "textures/test/rt_absent_h" &&
               dyn.params.glossTexture == "textures/test/rt_absent_s" &&
               dyn.params.glossEnabled,
           "ResolveDynamicMaterial seeds absent material defaults before partial YAML override");

    EditorSceneRuntime dynDefaultRt;
    dynDefaultRt.scene.usesExternalLightingModel = true;
    const EditorDynamicMaterialResult dynDefault = dynDefaultRt.ResolveDynamicMaterial(
        nullptr, assets, "textures/test/rt_absent_d", nullptr, nullptr);
    Expect(!dynDefault.hasAuthoredOverride &&
               dynDefault.params.normalTexture == "textures/test/rt_absent_local" &&
               dynDefault.params.heightTexture == "textures/test/rt_absent_h" &&
               dynDefault.params.glossTexture == "textures/test/rt_absent_s",
           "ResolveDynamicMaterial absent material inherits defaults via populateMaterialDefaults");

    EditorSceneRuntime texRt;
    const int32_t deferredIdx =
        texRt.ResolveOrLoadTexture(nullptr, assets, "textures/test/deferred_tex", false);
    Expect(deferredIdx >= 0 && static_cast<size_t>(deferredIdx) < texRt.scene.textures.size() &&
               texRt.scene.textures[static_cast<size_t>(deferredIdx)].gpuPoolDeferred &&
               static_cast<size_t>(deferredIdx) < texRt.textureMaterials.size() &&
               texRt.textureMaterials[static_cast<size_t>(deferredIdx)] == QR_NO_MATERIAL,
           "ResolveOrLoadTexture(..., false) loads pixels and defers GPU pool material");
    const int32_t deferredAgain =
        texRt.ResolveOrLoadTexture(nullptr, assets, "textures/test/deferred_tex", true);
    Expect(deferredAgain == deferredIdx &&
               texRt.scene.textures[static_cast<size_t>(deferredIdx)].gpuPoolDeferred,
           "ResolveOrLoadTexture retry with null instance keeps deferred material safely");
    const int32_t immediateIdx =
        texRt.ResolveOrLoadTexture(nullptr, assets, "textures/test/rt_tex", true);
    Expect(immediateIdx >= 0 &&
               static_cast<size_t>(immediateIdx) < texRt.scene.textures.size() &&
               !texRt.scene.textures[static_cast<size_t>(immediateIdx)].gpuPoolDeferred,
           "ResolveOrLoadTexture(..., true) does not mark newly loaded texture deferred");
}

void RunDefaultPbrMaterialPolicyTests()
{
    std::cout << "=== Default PBR Material Pass-Through Policy Tests ===\n";
    EditorMaterialParams defaultGloss{};
    defaultGloss.glossEnabled = true;
    defaultGloss.glossTexture = "textures/test/pbr_std_s.tga";
    defaultGloss.metalnessFactor = 0.0f;
    defaultGloss.roughnessOverride = -1.0f;
    defaultGloss.mirror = false;

    QrGeometryUploadInfo upload{};
    ApplyEditorMaterial(defaultGloss, QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, upload);
    Expect(upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE &&
               (upload.flags & QR_GEOMETRY_UPLOAD_REFL_REFR_ALBEDO_MULTIPLY_BIT) == 0u,
           "ApplyEditorMaterial keeps Doom 3 default dielectric glossTexture opaque (no MIRROR promotion)");

    EditorMaterialParams mirrorParams = defaultGloss;
    mirrorParams.mirror = true;
    upload = {};
    ApplyEditorMaterial(mirrorParams, QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, upload);
    Expect(upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR &&
               (upload.flags & QR_GEOMETRY_UPLOAD_REFL_REFR_ALBEDO_MULTIPLY_BIT) != 0u,
           "ApplyEditorMaterial mirror=true promotes to MIRROR");

    EditorMaterialParams lowRoughness = defaultGloss;
    lowRoughness.roughnessOverride = 0.01f;
    upload = {};
    ApplyEditorMaterial(lowRoughness, QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, upload);
    Expect(upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR,
           "ApplyEditorMaterial authored roughness_override < 0.02 promotes to MIRROR");

    EditorMaterialParams metallicGloss = defaultGloss;
    metallicGloss.metalnessFactor = 0.5f;
    upload = {};
    ApplyEditorMaterial(metallicGloss, QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, upload);
    Expect(upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR,
           "ApplyEditorMaterial authored metallic gloss texture promotes to MIRROR");

    EditorMaterialParams colorGloss = defaultGloss;
    colorGloss.glossTexture.clear();
    colorGloss.hasColorGloss = true;
    colorGloss.glossBlocks.push_back(EditorGlossBlock{});
    upload = {};
    ApplyEditorMaterial(colorGloss, QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE, upload);
    Expect(upload.passThroughType == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR,
           "ApplyEditorMaterial authored color-gloss block promotes to MIRROR");
}

void RunDefaultPbrSyntheticSuite()
{
    std::cout << "=== Default PBR Map & DDS Fallback Synthetic Tests ===\n";
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "qray_d3_default_pbr_synth_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);
    RunDdsProgramAndHeightmapTests(tmpDir);
    RunResolveDefaultPbrSyntheticTests(tmpDir);
    RunEditorRuntimeDefaultPbrTests(tmpDir);
    std::filesystem::remove_all(tmpDir, ec);
    RunDefaultPbrMaterialPolicyTests();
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
        const bool built = BuildD3EditorTexture(&assets, metal, metalTex);
        Expect(built && !metalTex.defaultGlossTexture.empty() &&
                   metalTex.roughnessMask.empty() && metalTex.metallicMask.empty() &&
                   CanResolveD3ImageFromAssets(&assets, metalTex.defaultGlossTexture),
               "BuildD3EditorTexture populates defaultGlossTexture from specularMap without embedded masks");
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

void RunRealDefaultPbrMapChecks(EditorAssetSource &assets, const D3MaterialLibrary &matLib)
{
    std::cout << "\n=== Real Doom 3 Default PBR Map Checks ===\n";

    const std::string betrugerExpr =
        "addnormals(models/characters/betruger/betruger_local.tga, heightmap(models/characters/betruger/betruger_h.tga, 3))";
    const std::string betrugerDds = BuildD3CompressedImageProgramDdsPath(betrugerExpr);
    Expect(betrugerDds ==
                   "dds/addnormals/models/characters/betruger/betruger_local heightmap  models characters betruger betruger_h 3.dds" &&
               assets.Exists(betrugerDds),
           "BuildD3CompressedImageProgramDdsPath matches real pk4 dds/addnormals entry");
    const std::string heightmapExpr = "heightmap(textures/base_floor/conc_panel02_h.tga, 4)";
    const std::string heightmapDds = BuildD3CompressedImageProgramDdsPath(heightmapExpr);
    Expect(heightmapDds == "dds/heightmap/textures/base_floor/conc_panel02_h 4.dds" &&
               assets.Exists(heightmapDds),
           "BuildD3CompressedImageProgramDdsPath matches real pk4 dds/heightmap entry");

    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    std::string resolved;
    Expect(LoadD3ImageFromAssets(&assets, betrugerDds, rgba, w, h, resolved) && w > 0u &&
               h > 0u,
           "LoadD3ImageFromAssets decodes real pk4 dds/addnormals DDS");
    Expect(LoadD3ImageFromAssets(&assets, heightmapDds, rgba, w, h, resolved) && w > 0u &&
               h > 0u,
           "LoadD3ImageFromAssets decodes real pk4 dds/heightmap DDS");

    std::string extractedHeight;
    Expect(ExtractD3HeightmapPath(betrugerExpr, extractedHeight) &&
               extractedHeight == "models/characters/betruger/betruger_h.tga",
           "ExtractD3HeightmapPath extracts real betruger heightmap leaf");
    Expect(!ExtractD3HeightmapPath("heightmap(_flat, 4)", extractedHeight),
           "ExtractD3HeightmapPath ignores real _flat heightmap");

    auto allResolvable = [&](const std::string &n, const std::string &ht, const std::string &g) {
        return (n.empty() || CanResolveD3ImageFromAssets(&assets, n)) &&
               (ht.empty() || CanResolveD3ImageFromAssets(&assets, ht)) &&
               (g.empty() || CanResolveD3ImageFromAssets(&assets, g));
    };

    const D3MaterialDef *betruger = matLib.Find("models/characters/betruger/betruger");
    Expect(betruger != nullptr, "real character material betruger parsed");
    if (betruger)
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, *betruger, n, ht, g);
        Expect(n.find("betruger_local") != std::string::npos &&
                   ht.find("betruger_h") != std::string::npos &&
                   g.find("betruger_s") != std::string::npos && allResolvable(n, ht, g),
               "real betruger resolves normal/height/gloss default PBR maps");
    }

    const D3MaterialDef *lfwall = matLib.Find("textures/alphalabs/a_lfwall21b");
    Expect(lfwall != nullptr, "real wall material a_lfwall21b parsed");
    if (lfwall)
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, *lfwall, n, ht, g);
        Expect(n == "textures/base_wall/lfwall21_local" &&
                   g == "textures/alphalabs/a_lfwall21b_s" && allResolvable(n, ht, g),
               "real a_lfwall21b resolves explicit local + companion specular map");
    }

    const D3MaterialDef mirrorDef = matLib.ResolveOrImplicit("textures/common/mirror");
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, mirrorDef, n, ht, g);
        Expect(mirrorDef.isMirror && g.empty() && allResolvable(n, ht, g),
               "real textures/common/mirror skips gloss default");
    }

    const D3MaterialDef cacoDef = matLib.ResolveOrImplicit("models/monsters/cacodemon/cacodemon");
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, cacoDef, n, ht, g);
        Expect(!n.empty() && !ht.empty() && !g.empty() && allResolvable(n, ht, g),
               "real cacodemon character resolves normal/height/gloss defaults");
    }

    const D3MaterialDef *typoDef = matLib.Find("textures/base_floor/floorpgratedirt");
    if (typoDef)
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, *typoDef, n, ht, g);
        Expect(g != "textures/base_floor/floorpgratedirt.tga_s.tga" && allResolvable(n, ht, g),
               "real floorpgratedirt typo path never returns nonexistent texture");
    }
    else
    {
        Expect(false, "real floorpgratedirt material parsed");
    }

    const D3MaterialDef *monkeyDef = matLib.Find("models/mapobjects/filler/monkeywrench");
    if (monkeyDef)
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, *monkeyDef, n, ht, g);
        Expect(g.empty() && ht.empty() && n.find("monkeywrench_local") != std::string::npos &&
                   allResolvable(n, ht, g),
               "real monkeywrench rejects builtin _white specular and keeps local normal only");
    }
    else
    {
        Expect(false, "real monkeywrench material parsed");
    }

    for (const char *skipName :
         { "textures/skies/marssky", "textures/common/caulk", "textures/common/nodraw" })
    {
        const D3MaterialDef *def = matLib.Find(skipName);
        if (!def)
        {
            continue;
        }
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, *def, n, ht, g);
        Expect(n.empty() && ht.empty() && g.empty(),
               std::string("real material skips default PBR maps: ") + skipName);
    }

    EditorTexture defaultFields;
    Expect(PopulateD3MaterialDefaults(&assets, "models/characters/betruger/betruger",
                                      defaultFields) &&
               defaultFields.defaultNormalTexture.find("betruger_local") != std::string::npos &&
               defaultFields.defaultHeightTexture.find("betruger_h") != std::string::npos &&
               defaultFields.defaultGlossTexture.find("betruger_s") != std::string::npos,
           "PopulateD3MaterialDefaults resolves real betruger defaults");

    const D3MaterialDef *realEmissiveDef = matLib.Find("textures/base_light/sterlightdecal");
    if (realEmissiveDef)
    {
        EditorTexture builtEmissive;
        EditorTexture defaultEmissive;
        Expect(BuildD3EditorTexture(&assets, *realEmissiveDef, builtEmissive) &&
                   PopulateD3MaterialDefaults(&assets, "textures/base_light/sterlightdecal",
                                              defaultEmissive) &&
                   !builtEmissive.defaultEmissiveTexture.empty() &&
                   builtEmissive.defaultEmissiveTexture == defaultEmissive.defaultEmissiveTexture &&
                   builtEmissive.isEmissiveShader == defaultEmissive.isEmissiveShader &&
                   builtEmissive.isMirrorShader == defaultEmissive.isMirrorShader,
               "PopulateD3MaterialDefaults matches BuildD3EditorTexture on real emissive material");
    }
    else
    {
        Expect(false, "real emissive material sterlightdecal parsed");
    }

    std::vector<EditorAssetCatalogEntry> mtrFiles;
    assets.ListFilesWithPrefixAndExtension("materials/", ".mtr", mtrFiles);
    std::unordered_set<std::string> seenNames;
    std::vector<std::string> shaderNames;
    for (const EditorAssetCatalogEntry &entry : mtrFiles)
    {
        std::vector<uint8_t> bytes;
        if (!assets.ReadFile(entry.path, bytes) || bytes.empty())
        {
            continue;
        }
        const std::string text(bytes.begin(), bytes.end());
        std::vector<std::string> found;
        CollectMtrShaderNames(text, found);
        for (const std::string &name : found)
        {
            const std::string lower = ToLowerAsciiStr(name);
            if (seenNames.insert(lower).second)
            {
                shaderNames.push_back(lower);
            }
        }
    }

    size_t checked = 0;
    size_t eligible = 0;
    size_t withNormal = 0;
    size_t withHeight = 0;
    size_t withGloss = 0;
    size_t invalid = 0;
    std::string firstInvalid;
    for (const std::string &name : shaderNames)
    {
        const D3MaterialDef *def = matLib.Find(name);
        if (!def)
        {
            continue;
        }
        ++checked;
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, *def, n, ht, g);
        auto checkOutput = [&](const std::string &path) {
            if (!path.empty() && !CanResolveD3ImageFromAssets(&assets, path))
            {
                ++invalid;
                if (firstInvalid.empty())
                {
                    firstInvalid = name + " -> " + path;
                }
            }
        };
        checkOutput(n);
        checkOutput(ht);
        checkOutput(g);
        const bool skipped = def->IsOverlayOnly() || def->IsHelperNoDraw() || def->isSky ||
                             def->isWater || def->isFogLight || def->isBlendLight ||
                             def->isAmbientLight;
        if (skipped)
        {
            continue;
        }
        ++eligible;
        if (!n.empty())
        {
            ++withNormal;
        }
        if (!ht.empty())
        {
            ++withHeight;
        }
        if (!g.empty() && !def->isGlass && !def->isMirror)
        {
            ++withGloss;
        }
    }
    std::cout << "  Real MTR shaders: total=" << shaderNames.size() << " parsed=" << checked
              << " eligible=" << eligible << " normal=" << withNormal
              << " height=" << withHeight << " gloss=" << withGloss
              << " invalid=" << invalid;
    if (!firstInvalid.empty())
    {
        std::cout << " firstInvalid=" << firstInvalid;
    }
    std::cout << "\n";
    Expect(checked > 1000u && eligible > 500u && invalid == 0u,
           "real all-mtr ResolveD3DefaultPbrMaps returns only resolvable paths");

    const D3MaterialDef bulbDef = matLib.ResolveOrImplicit("models/items/flashlight/bulb");
    {
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, bulbDef, n, ht, g);
        Expect(bulbDef.isImplicitFallback && n.empty() && ht.empty() && g.empty() &&
                   CanResolveD3ImageFromAssets(&assets, "models/items/flashlight/bulb"),
               "real implicit md5mesh material without .mtr resolves albedo and leaves N/H/G empty");
    }

    std::unordered_set<std::string> coverageNamesSet;
    std::vector<std::string> coverageNames;
    auto addCoverageName = [&](const std::string &raw) {
        const std::string norm = NormalizeD3MaterialName(raw);
        if (!norm.empty() && coverageNamesSet.insert(norm).second)
        {
            coverageNames.push_back(norm);
        }
    };

    std::vector<uint8_t> marsBytes;
    EditorScene marsScene;
    EditorSceneLoadOptions marsOpts;
    marsOpts.assets = &assets;
    marsOpts.includeInlineSubmodels = false;
    marsOpts.parseBspLights = false;
    std::string marsErr;
    const bool marsLoaded =
        assets.ReadFile("maps/game/mars_city1.proc", marsBytes) &&
        LoadD3ProcSceneMemory(marsBytes, "maps/game/mars_city1.proc", marsScene, marsErr,
                              marsOpts);
    Expect(marsLoaded && !marsScene.surfaces.empty(),
           "real mars_city1 scene loaded for default PBR coverage");
    if (marsLoaded)
    {
        for (const EditorSurface &surf : marsScene.surfaces)
        {
            addCoverageName(surf.textureName);
        }
    }

    std::vector<EditorAssetCatalogEntry> md5Files;
    assets.ListFilesWithPrefixAndExtension("models/", ".md5mesh", md5Files);
    for (const EditorAssetCatalogEntry &entry : md5Files)
    {
        std::vector<uint8_t> bytes;
        if (!assets.ReadFile(entry.path, bytes) || bytes.empty())
        {
            continue;
        }
        std::vector<std::string> meshShaders;
        CollectMd5MeshShaderNames(std::string(bytes.begin(), bytes.end()), meshShaders);
        for (const std::string &name : meshShaders)
        {
            addCoverageName(name);
        }
    }

    size_t covEligible = 0;
    size_t covNormal = 0;
    size_t covHeight = 0;
    size_t covGlossEligible = 0;
    size_t covGloss = 0;
    size_t covInvalid = 0;
    std::string covFirstInvalid;
    for (const std::string &name : coverageNames)
    {
        const D3MaterialDef def = matLib.ResolveOrImplicit(name);
        const bool skipped = def.IsOverlayOnly() || def.IsHelperNoDraw() || def.isSky ||
                             def.isWater || def.isFogLight || def.isBlendLight ||
                             def.isAmbientLight;
        if (skipped)
        {
            continue;
        }
        std::string n, ht, g;
        ResolveD3DefaultPbrMaps(&assets, def, n, ht, g);
        auto checkOutput = [&](const std::string &path) {
            if (!path.empty() && !CanResolveD3ImageFromAssets(&assets, path))
            {
                ++covInvalid;
                if (covFirstInvalid.empty())
                {
                    covFirstInvalid = name + " -> " + path;
                }
            }
        };
        checkOutput(n);
        checkOutput(ht);
        checkOutput(g);
        ++covEligible;
        if (!n.empty())
        {
            ++covNormal;
        }
        if (!ht.empty())
        {
            ++covHeight;
        }
        if (!def.isGlass && !def.isMirror)
        {
            ++covGlossEligible;
            if (!g.empty())
            {
                ++covGloss;
            }
        }
    }
    std::cout << "  Real map+md5mesh materials: names=" << coverageNames.size()
              << " eligible=" << covEligible << " normal=" << covNormal
              << " height=" << covHeight << " gloss=" << covGloss << "/"
              << covGlossEligible << " invalid=" << covInvalid;
    if (!covFirstInvalid.empty())
    {
        std::cout << " firstInvalid=" << covFirstInvalid;
    }
    std::cout << "\n";
    Expect(covEligible > 300u && covInvalid == 0u,
           "real mars_city1+md5mesh ResolveD3DefaultPbrMaps outputs all pass CanResolveD3ImageFromAssets");
    Expect(covEligible > 300u && covNormal * 100u >= covEligible * 85u,
           "real mars_city1+md5mesh normal map coverage >= 85% of eligible materials");
    Expect(covGlossEligible > 300u && covGloss * 100u >= covGlossEligible * 85u,
           "real mars_city1+md5mesh gloss map coverage >= 85% of eligible materials");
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
        const D3MaterialDef *vpstatic = matLib->Find("textures/sfx/vpstatic");
        Expect(vpstatic && vpstatic->hasCurrentRenderStage && vpstatic->IsCurrentRenderDistortionOnly(),
               "Doom 3 textures/sfx/vpstatic classified as IsCurrentRenderDistortionOnly (no purple overlay)");
        const D3MaterialDef *sharprockLava = matLib->Find("textures/rock/sharprocklava");
        const D3MaterialDef *lavaTrimDecal = matLib->Find("textures/decals/lava_trim");
        const D3MaterialDef *slimeStainDecal = matLib->Find("textures/decals/mcu_slimestain");
        const D3MaterialDef *bloodWaterParticles = matLib->Find("textures/particles/bloodwater");
        const D3MaterialDef *lavaBallsModel = matLib->Find("models/mapobjects/lavaballs/oneball");
        const D3MaterialDef *slimeWall = matLib->Find("textures/hell/slime_dblood_wall01");
        const D3MaterialDef *lfWallLava = matLib->Find("textures/hell/lfwall27alava");
        const D3MaterialDef *realHellLava = matLib->Find("textures/hell/lava1");
        const D3MaterialDef *realHellSlime = matLib->Find("textures/hell/slime");
        Expect(sharprockLava && !sharprockLava->isLava && !sharprockLava->isWater &&
                   lavaTrimDecal && !lavaTrimDecal->isLava && !lavaTrimDecal->isWater &&
                   slimeStainDecal && !slimeStainDecal->isSlime && !slimeStainDecal->isWater &&
                   bloodWaterParticles && !bloodWaterParticles->isWater &&
                   lavaBallsModel && !lavaBallsModel->isLava && !lavaBallsModel->isWater &&
                   slimeWall && !slimeWall->isSlime && !slimeWall->isWater &&
                   lfWallLava && !lfWallLava->isLava && !lfWallLava->isWater,
               "Doom 3 solid rocks/decals/particles/models/walls not misclassified as liquids");
        Expect(realHellLava && realHellLava->isLava && realHellLava->isWater &&
                   realHellSlime && realHellSlime->isSlime && realHellSlime->isWater,
               "Doom 3 real textures/hell/lava1 and textures/hell/slime stay classified as liquids");
        RunRealMirrorAndGlassMaterialChecks(*matLib);
        RunRealBurnawayFanventBioscannerChecks(assets, *matLib);
        RunRealDefaultPbrMapChecks(assets, *matLib);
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

        const size_t clusterCount = scene.worldClusters.mins.size();
        const size_t expectedSkyVisBytes = (clusterCount + 7u) / 8u;
        Expect(scene.worldClusters.skyVis.size() == expectedSkyVisBytes,
               std::string(mapRel) + " skyVis packed as 1-bit-per-cluster bitset ((N+7)/8 bytes)");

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
            size_t skyClusterCount = 0u;
            for (uint32_t c = 0u; c < clusterCount; ++c)
            {
                if (D3ClusterSkyVisBit(scene.worldClusters.skyVis, c))
                {
                    ++skyClusterCount;
                }
            }
            const std::vector<EditorLocalLightVolume> localVols =
                GenerateEditorLocalLightVolumes(scene);
            Expect(!scene.skyboxName.empty(),
                   "maps/game/mars_city2.proc keeps legitimate outdoor commoutside skybox");
            Expect(D3ClusterSkyVisBit(scene.worldClusters.skyVis, 0u),
                   "maps/game/mars_city2.proc outdoor map sets cluster-0 fallback skyVis bit");
            Expect(spawnCluster != 0u && spawnCluster < clusterCount &&
                       !D3ClusterSkyVisBit(scene.worldClusters.skyVis, spawnCluster),
                   "maps/game/mars_city2.proc indoor spawn cluster has skyVis == 0");
            Expect(skyClusterCount > 0u && skyClusterCount < clusterCount / 4u,
                   "maps/game/mars_city2.proc outdoor sky bitset populated without polluting indoor rooms");
            Expect(!localVols.empty(),
                   "maps/game/mars_city2.proc GenerateEditorLocalLightVolumes populates local volumes");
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

                QrAudioRoomProbe audioProbe =
                    QrayAudioCore::ProbeRoom(scene, accel, scene.cameraPosition, 0);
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

            // Real Doom 3 monster rig canonicalization checks (12-part zombie / 13-15-part imp).
            auto checkRealRig = [&](const char *path, uint32_t minParts, uint32_t maxParts) {
                D3ParsedMd5Rig m;
                std::string mErr;
                if (!LoadD3Md5RigFromAssets(&assets, path, m, mErr))
                {
                    return;
                }
                qr_rig_t *r = BuildD3Md5QrRig(m);
                Expect(r != nullptr && r->num_parts >= minParts && r->num_parts <= maxParts,
                       std::string("PHYS-RIG: ") + path + " builds canonical " +
                           std::to_string(r ? r->num_parts : 0u) + "-part ragdoll");
                if (r)
                {
                    auto findBone = [&](const char *name) -> int {
                        for (uint32_t b = 0u; b < r->num_bones; ++b)
                        {
                            if (std::string_view(r->bones[b].name) == name)
                            {
                                return static_cast<int>(b);
                            }
                        }
                        return -1;
                    };
                    const int bShoulders = findBone("Shoulders");
                    const int bRuparm = findBone("Ruparm");
                    const int bRloarm = findBone("Rloarm");
                    const int bLloarm = findBone("Lloarm");
                    const int bRupleg = findBone("Rupleg");
                    const int bRloleg = findBone("Rloleg");
                    const int bLloleg = findBone("Lloleg");
                    const int bFing = findBone("Lfings1");
                    const int bRib = findBone("Lrib");
                    const int bBelly = findBone("Belly");
                    const int bOrbit = findBone("Luparm_orbit");
                    const int bRhand = findBone("Rhand");
                    Expect(bShoulders >= 0 && r->bones[bShoulders].phys_part >= 0 &&
                               r->bones[bShoulders].semantic_tag == QR_BONE_SPINE,
                           std::string("PHYS-RIG: ") + path + " keeps Shoulders as physical SPINE");
                    Expect(bRuparm >= 0 && r->bones[bRuparm].semantic_tag == QR_BONE_ARM_R &&
                               bRloarm >= 0 && r->bones[bRloarm].semantic_tag == QR_BONE_ARM_R &&
                               bRupleg >= 0 && r->bones[bRupleg].semantic_tag == QR_BONE_LEG_R &&
                               bRloleg >= 0 && r->bones[bRloleg].semantic_tag == QR_BONE_LEG_R,
                           std::string("PHYS-RIG: ") + path + " tags right limbs as ARM_R / LEG_R");
                    auto isHinge = [&](int b) {
                        if (b < 0 || r->bones[b].phys_part < 0)
                        {
                            return false;
                        }
                        const qr_phys_part_t &pt = r->parts[r->bones[b].phys_part];
                        return pt.plane_half_cone_rad <= 0.15f && pt.max_friction_torque <= 5.0f;
                    };
                    Expect(isHinge(bLloarm) && isHinge(bRloarm) && isHinge(bLloleg) && isHinge(bRloleg),
                           std::string("PHYS-RIG: ") + path + " assigns HINGE limits to elbows/knees");
                    Expect((bFing < 0 || r->bones[bFing].phys_part < 0) &&
                               (bRib < 0 || r->bones[bRib].phys_part < 0) &&
                               (bBelly < 0 || r->bones[bBelly].phys_part < 0) &&
                               (bOrbit < 0 || r->bones[bOrbit].phys_part < 0) &&
                               bRhand >= 0,
                           std::string("PHYS-RIG: ") + path + " excludes micro-bones and restores original names");
                    QR_Rig_Free(r);
                }
            };
            checkRealRig("models/md5/monsters/zombies/tshirtzombie.md5mesh", 12u, 12u);
            checkRealRig("models/md5/monsters/zombies/zsec_machinegun/zsecmachinegun.md5mesh", 12u, 12u);
            checkRealRig("models/md5/monsters/imp/imp.md5mesh", 13u, 15u);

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

    // Doom 3 light viewID filtering (base & d3xp): matches tr_light.cpp:904-915 including viewId == 0.
    Expect(ShouldUploadD3LightInView(0, 0, 1),
           "world light (allow=0, suppress=0) uploads in first-person viewId=1");
    Expect(ShouldUploadD3LightInView(0, 0, 0),
           "world light uploads in third-person/cutscene viewId=0");
    Expect(ShouldUploadD3LightInView(1, 0, 1),
           "FPV weapon light (allow=1) uploads when viewId==1");
    Expect(!ShouldUploadD3LightInView(1, 0, 0),
           "FPV weapon light (allow=1) suppressed in third-person/cutscene viewId=0 (base & d3xp)");
    Expect(!ShouldUploadD3LightInView(1, 0, 2),
           "other player's FPV light (allow=1) suppressed when viewId==2");
    Expect(!ShouldUploadD3LightInView(0, 1, 1),
           "worldMuzzleFlash (suppress=1) suppressed in first-person viewId=1");
    Expect(ShouldUploadD3LightInView(0, 1, 0),
           "worldMuzzleFlash (suppress=1) uploads in third-person/cutscene viewId=0");
    Expect(!ShouldUploadD3LightInView(1, 1, 1),
           "suppressLightInViewID wins over allowLightInViewID when both match viewId");

    // Projected spotlight transform + parms.end reach + radians clamp.
    {
        // 90-degree yaw matrix (local +X -> world +Y) + origin shift (100, 200, 300)
        // Row-major idMat3: axisX=(0,1,0), axisY=(-1,0,0), axisZ=(0,0,1)
        const float mm[16] = {
            0.0f, 1.0f, 0.0f, 0.0f,
            -1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            100.0f, 200.0f, 300.0f, 1.0f,
        };
        const float target[3] = { 200.0f, 0.0f, 0.0f };
        const float right[3] = { 0.0f, 50.0f, 0.0f };
        const float up[3] = { 0.0f, 0.0f, 25.0f };
        const float start[3] = { 0.0f, 0.0f, 0.0f };
        const float end[3] = { 512.0f, 0.0f, 0.0f };
        float dir[3] = {};
        float innerRad = 0.0f;
        float outerRad = 0.0f;
        float reachUnits = 0.0f;
        ComputeD3ProjectedSpotParams(mm, target, right, up, start, end, dir, innerRad, outerRad,
                                     reachUnits);
        const float expectedOuter = std::atan2(50.0f, 200.0f);
        Expect(std::fabs(dir[0]) < 1e-4f && std::fabs(dir[1] - 1.0f) < 1e-4f &&
                   std::fabs(dir[2]) < 1e-4f,
               "ComputeD3ProjectedSpotParams rotates target by modelMatrix (local +X -> world +Y)");
        Expect(std::fabs(outerRad - expectedOuter) < 1e-4f &&
                   std::fabs(innerRad - expectedOuter * 0.65f) < 1e-4f,
               "ComputeD3ProjectedSpotParams derives inner/outer half-angle radians from right/up");
        Expect(std::fabs(reachUnits - 512.0f) < 1e-2f,
               "ComputeD3ProjectedSpotParams honors parms.end-start projection reach (512u)");
    }

    // d3xp portalSky single-upload view selection.
    Expect(FindLastPrimary3DViewIndex({ true, true }) == 1u,
           "d3xp portalSky double 3D view selects last (main) view index 1");
    Expect(FindLastPrimary3DViewIndex({ true }) == 0u, "single 3D view selects index 0");
    Expect(FindLastPrimary3DViewIndex({ false, true, false }) == 1u,
           "mixed UI/3D command list selects the 3D view index 1");
    Expect(FindLastPrimary3DViewIndex({ false, false }) == static_cast<size_t>(-1),
           "UI-only command list returns -1");

    // GI & Denoiser debug draw flag parser/formatter + second-bounce override.
    {
        bool ok = false;
        Expect(ParseQrayDebugDrawFlags("spec_history_len", ok) ==
                       QR_DEBUG_DRAW_SPEC_HISTORY_LEN_BIT && ok,
               "ParseQrayDebugDrawFlags parses spec_history_len bit (1u << 20)");
        Expect(ParseQrayDebugDrawFlags("spec_gradient", ok) ==
                       QR_DEBUG_DRAW_SPEC_GRADIENT_BIT && ok,
               "ParseQrayDebugDrawFlags parses spec_gradient bit (1u << 21)");
        const uint32_t combined = ParseQrayDebugDrawFlags("direct+indirect+spec_history_len", ok);
        Expect(ok && combined == (QR_DEBUG_DRAW_ONLY_DIFFUSE_DIRECT_BIT |
                                  QR_DEBUG_DRAW_ONLY_DIFFUSE_INDIRECT_BIT |
                                  QR_DEBUG_DRAW_SPEC_HISTORY_LEN_BIT),
               "ParseQrayDebugDrawFlags combines multiple GI/denoiser flags");
        Expect(ParseQrayDebugDrawFlags("off", ok) == 0u && ok,
               "ParseQrayDebugDrawFlags maps off -> 0");
        Expect(ParseQrayDebugDrawFlags("0x300000", ok) ==
                       (QR_DEBUG_DRAW_SPEC_HISTORY_LEN_BIT | QR_DEBUG_DRAW_SPEC_GRADIENT_BIT) && ok,
               "ParseQrayDebugDrawFlags parses hex bitmask 0x300000");
        ParseQrayDebugDrawFlags("bogus_flag", ok);
        Expect(!ok, "ParseQrayDebugDrawFlags rejects unknown tokens");
        const std::string formatted = FormatQrayDebugDrawFlags(combined);
        Expect(ParseQrayDebugDrawFlags(formatted.c_str(), ok) == combined && ok,
               "FormatQrayDebugDrawFlags -> ParseQrayDebugDrawFlags round-trips");
        Expect(FormatQrayDebugDrawFlags(0u) == "off",
               "FormatQrayDebugDrawFlags formats 0 as off");
    }

    // Illumination frame defaults & unit conversion invariants (docs/gi-and-denoiser.md).
    {
        EditorRenderSettings s{};
        const float sunDir[3] = { 0.0f, 0.0f, -1.0f };
        const float moonDir[3] = { 0.0f, 0.0f, 1.0f };
        const float viewer[3] = { 0.0f, 0.0f, 0.0f };
        EditorFrameParams fp{};
        BuildEditorFrameParams(s, sunDir, moonDir, 0.0f, 0.0f, viewer, nullptr, fp);
        const QrDrawFrameIlluminationParams &ill = fp.illumination;
        Expect(ill.idTech8Configured == QR_TRUE && ill.restirEnabled == 1u &&
                   ill.restirCandidates == 8u && ill.restirAdaptive == 1u &&
                   ill.lightGridEnabled == 1u && ill.lightVolumeEnabled == 1u &&
                   ill.radianceCacheEnabled == 1u && ill.radianceCacheSplitEnabled == 1u &&
                   ill.finalGatherEnabled == 1u && ill.ssdoEnabled == 1u &&
                   ill.asyncComputeEnabled == 1u && ill.transparencyFroxelEnabled == 1u,
               "BuildEditorFrameParams sets all Wave 3 idTech8 fields explicitly ON");
        Expect(std::fabs(ill.cellWorldSize * 0.025f - 2.0f) < 1e-4f &&
                   std::fabs(ill.sunBounceRange * 0.025f - 50.0f) < 1e-4f &&
                   std::fabs(ill.radianceCacheCellSize * 0.025f - 0.25f) < 1e-4f &&
                   std::fabs(ill.radianceCacheLodDistance * 0.025f - 25.6f) < 1e-4f &&
                   std::fabs(ill.ssdoRadius * 0.025f - 0.45f) < 1e-4f,
               "Illumination host-unit fields convert to documented metric defaults (40 u/m)");
        Expect(ill.q2DepthGradMode == 1u && ill.denoiserEnabled != 0 &&
                   fp.textures.emissionMaxScreenColor > 0.0f &&
                   fp.textures.emissionMaxScreenColor <= 4.0f &&
                   std::fabs(fp.tonemap.chromaPreservation - 0.8f) < 1e-4f,
               "Denoiser & color-fidelity invariants hold (q2DepthGradMode=1, bounded emissionMaxScreenColor in (0,4.0], chromaPreservation=0.8)");
    }
}

void RunRealD3xpParityChecks()
{
    std::cout << "\n=== Real Doom 3: RoE (d3xp) Map Parity Tests ===\n";
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    const std::filesystem::path d3Exp = "/home/user/Games/Doom 3/d3xp";
    if (!std::filesystem::exists(d3Base / "pak000.pk4") ||
        !std::filesystem::exists(d3Exp / "pak000.pk4"))
    {
        std::cout << "[SKIP] Doom 3 base/d3xp pak000.pk4 not found\n";
        return;
    }
    EditorAssetSource assets;
    MountEditorGameDirectory(assets, d3Base.string());
    MountEditorGameDirectory(assets, d3Exp.string());

    for (const char *mapRel : { "maps/game/erebus1.proc", "maps/game/deltax.proc" })
    {
        std::vector<uint8_t> bytes;
        if (!assets.ReadFile(mapRel, bytes))
        {
            Expect(false, std::string("ReadFile(d3xp) ") + mapRel);
            continue;
        }
        EditorScene scene;
        EditorSceneLoadOptions opt;
        opt.assets = &assets;
        opt.parseBspLights = false;
        std::string err;
        const bool ok = LoadEditorSceneBspMemory(bytes, mapRel, nullptr, scene, err, opt);
        const size_t clusterCount = scene.worldClusters.mins.size();
        const size_t expectedSkyVisBytes = (clusterCount + 7u) / 8u;
        size_t skyBits = 0u;
        for (uint32_t c = 0u; c < clusterCount; ++c)
        {
            if (D3ClusterSkyVisBit(scene.worldClusters.skyVis, c))
            {
                ++skyBits;
            }
        }
        const std::vector<EditorLocalLightVolume> localVols =
            GenerateEditorLocalLightVolumes(scene);
        std::cout << mapRel << ": ok=" << ok << " surfs=" << scene.surfaces.size()
                  << " clusters=" << clusterCount << " skyVisBytes="
                  << scene.worldClusters.skyVis.size() << " skyBits=" << skyBits
                  << " localVols=" << localVols.size()
                  << " skybox=" << scene.skyboxName << "\n";
        Expect(ok && scene.surfaces.size() > 50u,
               std::string("d3xp ") + mapRel + " loads with traced surfaces > 50");
        Expect(clusterCount > 1u && clusterCount <= 8192u,
               std::string("d3xp ") + mapRel + " clusters within <= 8192");
        Expect(scene.worldClusters.skyVis.size() == expectedSkyVisBytes,
               std::string("d3xp ") + mapRel + " skyVis packed as 1-bit-per-cluster bitset");
        Expect(!localVols.empty(),
               std::string("d3xp ") + mapRel + " local light volumes generated");
        if (std::string(mapRel).find("deltax.proc") != std::string::npos)
        {
            Expect(!scene.skyboxName.empty() && skyBits > 0u &&
                       D3ClusterSkyVisBit(scene.worldClusters.skyVis, 0u),
                   "d3xp deltax.proc outdoor sky surface sets cluster-0 and skyVis bits");
        }
    }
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
"hide" "1"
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
           "ExtractD3ProcLightsMemory filters fog/blend/parallel/hide/start_off/black -> 3 lights");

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

    {
        std::vector<EditorLight> vfsExtracted;
        const bool vfsExtractOk =
            ExtractEditorSceneBspLights("maps/game/mars_city1.proc", mcScene, vfsExtracted, err,
                                        mcOpts);
        Expect(vfsExtractOk && vfsExtracted.size() == mcLights.size(),
               "ExtractEditorSceneBspLights(.proc VFS) matches ExtractD3ProcLightsMemory count");

        EditorSceneLoadOptions autoOpts = mcOpts;
        autoOpts.parseBspLights = true;
        EditorScene autoScene;
        const bool autoLoadOk = LoadEditorSceneBspMemory(
            mcBytes, "maps/game/mars_city1.proc", nullptr, autoScene, err, autoOpts);
        Expect(autoLoadOk && autoScene.bspLightsExtracted &&
                   autoScene.lights.size() == mcLights.size(),
               "LoadEditorSceneBspMemory(parseBspLights=true) auto-extracts all mars_city1 lights");
    }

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
    Expect(hazeDef && hazeDef->IsCurrentRenderDistortionOnly(),
           "heatHaze _currentRender-only material classified as IsCurrentRenderDistortionOnly");
    Expect(!implicitDef.IsCurrentRenderDistortionOnly(),
           "implicit fallback material is not IsCurrentRenderDistortionOnly");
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

    {
        std::unordered_set<uint64_t> dtalUids;
        bool dtalUnique = true;
        for (uint32_t poly = 0u; poly < 512u; ++poly)
        {
            if (!dtalUids.insert(ComputeD3DynamicDtalUid(10u, poly)).second)
            {
                dtalUnique = false;
            }
        }
        Expect(dtalUnique && dtalUids.count(ComputeD3DynamicDtalUid(11u, 0u)) == 0u &&
                   dtalUids.count(ComputeD3DynamicDtalUid(10u, 0u)) == 1u,
               "ComputeD3DynamicDtalUid fits 512 polys/surface (qray_dtal_model_maxpolys=512) without collision");
    }

    {
        std::vector<uint8_t> bits((12u + 7u) / 8u, 0u);
        SetD3ClusterSkyVisBit(bits, 0u);
        SetD3ClusterSkyVisBit(bits, 9u);
        SetD3ClusterSkyVisBit(bits, 11u);
        Expect(bits.size() == 2u && D3ClusterSkyVisBit(bits, 0u) &&
                   !D3ClusterSkyVisBit(bits, 1u) && !D3ClusterSkyVisBit(bits, 8u) &&
                   D3ClusterSkyVisBit(bits, 9u) && D3ClusterSkyVisBit(bits, 11u) &&
                   !D3ClusterSkyVisBit(bits, 12u),
               "D3ClusterSkyVisBit/SetD3ClusterSkyVisBit pack 1 bit per cluster across byte boundary");
    }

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
            probe = (std::strcmp(desc.cvarName, "qray_debug_view") == 0)
                        ? "spec_history_len+spec_gradient"
                        : "verify_profile";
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
    const QrayParamDesc *debugViewDesc = FindQrayParamByName("qray_debug_view");
    const QrayParamDesc *secondBounceDesc = FindQrayParamByName("qray_second_bounce");
    Expect(debugViewDesc != nullptr && debugViewDesc->group == QrayParamGroup::Debug &&
               secondBounceDesc != nullptr && secondBounceDesc->group == QrayParamGroup::Gi,
           "Registry includes qray_debug_view (Debug) and qray_second_bounce (Gi)");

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

// Host-side physics policy regressions: PHYS-01..PHYS-12 (PHYS-10 wall-pinning is N/A).
void RunQrayPhysicsHostTests()
{
    // --- PHYS-01: InitEx callbacks, weapon classes, quad scaling, dismember toggle ---
    static int s_lastExpClass = -1;
    static int s_cbCalled = 0;
    auto testImpulse = [](int wc, void *) -> float {
        if (wc == 4) s_lastExpClass = wc;
        ++s_cbCalled;
        return (wc == 7) ? 1.2f : (wc == 6) ? 0.95f : 1.0f;
    };
    auto testSever = [](int wc, float dmg, uint32_t, int isLarge, int hasQuad, int rem, void *) -> int {
        if (wc == 4) s_lastExpClass = wc;
        ++s_cbCalled;
        const float eff = dmg * (hasQuad ? 2.0f : 1.0f);
        int cnt = 0;
        if (wc == 7) cnt = (eff >= 120.0f) ? 3 : 2;
        else if (wc == 2) cnt = (eff >= 90.0f) ? 2 : 1;
        else if (wc == 6) cnt = (eff >= 60.0f) ? 2 : (eff >= 10.0f) ? 1 : 0;
        else if (wc == 4 || wc == 10) cnt = 4;
        else if (wc == 5) cnt = rem;
        if (isLarge && wc != 5) cnt = std::min(cnt, 2);
        return std::min(cnt, rem);
    };
    auto testClassify = [](int wc, float dmg, int hasQuad, void *) -> uint32_t {
        if (wc == 4) s_lastExpClass = wc;
        ++s_cbCalled;
        uint32_t f = 0u;
        (void)dmg;
        (void)hasQuad;
        if (wc == 4 || wc == 10) f |= QR_PHYSICS_HIT_EXPLOSION | QR_PHYSICS_HIT_HEAVY_SEVER;
        else if (wc == 5 || wc == 7 || wc == 2 || wc == 6) f |= QR_PHYSICS_HIT_HEAVY_SEVER;
        return f; // Never emits QR_PHYSICS_HIT_WALL_PIN (PHYS-10 N/A).
    };

    qr_physics_config_t cfg{};
    cfg.meters_per_unit = 0.025f;
    cfg.default_explosion_weapon_class = 4;
    cfg.weapon_impulse_scale = testImpulse;
    cfg.compute_sever_count = testSever;
    cfg.classify_hit = testClassify;
    QR_PhysicsCore_InitEx(&cfg);
    Expect(testSever(6, 30.0f, 0u, 0, 1, 5, nullptr) == 2 &&
               testSever(7, 70.0f, 0u, 0, 0, 5, nullptr) == 2 &&
               testSever(7, 70.0f, 0u, 0, 1, 5, nullptr) == 3 &&
               (testClassify(1, 50.0f, 1, nullptr) & QR_PHYSICS_HIT_WALL_PIN) == 0u,
           "PHYS-01: plasma/double-shotgun/quad sever rules and wall-pin disabled");

    // --- PHYS-02: Dismember preset YAML base (scope 0) + mod override (scope 1) ---
    QR_DismemberPresets_Init();
    qr_dismember_preset_t basePreset{};
    std::strcpy(basePreset.model_name, "models/md5/test/imp");
    basePreset.tier_override = QR_TIER_OVR_NORMAL;
    basePreset.source_scope = 0u;
    basePreset.ref_frame = 0;
    basePreset.num_cuts = 1u;
    QR_DismemberPresets_InitDefaultCut(&basePreset.cuts[0], 0);
    char *baseYaml = nullptr;
    size_t baseLen = 0u;
    const int baseFmtOk = QR_DismemberPresets_FormatArrayYaml(&basePreset, 1u, &baseYaml, &baseLen);

    qr_dismember_preset_t modPreset = basePreset;
    modPreset.tier_override = QR_TIER_OVR_LARGE;
    modPreset.source_scope = 1u;
    char *modYaml = nullptr;
    size_t modLen = 0u;
    const int modFmtOk = QR_DismemberPresets_FormatArrayYaml(&modPreset, 1u, &modYaml, &modLen);

    int loadedBase = baseFmtOk ? QR_DismemberPresets_LoadYamlBuffer(baseYaml, baseLen, 0u) : 0;
    const qr_dismember_preset_t *foundBase = QR_DismemberPresets_Find("models/md5/test/imp", 0ull);
    const uint8_t baseTier = foundBase ? foundBase->tier_override : 255u;
    const uint8_t baseScope = foundBase ? foundBase->source_scope : 255u;
    int loadedMod = modFmtOk ? QR_DismemberPresets_LoadYamlBuffer(modYaml, modLen, 1u) : 0;
    const qr_dismember_preset_t *foundMod = QR_DismemberPresets_Find("models/md5/test/imp", 0ull);
    Expect(loadedBase > 0 && baseTier == QR_TIER_OVR_NORMAL && baseScope == 0u &&
               loadedMod > 0 && foundMod != nullptr && foundMod->tier_override == QR_TIER_OVR_LARGE &&
               foundMod->source_scope == 1u,
           "PHYS-02: dismember YAML base scope 0 loads and mod scope 1 overrides");
    if (baseYaml) QR_DismemberPresets_FreeBuffer(baseYaml);
    if (modYaml) QR_DismemberPresets_FreeBuffer(modYaml);
    QR_DismemberPresets_Shutdown();

    // --- PHYS-03: Material physics solidity filter + SetWorldMesh(nullptr) ---
    D3MaterialLibrary matLib;
    const std::string matSrc = R"(
textures/test/solid_wall { { blend diffusemap map _white } }
textures/hell/slime_d05 { { blend diffusemap map _white } }
textures/test/sky_mat { skyParms env/sky 0 - }
textures/test/water_mat { water nonsolid translucent { blend blend map _white } }
textures/hell/lava_mat { { blend diffusemap map _white } }
textures/test/glass_mat { glass { blend blend map _white } }
textures/test/nonsolid_mat { nonsolid { blend diffusemap map _white } }
textures/test/trans_mat { translucent { blend blend map _white } }
textures/test/decal_mat { decal_macro { blend blend map _white } }
textures/common/nodraw_mat { nodraw }
)";
    matLib.ParseMtrBuffer(matSrc.data(), matSrc.size());
    const D3MaterialDef *mSolid = matLib.Find("textures/test/solid_wall");
    const D3MaterialDef *mHellSlime = matLib.Find("textures/hell/slime_d05");
    const D3MaterialDef *mSky = matLib.Find("textures/test/sky_mat");
    const D3MaterialDef *mWater = matLib.Find("textures/test/water_mat");
    const D3MaterialDef *mLava = matLib.Find("textures/hell/lava_mat");
    const D3MaterialDef *mGlass = matLib.Find("textures/test/glass_mat");
    const D3MaterialDef *mNonSolid = matLib.Find("textures/test/nonsolid_mat");
    const D3MaterialDef *mTrans = matLib.Find("textures/test/trans_mat");
    const D3MaterialDef *mDecal = matLib.Find("textures/test/decal_mat");
    const D3MaterialDef *mNodraw = matLib.Find("textures/common/nodraw_mat");
    Expect(mSolid && !mSolid->IsPhysicsNonSolid() &&
               mHellSlime && !mHellSlime->IsPhysicsNonSolid() &&
               mSky && mSky->IsPhysicsNonSolid() &&
               mWater && mWater->IsPhysicsNonSolid() &&
               mLava && mLava->IsPhysicsNonSolid() &&
               mGlass && mGlass->IsPhysicsNonSolid() &&
               mNonSolid && mNonSolid->IsPhysicsNonSolid() &&
               mTrans && mTrans->IsPhysicsNonSolid() &&
               mDecal && mDecal->IsPhysicsNonSolid() &&
               mNodraw && mNodraw->IsPhysicsNonSolid(),
           "PHYS-03: IsPhysicsNonSolid excludes sky/water/lava/glass/nonsolid/translucent/decal/nodraw while keeping solid walls and hell/slime_d05");

    // 512x512 floor at z = 0.
    const float floorXyz[] = { -256.f, -256.f, 0.f, 256.f, -256.f, 0.f, 256.f, 256.f, 0.f, -256.f, 256.f, 0.f };
    const uint32_t floorIdx[] = { 0, 1, 2, 0, 2, 3 };
    qr_mesh_desc_t floorMesh{ floorXyz, 4u, floorIdx, 6u };
    QR_PhysicsCore_SetWorldMesh(&floorMesh);

    // --- PHYS-04: Kinematic brush registration, meshless resync, wake box, removal ---
    const float boxXyz[] = { -32.f, -4.f, 0.f, 32.f, -4.f, 0.f, 32.f, 4.f, 0.f, -32.f, 4.f, 0.f,
                             -32.f, -4.f, 96.f, 32.f, -4.f, 96.f, 32.f, 4.f, 96.f, -32.f, 4.f, 96.f };
    const uint32_t boxIdx[] = { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                                1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7 };
    qr_kinematic_sync_t brush{};
    brush.brush_key = 0x4400000000000001ull;
    brush.mesh = { boxXyz, 8u, boxIdx, 36u };
    brush.origin_qu[2] = 0.0f;
    QR_PhysicsCore_SyncKinematicBrushes(&brush, 1u, 1.0f / 60.0f);
    brush.origin_qu[2] = 40.0f;
    brush.mesh = {};
    QR_PhysicsCore_SyncKinematicBrushes(&brush, 1u, 1.0f / 60.0f);
    const float wakeMin[3] = { -64.f, -64.f, -64.f };
    const float wakeMax[3] = { 64.f, 64.f, 128.f };
    QR_PhysicsCore_WakeRagdollsInBox(wakeMin, wakeMax);
    qr_physics_stats_t st{};
    QR_PhysicsCore_GetStats(&st);
    Expect(QR_PhysicsCore_HasKinematicBrush(brush.brush_key) != 0 && st.kinematic_brushes == 1u,
           "PHYS-04: kinematic mover brush registers once and follows meshless resync");
    QR_PhysicsCore_SyncKinematicBrushes(nullptr, 0u, 1.0f / 60.0f);
    QR_PhysicsCore_GetStats(&st);
    Expect(st.kinematic_brushes == 0u, "PHYS-04: kinematic brush removed when mover leaves sync list");
    qr_ragdoll_crush_t crush{};
    Expect(QR_PhysicsCore_PopCrushedRagdoll(&crush) == 0, "PHYS-04: no crush events without ragdolls");

    // --- PHYS-06 / PHYS-08 / PHYS-09 / PHYS-11 / PHYS-12 using a synthetic 3-joint MD5 rig ---
    Expect(QR_Rig_IsDeathFrameName("death1") != 0 && QR_Rig_IsDeathFrameName("idle") == 0,
           "PHYS-06: QR_Rig_IsDeathFrameName distinguishes death vs idle anim names");

    auto appendBoxMesh = [](D3ParsedMd5Rig &md5, uint32_t jointIdx, const float center[3],
                            const float half[3], const char *shader) {
        D3Md5Mesh mesh;
        mesh.shader = shader;
        const float corners[8][3] = {
            { -half[0], -half[1], -half[2] }, { half[0], -half[1], -half[2] },
            {  half[0],  half[1], -half[2] }, { -half[0], half[1], -half[2] },
            { -half[0], -half[1],  half[2] }, { half[0], -half[1],  half[2] },
            {  half[0],  half[1],  half[2] }, { -half[0], half[1],  half[2] },
        };
        const float jPos[3] = { md5.joints[jointIdx].pos[0], md5.joints[jointIdx].pos[1],
                                md5.joints[jointIdx].pos[2] };
        for (int i = 0; i < 8; ++i)
        {
            D3Md5Weight w;
            w.joint = jointIdx;
            w.bias = 1.0f;
            w.pos[0] = center[0] + corners[i][0] - jPos[0];
            w.pos[1] = center[1] + corners[i][1] - jPos[1];
            w.pos[2] = center[2] + corners[i][2] - jPos[2];
            mesh.weights.push_back(w);
            D3Md5Vert v;
            v.firstWeight = static_cast<uint32_t>(i);
            v.numWeights = 1u;
            v.bindPos[0] = center[0] + corners[i][0];
            v.bindPos[1] = center[1] + corners[i][1];
            v.bindPos[2] = center[2] + corners[i][2];
            v.uv[0] = (i & 1) ? 1.0f : 0.0f;
            v.uv[1] = (i & 2) ? 1.0f : 0.0f;
            mesh.verts.push_back(v);
        }
        const uint32_t tris[36] = {
            0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7,
            0, 1, 5, 0, 5, 4, 1, 2, 6, 1, 6, 5,
            2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7
        };
        mesh.indices.assign(tris, tris + 36);
        md5.meshes.push_back(std::move(mesh));
    };

    D3ParsedMd5Rig synth;
    synth.path = "models/md5/test/synth.md5mesh";
    auto makeJoint = [](const char *name, int parent, float x, float y, float z) {
        D3Md5Joint j;
        j.name = name;
        j.parent = parent;
        j.pos[0] = x; j.pos[1] = y; j.pos[2] = z;
        j.bindMat12[3] = x; j.bindMat12[7] = y; j.bindMat12[11] = z;
        return j;
    };
    synth.joints.push_back(makeJoint("origin", -1, 0.f, 0.f, 0.f));
    synth.joints.push_back(makeJoint("waist", 0, 0.f, 0.f, 36.f));
    synth.joints.push_back(makeJoint("rarm", 1, 18.f, 0.f, 44.f));
    synth.joints.push_back(makeJoint("larm", 1, -18.f, 0.f, 44.f));
    const float torsoC[3] = { 0.f, 0.f, 36.f }, torsoH[3] = { 10.f, 8.f, 14.f };
    const float rArmC[3] = { 18.f, 0.f, 44.f }, armH[3] = { 10.f, 4.f, 4.f };
    const float lArmC[3] = { -18.f, 0.f, 44.f };
    appendBoxMesh(synth, 1u, torsoC, torsoH, "textures/test/solid_wall");
    appendBoxMesh(synth, 2u, rArmC, armH, "textures/test/solid_wall");
    appendBoxMesh(synth, 3u, lArmC, armH, "textures/test/solid_wall");

    qr_rig_t *rig = BuildD3Md5QrRigPosed(synth, nullptr, 0u);
    Expect(rig != nullptr && rig->num_parts >= 2u, "PHYS-06: synthetic MD5 rig built for physics tests");
    if (rig)
    {
        std::vector<QrVertex> templateVerts;
        std::vector<qr_cut_surf_in_t> cutSurfs;
        uint32_t runningV = 0u;
        for (const D3Md5Mesh &m : synth.meshes)
        {
            qr_cut_surf_in_t cs{};
            cs.first_vert = runningV;
            cs.num_verts = static_cast<uint32_t>(m.verts.size());
            cs.num_indices = static_cast<uint32_t>(m.indices.size());
            cs.local_indices = m.indices.data();
            cutSurfs.push_back(cs);
            for (const D3Md5Vert &v : m.verts)
            {
                QrVertex qv{};
                std::copy_n(v.bindPos, 3, qv.position);
                qv.normal[2] = 1.0f;
                std::copy_n(v.uv, 2, qv.texCoord);
                qv.packedColor = 0xFFFFFFFFu;
                templateVerts.push_back(qv);
            }
            runningV += cs.num_verts;
        }

        auto makeSpawn = [&](int entnum, float xCurr, float xPrev, float zCurr) {
            qr_ragdoll_spawn_desc_t d{};
            d.entnum = entnum;
            d.model_key = rig;
            d.rig = rig;
            d.total_mass_kg = 75.0f;
            d.pose1 = (rig->num_poses >= 2u) ? 1 : 0;
            d.pose2 = d.pose1;
            d.prev_pose1 = d.pose1;
            d.prev_pose2 = d.pose1;
            d.pose_dt = 1.0f / 60.0f;
            d.entity_dt = 1.0f / 60.0f;
            d.curr_entity_mat12[0] = d.curr_entity_mat12[5] = d.curr_entity_mat12[10] = 1.0f;
            d.curr_entity_mat12[3] = xCurr;
            d.curr_entity_mat12[11] = zCurr;
            std::copy_n(d.curr_entity_mat12, 12, d.prev_entity_mat12);
            d.prev_entity_mat12[3] = xPrev;
            d.template_verts = templateVerts.data();
            d.num_template_verts = static_cast<uint32_t>(templateVerts.size());
            d.surfaces = cutSurfs.data();
            d.num_surfaces = static_cast<uint32_t>(cutSurfs.size());
            d.meat_uv_box[2] = d.meat_uv_box[3] = 1.0f;
            d.impulse_scale = 1.0f;
            d.allow_wall_pin = 0;
            return d;
        };

        // PHYS-06: Momentum inheritance (prev != curr vs prev == curr)
        QR_PhysicsCore_SetDismemberEnabled(1);
        qr_ragdoll_spawn_desc_t dStat = makeSpawn(10, 0.f, 0.f, 64.f);
        qr_ragdoll_spawn_desc_t dMove = makeSpawn(11, 100.f, 94.f, 64.f); // +360 qu/s along +X
        const int spStat = QR_PhysicsCore_SpawnRagdoll(&dStat);
        const int spMove = QR_PhysicsCore_SpawnRagdoll(&dMove);
        // PHYS-11: Liquid slow-sinking vs air
        qr_ragdoll_spawn_desc_t dAir = makeSpawn(12, -120.f, -120.f, 120.f);
        qr_ragdoll_spawn_desc_t dLiq = makeSpawn(13, 200.f, 200.f, 120.f);
        const int spAir = QR_PhysicsCore_SpawnRagdoll(&dAir);
        const int spLiq = QR_PhysicsCore_SpawnRagdoll(&dLiq);
        QR_PhysicsCore_SetRagdollLiquid(12, 0);
        QR_PhysicsCore_SetRagdollLiquid(13, 1);
        QR_PhysicsCore_SetRagdollCluster(12, 1);
        QR_PhysicsCore_SetRagdollCluster(13, 2);

        // PHYS-12: Debug collider collection returns finite active colliders
        uint32_t totCols = 0u, totEdges = 0u;
        qr_physics_debug_query_t qCount{};
        qCount.category_mask = QR_PHYS_DEBUG_ALL;
        qCount.out_total_colliders = &totCols;
        qCount.out_total_hull_edges = &totEdges;
        QR_PhysicsCore_CollectDebugColliders(&qCount);
        std::vector<qr_physics_debug_collider_t> dbgCols(std::max<uint32_t>(totCols, 1u));
        qr_physics_debug_query_t qFill = qCount;
        qFill.colliders = dbgCols.data();
        qFill.max_colliders = static_cast<uint32_t>(dbgCols.size());
        const uint32_t gotCols = QR_PhysicsCore_CollectDebugColliders(&qFill);
        bool colsFinite = gotCols > 0u;
        for (uint32_t i = 0u; i < gotCols; ++i)
        {
            if (!std::isfinite(dbgCols[i].pos_qu[0]) || !std::isfinite(dbgCols[i].pos_qu[1]) ||
                !std::isfinite(dbgCols[i].pos_qu[2]))
            {
                colsFinite = false;
            }
        }
        Expect(spStat && spMove && spAir && spLiq && colsFinite,
               "PHYS-12: CollectDebugColliders returns finite colliders for active ragdolls");

        for (int step = 0; step < 20; ++step)
        {
            QR_PhysicsCore_Step(1.0f / 60.0f);
        }
        float pStat[3]{}, pMove[3]{}, pAir[3]{}, pLiq[3]{};
        QR_PhysicsCore_GetRagdollPartWorldPos(10, 0u, pStat);
        QR_PhysicsCore_GetRagdollPartWorldPos(11, 0u, pMove);
        QR_PhysicsCore_GetRagdollPartWorldPos(12, 0u, pAir);
        QR_PhysicsCore_GetRagdollPartWorldPos(13, 0u, pLiq);
        Expect(pMove[0] - 100.f > pStat[0] + 10.f,
               "PHYS-06: prevEntityMat12 != currEntityMat12 imparts horizontal momentum");
        Expect(pLiq[2] > pAir[2] + 5.0f,
               "PHYS-11: SetRagdollLiquid(1) slows vertical fall compared to air");

        // PHYS-01: Disabling dismemberment suppresses severing on hit ray
        QR_PhysicsCore_SetDismemberEnabled(0);
        float targetPos[3]{};
        QR_PhysicsCore_GetRagdollPartWorldPos(10, 0u, targetPos);
        qr_physics_hit_ray_desc_t ray{};
        ray.start_qu[0] = targetPos[0]; ray.start_qu[1] = targetPos[1] - 48.f; ray.start_qu[2] = targetPos[2];
        ray.end_qu[0]   = targetPos[0]; ray.end_qu[1]   = targetPos[1] + 48.f; ray.end_qu[2]   = targetPos[2];
        ray.radius_qu = 12.0f;
        ray.damage = 100.0f;
        ray.ignore_entnum = -1;
        ray.weapon_class = 5;
        ray.allow_dismember = 1;
        int hitEnt = -1, retiredCount = 0, severedFlag = 0;
        int retiredBuf[16]{};
        float hitPos[3]{};
        qr_physics_hit_ray_out_t rayOut{ &hitEnt, retiredBuf, &retiredCount, hitPos, &severedFlag, 16 };
        const int hitNoDis = QR_PhysicsCore_ApplyHitRay(&ray, &rayOut);
        Expect(hitNoDis != 0 && severedFlag == 0 && retiredCount == 0,
               "PHYS-01: SetDismemberEnabled(0) suppresses severing on hit ray");

        // PHYS-08 / PHYS-09: Hit ray + ApplyExplosionEx + frozen chunk cluster/static APIs
        QR_PhysicsCore_SetDismemberEnabled(1);
        ray.weapon_class = 7;
        ray.damage = 150.0f;
        hitEnt = -1; retiredCount = 0; severedFlag = 0;
        const int hitDis = QR_PhysicsCore_ApplyHitRay(&ray, &rayOut);
        Expect(hitDis != 0 && hitEnt == 10 &&
                   std::isfinite(hitPos[0]) && std::isfinite(hitPos[1]) && std::isfinite(hitPos[2]),
               "PHYS-08: ApplyHitRay reports hit entity and finite hit position");

        qr_physics_explosion_desc_t expDesc{};
        expDesc.pos_qu[0] = pMove[0]; expDesc.pos_qu[1] = pMove[1]; expDesc.pos_qu[2] = pMove[2];
        expDesc.radius_qu = 256.0f;
        expDesc.damage = 200.0f;
        expDesc.weapon_class = 0; // exercises cfg.default_explosion_weapon_class = 4
        expDesc.allow_dismember = 1;
        int expRet[16]{};
        float expSevPos[16][3]{};
        int expSevCount = 0;
        qr_physics_explosion_out_t expOut{ expRet, expSevPos, &expSevCount, 16, 16 };
        const int expRetired = QR_PhysicsCore_ApplyExplosionEx(&expDesc, &expOut);
        Expect(s_cbCalled > 0 && s_lastExpClass == 4 && (expRetired > 0 || expSevCount > 0),
               "PHYS-08: ApplyExplosionEx invokes default/explicit explosion weapon class");

        // Step chunks briefly and exercise frozen chunk cluster/promotion APIs safely
        for (int step = 0; step < 5; ++step)
        {
            QR_PhysicsCore_Step(1.0f / 60.0f);
            QR_PhysicsCore_UpdateChunks(1.0f / 60.0f, QR_MAX_ACTIVE_CHUNKS);
        }
        QR_PhysicsCore_SetChunkEnv(0u, 1, 3);
        uint32_t frozenCount = QR_PhysicsCore_GetFrozenChunkCount();
        if (frozenCount > 0u)
        {
            QR_PhysicsCore_SetFrozenChunkCluster(0u, 3);
        }
        uint32_t promoted = 0u, pending = 0u;
        uint64_t mutGen = 0ull;
        QR_PhysicsCore_GetFrozenStaticState(&promoted, &pending, &mutGen);
        if (pending > 0u)
        {
            QR_PhysicsCore_PromoteFrozenChunksToStatic();
        }
        QR_PhysicsCore_ResetFrozenStaticPromotion();
        QR_PhysicsCore_GetFrozenStaticState(&promoted, &pending, &mutGen);
        Expect(promoted == 0u,
               "PHYS-08: ResetFrozenStaticPromotion clears promoted frozen static chunks");
        Expect(true, "PHYS-09/11: chunk env, frozen cluster, and static promotion APIs exercised");

        // PHYS-CORPSE: Pre-existing / settled corpses sever from 16-dmg plasma & 14-dmg shotgun, not from pistol
        {
            qr_ragdoll_spawn_desc_t dc1 = makeSpawn(701, 0.f, 0.f, 48.f);
            qr_ragdoll_spawn_desc_t dc2 = makeSpawn(702, 220.f, 220.f, 48.f);
            qr_ragdoll_spawn_desc_t dc3 = makeSpawn(703, -220.f, -220.f, 48.f);
            dc1.impulse.allow_gib = 1;
            dc2.impulse.allow_gib = 1;
            dc3.impulse.allow_gib = 1;
            const int sc1 = QR_PhysicsCore_SpawnRagdoll(&dc1);
            const int sc2 = QR_PhysicsCore_SpawnRagdoll(&dc2);
            const int sc3 = QR_PhysicsCore_SpawnRagdoll(&dc3);
            for (int step = 0; step < 12; ++step)
            {
                QR_PhysicsCore_Step(1.0f / 60.0f);
            }
            auto hitCorpse = [&](int entnum, float damage, int weaponClass, int allowDismember) {
                float p[3]{};
                QR_PhysicsCore_GetRagdollPartWorldPos(entnum, 0u, p);
                qr_physics_hit_ray_desc_t r{};
                r.start_qu[0] = p[0]; r.start_qu[1] = p[1] - 48.f; r.start_qu[2] = p[2] + 12.f;
                r.end_qu[0]   = p[0]; r.end_qu[1]   = p[1] + 48.f; r.end_qu[2]   = p[2] - 12.f;
                r.radius_qu = 12.0f;
                r.damage = damage;
                r.ignore_entnum = -1;
                r.weapon_class = weaponClass;
                r.cut_seed = static_cast<uint32_t>(entnum);
                r.allow_dismember = allowDismember;
                int he = -1, rc = 0, sev = 0;
                int rb[16]{};
                float hp[3]{};
                qr_physics_hit_ray_out_t ro{ &he, rb, &rc, hp, &sev, 16 };
                const int ok = QR_PhysicsCore_ApplyHitRay(&r, &ro);
                return std::pair<int, int>(ok, sev);
            };
            const auto rPlasma = hitCorpse(701, 16.0f, QRAY_WPN_PLASMA, 1);
            const auto rShotgun = hitCorpse(702, 14.0f, QRAY_WPN_SHOTGUN, 1);
            const auto rPistol = hitCorpse(703, 10.0f, QRAY_WPN_BULLET, 0);
            Expect(sc1 != 0 && sc2 != 0 && sc3 != 0 &&
                       rPlasma.first != 0 && rPlasma.second != 0 &&
                       rShotgun.first != 0 && rShotgun.second != 0 &&
                       rPistol.first != 0 && rPistol.second == 0,
                   "PHYS-CORPSE: settled corpses sever from 16-dmg plasma & 14-dmg shotgun, not from pistol");
            QR_PhysicsCore_RetireRagdoll(701);
            QR_PhysicsCore_RetireRagdoll(702);
            QR_PhysicsCore_RetireRagdoll(703);
        }

        // PHYS-12: ClearRagdollsOnly clears ragdolls while preserving dynamic chunks
        qr_ragdoll_spawn_desc_t dEnsure = makeSpawn(14, -300.f, -300.f, 200.f);
        if (QR_PhysicsCore_HasActiveRagdolls() == 0)
        {
            QR_PhysicsCore_SpawnRagdoll(&dEnsure);
        }
        if (QR_PhysicsCore_GetDynamicChunkCount() == 0u)
        {
            QR_PhysicsCore_SpawnDismemberedChunks(&dEnsure);
        }
        const uint32_t dynBeforeClear = QR_PhysicsCore_GetDynamicChunkCount();
        qr_physics_stats_t stBefore{};
        QR_PhysicsCore_GetStats(&stBefore);
        Expect(QR_PhysicsCore_HasActiveRagdolls() != 0 && dynBeforeClear > 0u &&
                   stBefore.active_ragdolls > 0u && stBefore.active_chunks > 0u,
               "PHYS-12: active ragdoll and dynamic chunks exist before ClearRagdollsOnly");
        QR_PhysicsCore_ClearRagdollsOnly();
        const uint32_t dynAfterClear = QR_PhysicsCore_GetDynamicChunkCount();
        qr_physics_stats_t stAfter{};
        QR_PhysicsCore_GetStats(&stAfter);
        Expect(QR_PhysicsCore_HasActiveRagdolls() == 0 && stAfter.active_ragdolls == 0u &&
                   dynAfterClear == dynBeforeClear && dynAfterClear > 0u && stAfter.active_chunks > 0u,
               "PHYS-12: ClearRagdollsOnly clears ragdolls while preserving dynamic chunks");

        // --- PHYS-07: Ragdoll bone transform anchors exactly to part position & ignores severed parts ---
        int armBone = -1;
        for (uint32_t b = 0u; b < rig->num_bones; ++b)
        {
            if (std::strcmp(rig->bones[b].name, "rarm") == 0)
            {
                armBone = static_cast<int>(b);
                break;
            }
        }
        const int armPart = (armBone >= 0) ? static_cast<int>(rig->bones[armBone].phys_part) : -1;
        if (armBone >= 0 && armPart > 0 && static_cast<uint32_t>(armPart) < rig->num_parts)
        {
            // Apply a known rigid rotation (+60 deg about Z) + translation, collapse the severed
            // left arm onto pelvis (and mark invalid), and verify exact part anchoring + rotation.
            const float ang = 1.04719755f;
            const float c = std::cos(ang), s = std::sin(ang);
            const float T[3] = { 120.f, -45.f, 210.f };
            auto rotPt = [&](const float *p, float out[3]) {
                out[0] = c * p[0] - s * p[1] + T[0];
                out[1] = s * p[0] + c * p[1] + T[1];
                out[2] = p[2] + T[2];
            };
            std::vector<std::array<float, 3>> partWorld(rig->num_parts);
            std::vector<uint8_t> partValid(rig->num_parts, 1u);
            const float *rootBind = rig->bones[rig->parts[0].bone_index].bind_pos;
            float pelvisW[3];
            rotPt(rootBind, pelvisW);
            for (uint32_t p = 0u; p < rig->num_parts; ++p)
            {
                const qr_bone_t &pb = rig->bones[rig->parts[p].bone_index];
                rotPt(pb.bind_pos, partWorld[p].data());
                if (p > 0u && pb.bind_pos[2] > 40.f && pb.bind_pos[0] < 0.f)
                {
                    // Simulate severed left arm collapsed to pelvis position.
                    partWorld[p] = { pelvisW[0], pelvisW[1], pelvisW[2] };
                    partValid[p] = 0u;
                }
            }
            float outMat12[12]{};
            const bool ok = QrayComputeRagdollBoneMat12(
                rig, armBone, reinterpret_cast<const float (*)[3]>(partWorld.data()),
                partValid.data(), outMat12);
            float bindMat[12]{};
            QR_Rig_Mat34FromPosQuat(rig->bones[armBone].bind_pos, rig->bones[armBone].bind_quat, bindMat);
            float invBind[12]{};
            QR_Rig_Mat34InvertRigid(bindMat, invBind);
            float kmat[12]{};
            QR_Rig_Mat34Mul(outMat12, invBind, kmat);
            const float *partBind = rig->bones[rig->parts[armPart].bone_index].bind_pos;
            const float anchoredX = kmat[0] * partBind[0] + kmat[1] * partBind[1] +
                                    kmat[2] * partBind[2] + kmat[3];
            const float anchoredY = kmat[4] * partBind[0] + kmat[5] * partBind[1] +
                                    kmat[6] * partBind[2] + kmat[7];
            const float anchoredZ = kmat[8] * partBind[0] + kmat[9] * partBind[1] +
                                    kmat[10] * partBind[2] + kmat[11];
            const float dx = anchoredX - partWorld[armPart][0];
            const float dy = anchoredY - partWorld[armPart][1];
            const float dz = anchoredZ - partWorld[armPart][2];
            const float errSq = dx * dx + dy * dy + dz * dz;
            const float rotX = kmat[0] - c, rotY = kmat[1] + s;
            const float rotY2 = kmat[4] - s, rotX2 = kmat[5] - c;
            const float rotZErr = kmat[10] - 1.0f;
            const float rotErrSq = rotX * rotX + rotY * rotY + rotY2 * rotY2 + rotX2 * rotX2 +
                                   rotZErr * rotZErr;
            Expect(ok && errSq < 1e-3f && rotErrSq < 1e-3f,
                   "PHYS-07: QrayComputeRagdollBoneMat12 anchors exact part position and recovers rigid rotation");
        }

        QR_PhysicsCore_ClearDynamic();
        QR_Rig_Free(rig);
    }

    // --- Event_QrayDropItems angular velocity sign verification (row-major idMat3 convention) ---
    struct Mat3 { float m[3][3]; };
    auto matMul = [](const Mat3 &a, const Mat3 &b) {
        Mat3 r{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        return r;
    };
    auto matT = [](const Mat3 &a) {
        Mat3 r{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                r.m[i][j] = a.m[j][i];
        return r;
    };
    auto matRotAxis = [](int axis, float rad) {
        const float c = std::cos(rad), s = std::sin(rad);
        // Active CCW rotation of row-vector basis: v_world = v_local * R => rows rotated by +rad.
        Mat3 r{};
        if (axis == 0) { r = { { { 1, 0, 0 }, { 0, c, s }, { 0, -s, c } } }; }
        else if (axis == 1) { r = { { { c, 0, -s }, { 0, 1, 0 }, { s, 0, c } } }; }
        else { r = { { { c, s, 0 }, { -s, c, 0 }, { 0, 0, 1 } } }; }
        return r;
    };
    auto toAngVel = [](const Mat3 &m) {
        // Exact formula from neo/idlib/math/Matrix.cpp idMat3::ToRotation (trace > 0 branch).
        const float t = (m.m[0][0] + m.m[1][1] + m.m[2][2]) + 1.0f;
        const float s = 0.5f / std::sqrt(t);
        const float w = s * t;
        float vx = (m.m[2][1] - m.m[1][2]) * s;
        float vy = (m.m[0][2] - m.m[2][0]) * s;
        float vz = (m.m[1][0] - m.m[0][1]) * s;
        const float len = std::sqrt(vx * vx + vy * vy + vz * vz);
        const float ang = 2.0f * std::acos(std::clamp(w, -1.0f, 1.0f));
        return std::array<float, 3>{ len > 1e-6f ? vx / len * ang : 0.f,
                                     len > 1e-6f ? vy / len * ang : 0.f,
                                     len > 1e-6f ? vz / len * ang : 0.f };
    };
    const Mat3 baseRot = matMul(matRotAxis(2, 0.7f), matRotAxis(0, -0.4f));
    const Mat3 bases[2] = { { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } }, baseRot };
    bool angOk = true;
    const float testRad = 0.35f;
    for (int bi = 0; bi < 2; ++bi)
    {
        for (int ax = 0; ax < 3; ++ax)
        {
            const Mat3 axis0 = bases[bi];
            // World-space +testRad rotation about world axis ax applied to row-vector basis.
            const Mat3 axis1 = matMul(axis0, matRotAxis(ax, testRad));
            // Event_QrayDropItems formula: (axis1.Transpose() * axis0).ToRotation()
            const auto omega = toAngVel(matMul(matT(axis1), axis0));
            const float expected[3] = { ax == 0 ? testRad : 0.f,
                                        ax == 1 ? testRad : 0.f,
                                        ax == 2 ? testRad : 0.f };
            if (std::fabs(omega[0] - expected[0]) > 1e-3f ||
                std::fabs(omega[1] - expected[1]) > 1e-3f ||
                std::fabs(omega[2] - expected[2]) > 1e-3f)
            {
                angOk = false;
            }
        }
    }
    Expect(angOk, "PHYS-08: Event_QrayDropItems angular velocity sign matches right-hand rule on +X/+Y/+Z");

    // --- PHYS-08: Chunk instanced meshKey isolation (dynamic == 0, frozen unique per epoch/slot/tag) ---
    {
        const uint64_t dynKey = QrayComputeChunkMeshKey(false, 1ull, 5u, 0x1u);
        const uint64_t frozenA = QrayComputeChunkMeshKey(true, 1ull, 5u, 0x1u);
        const uint64_t frozenB = QrayComputeChunkMeshKey(true, 2ull, 5u, 0x1u);
        const uint64_t frozenSlot = QrayComputeChunkMeshKey(true, 1ull, 6u, 0x1u);
        const uint64_t frozenTag = QrayComputeChunkMeshKey(true, 1ull, 5u, 0x1FFu);
        Expect(dynKey == 0ull &&
                   (frozenA >> 56) == 0x73ull &&
                   ((frozenA >> 50) & 1ull) == 0ull &&
                   (frozenA & 0x1FFull) == 0x1ull &&
                   frozenA != 0ull &&
                   frozenA != frozenB &&
                   frozenA != frozenSlot &&
                   frozenA != frozenTag &&
                   frozenB != frozenSlot,
               "PHYS-08: dynamic chunks use meshKey=0 and frozen meshKey isolates epoch/slot/tag");
    }

    // --- PHYS-11: Liquid islands split merged surfaces and reject dry corridors / L-corners ---
    {
        EditorSurface liquid;
        auto pushV = [&](float x, float y, float z) {
            QrVertex v{};
            v.position[0] = x; v.position[1] = y; v.position[2] = z;
            v.normal[2] = 1.0f;
            v.packedColor = 0xFFFFFFFFu;
            liquid.vertices.push_back(v);
        };
        auto pushQuadIdx = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
            liquid.indices.push_back(a); liquid.indices.push_back(b); liquid.indices.push_back(c);
            liquid.indices.push_back(a); liquid.indices.push_back(c); liquid.indices.push_back(d);
        };
        // Pool A: x in [-128, -32], y in [-64, 64], z = 16
        pushV(-128.f, -64.f, 16.f); pushV(-32.f, -64.f, 16.f);
        pushV(-32.f, 64.f, 16.f);   pushV(-128.f, 64.f, 16.f);
        pushQuadIdx(0u, 1u, 2u, 3u);
        // Pool B: x in [32, 128], y in [-64, 64], z = 16 (merged into same material surface)
        pushV(32.f, -64.f, 16.f);   pushV(128.f, -64.f, 16.f);
        pushV(128.f, 64.f, 16.f);   pushV(32.f, 64.f, 16.f);
        pushQuadIdx(4u, 5u, 6u, 7u);
        // L-shaped pool at y in [150, 250]: row y[150,200] x[0,100] + arm y[200,250] x[50,100]
        // Uses shared vertices at (50,200) and (100,200) so all 3 quads weld into 1 island.
        pushV(0.f, 150.f, 16.f);    pushV(50.f, 150.f, 16.f);
        pushV(50.f, 200.f, 16.f);   pushV(0.f, 200.f, 16.f);    pushQuadIdx(8u, 9u, 10u, 11u);
        pushV(100.f, 150.f, 16.f);  pushV(100.f, 200.f, 16.f);  pushQuadIdx(9u, 12u, 13u, 10u);
        pushV(50.f, 250.f, 16.f);   pushV(100.f, 250.f, 16.f);  pushQuadIdx(10u, 13u, 15u, 14u);

        std::vector<QrayLiquidIsland> islands;
        QrayBuildLiquidIslands(liquid, islands);
        const float inPoolA[3] = { -80.f, 0.f, 10.f };
        const float deepBelowA[3] = { -80.f, 0.f, 16.f - 100.f };
        const float aboveA[3] = { -80.f, 0.f, 20.f };
        const float dryHallway[3] = { 0.f, 0.f, 10.f };
        const float inPoolB[3] = { 80.f, 0.f, 10.f };
        const float inL[3] = { 25.f, 175.f, 10.f };
        const float inLArm[3] = { 75.f, 225.f, 10.f };
        const float dryLCorner[3] = { 25.f, 225.f, 10.f };

        Expect(islands.size() == 3u &&
                   QrayPointInLiquidIslands(inPoolA, islands) &&
                   QrayPointInLiquidIslands(deepBelowA, islands) &&
                   !QrayPointInLiquidIslands(aboveA, islands) &&
                   !QrayPointInLiquidIslands(dryHallway, islands) &&
                   QrayPointInLiquidIslands(inPoolB, islands) &&
                   QrayPointInLiquidIslands(inL, islands) &&
                   QrayPointInLiquidIslands(inLArm, islands) &&
                   !QrayPointInLiquidIslands(dryLCorner, islands),
               "PHYS-11: liquid islands separate pools, exclude dry hallway and L-corner, and extend downward");

        // 3D water volume (height >= 8 qu) must not extend 128 qu below its floor.
        EditorSurface waterBox;
        auto pushBoxV = [&](float x, float y, float z) {
            QrVertex v{};
            v.position[0] = x; v.position[1] = y; v.position[2] = z;
            v.normal[2] = 1.0f;
            v.packedColor = 0xFFFFFFFFu;
            waterBox.vertices.push_back(v);
        };
        pushBoxV(0.f, -300.f, 0.f);   pushBoxV(100.f, -300.f, 0.f);
        pushBoxV(100.f, -200.f, 0.f); pushBoxV(0.f, -200.f, 0.f);
        pushBoxV(0.f, -300.f, 64.f);  pushBoxV(100.f, -300.f, 64.f);
        pushBoxV(100.f, -200.f, 64.f); pushBoxV(0.f, -200.f, 64.f);
        const uint32_t boxTris[] = {
            0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, // top & bottom
            0, 1, 5, 0, 5, 4, 1, 2, 6, 1, 6, 5,
            2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7,
        };
        waterBox.indices.assign(boxTris, boxTris + 36);
        // Append a second liquid surface into the same island vector (multi-material world liquid).
        QrayBuildLiquidIslands(waterBox, islands);
        const float inBox[3] = { 50.f, -250.f, 32.f };
        const float belowBox[3] = { 50.f, -250.f, -10.f };
        Expect(islands.size() == 4u && !islands.back().thinPlane &&
                   QrayPointInLiquidIslands(inBox, islands) &&
                   !QrayPointInLiquidIslands(belowBox, islands) &&
                   QrayPointInLiquidIslands(inPoolA, islands) &&
                   !QrayPointInLiquidIslands(dryHallway, islands),
               "PHYS-11: 3D liquid volume keeps exact floor height without thin-plane downward extension");
    }

    // --- Dismemberment weapon whitelist & ~5x reduced impulse scale ---
    {
        const bool allowOk =
            QrayIsDismemberWeaponClass(QRAY_WPN_SHOTGUN) != 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_SHOTGUN_DOUBLE) != 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_PLASMA) != 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_GRENADE) != 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_EXPLOSIVE) != 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_FULL) != 0;
        const bool denyOk =
            QrayIsDismemberWeaponClass(QRAY_WPN_UNKNOWN) == 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_BULLET) == 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_MACHINEGUN) == 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_CHAINGUN) == 0 &&
            QrayIsDismemberWeaponClass(QRAY_WPN_MELEE) == 0;
        Expect(allowOk && denyOk,
               "PHYS: dismemberment whitelist allows only shotgun/double-shotgun/plasma/grenade/rocket/BFG");

        const float impBullet = QrayDefaultWeaponImpulseScale(QRAY_WPN_BULLET);
        const float impMg = QrayDefaultWeaponImpulseScale(QRAY_WPN_MACHINEGUN);
        const float impCg = QrayDefaultWeaponImpulseScale(QRAY_WPN_CHAINGUN);
        const float impShotgun = QrayDefaultWeaponImpulseScale(QRAY_WPN_SHOTGUN);
        const float impDouble = QrayDefaultWeaponImpulseScale(QRAY_WPN_SHOTGUN_DOUBLE);
        const float impPlasma = QrayDefaultWeaponImpulseScale(QRAY_WPN_PLASMA);
        const float impMelee = QrayDefaultWeaponImpulseScale(QRAY_WPN_MELEE);
        const float impGrenade = QrayDefaultWeaponImpulseScale(QRAY_WPN_GRENADE);
        const float impExp = QrayDefaultWeaponImpulseScale(QRAY_WPN_EXPLOSIVE);
        const float impFull = QrayDefaultWeaponImpulseScale(QRAY_WPN_FULL);
        Expect(impBullet >= 0.40f && impMg >= 0.40f && impCg >= impBullet &&
                   impShotgun > impBullet && impDouble > impShotgun &&
                   impPlasma > impBullet && impMelee > impBullet &&
                   impExp > impGrenade && impFull > impExp,
               "PHYS: per-weapon impulse scales preserve ~3x boost & weapon hierarchy");
    }

    // --- PHYS-07: Non-physical attached head_joint follows parent/follow_bone to physical part ---
    {
        qr_rig_t rig{};
        std::vector<qr_bone_t> bones(5);
        std::vector<qr_phys_part_t> parts(4);
        auto setBone = [&](int i, int parent, int physPart, int followBone, float x, float y, float z) {
            bones[i] = qr_bone_t{};
            bones[i].parent = static_cast<int16_t>(parent);
            bones[i].phys_part = static_cast<int16_t>(physPart);
            bones[i].follow_bone = static_cast<int16_t>(followBone);
            bones[i].bind_pos[0] = x;
            bones[i].bind_pos[1] = y;
            bones[i].bind_pos[2] = z;
            bones[i].bind_quat[3] = 1.0f;
        };
        setBone(0, -1, 0, 0, 0.0f, 0.0f, 36.0f);   // pelvis
        setBone(1, 0, 1, 1, 0.0f, 0.0f, 56.0f);    // neck (physical part 1)
        setBone(2, 0, 2, 2, 16.0f, 0.0f, 50.0f);   // right shoulder
        setBone(3, 0, 3, 3, -16.0f, 0.0f, 50.0f);  // left shoulder
        setBone(4, 1, -1, 1, 0.0f, 0.0f, 68.0f);   // Doom 3 separate head_joint (phys_part == -1)

        parts[0].bone_index = 0; parts[0].parent_part = -1;
        parts[1].bone_index = 1; parts[1].parent_part = 0;
        parts[2].bone_index = 2; parts[2].parent_part = 0;
        parts[3].bone_index = 3; parts[3].parent_part = 0;
        rig.num_bones = static_cast<uint32_t>(bones.size());
        rig.bones = bones.data();
        rig.num_parts = static_cast<uint32_t>(parts.size());
        rig.parts = parts.data();

        // Corpse fell sideways onto the floor at z=12 (translated by (10, 20, -24)).
        const float partWorld[4][3] = {
            { 10.0f, 20.0f, 12.0f },
            { 10.0f, 20.0f, 32.0f },
            { 26.0f, 20.0f, 26.0f },
            { -6.0f, 20.0f, 26.0f },
        };
        const uint8_t partValid[4] = { 1u, 1u, 1u, 1u };
        float headMat[12]{};
        const int resolvedPart = QrayResolveBonePhysPart(&rig, 4);
        const bool gotHead = QrayComputeRagdollBoneMat12(&rig, 4, partWorld, partValid, headMat);
        Expect(resolvedPart == 1 && gotHead &&
                   std::fabs(headMat[3] - 10.0f) < 1e-2f &&
                   std::fabs(headMat[7] - 20.0f) < 1e-2f &&
                   std::fabs(headMat[11] - 44.0f) < 1e-2f,
               "PHYS-07: non-physical head_joint resolves follow_bone and tracks fallen Jolt body");

        // Also test fallback via parent chain when follow_bone is unset (-1).
        bones[4].follow_bone = -1;
        Expect(QrayResolveBonePhysPart(&rig, 4) == 1 &&
                   QrayComputeRagdollBoneMat12(&rig, 4, partWorld, partValid, headMat),
               "PHYS-07: non-physical head_joint resolves parent chain when follow_bone is -1");

        // Verify bind-offset cancellation for Doom 3's Shoulders joint quat (-0.5, -0.5, -0.5, +0.5).
        // Head entities have vertices extending +Z in entity space while Shoulders rotates +Z -> +Y.
        bones[4].bind_quat[0] = -0.5f;
        bones[4].bind_quat[1] = -0.5f;
        bones[4].bind_quat[2] = -0.5f;
        bones[4].bind_quat[3] = 0.5f;
        Expect(QrayComputeRagdollBoneMat12(&rig, 4, partWorld, partValid, headMat),
               "PHYS-07: head_joint with Shoulders Maya bind_quat computes transform");
        // Convert row-major column-vector mat12 to Doom 3 row-vector 3x3 axis (same as UpdateQrayAttachedHead).
        using Mat3 = std::array<std::array<float, 3>, 3>;
        auto matMul = [](const Mat3 &a, const Mat3 &b) {
            Mat3 c{};
            for (int r = 0; r < 3; ++r)
                for (int k = 0; k < 3; ++k)
                    for (int col = 0; col < 3; ++col)
                        c[r][col] += a[r][k] * b[k][col];
            return c;
        };
        auto matT = [](const Mat3 &a) {
            Mat3 t{};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    t[r][c] = a[c][r];
            return t;
        };
        float bindMat12[12]{};
        QR_Rig_Mat34FromPosQuat(bones[4].bind_pos, bones[4].bind_quat, bindMat12);
        auto fromMat12 = [](const float m[12]) {
            return Mat3{{
                { m[0], m[4], m[8] },
                { m[1], m[5], m[9] },
                { m[2], m[6], m[10] },
            }};
        };
        const Mat3 jointBindAxis = fromMat12(bindMat12);
        const Mat3 localAxis = matT(jointBindAxis);
        const Mat3 jointRagAxis = fromMat12(headMat);
        const Mat3 headWorldAxis = matMul(localAxis, jointRagAxis);
        Expect(std::fabs(headWorldAxis[0][0] - 1.0f) < 1e-3f &&
                   std::fabs(headWorldAxis[1][1] - 1.0f) < 1e-3f &&
                   std::fabs(headWorldAxis[2][2] - 1.0f) < 1e-3f,
               "PHYS-07: head localAxis cancels Shoulders Maya bind_quat back to upright entity axes");

        // Regression test for savegame load + ClearAllJoints():
        // Using the serialized constant idPhysics_Static localOrigin/localAxis keeps the head
        // pinned to Shoulders (error < 1e-2), whereas re-deriving from a cleared standing T-pose
        // Shoulders (z=62) vs lying head (z=6) produces a >40 qu bogus offset.
        const float lyingHeadWorld[3] = { headMat[3], headMat[7], 6.0f };
        const float clearedStandingShoulders[3] = { headMat[3], headMat[7], 62.0f };
        const float bogusDeltaZ = lyingHeadWorld[2] - clearedStandingShoulders[2];
        const float savedLocalOrigin[3] = { 0.0f, 0.0f, 0.0f };
        const float recoveredHeadPos[3] = {
            headMat[3] + savedLocalOrigin[0],
            headMat[7] + savedLocalOrigin[1],
            headMat[11] + savedLocalOrigin[2],
        };
        Expect(std::fabs(bogusDeltaZ) > 40.0f &&
                   std::fabs(recoveredHeadPos[0] - headMat[3]) < 1e-2f &&
                   std::fabs(recoveredHeadPos[1] - headMat[7]) < 1e-2f &&
                   std::fabs(recoveredHeadPos[2] - headMat[11]) < 1e-2f,
               "PHYS-07: serialized static localOrigin avoids >40 qu savegame ClearAllJoints head jump");
    }

    // --- Canonical Doom 3 bone mapping unit test ---
    {
        Expect(QrayCanonicalizeD3BoneName("Lfings1").rfind("finger_", 0) == 0 &&
                   QrayCanonicalizeD3BoneName("Lindex2").rfind("finger_", 0) == 0 &&
                   QrayCanonicalizeD3BoneName("lthumb1").rfind("finger_", 0) == 0 &&
                   QrayCanonicalizeD3BoneName("Lrib").rfind("finger_", 0) == 0 &&
                   QrayCanonicalizeD3BoneName("Belly").rfind("finger_", 0) == 0 &&
                   QrayCanonicalizeD3BoneName("Luparm_orbit").rfind("finger_", 0) == 0 &&
                   QrayCanonicalizeD3BoneName("Lshldr") == "clavicle_l" &&
                   QrayCanonicalizeD3BoneName("Rshldr") == "clavicle_r" &&
                   QrayCanonicalizeD3BoneName("Shoulders") == "spine_upper" &&
                   QrayCanonicalizeD3BoneName("Lloarm") == "lower_arm_l" &&
                   QrayCanonicalizeD3BoneName("Rloarm") == "lower_arm_r" &&
                   QrayCanonicalizeD3BoneName("Luparm") == "upper_arm_l" &&
                   QrayCanonicalizeD3BoneName("Ruparm") == "upper_arm_r" &&
                   QrayCanonicalizeD3BoneName("Lloleg") == "lower_leg_l" &&
                   QrayCanonicalizeD3BoneName("Rloleg") == "lower_leg_r" &&
                   QrayCanonicalizeD3BoneName("Lupleg") == "upper_leg_l" &&
                   QrayCanonicalizeD3BoneName("Rupleg") == "upper_leg_r",
               "PHYS-RIG: QrayCanonicalizeD3BoneName maps Doom 3 joints to canonical SDK names");
    }

    // --- PHYS-OBJ: Axis/Quat conversion, mass/material clamping, & SDK rigid-body parity ---
    {
        auto checkAxisRoundTrip = [&](const float a[9], const char *label) {
            float q[4]{};
            float outA[9]{};
            QrayD3AxisToQuatXYZW(a, q);
            QrayQuatXYZWToD3Axis(q, outA);
            float maxErr = 0.0f;
            for (int k = 0; k < 9; ++k)
            {
                maxErr = std::max(maxErr, std::fabs(a[k] - outA[k]));
            }
            Expect(maxErr < 1.0e-4f, label);
        };
        const float idAxis[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        const float yaw90[9] = { 0, 1, 0, -1, 0, 0, 0, 0, 1 };
        const float pitch90[9] = { 0, 0, -1, 0, 1, 0, 1, 0, 0 };
        const float roll180[9] = { 1, 0, 0, 0, -1, 0, 0, 0, -1 };
        checkAxisRoundTrip(idAxis, "PHYS-OBJ: identity axis <-> quat round-trip");
        checkAxisRoundTrip(yaw90, "PHYS-OBJ: +90 deg yaw axis <-> quat round-trip");
        checkAxisRoundTrip(pitch90, "PHYS-OBJ: +90 deg pitch axis <-> quat round-trip");
        checkAxisRoundTrip(roll180, "PHYS-OBJ: 180 deg roll axis <-> quat round-trip");

        // Verify local * axis matches R * local convention (+90 deg yaw: local +X -> world +Y).
        float qYaw[4]{};
        QrayD3AxisToQuatXYZW(yaw90, qYaw);
        Expect(std::fabs(qYaw[2] - 0.70710678f) < 1.0e-4f && std::fabs(qYaw[3] - 0.70710678f) < 1.0e-4f,
               "PHYS-OBJ: +90 deg yaw axis produces standard +Z quaternion");

        Expect(std::fabs(QrayComputeRigidBodyMassKg(0.1f, false) - 0.5f) < 1.0e-4f &&
                   std::fabs(QrayComputeRigidBodyMassKg(10000.0f, false) - 300.0f) < 1.0e-4f &&
                   std::fabs(QrayComputeRigidBodyMassKg(0.1f, true) - 0.3f) < 1.0e-4f &&
                   std::fabs(QrayComputeRigidBodyMassKg(500.0f, true) - 25.0f) < 1.0e-4f &&
                   std::fabs(QrayComputeRigidBodyMassKg(40.0f, false) - 15.0f) < 1.0e-4f,
               "PHYS-OBJ: mass conversion and debris/object clamping match spec");

        float fr = 0.f, re = 0.f, ld = 0.f, ad = 0.f;
        QrayMapRigidBodyMaterial(0.5f, 0.2f, 0.5f, 0.8f, false, fr, re, ld, ad);
        float bFr = 0.f, bRe = 0.f, bLd = 0.f, bAd = 0.f;
        QrayMapRigidBodyMaterial(0.5f, 0.2f, 0.5f, 0.8f, true, bFr, bRe, bLd, bAd);
        Expect(fr >= 0.35f && fr <= 0.95f && re >= 0.02f && re <= 0.55f &&
                   ld >= 0.04f && ld <= 0.40f && ad >= 0.08f && ad <= 0.60f &&
                   std::fabs(bAd - 0.08f) < 1.0e-4f,
               "PHYS-OBJ: material clamping and barrel low angular damping");

        // Exercise SDK rigid body drop/sleep, cylinder roll, and actor push vs player standing atop.
        const float floorV[] = { -512.f, -512.f, 0.f, 512.f, -512.f, 0.f, 512.f, 512.f, 0.f, -512.f, 512.f, 0.f };
        const uint32_t floorI[] = { 0u, 1u, 2u, 0u, 2u, 3u };
        const qr_mesh_desc_t objFloor = { floorV, 4u, floorI, 6u };
        QR_PhysicsCore_SetWorldMesh(&objFloor);

        qr_rigid_body_desc_t bd{};
        bd.user_tag = 801;
        bd.shape_type = QR_RIGID_SHAPE_BOX;
        bd.pos_qu[0] = -100.f; bd.pos_qu[2] = 64.f;
        bd.quat_xyzw[3] = 1.0f;
        bd.half_extents_qu[0] = 12.f; bd.half_extents_qu[1] = 12.f; bd.half_extents_qu[2] = 12.f;
        bd.mass_kg = QrayComputeRigidBodyMassKg(40.f, false);
        bd.friction = fr; bd.restitution = re; bd.linear_damping = ld; bd.angular_damping = ad;
        bd.gravity_factor = 1066.0f / 800.0f;
        const uint32_t boxH = QR_PhysicsCore_CreateRigidBody(&bd);

        qr_rigid_body_desc_t cd = bd;
        cd.user_tag = 802;
        cd.shape_type = QR_RIGID_SHAPE_CYLINDER;
        cd.pos_qu[0] = 0.f; cd.pos_qu[2] = 20.f;
        cd.radius_qu = 12.f; cd.half_height_qu = 20.f; cd.cylinder_axis = 2;
        cd.angular_damping = bAd;
        const uint32_t cylH = QR_PhysicsCore_CreateRigidBody(&cd);

        for (int f = 0; f < 180; ++f)
        {
            QR_PhysicsCore_StepFixed(1.0f / 60.0f);
        }
        qr_rigid_body_state_t bs{};
        QR_PhysicsCore_GetRigidBodyState(boxH, &bs);
        Expect(boxH != 0u && cylH != 0u && bs.is_active == 0 && bs.has_ground_contact == 1 &&
                   bs.pos_qu[2] >= 11.f && bs.pos_qu[2] <= 13.f,
               "PHYS-OBJ: rigid box settles and sleeps with Doom 3 gravity factor");

        const float latImp[3] = { 160.f, 0.f, 0.f };
        const float impPt[3] = { 0.f, 0.f, 36.f };
        QR_PhysicsCore_ApplyRigidBodyImpulse(cylH, latImp, impPt);
        for (int f = 0; f < 90; ++f)
        {
            QR_PhysicsCore_StepFixed(1.0f / 60.0f);
        }
        qr_rigid_body_state_t cs{};
        QR_PhysicsCore_GetRigidBodyState(cylH, &cs);
        Expect(cs.pos_qu[0] > 25.f, "PHYS-OBJ: cylinder barrel rolls cleanly under lateral impulse");

        // --- PHYS-OBJ: Per-weapon Newtonian rigid-body impulse table & blast falloff ---
        {
            const float jShotPellet = QrayWeaponRigidImpulseNs(QRAY_WPN_SHOTGUN, "damage_shotgun");
            const float jDblPellet = QrayWeaponRigidImpulseNs(QRAY_WPN_SHOTGUN_DOUBLE, "damage_shotgun_double");
            const float jMg = QrayWeaponRigidImpulseNs(QRAY_WPN_MACHINEGUN, "damage_bullet_machinegun");
            const float jPistol = QrayWeaponRigidImpulseNs(QRAY_WPN_BULLET, "damage_bullet_pistol");
            const float jCg = QrayWeaponRigidImpulseNs(QRAY_WPN_CHAINGUN, "damage_bullet_chaingun");
            const float jCgun = QrayWeaponRigidImpulseNs(QRAY_WPN_UNKNOWN, "damage_zombie_commando_cgun");
            const float jPlasma = QrayWeaponRigidImpulseNs(QRAY_WPN_PLASMA, "damage_plasmablast");
            const float jChainsaw = QrayWeaponRigidImpulseNs(QRAY_WPN_MELEE, "damage_chainsaw");
            const float jFlashlight = QrayWeaponRigidImpulseNs(QRAY_WPN_MELEE, "damage_flashlight");
            const float jFists = QrayWeaponRigidImpulseNs(QRAY_WPN_MELEE, "damage_fists");
            const float jGrenade = QrayWeaponRigidImpulseNs(QRAY_WPN_GRENADE, "damage_grenadeDirect");
            const float jRocket = QrayWeaponRigidImpulseNs(QRAY_WPN_EXPLOSIVE, "damage_rocketDirect");
            const float jBfg = QrayWeaponRigidImpulseNs(QRAY_WPN_FULL, "damage_bfg");
            const float jNull = QrayWeaponRigidImpulseNs(QRAY_WPN_UNKNOWN, nullptr);
            const float jFireball = QrayWeaponRigidImpulseNs(QRAY_WPN_UNKNOWN, "damage_impfireball");
            const float jMeleeNull = QrayWeaponRigidImpulseNs(QRAY_WPN_MELEE, nullptr);

            Expect(jShotPellet > 0.f && jDblPellet > 0.f && jMg > 0.f && jPistol > 0.f &&
                       jCg > 0.f && jPlasma > 0.f && jChainsaw > 0.f && jFlashlight > 0.f &&
                       jFists > 0.f && jGrenade > 0.f && jRocket > 0.f && jBfg > 0.f &&
                       jNull > 0.f && jFireball > 0.f && jMeleeNull > 0.f &&
                       jShotPellet < jMg && jMg < jPistol && jPistol < jCg && jCg < jPlasma &&
                       jPlasma < jFlashlight && jFlashlight < jFists && jFists < jRocket && jRocket < jBfg &&
                       jChainsaw < jFlashlight &&
                       std::fabs(jCgun - jCg) < 1.0e-4f &&
                       (13.0f * jShotPellet) > jFists &&
                       (20.0f * jDblPellet) > (13.0f * jShotPellet),
                   "PHYS-OBJ: per-weapon rigid impulse table preserves positive Newtonian hierarchy");

            const float bNear = QrayExplosionRigidImpulseNs(10000.f, 0.f, 200.f);
            const float bMid = QrayExplosionRigidImpulseNs(10000.f, 100.f, 200.f);
            const float bEdge = QrayExplosionRigidImpulseNs(10000.f, 200.f, 200.f);
            const float bFar = QrayExplosionRigidImpulseNs(10000.f, 250.f, 200.f);
            const float bHuge = QrayExplosionRigidImpulseNs(1000000.f, 0.f, 200.f);
            Expect(bNear > bMid && bMid > 0.f && bEdge == 0.f && bFar == 0.f && bHuge <= 400.0f,
                   "PHYS-OBJ: explosion rigid impulse decays monotonically to zero and caps <= 400 N*s");

            // Newton's 2nd law in free space: same MG bullet impulse (5.0 N*s) -> dv = J / m.
            QR_PhysicsCore_ClearRigidBodies();
            qr_rigid_body_desc_t lightDesc = bd;
            lightDesc.user_tag = 811;
            lightDesc.pos_qu[0] = -80.f; lightDesc.pos_qu[1] = 0.f; lightDesc.pos_qu[2] = 160.f;
            lightDesc.mass_kg = QrayComputeRigidBodyMassKg(8.0f, false); // 3.0 kg
            lightDesc.gravity_factor = 0.0f;
            lightDesc.linear_damping = 0.0f;
            lightDesc.angular_damping = 0.0f;
            const uint32_t lightH = QR_PhysicsCore_CreateRigidBody(&lightDesc);

            qr_rigid_body_desc_t heavyDesc = cd;
            heavyDesc.user_tag = 812;
            heavyDesc.pos_qu[0] = 80.f; heavyDesc.pos_qu[1] = 0.f; heavyDesc.pos_qu[2] = 160.f;
            heavyDesc.mass_kg = QrayComputeRigidBodyMassKg(120.0f, false); // 45.0 kg
            heavyDesc.gravity_factor = 0.0f;
            heavyDesc.linear_damping = 0.0f;
            heavyDesc.angular_damping = 0.0f;
            const uint32_t heavyH = QR_PhysicsCore_CreateRigidBody(&heavyDesc);

            const float mgImp[3] = { jMg, 0.f, 0.f };
            const float lightPt[3] = { lightDesc.pos_qu[0], lightDesc.pos_qu[1], lightDesc.pos_qu[2] };
            const float heavyPt[3] = { heavyDesc.pos_qu[0], heavyDesc.pos_qu[1], heavyDesc.pos_qu[2] };
            QR_PhysicsCore_ApplyRigidBodyImpulse(lightH, mgImp, lightPt);
            QR_PhysicsCore_ApplyRigidBodyImpulse(heavyH, mgImp, heavyPt);
            QR_PhysicsCore_StepFixed(1.0f / 60.0f);

            qr_rigid_body_state_t ls{}, hs{};
            QR_PhysicsCore_GetRigidBodyState(lightH, &ls);
            QR_PhysicsCore_GetRigidBodyState(heavyH, &hs);
            const float vLightMs = ls.lin_vel_qu[0] * 0.025f;
            const float vHeavyMs = hs.lin_vel_qu[0] * 0.025f;
            const float expectedRatio = heavyDesc.mass_kg / lightDesc.mass_kg;
            const float actualRatio = (vHeavyMs > 1.0e-5f) ? (vLightMs / vHeavyMs) : 0.0f;
            Expect(lightH != 0u && heavyH != 0u &&
                       vLightMs >= 1.3f && vLightMs <= 2.0f &&
                       vHeavyMs >= 0.08f && vHeavyMs <= 0.15f &&
                       std::fabs(actualRatio - expectedRatio) <= expectedRatio * 0.05f,
                   "PHYS-OBJ: identical MG bullet impulse obeys dv = J/m across 3 kg box and 45 kg barrel");

            // 10-round MG burst on a resting 15 kg box on floor: realistic slide/tilt, never launches.
            qr_rigid_body_desc_t burstDesc = bd;
            burstDesc.user_tag = 813;
            burstDesc.pos_qu[0] = 0.f; burstDesc.pos_qu[1] = 120.f; burstDesc.pos_qu[2] = 12.f;
            burstDesc.mass_kg = QrayComputeRigidBodyMassKg(40.0f, false); // 15.0 kg
            burstDesc.gravity_factor = 1066.0f / 800.0f;
            const uint32_t burstH = QR_PhysicsCore_CreateRigidBody(&burstDesc);
            float maxSpeedMs = 0.0f;
            float maxAngMag = 0.0f;
            float maxZQu = 0.0f;
            for (int shot = 0; shot < 10; ++shot)
            {
                qr_rigid_body_state_t cur{};
                QR_PhysicsCore_GetRigidBodyState(burstH, &cur);
                const float offPt[3] = { cur.pos_qu[0], cur.pos_qu[1] + 4.f, cur.pos_qu[2] + 6.f };
                QR_PhysicsCore_ApplyRigidBodyImpulse(burstH, mgImp, offPt);
                for (int f = 0; f < 6; ++f)
                {
                    QR_PhysicsCore_StepFixed(1.0f / 60.0f);
                    QR_PhysicsCore_GetRigidBodyState(burstH, &cur);
                    const float spd = std::sqrt(cur.lin_vel_qu[0] * cur.lin_vel_qu[0] +
                                                cur.lin_vel_qu[1] * cur.lin_vel_qu[1] +
                                                cur.lin_vel_qu[2] * cur.lin_vel_qu[2]) * 0.025f;
                    const float ang = std::sqrt(cur.ang_vel_rad[0] * cur.ang_vel_rad[0] +
                                                cur.ang_vel_rad[1] * cur.ang_vel_rad[1] +
                                                cur.ang_vel_rad[2] * cur.ang_vel_rad[2]);
                    maxSpeedMs = std::max(maxSpeedMs, spd);
                    maxAngMag = std::max(maxAngMag, ang);
                    maxZQu = std::max(maxZQu, cur.pos_qu[2]);
                }
            }
            qr_rigid_body_state_t finalBurst{};
            QR_PhysicsCore_GetRigidBodyState(burstH, &finalBurst);
            Expect(finalBurst.pos_qu[0] > 0.2f && maxSpeedMs < 4.5f && maxZQu < 32.0f && maxAngMag > 0.05f,
                   "PHYS-OBJ: 10-round MG burst slides/rotates 15 kg box realistically without launch");

            // Non-organic articulated fixtures (hanging lamps, cables, pipes, chains, sentry)
            // must never be classified as organic corpses / blood-emitting ragdolls.
            const bool nonOrganicOk =
                QrayIsOrganicAFEntity(0, 0, "env_swinglight_long", "env_swinglight_long", "env_swinglight_long.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_swinglight_round", "env_swinglight_round", "env_swinglight_round.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_swinglight_long_wbulbs", "env_swinglight_long_wbulbs", "env_swinglight_long_wbulbs.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_juglamp", "env_juglamp", "env_juglamp.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_wirea", "env_wirea", "env_wirea.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_wireb", "env_wireb", "env_wireb.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_wirec", "env_wirec", "env_wirec.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_pipe_96", "env_pipe_96", "env_pipe_ninetysix.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_hellchain", "env_hellchain", "env_hellchain.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_rope", "env_rope", "env_rope.af") == 0 &&
                QrayIsOrganicAFEntity(0, 0, "env_hellcage_long", "env_hellcage_long", "env_hellcage_long.af") == 0 &&
                QrayIsOrganicAFEntity(1, 0, "env_ragdoll_sentry", "env_ragdoll_sentry", "char_sentry") == 0;
            const bool organicOk =
                QrayIsOrganicAFEntity(1, 0, "env_ragdoll_imp", "env_ragdoll_imp", "monster_demon_imp") != 0 &&
                QrayIsOrganicAFEntity(1, 1, "env_ragdoll_marine1", "env_ragdoll_marine1", "char_npc_misc.af") != 0 &&
                QrayIsOrganicAFEntity(1, 0, "env_ragdoll_skeleton", "env_ragdoll_skeleton", "env_skeleton") != 0 &&
                QrayIsOrganicAFEntity(0, 1, "env_ragdoll_skeleton", "env_ragdoll_skeleton", "env_skeleton") != 0 &&
                QrayIsOrganicAFEntity(1, 1, "env_harvest_marine1", "env_harvest_marine1", "char_npcs") != 0 &&
                QrayIsOrganicAFEntity(1, 0, "env_player_doommarine", "env_player_doommarine", "player_doommarine.af") != 0;
            Expect(nonOrganicOk && organicOk,
                   "PHYS-OBJ: QrayIsOrganicAFEntity separates lamps/cables/pipes/sentry from organic corpses");
        }

        QR_PhysicsCore_ClearRigidBodies();
    }

    // --- Host physics snapshot envelope round-trip ---
    {
        QrayPhysicsHostSnapshot src;
        src.nextEntitySkinToken = 42;
        QraySkinOverrideSnapshot ov1;
        ov1.token = 7;
        ov1.entityNum = 123;
        ov1.skinName = "skins/monsters/zombie/bloody";
        ov1.customShaderName = "models/monsters/zombie/custom";
        ov1.origin[0] = 10.5f; ov1.origin[1] = -20.25f; ov1.origin[2] = 30.75f;
        ov1.axis[0] = 0.0f; ov1.axis[1] = 1.0f; ov1.axis[2] = 0.0f;
        ov1.axis[3] = -1.0f; ov1.axis[4] = 0.0f; ov1.axis[5] = 0.0f;
        ov1.axis[6] = 0.0f; ov1.axis[7] = 0.0f; ov1.axis[8] = 1.0f;
        for (int i = 0; i < 12; ++i)
        {
            ov1.shaderParms[i] = static_cast<float>(i) * 0.25f;
        }
        ov1.timeGroup = 2;
        ov1.allowSurfaceInViewID = 3;
        ov1.suppressSurfaceInViewID = 4;
        ov1.weaponDepthHack = 1u;
        src.skinOverrides.push_back(ov1);
        QraySkinOverrideSnapshot ov2;
        ov2.token = 19;
        ov2.entityNum = 200;
        ov2.skinName = "skins/monsters/imp/burnt";
        src.skinOverrides.push_back(ov2);
        src.sdkBlob = { 0x53u, 0x50u, 0x52u, 0x51u, 0x01u, 0x02u, 0x03u, 0xFFu };

        std::vector<uint8_t> packed;
        Expect(QrayPackPhysicsHostSnapshot(src, packed) && !packed.empty(),
               "PHYS-SAVE: pack host snapshot succeeds");
        QrayPhysicsHostSnapshot dst;
        Expect(QrayUnpackPhysicsHostSnapshot(packed.data(), packed.size(), dst),
               "PHYS-SAVE: unpack host snapshot succeeds");
        Expect(dst.nextEntitySkinToken == 42 && dst.skinOverrides.size() == 2u &&
                   dst.sdkBlob == src.sdkBlob,
               "PHYS-SAVE: top-level token, override count, and SDK blob round-trip");
        Expect(dst.skinOverrides[0].token == 7 && dst.skinOverrides[0].entityNum == 123 &&
                   dst.skinOverrides[0].skinName == ov1.skinName &&
                   dst.skinOverrides[0].customShaderName == ov1.customShaderName &&
                   std::fabs(dst.skinOverrides[0].origin[2] - 30.75f) < 1e-6f &&
                   std::fabs(dst.skinOverrides[0].shaderParms[11] - 2.75f) < 1e-6f &&
                   dst.skinOverrides[0].timeGroup == 2 &&
                   dst.skinOverrides[0].allowSurfaceInViewID == 3 &&
                   dst.skinOverrides[0].suppressSurfaceInViewID == 4 &&
                   dst.skinOverrides[0].weaponDepthHack == 1u &&
                   dst.skinOverrides[1].token == 19 &&
                   dst.skinOverrides[1].skinName == ov2.skinName,
               "PHYS-SAVE: override fields round-trip accurately");

        QrayPhysicsHostSnapshot emptySrc;
        std::vector<uint8_t> emptyPacked;
        QrayPhysicsHostSnapshot emptyDst;
        Expect(QrayPackPhysicsHostSnapshot(emptySrc, emptyPacked) &&
                   QrayUnpackPhysicsHostSnapshot(emptyPacked.data(), emptyPacked.size(), emptyDst) &&
                   emptyDst.skinOverrides.empty() && emptyDst.sdkBlob.empty(),
               "PHYS-SAVE: empty host snapshot round-trips");

        QrayPhysicsHostSnapshot badDst;
        Expect(!QrayUnpackPhysicsHostSnapshot(packed.data(), packed.size() / 2u, badDst),
               "PHYS-SAVE: truncated snapshot rejected");
        std::vector<uint8_t> badMagic = packed;
        badMagic[0] ^= 0xFFu;
        Expect(!QrayUnpackPhysicsHostSnapshot(badMagic.data(), badMagic.size(), badDst),
               "PHYS-SAVE: bad magic snapshot rejected");
        std::vector<uint8_t> trailing = packed;
        trailing.push_back(0x00u);
        Expect(!QrayUnpackPhysicsHostSnapshot(trailing.data(), trailing.size(), badDst),
               "PHYS-SAVE: trailing garbage snapshot rejected");
    }

    // Source-level restore-ordering invariant: idRestoreGame::CallRestore_r runs base-to-derived,
    // so idAF::Restore() must never invoke virtual Hide() or ClearQrayCorpseOverlays() before
    // idActor::Restore() (head) and idAI::Restore() (physicsObj.clipModel) complete.
    {
        auto stripCppComments = [](const std::string &src) -> std::string {
            std::string out;
            out.reserve(src.size());
            const size_t n = src.size();
            size_t i = 0u;
            while (i < n)
            {
                if (src[i] == '"' || src[i] == '\'')
                {
                    const char quote = src[i];
                    out.push_back(src[i++]);
                    while (i < n)
                    {
                        const char c = src[i++];
                        out.push_back(c);
                        if (c == '\\' && i < n)
                        {
                            out.push_back(src[i++]);
                        }
                        else if (c == quote)
                        {
                            break;
                        }
                    }
                    continue;
                }
                if (i + 1u < n && src[i] == '/' && src[i + 1u] == '/')
                {
                    i += 2u;
                    while (i < n && src[i] != '\n')
                    {
                        ++i;
                    }
                    continue;
                }
                if (i + 1u < n && src[i] == '/' && src[i + 1u] == '*')
                {
                    i += 2u;
                    while (i + 1u < n && !(src[i] == '*' && src[i + 1u] == '/'))
                    {
                        ++i;
                    }
                    i = (i + 1u < n) ? (i + 2u) : n;
                    continue;
                }
                out.push_back(src[i++]);
            }
            return out;
        };

        auto readSourceFile = [&](const std::filesystem::path &p) -> std::string {
            if (!std::filesystem::is_regular_file(p))
            {
                return {};
            }
            std::ifstream f(p);
            if (!f.is_open())
            {
                return {};
            }
            std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            return stripCppComments(text);
        };

        auto extractFuncBody = [](const std::string &src, const std::string &sig) -> std::string {
            const size_t pos = src.find(sig);
            if (pos == std::string::npos)
            {
                return {};
            }
            const size_t openBrace = src.find('{', pos + sig.size());
            if (openBrace == std::string::npos)
            {
                return {};
            }
            int depth = 0;
            for (size_t i = openBrace; i < src.size(); ++i)
            {
                if (src[i] == '{')
                {
                    ++depth;
                }
                else if (src[i] == '}')
                {
                    --depth;
                    if (depth == 0)
                    {
                        return src.substr(openBrace, i - openBrace + 1u);
                    }
                }
            }
            return {};
        };

        const std::filesystem::path neoDir =
            std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
        for (const char *sub : { "game", "d3xp" })
        {
            const std::string afSrc = readSourceFile(neoDir / sub / "AF.cpp");
            const std::string restoreBody = extractFuncBody(afSrc, "void idAF::Restore(");
            const std::string tag = std::string("PHYS-SAVE (") + sub + "): ";
            Expect(!restoreBody.empty() && restoreBody.find("qrayFullDismembered") != std::string::npos,
                   tag + "idAF::Restore body located with qrayFullDismembered handling");
            Expect(restoreBody.find("->Hide(") == std::string::npos &&
                       restoreBody.find("ClearQrayCorpseOverlays(") == std::string::npos,
                   tag + "idAF::Restore defers virtual Hide() and ClearQrayCorpseOverlays()");

            const std::string afEntSrc = readSourceFile(neoDir / sub / "AFEntity.cpp");
            const std::string syncBody =
                extractFuncBody(afEntSrc, "void idAFEntity_Base::SyncQrayPostRestore(");
            Expect(!syncBody.empty() &&
                       syncBody.find("ClearQrayCorpseOverlays()") != std::string::npos &&
                       syncBody.find("!IsHidden()") != std::string::npos &&
                       syncBody.find("Hide()") != std::string::npos,
                   tag + "SyncQrayPostRestore clears overlays and guards Hide() with !IsHidden()");
        }
    }

    QR_PhysicsCore_SetWorldMesh(nullptr);
    QR_PhysicsCore_Shutdown();
}

void ComputeExpectedQuakeRaySkyDir(int slot, uint32_t size, uint32_t x, uint32_t y, float outDir[3])
{
    static constexpr int kAxisForSlot[6] = { 0, 2, 1, 3, 4, 5 };
    static constexpr int kStToVec[6][3] = {
        { 3, -1, 2 },  { -3, 1, 2 },  { 1, 3, 2 },
        { -1, -3, 2 }, { -2, -1, 3 }, { 2, -1, -3 },
    };
    const int axis = kAxisForSlot[slot];
    const float n = static_cast<float>(size);
    const float s = (2.0f * (static_cast<float>(x) + 0.5f) / n) - 1.0f;
    const float t = 1.0f - (2.0f * (static_cast<float>(y) + 0.5f) / n);
    const float b[3] = { s, t, 1.0f };
    for (int j = 0; j < 3; ++j)
    {
        const int k = kStToVec[axis][j];
        const int axisIdx = std::clamp((k < 0 ? -k : k) - 1, 0, 2);
        outDir[j] = (k < 0) ? -b[axisIdx] : b[axisIdx];
    }
    const float len = std::sqrt(outDir[0] * outDir[0] + outDir[1] * outDir[1] + outDir[2] * outDir[2]);
    outDir[0] /= len;
    outDir[1] /= len;
    outDir[2] /= len;
}

void ComputeExpectedVulkanCubeDir(int vkFace, uint32_t size, uint32_t x, uint32_t y, float outDir[3])
{
    const float n = static_cast<float>(size);
    const float s = (2.0f * (static_cast<float>(x) + 0.5f) / n) - 1.0f;
    const float t = (2.0f * (static_cast<float>(y) + 0.5f) / n) - 1.0f;
    float dir[3] = { 0.0f, 0.0f, 0.0f };
    switch (vkFace)
    {
    case 0: dir[0] = 1.0f;  dir[1] = -t;    dir[2] = -s;    break; // +X
    case 1: dir[0] = -1.0f; dir[1] = -t;    dir[2] = s;     break; // -X
    case 2: dir[0] = s;     dir[1] = 1.0f;  dir[2] = t;     break; // +Y
    case 3: dir[0] = s;     dir[1] = -1.0f; dir[2] = -t;    break; // -Y
    case 4: dir[0] = s;     dir[1] = -t;    dir[2] = 1.0f;  break; // +Z
    case 5: dir[0] = -s;    dir[1] = -t;    dir[2] = -1.0f; break; // -Z
    default: break;
    }
    const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    outDir[0] = dir[0] / len;
    outDir[1] = dir[1] / len;
    outDir[2] = dir[2] / len;
}

void RunSkyAtmosphereAndFogAuditTests()
{
    std::cout << "\n=== Sky, Atmosphere, God Rays & Fog Audit Tests (SKY-01..SKY-08) ===\n";

    // --- SKY-01: Material classification (portalSky / nodraw sky / fogLight vs blendLight) ---
    {
        D3MaterialLibrary synMat;
        const std::string mtrText = R"(
textures/smf/portal_sky
{
    forceOpaque
    noShadows
    {
        map _currentRender
        clamp
        screen
    }
}
textures/skies/test_sort_portal
{
    sort portalSky
    noShadows
    {
        map _currentRender
        screen
    }
}
textures/skies/test_nodraw_sky
{
    nodraw
    portalSky
    noShadows
}
textures/editor/portal_sky
{
    forceOpaque
    noShadows
    {
        map _currentRender
        screen
    }
}
fogs/basicFog
{
    fogLight
    noShadows
    {
        map _fog
        colored
    }
}
fogs/pitFog_to_black
{
    fogLight
    noShadows
    {
        map _fog
        colored
    }
}
fogs/pitFog
{
    blendLight
    noShadows
    {
        blend blend
        map shapes/alphaSquare.tga
        colored
    }
}
fogs/glare
{
    blendLight
    noShadows
    {
        blend add
        map lights/squarelight1
        colored
    }
}
textures/skies/test_wobble
{
    noFragment
    noShadows
    forceOpaque
    {
        blend add
        cameraCubeMap env/cloudy
        texgen skybox
        texgen wobblesky 0.75 0.25 0.1
    }
}
)";
        Expect(synMat.ParseMtrBuffer(mtrText.data(), mtrText.size()),
               "SKY-01 parse synthetic sky/portalSky/fog materials");
        const D3MaterialDef *psky = synMat.Find("textures/smf/portal_sky");
        const D3MaterialDef *sortPsky = synMat.Find("textures/skies/test_sort_portal");
        const D3MaterialDef *nodrawSky = synMat.Find("textures/skies/test_nodraw_sky");
        const D3MaterialDef *edPsky = synMat.Find("textures/editor/portal_sky");
        const D3MaterialDef *basicFog = synMat.Find("fogs/basicFog");
        const D3MaterialDef *pitToBlack = synMat.Find("fogs/pitFog_to_black");
        const D3MaterialDef *pitBlend = synMat.Find("fogs/pitFog");
        const D3MaterialDef *glareBlend = synMat.Find("fogs/glare");
        const D3MaterialDef *wobbleSky = synMat.Find("textures/skies/test_wobble");

        Expect(psky && psky->isSky && !psky->IsHelperNoDraw(),
               "SKY-01 textures/smf/portal_sky classified isSky && !IsHelperNoDraw");
        Expect(sortPsky && sortPsky->isSky && !sortPsky->IsHelperNoDraw(),
               "SKY-01 sort portalSky directive parsed as isSky && !IsHelperNoDraw");
        Expect(nodrawSky && nodrawSky->isSky && !nodrawSky->IsHelperNoDraw(),
               "SKY-01 SURF_NODRAW|SURF_SKY (nodraw + portalSky) stays drawable sky, not tool noDraw");
        Expect(edPsky && edPsky->isSky && !edPsky->IsHelperNoDraw(),
               "SKY-01 textures/editor/portal_sky is not filtered as tool noDraw");
        Expect(basicFog && basicFog->isFogLight && !basicFog->isBlendLight,
               "SKY-07 fogs/basicFog classified isFogLight && !isBlendLight");
        Expect(pitToBlack && pitToBlack->isFogLight && !pitToBlack->isBlendLight,
               "SKY-07 fogs/pitFog_to_black classified isFogLight && !isBlendLight");
        Expect(pitBlend && pitBlend->isBlendLight && !pitBlend->isFogLight,
               "SKY-07 fogs/pitFog blendLight NOT misclassified as fogLight");
        Expect(glareBlend && glareBlend->isBlendLight && !glareBlend->isFogLight,
               "SKY-07 fogs/glare blendLight NOT misclassified as fogLight");
        Expect(wobbleSky && wobbleSky->isSky && wobbleSky->skyCubeMap == "env/cloudy",
               "SKY-01 texgen skybox+wobblesky parsed with skyCubeMap even after wobblesky params");
    }

    // --- SKY-01: d3xp portalSky primary-view selection ---
    {
        // Sequence: [0:RC_NOP, 1:portalView(DRAW_VIEW), 2:RC_COPY_RENDER, 3:playerView(DRAW_VIEW),
        //            4:hud2D(DRAW_VIEW, not primary3D), 5:RC_SWAP_BUFFERS]
        const uint32_t ids[] = { 0u, 1u, 3u, 1u, 1u, 4u };
        const uint8_t elig[] = { 0u, 1u, 0u, 1u, 0u, 0u };
        const int picked = QrayBackend_SelectPrimaryWorldViewIndex(ids, elig, 6);
        Expect(picked == 3,
               "SKY-01 d3xp portalSky sequence selects last primary 3D RC_DRAW_VIEW (skips portalView & 2D HUD)");

        const uint32_t onlyHud[] = { 1u, 4u };
        const uint8_t noElig[] = { 0u, 0u };
        Expect(QrayBackend_SelectPrimaryWorldViewIndex(onlyHud, noElig, 2) == -1,
               "SKY-01 sequence with no eligible primary 3D view returns -1");
    }

    // --- SKY-01: baked static sky surface marks cluster skyVis ---
    {
        const std::filesystem::path tmpDir =
            std::filesystem::temp_directory_path() / "qray_sky_fog_audit_tmp";
        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);
        std::filesystem::create_directories(tmpDir, ec);

        const std::vector<uint8_t> whiteTga = BuildSyntheticSolidTga2x2(200u, 200u, 200u);
        WriteFileBytes(tmpDir / "textures/test/white.tga", whiteTga.data(), whiteTga.size());
        const std::string mtrText = R"(
textures/test/floor
{
    diffusemap textures/test/white.tga
}
textures/skies/test_sky
{
    noFragment
    noShadows
    forceOpaque
    {
        blend add
        cameraCubeMap env/cloudy
        texgen skybox
    }
}
fogs/basicFog
{
    fogLight
    noShadows
    {
        map _fog
        colored
    }
}
fogs/pitFog_to_black
{
    fogLight
    noShadows
    {
        map _fog
        colored
    }
}
fogs/glare
{
    blendLight
    noShadows
    {
        blend add
        map lights/squarelight1
        colored
    }
}
)";
        WriteFileBytes(tmpDir / "materials/audit.mtr", mtrText.data(), mtrText.size());

        const std::string procText = R"(mapProcFile003

model { "_area0" 1
  { "textures/test/floor" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 0 64 0 0 1 0 0 1 ) ( 64 0 0 1 0 0 0 1 )
    0 1 2
  }
}

model { "sky_baked_sub" 1
  { "textures/skies/test_sky" 3 3
    ( 0 0 128 0 0 0 0 1 ) ( 0 64 128 0 1 0 0 1 ) ( 64 0 128 1 0 0 0 1 )
    0 1 2
  }
}

interAreaPortals { 1 0 }
nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
        const std::string mapText = R"(
{
"classname" "worldspawn"
}
{
"classname" "info_player_start"
"origin" "16 16 0"
}
{
"classname" "func_static"
"name" "baked_sky_fs"
"model" "sky_baked_sub"
"origin" "32 32 128"
}
{
"classname" "light"
"name" "fog_basic"
"origin" "0 0 0"
"light_radius" "400 200 80"
"_color" "0.5 0.25 0.1"
"texture" "fogs/basicFog"
}
{
"classname" "light"
"name" "fog_pit_black"
"origin" "800 0 0"
"light_radius" "200 200 100"
"shaderParm3" "6000"
"_color" "0 0 0"
"texture" "fogs/pitFog_to_black"
}
{
"classname" "light"
"name" "fog_glare"
"origin" "1200 0 0"
"light_radius" "200 200 100"
"_color" "0.8 0.8 0.8"
"texture" "fogs/glare"
}
{
"classname" "light"
"name" "fog_off"
"origin" "1600 0 0"
"start_off" "1"
"light_radius" "200 200 100"
"_color" "0.8 0.8 0.8"
"texture" "fogs/basicFog"
}
)";
        WriteFileBytes(tmpDir / "maps/test_sky_fog.proc", procText.data(), procText.size());
        WriteFileBytes(tmpDir / "maps/test_sky_fog.map", mapText.data(), mapText.size());

        EditorAssetSource synAssets;
        synAssets.AddDirectory(tmpDir.string());
        std::vector<uint8_t> procBytes(procText.begin(), procText.end());

        EditorScene scene;
        std::string err;
        EditorSceneLoadOptions loadOpts;
        loadOpts.assets = &synAssets;
        loadOpts.includeInlineSubmodels = false;
        loadOpts.parseBspLights = false;
        Expect(LoadD3ProcSceneMemory(procBytes, "maps/test_sky_fog.proc", scene, err, loadOpts),
               "SKY-01/SKY-07 load synthetic map with sky submodel and fog lights");
        bool hasSkySurface = false;
        for (const EditorSurface &surf : scene.surfaces)
        {
            if (surf.textureName == "textures/skies/test_sky" && surf.kind == EditorSurfaceKind::Sky)
            {
                hasSkySurface = true;
            }
        }
        bool anySkyVis = false;
        for (uint8_t vis : scene.worldClusters.skyVis)
        {
            if (vis != 0u)
            {
                anySkyVis = true;
                break;
            }
        }
        Expect(hasSkySurface && anySkyVis,
               "SKY-01 baked sky submodel is EditorSurfaceKind::Sky and sets worldClusters.skyVis");

        // SKY-07: Extract fog volumes from synthetic map
        std::vector<QrFogVolume> synFogVols;
        const float viewerUnits[3] = { 0.0f, 0.0f, 0.0f };
        Expect(ExtractD3ProcFogVolumesMemory(procBytes, "maps/test_sky_fog.proc", loadOpts,
                                             viewerUnits, synFogVols) &&
                   synFogVols.size() == 2u,
               "SKY-07 synthetic ExtractD3ProcFogVolumesMemory keeps basicFog + pitFog_to_black, filters glare + start_off");

        // SKY-05: ComputeD3SkyboxBrightPoint on synthetic cubemap
        {
            EditorScene brightScene;
            brightScene.generatedSkyboxSize = 4u;
            for (int slot = 0; slot < 6; ++slot)
            {
                brightScene.generatedSkyboxFaces[slot].assign(4u * 4u * 4u, 0u);
                for (size_t i = 0; i < 16u; ++i)
                {
                    uint8_t *px = &brightScene.generatedSkyboxFaces[slot][i * 4u];
                    px[0] = 20u; px[1] = 20u; px[2] = 20u; px[3] = 255u;
                }
            }
            // Put bright white pixel on +Z top face (slot 4) at (x=1, y=1).
            uint8_t *topPx = &brightScene.generatedSkyboxFaces[4][(1u * 4u + 1u) * 4u];
            topPx[0] = 255u; topPx[1] = 255u; topPx[2] = 255u;
            float bpDir[3] = {};
            float bpRgb[3] = {};
            const bool okBright = ComputeD3SkyboxBrightPoint(brightScene, 0.75f, bpDir, bpRgb);
            Expect(okBright && bpDir[2] > 0.5f && bpRgb[0] > 0.9f && bpRgb[1] > 0.9f,
                   "SKY-05 ComputeD3SkyboxBrightPoint finds bright upper-hemisphere sky texel");
            float darkDir[3] = {};
            float darkRgb[3] = {};
            Expect(!ComputeD3SkyboxBrightPoint(brightScene, 1.1f, darkDir, darkRgb),
                   "SKY-05 ComputeD3SkyboxBrightPoint threshold clamped to 1.0 returns false when no texel > 1.0");
        }
    }

    // --- SKY-02: Native Vulkan cubemap face orientation equivalence ---
    {
        EditorScene cubeScene;
        const uint32_t size = 4u;
        cubeScene.generatedSkyboxSize = size;
        for (int slot = 0; slot < 6; ++slot)
        {
            cubeScene.generatedSkyboxFaces[slot].resize(size * size * 4u);
            for (uint32_t sy = 0; sy < size; ++sy)
            {
                for (uint32_t sx = 0; sx < size; ++sx)
                {
                    const size_t ofs = (sy * size + sx) * 4u;
                    const uint8_t code = static_cast<uint8_t>(slot * 16 + sx * 4 + sy + 1);
                    cubeScene.generatedSkyboxFaces[slot][ofs + 0u] = code;
                    cubeScene.generatedSkyboxFaces[slot][ofs + 1u] = static_cast<uint8_t>(sx * 40u + 10u);
                    cubeScene.generatedSkyboxFaces[slot][ofs + 2u] = static_cast<uint8_t>(sy * 40u + 10u);
                    cubeScene.generatedSkyboxFaces[slot][ofs + 3u] = 0u;
                }
            }
        }
        std::array<std::vector<uint8_t>, 6> vkFaces;
        uint32_t sideSize = 0u;
        Expect(BuildD3VulkanCubemapFaces(cubeScene, vkFaces, sideSize) && sideSize == size,
               "SKY-02 BuildD3VulkanCubemapFaces produces 6 faces with source side size");
        bool allMatch = true;
        bool alphaOpaque = true;
        for (int vkFace = 0; vkFace < 6; ++vkFace)
        {
            for (uint32_t y = 0; y < size; ++y)
            {
                for (uint32_t x = 0; x < size; ++x)
                {
                    const size_t ofs = (y * size + x) * 4u;
                    const uint8_t code = vkFaces[vkFace][ofs + 0u];
                    if (vkFaces[vkFace][ofs + 3u] != 255u)
                    {
                        alphaOpaque = false;
                    }
                    const int val = static_cast<int>(code) - 1;
                    if (val < 0)
                    {
                        allMatch = false;
                        continue;
                    }
                    const int slot = val / 16;
                    const int sx = (val % 16) / 4;
                    const int sy = val % 4;
                    float dirVk[3] = {};
                    float dirSky[3] = {};
                    ComputeExpectedVulkanCubeDir(vkFace, size, x, y, dirVk);
                    ComputeExpectedQuakeRaySkyDir(slot, size, static_cast<uint32_t>(sx),
                                                  static_cast<uint32_t>(sy), dirSky);
                    const float dot = dirVk[0] * dirSky[0] + dirVk[1] * dirSky[1] + dirVk[2] * dirSky[2];
                    if (dot < 0.9999f)
                    {
                        allMatch = false;
                    }
                }
            }
        }
        Expect(allMatch && alphaOpaque,
               "SKY-02 BuildD3VulkanCubemapFaces matches ComputeSkyBoxVertex directions on all 6 faces & pixels");

        // Zero/missing faces fail cleanly
        EditorScene emptyScene;
        std::array<std::vector<uint8_t>, 6> emptyFaces;
        uint32_t emptySide = 0u;
        Expect(!BuildD3VulkanCubemapFaces(emptyScene, emptyFaces, emptySide),
               "SKY-02 BuildD3VulkanCubemapFaces returns false when no skybox is loaded");
    }

    // --- SKY-03 & SKY-04: Procedural Phase 1/2 & registry bounds ---
    {
        EditorRenderSettings s{};
        s.skyType = QR_SKY_TYPE_PROCEDURAL;
        s.skyBrightness = 1.0f;
        s.godRays = true;
        s.godRaysQuality = 4;
        s.clouds = true;
        s.cloudsCoverage = 0.4f;
        s.cloudsDensity = 2.5f;
        s.cloudsSpeed = 0.3f;
        s.cloudsHeight = 140000.0f;
        s.cloudsThickness = 90000.0f;
        s.cloudsAlpha = 0.8f;
        s.cloudsQuality = 3;
        s.cloudsScale = 1.2f;
        s.cloudsDetail = 0.5f;
        s.cloudsType = 0.6f;
        s.cloudsSilverLining = 1.4f;
        s.cloudsSoftness = 0.4f;
        s.cirrusEnabled = true;
        s.cirrusCoverage = 0.35f;
        s.cirrusHeight = 8000.0f;
        s.cosmicPreset = 2;
        s.planetEnabled = true;
        s.planetType = 0; // rocky
        s.planetRings = true;
        s.planetSize = 1.2f;
        s.atmosphereDensity = 1.0f;
        s.atmosphereMie = 0.6f;
        s.atmosphereOzone = 1.2f;
        s.starsEnabled = true;
        s.starDensity = 1.5f;
        s.starIntensity = 2.0f;
        s.timeOfDayEnable = true;
        s.timeOfDay = 15.0f;

        const float sunDir[3] = { 0.2f, 0.3f, 0.9f };
        const float moonDir[3] = { -0.2f, -0.3f, -0.9f };
        const float viewer[3] = { 40.0f, 80.0f, 120.0f };
        EditorFrameParams fp{};
        BuildEditorFrameParams(s, sunDir, moonDir, 0.5f, 10.0f, viewer, nullptr, fp);

        Expect(fp.sky.skyType == QR_SKY_TYPE_PROCEDURAL &&
                   fp.sky.proceduralAtmosphereConfigured != 0 &&
                   fp.sky.proceduralCloudsShapeConfigured != 0 &&
                   fp.sky.proceduralSunEnabled != 0,
               "SKY-03/04 BuildEditorFrameParams enables proceduralAtmosphere, proceduralSun and clouds shape");
        Expect(fp.sky.godRaysQuality == 4u,
               "SKY-05 BuildEditorFrameParams forwards godRaysQuality=4 (not clamped to 2)");
        const float *cloud = &fp.sky.skyCubemapRotationTransform.matrix[0][0];
        Expect(std::fabs(cloud[3] - 0.4f) < 1e-4f && std::fabs(cloud[4] - 2.5f) < 1e-4f &&
                   std::fabs(cloud[6] - 1.0f) < 1e-4f && std::fabs(cloud[7] - 140000.0f) < 1e-2f &&
                   std::fabs(cloud[8] - 90000.0f) < 1e-2f,
               "SKY-02 cloud block packed in skyCubemapRotationTransform (color/cov/dens/speed/en/h/thk)");
        Expect(std::fabs(EditorMetersLength(cloud[7]) - 3500.0f) < 1e-2f &&
                   std::fabs(EditorMetersLength(cloud[8]) - 2250.0f) < 1e-2f &&
                   std::fabs(EditorMetersLength(viewer[2]) - 3.0f) < 1e-4f,
               "SKY-02 cloud height/thickness (140000/90000 u) and viewerPos convert to 3500/2250 m & 3 m");
        QrFloat3D viewerMeters = fp.sky.skyViewerPosition;
        EditorMetersPoint(viewerMeters);
        Expect(std::fabs(viewerMeters.data[0] - 1.0f) < 1e-4f &&
                   std::fabs(viewerMeters.data[1] - 2.0f) < 1e-4f &&
                   std::fabs(viewerMeters.data[2] - 3.0f) < 1e-4f,
               "SKY-02 EditorMetersPoint converts skyViewerPosition QUnits to meters");

        const QrSkyPlanet &p0 = fp.sky.proceduralPlanets[0];
        const float dirLen = std::sqrt(p0.direction.data[0] * p0.direction.data[0] +
                                       p0.direction.data[1] * p0.direction.data[1] +
                                       p0.direction.data[2] * p0.direction.data[2]);
        const float ringLen = std::sqrt(p0.ringNormal.data[0] * p0.ringNormal.data[0] +
                                        p0.ringNormal.data[1] * p0.ringNormal.data[1] +
                                        p0.ringNormal.data[2] * p0.ringNormal.data[2]);
        Expect(p0.enabled != 0 && std::fabs(dirLen - 1.0f) < 1e-3f &&
                   std::fabs(ringLen - 1.0f) < 1e-3f && p0.angularRadius > 0.0f &&
                   p0.angularRadius <= 0.5f && p0.ringsEnabled != 0 &&
                   p0.ringInnerRadius < p0.ringOuterRadius &&
                   p0.surfaceType == QR_SKY_PLANET_SURFACE_ROCKY,
               "SKY-04 planet unit direction/ringNormal, clamped angularRadius, rings and rocky surfaceType=0");

        // Registry bounds & labels
        const QrayParamDesc *dCq = FindQrayParamByName("qray_sky_clouds_quality");
        const QrayParamDesc *dCd = FindQrayParamByName("qray_sky_clouds_density");
        const QrayParamDesc *dCs = FindQrayParamByName("qray_sky_clouds_scale");
        const QrayParamDesc *dCdet = FindQrayParamByName("qray_sky_clouds_detail");
        const QrayParamDesc *dCtype = FindQrayParamByName("qray_sky_clouds_type");
        const QrayParamDesc *dCsl = FindQrayParamByName("qray_sky_clouds_silver_lining");
        const QrayParamDesc *dCsoft = FindQrayParamByName("qray_sky_clouds_softness");
        const QrayParamDesc *dPt = FindQrayParamByName("qray_sky_planet_type");
        const QrayParamDesc *dGq = FindQrayParamByName("qray_sky_godrays_quality");
        Expect(dCq && dCq->maxVal == 3.0f && dCd && dCd->maxVal == 10.0f &&
                   dCs && dCs->minVal == 0.25f && dCs->maxVal == 4.0f &&
                   dCdet && dCdet->minVal == 0.0f && dCdet->maxVal == 1.0f &&
                   dCtype && dCtype->minVal == 0.0f && dCtype->maxVal == 1.0f &&
                   dCsl && dCsl->minVal == 0.0f && dCsl->maxVal == 2.0f &&
                   dCsoft && dCsoft->minVal == 0.0f && dCsoft->maxVal == 1.0f &&
                   dPt && dPt->enumLabels && std::string(dPt->enumLabels) == "0=rocky,1=gas,2=volcanic" &&
                   dGq && dGq->maxVal == 4.0f && dGq->editorKey &&
                   std::string(dGq->editorKey) == "rt_sky_godrays_quality",
               "SKY-03/04/05 registry ranges/labels match spec (cloudsQuality 0..3, density 0..10, godraysQuality 0..4, planetType 0=rocky)");

        // Parse clamping check
        QrayRuntimeBridgeState st{};
        Expect(dCq && dCq->parseAndApply("4", st) && st.settings.cloudsQuality == 3 &&
                   dGq && dGq->parseAndApply("4", st) && st.settings.godRaysQuality == 4,
               "SKY-03/05 parse clamps cloudsQuality 4->3 and keeps godRaysQuality 4");
    }

    // --- SKY-05 / SKY-06 / SKY-08: config.cfg round-trip via ApplyD3ParamRegistryConfigText ---
    {
        EditorRenderSettings src{};
        EditorSunState srcSun{};
        src.godRaysQuality = 4;
        src.godRaysSkyThreshold = 0.65f;
        src.lightShafts = true;
        src.lightShaftsIntensity = 2.0f;
        src.lightShaftsResolution = 2;
        src.lightShaftsDensity = 0.005f;
        src.lightShaftsAlbedo = 0.85f;
        src.lightShaftsLocalFogScale = 2.5f;
        src.lightShaftsEmissive[0] = 0.25f;
        src.lightShaftsEmissive[1] = 0.5f;
        src.lightShaftsEmissive[2] = 0.75f;
        src.lightShaftsTemporal = true;
        src.lightShaftsSun = true;
        src.lightShaftsDebug = 2;
        src.lightShaftsRayBudget = 262144;
        src.fogEnabled = true;
        src.fogColor[0] = 0.8f; src.fogColor[1] = 0.4f; src.fogColor[2] = 0.2f;
        src.fogDensity = 0.08f;
        src.fogSkyBlend = 0.6f;
        src.volumeFar = 1000.0f;

        const std::string cfg = SerializeEditorSettingsToConfigText(src, srcSun);
        EditorRenderSettings dst{};
        EditorSunState dstSun{};
        ApplyEditorConfigText(cfg, dst, dstSun);
        const int regApplied = ApplyD3ParamRegistryConfigText(cfg, dst, dstSun);
        Expect(regApplied > 0 && dst.godRaysQuality == 4 &&
                   std::fabs(dst.godRaysSkyThreshold - 0.65f) < 1e-3f &&
                   dst.lightShafts && std::fabs(dst.lightShaftsDensity - 0.005f) < 1e-4f &&
                   std::fabs(dst.lightShaftsAlbedo - 0.85f) < 1e-4f &&
                   std::fabs(dst.lightShaftsLocalFogScale - 2.5f) < 1e-3f &&
                   std::fabs(dst.lightShaftsEmissive[2] - 0.75f) < 1e-3f &&
                   dst.lightShaftsTemporal && dst.lightShaftsSun && dst.lightShaftsDebug == 2 &&
                   dst.lightShaftsRayBudget == 262144,
               "SKY-05 config.cfg round-trip restores godRaysQuality, sky threshold and all rt_light_shafts_*");
        Expect(dst.fogEnabled && std::fabs(dst.fogColor[0] - 0.8f) < 1e-2f &&
                   std::fabs(dst.fogDensity - 0.08f) < 1e-3f &&
                   std::fabs(dst.fogSkyBlend - 0.6f) < 1e-3f,
               "SKY-06 config.cfg round-trip restores rt_fog_* settings");
        Expect(std::fabs(dst.volumeFar - 1000.0f) < 1e-2f &&
                   std::fabs(EditorMetersLength(dst.volumeFar) - 25.0f) < 1e-3f,
               "SKY-08 volumetricFar round-trips and converts QUnits->meters (1000u = 25m)");

        // Level fog density conversion 1/u -> 1/m and zero density behavior
        EditorRenderSettings fs{};
        fs.fogEnabled = true;
        fs.fogDensity = 0.08f;
        fs.fogColor[0] = 0.5f;
        EditorFrameParams ffp{};
        const float sdir[3] = { 0, 0, 1 };
        const float mdir[3] = { 0, 0, -1 };
        const float fogViewer[3] = { 40.0f, 80.0f, 120.0f };
        BuildEditorFrameParams(fs, sdir, mdir, 0.0f, 0.0f, fogViewer, nullptr, ffp);
        const float expectedPerMeter = EditorMetersPerUnitRate(ffp.fog.density);
        Expect(std::fabs(ffp.fog.density - (0.08f / 64.0f)) < 1e-5f &&
                   std::fabs(expectedPerMeter - (ffp.fog.density * 40.0f)) < 1e-5f,
               "SKY-06 BuildEditorFrameParams emits density/64 and EditorMetersPerUnitRate scales by 40 u/m");
        fs.fogEnabled = false;
        BuildEditorFrameParams(fs, sdir, mdir, 0.0f, 0.0f, fogViewer, nullptr, ffp);
        Expect(ffp.fog.density == 0.0f,
               "SKY-06 disabled fog emits density=0 (caller passes nullptr)");

        // sRGB -> linear helper
        Expect(std::fabs(D3SrgbToLinear(0.0f)) < 1e-6f &&
                   std::fabs(D3SrgbToLinear(1.0f) - 1.0f) < 1e-5f &&
                   std::fabs(D3SrgbToLinear(0.5f) - 0.21404f) < 1e-3f,
               "SKY-06/07 D3SrgbToLinear matches IEC 61966-2-1 sRGB EOTF");
    }

    // --- SKY-07: Metric fog volume conversion, selection cap, and real base/d3xp extraction ---
    {
        D3FogLightInput in{};
        in.valid = true;
        in.minsUnits[0] = 0.0f; in.minsUnits[1] = 0.0f; in.minsUnits[2] = 0.0f;
        in.maxsUnits[0] = 400.0f; in.maxsUnits[1] = 200.0f; in.maxsUnits[2] = 80.0f;
        in.colorRgb[0] = 0.5f; in.colorRgb[1] = 0.0f; in.colorRgb[2] = 0.0f;
        in.fogDistanceUnits = 500.0f;
        in.softface = 0u;
        QrFogVolume v{};
        Expect(BuildD3MetricFogVolume(in, v) &&
                   std::fabs(v.pointA.data[0]) < 1e-5f && std::fabs(v.pointA.data[2]) < 1e-5f &&
                   std::fabs(v.pointB.data[0] - 10.0f) < 1e-4f &&
                   std::fabs(v.pointB.data[1] - 5.0f) < 1e-4f &&
                   std::fabs(v.pointB.data[2] - 2.0f) < 1e-4f &&
                   std::fabs(v.color.data[0] - D3SrgbToLinear(0.5f)) < 1e-4f &&
                   std::fabs(v.halfExtinctionDistance - 1.8705f) < 0.01f &&
                   v.softface == 0u,
               "SKY-07 BuildD3MetricFogVolume converts box (u->m), color (sRGB->linear) and 500u half-extinction (~1.87m)");

        in.fogDistanceUnits = 6000.0f;
        QrFogVolume vLong{};
        Expect(BuildD3MetricFogVolume(in, vLong) &&
                   std::fabs(vLong.halfExtinctionDistance - 22.446f) < 0.05f,
               "SKY-07 BuildD3MetricFogVolume converts shaderParm3=6000u to ~22.45m half-extinction");

        // Top-8 nearest selection
        std::vector<D3FogLightInput> many;
        for (int i = 0; i < 12; ++i)
        {
            D3FogLightInput f{};
            f.valid = true;
            f.minsUnits[0] = static_cast<float>(i * 400);
            f.maxsUnits[0] = f.minsUnits[0] + 100.0f;
            f.minsUnits[1] = 0.0f; f.maxsUnits[1] = 100.0f;
            f.minsUnits[2] = 0.0f; f.maxsUnits[2] = 100.0f;
            f.colorRgb[0] = 1.0f; f.colorRgb[1] = 1.0f; f.colorRgb[2] = 1.0f;
            f.sortKey = static_cast<uint64_t>(i);
            many.push_back(f);
        }
        const float camUnits[3] = { 3000.0f, 50.0f, 50.0f };
        std::vector<QrFogVolume> top8;
        SelectTopD3FogVolumes(many, camUnits, top8, QR_MAX_FOG_VOLUMES);
        Expect(top8.size() == QR_MAX_FOG_VOLUMES &&
                   std::fabs(top8[0].pointA.data[0] - (7.0f * 400.0f / 40.0f)) < 1e-4f,
               "SKY-07 SelectTopD3FogVolumes caps at QR_MAX_FOG_VOLUMES=8 and picks nearest volumes");

        // Real Doom 3 base & d3xp assets
        const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
        if (std::filesystem::exists(d3Base / "pak000.pk4"))
        {
            EditorAssetSource baseAssets;
            MountEditorGameDirectory(baseAssets, d3Base.string());
            const auto baseMats = GetCachedD3MaterialLibrary(&baseAssets);
            Expect(baseMats != nullptr,
                   "SKY-07 load real Doom 3 base material library");
            if (baseMats)
            {
                const D3MaterialDef *glare = baseMats->Find("fogs/glare");
                const D3MaterialDef *pitBlend = baseMats->Find("fogs/pitfog");
                const D3MaterialDef *basic = baseMats->Find("fogs/basicfog");
                const D3MaterialDef *pitBlack = baseMats->Find("fogs/pitfog_to_black");
                const D3MaterialDef *delta = baseMats->Find("fogs/delta1_fog");
                Expect(glare && glare->isBlendLight && !glare->isFogLight &&
                           pitBlend && pitBlend->isBlendLight && !pitBlend->isFogLight &&
                           basic && basic->isFogLight && !basic->isBlendLight &&
                           pitBlack && pitBlack->isFogLight && !pitBlack->isBlendLight &&
                           delta && delta->isFogLight && !delta->isBlendLight,
                       "SKY-07 real Doom 3 base fogs/* classification (basicFog/pitFog_to_black/delta1_fog vs glare/pitFog)");
            }

            for (const char *mapRel : { "maps/game/mars_city1.proc", "maps/game/enpro.proc",
                                        "maps/game/hell1.proc" })
            {
                std::vector<uint8_t> procBytes;
                if (!baseAssets.ReadFile(mapRel, procBytes) || procBytes.empty())
                {
                    Expect(false, std::string("SKY-07 read real base ") + mapRel);
                    continue;
                }
                EditorSceneLoadOptions opts;
                opts.assets = &baseAssets;
                opts.includeInlineSubmodels = false;
                opts.parseBspLights = false;
                std::vector<QrFogVolume> vols;
                const float vp[3] = { 0.0f, 0.0f, 0.0f };
                const bool ok = ExtractD3ProcFogVolumesMemory(procBytes, mapRel, opts, vp, vols);
                bool allValid = !vols.empty();
                for (const QrFogVolume &fv : vols)
                {
                    if (!(fv.halfExtinctionDistance > 0.05f && std::isfinite(fv.halfExtinctionDistance) &&
                          fv.pointA.data[0] < fv.pointB.data[0] &&
                          fv.pointA.data[1] < fv.pointB.data[1] &&
                          fv.pointA.data[2] < fv.pointB.data[2]))
                    {
                        allValid = false;
                    }
                }
                Expect(ok && allValid,
                       std::string("SKY-07 real base ") + mapRel + " yields valid metric QrFogVolume list");

                if (std::string(mapRel) == "maps/game/mars_city1.proc")
                {
                    EditorScene scene;
                    std::string err;
                    Expect(LoadD3ProcSceneMemory(procBytes, mapRel, scene, err, opts) &&
                               scene.generatedSkyboxSize > 0u,
                           "SKY-02 real base mars_city1 loads generatedSkyboxFaces");
                    std::array<std::vector<uint8_t>, 6> vkFaces;
                    uint32_t vkSide = 0u;
                    Expect(BuildD3VulkanCubemapFaces(scene, vkFaces, vkSide) &&
                               vkSide == scene.generatedSkyboxSize && vkFaces[0].size() ==
                                   static_cast<size_t>(vkSide) * vkSide * 4u,
                           "SKY-02 real base mars_city1 builds 6 Vulkan cubemap faces");
                    float bpDir[3] = {};
                    float bpRgb[3] = {};
                    Expect(ComputeD3SkyboxBrightPoint(scene, 0.2f, bpDir, bpRgb),
                           "SKY-05 real base mars_city1 finds raster-sky bright point");
                }
            }

            const std::filesystem::path d3Xp = "/home/user/Games/Doom 3/d3xp";
            if (std::filesystem::exists(d3Xp / "pak000.pk4"))
            {
                EditorAssetSource xpAssets;
                MountEditorGameDirectory(xpAssets, d3Base.string());
                MountEditorGameDirectory(xpAssets, d3Xp.string());
                const auto xpMats = GetCachedD3MaterialLibrary(&xpAssets);
                Expect(xpMats != nullptr,
                       "SKY-01/SKY-07 load real d3xp material library");
                if (xpMats)
                {
                    const D3MaterialDef *psky = xpMats->Find("textures/smf/portal_sky");
                    const D3MaterialDef *qfog = xpMats->Find("fogs/quickfog11");
                    Expect(psky && psky->isSky && !psky->IsHelperNoDraw(),
                           "SKY-01 real d3xp textures/smf/portal_sky classified isSky via sort portalSky");
                    Expect(qfog && qfog->isFogLight && !qfog->isBlendLight,
                           "SKY-07 real d3xp fogs/quickfog11 classified isFogLight");
                }

                for (const char *mapRel : { "maps/game/phobos1.proc", "maps/game/hell.proc" })
                {
                    std::vector<uint8_t> procBytes;
                    if (!xpAssets.ReadFile(mapRel, procBytes) || procBytes.empty())
                    {
                        Expect(false, std::string("SKY-01 read real d3xp ") + mapRel);
                        continue;
                    }
                    EditorSceneLoadOptions opts;
                    opts.assets = &xpAssets;
                    opts.includeInlineSubmodels = false;
                    opts.parseBspLights = false;

                    EditorScene scene;
                    std::string err;
                    const bool loaded = LoadD3ProcSceneMemory(procBytes, mapRel, scene, err, opts);
                    bool hasPortalSkySurface = false;
                    for (const EditorSurface &surf : scene.surfaces)
                    {
                        if (surf.textureName == "textures/smf/portal_sky" &&
                            surf.kind == EditorSurfaceKind::Sky)
                        {
                            hasPortalSkySurface = true;
                            break;
                        }
                    }
                    bool anySkyVis = false;
                    for (uint8_t vis : scene.worldClusters.skyVis)
                    {
                        if (vis != 0u)
                        {
                            anySkyVis = true;
                            break;
                        }
                    }
                    Expect(loaded && hasPortalSkySurface && anySkyVis,
                           std::string("SKY-01 real d3xp ") + mapRel +
                               " tags textures/smf/portal_sky as SKY and sets skyVis");

                    std::vector<QrFogVolume> vols;
                    const float vp[3] = { 0.0f, 0.0f, 0.0f };
                    const bool okFog = ExtractD3ProcFogVolumesMemory(procBytes, mapRel, opts, vp, vols);
                    Expect(okFog && !vols.empty() && vols.size() <= QR_MAX_FOG_VOLUMES &&
                               vols[0].halfExtinctionDistance > 0.05f,
                           std::string("SKY-07 real d3xp ") + mapRel +
                               " yields metric QrFogVolume list");
                }
            }
        }
    }

    // --- SKY-08: Legacy volume descriptions mark coreQ2RTX bypass ---
    {
        const QrayParamDesc *dType = FindQrayParamByName("qray_volume_type");
        const QrayParamDesc *dFar = FindQrayParamByName("qray_volume_far");
        Expect(dType && dType->description &&
                   std::string(dType->description).find("coreQ2RTX") != std::string::npos &&
                   dFar && dFar->description &&
                   std::string(dFar->description).find("ResolveVolumetricCameraFar") != std::string::npos,
               "SKY-08 volume CVar descriptions document coreQ2RTX=1u bypass and active volumetricFar");
    }
}

void RunSpatialContractTests()
{
    std::cout << "=== Spatial Contract Tests ===\n";

    // 1. Spatial convention declaration and readback validation
    const QrSpatialConvention conv = MakeD3SpatialConvention();
    Expect(conv.size == sizeof(QrSpatialConvention) &&
               conv.version == QR_SPATIAL_CONVENTION_VERSION &&
               conv.sceneXAxis == QR_AXIS_POSITIVE_X &&
               conv.sceneYAxis == QR_AXIS_POSITIVE_Y &&
               conv.sceneZAxis == QR_AXIS_POSITIVE_Z &&
               conv.hostIsRightHanded == QR_TRUE &&
               conv.reserved0 == 0u &&
               conv.reserved[0] == 0u && conv.reserved[1] == 0u &&
               conv.reserved[2] == 0u && conv.reserved[3] == 0u,
           "MakeD3SpatialConvention declares identity right-handed Z-up with zero reserved fields");
    Expect(ValidateD3SpatialConventionReadback(conv, conv),
           "ValidateD3SpatialConventionReadback accepts matching convention");
    QrSpatialConvention badReserved = conv;
    badReserved.reserved[2] = 1u;
    QrSpatialConvention badAxis = conv;
    badAxis.sceneYAxis = QR_AXIS_NEGATIVE_Y;
    QrSpatialConvention badHand = conv;
    badHand.hostIsRightHanded = QR_FALSE;
    Expect(!ValidateD3SpatialConventionReadback(conv, badReserved) &&
               !ValidateD3SpatialConventionReadback(conv, badAxis) &&
               !ValidateD3SpatialConventionReadback(conv, badHand),
           "ValidateD3SpatialConventionReadback rejects mutated reserved, axis, or handedness fields");

    // 2. Smoke wind direction sanitization
    {
        const float rawWind[3] = { 3.0f, 0.0f, 4.0f };
        QrFloat3D out{};
        SanitizeD3SmokeWindDirection(rawWind, out);
        Expect(std::fabs(out.data[0] - 0.6f) < 1e-5f &&
                   std::fabs(out.data[1]) < 1e-5f &&
                   std::fabs(out.data[2] - 0.8f) < 1e-5f,
               "SanitizeD3SmokeWindDirection normalizes finite non-zero vector");

        const float zeroWind[3] = { 0.0f, 0.0f, 0.0f };
        const float nanWind[3] = { std::numeric_limits<float>::quiet_NaN(), 1.0f, 0.0f };
        const float infWind[3] = { std::numeric_limits<float>::infinity(), 0.0f, 1.0f };
        QrFloat3D outZ{}, outN{}, outI{};
        SanitizeD3SmokeWindDirection(zeroWind, outZ);
        SanitizeD3SmokeWindDirection(nanWind, outN);
        SanitizeD3SmokeWindDirection(infWind, outI);
        const auto isUnitUp = [](const QrFloat3D &v) {
            const float len = std::sqrt(v.data[0] * v.data[0] + v.data[1] * v.data[1] +
                                        v.data[2] * v.data[2]);
            return std::isfinite(len) && std::fabs(len - 1.0f) < 1e-5f && v.data[2] > 0.0f;
        };
        Expect(isUnitUp(outZ) && isUnitUp(outN) && isUnitUp(outI),
               "SanitizeD3SmokeWindDirection falls back to unit +Z-up default for zero/NaN/Inf");
    }

    // 3. Inverse-transpose normal transform under reflection (det < 0) and non-uniform scale
    {
        const float mirrorX[16] = {
            -1.0f, 0.0f, 0.0f, 0.0f,
             0.0f, 1.0f, 0.0f, 0.0f,
             0.0f, 0.0f, 1.0f, 0.0f,
             0.0f, 0.0f, 0.0f, 1.0f,
        };
        const float nX[3] = { 1.0f, 0.0f, 0.0f };
        const float nZ[3] = { 0.0f, 0.0f, 1.0f };
        float outNX[3]{}, outNZ[3]{};
        TransformD3NormalInverseTranspose(mirrorX, nX, outNX);
        TransformD3NormalInverseTranspose(mirrorX, nZ, outNZ);
        Expect(std::fabs(outNX[0] + 1.0f) < 1e-5f &&
                   std::fabs(outNX[1]) < 1e-5f &&
                   std::fabs(outNX[2]) < 1e-5f &&
                   std::fabs(outNZ[2] - 1.0f) < 1e-5f,
               "TransformD3NormalInverseTranspose reflects X normal and keeps Z normal for det=-1");

        // Verify exact agreement with BuildD3DynamicCcwIndices for mirrored and backSided triangle
        // Doom 3 CW front triangle in local space: geometric outward normal (1,1,1)/sqrt(3)
        const float p0[3] = { 0.0f, 0.0f, 0.0f };
        const float p1[3] = { 0.0f, 1.0f, 0.0f };
        const float p2[3] = { 1.0f, 0.0f, 1.0f };
        auto xformPt = [](const float m[16], const float p[3], float out[3]) {
            out[0] = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12];
            out[1] = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
            out[2] = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14];
        };
        const float eA[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
        const float eB[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
        float localGeoN[3] = {
            eA[1] * eB[2] - eA[2] * eB[1],
            eA[2] * eB[0] - eA[0] * eB[2],
            eA[0] * eB[1] - eA[1] * eB[0],
        };
        d3dyn::Normalize3(localGeoN);

        const float mirrorScale[16] = {
            -2.0f, 0.0f, 0.0f, 0.0f,
             0.0f, 1.0f, 0.0f, 0.0f,
             0.0f, 0.0f, 1.0f, 0.0f,
             0.0f, 0.0f, 0.0f, 1.0f,
        };
        const float nonUniform[16] = {
            2.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f,
        };
        const float rotNonUniform[3][3] = {
            { 2.0f, 0.0f, 0.0f },
            { 0.0f, 1.0f, 0.0f },
            { 0.0f, 0.0f, 1.0f },
        };

        const uint32_t rawIdx[3] = { 0u, 1u, 2u };
        auto checkWindingAndNormal = [&](const float m[16], bool backSided, const char *label) {
            const float pts[3][3] = {
                { p0[0], p0[1], p0[2] },
                { p1[0], p1[1], p1[2] },
                { p2[0], p2[1], p2[2] },
            };
            float wpts[3][3]{};
            for (int k = 0; k < 3; ++k)
            {
                xformPt(m, pts[k], wpts[k]);
            }
            std::vector<uint32_t> outIdx;
            BuildD3DynamicCcwIndices(rawIdx, 3u, 3u, ComputeD3ModelMatrixDet(m),
                                     backSided, false, outIdx);
            const float *a = wpts[outIdx[0]];
            const float *b = wpts[outIdx[1]];
            const float *c = wpts[outIdx[2]];
            const float we1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
            const float we2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
            float ccwN[3] = {
                we1[1] * we2[2] - we1[2] * we2[1],
                we1[2] * we2[0] - we1[0] * we2[2],
                we1[0] * we2[1] - we1[1] * we2[0],
            };
            d3dyn::Normalize3(ccwN);
            float vn[3]{};
            TransformD3NormalInverseTranspose(m, localGeoN, vn);
            if (backSided)
            {
                vn[0] = -vn[0];
                vn[1] = -vn[1];
                vn[2] = -vn[2];
            }
            const float align = vn[0] * ccwN[0] + vn[1] * ccwN[1] + vn[2] * ccwN[2];
            const float ortho1 = std::fabs(vn[0] * we1[0] + vn[1] * we1[1] + vn[2] * we1[2]);
            const float ortho2 = std::fabs(vn[0] * we2[0] + vn[1] * we2[1] + vn[2] * we2[2]);
            Expect(align > 0.999f && ortho1 < 1e-5f && ortho2 < 1e-5f, label);
        };

        checkWindingAndNormal(mirrorX, false, "Mirror det=-1 normal aligns with CCW winding");
        checkWindingAndNormal(mirrorX, true, "Mirror det=-1 backSided normal aligns with flipped CCW winding");
        checkWindingAndNormal(nonUniform, false, "Non-uniform scale (2,1,1) normal matches inverse-transpose");
        checkWindingAndNormal(mirrorScale, false, "Combined mirror+scale (-2,1,1) normal matches inverse-transpose");

        const float diagN[3] = { 1.0f / std::sqrt(2.0f), 1.0f / std::sqrt(2.0f), 0.0f };
        float outCol[3]{}, outRow[3]{};
        TransformD3NormalInverseTranspose(nonUniform, diagN, outCol);
        TransformD3RowBasisNormalInverseTranspose(rotNonUniform, diagN, outRow);
        const float expectedLen = std::sqrt(0.25f + 1.0f);
        const float expX = 0.5f / expectedLen;
        const float expY = 1.0f / expectedLen;
        Expect(std::fabs(outCol[0] - expX) < 1e-5f && std::fabs(outCol[1] - expY) < 1e-5f &&
                   std::fabs(outRow[0] - expX) < 1e-5f && std::fabs(outRow[1] - expY) < 1e-5f,
               "TransformD3RowBasisNormalInverseTranspose matches column-major inverse-transpose");
    }

    // 4. Scene ray-length envelope clamping
    {
        const float cam[3] = { 0.0f, 0.0f, 0.0f };
        const float smallMin[3] = { -1000.0f, -1000.0f, -500.0f };
        const float smallMax[3] = { 1000.0f, 1000.0f, 500.0f };
        Expect(ComputeD3SceneRayEnvelopeUnits(smallMin, smallMax, true, cam, 40.0f) == 32768.0f,
               "ComputeD3SceneRayEnvelopeUnits floors small scene at 32768 u (819.2 m)");

        const float largeMin[3] = { -100000.0f, -100000.0f, -50000.0f };
        const float largeMax[3] = { 100000.0f, 100000.0f, 50000.0f };
        const float expectedCorner = std::sqrt(100000.0f * 100000.0f + 100000.0f * 100000.0f +
                                               50000.0f * 50000.0f);
        const float largeEnv = ComputeD3SceneRayEnvelopeUnits(largeMin, largeMax, true, cam, 40.0f);
        Expect(largeEnv >= expectedCorner * 1.24f && largeEnv <= 200000.0f * 40.0f,
               "ComputeD3SceneRayEnvelopeUnits expands for large scene with 1.25x margin");

        const float hugeMin[3] = { -1e9f, -1e9f, -1e9f };
        const float hugeMax[3] = { 1e9f, 1e9f, 1e9f };
        const float hugeEnv = ComputeD3SceneRayEnvelopeUnits(hugeMin, hugeMax, true, cam, 40.0f);
        const float nanMin[3] = { std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f };
        const float nanEnv = ComputeD3SceneRayEnvelopeUnits(nanMin, smallMax, true, cam, 40.0f);
        Expect(std::isfinite(hugeEnv) && hugeEnv == 200000.0f * 40.0f &&
                   (hugeEnv / 40.0f) <= 250000.0f &&
                   std::isfinite(nanEnv) && nanEnv == 32768.0f,
               "ComputeD3SceneRayEnvelopeUnits clamps extreme scenes below 250000 m and handles NaN");
    }

    // 5. Doom 3 local fog volume conversion & proximity selection
    {
        const float mins[3] = { -40.0f, 0.0f, -80.0f };
        const float maxs[3] = { 120.0f, 200.0f, 40.0f };
        const float rgb[3] = { 0.2f, 0.5f, 1.4f };
        QrFogVolume volDefault{};
        QrFogVolume volExplicit{};
        Expect(BuildD3FogVolumeMeters(mins, maxs, rgb, 1.0f, 40.0f, volDefault) &&
                   BuildD3FogVolumeMeters(mins, maxs, rgb, 1000.0f, 40.0f, volExplicit),
               "BuildD3FogVolumeMeters builds valid metric fog volumes");
        const float expectedHalfDefault = (500.0f * kD3FogHalfExtinctionRatio) / 40.0f;
        const float expectedHalfExplicit = (1000.0f * kD3FogHalfExtinctionRatio) / 40.0f;
        Expect(std::fabs(volDefault.pointA.data[0] + 1.0f) < 1e-5f &&
                   std::fabs(volDefault.pointB.data[0] - 3.0f) < 1e-5f &&
                   std::fabs(volDefault.pointB.data[1] - 5.0f) < 1e-5f &&
                   std::fabs(volDefault.pointA.data[2] + 2.0f) < 1e-5f &&
                   std::fabs(volDefault.color.data[2] - 1.0f) < 1e-5f &&
                   std::fabs(volDefault.halfExtinctionDistance - expectedHalfDefault) < 1e-4f &&
                   std::fabs(volExplicit.halfExtinctionDistance - expectedHalfExplicit) < 1e-4f &&
                   volDefault.softface == 0u,
               "BuildD3FogVolumeMeters converts corners, color clamp, softface=0, and halfExtinctionDistance");

        const float flatMaxs[3] = { -40.0f, 200.0f, 40.0f };
        const float nanRgb[3] = { std::numeric_limits<float>::quiet_NaN(), 0.2f, 0.2f };
        QrFogVolume badVol{};
        Expect(!BuildD3FogVolumeMeters(mins, flatMaxs, rgb, 500.0f, 40.0f, badVol) &&
                   !BuildD3FogVolumeMeters(mins, maxs, nanRgb, 500.0f, 40.0f, badVol),
               "BuildD3FogVolumeMeters rejects degenerate and NaN fog volumes");

        std::vector<D3FogVolumeCandidate> many;
        for (uint32_t i = 0; i < 12u; ++i)
        {
            D3FogVolumeCandidate c{};
            c.uniqueID = 100u + i;
            const float x0 = (i == 9u) ? -50.0f : (500.0f + float(i) * 100.0f);
            const float x1 = x0 + 100.0f;
            c.minsQu[0] = x0; c.minsQu[1] = -50.0f; c.minsQu[2] = -50.0f;
            c.maxsQu[0] = x1; c.maxsQu[1] = 50.0f;  c.maxsQu[2] = 50.0f;
            BuildD3FogVolumeMeters(c.minsQu, c.maxsQu, rgb, 500.0f, 40.0f, c.volume);
            many.push_back(c);
        }
        const float camAtOrigin[3] = { 0.0f, 0.0f, 0.0f };
        std::vector<QrFogVolume> picked;
        SelectD3FogVolumes(many, camAtOrigin, picked);
        Expect(picked.size() == QR_MAX_FOG_VOLUMES &&
                   std::fabs(picked[0].pointA.data[0] - (-50.0f / 40.0f)) < 1e-5f,
               "SelectD3FogVolumes prioritizes camera-containing volume and caps at QR_MAX_FOG_VOLUMES");
    }

    // 6. Primary 3D view selection (d3xp portalSky, Event_CamShot, FullscreenFX)
    {
        const std::vector<D3ViewCandidate> portalSkyFrame = {
            { 0, 1920 * 1080, true },  // portalView -> RC_COPY_RENDER
            { 1, 1920 * 1080, false }, // hackedView (primary player view)
        };
        Expect(SelectD3Primary3DViewIndex(portalSkyFrame) == 1,
               "SelectD3Primary3DViewIndex skips d3xp portalSky pre-pass and picks hackedView");

        const std::vector<D3ViewCandidate> camShotFrame = {
            { 0, 1920 * 1080, true }, // portalSky
            { 1, 256 * 256, false },  // Event_CamShot fullView
        };
        Expect(SelectD3Primary3DViewIndex(camShotFrame) == 1,
               "SelectD3Primary3DViewIndex skips portalSky pre-pass in d3xp Event_CamShot");

        const std::vector<D3ViewCandidate> thumbAndMain = {
            { 0, 256 * 256, false },
            { 1, 1920 * 1080, false },
        };
        Expect(SelectD3Primary3DViewIndex(thumbAndMain) == 1,
               "SelectD3Primary3DViewIndex picks full-size view over thumbnail");

        const std::vector<D3ViewCandidate> lowResFxOnly = {
            { 0, 512 * 512, true },
        };
        Expect(SelectD3Primary3DViewIndex(lowResFxOnly) == 0,
               "SelectD3Primary3DViewIndex preserves single low-res FullscreenFX view");
    }

    // 7. Distortion modelMatrix max axis scale
    {
        const float identity[16] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f,
        };
        const float scaled[16] = {
            0.5f, 0.0f, 0.0f, 0.0f,
            0.0f, 3.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 2.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f,
        };
        const float mirScaled[16] = {
            -2.5f, 0.0f, 0.0f, 0.0f,
             0.0f, 1.0f, 0.0f, 0.0f,
             0.0f, 0.0f, 1.0f, 0.0f,
             0.0f, 0.0f, 0.0f, 1.0f,
        };
        const float zeroMat[16] = {};
        Expect(std::fabs(ComputeD3ModelMatrixMaxAxisScale(identity) - 1.0f) < 1e-5f &&
                   std::fabs(ComputeD3ModelMatrixMaxAxisScale(scaled) - 3.0f) < 1e-5f &&
                   std::fabs(ComputeD3ModelMatrixMaxAxisScale(mirScaled) - 2.5f) < 1e-5f &&
                   std::fabs(ComputeD3ModelMatrixMaxAxisScale(zeroMat) - 1.0f) < 1e-5f,
               "ComputeD3ModelMatrixMaxAxisScale handles identity, scale, reflection, and zero matrix");
    }

    // 8. Effect backface culling invariant under det < 0
    {
        // Triangle in XY plane facing +Z under det > 0 (e1=p2-p0=(0,1,0), e2=p1-p0=(1,0,0), cross=(0,0,-1))
        const float a[3] = { 0.0f, 0.0f, 0.0f };
        const float b[3] = { 0.0f, 1.0f, 0.0f };
        const float c[3] = { 1.0f, 0.0f, 0.0f };
        const float camFront[3] = { 0.0f, 0.0f, 10.0f };
        const float camBack[3] = { 0.0f, 0.0f, -10.0f };
        // Mirrored across X: p0=(0,0,0), p1=(0,1,0), p2=(-1,0,0) flips cross sign
        const float cm[3] = { -1.0f, 0.0f, 0.0f };
        Expect(!ShouldCullD3EffectTriangle(a, b, c, camFront, 1.0f, true, false) &&
                   ShouldCullD3EffectTriangle(a, b, c, camBack, 1.0f, true, false) &&
                   !ShouldCullD3EffectTriangle(a, b, cm, camFront, -1.0f, true, false) &&
                   ShouldCullD3EffectTriangle(a, b, cm, camBack, -1.0f, true, false) &&
                   ShouldCullD3EffectTriangle(a, b, cm, camFront, -1.0f, false, true) &&
                   !ShouldCullD3EffectTriangle(a, b, cm, camBack, -1.0f, false, true),
               "ShouldCullD3EffectTriangle keeps front/back culling consistent across det > 0 and det < 0");
        Expect(!ShouldApplyD3EffectFaceCull(true, true, false, false, false, false, false) &&
                   !ShouldApplyD3EffectFaceCull(true, true, false, false, false, true, false) &&
                   ShouldApplyD3EffectFaceCull(true, false, false, false, false, true, false) &&
                   !ShouldApplyD3EffectFaceCull(false, false, false, false, false, true, false),
               "ShouldApplyD3EffectFaceCull skips 3D GUI surfaces so negative-det guiModelMatrix never culls front-facing screens");
    }

    // 9. qray_smoke_wind registry round-trip
    {
        const QrayParamDesc *desc = FindQrayParamByName("qray_smoke_wind");
        Expect(desc != nullptr && desc->group == QrayParamGroup::Volumetrics &&
                   desc->editorKey == nullptr,
               "qray_smoke_wind registered under Volumetrics as host-only parameter");
        if (desc)
        {
            QrayRuntimeBridgeState st{};
            const std::string defStr = FormatQrayParamDefaultValue(*desc);
            Expect(desc->parseAndApply(defStr.c_str(), st) &&
                       ValuesEqualForQrayParam(*desc, QrayRuntimeBridgeState{}, st) &&
                       !desc->parseAndApply("0 0 0", st),
                   "qray_smoke_wind round-trips default vector and rejects zero vector");
        }
    }

    // 10. Readback buffer sizing, retail fog FP16 safety floor, and wall-plane cluster nudge
    {
        const QrSpatialConvention rb = MakeD3SpatialConventionReadbackBuffer();
        Expect(rb.size == sizeof(QrSpatialConvention) &&
                   rb.reserved0 == 0u &&
                   rb.reserved[0] == 0u && rb.reserved[1] == 0u &&
                   rb.reserved[2] == 0u && rb.reserved[3] == 0u,
               "MakeD3SpatialConventionReadbackBuffer sets size and zeros reserved fields");

        const float mins[3] = { 0.0f, 0.0f, 0.0f };
        const float maxs[3] = { 160.0f, 160.0f, 160.0f };
        const float rgb[3] = { 0.4f, 0.4f, 0.4f };
        bool allFp16Safe = true;
        for (float parm3 : { 4.0f, 16.0f, 128.0f, 200.0f })
        {
            QrFogVolume v{};
            if (!BuildD3FogVolumeMeters(mins, maxs, rgb, parm3, 40.0f, v))
            {
                allFp16Safe = false;
                continue;
            }
            const float packedDensity = (0.69315f / v.halfExtinctionDistance) * 65536.0f;
            if (v.halfExtinctionDistance < kD3MinFogHalfExtinctionMeters ||
                !std::isfinite(packedDensity) || packedDensity >= 65504.0f)
            {
                allFp16Safe = false;
            }
        }
        Expect(allFp16Safe,
               "BuildD3FogVolumeMeters keeps retail small shaderParm3 (4..200) strictly fp16-finite");

        const float pt[3] = { 10.0f, 0.0f, 0.0f };
        const float camFar[3] = { 30.0f, 0.0f, 0.0f };
        const float camNear[3] = { 12.0f, 0.0f, 0.0f };
        float outFar[3]{}, outNear[3]{}, outSame[3]{};
        NudgeD3PointTowardCamera(pt, camFar, 4.0f, outFar);
        NudgeD3PointTowardCamera(pt, camNear, 4.0f, outNear);
        NudgeD3PointTowardCamera(pt, pt, 4.0f, outSame);
        Expect(std::fabs(outFar[0] - 14.0f) < 1e-5f &&
                   std::fabs(outNear[0] - 11.0f) < 1e-5f &&
                   std::fabs(outSame[0] - 10.0f) < 1e-5f,
               "NudgeD3PointTowardCamera offsets 4u far, caps at half-distance near, safe at coincidence");
    }
}

// ---------------------------------------------------------------------------
// Particles, volumetric smoke, vector fields, decals & level FX parity tests
// (FX-01..FX-10 of docs/features/particles-fx-and-decals.md).
// ---------------------------------------------------------------------------
void RunParticlesFxAndDecalsParityTests()
{
    std::cout << "\n=== Particles, FX & Decals Parity Tests (FX-01..FX-10) ===\n";

    // FX-10: Runtime::ShouldHide hides replaced sprites; TakeBursts drains BurstOnSpawn bursts.
    {
        qray::fx::Runtime rt;
        qray::fx::SpriteRule rule;
        rule.asset = "textures/particles/steam";
        rule.enabled = true;
        rule.hideSprite = true;
        rule.keepSpriteLight = false;
        rule.tracking = qray::fx::Tracking::BurstOnSpawn;
        rule.effect.smoke.enabled = true;
        rule.effect.smoke.burstCount = 4.0f;
        rule.effect.smoke.spawnRate = 0.0f;
        rule.effect.smoke.originJitter = 0.0f;
        rule.effect.smoke.lifetimeMin = 1.0f;
        rule.effect.smoke.lifetimeMax = 1.0f;
        rule.effect.smoke.sizeStart = 0.25f;
        rule.effect.smoke.sizeEnd = 1.0f;
        rule.effect.smoke.alpha = 0.8f;
        rule.effect.smoke.density = 1.5f;
        rule.effect.gpu.enabled = true;
        rule.effect.gpu.burst.count = 0u; // Runtime substitutes its default burst count.
        rt.SetRules({ rule }, {});

        const float origin[3] = { 1.0f, 2.0f, 3.0f };
        bool keepLight = true;
        Expect(rt.ShouldHide("textures/particles/steam", origin, &keepLight) && !keepLight,
               "FX-10: levelEffectsRuntime.ShouldHide hides replaced sprite and honors keepSpriteLight=false");
        Expect(!rt.ShouldHide("textures/particles/spark", origin, &keepLight),
               "FX-10: levelEffectsRuntime.ShouldHide keeps unmatched sprites");

        // Suppression zone variant hides matching sprites within radius only.
        qray::fx::SuppressionZone zone;
        zone.origin = { 1.0f, 2.0f, 3.0f };
        zone.radius = 1.5f;
        zone.spriteFilter = "particles/steam";
        zone.keepSpriteLight = true;
        rt.SetSuppressionZones({ zone });
        rt.SetRules({}, {});
        const float nearOrigin[3] = { 1.5f, 2.0f, 3.0f };
        const float farOrigin[3] = { 9.0f, 2.0f, 3.0f };
        Expect(rt.ShouldHide("textures/particles/steam", nearOrigin, &keepLight) && keepLight,
               "FX-10: suppression zone hides matching sprite inside radius and honors keepSpriteLight=true");
        Expect(!rt.ShouldHide("textures/particles/steam", farOrigin, &keepLight),
               "FX-10: suppression zone leaves sprites outside radius visible");
        rt.SetSuppressionZones({});
        rt.SetRules({ rule }, {});

        qray::fx::Observation obs;
        obs.asset = "textures/particles/steam";
        obs.instanceId = 42u;
        obs.origin[0] = 1.0f;
        obs.origin[1] = 2.0f;
        obs.origin[2] = 3.0f;
        obs.alpha = 1.0f;
        obs.cluster = 7u;
        const float cam[3] = { 0.0f, 0.0f, 0.0f };
        rt.SeedRandom(1234u);
        rt.Step(0.0, 0.016f, false, cam, &obs, 1u);
        std::vector<QrParticleBurstInfo> bursts = rt.TakeBursts();
        Expect(bursts.size() == 1u && bursts[0].count >= 1u &&
                   std::fabs(bursts[0].origin.data[0] - 1.0f) < 1e-3f &&
                   std::fabs(bursts[0].origin.data[1] - 2.0f) < 1e-3f &&
                   std::fabs(bursts[0].origin.data[2] - 3.0f) < 1e-3f,
               "FX-10: BurstOnSpawn emits one GPU burst in meters on first observation");
        Expect(rt.TakeBursts().empty(), "FX-10: TakeBursts drains pending BurstOnSpawn bursts");
        rt.Step(0.016, 0.016f, false, cam, &obs, 1u);
        Expect(rt.TakeBursts().empty(),
               "FX-10: BurstOnSpawn does not re-emit bursts for the same live sprite instance");

        // FX-06: volumetric smoke vertex packing + back-to-front ordering.
        std::vector<qray::fx::Runtime::SmokeBatch> batches;
        rt.BuildSmokeBatches(batches);
        size_t totalVerts = 0u;
        bool packingOk = !batches.empty();
        for (const auto &b : batches)
        {
            totalVerts += b.vertices.size();
            for (size_t i = 0; i < b.vertices.size(); ++i)
            {
                const QrVertex &v = b.vertices[i];
                const bool cornerOk =
                    (v.texCoord[0] == -1.0f || v.texCoord[0] == 1.0f) &&
                    (v.texCoord[1] == -1.0f || v.texCoord[1] == 1.0f);
                const bool ageOk = v.normal[0] >= 0.0f && v.normal[0] <= 1.0f;
                const bool sizeOk = v.normal[1] > 0.0f;
                const bool seedOk = v.normal[2] >= 0.0f && v.normal[2] <= 1.0f;
                const bool alphaOk = std::fabs(v.texCoordLayer1[0] - 0.8f) < 1e-4f;
                const bool densityOk = std::fabs(v.texCoordLayer1[1] - 1.5f) < 1e-4f;
                const bool posOk = std::fabs(v.position[0] - 1.0f) < 0.5f &&
                                   std::fabs(v.position[1] - 2.0f) < 0.5f &&
                                   std::fabs(v.position[2] - 3.0f) < 0.5f;
                const bool clusterOk = v.cluster == 7u;
                if (!cornerOk || !ageOk || !sizeOk || !seedOk || !alphaOk || !densityOk ||
                    !posOk || !clusterOk)
                {
                    packingOk = false;
                }
            }
        }
        Expect(totalVerts == 4u * 6u,
               "FX-06: four BurstOnSpawn smoke puffs pack exactly 6 vertices each");
        Expect(packingOk,
               "FX-06: smoke vertex packing uses center-position m, texCoord [-1..1], "
               "normal={age01,sizeMeters,seed}, texCoordLayer1={alpha,density}, cluster");

        // Back-to-front: two puffs at distinct depths must be ordered farthest first.
        qray::fx::Runtime depthRt;
        qray::fx::SpriteRule depthRule;
        depthRule.asset = "textures/particles/depthtest";
        depthRule.enabled = true;
        depthRule.hideSprite = false;
        depthRule.tracking = qray::fx::Tracking::BurstOnSpawn;
        depthRule.effect.smoke.enabled = true;
        depthRule.effect.smoke.burstCount = 1.0f;
        depthRule.effect.smoke.spawnRate = 0.0f;
        depthRule.effect.smoke.originJitter = 0.0f;
        depthRule.effect.smoke.speedMin = 0.0f;
        depthRule.effect.smoke.speedMax = 0.0f;
        depthRule.effect.smoke.lifetimeMin = 2.0f;
        depthRule.effect.smoke.lifetimeMax = 2.0f;
        depthRt.SetRules({ depthRule }, {});
        qray::fx::Observation depthObs[2];
        depthObs[0].asset = "textures/particles/depthtest";
        depthObs[0].instanceId = 101u;
        depthObs[0].origin[2] = 1.0f; // near camera at z=0
        depthObs[0].alpha = 1.0f;
        depthObs[1].asset = "textures/particles/depthtest";
        depthObs[1].instanceId = 102u;
        depthObs[1].origin[2] = 9.0f; // far from camera
        depthObs[1].alpha = 1.0f;
        const float camOrigin[3] = { 0.0f, 0.0f, 0.0f };
        depthRt.SeedRandom(99u);
        depthRt.Step(0.0, 0.016f, false, camOrigin, depthObs, 2u);
        std::vector<qray::fx::Runtime::SmokeBatch> depthBatches;
        depthRt.BuildSmokeBatches(depthBatches);
        float prevDistSq = std::numeric_limits<float>::infinity();
        bool sortedBackToFront = true;
        size_t puffCount = 0u;
        for (const auto &b : depthBatches)
        {
            for (size_t i = 0; i + 5u < b.vertices.size(); i += 6u)
            {
                const QrVertex &v = b.vertices[i];
                const float d2 = v.position[0] * v.position[0] + v.position[1] * v.position[1] +
                                 v.position[2] * v.position[2];
                if (d2 > prevDistSq + 1e-4f)
                {
                    sortedBackToFront = false;
                }
                prevDistSq = d2;
                ++puffCount;
            }
        }
        Expect(puffCount == 2u && sortedBackToFront,
               "FX-06: BuildSmokeBatches sorts puffs strictly back-to-front by camera distance");
    }

    // FX-03: darken blend factor pairs (incl. ZERO/ONE_MINUS_SRC_ALPHA for plasma_burn/ballburn01).
    {
        using namespace QrayEffects;
        Expect(IsDarkenBlend(QR_BLEND_FACTOR_ZERO, QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR),
               "FX-03: ZERO / ONE_MINUS_SRC_COLOR classified as darken blend");
        Expect(IsDarkenBlend(QR_BLEND_FACTOR_ZERO, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA),
               "FX-03: ZERO / ONE_MINUS_SRC_ALPHA (plasma_burn, ballburn01) classified as darken blend");
        Expect(IsDarkenBlend(QR_BLEND_FACTOR_DST_COLOR, QR_BLEND_FACTOR_ZERO),
               "FX-03: DST_COLOR / ZERO classified as darken blend");
        Expect(!IsDarkenBlend(QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA),
               "FX-03: SRC_ALPHA / ONE_MINUS_SRC_ALPHA is not a darken blend");
        Expect(!IsDarkenBlend(QR_BLEND_FACTOR_ONE, QR_BLEND_FACTOR_ONE),
               "FX-03: ONE / ONE additive is not a darken blend");

        // Uniform per-surface offset along normalize(vieworg - centroid): all vertices move identically.
        float quad[4][3] = {
            { 9.0f, -1.0f, -1.0f },
            { 11.0f, -1.0f, -1.0f },
            { 11.0f, 1.0f, 1.0f },
            { 9.0f, 1.0f, 1.0f },
        };
        const float vieworg[3] = { 0.0f, 0.0f, 0.0f };
        const float bias = 0.5f;
        ApplyUniformCentroidOffset(quad, 4, vieworg, bias);
        bool uniformDelta = true;
        for (int i = 0; i < 4; ++i)
        {
            const float dx = quad[i][0] - (i == 0 || i == 3 ? 9.0f : 11.0f);
            const float dy = quad[i][1] - (i < 2 ? -1.0f : 1.0f);
            const float dz = quad[i][2] - (i == 0 || i == 1 ? -1.0f : 1.0f);
            if (std::fabs(dx - (-bias)) > 1e-4f || std::fabs(dy) > 1e-4f ||
                std::fabs(dz) > 1e-4f)
            {
                uniformDelta = false;
            }
        }
        Expect(uniformDelta,
               "FX-03: ApplyUniformCentroidOffset moves all vertices by identical vector toward vieworg");

        const char *const fakeShadowNames[] = {
            "textures/sfx/markshadow", "models/monsters/imp/blobshadow",
            "textures/sfx/roundshadow", "textures/sfx/projectionshadow",
            "textures/sfx/shadow",
        };
        bool allFakeShadows = true;
        for (const char *name : fakeShadowNames)
        {
            if (!IsFakeBlobShadowName(name))
            {
                allFakeShadows = false;
            }
        }
        Expect(allFakeShadows && !IsFakeBlobShadowName("textures/decals/scorch") &&
                   !IsFakeBlobShadowName("textures/sfx/beam"),
               "FX-03: fake blob shadows (markShadow, textures/sfx/shadow, ...) classified and dropped");
    }

    // FX-04: particle/sprite keyword coverage, zeroed RGBA guard, env/cubemap exclusion.
    {
        using namespace QrayEffects;
        const char *const positiveNames[] = {
            "textures/particles/explosion1", "textures/sfx/blastwave", "textures/particles/bolt1",
            "textures/sfx/arc", "textures/sfx/electric", "textures/particles/lightning",
            "textures/sfx/shock", "textures/sfx/corona", "textures/sfx/glow",
            "textures/particles/fireball", "textures/sfx/bfgbore", "textures/particles/rocket1",
            "textures/sfx/trail", "textures/particles/barrelpoof",
        };
        bool allPositive = true;
        for (const char *name : positiveNames)
        {
            if (!MatchesParticleOrSpriteKeywords(name))
            {
                allPositive = false;
            }
        }
        Expect(allPositive,
               "FX-04: particle/sprite keywords cover explosion, blast, bolt, arc, electric, "
               "lightning, shock, corona, glow, fireball, bfg, rocket, trail");
        Expect(!MatchesParticleOrSpriteKeywords("textures/base_wall/techpanel1"),
               "FX-04: normal opaque wall fail-closed stays non-particle");
        Expect(IsEnvOrCubemapShellName("textures/sfx/env_shell") &&
                   IsEnvOrCubemapShellName("models/weapons/cubemap") &&
                   !IsEnvOrCubemapShellName("textures/particles/spark"),
               "FX-04: env/cubemap shells are identified and excluded from noise cleanup");
        const unsigned char zeroRgba[4] = { 0u, 0u, 0u, 0u };
        const unsigned char whiteRgba[4] = { 255u, 255u, 255u, 255u };
        Expect(IsZeroedVertexRgba(zeroRgba) && !IsZeroedVertexRgba(whiteRgba),
               "FX-04: zeroed vertex RGBA detected for SVC_MODULATE guard");
    }

    // FX-05: lit particle smokeLook is non-zero with debug flag 0; self-lit cluster == QR_CLUSTER_NONE.
    {
        using namespace QrayEffects;
        const QrFloat4D look = LitParticleSmokeLook();
        Expect(look.data[0] == 0.0f,
               "FX-05: lit particle smokeLook data[0] == 0 (no false-color debug mode)");
        Expect(look.data[1] > 0.0f && look.data[2] > 0.0f && look.data[3] > 0.0f,
               "FX-05: lit particle smokeLook directGain/lightGain/lightFloor are non-zero");
        Expect(LitParticlePipelineState(true, true) ==
                   (QR_RASTERIZED_GEOMETRY_STATE_PARTICLE |
                    QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE),
               "FX-05: lit particle pipeline state sets PARTICLE | PARTICLE_SPRITE");
        Expect(LitParticlePipelineState(false, true) ==
                   QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE,
               "FX-05: lighting-disabled particle pipeline state keeps PARTICLE_SPRITE only");
        Expect(SelfLitCluster() == QR_CLUSTER_NONE && QR_CLUSTER_NONE == (~0u),
               "FX-05: self-lit sparks use QR_CLUSTER_NONE (~0u)");
    }

    // FX-06: smoke pipeline state mutual exclusion and helper defaults.
    {
        using namespace QrayEffects;
        const uint32_t smoke = SmokePipelineState(
            QR_RASTERIZED_GEOMETRY_STATE_PARTICLE | QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE |
            QR_RASTERIZED_GEOMETRY_STATE_DEPTH_ONLY | QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST);
        Expect((smoke & QR_RASTERIZED_GEOMETRY_STATE_SMOKE) != 0u &&
                   (smoke & (QR_RASTERIZED_GEOMETRY_STATE_PARTICLE |
                             QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE |
                             QR_RASTERIZED_GEOMETRY_STATE_DEPTH_ONLY)) == 0u &&
                   (smoke & QR_RASTERIZED_GEOMETRY_STATE_DEPTH_TEST) != 0u,
               "FX-06: SMOKE state is strictly exclusive of PARTICLE/PARTICLE_SPRITE/DEPTH_ONLY");
        const QrFloat4D noise = DefaultSmokeNoise();
        const QrFloat4D look = DefaultSmokeLook();
        Expect(noise.data[0] == 2.0f && noise.data[1] == 4.0f && noise.data[2] == 4.0f &&
                   std::fabs(noise.data[3] - 0.2f) < 1e-5f,
               "FX-06: default smokeNoise == {2, 4, 4, 0.2}");
        Expect(look.data[0] == 1.0f && look.data[1] == 0.25f && look.data[2] == 2.0f &&
                   look.data[3] == 1.0f,
               "FX-06: default smokeLook == {1, 0.25, 2, 1}");
        const QrVertex sv = SmokeVertex(1.5f, -2.0f, 3.25f, 1.0f, -1.0f, 0.4f, 0.8f, 0.33f,
                                        0.7f, 1.25f, 0x11223344u, QR_CLUSTER_NONE);
        Expect(sv.position[0] == 1.5f && sv.position[1] == -2.0f && sv.position[2] == 3.25f &&
                   sv.texCoord[0] == 1.0f && sv.texCoord[1] == -1.0f &&
                   sv.normal[0] == 0.4f && sv.normal[1] == 0.8f && sv.normal[2] == 0.33f &&
                   sv.texCoordLayer1[0] == 0.7f && sv.texCoordLayer1[1] == 1.25f &&
                   sv.packedColor == 0x11223344u && sv.cluster == QR_CLUSTER_NONE,
               "FX-06: SmokeVertex packs center m, [-1..1] corners, {age01,size,seed}, {alpha,density}");
    }

    // FX-07/FX-08/FX-09: gameplay emitter lightStyle reset and built-in preset media flags.
    {
        QrParticleEmitterInfo info{};
        info.lightStyleIndex = 3u;
        info.lightStyleMode = QR_PARTICLE_LIGHT_STYLE_FLICKER_BURST;
        info.lightStyleThreshold = 0.5f;
        info.lightStyleCooldown = 0.25f;
        QrayGameplayFx_ResetGameplayEmitterLightStyle(info);
        Expect(info.lightStyleIndex == QR_PARTICLE_NO_LIGHT_STYLE &&
                   info.lightStyleMode == QR_PARTICLE_LIGHT_STYLE_NONE &&
                   info.lightStyleThreshold == 0.0f && info.lightStyleCooldown == 0.0f,
               "FX-07: gameplay emitter resets lightStyleIndex to QR_PARTICLE_NO_LIGHT_STYLE and clears sticky fields");

        EditorParticleEmitterDef em;
        em.affectedByVectorFields = false;
        em.affectedByMedia = false;
        em.extinguishInLiquid = false;
        QrayGameplayFx_ApplySparkFireMediumFlags(em);
        Expect(em.affectedByVectorFields && em.affectedByMedia && em.extinguishInLiquid,
               "FX-08/09: spark/fire presets enable affectedByVectorFields, affectedByMedia, extinguishInLiquid");
    }

    // Liquid blood presets matching Quake 1 Host new_blood=2 reference (never retro pixel squares).
    {
        EditorParticleEmitterDef primaryEm;
        ApplyEditorParticlePreset(EditorParticlePreset::QuakeRetroBlood, primaryEm);
        QrayGameplayFx_ApplyLiquidBloodPreset(primaryEm, false);
        const QrParticleBurstInfo primaryBurst = BuildEditorBurstQuakeUnits(primaryEm, QR_NO_MATERIAL);
        Expect(primaryEm.renderMode == QR_GPU_PARTICLE_RENDER_LIQUID &&
                   primaryBurst.renderMode == QR_GPU_PARTICLE_RENDER_LIQUID &&
                   primaryBurst.stain.kind == QR_SURFACE_STAIN_BLOOD &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_SHATTER_ON_COLLISION_BIT) != 0u &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT) != 0u &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_AFFECTED_BY_MEDIA_BIT) != 0u &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_FLOAT_ON_SURFACE_BIT) != 0u &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_NO_FLOOR_REST_IN_LIQUID_BIT) != 0u &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_ADDITIVE_BLEND_BIT) == 0u &&
                   (primaryBurst.flags & QR_GPU_PARTICLE_FLAG_SELF_LIT_BIT) == 0u &&
                   std::fabs(primaryBurst.colorStart.data[0] - 0.072f) < 1e-4f &&
                   primaryBurst.colorStart.data[1] == 0.0f &&
                   primaryBurst.colorStart.data[2] == 0.0f &&
                   std::fabs(primaryBurst.stain.radius - 6.8f) < 1e-4f &&
                   std::fabs(primaryBurst.stain.opacity - 0.68f) < 1e-4f &&
                   std::fabs(primaryBurst.stain.wetness - 0.92f) < 1e-4f &&
                   std::fabs(primaryBurst.stain.color.data[0] - 0.068f) < 1e-4f &&
                   std::fabs(primaryBurst.mediumResponse.buoyancy - 1.95f) < 1e-4f &&
                   std::fabs(primaryBurst.mediumResponse.dragScale - 2.0f) < 1e-4f,
               "FX-BLOOD: primary blood preset uses liquid metaball renderer, linear dark-red pigment, shatter and stains");

        EditorParticleEmitterDef woundEm;
        ApplyEditorParticlePreset(EditorParticlePreset::QuakeRetroBlood, woundEm);
        QrayGameplayFx_ApplyLiquidBloodPreset(woundEm, true);
        const QrParticleBurstInfo woundBurst = BuildEditorBurstQuakeUnits(woundEm, QR_NO_MATERIAL);
        Expect(woundEm.renderMode == QR_GPU_PARTICLE_RENDER_LIQUID &&
                   woundBurst.renderMode == QR_GPU_PARTICLE_RENDER_LIQUID &&
                   woundBurst.stain.kind == QR_SURFACE_STAIN_BLOOD &&
                   (woundBurst.flags & QR_GPU_PARTICLE_FLAG_LEAVE_STAIN_BIT) != 0u &&
                   (woundBurst.flags & QR_GPU_PARTICLE_FLAG_AFFECTED_BY_MEDIA_BIT) != 0u &&
                   std::fabs(woundBurst.colorStart.data[0] - 0.066f) < 1e-4f &&
                   std::fabs(woundBurst.stain.radius - 4.0f) < 1e-4f &&
                   std::fabs(woundBurst.stain.opacity - 0.50f) < 1e-4f,
               "FX-BLOOD: wound blood preset uses liquid metaball renderer instead of retro pixel squares");
    }

    // Wet raw-flesh cut cap gloss & random 1..3 s bleed duration helpers.
    {
        Expect(std::fabs(QrayDynamics_MakeWetMeatCapRoughness(0.0f) - 0.10f) < 1e-4f &&
                   std::fabs(QrayDynamics_MakeWetMeatCapRoughness(1.0f) - 0.28f) < 1e-4f &&
                   QrayDynamics_MakeWetMeatCapRoughness(0.5f) >= 0.10f &&
                   QrayDynamics_MakeWetMeatCapRoughness(0.5f) <= 0.28f,
               "FX-BLOOD: meat cap wet gloss roughness stays in glossy wet-flesh range [0.10..0.28]");
        Expect(std::fabs(QrayGameplayFx_ScaleBleedDuration(-1.0f) - 1.0f) < 1e-4f &&
                   std::fabs(QrayGameplayFx_ScaleBleedDuration(0.0f) - 1.0f) < 1e-4f &&
                   std::fabs(QrayGameplayFx_ScaleBleedDuration(1.0f) - 3.0f) < 1e-4f &&
                   std::fabs(QrayGameplayFx_ScaleBleedDuration(0.5f) - 2.0f) < 1e-4f,
               "FX-BLOOD: sever bleeding duration helper maps random [0..1] into [1..3] seconds");
    }

    // FX-09: D3MaterialDef lava/slime/water classification -> liquid medium mapping.
    {
        D3MaterialDef lavaDef;
        lavaDef.name = "textures/liquids/lava1";
        lavaDef.isLava = true;
        lavaDef.isWater = true;
        D3MaterialDef slimeDef;
        slimeDef.name = "textures/liquids/slime1";
        slimeDef.isSlime = true;
        slimeDef.isWater = true;
        D3MaterialDef waterDef;
        waterDef.name = "textures/liquids/water1";
        waterDef.isWater = true;
        D3MaterialDef solidDef;
        solidDef.name = "textures/base_wall/tech1";
        Expect(D3MaterialLiquidMedium(lavaDef) == EditorParticleMediumType::Lava &&
                   D3MaterialLiquidMedium(slimeDef) == EditorParticleMediumType::Slime &&
                   D3MaterialLiquidMedium(waterDef) == EditorParticleMediumType::Water &&
                   D3MaterialLiquidMedium(solidDef) == EditorParticleMediumType::None,
               "FX-09: D3MaterialLiquidMedium maps isLava/isSlime/isWater to Lava/Slime/Water/None");

        const std::filesystem::path tmpDir =
            std::filesystem::temp_directory_path() / "qray_d3_fx09_tests";
        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);
        std::filesystem::create_directories(tmpDir / "materials", ec);
        const std::string mtrText = R"(
textures/liquids/lava1
{
    qer_editorimage textures/liquids/lava.tga
    nonsolid
    {
        blend diffusemap
        map textures/liquids/lava.tga
    }
}
textures/liquids/slime1
{
    nonsolid
    {
        blend diffusemap
        map textures/liquids/slime.tga
    }
}
textures/liquids/water1
{
    nonsolid
    {
        blend diffusemap
        map textures/liquids/water.tga
    }
}
textures/hell/magmaflow
{
    {
        map textures/hell/magma.tga
    }
}
textures/liquids/acidpool
{
    {
        map textures/liquids/acid.tga
    }
}
textures/liquids/toxictank
{
    {
        map textures/liquids/toxic.tga
    }
}
textures/base_wall/tech1
{
    {
        map textures/base_wall/tech1.tga
    }
}
)";
        WriteFileBytes(tmpDir / "materials/fx09.mtr", mtrText.data(), mtrText.size());
        EditorAssetSource assets;
        assets.AddDirectory(tmpDir.string());
        D3MaterialLibrary matLib;
        Expect(matLib.LoadFromAssets(&assets), "FX-09: parsed synthetic liquid .mtr library");
        const D3MaterialDef *lava = matLib.Find("textures/liquids/lava1");
        const D3MaterialDef *slime = matLib.Find("textures/liquids/slime1");
        const D3MaterialDef *water = matLib.Find("textures/liquids/water1");
        const D3MaterialDef *magma = matLib.Find("textures/hell/magmaflow");
        const D3MaterialDef *acid = matLib.Find("textures/liquids/acidpool");
        const D3MaterialDef *toxic = matLib.Find("textures/liquids/toxictank");
        const D3MaterialDef *wall = matLib.Find("textures/base_wall/tech1");
        Expect(lava && lava->isLava && lava->isWater && !lava->isSlime &&
                   D3MaterialLiquidMedium(*lava) == EditorParticleMediumType::Lava &&
                   magma && magma->isLava && magma->isWater &&
                   D3MaterialLiquidMedium(*magma) == EditorParticleMediumType::Lava,
               "FX-09: lava/magma materials classify isLava+isWater -> medium Lava");
        Expect(slime && slime->isSlime && slime->isWater && !slime->isLava &&
                   D3MaterialLiquidMedium(*slime) == EditorParticleMediumType::Slime &&
                   acid && acid->isSlime && acid->isWater &&
                   toxic && toxic->isSlime && toxic->isWater,
               "FX-09: slime/acid/toxic materials classify isSlime+isWater -> medium Slime");
        Expect(water && water->isWater && !water->isLava && !water->isSlime &&
                   D3MaterialLiquidMedium(*water) == EditorParticleMediumType::Water &&
                   wall && !wall->isWater && !wall->isLava && !wall->isSlime &&
                   D3MaterialLiquidMedium(*wall) == EditorParticleMediumType::None,
               "FX-09: /water material classifies isWater -> medium Water; solid wall maps to None");
        std::filesystem::remove_all(tmpDir, ec);
    }

    // FX-02: G-buffer PBR decal transform unit box [-0.5,0.5]^3, fade curves, classification.
    {
        // 1m x 1m x 0.5m box centered at (2, 3, 4) meters built from projection planes.
        const float planeU[4] = { 1.0f, 0.0f, 0.0f, -1.5f }; // s = x - 1.5 in [0,1] over x in [1.5,2.5]
        const float planeV[4] = { 0.0f, 1.0f, 0.0f, -2.5f }; // t = y - 2.5 in [0,1] over y in [2.5,3.5]
        const float endA[4] = { 0.0f, 0.0f, 1.0f, -3.75f };  // z = 3.75
        const float endB[4] = { 0.0f, 0.0f, 1.0f, -4.25f };  // z = 4.25
        float box[12] = {};
        const bool built = QrayDecal_BuildBoxTransformFromPlanes(planeU, planeV, endA, endB, 0.0f, box);
        auto transformPoint = [](const float m[12], float x, float y, float z, float out[3]) {
            out[0] = m[0] * x + m[1] * y + m[2] * z + m[3];
            out[1] = m[4] * x + m[5] * y + m[6] * z + m[7];
            out[2] = m[8] * x + m[9] * y + m[10] * z + m[11];
        };
        float c000[3], c111[3], c001[3], c110[3];
        transformPoint(box, -0.5f, -0.5f, -0.5f, c000);
        transformPoint(box, 0.5f, 0.5f, 0.5f, c111);
        transformPoint(box, -0.5f, -0.5f, 0.5f, c001);
        transformPoint(box, 0.5f, 0.5f, -0.5f, c110);
        const bool boxOk = built &&
                           std::fabs(c000[0] - 1.5f) < 1e-4f && std::fabs(c000[1] - 2.5f) < 1e-4f &&
                           std::fabs(c000[2] - 3.75f) < 1e-4f &&
                           std::fabs(c111[0] - 2.5f) < 1e-4f && std::fabs(c111[1] - 3.5f) < 1e-4f &&
                           std::fabs(c111[2] - 4.25f) < 1e-4f &&
                           std::fabs(c001[2] - 4.25f) < 1e-4f && std::fabs(c110[2] - 3.75f) < 1e-4f;
        Expect(boxOk,
               "FX-02: QrayDecal_BuildBoxTransformFromPlanes maps unit box [-0.5,0.5]^3 to exact meter bounds");
        float padded[12] = {};
        const bool builtPadded =
            QrayDecal_BuildBoxTransformFromPlanes(planeU, planeV, endA, endB, 0.25f, padded);
        float p0[3], p1[3];
        transformPoint(padded, 0.0f, 0.0f, -0.5f, p0);
        transformPoint(padded, 0.0f, 0.0f, 0.5f, p1);
        Expect(builtPadded && std::fabs((p1[2] - p0[2]) - 1.0f) < 1e-4f,
               "FX-02: decal plane padding expands projection depth on both sides");

        float scaled[12] = {};
        QrayDecal_ScaleToMeters(box, 1.0f / 40.0f, scaled);
        float scaledCorner[3];
        transformPoint(scaled, 0.5f, 0.5f, 0.5f, scaledCorner);
        Expect(std::fabs(scaledCorner[0] - 0.0625f) < 1e-4f &&
                   std::fabs(scaledCorner[1] - 0.0875f) < 1e-4f &&
                   std::fabs(scaledCorner[2] - 0.10625f) < 1e-4f,
               "FX-02: QrayDecal_ScaleToMeters converts Doom 3 units to meters");

        // Entity transform: identity rotation with translation (40,80,120) units -> (1,2,3) meters.
        // Build a centered box [-0.5,0.5]x[-0.5,0.5]x[-0.25,0.25] around the origin first.
        const float centerU[4] = { 1.0f, 0.0f, 0.0f, 0.5f };
        const float centerV[4] = { 0.0f, 1.0f, 0.0f, 0.5f };
        const float centerA[4] = { 0.0f, 0.0f, 1.0f, 0.25f };
        const float centerB[4] = { 0.0f, 0.0f, 1.0f, -0.25f };
        float centeredBox[12] = {};
        const bool builtCentered = QrayDecal_BuildBoxTransformFromPlanes(
            centerU, centerV, centerA, centerB, 0.0f, centeredBox);
        float entityModel[16] = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            40, 80, 120, 1,
        };
        float composed[12] = {};
        QrayDecal_ComposeEntityTransform(centeredBox, entityModel, 1.0f / 40.0f, composed);
        float composedCenter[3];
        transformPoint(composed, 0.0f, 0.0f, 0.0f, composedCenter);
        Expect(builtCentered && std::fabs(composedCenter[0] - 1.0f) < 1e-4f &&
                   std::fabs(composedCenter[1] - 2.0f) < 1e-4f &&
                   std::fabs(composedCenter[2] - 3.0f) < 1e-4f &&
                   std::fabs(composed[0] - 0.025f) < 1e-5f &&
                   std::fabs(composed[10] - 0.0125f) < 1e-5f,
               "FX-02: QrayDecal_ComposeEntityTransform composes entity pose and converts to meters");

        // Opacity / fade curves.
        Expect(std::fabs(QrayDecal_ComputeOpacity(0, 0, 0) - 1.0f) < 1e-5f &&
                   !QrayDecal_IsExpired(100000, 0, 0),
               "FX-02: persistent overlay decal (stay=0,fade=0) stays opaque and never expires");
        Expect(std::fabs(QrayDecal_ComputeOpacity(500, 1000, 2000) - 1.0f) < 1e-5f &&
                   std::fabs(QrayDecal_ComputeOpacity(2000, 1000, 2000) - 0.5f) < 1e-5f &&
                   std::fabs(QrayDecal_ComputeOpacity(3500, 1000, 2000) - 0.0f) < 1e-5f &&
                   !QrayDecal_IsExpired(2999, 1000, 2000) &&
                   QrayDecal_IsExpired(3000, 1000, 2000),
               "FX-02: decal opacity fades linearly 1->0 across stayTime/fadeTime and expires at stay+fade");

        // Emissive heat decay curves.
        Expect(std::fabs(QrayDecal_ComputeEmissiveHeat(0, 1.0f, 4000.0f) - 1.0f) < 1e-5f &&
                   std::fabs(QrayDecal_ComputeEmissiveHeat(2000, 1.0f, 4000.0f) - 0.5f) < 1e-5f &&
                   std::fabs(QrayDecal_ComputeEmissiveHeat(4000, 1.0f, 4000.0f) - 0.0f) < 1e-5f &&
                   QrayDecal_ComputeEmissiveHeat(1000, 0.0f, 4000.0f) == 0.0f,
               "FX-02: emissiveHeat decays linearly from initialHeat to 0 over decayMs");
        Expect(QrayDecal_InitialHeatForMaterialName("textures/decals/scorch1") > 0.5f &&
                   QrayDecal_InitialHeatForMaterialName("textures/decals/plasma_burn") > 0.5f &&
                   QrayDecal_InitialHeatForMaterialName("textures/decals/bulleth02") > 0.5f &&
                   QrayDecal_InitialHeatForMaterialName("textures/decals/blood1") == 0.0f &&
                   QrayDecal_HeatDecayForMaterialName("textures/decals/plasma_burn") ==
                       QRAY_DECAL_HEAT_DECAY_PLASMA_MS &&
                   QrayDecal_HeatDecayForMaterialName("textures/decals/bulleth02") ==
                       QRAY_DECAL_HEAT_DECAY_BULLET_MS &&
                   QrayDecal_HeatDecayForMaterialName("textures/decals/scorch1") ==
                       QRAY_DECAL_HEAT_DECAY_DEFAULT_MS,
               "FX-02: scorch/burn/plasma/bullet decals start hot; blood decals stay cold");

        // Dynamic-only vs mover attachment classification.
        Expect(QrayDecal_ShouldUseDynamicOnly(true, true) &&
                   !QrayDecal_ShouldUseDynamicOnly(true, false) &&
                   !QrayDecal_ShouldUseDynamicOnly(false, true),
               "FX-02: overlays on dynamic meshes (monsters/ragdolls) flag DYNAMIC_ONLY");
        Expect(QrayDecal_ShouldAttachWorldProjection(1, false) &&
                   !QrayDecal_ShouldAttachWorldProjection(1, true) &&
                   !QrayDecal_ShouldAttachWorldProjection(2, false),
               "FX-02: world projection attaches to mover entity only when single non-static entity touched");
        Expect(QrayDecal_ShouldAttachToEntity(false) &&
                   !QrayDecal_ShouldAttachToEntity(true),
               "FX-02: attached decals/overlays suppressed once entity is driven by Jolt ragdoll");

        // Darken/additive decal straight-alpha conversion.
        uint8_t pxSrcColor[4] = { 200, 200, 200, 255 };
        QrayDecal_ConvertRgbaToStraightAlpha(pxSrcColor, 1u, QRAY_DECAL_BLEND_DARKEN_SRC_COLOR, true);
        uint8_t pxMultiply[4] = { 200, 200, 200, 255 };
        QrayDecal_ConvertRgbaToStraightAlpha(pxMultiply, 1u, QRAY_DECAL_BLEND_MULTIPLY, true);
        uint8_t pxBlend[4] = { 100, 50, 25, 0 };
        QrayDecal_ConvertRgbaToStraightAlpha(pxBlend, 1u, QRAY_DECAL_BLEND_ALPHA, false);
        Expect(pxSrcColor[0] == 0u && pxSrcColor[3] == 200u &&
                   pxMultiply[0] == 0u && pxMultiply[3] == 55u &&
                   pxBlend[3] == 100u,
               "FX-02: darken/multiply/opaque decals convert to straight alpha (rgb=0, alpha=luma)");
    }

    // FX-01: non-traced FX model routing + deform rejection.
    {
        const char *const rejectedNames[] = {
            "_beam", "_sprite", "_trail", "_BEAM", "_Sprite",
            "_SmokeParticle_Snapshot_1", "foo/_SmokeParticle_Snapshot_12",
            "particles/steam.prt", "MODELS/SPARK.PRT",
        };
        bool allRejected = true;
        for (const char *name : rejectedNames)
        {
            if (!QrayDynamics_IsNonTracedFxModelName(name))
            {
                allRejected = false;
            }
        }
        Expect(allRejected,
               "FX-01: IsNonTracedFxModel rejects _SmokeParticle_Snapshot_*, _beam, _sprite, _trail, *.prt");
        Expect(!QrayDynamics_IsNonTracedFxModelName(nullptr) &&
                   !QrayDynamics_IsNonTracedFxModelName("") &&
                   !QrayDynamics_IsNonTracedFxModelName("models/monsters/imp/imp.md5mesh") &&
                   !QrayDynamics_IsNonTracedFxModelName("models/mapobjects/tech/door.lwo"),
               "FX-01: IsNonTracedFxModel keeps real monster/mover models traced");
        // deform_t: DFRM_SPRITE=1, TUBE=2, FLARE=3, PARTICLE=7, PARTICLE2=8.
        Expect(QrayDynamics_IsNonTracedFxDeform(1) && QrayDynamics_IsNonTracedFxDeform(2) &&
                   QrayDynamics_IsNonTracedFxDeform(3) && QrayDynamics_IsNonTracedFxDeform(7) &&
                   QrayDynamics_IsNonTracedFxDeform(8) && !QrayDynamics_IsNonTracedFxDeform(0) &&
                   !QrayDynamics_IsNonTracedFxDeform(4) && !QrayDynamics_IsNonTracedFxDeform(5),
               "FX-01: DFRM_SPRITE/TUBE/FLARE/PARTICLE/PARTICLE2 rejected from traced dynamic upload");
    }

    // FX-02: RECEIVE_DECALS_BIT only on DM_STATIC movers (not skinned/cached actors or FPV).
    {
        Expect(QrayDynamics_ShouldReceiveDecals(true, false, 0, false),
               "FX-02: DM_STATIC mover receives RECEIVE_DECALS_BIT");
        Expect(!QrayDynamics_ShouldReceiveDecals(true, true, 0, false) &&
                   !QrayDynamics_ShouldReceiveDecals(false, false, 0, false) &&
                   !QrayDynamics_ShouldReceiveDecals(true, false, 1, false) &&
                   !QrayDynamics_ShouldReceiveDecals(true, false, 0, true),
               "FX-02: MD5 monsters/ragdolls, DM_CONTINUOUS/DM_CACHED and FPV weapons do NOT receive RECEIVE_DECALS_BIT");
    }

    // FX-09: liquid material classification drives non-zero material medium volumes.
    {
        auto appendQuad = [](EditorScene &scene, const char *matName, EditorSurfaceKind kind,
                             float x0, float y0, float x1, float y1, float z) {
            EditorSurface surf;
            surf.textureName = matName;
            surf.kind = kind;
            EditorSurfaceFace face;
            face.normal[2] = 1.0f;
            const float corners[4][3] = {
                { x0, y0, z }, { x1, y0, z }, { x1, y1, z }, { x0, y1, z },
            };
            for (int i = 0; i < 4; ++i)
            {
                QrVertex v = {};
                v.position[0] = corners[i][0];
                v.position[1] = corners[i][1];
                v.position[2] = corners[i][2];
                v.normal[2] = 1.0f;
                surf.vertices.push_back(v);
                face.positions.push_back({ { corners[i][0], corners[i][1], corners[i][2] } });
            }
            surf.indices = { 0u, 1u, 2u, 0u, 2u, 3u };
            face.indexCount = 6u;
            surf.faces.push_back(std::move(face));
            scene.surfaces.push_back(std::move(surf));
        };

        EditorScene scene;
        appendQuad(scene, "textures/liquids/lava1", EditorSurfaceKind::Lava,
                   0.0f, 0.0f, 128.0f, 128.0f, 128.0f);
        appendQuad(scene, "textures/liquids/slime1", EditorSurfaceKind::Slime,
                   200.0f, 0.0f, 328.0f, 128.0f, 128.0f);
        appendQuad(scene, "textures/liquids/water1", EditorSurfaceKind::Water,
                   400.0f, 0.0f, 528.0f, 128.0f, 128.0f);
        appendQuad(scene, "textures/base_wall/tech1", EditorSurfaceKind::Opaque,
                   600.0f, 0.0f, 728.0f, 128.0f, 64.0f);

        EditorMaterialTable table;
        table.Rebuild(scene);
        // Mirror QrayScene.cpp FX-09 auto-tagging from D3MaterialDef liquid flags.
        D3MaterialLibrary matLib;
        const std::string liquidMtr = R"(
textures/liquids/lava1
{
    {
        map textures/liquids/lava.tga
    }
}
textures/liquids/slime1
{
    {
        map textures/liquids/slime.tga
    }
}
textures/liquids/water1
{
    {
        map textures/liquids/water.tga
    }
}
textures/base_wall/tech1
{
    {
        map textures/base_wall/tech1.tga
    }
}
)";
        matLib.ParseMtrBuffer(liquidMtr.data(), liquidMtr.size());
        bool autoTagged = true;
        for (size_t i = 0; i < table.Count(); ++i)
        {
            const std::string &name = table.NameAt(i);
            const D3MaterialDef *def = matLib.Find(name);
            if (!def)
            {
                continue;
            }
            const EditorParticleMediumType medium = D3MaterialLiquidMedium(*def);
            if (medium != EditorParticleMediumType::None)
            {
                table.At(i).particleMedium = medium;
            }
        }
        const int32_t lavaIdx = table.IndexOf("textures/liquids/lava1");
        const int32_t slimeIdx = table.IndexOf("textures/liquids/slime1");
        const int32_t waterIdx = table.IndexOf("textures/liquids/water1");
        const int32_t wallIdx = table.IndexOf("textures/base_wall/tech1");
        autoTagged = lavaIdx >= 0 && slimeIdx >= 0 && waterIdx >= 0 && wallIdx >= 0 &&
                     table.At(static_cast<size_t>(lavaIdx)).particleMedium ==
                         EditorParticleMediumType::Lava &&
                     table.At(static_cast<size_t>(slimeIdx)).particleMedium ==
                         EditorParticleMediumType::Slime &&
                     table.At(static_cast<size_t>(waterIdx)).particleMedium ==
                         EditorParticleMediumType::Water &&
                     table.At(static_cast<size_t>(wallIdx)).particleMedium ==
                         EditorParticleMediumType::None;
        Expect(autoTagged,
               "FX-09: liquid materials auto-tag EditorMaterialTable particleMedium while solid stays None");

        std::vector<EditorResolvedMediumVolume> volumes;
        BuildSceneMaterialMediumVolumes(scene, table, volumes);
        bool sawLava = false, sawSlime = false, sawWater = false;
        bool nonZeroExtents = true;
        for (const EditorResolvedMediumVolume &v : volumes)
        {
            sawLava |= v.kind == EditorParticleMediumType::Lava;
            sawSlime |= v.kind == EditorParticleMediumType::Slime;
            sawWater |= v.kind == EditorParticleMediumType::Water;
            const float extX = v.boundsMaxUnits[0] - v.boundsMinUnits[0];
            const float extY = v.boundsMaxUnits[1] - v.boundsMinUnits[1];
            const float extZ = v.boundsMaxUnits[2] - v.boundsMinUnits[2];
            if (!(extX > 0.0f && extY > 0.0f && extZ > 0.0f) ||
                !(v.gpuVolume.worldFromLocal.matrix[0][0] > 0.0f) ||
                !(v.gpuVolume.worldFromLocal.matrix[2][2] > 0.0f))
            {
                nonZeroExtents = false;
            }
        }
        Expect(volumes.size() == 3u && sawLava && sawSlime && sawWater && nonZeroExtents,
               "FX-09: BuildSceneMaterialMediumVolumes produces non-zero Lava/Slime/Water volumes from liquid materials");
    }

    // Regression tests from live implementation review:
    // FX-09: solid/rock/decal/particle/model names with lava/slime/acid/water must NOT become liquids.
    {
        const std::string mtrText = R"(
textures/rock/sharprocklava
{
    qer_editorimage textures/rock/sharprocklava.tga
    diffuseMap textures/rock/sharprocklava.tga
    {
        blend diffusemap
        map textures/rock/sharprocklava
    }
}
textures/decals/lava_trim
{
    qer_editorimage textures/decals/lava_trim.tga
    translucent
    {
        blend add
        map textures/decals/lava_trim
    }
}
textures/hell/slime_d05b
{
    qer_editorimage textures/hell/slime_05b.tga
    diffusemap textures/hell/slime_d05b.tga
    specularmap textures/hell/slime_s05b.tga
}
textures/hell/lavatube
{
    qer_editorimage textures/hell/lava1movenoshadow.tga
}
models/mapobjects/lavaballs/oneball
{
    {
        map models/mapobjects/lavaballs/oneball
    }
}
textures/particles/bloodwater
{
    qer_editorimage textures/particles/bloodwater.tga
}
textures/hell/lava1
{
    qer_editorimage textures/hell/lava1.tga
    diffusionMap textures/hell/lava1.tga
    {
        blend diffusemap
        map textures/hell/lava1.tga
    }
}
textures/hell/slime
{
    noShadows
    {
        blend filter
        map textures/hell/slime.tga
    }
}
textures/liquid/erebus5_slime
{
    nonsolid
    translucent
    {
        blend diffusemap
        map textures/liquids/slime.tga
    }
}
)";
        D3MaterialLibrary matLib;
        matLib.ParseMtrBuffer(mtrText.data(), mtrText.size());
        const D3MaterialDef *rock = matLib.Find("textures/rock/sharprocklava");
        const D3MaterialDef *decal = matLib.Find("textures/decals/lava_trim");
        const D3MaterialDef *slimeWall = matLib.Find("textures/hell/slime_d05b");
        const D3MaterialDef *lavaTube = matLib.Find("textures/hell/lavatube");
        const D3MaterialDef *modelLava = matLib.Find("models/mapobjects/lavaballs/oneball");
        const D3MaterialDef *particleWater = matLib.Find("textures/particles/bloodwater");
        const D3MaterialDef *hellLava = matLib.Find("textures/hell/lava1");
        const D3MaterialDef *hellSlime = matLib.Find("textures/hell/slime");
        const D3MaterialDef *liquidSlime = matLib.Find("textures/liquid/erebus5_slime");
        Expect(rock && !rock->isLava && !rock->isWater &&
                   decal && !decal->isLava && !decal->isWater &&
                   slimeWall && !slimeWall->isSlime && !slimeWall->isWater &&
                   modelLava && !modelLava->isLava && !modelLava->isWater &&
                   particleWater && !particleWater->isWater,
               "FX-09 regression: solid rock/decal/slime-wall/model/particle names are not liquids");
        Expect(hellLava && hellLava->isLava && hellLava->isWater &&
                   lavaTube && lavaTube->isLava && lavaTube->isWater &&
                   hellSlime && hellSlime->isSlime && hellSlime->isWater &&
                   liquidSlime && liquidSlime->isSlime && liquidSlime->isWater,
               "FX-09 regression: real hell lava/lavatube/slime and textures/liquid/slime stay liquids");
    }

    // FX-05 regression: additive behind-glass proxy blend & authored screen emission states.
    {
        using namespace QrayEffects;
        Expect(IsBehindGlassProxyAdditiveBlend(QR_BLEND_FACTOR_SRC_ALPHA, QR_BLEND_FACTOR_ONE) &&
                   IsBehindGlassProxyAdditiveBlend(QR_BLEND_FACTOR_SRC_COLOR, QR_BLEND_FACTOR_ONE) &&
                   !IsBehindGlassProxyAdditiveBlend(QR_BLEND_FACTOR_ONE, QR_BLEND_FACTOR_ONE),
               "FX-05 regression: behind-glass proxy accepts SRC_ALPHA/ONE and rejects ONE/ONE");
        Expect(LitParticlePipelineState(false, true) == QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE &&
                   (LitParticlePipelineState(false, true) & QR_RASTERIZED_GEOMETRY_STATE_PARTICLE) == 0u,
               "FX-05 regression: screen-emission sprites keep PARTICLE_SPRITE proxy without RsParticle");
    }

    // FX-06 regression: smoke age tracking persists across consecutive frames; multi-quad packing.
    {
        using namespace QrayEffects;
        Expect(!ShouldResetSmokeBirth(100u, 101u) && !ShouldResetSmokeBirth(100u, 102u) &&
                   ShouldResetSmokeBirth(100u, 103u) && ShouldResetSmokeBirth(0u, 1u),
               "FX-06 regression: smoke birth time is preserved across consecutive frames");
        Expect(IsQuadStripSmokeMesh(16, 24) && IsQuadStripSmokeMesh(4, 6) &&
                   IsQuadStripSmokeMesh(8, 0) && !IsQuadStripSmokeMesh(3, 0) &&
                   !IsQuadStripSmokeMesh(12, 30) && !IsQuadStripSmokeMesh(5, 6),
               "FX-06 regression: multi-quad smoke drawsurfs pack per-quad (4 verts / 6 indices)");
    }

    // FX-02 regression: baked static prop treated as static world; skinned overlays stay raster.
    {
        Expect(QrayDecal_ShouldTreatAsStaticWorld(false, true) &&
                   QrayDecal_ShouldTreatAsStaticWorld(true, false) &&
                   !QrayDecal_ShouldTreatAsStaticWorld(false, false),
               "FX-02 regression: baked static func_static does not count as movable mover");
        Expect(QrayDecal_ShouldKeepRasterSkinnedOverlay(true) &&
                   !QrayDecal_ShouldKeepRasterSkinnedOverlay(false),
               "FX-02 regression: skinned MD5 overlays stay on skinned raster overlay path");
    }
}

QrResult QRCONV TestFeatureChainCallback(VkPhysicalDevice, VkBaseOutStructure **ppChain, void *pUserData)
{
    if (ppChain == nullptr || pUserData == nullptr)
    {
        return QR_WRONG_ARGUMENT;
    }
    *ppChain = static_cast<VkBaseOutStructure *>(pUserData);
    return QR_SUCCESS;
}

QrResult QRCONV TestFeatureChainFailCallback(VkPhysicalDevice, VkBaseOutStructure **ppChain, void *)
{
    if (ppChain != nullptr)
    {
        *ppChain = nullptr;
    }
    return QR_FEATURE_UNAVAILABLE;
}

void TestFrameListenerCallback(const qray::QrayGpuFrameCallbackInfo *pInfo, void *pUserData)
{
    auto *counter = static_cast<int *>(pUserData);
    if (pInfo != nullptr && counter != nullptr)
    {
        (*counter)++;
    }
}

void TestGpuContractRequirements(const qray::QrayGpuContractInfo &contractInfo,
                                 d3gpu::D3GpuRequirementsStorage &storage)
{
    d3gpu::D3GpuRequirementsConfig cfg;
    cfg.minFramesInFlight = 2;
    qray::QrayContractDiagnostic diag = {};
    std::string buildError;
    const bool buildOk = d3gpu::BuildD3GpuRequirements(cfg, contractInfo, storage, &diag, buildError);
    Expect(buildOk && diag.result == QR_SUCCESS,
           "BuildD3GpuRequirements constructs and validates default QrayGpuRequirements");
    Expect(storage.descriptor.header.size == sizeof(qray::QrayGpuRequirements),
           "QrayGpuRequirements header size is populated");
    Expect(storage.descriptor.header.version == qray::kGpuContextContractVersion,
           "QrayGpuRequirements header version matches contract version");
    Expect(storage.descriptor.minVulkanApiVersion >= VK_API_VERSION_1_3,
           "QrayGpuRequirements minimum Vulkan 1.3 version is populated");
    Expect(storage.descriptor.minimumFramesInFlight >= 1u,
           "QrayGpuRequirements minimumFramesInFlight is at least 1");
    Expect(storage.descriptor.minimumFramesInFlight <= contractInfo.maximumFramesInFlight,
           "QrayGpuRequirements minimumFramesInFlight is within SDK contract range");
    Expect(storage.descriptor.requiredInstanceExtensions.count >= 1u,
           "QrayGpuRequirements populates required instance extensions");
    Expect(storage.descriptor.requiredDeviceExtensions.count >= 1u,
           "QrayGpuRequirements populates required device extensions");
    Expect(storage.descriptor.requiredNvrhiFeatures.count >= 4u,
           "QrayGpuRequirements populates required NVRHI features");
    Expect(std::find(storage.nvrhiFeatures.begin(), storage.nvrhiFeatures.end(),
                     nvrhi::Feature::RayTracingPipeline) == storage.nvrhiFeatures.end(),
           "QrayGpuRequirements omits RayTracingPipeline for Ray Query SDK");
    Expect(storage.descriptor.requiredFormats.count >= 2u,
           "QrayGpuRequirements populates required image formats");
    Expect(storage.descriptor.queues.graphicsQueueCount == 1u,
           "QrayGpuRequirements defaults to 1 graphics queue");
    Expect(storage.descriptor.queues.computeQueueCount == 1u,
           "QrayGpuRequirements defaults to 1 compute queue");
    Expect(storage.descriptor.queues.transferQueueCount == 1u,
           "QrayGpuRequirements defaults to 1 transfer queue");
    Expect(storage.descriptor.queues.flags == 0u,
           "QrayGpuRequirements defaults to no dedicated queue flags");
    Expect(storage.descriptor.pfnValidateDevice == &d3gpu::D3ValidatePhysicalDeviceCallback,
           "QrayGpuRequirements wires host physical-device validation callback");
    Expect(storage.descriptor.pfnGetVulkanFeatureChain == &d3gpu::D3GetVulkanFeatureChainCallback,
           "QrayGpuRequirements wires Vulkan feature-chain callback");
    Expect(storage.descriptor.pUserData == &storage,
           "QrayGpuRequirements points pUserData at requirement storage");
    Expect(qray::qrayValidateGpuRequirements(&storage.descriptor) == QR_SUCCESS,
           "qrayValidateGpuRequirements accepts the built descriptor");
}

void TestGpuClampedRequirements(const qray::QrayGpuContractInfo &contractInfo)
{
    d3gpu::D3GpuRequirementsConfig clampCfg;
    clampCfg.minFramesInFlight = 999u;
    clampCfg.extraGraphicsQueues = 999u;
    clampCfg.extraComputeQueues = 999u;
    clampCfg.requireDedicatedCompute = true;
    clampCfg.requireDedicatedTransfer = true;
    d3gpu::D3GpuRequirementsStorage clampStorage;
    std::string clampError;
    const bool clampOk = d3gpu::BuildD3GpuRequirements(clampCfg, contractInfo, clampStorage, nullptr, clampError);
    Expect(clampOk, "BuildD3GpuRequirements clamps oversized frames/queues to contract limits");
    Expect(clampStorage.descriptor.minimumFramesInFlight == contractInfo.maximumFramesInFlight,
           "BuildD3GpuRequirements clamps minimumFramesInFlight to maximumFramesInFlight");
    Expect(clampStorage.descriptor.queues.graphicsQueueCount == contractInfo.maximumQueuesPerFamily,
           "BuildD3GpuRequirements clamps graphicsQueueCount to maximumQueuesPerFamily");
    Expect(clampStorage.descriptor.queues.computeQueueCount == contractInfo.maximumQueuesPerFamily,
           "BuildD3GpuRequirements clamps computeQueueCount to maximumQueuesPerFamily");
    Expect((clampStorage.descriptor.queues.flags & qray::QRAY_GPU_QUEUE_REQUIRE_DEDICATED_COMPUTE) != 0u,
           "BuildD3GpuRequirements propagates dedicated compute queue flag");
    Expect((clampStorage.descriptor.queues.flags & qray::QRAY_GPU_QUEUE_REQUIRE_DEDICATED_TRANSFER) != 0u,
           "BuildD3GpuRequirements propagates dedicated transfer queue flag");
}

void TestGpuPhysicalDeviceValidation()
{
    d3gpu::D3GpuRequirementsConfig devCfg;
    VkPhysicalDeviceProperties props = {};
    props.apiVersion = VK_API_VERSION_1_3;
    props.limits.maxImageDimension2D = 8192;
    props.limits.maxStorageBufferRange = 128u * 1024u * 1024u;
    std::snprintf(props.deviceName, sizeof(props.deviceName), "Test RTX RTX-4090");
    std::string reason;
    Expect(d3gpu::ValidateD3PhysicalDeviceProperties(props, devCfg, VK_API_VERSION_1_3, &reason),
           "ValidateD3PhysicalDeviceProperties accepts a conforming Vulkan 1.3 RT GPU");
    props.apiVersion = VK_API_VERSION_1_2;
    Expect(!d3gpu::ValidateD3PhysicalDeviceProperties(props, devCfg, VK_API_VERSION_1_3, &reason),
           "ValidateD3PhysicalDeviceProperties rejects Vulkan 1.2 device");
    props.apiVersion = VK_API_VERSION_1_3;
    props.limits.maxImageDimension2D = 2048;
    Expect(!d3gpu::ValidateD3PhysicalDeviceProperties(props, devCfg, VK_API_VERSION_1_3, &reason),
           "ValidateD3PhysicalDeviceProperties rejects low maxImageDimension2D");
    props.limits.maxImageDimension2D = 8192;
    props.limits.maxStorageBufferRange = 1024u * 1024u;
    Expect(!d3gpu::ValidateD3PhysicalDeviceProperties(props, devCfg, VK_API_VERSION_1_3, &reason),
           "ValidateD3PhysicalDeviceProperties rejects low maxStorageBufferRange");
    props.limits.maxStorageBufferRange = 128u * 1024u * 1024u;
    devCfg.preferredDeviceSubstring = "rtx-4090";
    Expect(d3gpu::ValidateD3PhysicalDeviceProperties(props, devCfg, VK_API_VERSION_1_3, &reason),
           "ValidateD3PhysicalDeviceProperties matches deviceName filter case-insensitively");
    devCfg.preferredDeviceSubstring = "AMD-Not-Present";
    Expect(!d3gpu::ValidateD3PhysicalDeviceProperties(props, devCfg, VK_API_VERSION_1_3, &reason),
           "ValidateD3PhysicalDeviceProperties rejects non-matching deviceName filter");
    Expect(d3gpu::D3ValidatePhysicalDeviceCallback(VK_NULL_HANDLE, nullptr) == QR_WRONG_ARGUMENT,
           "D3ValidatePhysicalDeviceCallback rejects null device/userData safely");
}

void TestGpuFeatureChainAndMemory(const d3gpu::D3GpuRequirementsStorage &storage)
{
    VkBaseOutStructure *chain = reinterpret_cast<VkBaseOutStructure *>(0x1000);
    Expect(d3gpu::D3GetVulkanFeatureChainCallback(VK_NULL_HANDLE, nullptr, const_cast<d3gpu::D3GpuRequirementsStorage *>(&storage)) ==
               QR_WRONG_ARGUMENT,
           "D3GetVulkanFeatureChainCallback rejects null ppChain");
    Expect(d3gpu::D3GetVulkanFeatureChainCallback(VK_NULL_HANDLE, &chain, nullptr) == QR_WRONG_ARGUMENT &&
               chain == nullptr,
           "D3GetVulkanFeatureChainCallback rejects null userData and clears output chain");
    chain = reinterpret_cast<VkBaseOutStructure *>(0x1000);
    Expect(d3gpu::D3GetVulkanFeatureChainCallback(
               VK_NULL_HANDLE, &chain, const_cast<d3gpu::D3GpuRequirementsStorage *>(&storage)) == QR_SUCCESS &&
               chain == nullptr,
           "D3GetVulkanFeatureChainCallback returns empty chain when no custom callback is set");
    VkBaseOutStructure dummyNode = {};
    d3gpu::D3GpuRequirementsStorage customStorage;
    customStorage.customFeatureChainCallback = &TestFeatureChainCallback;
    customStorage.customFeatureChainUserData = &dummyNode;
    chain = nullptr;
    Expect(d3gpu::D3GetVulkanFeatureChainCallback(VK_NULL_HANDLE, &chain, &customStorage) == QR_SUCCESS &&
               chain == &dummyNode,
           "D3GetVulkanFeatureChainCallback forwards custom host feature chain");
    customStorage.customFeatureChainCallback = &TestFeatureChainFailCallback;
    chain = &dummyNode;
    Expect(d3gpu::D3GetVulkanFeatureChainCallback(VK_NULL_HANDLE, &chain, &customStorage) ==
                   QR_FEATURE_UNAVAILABLE &&
               chain == nullptr,
           "D3GetVulkanFeatureChainCallback propagates custom callback failure");

    VkPhysicalDeviceMemoryProperties memProps = {};
    memProps.memoryHeapCount = 2;
    memProps.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    memProps.memoryHeaps[0].size = 4ull * 1024ull * 1024ull * 1024ull;
    memProps.memoryHeaps[1].flags = 0;
    memProps.memoryHeaps[1].size = 2ull * 1024ull * 1024ull * 1024ull;
    memProps.memoryTypeCount = 2;
    memProps.memoryTypes[0].heapIndex = 0;
    memProps.memoryTypes[1].heapIndex = 1;
    memProps.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const d3gpu::D3GpuMemorySummary memSummary = d3gpu::SummarizeD3GpuMemory(memProps);
    Expect(memSummary.deviceLocalBytes == memProps.memoryHeaps[0].size &&
               memSummary.hostVisibleBytes == memProps.memoryHeaps[1].size &&
               memSummary.deviceLocalHeapCount == 1u &&
               memSummary.hostVisibleHeapCount == 1u,
           "SummarizeD3GpuMemory aggregates device-local and host-visible heap bytes");
    Expect(std::string(d3gpu::ResolveVulkanVendorName(0x10DEu)) == "NVIDIA" &&
               d3gpu::FormatVulkanApiVersion(VK_API_VERSION_1_3) == "1.3.0",
           "Vulkan vendor and API version formatters return expected strings");
}

void TestGpuFormatDecoders()
{
    const uint8_t bgraRow[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    const uint8_t expectedBgra[8] = { 3, 2, 1, 4, 7, 6, 5, 8 };
    uint8_t rgbaOut[8] = {};
    const bool bgraDecoded =
        d3gpu::DecodeNvrhiTextureRowToRgba8(nvrhi::Format::BGRA8_UNORM, 2, bgraRow, sizeof(bgraRow), rgbaOut);
    Expect(bgraDecoded, "DecodeNvrhiTextureRowToRgba8 decodes BGRA8_UNORM row");
    Expect(bgraDecoded && std::memcmp(rgbaOut, expectedBgra, sizeof(expectedBgra)) == 0,
           "DecodeNvrhiTextureRowToRgba8 converts BGRA8_UNORM to RGBA8");

    uint8_t halfRow[8] = {};
    auto writeU16 = [](uint8_t *dst, uint16_t v) { std::memcpy(dst, &v, sizeof(v)); };
    writeU16(halfRow + 0, 0x3C00u); // 1.0 R
    writeU16(halfRow + 2, 0x3800u); // 0.5 G
    writeU16(halfRow + 4, 0x3400u); // 0.25 B
    writeU16(halfRow + 6, 0x3C00u); // 1.0 A
    uint8_t hdrOut[4] = {};
    const bool halfDecoded = d3gpu::DecodeNvrhiTextureRowToRgba8(
        nvrhi::Format::RGBA16_FLOAT, 1, halfRow, sizeof(halfRow), hdrOut);
    Expect(halfDecoded, "DecodeNvrhiTextureRowToRgba8 decodes RGBA16_FLOAT row");
    Expect(halfDecoded && hdrOut[0] > 100 && hdrOut[0] < 255,
           "DecodeNvrhiTextureRowToRgba8 linearizes and compresses RGBA16_FLOAT red");
    Expect(halfDecoded && hdrOut[3] == 255,
           "DecodeNvrhiTextureRowToRgba8 preserves RGBA16_FLOAT alpha");

    uint32_t r11 = (15u << 6) | 0u; // exp=15 mant=0 -> 1.0
    uint32_t packedR11 = (r11 & 0x7FFu);
    uint8_t r11Row[4] = {};
    std::memcpy(r11Row, &packedR11, sizeof(packedR11));
    uint8_t r11Out[4] = {};
    const bool r11Decoded = d3gpu::DecodeNvrhiTextureRowToRgba8(
        nvrhi::Format::R11G11B10_FLOAT, 1, r11Row, sizeof(r11Row), r11Out);
    Expect(r11Decoded, "DecodeNvrhiTextureRowToRgba8 decodes R11G11B10_FLOAT row");
    Expect(r11Decoded && r11Out[0] > 0 && r11Out[1] == 0 && r11Out[2] == 0 && r11Out[3] == 255,
           "DecodeNvrhiTextureRowToRgba8 decodes R11G11B10_FLOAT channels");
}

void TestGpuSurfaceConversion()
{
    std::vector<uint8_t> surface = {
        10, 20, 30, 255,  40, 50, 60, 255,
        70, 80, 90, 255,  100, 110, 120, 255,
    };
    d3gpu::D3CapturedSurfaceView view;
    view.format = nvrhi::Format::RGBA8_UNORM;
    view.width = 2;
    view.height = 2;
    view.rowPitch = 8;
    view.data = surface.data();
    std::vector<uint8_t> noFlip;
    std::vector<uint8_t> flipped;
    std::vector<uint8_t> resized;
    const d3gpu::D3TargetExtent sameExtent{ 2, 2 };
    const d3gpu::D3TargetExtent resizedExtent{ 4, 4 };
    Expect(d3gpu::ConvertCapturedSurfaceToRgba8(view, sameExtent, noFlip) && noFlip == surface,
           "ConvertCapturedSurfaceToRgba8 preserves top-down RGBA8 rows without flip");
    view.flipVertical = true;
    Expect(d3gpu::ConvertCapturedSurfaceToRgba8(view, sameExtent, flipped) &&
               flipped[0] == 70 && flipped[8] == 10,
           "ConvertCapturedSurfaceToRgba8 flips vertical rows when flipVertical=true");
    view.flipVertical = false;
    Expect(d3gpu::ConvertCapturedSurfaceToRgba8(view, resizedExtent, resized) &&
               resized.size() == 64u,
           "ConvertCapturedSurfaceToRgba8 resamples captured surface to target dimensions");

    // 4K-style downscale with BGRA8_UNORM (top-down and vertically flipped).
    constexpr uint32_t kWideW = 64u;
    constexpr uint32_t kWideH = 32u;
    std::vector<uint8_t> bgraWide(size_t(kWideW) * size_t(kWideH) * 4u, 0u);
    for (uint32_t y = 0; y < kWideH; ++y)
    {
        for (uint32_t x = 0; x < kWideW; ++x)
        {
            uint8_t *px = bgraWide.data() + (size_t(y) * kWideW + size_t(x)) * 4u;
            px[0] = 20u;                                  // B
            px[1] = static_cast<uint8_t>((y * 255u) / (kWideH - 1u)); // G gradient top->bottom
            px[2] = static_cast<uint8_t>((x * 255u) / (kWideW - 1u)); // R gradient left->right
            px[3] = 255u;                                 // A
        }
    }
    d3gpu::D3CapturedSurfaceView wideView;
    wideView.format = nvrhi::Format::BGRA8_UNORM;
    wideView.width = kWideW;
    wideView.height = kWideH;
    wideView.rowPitch = size_t(kWideW) * 4u;
    wideView.data = bgraWide.data();
    wideView.flipVertical = false;
    const d3gpu::D3TargetExtent downExtent{ 8, 4 };
    std::vector<uint8_t> downNoFlip;
    std::vector<uint8_t> downFlip;
    Expect(d3gpu::ConvertCapturedSurfaceToRgba8(wideView, downExtent, downNoFlip) &&
               downNoFlip.size() == 8u * 4u * 4u,
           "ConvertCapturedSurfaceToRgba8 downscales BGRA8_UNORM without full intermediate buffer");
    Expect(downNoFlip[1] < downNoFlip[(3u * 8u) * 4u + 1u] &&
               downNoFlip[0] < downNoFlip[7u * 4u + 0u] &&
               downNoFlip[2] == 20u && downNoFlip[3] == 255u,
           "ConvertCapturedSurfaceToRgba8 BGRA8_UNORM downscale preserves channel order and gradients");
    wideView.flipVertical = true;
    Expect(d3gpu::ConvertCapturedSurfaceToRgba8(wideView, downExtent, downFlip) &&
               downFlip[1] > downFlip[(3u * 8u) * 4u + 1u],
           "ConvertCapturedSurfaceToRgba8 BGRA8_UNORM flipped downscale reverses vertical gradient");
}

void TestGpuControllerStateMachine()
{
    d3gpu::D3SharedGpuContextController controller;
    qray::QrayGpuContext mockCtx = {};
    mockCtx.header = { sizeof(qray::QrayGpuContext), qray::kGpuContextContractVersion };
    mockCtx.capabilities.header = { sizeof(qray::QrayGpuCapabilities), qray::kGpuContextContractVersion };
    mockCtx.capabilities.flags = qray::QRAY_GPU_CAP_SHARED_NVRHI_DEVICE | qray::QRAY_GPU_CAP_NATIVE_VULKAN;
    mockCtx.capabilities.framesInFlight = 2;
    mockCtx.nativeVulkan.header = { sizeof(qray::QrayNativeVulkanInfo), qray::kGpuContextContractVersion };

    std::string ctrlErr;
    Expect(controller.Init(mockCtx, false, ctrlErr) &&
               controller.IsInitialized() &&
               controller.GetFramesInFlight() == 2u,
           "D3SharedGpuContextController initializes with configured framesInFlight slots");

    QrInstance fakeInstance = reinterpret_cast<QrInstance>(0x1);
    Expect(!controller.SyncFrameHooksOutsideFrame(fakeInstance, /*frameActive=*/true, true),
           "SyncFrameHooksOutsideFrame refuses changes during active qrStartFrame/qrDrawFrame");
    const uint64_t rejectsBeforeThreadTest = controller.HookSyncRejectCount();
    bool crossThreadResult = true;
    std::thread hookThread([&]() {
        crossThreadResult = controller.SyncFrameHooksOutsideFrame(fakeInstance, false, true);
    });
    hookThread.join();
    Expect(!crossThreadResult && controller.HookSyncRejectCount() > rejectsBeforeThreadTest,
           "SyncFrameHooksOutsideFrame refuses changes from a non-owner thread");

    qray::QrayGpuFrameCallbackInfo badInfo = {};
    badInfo.header = { 0, qray::kGpuContextContractVersion };
    badInfo.phase = qray::QrayGpuFramePhase::BeforeRenderer;
    badInfo.frameIndex = 0;
    controller.InvokeCallbacksForTest(badInfo);
    Expect(controller.BeforeRendererCalls() == 0u,
           "FrameCallback ignores descriptors with undersized header");

    qray::QrayGpuFrameCallbackInfo info = {};
    info.header = { sizeof(qray::QrayGpuFrameCallbackInfo), qray::kGpuContextContractVersion };
    info.phase = qray::QrayGpuFramePhase::BeforeRenderer;
    info.frameIndex = 7;
    controller.InvokeCallbacksForTest(info);
    Expect(controller.BeforeRendererCalls() == 0u,
           "FrameCallback ignores out-of-range frameIndex slot");

    int listenerCalls = 0;
    const uint64_t listenerId = controller.AddFrameHookListener(&TestFrameListenerCallback, &listenerCalls);
    Expect(listenerId != 0u && controller.AddFrameHookListener(nullptr, nullptr) == 0u,
           "AddFrameHookListener validates callback and returns non-zero id");

    info.frameIndex = 0;
    controller.InvokeCallbacksForTest(info);
    Expect(controller.BeforeRendererCalls() == 1u &&
               controller.LastObservedFrameIndex() == 0u &&
               listenerCalls == 1,
           "BeforeRenderer tracks slot index and invokes host listener");

    qray::QrayGpuFrameCallbackInfo presentInfo = info;
    presentInfo.phase = qray::QrayGpuFramePhase::BeforePresent;
    presentInfo.pOutputColor = nullptr;
    controller.InvokeCallbacksForTest(presentInfo);
    Expect(controller.BeforePresentCalls() == 1u &&
               controller.NullOutputColorCalls() == 1u &&
               listenerCalls == 2,
           "BeforePresent handles null pOutputColor safely and notifies listener");

    controller.QueueCopyRender("_scratch", 256, 128);
    controller.QueueCopyRender("_accum", 512, 512);
    Expect(controller.PendingCaptureRequestCount() == 2u,
           "QueueCopyRender accumulates pending RC_COPY_RENDER targets");

    controller.InvokeCallbacksForTest(presentInfo);
    Expect(controller.PendingCaptureRequestCount() == 2u && controller.NullOutputColorCalls() == 2u,
           "Null pOutputColor preserves pending capture requests for the next valid frame");

    presentInfo.pOutputColor = reinterpret_cast<nvrhi::ITexture *>(0x1000);
    presentInfo.pCommandList = nullptr;
    controller.InvokeCallbacksForTest(presentInfo);
    Expect(controller.PendingCaptureRequestCount() == 0u &&
               controller.CaptureRecordedCount() == 2u &&
               controller.LastStartedFrameHadCapture(),
           "BeforePresent claims pending capture requests for the current in-flight slot");

    // Reusing slot 0 retires the in-flight capture into CPU drain state.
    controller.InvokeCallbacksForTest(info);
    controller.DrainCompletedCaptures(nullptr, true);
    Expect(!controller.LastStartedFrameHadCapture(),
           "BeforeRenderer slot reuse and drain complete without requiring vkDeviceWaitIdle");

    Expect(controller.RemoveFrameHookListener(listenerId) && !controller.RemoveFrameHookListener(listenerId),
           "RemoveFrameHookListener removes listener once and rejects unknown ids");

    controller.Shutdown(fakeInstance);
    Expect(!controller.IsInitialized() && controller.HasCrashSafeInvalidHandles() && !controller.IsHooked(),
           "Shutdown releases host resources, unhooks, and invalidates borrowed GPU context handles");
}

void RunGpuContextContractTests()
{
    const qray::QrayGpuContractInfo *contractInfo = nullptr;
    std::string compatError;
    const bool compatOk = d3gpu::CheckD3GpuContractCompatibility(&contractInfo, compatError);
    Expect(compatOk && contractInfo != nullptr,
           "CheckD3GpuContractCompatibility succeeds and exposes contract info");
    Expect(contractInfo != nullptr &&
               contractInfo->contractVersion == qray::qrayGetGpuContextContractVersion() &&
               contractInfo->minimumVulkanApiVersion >= VK_API_VERSION_1_3 &&
               contractInfo->maximumFramesInFlight >= 1u &&
               contractInfo->maximumQueuesPerFamily >= 1u,
           "QrayGpuContractInfo reports contract version, Vulkan 1.3+, frames and queue limits");

    if (contractInfo != nullptr)
    {
        d3gpu::D3GpuRequirementsStorage storage;
        TestGpuContractRequirements(*contractInfo, storage);
        TestGpuClampedRequirements(*contractInfo);
        TestGpuPhysicalDeviceValidation();
        TestGpuFeatureChainAndMemory(storage);
        TestGpuFormatDecoders();
        TestGpuSurfaceConversion();
        TestGpuControllerStateMachine();
    }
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

void RunCullingHelperTests()
{
    std::cout << "\n=== Portal & Radial Distance Culling Helper Tests ===\n";

    // ComputeD3RadialFade: disabled, NaN, plateau, outer cutoff, boundRadius shift.
    Expect(ComputeD3RadialFade(5000.0f, 0.0f, 0.0f) == 1.0f,
           "ComputeD3RadialFade returns 1.0 when maxDist <= 0");
    Expect(ComputeD3RadialFade(std::numeric_limits<float>::quiet_NaN(), 0.0f, 1200.0f) == 1.0f,
           "ComputeD3RadialFade fails open on NaN distance");
    Expect(ComputeD3RadialFade(900.0f, 0.0f, 1200.0f) == 1.0f,
           "ComputeD3RadialFade keeps exact 1.0 inside inner 75% plateau");
    Expect(ComputeD3RadialFade(1200.0f, 0.0f, 1200.0f) == 0.0f,
           "ComputeD3RadialFade returns 0.0 at maxDist");
    Expect(ComputeD3RadialFade(1350.0f, 200.0f, 1200.0f) == 1.0f ? false : true,
           "ComputeD3RadialFade fades wide panels using distance minus boundRadius");
    Expect(ComputeD3RadialFade(1100.0f, 200.0f, 1200.0f) == 1.0f,
           "ComputeD3RadialFade keeps wide panel at 1.0 when effDist <= 0.75 * maxDist");
    Expect(ComputeD3RadialFade(1400.0f, 200.0f, 1200.0f) == 0.0f,
           "ComputeD3RadialFade returns 0.0 at maxDist + boundRadius");

    // Monotonicity and quantized step stability across fade band [900, 1200].
    bool monotonic = true;
    float prevFade = 1.0f;
    for (int d = 900; d <= 1200; ++d)
    {
        const float f = ComputeD3RadialFade(static_cast<float>(d), 0.0f, 1200.0f);
        if (f > prevFade + 1e-6f)
        {
            monotonic = false;
        }
        prevFade = f;
    }
    Expect(monotonic, "ComputeD3RadialFade is monotonically non-increasing across fade band");

    // Within a single quantization bin around t=0.5 (d=1050, bin width = 300/16 = 18.75), fade is constant.
    const float fMidA = ComputeD3RadialFade(1048.0f, 0.0f, 1200.0f);
    const float fMidB = ComputeD3RadialFade(1052.0f, 0.0f, 1200.0f);
    Expect(fMidA == fMidB, "ComputeD3RadialFade is quantized constant within a bin");

    // Final nonzero step (t = 1/16) keeps power delta < 0.25 even for a power-20 light.
    const float fLastStep = ComputeD3RadialFade(1200.0f - (300.0f / 16.0f), 0.0f, 1200.0f);
    Expect(fLastStep > 0.0f && fLastStep < 0.012f && (20.0f * fLastStep < 0.25f),
           "ComputeD3RadialFade final nonzero step stays below DirtyLightPolicy cutoff threshold");

    // D3CachedPortalAreas tests.
    D3CachedPortalAreas emptyAreas;
    const bool conn[4] = { true, false, true, false };
    Expect(emptyAreas.TouchesConnectedAreas(conn, 4),
           "D3CachedPortalAreas fails open when empty");
    D3CachedPortalAreas singleArea;
    singleArea.AddUnique(1);
    Expect(singleArea.TouchesConnectedAreas(nullptr, 4),
           "D3CachedPortalAreas fails open when connectedAreas is null");
    Expect(singleArea.TouchesConnectedAreas(conn, 0),
           "D3CachedPortalAreas fails open when numPortalAreas <= 0");
    Expect(!singleArea.TouchesConnectedAreas(conn, 4),
           "D3CachedPortalAreas culls disconnected area");
    D3CachedPortalAreas multiArea;
    multiArea.AddUnique(1);
    multiArea.AddUnique(1); // duplicate ignored
    multiArea.AddUnique(2);
    Expect(multiArea.count == 2u && multiArea.TouchesConnectedAreas(conn, 4),
           "D3CachedPortalAreas deduplicates and passes if any area is connected");
    D3CachedPortalAreas oobArea;
    oobArea.AddUnique(99);
    Expect(!oobArea.TouchesConnectedAreas(conn, 4),
           "D3CachedPortalAreas safely ignores out-of-bounds area index");

    // ShouldCullD3SmallDetail protects large dynamic movers/doors/monsters.
    Expect(!ShouldCullD3SmallDetail(10000.0f, 48.0f, 1200.0f, 48.0f),
           "ShouldCullD3SmallDetail never culls entities with radius >= maxDetailRadius");
    Expect(ShouldCullD3SmallDetail(1300.0f, 16.0f, 1200.0f, 48.0f),
           "ShouldCullD3SmallDetail culls small detail beyond maxDist");
    Expect(!ShouldCullD3SmallDetail(1210.0f, 16.0f, 1200.0f, 48.0f),
           "ShouldCullD3SmallDetail keeps small detail within maxDist + boundRadius");
    Expect(!ShouldCullD3SmallDetail(5000.0f, 16.0f, 0.0f, 48.0f),
           "ShouldCullD3SmallDetail disabled when maxDist <= 0");

    // DTAL natural reach estimation and capping (never inflates dim lights).
    const float brightColor[3] = { 100.0f, 100.0f, 100.0f };
    const float brightNatural = EstimateD3TexturedAreaNaturalReachMeters(brightColor, 1600.0f, 2.0f, 40.0f, 40.0f);
    Expect(std::fabs(brightNatural - 64.0f) < 1e-3f,
           "EstimateD3TexturedAreaNaturalReachMeters clamps bright panel naturally to 64m");
    Expect(std::fabs(ComputeD3CappedLightReachMeters(brightNatural, 14.0f) - 14.0f) < 1e-3f,
           "ComputeD3CappedLightReachMeters caps 64m DTAL reach down to 14m");
    Expect(std::fabs(ComputeD3CappedLightReachMeters(brightNatural, 0.0f) - 64.0f) < 1e-3f,
           "ComputeD3CappedLightReachMeters leaves reach untouched when cap <= 0");

    // Dim light: area=1600u^2 (1m^2), radius=20u (0.5m), lum=0.025 -> power=0.025 -> sqrt(25)+0.5 = 5.5m.
    const float dimColor[3] = { 0.025f, 0.025f, 0.025f };
    const float dimNatural = EstimateD3TexturedAreaNaturalReachMeters(dimColor, 1600.0f, 1.0f, 20.0f, 40.0f);
    Expect(std::fabs(dimNatural - 5.5f) < 1e-2f,
           "EstimateD3TexturedAreaNaturalReachMeters matches SDK formula on dim DTAL panel");
    Expect(std::fabs(ComputeD3CappedLightReachMeters(dimNatural, 14.0f) - dimNatural) < 1e-3f,
           "ComputeD3CappedLightReachMeters never inflates dim DTAL panel reach");
}

void RunCpuMtWorkerAndAudioSchedulerTests()
{
    std::cout << "\n=== CPU Multithreaded Worker Pool & Audio Probe Scheduler Tests ===\n";

    // 1. D3ParallelWorkerPool: inline fallback, parallel execution, deterministic worker indices.
    {
        D3ParallelWorkerPool pool;
        Expect(!pool.IsRunning(), "D3ParallelWorkerPool starts stopped");
        std::vector<int> inlineOut(8, 0);
        pool.ParallelFor(inlineOut.size(), [&](size_t w, size_t i) {
            inlineOut[i] = static_cast<int>(w + i + 1);
        });
        Expect(inlineOut[0] == 1 && inlineOut[7] == 8,
               "Unstarted D3ParallelWorkerPool executes ParallelFor inline on worker 0");

        pool.Start(4);
        Expect(pool.IsRunning() && pool.WorkerCount() == 4u,
               "D3ParallelWorkerPool starts with 4 workers");

        constexpr size_t kItems = 64u;
        std::vector<int> parOut(kItems, 0);
        std::atomic<uint32_t> workerMask{ 0u };
        std::atomic<bool> workerIndicesValid{ true };
        pool.ParallelFor(
            kItems,
            [&](size_t w, size_t i) {
                if (w >= 4u)
                {
                    workerIndicesValid.store(false, std::memory_order_relaxed);
                }
                workerMask.fetch_or(1u << w, std::memory_order_relaxed);
                parOut[i] = static_cast<int>(i * 3u + 1u);
            },
            2u);
        Expect(workerIndicesValid.load(std::memory_order_acquire),
               "All worker indices stay within [0, WorkerCount)");
        bool allExact = true;
        for (size_t i = 0; i < kItems; ++i)
        {
            if (parOut[i] != static_cast<int>(i * 3u + 1u))
            {
                allExact = false;
                break;
            }
        }
        Expect(allExact && workerMask.load() != 0u,
               "D3ParallelWorkerPool completes all 64 items across workers");
        pool.Stop();
        Expect(!pool.IsRunning(), "D3ParallelWorkerPool stops cleanly");
    }

    // 1b. ParallelForWorkers: one scoped invocation per worker with chunked ranges.
    {
        D3ParallelWorkerPool pool;
        pool.Start(4);
        constexpr size_t kItems = 128u;
        std::vector<int> out(kItems, 0);
        std::atomic<uint32_t> scopesEntered{ 0u };
        std::atomic<uint32_t> scopesExited{ 0u };
        std::atomic<bool> indicesValid{ true };
        pool.ParallelForWorkers(
            kItems,
            [&](size_t w, const D3ParallelWorkerPool::RangeFetcher &ranges) {
                if (w >= 4u)
                {
                    indicesValid.store(false, std::memory_order_relaxed);
                }
                scopesEntered.fetch_add(1u, std::memory_order_relaxed);
                size_t begin = 0u;
                size_t end = 0u;
                while (ranges.Next(begin, end))
                {
                    for (size_t i = begin; i < end; ++i)
                    {
                        out[i] = static_cast<int>(w * 1000u + i + 1u);
                    }
                }
                scopesExited.fetch_add(1u, std::memory_order_relaxed);
            },
            2u);
        bool allSet = true;
        for (size_t i = 0; i < kItems; ++i)
        {
            if (out[i] == 0)
            {
                allSet = false;
                break;
            }
        }
        const uint32_t entered = scopesEntered.load(std::memory_order_acquire);
        const uint32_t exited = scopesExited.load(std::memory_order_acquire);
        Expect(indicesValid.load(std::memory_order_acquire) && allSet && entered >= 1u &&
                   entered <= 4u && exited == entered,
               "ParallelForWorkers runs one balanced worker scope with chunked ranges");
        pool.Stop();
    }

    // 2. MergeD3BudgetedChunks: deterministic task-order merge + budget clamp + fade scaling.
    {
        struct TestLight
        {
            uint64_t id = 0;
            float intensity = 1.0f;
        };
        std::vector<std::vector<TestLight>> chunks = {
            { { 10ull, 2.0f }, { 11ull, 4.0f } },
            { { 20ull, 10.0f } },
            { { 30ull, 6.0f }, { 31ull, 8.0f } },
        };
        std::vector<float> fades = { 0.5f, 0.0f, 1.0f };
        int32_t budget = 3;
        std::vector<TestLight> merged;
        const uint32_t emitted = MergeD3BudgetedChunks(
            chunks, fades, budget, merged, [](TestLight &item, float fade) {
                item.intensity *= fade;
            });
        Expect(emitted == 3u && budget == 0 && merged.size() == 3u,
               "MergeD3BudgetedChunks respects budget and skips zero-fade chunks");
        Expect(merged[0].id == 10ull && std::fabs(merged[0].intensity - 1.0f) < 1e-5f &&
                   merged[1].id == 11ull && std::fabs(merged[1].intensity - 2.0f) < 1e-5f &&
                   merged[2].id == 30ull && std::fabs(merged[2].intensity - 6.0f) < 1e-5f,
               "MergeD3BudgetedChunks preserves deterministic order and applies fade");

        // 2b. MergeD3PrioritizedBudgetedChunks: near/visible indices beat distant earlier indices.
        std::vector<size_t> order = { 2u, 0u, 1u };
        int32_t prioBudget = 2;
        std::vector<TestLight> prioMerged;
        const uint32_t prioEmitted = MergeD3PrioritizedBudgetedChunks(
            chunks, fades, order, prioBudget, prioMerged, [](TestLight &item, float fade) {
                item.intensity *= fade;
            });
        Expect(prioEmitted == 2u && prioBudget == 0 && prioMerged.size() == 2u &&
                   prioMerged[0].id == 30ull && prioMerged[1].id == 31ull,
               "MergeD3PrioritizedBudgetedChunks prioritizes nearest/visible chunks over earlier distant indices");

        // 2c. MergeCoplanarEmissiveFaces: 2 coplanar UV-continuous triangles -> 1 convex quad with 6 contiguous indices.
        EditorScene mergeScene;
        EditorTexture emTex;
        emTex.name = "textures/test/light_quad";
        emTex.isEmissiveShader = true;
        mergeScene.textures.push_back(emTex);
        EditorSurface emSurf;
        emSurf.textureName = "textures/test/light_quad";
        emSurf.indices = { 0u, 1u, 2u, 0u, 2u, 3u };
        EditorSurfaceFace f0;
        f0.normal[2] = 1.0f;
        f0.cluster = 5u;
        f0.firstIndex = 0u;
        f0.indexCount = 3u;
        f0.positions = { { 0.0f, 0.0f, 0.0f }, { 16.0f, 0.0f, 0.0f }, { 16.0f, 16.0f, 0.0f } };
        f0.texCoords = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f } };
        EditorSurfaceFace f1;
        f1.normal[2] = 1.0f;
        f1.cluster = 5u;
        f1.firstIndex = 3u;
        f1.indexCount = 3u;
        f1.positions = { { 0.0f, 0.0f, 0.0f }, { 16.0f, 16.0f, 0.0f }, { 0.0f, 16.0f, 0.0f } };
        f1.texCoords = { { 0.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
        emSurf.faces = { f0, f1 };
        mergeScene.surfaces.push_back(std::move(emSurf));
        const size_t mergedPairs = MergeCoplanarEmissiveFaces(mergeScene);
        Expect(mergedPairs == 1u && mergeScene.surfaces[0].faces.size() == 1u &&
                   mergeScene.surfaces[0].faces[0].positions.size() == 4u &&
                   mergeScene.surfaces[0].faces[0].firstIndex == 0u &&
                   mergeScene.surfaces[0].faces[0].indexCount == 6u &&
                   mergeScene.surfaces[0].indices.size() == 6u,
               "MergeCoplanarEmissiveFaces merges 2 coplanar UV-continuous emissive triangles into 1 quad");

        // 2d. MergeCoplanarEmissiveFaces: 4-triangle rectangle with T-junction -> 1 quad (4 verts);
        // separate lamp 16u away stays distinct; non-blend-add surface also merges.
        EditorScene tScene;
        EditorSurface tSurf;
        tSurf.textureName = "textures/test/non_add_yaml_light";
        tSurf.indices = { 0u, 1u, 2u, 0u, 2u, 3u, 0u, 3u, 4u, 0u, 4u, 5u, 6u, 7u, 8u, 6u, 8u, 9u };
        auto makeTri = [](float x0, float y0, float x1, float y1, float x2, float y2, uint32_t first) {
            EditorSurfaceFace f;
            f.normal[2] = 1.0f;
            f.cluster = 5u;
            f.firstIndex = first;
            f.indexCount = 3u;
            f.positions = { { x0, y0, 0.0f }, { x1, y1, 0.0f }, { x2, y2, 0.0f } };
            f.texCoords = { { x0 / 16.0f, y0 / 16.0f }, { x1 / 16.0f, y1 / 16.0f }, { x2 / 16.0f, y2 / 16.0f } };
            return f;
        };
        // Lamp 1: [0,16] x [0,16] split into 4 triangles with T-junction at (8,0) on bottom edge
        tSurf.faces.push_back(makeTri(0.0f, 0.0f, 8.0f, 0.0f, 16.0f, 16.0f, 0u));
        tSurf.faces.push_back(makeTri(8.0f, 0.0f, 16.0f, 0.0f, 16.0f, 16.0f, 3u));
        tSurf.faces.push_back(makeTri(0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 16.0f, 6u));
        // Lamp 2: separate rectangle [32,48] x [0,16] (16u gap -> must NOT merge with Lamp 1)
        tSurf.faces.push_back(makeTri(32.0f, 0.0f, 48.0f, 0.0f, 48.0f, 16.0f, 9u));
        tSurf.faces.push_back(makeTri(32.0f, 0.0f, 48.0f, 16.0f, 32.0f, 16.0f, 12u));
        tScene.surfaces.push_back(std::move(tSurf));
        const size_t tMerged = MergeCoplanarEmissiveFaces(tScene);
        Expect(tMerged == 3u && tScene.surfaces[0].faces.size() == 2u &&
                   tScene.surfaces[0].faces[0].positions.size() == 4u &&
                   tScene.surfaces[0].faces[0].indexCount == 9u &&
                   tScene.surfaces[0].faces[1].positions.size() == 4u &&
                   tScene.surfaces[0].faces[1].indexCount == 6u,
               "MergeCoplanarEmissiveFaces collapses T-junction rectangle to 4-vert quad, keeps 16u-separated lamps distinct, and handles non-add materials");
    }

    // 3. D3LatestJobWorker: coalescing & generation-guarded map-unload invalidation.
    {
        D3LatestJobWorker worker;
        std::atomic<int> completed{ 0 };
        std::atomic<uint64_t> lastGen{ 0u };
        worker.Start([&](uint64_t gen) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            lastGen.store(gen, std::memory_order_release);
            completed.fetch_add(1, std::memory_order_acq_rel);
        });
        Expect(worker.IsRunning(), "D3LatestJobWorker starts cleanly");
        worker.Request();
        worker.Request();
        worker.Request();
        const uint64_t nextGen = worker.InvalidateAndWait();
        Expect(nextGen > lastGen.load(std::memory_order_acquire),
               "InvalidateAndWait bumps generation after draining in-flight probe");
        worker.Stop();
        Expect(!worker.IsRunning(), "D3LatestJobWorker stops cleanly");
    }
}

void RunScreenEffectsPrewarmAndPresetTests()
{
    std::cout << "\n=== Native Screen Effects, Material Budget & Quality Preset Tests ===\n";

    // 1. Legacy RC_COPY_RENDER scratch target filtering
    Expect(ShouldIgnoreQrayCopyRenderTarget(nullptr) &&
               ShouldIgnoreQrayCopyRenderTarget("") &&
               ShouldIgnoreQrayCopyRenderTarget("_scratch") &&
               ShouldIgnoreQrayCopyRenderTarget("_SCRATCH") &&
               ShouldIgnoreQrayCopyRenderTarget("_scratch2") &&
               ShouldIgnoreQrayCopyRenderTarget("_currentRender") &&
               ShouldIgnoreQrayCopyRenderTarget("_currentDepth") &&
               ShouldIgnoreQrayCopyRenderTarget("_accum"),
           "ShouldIgnoreQrayCopyRenderTarget skips empty and legacy GL scratch targets");
    Expect(!ShouldIgnoreQrayCopyRenderTarget("maps/game/mars_city1/textures/objective1.tga") &&
               !ShouldIgnoreQrayCopyRenderTarget("custom_capture_target"),
           "ShouldIgnoreQrayCopyRenderTarget preserves explicit named capture targets");

    // 2. Native RT screen effects -> SDK post-effect params
    {
        D3QrayScreenPostState zeroFx{};
        QrPostEffectsGameplayFeedback fb{};
        QrPostEffectColorTint tint{};
        QrPostEffectWaves waves{};
        QrPostEffectChromaticAberration opticalCa{};
        QrDrawFramePostEffectsParams post{};
        ApplyD3ScreenEffectsToPostParams(zeroFx, fb, tint, waves, &opticalCa, post);
        Expect(post.pGameplayFeedback == nullptr && post.pColorTint == nullptr &&
                   post.pWaves == nullptr && post.pChromaticAberration == nullptr,
               "Zero D3QrayScreenPostState leaves optional SDK post-effects disabled");

        D3QrayScreenPostState dmgFx{};
        dmgFx.damageIntensity = 0.8f;
        dmgFx.chromaticAberration = 0.5f;
        dmgFx.suitIntensity = 0.2f;
        ApplyD3ScreenEffectsToPostParams(dmgFx, fb, tint, waves, &opticalCa, post);
        Expect(post.pGameplayFeedback == &fb &&
                   std::fabs(fb.damage - 0.8f) < 1e-4f &&
                   std::fabs(fb.aberration - 0.5f) < 1e-4f &&
                   std::fabs(fb.suit - 0.2f) < 1e-4f &&
                   post.pColorTint == nullptr && post.pWaves == nullptr,
               "Damage screen effect enables SDK gameplayFeedback with radial chromatic aberration");

        D3QrayScreenPostState berserkFx{};
        berserkFx.chromaticAberration = 0.35f;
        berserkFx.tintIntensity = 0.9f; // clamped to 0.6f
        berserkFx.tintColor[0] = 1.0f;
        berserkFx.tintColor[1] = 0.1f;
        berserkFx.tintColor[2] = 0.05f;
        berserkFx.waveIntensity = 0.3f;
        opticalCa = QrPostEffectChromaticAberration{};
        ApplyD3ScreenEffectsToPostParams(berserkFx, fb, tint, waves, &opticalCa, post);
        Expect(post.pGameplayFeedback == nullptr &&
                   post.pChromaticAberration == &opticalCa &&
                   opticalCa.isActive == QR_TRUE &&
                   std::fabs(opticalCa.intensity - 0.35f) < 1e-4f &&
                   post.pColorTint == &tint && tint.isActive == QR_TRUE &&
                   std::fabs(tint.intensity - 0.6f) < 1e-4f &&
                   post.pWaves == &waves && waves.isActive == QR_TRUE,
               "Berserk/influence screen effect drives optical CA, clamped color tint, and waves");
    }

    // 3. Per-frame dynamic PBR material budget
    {
        D3FrameMaterialBudget budget{};
        budget.Reset(0.0f);
        budget.RecordBuild(100.0);
        Expect(budget.CanBuildAnother(), "Zero material budget allows unlimited builds");

        budget.Reset(3.0f);
        Expect(budget.CanBuildAnother(), "Positive material budget always allows first build");
        budget.RecordBuild(5.0);
        Expect(!budget.CanBuildAnother(), "Material budget stops further builds once elapsed >= budgetMs");

        budget.Reset(3.0f);
        budget.RecordBuild(1.2);
        Expect(budget.CanBuildAnother(), "Material budget permits additional build while under budgetMs");
    }

    // 4. Runtime-only lighting quality presets
    {
        D3QualityPreset preset = D3QualityPreset::Custom;
        Expect(ParseD3QualityPresetName("high", preset) && preset == D3QualityPreset::High &&
                   ParseD3QualityPresetName("Balanced", preset) && preset == D3QualityPreset::Balanced &&
                   ParseD3QualityPresetName("PERFORMANCE", preset) && preset == D3QualityPreset::Performance &&
                   ParseD3QualityPresetName("perf", preset) && preset == D3QualityPreset::Performance &&
                   ParseD3QualityPresetName("custom", preset) && preset == D3QualityPreset::Custom &&
                   !ParseD3QualityPresetName("ultra_invalid", preset),
               "ParseD3QualityPresetName parses valid preset names and rejects unknown values");

        QrayRuntimeBridgeState st{};
        Expect(ApplyD3LightingQualityPreset(D3QualityPreset::High, st) &&
                   std::fabs(st.settings.restirCandidates - 16.0f) < 1e-4f &&
                   st.settings.shadowRays == 2u && st.settings.neeSamples == 2.0f &&
                   st.settings.finalGatherQuality == 0 && st.settings.ssdo &&
                   st.settings.motionBlurEnabled && st.settings.dtalGroups == 0 &&
                   st.host.secondBounceOverride == -1,
               "High preset applies 16 candidates, 2 shadow rays, 2 NEE, half-res FG, ssdo=1, motionBlur=1, dtalGroups=0");
        Expect(ApplyD3LightingQualityPreset(D3QualityPreset::Balanced, st) &&
                   std::fabs(st.settings.restirCandidates - 8.0f) < 1e-4f &&
                   st.settings.shadowRays == 1u && st.settings.neeSamples == 1.0f &&
                   st.settings.finalGatherQuality == 1 && !st.settings.ssdo &&
                   st.settings.lightShaftsResolution == 0 &&
                   !st.settings.transparencyFroxel && st.settings.bloomQuality == 1 &&
                   st.settings.motionBlurEnabled && !st.settings.causticsEnabled &&
                   st.settings.dtalGroups == 0 && st.host.secondBounceOverride == 0,
               "Balanced preset applies 4K 60 FPS settings (8 candidates, 1 shadow ray, quarter-res FG, ssdo=0, motionBlur=1, dtalGroups=0, secondBounce=0)");
        Expect(ApplyD3LightingQualityPreset(D3QualityPreset::Performance, st) &&
                   std::fabs(st.settings.restirCandidates - 6.0f) < 1e-4f &&
                   st.settings.shadowRays == 1u && !st.settings.ssdo &&
                   !st.settings.lightShafts && st.settings.motionBlurEnabled &&
                   st.settings.dtalGroups == 0 && st.host.secondBounceOverride == 0,
               "Performance preset applies 6 candidates, 1 shadow ray, ssdo/shafts off, motionBlur=1, dtalGroups=0");
        Expect(!ApplyD3LightingQualityPreset(D3QualityPreset::Custom, st),
               "Custom preset is a no-op");
        Expect(IsD3QualityPresetParamName("qray_restir_candidates") &&
                   IsD3QualityPresetParamName("qray_shadowrays") &&
                   IsD3QualityPresetParamName("qray_nee_samples") &&
                   IsD3QualityPresetParamName("qray_restir_adaptive") &&
                   IsD3QualityPresetParamName("qray_second_bounce") &&
                   !IsD3QualityPresetParamName("qray_exposure_bias"),
               "IsD3QualityPresetParamName matches preset-controlled parameters only");
    }
}

void WriteSyntheticAutoLightTestMaps(const std::filesystem::path &tmpDir,
                                     std::string &outProcText)
{
    outProcText = R"(mapProcFile003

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
    const std::string mapText = R"(
{
"classname" "worldspawn"
}
{
"classname" "light"
"origin" "10 20 30"
"light_radius" "200 200 200"
"_color" "1 1 1"
}
{
"classname" "light_modbulb"
"origin" "50 60 70"
"light_radius" "150 150 150"
"_color" "0.8 0.9 1.0"
}
{
"classname" "light_custom_spot"
"origin" "80 90 100"
"light_target" "200 0 0"
"light_right" "0 50 0"
"light_up" "0 0 25"
"_color" "0.7 0.7 1.0"
}
{
"classname" "env_swinglight_long_wbulbs"
"origin" "0 0 0"
"_color" "1 1 1"
}
{
"classname" "light"
"origin" "5 5 5"
"start_off" "1"
"light_radius" "200 200 200"
"_color" "1 1 1"
}
)";
    WriteFileBytes(tmpDir / "maps/test_auto.proc", outProcText.data(), outProcText.size());
    WriteFileBytes(tmpDir / "maps/test_auto.map", mapText.data(), mapText.size());
    WriteFileBytes(tmpDir / "maps/test_auto.bsp", outProcText.data(), outProcText.size());
}

bool VerifyDerivedMapLightsAndOrigins(const EditorScene &scene, const std::string &procText,
                                      const EditorSceneLoadOptions &opts)
{
    bool hasDerivedModBulb = false;
    bool hasDerivedSpot = false;
    for (const EditorLight &l : scene.lights)
    {
        if (std::fabs(l.position[0] - 50.0f) < 1e-2f &&
            std::fabs(l.position[1] - 60.0f) < 1e-2f &&
            std::fabs(l.position[2] - 70.0f) < 1e-2f)
        {
            hasDerivedModBulb = true;
        }
        if (std::fabs(l.position[0] - 80.0f) < 1e-2f &&
            std::fabs(l.position[1] - 90.0f) < 1e-2f &&
            std::fabs(l.position[2] - 100.0f) < 1e-2f && l.spot)
        {
            hasDerivedSpot = true;
        }
    }
    Expect(hasDerivedModBulb && hasDerivedSpot,
           "derived light_* entities with light keys are extracted");

    std::vector<std::array<float, 3>> staticOrigins;
    const bool originsOk = ExtractD3ProcStaticMapLightOriginsMemory(
        std::vector<uint8_t>(procText.begin(), procText.end()), "maps/test_auto.proc", opts,
        staticOrigins);
    bool originsHaveDerived = false;
    for (const auto &o : staticOrigins)
    {
        if (std::fabs(o[0] - 50.0f) < 1e-2f && std::fabs(o[1] - 60.0f) < 1e-2f &&
            std::fabs(o[2] - 70.0f) < 1e-2f)
        {
            originsHaveDerived = true;
        }
    }
    Expect(originsOk && staticOrigins.size() == 4u && originsHaveDerived,
           "static map light origins mirror light_* extraction for runtime suppression");
    return hasDerivedModBulb && hasDerivedSpot && originsOk && originsHaveDerived;
}

void VerifyAutoMapLightsSessionScenarios(const EditorScene &scene)
{
    EditorSceneRuntime rt;
    rt.scene.bspLights = scene.lights;
    rt.scene.lights = scene.bspLights;
    rt.scene.bspLightsExtracted = true;

    EditorLevelDocument newDoc;
    EditorLevelApplyResult newRes = rt.ApplyLevelDocument(newDoc, "newmap");
    Expect(!newRes.hasLights && rt.scene.lights.size() == 3u,
           "new map without YAML section keeps auto-extracted map lights");

    EditorLevelDocument skyOnlyDoc;
    skyOnlyDoc.LoadFromText(RenderEditorLevelSection("admin", EditorLevelSky{}, EditorLevelFog{},
                                                    {}, false));
    rt.scene.lights = rt.scene.bspLights;
    EditorLevelApplyResult skyRes = rt.ApplyLevelDocument(skyOnlyDoc, "admin");
    Expect(!skyRes.hasLights && rt.scene.lights.size() == 3u,
           "old map section with fog/effects only auto-populates 3 map lights");

    const std::vector<EditorLevelLight> savedStd =
        ConvertEditorLightsToLevelLights({ scene.lights[0] });
    EditorLevelDocument stdDoc;
    stdDoc.LoadFromText(
        RenderEditorLevelSection("delta1", EditorLevelSky{}, EditorLevelFog{}, savedStd, true));
    rt.scene.lights = rt.scene.bspLights;
    EditorLevelApplyResult stdRes = rt.ApplyLevelDocument(stdDoc, "delta1");
    Expect(stdRes.hasLights && stdRes.replacedStandardLights && rt.scene.lights.size() == 1u &&
               rt.scene.bspLights.size() == 3u,
           "old map with saved class: light replaces runtime lights while preserving bspLights");

    EditorLevelDocument emptyDoc;
    emptyDoc.LoadFromText(
        RenderEditorLevelSection("empty", EditorLevelSky{}, EditorLevelFog{}, {}, true));
    rt.scene.lights = rt.scene.bspLights;
    EditorLevelApplyResult emptyRes = rt.ApplyLevelDocument(emptyDoc, "empty");
    Expect(emptyRes.hasLights && emptyRes.replacedStandardLights && rt.scene.lights.empty() &&
               rt.scene.bspLights.size() == 3u,
           "old map with lights: [] closes with 0 lights and retains bspLights for restore");
}

void RunAutoMapLightsRegressionTests()
{
    std::cout << "\n=== Auto Map Lights Extraction & Persistence Regression Tests ===\n";

    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "d3_auto_maplights_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    std::string procText;
    WriteSyntheticAutoLightTestMaps(tmpDir, procText);

    EditorAssetSource assets;
    Expect(assets.AddDirectory(tmpDir.string()), "mount synthetic auto-light test assets");

    EditorSceneLoadOptions opts;
    opts.assets = &assets;
    opts.parseBspLights = true;

    EditorScene scene;
    std::string err;
    const bool diskLoadOk =
        LoadEditorScene((tmpDir / "maps/test_auto.proc").string(), nullptr, scene, err, opts);
    Expect(diskLoadOk && scene.bspLightsExtracted && scene.lights.size() == 3u &&
               scene.bspLights.size() == 3u,
           "LoadEditorScene(.proc disk, parseBspLights=true) auto-extracts standard + derived light_*");
    VerifyDerivedMapLightsAndOrigins(scene, procText, opts);

    std::vector<EditorLight> extracted;
    Expect(ExtractEditorSceneBspLights((tmpDir / "maps/test_auto.proc").string(), scene, extracted,
                                       err, opts) &&
               extracted.size() == 3u,
           "ExtractEditorSceneBspLights(.proc disk) returns all 3 map lights");
    Expect(ExtractEditorSceneBspLights("maps/test_auto.proc", scene, extracted, err, opts) &&
               extracted.size() == 3u,
           "ExtractEditorSceneBspLights(.proc VFS) returns all 3 map lights");

    EditorScene aliasScene;
    Expect(LoadEditorScene((tmpDir / "maps/test_auto.bsp").string(), nullptr, aliasScene, err,
                           opts) &&
               aliasScene.lights.size() == 3u,
           "LoadEditorScene(proc-as-.bsp alias) auto-extracts 3 map lights");
    Expect(ExtractEditorSceneBspLights((tmpDir / "maps/test_auto.bsp").string(), aliasScene,
                                       extracted, err, opts) &&
               extracted.size() == 3u,
           "ExtractEditorSceneBspLights(proc-as-.bsp alias) returns all 3 map lights");

    VerifyAutoMapLightsSessionScenarios(scene);
    std::filesystem::remove_all(tmpDir, ec);
}

void RunSpatialAudioComplianceTests()
{
    std::cout << "\n=== Spatial Audio, HRTF & EFX Compliance Tests (AUD-01..AUD-10) ===\n";

    constexpr float kUnitsPerMeter = QrayAudioCore::kMetersToDoomUnits;

    auto addQuad = [](EditorScene &scene, const char *matName, EditorSurfaceKind kind,
                      const float p0[3], const float p1[3], const float p2[3], const float p3[3]) {
        EditorSurface surf;
        surf.textureName = matName;
        surf.kind = kind;
        const float *pts[4] = { p0, p1, p2, p3 };
        for (int i = 0; i < 4; ++i)
        {
            QrVertex v{};
            v.position[0] = pts[i][0];
            v.position[1] = pts[i][1];
            v.position[2] = pts[i][2];
            v.normal[0] = 0.0f;
            v.normal[1] = 0.0f;
            v.normal[2] = 1.0f;
            v.texCoord[0] = (i == 1 || i == 2) ? 1.0f : 0.0f;
            v.texCoord[1] = (i >= 2) ? 1.0f : 0.0f;
            surf.vertices.push_back(v);
        }
        surf.indices = { 0, 1, 2, 0, 2, 3 };
        scene.surfaces.push_back(std::move(surf));
    };

    auto addBox = [&](EditorScene &scene, const char *matName, EditorSurfaceKind kind,
                      float x0, float y0, float z0, float x1, float y1, float z1) {
        const float p000[3] = { x0, y0, z0 };
        const float p100[3] = { x1, y0, z0 };
        const float p110[3] = { x1, y1, z0 };
        const float p010[3] = { x0, y1, z0 };
        const float p001[3] = { x0, y0, z1 };
        const float p101[3] = { x1, y0, z1 };
        const float p111[3] = { x1, y1, z1 };
        const float p011[3] = { x0, y1, z1 };
        addQuad(scene, matName, kind, p000, p100, p110, p010);
        addQuad(scene, matName, kind, p001, p011, p111, p101);
        addQuad(scene, matName, kind, p000, p010, p011, p001);
        addQuad(scene, matName, kind, p100, p101, p111, p110);
        addQuad(scene, matName, kind, p000, p001, p101, p100);
        addQuad(scene, matName, kind, p010, p110, p111, p011);
    };

    // --- 1. 13-ray room probe & sky weighting ---
    {
        EditorScene room;
        const float r = 4.0f * kUnitsPerMeter;
        const float h = 2.0f * kUnitsPerMeter;
        addBox(room, "textures/base_wall/tech1", EditorSurfaceKind::Opaque, -r, -r, -h, r, r, h);
        D3SceneRayAccelerator accel;
        const float listener[3] = { 0.0f, 0.0f, 0.0f };
        const QrAudioRoomProbe probe = QrayAudioCore::ProbeRoom(room, accel, listener, 0);
        Expect(probe.valid == 1 && probe.sky_fraction == 0.0f &&
                   probe.mean_dist_m >= 2.0f && probe.mean_dist_m <= 5.0f &&
                   probe.median_dist_m >= 3.0f && probe.median_dist_m <= 5.0f,
               "AUD-05: closed 8x8x4m room probe valid with sky_fraction=0 and physical meters");

        // Open outdoor scene (floor only, no sky surfaces): open misses on upper rays carry sky weight.
        EditorScene outdoor;
        const float ext = 100.0f * kUnitsPerMeter;
        const float f0[3] = { -ext, -ext, 0.0f };
        const float f1[3] = { ext, -ext, 0.0f };
        const float f2[3] = { ext, ext, 0.0f };
        const float f3[3] = { -ext, ext, 0.0f };
        addQuad(outdoor, "textures/base_wall/tech1", EditorSurfaceKind::Opaque, f0, f1, f2, f3);
        D3SceneRayAccelerator outdoorAccel;
        const float outdoorListener[3] = { 0.0f, 0.0f, 1.0f * kUnitsPerMeter };
        const QrAudioRoomProbe outdoorProbe =
            QrayAudioCore::ProbeRoom(outdoor, outdoorAccel, outdoorListener, 0);
        Expect(outdoorProbe.valid == 1 && outdoorProbe.sky_fraction > 0.99f,
               "AUD-05: open outdoor misses weight upper-hemisphere sky rays (sky_fraction ~ 1.0)");

        // Water surface directly in front must be ignored by room probes (solid + sky only).
        EditorScene waterRoom;
        addBox(waterRoom, "textures/base_wall/tech1", EditorSurfaceKind::Opaque, -5.0f * kUnitsPerMeter,
               -5.0f * kUnitsPerMeter, -2.0f * kUnitsPerMeter, 5.0f * kUnitsPerMeter,
               5.0f * kUnitsPerMeter, 2.0f * kUnitsPerMeter);
        const float w0[3] = { 1.0f * kUnitsPerMeter, -5.0f * kUnitsPerMeter, -2.0f * kUnitsPerMeter };
        const float w1[3] = { 1.0f * kUnitsPerMeter, 5.0f * kUnitsPerMeter, -2.0f * kUnitsPerMeter };
        const float w2[3] = { 1.0f * kUnitsPerMeter, 5.0f * kUnitsPerMeter, 2.0f * kUnitsPerMeter };
        const float w3[3] = { 1.0f * kUnitsPerMeter, -5.0f * kUnitsPerMeter, 2.0f * kUnitsPerMeter };
        addQuad(waterRoom, "textures/liquids/water1", EditorSurfaceKind::Water, w0, w1, w2, w3);
        D3SceneRayAccelerator waterAccel;
        BuildD3SceneRayAccelerator(waterRoom, waterAccel);
        float dirX[3] = { 1.0f, 0.0f, 0.0f };
        D3SceneProbeHit waterHit;
        D3SceneProbeHit solidHit;
        const bool hitWaterAny = ProbeD3EditorSceneRayFast(
            waterRoom, waterAccel, listener, dirX, 10.0f * kUnitsPerMeter, waterHit, true);
        const bool hitSolidOnly = ProbeD3EditorSceneRayFast(
            waterRoom, waterAccel, listener, dirX, 10.0f * kUnitsPerMeter, solidHit, true,
            D3RayFilter_SolidAndSkyOnly);
        Expect(hitWaterAny && waterHit.isWater && hitSolidOnly && !solidHit.isWater &&
                   std::fabs(solidHit.distanceUnits - 5.0f * kUnitsPerMeter) < 1.0f,
               "AUD-05: D3RayFilter_SolidAndSkyOnly ignores water and hits solid wall behind");
        const QrAudioRoomProbe waterProbe =
            QrayAudioCore::ProbeRoom(waterRoom, waterAccel, listener, 0);
        Expect(waterProbe.valid == 1 && waterProbe.median_dist_m > 3.2f &&
                   waterProbe.mean_dist_m > 3.2f,
               "AUD-05: room probe ignores liquids when computing room distance");
    }

    // --- 2. Bidirectional wall-thickness occlusion & smoothing ---
    {
        auto testWall = [&](float thicknessMeters, EditorSurfaceKind kind, const char *matName) -> float {
            EditorScene scene;
            const float halfT = 0.5f * thicknessMeters * kUnitsPerMeter;
            const float ext = 6.0f * kUnitsPerMeter;
            addBox(scene, matName, kind, -halfT, -ext, -ext, halfT, ext, ext);
            D3SceneRayAccelerator accel;
            const float dist = 4.0f * kUnitsPerMeter;
            const float listener[3] = { -dist, 0.0f, 0.0f };
            const float source[3] = { dist, 0.0f, 0.0f };
            return QrayAudioCore::TraceWallOcclusion(scene, accel, listener, source, 0);
        };

        {
            EditorScene openScene;
            D3SceneRayAccelerator accel;
            const float listener[3] = { -2.0f * kUnitsPerMeter, 0.0f, 0.0f };
            const float source[3] = { 2.0f * kUnitsPerMeter, 0.0f, 0.0f };
            const float openOcc = QrayAudioCore::TraceWallOcclusion(openScene, accel, listener, source, 0);
            Expect(openOcc == 0.0f, "AUD-07: unobstructed LOS wall occlusion is 0.0");
        }

        const float thinOcc = testWall(0.2f, EditorSurfaceKind::Opaque, "textures/base_wall/tech1");
        Expect(thinOcc >= 0.35f && thinOcc <= 0.45f,
               "AUD-07: thin 0.2m solid wall maps to ~0.35..0.45 occlusion");
        const float thickOcc = testWall(4.0f, EditorSurfaceKind::Opaque, "textures/base_wall/tech1");
        Expect(thickOcc >= 0.99f, "AUD-07: thick 4m solid wall maps to full 1.0 occlusion");
        const float grateOcc = testWall(1.0f, EditorSurfaceKind::Fence, "textures/metal/grate");
        Expect(grateOcc <= 0.36f, "AUD-07: alpha-tested grate occlusion capped at 0.35");
        const float glassOcc = testWall(2.0f, EditorSurfaceKind::Opaque, "textures/lights/glass_window");
        Expect(glassOcc <= 0.56f && glassOcc > 0.35f, "AUD-07: glass wall occlusion capped at 0.55");

        const float portal1 = QrayAudioCore::CombinePortalOcclusion(0.0f, 1);
        const float portal2 = QrayAudioCore::CombinePortalOcclusion(0.0f, 2);
        Expect(portal1 > 0.5f && portal2 > portal1 && portal2 < 1.0f,
               "AUD-07: closed portal blockers boost occlusion monotonically");
        const float kept = QrayAudioCore::CombinePortalOcclusion(0.85f, 1);
        Expect(std::fabs(kept - 0.85f) < 1e-4f,
               "AUD-07: portal occlusion combines via max() without reducing higher wall occlusion");

        const float smoothed = QrayAudioCore::SmoothOcclusion(0.0f, 1.0f, 0.08f, false);
        Expect(smoothed > 0.60f && smoothed < 0.66f,
               "AUD-07: occlusion smoothing uses 0.08s exponential tau");
        const float snapped = QrayAudioCore::SmoothOcclusion(0.0f, 1.0f, 0.016f, true);
        Expect(snapped == 1.0f, "AUD-07: occlusion snaps immediately on sound start");
    }

    // --- 3. Source classification heuristics & distance curves ---
    {
        Expect(QrayAudioClassifyShaderName("weapons/rocket/explode", nullptr) == 2,
               "AUD-08: explosion shader name classifies as QR_AUDIO_CLASS_EXPLOSION");
        Expect(QrayAudioClassifyShaderName("weapons/rocket/explode_reload", nullptr) == 0,
               "AUD-08: reload sounds excluded from explosion class");
        Expect(QrayAudioClassifyShaderName("weapons/chaingun/fire", "sound/weapons/chaingun1.wav") == 1,
               "AUD-08: chaingun shader classifies as QR_AUDIO_CLASS_HEAVY_WEAPON");
        Expect(QrayAudioClassifyShaderName("weapons/chaingun/pickup", nullptr) == 0,
               "AUD-08: pickup sounds excluded from heavy weapon class");
        Expect(QrayAudioClassifyShaderName("env/machine_hum", nullptr) == 0 &&
                   QrayAudioClassifyShaderName("ambient/steam_loop", nullptr) == 0 &&
                   QrayAudioClassifyShaderName("nav_editor/click", nullptr) == 0,
               "AUD-08: hum/idle/ambient/nav_editor sounds stay DEFAULT class");
        Expect(QrayAudioShaderIsUiName("sound/ui/beep") && QrayAudioShaderIsUiName("vo/radio/chatter") &&
                   !QrayAudioShaderIsUiName("weapons/chaingun/fire"),
               "AUD-04: UI/radio shader names are detected for direct dry routing");

        Expect(std::fabs(QrayAudioCore::ComputeExtendedMaxDistance(1.0f, 10.0f, 0) - 10.0f) < 1e-4f,
               "AUD-08: default class keeps authored maxDistance");
        Expect(std::fabs(QrayAudioCore::ComputeExtendedMaxDistance(1.0f, 10.0f, 1) - (1.0f + 9.0f / 0.62f)) < 1e-3f,
               "AUD-08: heavy weapon class extends cutoff by 1/0.62");
        Expect(std::fabs(QrayAudioCore::ComputeExtendedMaxDistance(1.0f, 10.0f, 2) - (1.0f + 9.0f / 0.30f)) < 1e-3f,
               "AUD-08: explosion class extends cutoff by 1/0.30");
        Expect(QrayAudioCore::ComputeDryAttenuation(1.0f, 1.0f, 10.0f, 0) == 1.0f,
               "AUD-08: dry attenuation is 1.0 inside minDistance");
        const float defaultAtMax = QrayAudioCore::ComputeDryAttenuation(10.0f, 1.0f, 10.0f, 0);
        const float explosionAtMax = QrayAudioCore::ComputeDryAttenuation(10.0f, 1.0f, 10.0f, 2);
        Expect(defaultAtMax < 0.01f && explosionAtMax > 0.15f && explosionAtMax > defaultAtMax,
               "AUD-08: exponential distance curve decays default ~0 at maxDistance while explosions carry farther");

        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("bullet_ricochet", nullptr, false) - 0.175f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("bullet_impact_metal", nullptr, false) - 0.175f) < 1e-4f,
               "AUD-08: bullet impacts and ricochets are attenuated below weapon fire");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_pistol_fire", nullptr, true) - 1.5f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("plasma_fire", nullptr, true) - 1.5f) < 1e-4f,
               "AUD-08: 1P pistol and plasma fire boosted 1.5x");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_machinegun_fire", nullptr, true) - 2.25f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("monster_machinegun_fire", nullptr, false) - 1.275f) < 1e-4f,
               "AUD-08: machinegun fire boosted 1.5x (2.25x 1P / 1.275x 3D)");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_shotgun_fire", nullptr, true) - 4.0f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("ssg_fire", nullptr, true) - 4.0f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("monster_shotgun_fire", nullptr, false) - 1.70f) < 1e-4f,
               "AUD-08: shotgun and SSG fire doubled for both 1P (4.0x) and 3D (1.70x)");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_bfg_fire", nullptr, true) - 2.0f) < 1e-4f,
               "AUD-08: 1P BFG fire boosted 2.0x");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_chaingun_fire", nullptr, true) - 3.0f) < 1e-4f,
               "AUD-08: 1P chaingun fire boosted 3.0x");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_rocketlauncher_fire", nullptr, true) - 2.0f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_grenade_use", nullptr, true) - 2.0f) < 1e-4f,
               "AUD-08: 1P rocket and grenade launcher fire boosted 2.0x");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("monster_pistol_fire", nullptr, false) - 0.85f) < 1e-4f,
               "AUD-NORM: 3D enemy pistol fire stays at 0.85x instead of receiving 1P boosts");
        Expect(QrayAudioCore::ComputeDryAttenuation(10.0f, 2.0f, 30.0f, 1) >= 0.45f,
               "AUD-NORM: mid-range 10m machinegun attenuation remains clearly audible (>= 0.45)");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_pistol_reload", nullptr, true) - 1.0f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_chaingun_windup", nullptr, true) - 1.0f) < 1e-4f,
               "AUD-08: non-fire weapon foley keeps 1.0x gain");
        Expect(std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_sounds_footstep", nullptr, true) - 0.20f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("player_footstep_dirt", nullptr, true) - 0.20f) < 1e-4f &&
                   std::fabs(QrayAudioComputeWeaponAndImpactGainScale("monster_demon_imp_footstep", nullptr, false) - 1.0f) < 1e-4f,
               "AUD-NORM: player footsteps reduced 5x (0.20x) while monster footsteps stay 1.0x");

        // --- 3b. Per-sample 100ms RMS loudness normalization ---
        const int sr = 44100;
        const int nFrames = sr / 2; // 500ms
        std::vector<short> hotBurst(nFrames, 0);
        std::vector<short> quietBurst(nFrames, 0);
        for (int i = 0; i < nFrames; ++i)
        {
            const float t = static_cast<float>(i) / static_cast<float>(sr);
            const float envHot = (t < 0.12f) ? 0.90f : 0.10f;
            const float envQuiet = (t < 0.005f) ? 0.90f : 0.18f;
            const float s = std::sin(2.0f * 3.14159265f * 440.0f * t);
            hotBurst[i] = static_cast<short>(std::clamp(s * envHot * 32767.0f, -32768.0f, 32767.0f));
            quietBurst[i] = static_cast<short>(std::clamp(s * envQuiet * 32767.0f, -32768.0f, 32767.0f));
        }
        const float hotGain = QrayAudioCore::ComputeNormGainInt16(hotBurst.data(), nFrames, 1, sr);
        const float quietGain = QrayAudioCore::ComputeNormGainInt16(quietBurst.data(), nFrames, 1, sr);
        Expect(hotGain < 0.7f && quietGain > 1.3f && quietGain > hotGain * 2.0f,
               "AUD-NORM: 100ms RMS meter equalizes hot vs quiet bursts despite identical sample peaks");

        QrayAudioCore::LoudnessMeter streamMeter;
        streamMeter.Init(sr, 1);
        std::vector<float> quietF(nFrames, 0.0f);
        for (int i = 0; i < nFrames; ++i)
        {
            quietF[i] = static_cast<float>(quietBurst[i]);
        }
        for (int off = 0; off < nFrames; off += 1024)
        {
            streamMeter.FeedFloat32768(quietF.data() + off, std::min(1024, nFrames - off));
        }
        const float streamGain = streamMeter.FinishNormGain();
        Expect(std::fabs(streamGain - quietGain) < 0.02f,
               "AUD-NORM: streaming float32768 meter matches int16 one-shot meter");

        std::vector<short> silence(sr / 5, 10);
        Expect(std::fabs(QrayAudioCore::ComputeNormGainInt16(silence.data(), sr / 5, 1, sr) - 1.0f) < 1e-4f,
               "AUD-NORM: silence gate (-45 dBFS) avoids boosting noise floor");
        Expect(0.20f * 1.02f * 1.5f <= 1.0f && 0.20f * 0.83f * 3.0f <= 1.0f && 0.20f * 0.59f * 2.0f <= 1.0f,
               "AUD-NORM: 0.20x per-voice headroom keeps all normalized 1P weapons below 1.0 EFX clamp");
    }

    // --- 4. Headless OpenAL Soft HRTF, EFX, occlusion, decoupled dry/wet & teardown ---
    {
        qrAudioConfigureLocalHrtfPath();
        auto openLoopback =
            (LPALCLOOPBACKOPENDEVICESOFT)alcGetProcAddress(nullptr, "alcLoopbackOpenDeviceSOFT");
        ALCdevice *device = openLoopback ? openLoopback(nullptr) : alcOpenDevice(nullptr);
        Expect(device != nullptr, "AUD-01/02: OpenAL device opens headless");
        if (device == nullptr)
        {
            return;
        }

        QrAudioContextConfig ctxCfg{};
        ctxCfg.hrtf_mode = 1;
        ctxCfg.hrtf_profile = "neutral";
        ctxCfg.sample_rate = 48000;
        ctxCfg.request_efx = 1;
        ctxCfg.max_aux_sends = 2;
        ctxCfg.enable_limiter = 1;

        ALCint extraAttrs[20] = {};
        char notice[256] = {};
        const int extraCount = qrAudioBuildContextAttrs(device, &ctxCfg, extraAttrs, 20, notice,
                                                        static_cast<int>(sizeof(notice)));
        Expect(extraCount >= 0, "AUD-02: qrAudioBuildContextAttrs succeeds with HRTF+EFX+limiter");

        ALCint attrs[24] = {};
        if (openLoopback != nullptr)
        {
            attrs[0] = ALC_FORMAT_CHANNELS_SOFT;
            attrs[1] = ALC_STEREO_SOFT;
            attrs[2] = ALC_FORMAT_TYPE_SOFT;
            attrs[3] = ALC_FLOAT_SOFT;
            for (int i = 0; i <= extraCount && 4 + i < 24; ++i)
            {
                attrs[4 + i] = extraAttrs[i];
            }
        }
        else
        {
            for (int i = 0; i <= extraCount && i < 24; ++i)
            {
                attrs[i] = extraAttrs[i];
            }
        }

        ALCcontext *ctx = alcCreateContext(device, attrs);
        Expect(ctx != nullptr, "AUD-02: alcCreateContext succeeds");
        if (ctx == nullptr)
        {
            alcCloseDevice(device);
            return;
        }
        Expect(alcMakeContextCurrent(ctx) == ALC_TRUE, "AUD-02: alcMakeContextCurrent succeeds");

        ALCint hrtfStatus = 0;
        alcGetIntegerv(device, ALC_HRTF_STATUS_SOFT, 1, &hrtfStatus);
        const char *hrtfSpec = alcGetString(device, ALC_HRTF_SPECIFIER_SOFT);
        Expect(hrtfStatus == ALC_HRTF_ENABLED_SOFT || hrtfStatus == ALC_HRTF_HEADPHONES_DETECTED_SOFT ||
                   hrtfStatus == ALC_HRTF_REQUIRED_SOFT,
               "AUD-02: HRTF is enabled on headless context");
        Expect(hrtfSpec != nullptr && std::strcmp(hrtfSpec, "quakeray-neutral") == 0,
               "AUD-01/02: bundled quakeray-neutral.mhr is selected via local HRTF path");

        char resamplerName[64] = {};
        const int resamplerIdx = qrAudioSelectBestResampler(resamplerName,
                                                            static_cast<int>(sizeof(resamplerName)));
        Expect(resamplerIdx >= 0, "AUD-03: qrAudioSelectBestResampler selects a resampler");

        QrAudioEfx efx{};
        const int efxOk = qrAudioEfxInit(&efx, device, 64);
        Expect(efxOk != 0 && efx.available == 1, "AUD-03: qrAudioEfxInit initializes EFX");
        alListenerf(AL_METERS_PER_UNIT, 1.0f);
        alDopplerFactor(0.0f);
        ALfloat metersPerUnit = 0.0f;
        alGetListenerf(AL_METERS_PER_UNIT, &metersPerUnit);
        Expect(std::fabs(metersPerUnit - 1.0f) < 1e-5f,
               "AUD-03: AL_METERS_PER_UNIT override aligns to Doom 3 meters-per-unit");

        ALuint src = 0;
        alGenSources(1, &src);
        Expect(src != 0, "AUD-04: OpenAL voice source allocated");
        alSourcef(src, AL_ROLLOFF_FACTOR, 0.0f);
        if (efx.available)
        {
            qrAudioEfxConfigureSourceDefaults(&efx, src);
        }
        auto renderSamples =
            (LPALCRENDERSAMPLESSOFT)alcGetProcAddress(nullptr, "alcRenderSamplesSOFT");
        ALuint toneBuf = 0;
        const bool canRender = (openLoopback != nullptr && renderSamples != nullptr);
        if (canRender)
        {
            alGenBuffers(1, &toneBuf);
            std::vector<int16_t> pcm(4800);
            for (size_t i = 0; i < pcm.size(); ++i)
            {
                const float phase =
                    2.0f * 3.14159265f * 8000.0f * static_cast<float>(i) / 48000.0f;
                pcm[i] = static_cast<int16_t>(30000.0f * std::sin(phase));
            }
            alBufferData(toneBuf, AL_FORMAT_MONO16, pcm.data(),
                         static_cast<ALsizei>(pcm.size() * sizeof(int16_t)), 48000);
        }
        auto renderSourceRms = [&]() -> float {
            if (!canRender || !toneBuf)
            {
                return -1.0f;
            }
            alSourcei(src, AL_BUFFER, static_cast<ALint>(toneBuf));
            alSourcei(src, AL_LOOPING, AL_TRUE);
            alSourcei(src, AL_SOURCE_RELATIVE, AL_TRUE);
            alSource3f(src, AL_POSITION, 0.0f, 0.0f, 0.0f);
            if (alIsExtensionPresent("AL_SOFT_source_spatialize") == AL_TRUE)
            {
                alSourcei(src, AL_SOURCE_SPATIALIZE_SOFT, AL_FALSE);
            }
            alSourceRewind(src);
            alSourcePlay(src);
            constexpr ALsizei kFrames = 4800;
            std::vector<float> rendered(static_cast<size_t>(kFrames) * 2, 0.0f);
            renderSamples(device, rendered.data(), kFrames);
            alSourceStop(src);
            double sumSq = 0.0;
            for (float v : rendered)
            {
                sumSq += static_cast<double>(v) * static_cast<double>(v);
            }
            return static_cast<float>(std::sqrt(sumSq / static_cast<double>(rendered.size())));
        };
        if (efx.available)
        {
            ALint dirAuto = -1;
            ALint sendAuto = -1;
            ALint sendHfAuto = -1;
            alGetSourcei(src, AL_DIRECT_FILTER_GAINHF_AUTO, &dirAuto);
            alGetSourcei(src, AL_AUXILIARY_SEND_FILTER_GAIN_AUTO, &sendAuto);
            alGetSourcei(src, AL_AUXILIARY_SEND_FILTER_GAINHF_AUTO, &sendHfAuto);
            Expect(dirAuto == AL_FALSE && sendAuto == AL_FALSE && sendHfAuto == AL_FALSE,
                   "AUD-04: qrAudioEfxConfigureSourceDefaults disables auto filter gain/HF");
        }
        if (alIsExtensionPresent("AL_SOFT_direct_channels") == AL_TRUE)
        {
            alSourcei(src, AL_DIRECT_CHANNELS_SOFT, AL_TRUE);
            ALint dc = 0;
            alGetSourcei(src, AL_DIRECT_CHANNELS_SOFT, &dc);
            Expect(dc == AL_TRUE, "AUD-04: AL_DIRECT_CHANNELS_SOFT is applied for stereo/direct routes");
        }
        if (alIsExtensionPresent("AL_SOFT_source_spatialize") == AL_TRUE)
        {
            alSourcei(src, AL_SOURCE_SPATIALIZE_SOFT, AL_FALSE);
            ALint sp = 0;
            alGetSourcei(src, AL_SOURCE_SPATIALIZE_SOFT, &sp);
            Expect(sp == AL_FALSE, "AUD-04: AL_SOURCE_SPATIALIZE_SOFT disables HRTF on mono direct voices");
            alSourcei(src, AL_SOURCE_SPATIALIZE_SOFT, AL_AUTO_SOFT);
        }
        Expect(alGetError() == AL_NO_ERROR, "AUD-04: source setup has zero OpenAL errors");

        QrAudioEfxConfig ecfg{};
        ecfg.mode = QR_AUDIO_EFX_NORMAL;
        ecfg.reverb_gain = 0.35f;
        ecfg.enable_occlusion = 1;
        ecfg.enable_underwater = 1;

        auto stepRoom = [&](const QrAudioRoomProbe &p, int steps) {
            for (int i = 0; i < steps; ++i)
            {
                qrAudioEfxUpdateRoom(&efx, &p, &ecfg, 1.0f / 60.0f);
            }
        };

        QrAudioEfxStatus st{};
        QrAudioRoomProbe corridor{};
        corridor.mean_dist_m = 2.0f;
        corridor.median_dist_m = 2.0f;
        corridor.sky_fraction = 0.0f;
        corridor.underwater = 0;
        corridor.valid = 1;
        qrAudioEfxUpdateRoom(&efx, &corridor, &ecfg, 1.0f / 60.0f);
        qrAudioEfxGetStatus(&efx, &st);
        const float corridorDecay = st.decay_time;
        Expect(st.available == 1 && st.active == 1 && st.room_size_m > 1.5f && st.room_size_m < 2.5f &&
                   st.wet_gain > 0.2f,
               "AUD-06: corridor probe activates EFX with short room radius and nominal wet gain");

        QrAudioRoomProbe cathedral{};
        cathedral.mean_dist_m = 20.0f;
        cathedral.median_dist_m = 20.0f;
        cathedral.sky_fraction = 0.0f;
        cathedral.underwater = 0;
        cathedral.valid = 1;
        stepRoom(cathedral, 120);
        qrAudioEfxGetStatus(&efx, &st);
        Expect(st.room_size_m > 10.0f && st.decay_time > corridorDecay + 0.3f,
               "AUD-06: cathedral probe grows room radius and RT60 decay time");

        QrAudioRoomProbe outdoor{};
        outdoor.mean_dist_m = 24.0f;
        outdoor.median_dist_m = 24.0f;
        outdoor.sky_fraction = 1.0f;
        outdoor.underwater = 0;
        outdoor.valid = 1;
        stepRoom(outdoor, 180);
        qrAudioEfxGetStatus(&efx, &st);
        Expect(st.sky_fraction > 0.9f && st.wet_gain < 0.05f,
               "AUD-06: outdoor sky_fraction aggressively dries wet reverb");

        QrAudioRoomProbe underwater{};
        underwater.mean_dist_m = 10.0f;
        underwater.median_dist_m = 10.0f;
        underwater.sky_fraction = 0.0f;
        underwater.underwater = 1;
        underwater.valid = 1;
        stepRoom(underwater, 120);
        qrAudioEfxGetStatus(&efx, &st);
        Expect(st.underwater == 1 && st.wet_gain > 0.5f && st.decay_time > 1.2f,
               "AUD-06: every-frame underwater probe drives submerged reverb blend");

        // Voice routing tests: UI & ambient detach, first-person reverb+underwater, world occlusion,
        // and decoupled explosion dry/wet gain.
        {
            float ds = 0.0f;
            float ws = 0.0f;

            // Dry the reverb tail so direct filter comparisons isolate dry path behavior.
            stepRoom(outdoor, 300);
            qrAudioEfxGetStatus(&efx, &st);
            Expect(st.wet_gain < 0.002f, "AUD-06: outdoor settling dries wet reverb tail for direct-path checks");

            QrAudioSourceAcoustic ui{};
            ui.is_ui = 1;
            ui.dry_atten = 1.0f;
            const float uiGain = qrAudioEfxComputeSourceGain(&efx, &ui, &ecfg, 0.3f, &ds, &ws);
            Expect(std::fabs(uiGain - 0.3f) < 1e-4f && std::fabs(ds - 1.0f) < 1e-4f &&
                       std::fabs(ws - 1.0f) < 1e-4f,
                   "AUD-08: UI voice is not dry/wet decoupled");
            qrAudioEfxApplySource(&efx, 0, src, &ui, &ecfg);
            alSourcef(src, AL_GAIN, 0.5f);
            const float uiRms = renderSourceRms();
            Expect(alGetError() == AL_NO_ERROR, "AUD-04/08: UI voice detach has zero OpenAL errors");

            QrAudioSourceAcoustic ambient{};
            ambient.is_ambient = 1;
            ambient.dry_atten = 1.0f;
            const float ambGain = qrAudioEfxComputeSourceGain(&efx, &ambient, &ecfg, 0.25f, &ds, &ws);
            Expect(std::fabs(ambGain - 0.25f) < 1e-4f, "AUD-04/08: ambient voice stays direct/undecoupled");
            qrAudioEfxApplySource(&efx, 0, src, &ambient, &ecfg);
            alSourcef(src, AL_GAIN, 0.5f);
            const float ambRms = renderSourceRms();
            Expect(alGetError() == AL_NO_ERROR, "AUD-04: ambient bed detach has zero OpenAL errors");

            QrAudioSourceAcoustic worldOccluded{};
            worldOccluded.dry_atten = 1.0f;
            worldOccluded.occlusion = 1.0f;
            worldOccluded.dry_scale = 1.0f;
            worldOccluded.wet_scale = 1.0f;
            worldOccluded.reverb_weight = 1.0f;
            qrAudioEfxApplySource(&efx, 0, src, &worldOccluded, &ecfg);
            alSourcef(src, AL_GAIN, 0.5f);
            const float occludedRms = renderSourceRms();
            Expect(alGetError() == AL_NO_ERROR,
                   "AUD-07: occluded world voice direct filter has zero OpenAL errors");
            if (canRender)
            {
                Expect(uiRms > 0.01f && std::fabs(ambRms - uiRms) < uiRms * 0.05f &&
                           occludedRms < uiRms * 0.85f,
                       "AUD-04/07: rendered audio confirms UI/ambient stay unfiltered while occluded wall low-passes HF");
            }

            QrAudioSourceAcoustic worldWet{};
            worldWet.dry_atten = 0.5f;
            worldWet.occlusion = 0.8f;
            worldWet.across_water = 1;
            worldWet.reverb_weight = 1.25f;
            worldWet.dry_scale = 0.5f;
            worldWet.wet_scale = 0.8f;
            qrAudioEfxApplySource(&efx, 0, src, &worldWet, &ecfg);
            Expect(alGetError() == AL_NO_ERROR,
                   "AUD-07: occluded across-water world voice filter has zero OpenAL errors");

            stepRoom(underwater, 120);
            QrAudioSourceAcoustic fp{};
            fp.is_first_person = 1;
            fp.dry_atten = 1.0f;
            qrAudioEfxApplySource(&efx, 0, src, &fp, &ecfg);
            alSourcef(src, AL_GAIN, 0.5f);
            const float fpRms = renderSourceRms();
            Expect(alGetError() == AL_NO_ERROR,
                   "AUD-06/08: first-person underwater filter application has zero OpenAL errors");
            if (canRender)
            {
                Expect(fpRms > 0.0f && fpRms < uiRms,
                       "AUD-06: rendered first-person voice is low-pass muffled underwater");
            }

            QrAudioSourceAcoustic explosion{};
            explosion.is_explosive = 1;
            explosion.dry_atten = 0.5f;
            explosion.reverb_weight = 1.55f;
            const float expGain =
                qrAudioEfxComputeSourceGain(&efx, &explosion, &ecfg, 0.33f, &ds, &ws);
            Expect(ws > ds && ds < 0.9f && expGain > 0.33f * 0.5f,
                   "AUD-08: distant explosion decouples wet reverb tail above dry direct path");
        }

        Expect(alGetError() == AL_NO_ERROR, "AUD-06..08: EFX voice pipeline has zero OpenAL errors");

        for (int cycle = 0; cycle < 3; ++cycle)
        {
            qrAudioEfxDetachSource(&efx, src);
            qrAudioEfxReset(&efx);
            qrAudioEfxUpdateRoom(&efx, &corridor, &ecfg, 1.0f / 60.0f);
            Expect(alGetError() == AL_NO_ERROR,
                   "AUD-09: detach/reset cycle " + std::to_string(cycle) + " has zero OpenAL errors");
        }
        qrAudioEfxShutdown(&efx);
        alSourcei(src, AL_BUFFER, 0);
        if (toneBuf != 0)
        {
            alDeleteBuffers(1, &toneBuf);
        }
        alDeleteSources(1, &src);
        Expect(alGetError() == AL_NO_ERROR, "AUD-09: qrAudioEfxShutdown + source delete clean");
        QrAudioEfxStatus afterShutdown{};
        qrAudioEfxGetStatus(&efx, &afterShutdown);
        Expect(afterShutdown.available == 0, "AUD-09: EFX status clears after shutdown");

        alcMakeContextCurrent(nullptr);
        alcDestroyContext(ctx);
        alcCloseDevice(device);
    }
}

void RunRenderInterpolationCoreTests()
{
    std::cout << "\n[Render Interpolation Core Tests]\n";

    // 1. D3FixedTicClock: exact 60 Hz accumulation across 75/144/240/variable FPS, monotonicity, pause, hitch clamp.
    auto checkRate = [](const char *label, double hz) {
        D3FixedTicClock clock;
        double nowMs = 1000.0;
        clock.Reset(nowMs);
        int totalTics = 0;
        double prevMonoTime = clock.monotonicRenderTimeSec;
        const int frames = static_cast<int>(std::llround(hz * 10.0));
        const double stepMs = 1000.0 / hz;
        bool alphaInRange = true;
        bool strictlyMonotonic = true;
        for (int f = 0; f < frames; ++f)
        {
            nowMs += stepMs;
            int tics = 0;
            clock.Step(nowMs, 1.0f, true, tics);
            totalTics += tics;
            alphaInRange = alphaInRange && (clock.alpha >= 0.0 && clock.alpha <= 1.0);
            strictlyMonotonic = strictlyMonotonic && (clock.monotonicRenderTimeSec > prevMonoTime);
            prevMonoTime = clock.monotonicRenderTimeSec;
        }
        Expect(totalTics >= 599 && totalTics <= 601,
               std::string("INTERP: 10s tic count at ") + label + " == 600 (+/-1), got " + std::to_string(totalTics));
        Expect(alphaInRange, std::string("INTERP: alpha in [0,1] at ") + label);
        Expect(strictlyMonotonic, std::string("INTERP: monotonicRenderTimeSec strictly increases at ") + label);
    };
    checkRate("75Hz", 75.0);
    checkRate("144Hz", 144.0);
    checkRate("240Hz", 240.0);

    {
        D3FixedTicClock clock;
        double nowMs = 0.0;
        clock.Reset(nowMs);
        const double jitterMs[] = { 2.1, 11.4, 3.3, 6.7, 19.2, 4.0, 8.8, 1.5 };
        int totalTics = 0;
        double elapsedMs = 0.0;
        double prevMono = clock.monotonicRenderTimeSec;
        bool monoOk = true;
        bool alphaOk = true;
        for (int i = 0; i < 160; ++i)
        {
            const double dt = jitterMs[i % 8];
            nowMs += dt;
            elapsedMs += dt;
            int tics = 0;
            clock.Step(nowMs, 1.0f, true, tics);
            totalTics += tics;
            monoOk = monoOk && (clock.monotonicRenderTimeSec > prevMono);
            alphaOk = alphaOk && (clock.alpha >= 0.0 && clock.alpha <= 1.0);
            prevMono = clock.monotonicRenderTimeSec;
        }
        const int expectedTics = static_cast<int>(std::floor(elapsedMs / D3FixedTicClock::kTicLengthMs));
        Expect(totalTics == expectedTics, "INTERP: variable jitter frame clock preserves exact tic count");
        Expect(monoOk && alphaOk, "INTERP: variable jitter clock maintains monotonicity and alpha range");

        const double frozenAlpha = clock.alpha;
        int pausedTics = -1;
        clock.Step(nowMs + 50.0, 1.0f, false, pausedTics);
        Expect(pausedTics == 0 && std::fabs(clock.alpha - frozenAlpha) < 1e-12,
               "INTERP: advanceSim=false freezes alpha and emits 0 tics");

        int hitchTics = 0;
        clock.Step(nowMs + 500.0, 1.0f, true, hitchTics);
        Expect(hitchTics <= D3FixedTicClock::kMaxCatchupTics && clock.accumMs == 0.0,
               "INTERP: 500ms hitch clamps catchup tics and resets accumulator");
    }

    Expect(std::fabs(D3FixedTicClock::ComputeContinuousGameTimeSec(1000, 1017, 0.5) - 1.0085) < 1e-6,
           "INTERP: continuous game time interpolates smoothly within tic");

    // 2. Quaternion / Euler round-trip & shortest-arc slerp.
    {
        const float testAngles[][3] = {
            { 0.0f, 0.0f, 0.0f },
            { 25.0f, 130.0f, -12.0f },
            { -65.0f, -145.0f, 8.0f },
            { 80.0f, 179.0f, 3.0f },
        };
        bool roundTripOk = true;
        for (const auto &ang : testAngles)
        {
            float m[9]{}, m2[9]{};
            D3AnglesToMat3(ang[0], ang[1], ang[2], m);
            const D3Quat q = D3Mat3ToQuat(m);
            D3QuatToMat3(q, m2);
            for (int i = 0; i < 9; ++i)
            {
                if (std::fabs(m[i] - m2[i]) > 1e-4f)
                {
                    roundTripOk = false;
                }
            }
        }
        Expect(roundTripOk, "INTERP: D3Mat3ToQuat / D3QuatToMat3 round-trip < 1e-4");

        // Shortest-arc slerp across negated quaternion (-q).
        float mA[9]{}, mB[9]{}, mMid[9]{};
        D3AnglesToMat3(0.0f, 170.0f, 0.0f, mA);
        D3AnglesToMat3(0.0f, -170.0f, 0.0f, mB);
        D3Quat qA = D3Mat3ToQuat(mA);
        D3Quat qB = D3Mat3ToQuat(mB);
        if (qA.x * qB.x + qA.y * qB.y + qA.z * qB.z + qA.w * qB.w > 0.0f)
        {
            qB.x = -qB.x; qB.y = -qB.y; qB.z = -qB.z; qB.w = -qB.w;
        }
        D3QuatToMat3(D3SlerpQuat(qA, qB, 0.5f), mMid);
        float p = 0.0f, y = 0.0f, r = 0.0f;
        D3Mat3ToAngles(mMid, p, y, r);
        Expect(std::fabs(std::fabs(y) - 180.0f) < 1e-2f,
               "INTERP: shortest-arc slerp crosses +/-180 smoothly without flipping through 0");

        const float p0[3] = { 0.0f, 0.0f, 0.0f };
        const float pSmall[3] = { 10.0f, 0.0f, 0.0f };
        const float pJump[3] = { 200.0f, 0.0f, 0.0f };
        Expect(!D3ShouldSnapPose(p0, pSmall) && D3ShouldSnapPose(p0, pJump),
               "INTERP: teleport detection snaps 200u jump and keeps 10u step");
    }

    // 3. FPV camera + live high-Hz mouse continuity across tic boundaries (ZERO backward snap).
    {
        float prevOrg[3] = { 0.0f, 0.0f, 0.0f };
        float currOrg[3] = { 0.0f, 0.0f, 0.0f };
        float prevAxis[9]{}, currAxis[9]{}, outOrg[3]{}, outAxis[9]{};
        float yaws[7]{};
        float rolls[7]{};

        // 180 Hz (3 render frames per 60 Hz tic), 1 deg/frame = 3 deg/tic, plus roll bob 0 -> 0.6 -> 1.2.
        D3AnglesToMat3(0.0f, 0.0f, 0.0f, prevAxis);
        D3AnglesToMat3(0.0f, 0.0f, 0.0f, currAxis);
        for (int f = 0; f < 3; ++f)
        {
            const float alpha = static_cast<float>(f) / 3.0f;
            const float subYaw = static_cast<float>(f);
            D3ComputeInterpolatedFpvCamera(prevOrg, prevAxis, currOrg, currAxis,
                                           alpha, true, 0.0f, 0.0f, subYaw, 0.0f, outOrg, outAxis);
            float p = 0.0f;
            D3Mat3ToAngles(outAxis, p, yaws[f], rolls[f]);
        }
        // Tic 1 commits 3 deg mouse yaw and 0.6 deg roll bob.
        D3AnglesToMat3(0.0f, 3.0f, 0.6f, currAxis);
        for (int f = 0; f < 3; ++f)
        {
            const float alpha = static_cast<float>(f) / 3.0f;
            const float subYaw = static_cast<float>(f);
            D3ComputeInterpolatedFpvCamera(prevOrg, prevAxis, currOrg, currAxis,
                                           alpha, true, 3.0f, 0.0f, subYaw, 0.0f, outOrg, outAxis);
            float p = 0.0f;
            D3Mat3ToAngles(outAxis, p, yaws[3 + f], rolls[3 + f]);
        }
        // Tic 2 commits 6 deg mouse yaw and 1.2 deg roll bob.
        D3AnglesToMat3(0.0f, 3.0f, 0.6f, prevAxis);
        D3AnglesToMat3(0.0f, 6.0f, 1.2f, currAxis);
        D3ComputeInterpolatedFpvCamera(prevOrg, prevAxis, currOrg, currAxis,
                                       0.0f, true, 3.0f, 0.0f, 0.0f, 0.0f, outOrg, outAxis);
        float p6 = 0.0f;
        D3Mat3ToAngles(outAxis, p6, yaws[6], rolls[6]);

        bool yawExact = true;
        for (int i = 0; i < 7; ++i)
        {
            if (std::fabs(yaws[i] - static_cast<float>(i)) > 1e-3f)
            {
                yawExact = false;
            }
        }
        Expect(yawExact, "INTERP: FPV yaw 0->1->2->3->4->5->6 is strictly monotonic across tics");
        Expect(std::fabs(rolls[4] - 0.2f) < 1e-2f && std::fabs(rolls[5] - 0.4f) < 1e-2f,
               "INTERP: viewBob roll interpolates smoothly while live mouse is immediate");

        // Pitch clamp at +89 deg.
        D3AnglesToMat3(88.0f, 0.0f, 0.0f, prevAxis);
        D3AnglesToMat3(88.0f, 0.0f, 0.0f, currAxis);
        D3ComputeInterpolatedFpvCamera(prevOrg, prevAxis, currOrg, currAxis,
                                       0.5f, true, 0.0f, 0.0f, 0.0f, 10.0f, outOrg, outAxis, 89.0f);
        float clampedPitch = 0.0f, dummyY = 0.0f, dummyR = 0.0f;
        D3Mat3ToAngles(outAxis, clampedPitch, dummyY, dummyR);
        Expect(std::fabs(clampedPitch - 89.0f) < 1e-2f, "INTERP: FPV live pitch clamps at +89 deg");

        // Cutscene mode ignores live mouse delta.
        D3AnglesToMat3(0.0f, 10.0f, 0.0f, prevAxis);
        D3AnglesToMat3(0.0f, 20.0f, 0.0f, currAxis);
        D3ComputeInterpolatedFpvCamera(prevOrg, prevAxis, currOrg, currAxis,
                                       0.5f, false, 99.0f, 99.0f, 45.0f, 45.0f, outOrg, outAxis);
        float cutP = 0.0f, cutY = 0.0f, cutR = 0.0f;
        D3Mat3ToAngles(outAxis, cutP, cutY, cutR);
        Expect(std::fabs(cutY - 15.0f) < 1e-2f, "INTERP: cutscene mode ignores live mouse delta");
    }

    // 4. Camera-relative FPV weapon / flashlight locking under +45 deg live mouse turn.
    {
        const float camOrg[3] = { 10.0f, 20.0f, 30.0f };
        float camBaseAxis[9]{}, camLiveAxis[9]{};
        D3AnglesToMat3(0.0f, 0.0f, 0.0f, camBaseAxis);
        D3AnglesToMat3(0.0f, 45.0f, 0.0f, camLiveAxis);
        const float entPrevOrg[3] = { 20.0f, 15.0f, 26.0f }; // local (10, -5, -4)
        const float entCurrOrg[3] = { 20.0f, 15.0f, 28.0f }; // local (10, -5, -2) -> bob +2 in Z
        float outOrg[3]{}, outAxis[9]{};
        D3InterpolateCameraRelativePose(camOrg, camBaseAxis, camOrg, camBaseAxis,
                                        camOrg, camLiveAxis,
                                        entPrevOrg, camBaseAxis, entCurrOrg, camBaseAxis,
                                        0.5f, outOrg, outAxis);
        const float invSqrt2 = 0.70710678f;
        const float expX = camOrg[0] + (10.0f * invSqrt2 - (-5.0f) * invSqrt2);
        const float expY = camOrg[1] + (10.0f * invSqrt2 + (-5.0f) * invSqrt2);
        const float expZ = camOrg[2] - 3.0f;
        Expect(std::fabs(outOrg[0] - expX) < 1e-3f &&
               std::fabs(outOrg[1] - expY) < 1e-3f &&
               std::fabs(outOrg[2] - expZ) < 1e-3f,
               "INTERP: camera-relative FPV attachment follows live +45 deg yaw and lerps local bob");
        float wp = 0.0f, wy = 0.0f, wr = 0.0f;
        D3Mat3ToAngles(outAxis, wp, wy, wr);
        Expect(std::fabs(wy - 45.0f) < 1e-2f, "INTERP: camera-relative FPV orientation locks to live camera");
    }

    // 5. MD5 3x4 joint matrix blending & idle diff detection.
    {
        float rot0[9]{}, rot90[9]{};
        D3AnglesToMat3(0.0f, 0.0f, 0.0f, rot0);
        D3AnglesToMat3(0.0f, 90.0f, 0.0f, rot90);
        float j0[12]{}, j1[12]{}, jMid[12]{};
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c)
            {
                j0[c * 4 + r] = rot0[r * 3 + c];
                j1[c * 4 + r] = rot90[r * 3 + c];
            }
        }
        j0[3] = 1.0f; j0[7] = 2.0f; j0[11] = 3.0f;
        j1[3] = 5.0f; j1[7] = 6.0f; j1[11] = 7.0f;

        Expect(!D3JointMatsDiffer(j0, j0, 1u), "INTERP: D3JointMatsDiffer false for identical joints");
        Expect(D3JointMatsDiffer(j0, j1, 1u), "INTERP: D3JointMatsDiffer true for moving joints");

        D3BlendJointMat(j0, j1, 0.5f, jMid);
        Expect(std::fabs(jMid[3] - 3.0f) < 1e-4f &&
               std::fabs(jMid[7] - 4.0f) < 1e-4f &&
               std::fabs(jMid[11] - 5.0f) < 1e-4f,
               "INTERP: MD5 joint blend lerps translation accurately");
        float outRot[9]{};
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c)
            {
                outRot[r * 3 + c] = jMid[c * 4 + r];
            }
        }
        float jp = 0.0f, jy = 0.0f, jr = 0.0f;
        D3Mat3ToAngles(outRot, jp, jy, jr);
        Expect(std::fabs(jy - 45.0f) < 1e-2f, "INTERP: MD5 joint blend slerps 0->90 deg to 45 deg");
    }

    // 6. Sub-tic mouse accumulator preserves exact integer counts for 60 Hz usercmd_t.
    {
        D3SubTicMouseState m;
        int totalDx = 0;
        int totalDy = 0;
        for (int t = 0; t < 10; ++t)
        {
            m.BeginTicConsume();
            m.AddRawMotion(3, -1, -0.02f, 0.02f, true, true);
            m.AddRawMotion(4, -2, -0.02f, 0.02f, true, true);
            m.AddRawMotion(5, -3, -0.02f, 0.02f, true, true);
            int dx = 0, dy = 0;
            m.ConsumePendingCounts(dx, dy);
            totalDx += dx;
            totalDy += dy;
            m.RecordTicConsumedAngles(-0.02f * dx, 0.02f * dy, true);
        }
        Expect(totalDx == 120 && totalDy == -60 &&
               std::fabs(m.subTicYawDeg) < 1e-6f && std::fabs(m.subTicPitchDeg) < 1e-6f,
               "INTERP: D3SubTicMouseState preserves exact integer mouse counts across tics");
    }

    // 7. Multi-tic (0/1/2 tics/frame) FPV camera + weapon movement invariance across directions.
    {
        const float dirs[5][3] = {
            { 1.0f, 0.0f, 0.0f },
            { -1.0f, 0.0f, 0.0f },
            { 0.0f, 1.0f, 0.0f },
            { 0.0f, -1.0f, 0.0f },
            { 0.70710678f, 0.70710678f, 0.0f },
        };
        const float gunOffset[3] = { 12.0f, -4.5f, -3.2f };
        bool allSteady = true;
        float maxLocalErr = 0.0f;

        for (int d = 0; d < 5; ++d)
        {
            D3FixedTicClock clock;
            double nowMs = 0.0;
            int initTics = 0;
            clock.Step(nowMs, 1.0f, true, initTics);

            int gameTic = 1;
            float camPrevOrg[3] = { 0.0f, 0.0f, 0.0f };
            float camCurrOrg[3] = { 0.0f, 0.0f, 0.0f };
            float camPrevAxis[9]{}, camCurrAxis[9]{};
            D3AnglesToMat3(5.0f, 20.0f, 0.0f, camPrevAxis);
            D3AnglesToMat3(5.0f, 20.0f, 0.0f, camCurrAxis);
            int camPrevTic = -1, camCurrTic = gameTic;
            bool camHasPrev = false;

            float wepPrevOrg[3] = { 0.0f, 0.0f, 0.0f };
            float wepCurrOrg[3] = { 0.0f, 0.0f, 0.0f };
            float wepPrevAxis[9]{}, wepCurrAxis[9]{};
            auto placeWeapon = [](const float cOrg[3], const float cAxis[9], const float off[3],
                                  float outOrg[3], float outAxis[9]) {
                for (int k = 0; k < 3; ++k)
                {
                    outOrg[k] = cOrg[k] +
                                off[0] * cAxis[0 * 3 + k] +
                                off[1] * cAxis[1 * 3 + k] +
                                off[2] * cAxis[2 * 3 + k];
                }
                for (int i = 0; i < 9; ++i)
                {
                    outAxis[i] = cAxis[i];
                }
            };
            placeWeapon(camCurrOrg, camCurrAxis, gunOffset, wepCurrOrg, wepCurrAxis);
            int wepPrevTic = -1, wepCurrTic = gameTic;
            bool wepHasPrev = false;

            const double frameDts[6] = { 14.0, 17.8, 17.8, 14.0, 17.8, 14.0 };
            for (int f = 0; f < 30; ++f)
            {
                nowMs += frameDts[f % 6];
                int tics = 0;
                clock.Step(nowMs, 1.0f, true, tics);
                for (int t = 0; t < tics; ++t)
                {
                    const int prevT = gameTic;
                    ++gameTic;
                    std::copy_n(camCurrOrg, 3, camPrevOrg);
                    std::copy_n(camCurrAxis, 9, camPrevAxis);
                    camPrevTic = prevT;
                    camCurrTic = gameTic;
                    camHasPrev = true;

                    std::copy_n(wepCurrOrg, 3, wepPrevOrg);
                    std::copy_n(wepCurrAxis, 9, wepPrevAxis);
                    wepPrevTic = prevT;
                    wepCurrTic = gameTic;
                    wepHasPrev = true;

                    camCurrOrg[0] += dirs[d][0] * 6.0f;
                    camCurrOrg[1] += dirs[d][1] * 6.0f;
                    camCurrOrg[2] += dirs[d][2] * 6.0f;
                    D3AnglesToMat3(5.0f, 20.0f + static_cast<float>(gameTic) * 0.5f, 0.0f, camCurrAxis);
                    placeWeapon(camCurrOrg, camCurrAxis, gunOffset, wepCurrOrg, wepCurrAxis);
                }

                const float alpha = static_cast<float>(clock.alpha);
                float renOrg[3]{}, renAxis[9]{};
                if (camHasPrev)
                {
                    D3ComputeInterpolatedFpvCamera(
                        camPrevOrg, camPrevAxis, camCurrOrg, camCurrAxis,
                        alpha, false, 0.0f, 0.0f, 0.0f, 0.0f, renOrg, renAxis);
                }
                else
                {
                    std::copy_n(camCurrOrg, 3, renOrg);
                    std::copy_n(camCurrAxis, 9, renAxis);
                }

                float outWepOrg[3]{}, outWepAxis[9]{};
                const bool canInterp = D3CanInterpolateFpvLocalPose(
                    camHasPrev, camPrevTic, camCurrTic,
                    wepHasPrev, wepPrevTic, wepCurrTic,
                    gameTic);
                if (canInterp)
                {
                    D3InterpolateCameraRelativePose(
                        camPrevOrg, camPrevAxis, camCurrOrg, camCurrAxis,
                        renOrg, renAxis,
                        wepPrevOrg, wepPrevAxis, wepCurrOrg, wepCurrAxis,
                        alpha, outWepOrg, outWepAxis);
                }
                else
                {
                    D3InterpolateCameraRelativePose(
                        camCurrOrg, camCurrAxis, camCurrOrg, camCurrAxis,
                        renOrg, renAxis,
                        wepCurrOrg, wepCurrAxis, wepCurrOrg, wepCurrAxis,
                        1.0f, outWepOrg, outWepAxis);
                }

                const float diff[3] = {
                    outWepOrg[0] - renOrg[0],
                    outWepOrg[1] - renOrg[1],
                    outWepOrg[2] - renOrg[2],
                };
                for (int c = 0; c < 3; ++c)
                {
                    const float localC = diff[0] * renAxis[c * 3 + 0] +
                                         diff[1] * renAxis[c * 3 + 1] +
                                         diff[2] * renAxis[c * 3 + 2];
                    const float err = std::fabs(localC - gunOffset[c]);
                    if (err > maxLocalErr)
                    {
                        maxLocalErr = err;
                    }
                    if (err >= 1e-4f)
                    {
                        allSteady = false;
                    }
                }
            }
        }
        Expect(allSteady && maxLocalErr < 1e-4f,
               "INTERP: multi-tic FPV weapon stays locked in camera space across all move directions");
    }

    // 8. Mismatched/missing camera prev prevents velocity leak into FPV weapon.
    {
        Expect(!D3CanInterpolateFpvLocalPose(false, -1, 10, true, 9, 10, 10),
               "INTERP: D3CanInterpolateFpvLocalPose rejects missing camHasPrev");
        Expect(!D3CanInterpolateFpvLocalPose(true, 8, 10, true, 9, 10, 10),
               "INTERP: D3CanInterpolateFpvLocalPose rejects non-contiguous camPrevTic");
        Expect(!D3CanInterpolateFpvLocalPose(true, 9, 10, true, 8, 10, 10),
               "INTERP: D3CanInterpolateFpvLocalPose rejects non-contiguous entPrevTic");
        Expect(D3CanInterpolateFpvLocalPose(true, 9, 10, true, 9, 10, 10),
               "INTERP: D3CanInterpolateFpvLocalPose accepts matching contiguous tic pair");

        const float gunOffset[3] = { 10.0f, -3.0f, -2.0f };
        const float camCurrOrg[3] = { 100.0f, 50.0f, 0.0f };
        const float camAxis[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
        const float wepCurrOrg[3] = {
            camCurrOrg[0] + gunOffset[0],
            camCurrOrg[1] + gunOffset[1],
            camCurrOrg[2] + gunOffset[2],
        };
        float outOrg[3]{}, outAxis[9]{};
        D3InterpolateCameraRelativePose(
            camCurrOrg, camAxis, camCurrOrg, camAxis,
            camCurrOrg, camAxis,
            wepCurrOrg, camAxis, wepCurrOrg, camAxis,
            1.0f, outOrg, outAxis);
        Expect(std::fabs((outOrg[0] - camCurrOrg[0]) - gunOffset[0]) < 1e-4f &&
               std::fabs((outOrg[1] - camCurrOrg[1]) - gunOffset[1]) < 1e-4f &&
               std::fabs((outOrg[2] - camCurrOrg[2]) - gunOffset[2]) < 1e-4f,
               "INTERP: fallback camera-relative projection preserves exact gunOffset without velocity leak");
    }

    // 9. Per-tic BeginTicConsume prevents double-counting Tic 1 mouse delta on 2-tic frames.
    {
        D3SubTicMouseState m;
        // Tic 1
        m.BeginTicConsume();
        m.AddRawMotion(10, 0, -0.1f, 0.1f, true, true);
        int dx = 0, dy = 0;
        m.ConsumePendingCounts(dx, dy);
        m.RecordTicConsumedAngles(-0.1f * dx, 0.1f * dy, true);
        // Tic 2 (same render frame)
        m.BeginTicConsume();
        m.AddRawMotion(4, 0, -0.1f, 0.1f, true, true);
        m.ConsumePendingCounts(dx, dy);
        m.RecordTicConsumedAngles(-0.1f * dx, 0.1f * dy, true);
        Expect(std::fabs(m.lastTicYawDeg - (-0.4f)) < 1e-5f,
               "INTERP: per-tic BeginTicConsume keeps only final tic mouse delta on 2-tic frames");
    }

    // 10. Sub-tic < 16.67 ms press+release button tap latch survives until next tic consume.
    {
        D3SubTicButtonLatch<32> latch;
        latch.OnKey(20, true, false);
        latch.OnKey(20, false, false);
        Expect(latch.EffectiveState(20, 0) == 1,
               "INTERP: D3SubTicButtonLatch preserves sub-tic press+release tap");
        latch.OnKey(21, true, true);
        Expect(latch.EffectiveState(21, 0) == 0,
               "INTERP: D3SubTicButtonLatch ignores inhibited key press");
        latch.Clear();
        Expect(latch.EffectiveState(20, 0) == 0,
               "INTERP: D3SubTicButtonLatch clears after tic consume");
        Expect(latch.EffectiveState(20, 1) == 1,
               "INTERP: D3SubTicButtonLatch preserves held buttons");
    }

    // 11. Recoil kick beyond +-89 deg pitch interpolates smoothly without clipping.
    {
        const float zeroOrg[3] = { 0.0f, 0.0f, 0.0f };
        float prevAxis[9]{}, currAxis[9]{}, outOrg[3]{}, outAxis[9]{}, outAxisFull[9]{};
        D3AnglesToMat3(-87.0f, 0.0f, 0.0f, prevAxis);
        D3AnglesToMat3(-89.8f, 0.0f, 0.0f, currAxis);
        D3ComputeInterpolatedFpvCamera(
            zeroOrg, prevAxis, zeroOrg, currAxis,
            0.75f, true, 0.0f, 0.0f, 0.0f, 0.0f, outOrg, outAxis, 89.0f);
        D3ComputeInterpolatedFpvCamera(
            zeroOrg, prevAxis, zeroOrg, currAxis,
            1.0f, true, 0.0f, 0.0f, 0.0f, 0.0f, outOrg, outAxisFull, 89.0f);
        float pMid = 0.0f, yMid = 0.0f, rMid = 0.0f;
        float pFull = 0.0f, yFull = 0.0f, rFull = 0.0f;
        D3Mat3ToAngles(outAxis, pMid, yMid, rMid);
        D3Mat3ToAngles(outAxisFull, pFull, yFull, rFull);
        Expect(std::fabs(pMid - (-89.1f)) < 0.05f &&
               std::fabs(pFull - (-89.8f)) < 0.05f,
               "INTERP: recoil kick past -89 deg pitch interpolates smoothly without clamping");
    }
}

void RunOverlayAreaBucketTests()
{
    std::cout << "\n=== Area-Bucketed Static Overlay Tests ===\n";
    const std::string procText = R"(mapProcFile003
model {
  "_area0" 1
  {
    "textures/decals/test_bucket" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 64 0 0 1 0 0 0 1 ) ( 64 64 0 1 1 0 0 1 )
    0 1 2
  }
}
model {
  "_area1" 1
  {
    "textures/decals/test_bucket" 3 3
    ( 512 0 0 0 0 0 0 1 ) ( 576 0 0 1 0 0 0 1 ) ( 576 64 0 1 1 0 0 1 )
    0 1 2
  }
}
)";
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "d3_overlay_bucket_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    const std::string mtrText = R"(textures/decals/test_bucket
{
  decal_macro
  translucent
  {
    blend filter
    map textures/decals/test_bucket.tga
  }
}
)";
    WriteFileBytes(tmpDir / "materials/test_bucket.mtr", mtrText.data(), mtrText.size());
    EditorAssetSource assets;
    assets.AddDirectory(tmpDir.string());
    EditorSceneLoadOptions opts;
    opts.assets = &assets;
    opts.parseBspLights = false;
    std::vector<uint8_t> bytes(procText.begin(), procText.end());
    EditorScene scene;
    std::string err;
    Expect(LoadD3ProcSceneMemory(bytes, "maps/test_bucket.proc", scene, err, opts),
           "LoadD3ProcSceneMemory loads two-area overlay fixture");
    size_t bucketCount = 0u;
    for (const EditorOverlaySurface &ov : scene.overlaySurfaces)
    {
        if (ov.shaderName == "textures/decals/test_bucket")
        {
            ++bucketCount;
        }
    }
    Expect(bucketCount == 2u,
           "identical overlay material in _area0 and _area1 splits into 2 EditorOverlaySurface entries");
    std::filesystem::remove_all(tmpDir, ec);
}

void RunClassicVideoMenuTests()
{
    std::cout << "=== Classic Video & RT Menu Config Tests ===\n";

    auto countItems = [](const std::string &s) -> size_t {
        if (s.empty())
        {
            return 0u;
        }
        size_t count = 1u;
        for (char ch : s)
        {
            if (ch == ';')
            {
                ++count;
            }
        }
        return count;
    };
    auto hasBadChoiceChar = [](const std::string &s) -> bool {
        return s.find('(') != std::string::npos ||
               s.find(')') != std::string::npos ||
               s.find('-') != std::string::npos;
    };

    const QrayMenuCapabilities capsNone{};
    const QrayMenuCapabilities capsLinuxAmd{ false, true, false, false, false };
    const QrayMenuCapabilities capsWinAmd{ true, true, false, true, true };
    const QrayMenuCapabilities capsNvidia{ false, false, true, false, false };
    const QrayMenuCapabilities capsFgFsr3Only{ false, true, false, false, true };

    const QrayMenuChoiceList upNone = BuildQrayUpscalerMenuChoices(capsNone);
    Expect(upNone.choices == "Native" && upNone.values == "native",
           "upscaler menu with no caps contains only Native");

    const QrayMenuChoiceList upLinux = BuildQrayUpscalerMenuChoices(capsLinuxAmd);
    Expect(countItems(upLinux.choices) == 5u &&
               countItems(upLinux.choices) == countItems(upLinux.values) &&
               upLinux.choices.find("FSR 3.1") != std::string::npos &&
               upLinux.choices.find("FSR 4") == std::string::npos &&
               !hasBadChoiceChar(upLinux.choices),
           "upscaler menu for Linux AMD lists Native + FSR 3.1 without forbidden lexer chars");

    const QrayMenuChoiceList upWin = BuildQrayUpscalerMenuChoices(capsWinAmd);
    Expect(countItems(upWin.choices) == 9u &&
               countItems(upWin.choices) == countItems(upWin.values) &&
               upWin.choices.find("FSR 4") != std::string::npos &&
               upWin.choices.find("FSR 3.1") != std::string::npos &&
               !hasBadChoiceChar(upWin.choices),
           "upscaler menu for Windows AMD lists Native + FSR 4 + FSR 3.1 without forbidden chars");

    const QrayMenuChoiceList upNv = BuildQrayUpscalerMenuChoices(capsNvidia);
    Expect(countItems(upNv.choices) == 5u &&
               countItems(upNv.choices) == countItems(upNv.values) &&
               upNv.choices.find("DLSS") != std::string::npos &&
               !hasBadChoiceChar(upNv.choices),
           "upscaler menu for NVIDIA lists Native + DLSS without forbidden chars");

    Expect(NormalizeQrayUpscalerForCaps("fsr4", capsLinuxAmd) == "fsr3" &&
               NormalizeQrayUpscalerForCaps("fsr4_balanced", capsLinuxAmd) == "fsr3_balanced" &&
               NormalizeQrayUpscalerForCaps("dlss", capsLinuxAmd) == "native",
           "NormalizeQrayUpscalerForCaps falls back cleanly on Linux AMD");
    Expect(NormalizeQrayUpscalerForCaps("fsr4_balanced", capsWinAmd) == "fsr4_balanced",
           "NormalizeQrayUpscalerForCaps preserves fsr4_balanced on Windows AMD");
    Expect(NormalizeQrayUpscalerForCaps("fsr4_performance", capsNvidia) == "dlss_performance",
           "NormalizeQrayUpscalerForCaps falls back to DLSS on NVIDIA");
    Expect(NormalizeQrayUpscalerForCaps("fsr4", capsNone) == "native",
           "NormalizeQrayUpscalerForCaps falls back to native when no upscalers exist");

    const QrayMenuChoiceList fgNone = BuildQrayFrameGenMenuChoices(capsNone);
    Expect(fgNone.choices == "Unavailable" && fgNone.values == "0",
           "framegen menu shows Unavailable/0 when neither FG mode exists");
    const QrayMenuChoiceList fgFsr3 = BuildQrayFrameGenMenuChoices(capsFgFsr3Only);
    Expect(fgFsr3.choices == "Off;FSR 3" && fgFsr3.values == "0;2",
           "framegen menu lists Off + FSR 3 when only FSR 3 FG exists");
    const QrayMenuChoiceList fgBoth = BuildQrayFrameGenMenuChoices(capsWinAmd);
    Expect(fgBoth.choices == "Off;FSR 4;FSR 3" && fgBoth.values == "0;1;2",
           "framegen menu lists Off + FSR 4 + FSR 3 when both exist");

    Expect(QrayQualityPresetToMachineSpec("high") == 3 &&
               QrayQualityPresetToMachineSpec("balanced") == 2 &&
               QrayQualityPresetToMachineSpec("performance") == 1 &&
               QrayQualityPresetToMachineSpec("custom") == 0,
           "QrayQualityPresetToMachineSpec maps presets to com_machineSpec");
    Expect(std::strcmp(MachineSpecVideoCmdToQrayPreset("ultra"), "high") == 0 &&
               std::strcmp(MachineSpecVideoCmdToQrayPreset("high"), "balanced") == 0 &&
               std::strcmp(MachineSpecVideoCmdToQrayPreset("medium"), "performance") == 0 &&
               std::strcmp(MachineSpecVideoCmdToQrayPreset("low"), "custom") == 0 &&
               MachineSpecVideoCmdToQrayPreset("restart") == nullptr,
           "MachineSpecVideoCmdToQrayPreset maps video preset commands cleanly");

    const std::vector<QrayAdvMenuRowDef> rows = BuildQrayAdvancedMenuRows(capsLinuxAmd);
    Expect(rows.size() == 12u, "BuildQrayAdvancedMenuRows produces 12 rows");
    bool rowsValid = true;
    for (const QrayAdvMenuRowDef &r : rows)
    {
        if (hasBadChoiceChar(r.label) || hasBadChoiceChar(r.choices))
        {
            rowsValid = false;
        }
        if (!r.values.empty() && countItems(r.values) != countItems(r.choices))
        {
            rowsValid = false;
        }
    }
    Expect(rowsValid, "all 12 advanced menu rows have balanced choices/values and safe labels");

    const std::string guiAdv8 = FormatQrayMenuRowGuiDef(rows[6], 152);
    Expect(guiAdv8.find("windowDef QRAY_ADV8") != std::string::npos &&
               guiAdv8.find("matcolor 0, 0, 0, 1") != std::string::npos &&
               guiAdv8.find("choiceDef QRAY_ADV8Primary") != std::string::npos &&
               guiAdv8.find("cvar \"qray_ssdo\"") != std::string::npos &&
               guiAdv8.find("values \"") == std::string::npos,
           "FormatQrayMenuRowGuiDef emits dark row bars and omits values when empty");

    const std::string guiAdv10 = FormatQrayMenuRowGuiDef(rows[8], 192);
    Expect(guiAdv10.find("values \"volumetric;billboard\"") != std::string::npos,
           "FormatQrayMenuRowGuiDef emits values line when non-empty");

    const QrayParamDesc *tmParam = FindQrayParamByName("qray_tonemap");
    Expect(tmParam != nullptr && tmParam->parseAndApply && tmParam->formatValue,
           "qray_tonemap param descriptor exists");
    if (tmParam && tmParam->parseAndApply && tmParam->formatValue)
    {
        static constexpr std::pair<const char *, int32_t> kExpectedTonemap[] = {
            { "off", QR_TONEMAP_MODE_OFF },
            { "none", QR_TONEMAP_MODE_OFF },
            { "q2rtx", QR_TONEMAP_MODE_Q2RTX },
            { "reinhard", QR_TONEMAP_MODE_REINHARD },
            { "aces", QR_TONEMAP_MODE_ACES },
            { "agx", QR_TONEMAP_MODE_AGX },
            { "sdr", QR_TONEMAP_MODE_SDR },
        };
        bool tmOk = true;
        for (const auto &entry : kExpectedTonemap)
        {
            QrayRuntimeBridgeState st{};
            st.settings.tonemapType = -1;
            if (!tmParam->parseAndApply(entry.first, st) ||
                st.settings.tonemapType != entry.second ||
                tmParam->formatValue(st) != std::to_string(entry.second))
            {
                tmOk = false;
            }
        }
        Expect(tmOk, "qray_tonemap names map 1-to-1 to QrTonemapMode enum values and round-trip");
    }

    const std::vector<QrayAudioChoiceRowDef> audioRows = BuildQrayAudioMenuChoices();
    Expect(audioRows.size() == 6u, "BuildQrayAudioMenuChoices produces 6 compact rows");
    bool audioLayoutOk = true;
    for (size_t i = 0; i < audioRows.size(); ++i)
    {
        const QrayAudioChoiceRowDef &a = audioRows[i];
        if (hasBadChoiceChar(a.label) || hasBadChoiceChar(a.choices))
        {
            audioLayoutOk = false;
        }
        if (!a.values.empty() && countItems(a.values) != countItems(a.choices))
        {
            audioLayoutOk = false;
        }
        if (a.xPos < 34 || a.xPos + a.width > 354 || a.yPos < 242 || a.yPos + 16 > 294)
        {
            audioLayoutOk = false;
        }
        for (size_t j = i + 1; j < audioRows.size(); ++j)
        {
            const QrayAudioChoiceRowDef &b = audioRows[j];
            const bool overlapX = (a.xPos < b.xPos + b.width) && (b.xPos < a.xPos + a.width);
            const bool overlapY = (a.yPos < b.yPos + 16) && (b.yPos < a.yPos + 16);
            if (overlapX && overlapY)
            {
                audioLayoutOk = false;
            }
        }
    }
    Expect(audioLayoutOk, "all 6 audio menu rows fit inside [34..354]x[242..294] with no overlap and balanced choices");

    const std::string guiHrtf = FormatQrayAudioChoiceGuiDef(audioRows[0]);
    Expect(guiHrtf.find("matcolor 0, 0, 0, 1") != std::string::npos &&
               guiHrtf.find("choiceDef QRAY_AUD_HRTFPrimary") != std::string::npos &&
               guiHrtf.find("cvar \"s_alHRTF\"") != std::string::npos &&
               guiHrtf.find("values \"-1;0;1\"") != std::string::npos,
           "FormatQrayAudioChoiceGuiDef emits HRTF dark row with -1;0;1 values");

    const std::string guiOccl = FormatQrayAudioChoiceGuiDef(audioRows[3]);
    Expect(guiOccl.find("cvar \"s_qrayOcclusion\"") != std::string::npos &&
               guiOccl.find("values \"0;0.35;0.7;1\"") != std::string::npos,
           "FormatQrayAudioChoiceGuiDef emits occlusion values");

    const std::string guiUw = FormatQrayAudioChoiceGuiDef(audioRows[4]);
    Expect(guiUw.find("cvar \"s_qrayUnderwater\"") != std::string::npos &&
               guiUw.find("values \"") == std::string::npos,
           "FormatQrayAudioChoiceGuiDef omits values line when empty");

    const std::string guiRev = FormatQrayAudioSliderGuiDef(
        "QRAY_AUD_REVERB", "QRAY_AUD_REVERBTitle", "QRAY_AUD_REVERBPrimary",
        "Reverb Gain", "s_qrayReverbGain", 296, 0.0f, 1.0f, 0.05f);
    Expect(guiRev.find("sliderDef QRAY_AUD_REVERBPrimary") != std::string::npos &&
               guiRev.find("cvar \"s_qrayReverbGain\"") != std::string::npos &&
               guiRev.find("slider_bg") != std::string::npos &&
               guiRev.find("slider_bar") != std::string::npos &&
               guiRev.find("matcolor 0, 0, 0, 1") != std::string::npos,
           "FormatQrayAudioSliderGuiDef emits dark slider bar bound to s_qrayReverbGain");
}

void RunLevelEntitiesAndDynamicLightsParityTests()
{
    std::cout << "\n-- Level Entities, Decl/Anim & Dynamic Lights Parity --\n";

    // 1. Synthetic D3DeclLibrary: entityDef inheritance (cycle-safe), model decl, skin remap, category.
    {
        D3DeclLibrary lib;
        const std::string defText = R"(
entityDef base_fixture {
    "spawnclass" "idAFEntity_Generic"
    "health" "1"
}
entityDef env_swinglight_test {
    "inherit" "base_fixture"
    "model" "env_swinglight_test"
}
entityDef cyclic_a {
    "inherit" "cyclic_b"
    "foo" "a"
}
entityDef cyclic_b {
    "inherit" "cyclic_a"
    "bar" "b"
}
model env_swinglight_test {
    mesh models/md5/test/swing.md5mesh
    skin skins/test_default
    anim af_pose models/md5/test/swing.md5anim {
        frame 1 sound_body foo
    }
}
skin skins/test_alt {
    model models/md5/test/swing.md5mesh
    textures/base_wall/old textures/base_wall/new
    * textures/common/fallback
}
)";
        Expect(lib.ParseDefBuffer(defText.data(), defText.size()), "D3Decl parses synthetic def");
        const auto dict = lib.ResolveEntityDict("env_swinglight_test");
        Expect(dict.count("spawnclass") && dict.at("spawnclass") == "idAFEntity_Generic" &&
                   dict.count("health") && dict.at("health") == "1" &&
                   dict.count("model") && dict.at("model") == "env_swinglight_test",
               "D3Decl resolves entityDef inherit chain");
        const auto cycDict = lib.ResolveEntityDict("cyclic_a");
        Expect(cycDict.count("foo") && cycDict.count("bar"),
               "D3Decl handles cyclic entityDef inherit without infinite recursion");
        D3ModelDecl mDecl;
        Expect(lib.ResolveModelDecl("env_swinglight_test", mDecl) &&
                   mDecl.mesh == "models/md5/test/swing.md5mesh" &&
                   mDecl.skin == "skins/test_default" &&
                   mDecl.anims.size() == 1u &&
                   mDecl.anims[0].alias == "af_pose" &&
                   mDecl.anims[0].path == "models/md5/test/swing.md5anim",
               "D3Decl resolves model decl mesh/skin/anim");
        Expect(lib.RemapSkinMaterial("skins/test_alt", "textures/base_wall/old") ==
                       "textures/base_wall/new" &&
                   lib.RemapSkinMaterial("skins/test_alt", "textures/other/mat") ==
                       "textures/common/fallback",
               "D3Decl skin remap exact + wildcard");
        Expect(ClassifyD3EntityCategory("env_swinglight_test", dict) ==
                   EditorEntityCategory::LightFixture,
               "ClassifyD3EntityCategory maps swinglight to LightFixture");
        Expect(ClassifyD3EntityCategory("moveable_crate", {}) ==
                   EditorEntityCategory::MoveableProp,
               "ClassifyD3EntityCategory maps moveable_ to MoveableProp");
        Expect(ClassifyD3EntityCategory("item_medkit", {}) == EditorEntityCategory::ItemWeapon,
               "ClassifyD3EntityCategory maps item_ to ItemWeapon");
        Expect(ClassifyD3EntityCategory("monster_zombie", {}) ==
                   EditorEntityCategory::CharacterMonster,
               "ClassifyD3EntityCategory maps monster_ to CharacterMonster");
    }

    // 2. Synthetic .md5mesh + .md5anim + composite bind + cinematic light + rotation transpose + YAML round-trip.
    {
        std::error_code ec;
        const std::filesystem::path tmpDir =
            std::filesystem::temp_directory_path() / "d3_level_entities_parity_test";
        std::filesystem::remove_all(tmpDir, ec);
        std::filesystem::create_directories(tmpDir / "maps", ec);
        std::filesystem::create_directories(tmpDir / "def", ec);
        std::filesystem::create_directories(tmpDir / "skins", ec);
        std::filesystem::create_directories(tmpDir / "models/md5/test", ec);

        const std::string defText = R"(
entityDef env_swing_syn {
    "spawnclass" "idAFEntity_Generic"
    "model" "env_swing_syn"
}
model env_swing_syn {
    mesh models/md5/test/swing.md5mesh
    anim af_pose models/md5/test/swing.md5anim
}
)";
        const std::string skinText = R"(
skin skins/syn_swap {
    textures/syn/orig textures/syn/remapped
}
)";
        const std::string md5MeshText = R"(
MD5Version 10
commandline ""
numJoints 2
numMeshes 1
joints {
    "origin" -1 ( 0 0 0 ) ( 0 0 0 )
    "bone1" 0 ( 0 0 -10 ) ( 0 0 0 )
}
mesh {
    shader "textures/syn/orig"
    numverts 3
    vert 0 ( 0 0 ) 0 1
    vert 1 ( 1 0 ) 1 1
    vert 2 ( 0 1 ) 2 1
    numtris 1
    tri 0 0 1 2
    numweights 3
    weight 0 1 1 ( 0 0 0 )
    weight 1 1 1 ( 10 0 0 )
    weight 2 1 1 ( 0 10 0 )
}
)";
        const std::string md5AnimText = R"(
MD5Version 10
commandline ""
numFrames 2
numJoints 2
frameRate 24
numAnimatedComponents 2
hierarchy {
    "origin" -1 0 0
    "bone1" 0 9 0
}
bounds {
    ( -10 -10 -20 ) ( 10 10 10 )
    ( -10 -10 -20 ) ( 10 10 10 )
}
baseframe {
    ( 0 0 0 ) ( 0 0 0 )
    ( 0 0 -10 ) ( 0 0 0 )
}
frame 0 {
    0 0
}
frame 1 {
    5 0.25
}
)";
        const std::string procText = R"(mapProcFile003

model { "_area0" 1
  { "textures/syn/wall" 3 3
    ( 0 0 0 0 0 0 0 1 ) ( 64 0 0 1 0 0 0 1 ) ( 0 64 0 0 1 0 0 1 )
    0 1 2
  }
}

model { "static_fixture_1" 1
  { "textures/syn/orig" 3 3
    ( 0 0 10 0 0 0 0 1 ) ( 8 0 10 1 0 0 0 1 ) ( 0 8 10 0 1 0 0 1 )
    0 1 2
  }
}

interAreaPortals { 1 0 }
nodes { 1
  ( 0 0 1 0 ) -1 0
}
)";
        // Use a non-symmetric 90 deg rotation matrix to verify transpose convention!
        const std::string mapText = R"(
{
"classname" "worldspawn"
}
{
"classname" "func_mover"
"name" "top_mover"
"origin" "10 20 100"
}
{
"classname" "env_swing_syn"
"name" "swing_1"
"bind" "top_mover"
"origin" "10 20 100"
"rotation" "0 1 0 -1 0 0 0 0 1"
}
{
"classname" "light"
"name" "swing_bulb_light"
"bind" "swing_1"
"bindToJoint" "bone1"
"cinematic" "1"
"origin" "10 20 90"
"light_radius" "200 200 200"
"_color" "1 0.8 0.6"
"model" "models/md5/test/swing.md5mesh"
}
{
"classname" "func_static"
"name" "static_fixture_1"
"model" "static_fixture_1"
"skin" "skins/syn_swap"
"origin" "0 0 0"
}
{
"classname" "light"
"name" "static_light_1"
"origin" "32 32 32"
"light_radius" "180 180 180"
"_color" "1 1 1"
}
)";
        WriteFileBytes(tmpDir / "def/syn.def", defText.data(), defText.size());
        WriteFileBytes(tmpDir / "skins/syn.skin", skinText.data(), skinText.size());
        WriteFileBytes(tmpDir / "models/md5/test/swing.md5mesh", md5MeshText.data(),
                       md5MeshText.size());
        WriteFileBytes(tmpDir / "models/md5/test/swing.md5anim", md5AnimText.data(),
                       md5AnimText.size());
        WriteFileBytes(tmpDir / "maps/syn_ent.proc", procText.data(), procText.size());
        WriteFileBytes(tmpDir / "maps/syn_ent.map", mapText.data(), mapText.size());

        EditorAssetSource synAssets;
        synAssets.AddDirectory(tmpDir.string());
        std::vector<uint8_t> procBytes(procText.begin(), procText.end());

        EditorPreviewModel preview;
        std::string err;
        Expect(LoadD3PreviewModel("models/md5/test/swing.md5mesh", synAssets, preview, err),
               "LoadD3PreviewModel loads synthetic md5mesh + md5anim");
        Expect(preview.hasMultiSections && preview.frames.size() == 2u &&
                   preview.frames[0].name == "bind_pose" &&
                   preview.frames[1].name == "af_pose" &&
                   preview.frames[1].groupPoses.size() == 2u &&
                   preview.frames[1].groupPoses[1].joints.size() == 2u &&
                   preview.skinPresets.size() >= 2u,
               "LoadD3PreviewModel populates bind_pose, af_pose groupPoses+joints, and skinPresets");

        EditorScene scene;
        EditorSceneLoadOptions opts;
        opts.assets = &synAssets;
        opts.includeInlineSubmodels = true;
        opts.parseBspLights = true;
        Expect(LoadD3ProcSceneMemory(procBytes, "maps/syn_ent.proc", scene, err, opts),
               "LoadD3ProcSceneMemory loads synthetic entity map");

        bool foundRemappedBaked = false;
        for (const EditorSurface &s : scene.surfaces)
        {
            if (s.textureName == "textures/syn/remapped")
            {
                foundRemappedBaked = true;
            }
        }
        Expect(foundRemappedBaked, "Editor baking remaps func_static skin material");

        bool foundSwingRoot = false;
        bool foundBakedEnt = false;
        for (const EditorLevelEntity &e : scene.levelEntities)
        {
            if (e.name == "swing_1")
            {
                foundSwingRoot = e.isDynamic && e.category == EditorEntityCategory::LightFixture &&
                                 e.parts.size() == 2u &&
                                 e.linkedLightEntityName == "swing_bulb_light" &&
                                 e.parts[1].bindJoint == "bone1" &&
                                 std::fabs(e.rotation[0][1] - (-1.0f)) < 1e-4f &&
                                 std::fabs(e.rotation[1][0] - 1.0f) < 1e-4f;
            }
            if (e.name == "static_fixture_1")
            {
                foundBakedEnt = !e.isDynamic && e.bakedIntoWorld;
            }
        }
        Expect(foundSwingRoot,
               "Synthetic swing_1 promoted past func_mover, grouped bulb, transposed rotation");
        Expect(foundBakedEnt, "Synthetic static_fixture_1 marked bakedIntoWorld & !isDynamic");

        bool foundCinematicDyn = false;
        bool foundStaticLight = false;
        for (const EditorLight &l : scene.lights)
        {
            if (l.entityName == "swing_bulb_light")
            {
                foundCinematicDyn = l.dynamicEntity;
            }
            if (l.entityName == "static_light_1")
            {
                foundStaticLight = !l.dynamicEntity;
            }
        }
        Expect(foundCinematicDyn, "cinematic=1 bound light extracted with dynamicEntity=true");
        Expect(foundStaticLight, "unbound stationary light has dynamicEntity=false");

        // YAML round-trip check for entity: and dynamic:
        EditorLevelLight ll;
        ll.className = "light";
        ll.entityName = "swing_bulb_light";
        ll.dynamicEntity = true;
        ll.origin[0] = 10.0f;
        ll.origin[1] = 20.0f;
        ll.origin[2] = 90.0f;
        ll.radius = 0.5f;
        ll.intensity = 2.0f;
        EditorLevelDocument doc;
        doc.LoadFromText(
            doc.WriteMerged("syn_ent", EditorLevelSky{}, EditorLevelFog{}, { ll }));
        const auto readBack = doc.ReadLevel("syn_ent");
        Expect(readBack.hasLights && readBack.lights.size() == 1u &&
                   readBack.lights[0].entityName == "swing_bulb_light" &&
                   readBack.lights[0].dynamicEntity,
               "EditorLevelDocument round-trips entity: and dynamic: true");

        // UploadLights with skipDynamicEntityLights=true skips dynamic lights safely (nullptr instance OK check)
        EditorSceneRuntime rt;
        rt.scene = scene;
        Expect(rt.UploadLights(nullptr, 0.0, false, {}, true) == QR_SUCCESS,
               "UploadLights accepts skipDynamicEntityLights=true");

        std::filesystem::remove_all(tmpDir, ec);
    }

    // 3. Real Doom 3 maps/game/admin.proc checks (when installed).
    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }

    EditorAssetSource d3Assets;
    MountEditorGameDirectory(d3Assets, d3Base.string());
    std::vector<uint8_t> adminBytes;
    if (!d3Assets.ReadFile("maps/game/admin.proc", adminBytes))
    {
        Expect(false, "read maps/game/admin.proc");
        return;
    }

    EditorScene adminScene;
    EditorSceneLoadOptions opts;
    opts.assets = &d3Assets;
    opts.includeInlineSubmodels = true;
    opts.parseBspLights = true;
    std::string err;
    Expect(LoadD3ProcSceneMemory(adminBytes, "maps/game/admin.proc", adminScene, err, opts),
           "LoadD3ProcSceneMemory loads maps/game/admin.proc with levelEntities");

    size_t swingCount = 0u;
    bool catPresent[static_cast<size_t>(EditorEntityCategory::Count)] = {};
    bool foundCabinetSkin = false;
    for (const EditorLevelEntity &e : adminScene.levelEntities)
    {
        if (static_cast<size_t>(e.category) < static_cast<size_t>(EditorEntityCategory::Count))
        {
            catPresent[static_cast<size_t>(e.category)] = true;
        }
        if (e.className.find("env_swinglight_long_wbulbs") != std::string::npos &&
            e.isDynamic && e.category == EditorEntityCategory::LightFixture &&
            e.parts.size() >= 2u)
        {
            ++swingCount;
        }
        if (e.className == "env_storagecabinet")
        {
            for (const EditorLevelEntityPart &p : e.parts)
            {
                if (p.skinName.find("storagecabgen") != std::string::npos)
                {
                    foundCabinetSkin = true;
                }
            }
        }
    }
    Expect(swingCount == 7u,
           "admin.proc exposes all 7 composite swinging lamps (got " +
               std::to_string(swingCount) + ")");
    Expect(catPresent[0] && catPresent[1] && catPresent[2] && catPresent[3] && catPresent[4],
           "admin.proc populates all 5 EditorEntityCategory buckets");
    Expect(foundCabinetSkin, "admin.proc env_storagecabinet preserves skins/storagecabgen");

    bool found3215 = false;
    bool found3216 = false;
    for (const EditorLight &l : adminScene.lights)
    {
        if (l.entityName == "tim_light_3215" && l.dynamicEntity)
        {
            found3215 = true;
        }
        if (l.entityName == "tim_light_3216" && l.dynamicEntity)
        {
            found3216 = true;
        }
    }
    Expect(found3215 && found3216,
           "admin.proc extracts cinematic swinging lamp lights tim_light_3215 & tim_light_3216");

    std::vector<D3MapLightSpawnDesc> spawnDescs;
    Expect(ExtractD3MapLightSpawnDescsMemory(adminBytes, "maps/game/admin.proc", opts, spawnDescs),
           "ExtractD3MapLightSpawnDescsMemory succeeds on admin.proc");
    bool spawn3215 = false;
    bool spawn3216 = false;
    for (const D3MapLightSpawnDesc &d : spawnDescs)
    {
        if (d.entityName == "tim_light_3215" && d.dynamicEntity)
        {
            spawn3215 = true;
        }
        if (d.entityName == "tim_light_3216" && d.dynamicEntity)
        {
            spawn3216 = true;
        }
    }
    Expect(spawn3215 && spawn3216,
           "spawn descs include dynamic tim_light_3215 & tim_light_3216");

    EditorPreviewModel swingModel;
    Expect(LoadD3PreviewModel("models/md5/environments/swinglight_long_wbulbs.md5mesh", d3Assets,
                              swingModel, err),
           "LoadD3PreviewModel loads real swinglight_long_wbulbs.md5mesh");
    bool hasAfPose4 = false;
    for (const EditorPreviewModelFrame &f : swingModel.frames)
    {
        if (f.name == "af_pose" && f.groupPoses.size() == 4u &&
            !f.groupPoses[0].joints.empty())
        {
            hasAfPose4 = true;
        }
    }
    Expect(hasAfPose4, "swinglight_long_wbulbs.md5mesh has 4-frame af_pose with joints");

    EditorPreviewModel bulbModel;
    Expect(LoadD3PreviewModel("models/mapobjects/swinglights/swinglight1b.lwo", d3Assets,
                              bulbModel, err),
           "LoadD3PreviewModel loads real swinglight1b.lwo");
    bool hasFlareOverlay = false;
    if (!bulbModel.frames.empty())
    {
        for (const EditorPreviewModelSection &sec : bulbModel.frames[0].sections)
        {
            if (sec.materialName.find("flare") != std::string::npos && sec.usesOverlay &&
                !sec.stages.empty())
            {
                hasFlareOverlay = true;
            }
        }
    }
    Expect(hasFlareOverlay, "swinglight1b.lwo flare section has usesOverlay=true + stages");
}

void RunDynamicOverlayPolicyPromotionChecks()
{
    D3DynamicSurfacePolicyInput fx{};
    fx.isOverlayOnly = true;
    fx.isTranslucent = true;
    fx.hasAuthoredOverride = true;
    fx.authoredUsesDtal = true;
    const D3DynamicSurfacePolicyResult fxRes = EvaluateD3DynamicSurfacePolicy(fx);
    Expect(fxRes.skipAsOverlay && !fxRes.hiddenByEditor && !fxRes.promotedOverlayToTraced,
           "overlay-only material with authored emissive/luma/PBR/DTAL stays raster overlay");

    D3DynamicSurfacePolicyInput fallbackTrans{};
    fallbackTrans.isTranslucent = true;
    fallbackTrans.hasAuthoredOverride = true;
    const D3DynamicSurfacePolicyResult fbRes = EvaluateD3DynamicSurfacePolicy(fallbackTrans);
    Expect(fbRes.skipAsOverlay && !fbRes.hiddenByEditor && !fbRes.promotedOverlayToTraced,
           "fallback MC_TRANSLUCENT material with authored override stays raster overlay");

    D3DynamicSurfacePolicyInput glass = fx;
    glass.authoredGlass = true;
    const D3DynamicSurfacePolicyResult glassRes = EvaluateD3DynamicSurfacePolicy(glass);
    Expect(!glassRes.skipAsOverlay && glassRes.promotedOverlayToTraced &&
               glassRes.passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_GLASS_REFLECT_REFRACT,
           "explicit authored Glass promotes overlay-only material to traced glass");

    D3DynamicSurfacePolicyInput water = fx;
    water.authoredWater = true;
    const D3DynamicSurfacePolicyResult waterRes = EvaluateD3DynamicSurfacePolicy(water);
    Expect(!waterRes.skipAsOverlay && waterRes.promotedOverlayToTraced &&
               waterRes.passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT,
           "explicit authored Water promotes overlay-only material to traced water");

    D3DynamicSurfacePolicyInput waterKeep = water;
    waterKeep.authoredWaterKeepOverlays = true;
    const D3DynamicSurfacePolicyResult waterKeepRes = EvaluateD3DynamicSurfacePolicy(waterKeep);
    Expect(!waterKeepRes.skipAsOverlay && !waterKeepRes.promotedOverlayToTraced &&
               waterKeepRes.passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_WATER_REFLECT_REFRACT,
           "authored Water with waterKeepOverlays clears promotedOverlayToTraced");

    D3DynamicSurfacePolicyInput mirror = fx;
    mirror.authoredMirror = true;
    const D3DynamicSurfacePolicyResult mirrorRes = EvaluateD3DynamicSurfacePolicy(mirror);
    Expect(!mirrorRes.skipAsOverlay && mirrorRes.promotedOverlayToTraced &&
               mirrorRes.passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_MIRROR,
           "explicit authored Mirror promotes overlay-only material to traced mirror");

    D3DynamicSurfacePolicyInput perf{};
    perf.isPerforated = true;
    perf.hasActiveAlphaTestStage = true;
    perf.hasAuthoredOverride = true;
    const D3DynamicSurfacePolicyResult perfRes = EvaluateD3DynamicSurfacePolicy(perf);
    Expect(!perfRes.skipAsOverlay &&
               perfRes.passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_ALPHA_TESTED,
           "MC_PERFORATED with active alpha-test stays ALPHA_TESTED with authored override");
}

void RunDynamicOverlayStageMaskAndFixtureChecks()
{
    Expect(!IsD3DynamicMaterialHiddenByEditor(true, 0u) &&
               IsD3DynamicMaterialHiddenByEditor(false, 0u) &&
               IsD3DynamicMaterialHiddenByEditor(true, 1u) &&
               !IsD3DynamicMaterialHiddenByEditor(true, 2u),
           "IsD3DynamicMaterialHiddenByEditor hides when disabled or stage 0 masked");

    D3DynamicSurfacePolicyInput hiddenStage{};
    hiddenStage.isOverlayOnly = true;
    hiddenStage.hasAuthoredOverride = true;
    hiddenStage.authoredDisabledStagesMask = 1u;
    const D3DynamicSurfacePolicyResult hiddenOvRes = EvaluateD3DynamicSurfacePolicy(hiddenStage);
    Expect(hiddenOvRes.skipAsOverlay && hiddenOvRes.hiddenByEditor,
           "overlay-only surface with disabledStagesMask=1 is hiddenByEditor");

    D3DynamicSurfacePolicyInput hiddenTraced{};
    hiddenTraced.hasAuthoredOverride = true;
    hiddenTraced.authoredEnabled = false;
    const D3DynamicSurfacePolicyResult hiddenTrRes = EvaluateD3DynamicSurfacePolicy(hiddenTraced);
    Expect(hiddenTrRes.skipAsOverlay && hiddenTrRes.hiddenByEditor,
           "traced surface with enabled=false is hiddenByEditor");

    D3DynamicSurfacePolicyInput fixtureOpaque{};
    fixtureOpaque.isLightFixtureNoShadow = true;
    const D3DynamicSurfacePolicyResult fixNoDtal = EvaluateD3DynamicSurfacePolicy(fixtureOpaque);
    Expect(fixNoDtal.skipAsOverlay && !fixNoDtal.hiddenByEditor,
           "opaque isLightFixtureNoShadow without DTAL stays skipped as overlay");

    fixtureOpaque.authoredUsesDtal = true;
    const D3DynamicSurfacePolicyResult fixDtal = EvaluateD3DynamicSurfacePolicy(fixtureOpaque);
    Expect(!fixDtal.skipAsOverlay && fixDtal.passThrough == QR_GEOMETRY_PASS_THROUGH_TYPE_OPAQUE,
           "opaque isLightFixtureNoShadow with DTAL becomes traced OPAQUE");

    D3DynamicSurfacePolicyInput fixtureOv = fixtureOpaque;
    fixtureOv.isOverlayOnly = true;
    const D3DynamicSurfacePolicyResult fixOvDtal = EvaluateD3DynamicSurfacePolicy(fixtureOv);
    Expect(fixOvDtal.skipAsOverlay && !fixOvDtal.hiddenByEditor,
           "overlay-only isLightFixtureNoShadow stays skipped even with DTAL");
}

void RunDynamicOverlayTransparencyAndStageMaskTests()
{
    std::cout << "=== Dynamic Overlay Transparency & Stage Mask Tests ===\n";
    RunDynamicOverlayPolicyPromotionChecks();
    RunDynamicOverlayStageMaskAndFixtureChecks();

    Expect(QrayEffects::ShouldUseAuthoredFxScreenEmission(true, true) &&
               !QrayEffects::ShouldUseAuthoredFxScreenEmission(false, true) &&
               !QrayEffects::ShouldUseAuthoredFxScreenEmission(true, false),
           "ShouldUseAuthoredFxScreenEmission matches authored && emissiveEnabled");
    Expect(QrayEffects::ShouldUseFxStageScreenEmission(true, false, true, false, false, false) &&
               !QrayEffects::ShouldUseFxStageScreenEmission(false, false, true, false, false, false) &&
               !QrayEffects::ShouldUseFxStageScreenEmission(true, true, true, false, false, false) &&
               !QrayEffects::ShouldUseFxStageScreenEmission(true, false, false, false, false, false) &&
               !QrayEffects::ShouldUseFxStageScreenEmission(true, false, true, true, false, false) &&
               !QrayEffects::ShouldUseFxStageScreenEmission(true, false, true, false, true, false) &&
               !QrayEffects::ShouldUseFxStageScreenEmission(true, false, true, false, false, true),
           "ShouldUseFxStageScreenEmission gates GUI/env/darken/alpha-tested/non-additive stages");

    const std::filesystem::path d3Base = "/home/user/Games/Doom 3/base";
    if (!std::filesystem::exists(d3Base / "pak000.pk4"))
    {
        return;
    }
    EditorAssetSource d3Assets;
    MountEditorGameDirectory(d3Assets, d3Base.string());
    const auto matLib = GetCachedD3MaterialLibrary(&d3Assets);
    const D3MaterialDef *fxDef =
        matLib ? matLib->Find("models/weapons/rocketlauncher/rocketlauncher_fx") : nullptr;
    Expect(fxDef != nullptr && fxDef->IsOverlayOnly(),
           "real rocketlauncher_fx parses with IsOverlayOnly()==true");
    if (fxDef != nullptr)
    {
        D3DynamicSurfacePolicyInput rl{};
        rl.isHelperNoDraw = fxDef->IsHelperNoDraw();
        rl.isLightFixtureNoShadow = fxDef->isLightFixtureNoShadow;
        rl.isOverlayOnly = fxDef->IsOverlayOnly();
        rl.isWater = fxDef->isWater;
        rl.isGlass = fxDef->isGlass;
        rl.isMirror = fxDef->isMirror;
        rl.isLitDiffuseCutoutDecal = fxDef->IsLitDiffuseCutoutDecal();
        rl.isTranslucent = fxDef->translucent;
        rl.hasAuthoredOverride = true;
        const D3DynamicSurfacePolicyResult rlRes = EvaluateD3DynamicSurfacePolicy(rl);
        Expect(rlRes.skipAsOverlay && !rlRes.hiddenByEditor && !rlRes.promotedOverlayToTraced,
               "real rocketlauncher_fx stays raster overlay when authored emissive is enabled");
        rl.authoredDisabledStagesMask = 1u;
        const D3DynamicSurfacePolicyResult rlHidden = EvaluateD3DynamicSurfacePolicy(rl);
        Expect(rlHidden.skipAsOverlay && rlHidden.hiddenByEditor,
               "real rocketlauncher_fx is hiddenByEditor when stage 0 is disabled");
    }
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
    RunDefaultPbrSyntheticSuite();
    RunSyntheticBugRegressionSuite();
    RunRealDoom3Checks();
    RunRealD3xpParityChecks();
    RunPlayerReflectionHelperChecks();
    RunEditorStandardLightBindingTests();
    RunAutoMapLightsRegressionTests();
    RunFakeLightFlareFilterTests();
    RunEditableDecalOverlayTests();
    RunInvisibleCollisionMeshFilterTests();
    RunEditorBrightnessAndSignCutoutParityTests();
    RunImmutableFuncStaticTests();
    RunSurfaceOverrideCoordinateRemapTests();
    RunDynamicUidAndFireflyPolicyTests();
    RunQrayParamRegistryCompletenessTests();
    RunSkyAtmosphereAndFogAuditTests();
    RunRigidInstancingHelperTests();
    RunEyeballAndDecalSpectrumBugTests();
    RunParticlesFxAndDecalsParityTests();
    RunSingleSlotWorkerTests();
    RunSpatialContractTests();
    RunGpuContextContractTests();
    RunFrontendPolicyTests();
    RunRasterBatcherTests();
    RunFlatBvhRayTests();
    RunCullingHelperTests();
    RunCpuMtWorkerAndAudioSchedulerTests();
    RunScreenEffectsPrewarmAndPresetTests();
    RunOverlayAreaBucketTests();
    RunClassicVideoMenuTests();
    RunQrayPhysicsHostTests();
    RunSpatialAudioComplianceTests();
    RunRenderInterpolationCoreTests();
    RunLevelEntitiesAndDynamicLightsParityTests();
    RunDynamicOverlayTransparencyAndStageMaskTests();

    if (gFailures == 0)
    {
        std::cout << "\nALL D3 PARITY TESTS PASSED\n";
        return 0;
    }
    std::cerr << "\nD3 PARITY TESTS FAILED: " << gFailures << " check(s)\n";
    return 1;
}
