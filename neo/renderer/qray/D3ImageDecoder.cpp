#include "D3ImageDecoder.h"

#include "Assets.h"
#include "Scene.h"

#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace
{

constexpr uint32_t kDdsMagic = 0x20534444u; // "DDS "
constexpr uint32_t kFourCcDxt1 = 0x31545844u;
constexpr uint32_t kFourCcDxt3 = 0x33545844u;
constexpr uint32_t kFourCcDxt5 = 0x35545844u;
constexpr uint32_t kFourCcRxgb = 0x42475852u;

constexpr uint32_t kDdpfAlphaPixels = 0x00000001u;
constexpr uint32_t kDdpfFourCc = 0x00000004u;
constexpr uint32_t kDdpfRgb = 0x00000040u;

uint32_t ReadLe32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
           (uint32_t(p[3]) << 24);
}

uint16_t ReadLe16(const uint8_t *p)
{
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

void DecodeRgb565(uint16_t c, uint8_t &r, uint8_t &g, uint8_t &b)
{
    const uint32_t r5 = (c >> 11) & 0x1Fu;
    const uint32_t g6 = (c >> 5) & 0x3Fu;
    const uint32_t b5 = c & 0x1Fu;
    r = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
    g = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
    b = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
}

void DecodeBc1ColorBlock(const uint8_t *block, bool allowOneBitAlpha, uint8_t outRgba[16 * 4])
{
    const uint16_t c0 = ReadLe16(block);
    const uint16_t c1 = ReadLe16(block + 2);
    const uint32_t lut = ReadLe32(block + 4);

    uint8_t palette[4][4]{};
    DecodeRgb565(c0, palette[0][0], palette[0][1], palette[0][2]);
    palette[0][3] = 255;
    DecodeRgb565(c1, palette[1][0], palette[1][1], palette[1][2]);
    palette[1][3] = 255;

    if (c0 > c1 || !allowOneBitAlpha)
    {
        for (int ch = 0; ch < 3; ++ch)
        {
            palette[2][ch] = static_cast<uint8_t>((2 * palette[0][ch] + palette[1][ch]) / 3);
            palette[3][ch] = static_cast<uint8_t>((palette[0][ch] + 2 * palette[1][ch]) / 3);
        }
        palette[2][3] = 255;
        palette[3][3] = 255;
    }
    else
    {
        for (int ch = 0; ch < 3; ++ch)
        {
            palette[2][ch] = static_cast<uint8_t>((palette[0][ch] + palette[1][ch]) / 2);
            palette[3][ch] = 0;
        }
        palette[2][3] = 255;
        palette[3][3] = 0;
    }

    for (int i = 0; i < 16; ++i)
    {
        const uint32_t idx = (lut >> (i * 2)) & 0x3u;
        outRgba[i * 4 + 0] = palette[idx][0];
        outRgba[i * 4 + 1] = palette[idx][1];
        outRgba[i * 4 + 2] = palette[idx][2];
        outRgba[i * 4 + 3] = palette[idx][3];
    }
}

void DecodeDxt3AlphaBlock(const uint8_t *block, uint8_t outRgba[16 * 4])
{
    for (int row = 0; row < 4; ++row)
    {
        const uint16_t bits = ReadLe16(block + row * 2);
        for (int col = 0; col < 4; ++col)
        {
            const uint8_t a4 = static_cast<uint8_t>((bits >> (col * 4)) & 0xFu);
            const int px = row * 4 + col;
            outRgba[px * 4 + 3] = static_cast<uint8_t>((a4 << 4) | a4);
        }
    }
}

void DecodeBc4AlphaBlock(const uint8_t *block, uint8_t outRgba[16 * 4])
{
    uint8_t a[8]{};
    a[0] = block[0];
    a[1] = block[1];
    if (a[0] > a[1])
    {
        for (int i = 1; i <= 6; ++i)
        {
            a[i + 1] = static_cast<uint8_t>(((7 - i) * a[0] + i * a[1]) / 7);
        }
    }
    else
    {
        for (int i = 1; i <= 4; ++i)
        {
            a[i + 1] = static_cast<uint8_t>(((5 - i) * a[0] + i * a[1]) / 5);
        }
        a[6] = 0;
        a[7] = 255;
    }

    uint64_t lut = 0;
    for (int i = 0; i < 6; ++i)
    {
        lut |= static_cast<uint64_t>(block[2 + i]) << (8 * i);
    }

    for (int i = 0; i < 16; ++i)
    {
        const uint32_t idx = static_cast<uint32_t>((lut >> (i * 3)) & 0x7u);
        outRgba[i * 4 + 3] = a[idx];
    }
}

int ShiftFromMask(uint32_t mask)
{
    if (mask == 0)
    {
        return 0;
    }
    int shift = 0;
    while ((mask & 1u) == 0u)
    {
        mask >>= 1u;
        ++shift;
    }
    return shift;
}

uint8_t ExtractChannel(uint32_t pixel, uint32_t mask)
{
    if (mask == 0)
    {
        return 255;
    }
    const int shift = ShiftFromMask(mask);
    const uint32_t shiftedMask = mask >> shift;
    const uint32_t val = (pixel & mask) >> shift;
    if (shiftedMask == 0xFFu)
    {
        return static_cast<uint8_t>(val);
    }
    return static_cast<uint8_t>((val * 255u) / std::max<uint32_t>(1u, shiftedMask));
}

} // namespace

bool DecodeD3DdsToRgba8(const uint8_t *data, size_t size, int &outWidth, int &outHeight,
                        std::vector<uint8_t> &outRgba, bool *outIsRxgbNormal)
{
    outWidth = 0;
    outHeight = 0;
    outRgba.clear();
    if (outIsRxgbNormal)
    {
        *outIsRxgbNormal = false;
    }

    // 4-byte 'DDS ' magic + 124-byte DDS_HEADER
    if (!data || size < 128 || ReadLe32(data) != kDdsMagic)
    {
        return false;
    }

    const uint8_t *hdr = data + 4;
    const uint32_t dwSize = ReadLe32(hdr + 0);
    const uint32_t height = ReadLe32(hdr + 8);
    const uint32_t width = ReadLe32(hdr + 12);
    const uint32_t pfSize = ReadLe32(hdr + 72);
    const uint32_t pfFlags = ReadLe32(hdr + 76);
    const uint32_t fourCc = ReadLe32(hdr + 80);
    const uint32_t rgbBitCount = ReadLe32(hdr + 84);
    const uint32_t rMask = ReadLe32(hdr + 88);
    const uint32_t gMask = ReadLe32(hdr + 92);
    const uint32_t bMask = ReadLe32(hdr + 96);
    const uint32_t aMask = ReadLe32(hdr + 100);

    if (dwSize != 124 || pfSize != 32 || width == 0 || height == 0 || width > 16384 || height > 16384)
    {
        return false;
    }

    const uint8_t *pixels = data + 128;
    const size_t avail = size - 128;

    outWidth = static_cast<int>(width);
    outHeight = static_cast<int>(height);
    outRgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);

    if (pfFlags & kDdpfFourCc)
    {
        const bool isDxt1 = (fourCc == kFourCcDxt1);
        const bool isDxt3 = (fourCc == kFourCcDxt3);
        const bool isDxt5 = (fourCc == kFourCcDxt5);
        const bool isRxgb = (fourCc == kFourCcRxgb);

        if (!isDxt1 && !isDxt3 && !isDxt5 && !isRxgb)
        {
            outRgba.clear();
            return false;
        }
        if (outIsRxgbNormal)
        {
            *outIsRxgbNormal = isRxgb;
        }

        const uint32_t blocksX = std::max(1u, (width + 3u) / 4u);
        const uint32_t blocksY = std::max(1u, (height + 3u) / 4u);
        const size_t blockSize = isDxt1 ? 8u : 16u;
        const size_t required = static_cast<size_t>(blocksX) * static_cast<size_t>(blocksY) * blockSize;
        if (avail < required)
        {
            outRgba.clear();
            return false;
        }

        for (uint32_t by = 0; by < blocksY; ++by)
        {
            for (uint32_t bx = 0; bx < blocksX; ++bx)
            {
                const uint8_t *block = pixels + (static_cast<size_t>(by) * blocksX + bx) * blockSize;
                uint8_t decoded[16 * 4]{};

                if (isDxt1)
                {
                    DecodeBc1ColorBlock(block, (pfFlags & kDdpfAlphaPixels) != 0, decoded);
                }
                else if (isDxt3)
                {
                    DecodeBc1ColorBlock(block + 8, false, decoded);
                    DecodeDxt3AlphaBlock(block, decoded);
                }
                else
                {
                    DecodeBc1ColorBlock(block + 8, false, decoded);
                    DecodeBc4AlphaBlock(block, decoded);
                }

                for (uint32_t py = 0; py < 4; ++py)
                {
                    const uint32_t dstY = by * 4 + py;
                    if (dstY >= height)
                    {
                        continue;
                    }
                    for (uint32_t px = 0; px < 4; ++px)
                    {
                        const uint32_t dstX = bx * 4 + px;
                        if (dstX >= width)
                        {
                            continue;
                        }
                        const size_t srcIdx = (py * 4 + px) * 4;
                        const size_t dstIdx = (static_cast<size_t>(dstY) * width + dstX) * 4;
                        if (isRxgb)
                        {
                            // Doom 3 RXGB swizzle stores tangent-space X in alpha and Y in green.
                            const float nx = (static_cast<float>(decoded[srcIdx + 3]) / 255.0f) * 2.0f - 1.0f;
                            const float ny = (static_cast<float>(decoded[srcIdx + 1]) / 255.0f) * 2.0f - 1.0f;
                            const float nz = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
                            outRgba[dstIdx + 0] = decoded[srcIdx + 3];
                            outRgba[dstIdx + 1] = decoded[srcIdx + 1];
                            outRgba[dstIdx + 2] =
                                static_cast<uint8_t>(std::clamp(nz * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                            outRgba[dstIdx + 3] = 255;
                        }
                        else
                        {
                            outRgba[dstIdx + 0] = decoded[srcIdx + 0];
                            outRgba[dstIdx + 1] = decoded[srcIdx + 1];
                            outRgba[dstIdx + 2] = decoded[srcIdx + 2];
                            outRgba[dstIdx + 3] = decoded[srcIdx + 3];
                        }
                    }
                }
            }
        }
        return true;
    }

    if ((pfFlags & kDdpfRgb) && (rgbBitCount == 24 || rgbBitCount == 32))
    {
        const size_t bpp = rgbBitCount / 8u;
        const size_t required = static_cast<size_t>(width) * static_cast<size_t>(height) * bpp;
        if (avail < required)
        {
            outRgba.clear();
            return false;
        }

        const uint32_t effR = rMask ? rMask : 0x00FF0000u;
        const uint32_t effG = gMask ? gMask : 0x0000FF00u;
        const uint32_t effB = bMask ? bMask : 0x000000FFu;
        const uint32_t effA = (pfFlags & kDdpfAlphaPixels) ? aMask : 0u;

        for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i)
        {
            const uint8_t *src = pixels + i * bpp;
            uint32_t p = uint32_t(src[0]) | (uint32_t(src[1]) << 8) | (uint32_t(src[2]) << 16);
            if (bpp == 4)
            {
                p |= uint32_t(src[3]) << 24;
            }
            outRgba[i * 4 + 0] = ExtractChannel(p, effR);
            outRgba[i * 4 + 1] = ExtractChannel(p, effG);
            outRgba[i * 4 + 2] = ExtractChannel(p, effB);
            outRgba[i * 4 + 3] = effA ? ExtractChannel(p, effA) : 255;
        }
        return true;
    }

    if (rgbBitCount == 8)
    {
        const size_t required = static_cast<size_t>(width) * static_cast<size_t>(height);
        if (avail < required)
        {
            outRgba.clear();
            return false;
        }
        for (size_t i = 0; i < required; ++i)
        {
            outRgba[i * 4 + 0] = 255;
            outRgba[i * 4 + 1] = 255;
            outRgba[i * 4 + 2] = 255;
            outRgba[i * 4 + 3] = pixels[i];
        }
        return true;
    }

    outRgba.clear();
    return false;
}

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

std::string TrimAscii(std::string s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
    {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
    {
        --end;
    }
    s = s.substr(start, end - start);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
    {
        s = s.substr(1, s.size() - 2);
    }
    return s;
}

std::string NormalizeD3RelativeImagePath(const std::string &raw)
{
    std::string p = NormalizeEditorAssetPath(TrimAscii(raw));
    // Handle 3DS Max / Windows paths embedded in .ase *BITMAP (e.g. W:/doom/base/models/...)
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
    return p;
}

struct D3PredecodedImageEntry
{
    std::vector<uint8_t> rgba;
    uint32_t width = 0;
    uint32_t height = 0;
    std::string resolvedPath;
    bool isRxgbNormal = false;
};

std::mutex g_d3PredecodedMutex;
std::unordered_map<std::string, D3PredecodedImageEntry> g_d3PredecodedImages;

std::string NormalizeD3PredecodeExprKey(const std::string &imageExpr)
{
    std::string key = TrimAscii(imageExpr);
    for (char &ch : key)
    {
        ch = (ch == '\\') ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return key;
}

struct D3ImageReader
{
    const EditorAssetSource *assets = nullptr;
    const std::unordered_map<std::string, std::vector<uint8_t>> *preloaded = nullptr;
    bool allowAssetFallback = true;

    bool ReadFile(const std::string &rawPath, std::vector<uint8_t> &out) const
    {
        if (preloaded)
        {
            const std::string norm = NormalizeEditorAssetPath(rawPath);
            auto it = preloaded->find(norm);
            if (it == preloaded->end())
            {
                it = preloaded->find(rawPath);
            }
            if (it != preloaded->end() && !it->second.empty())
            {
                out = it->second;
                return true;
            }
            if (!allowAssetFallback)
            {
                return false;
            }
        }
        if (!assets || !assets->ReadFile(rawPath, out))
        {
            return false;
        }
        return !out.empty();
    }

    bool Exists(const std::string &rawPath) const
    {
        if (preloaded)
        {
            const std::string norm = NormalizeEditorAssetPath(rawPath);
            if (preloaded->find(norm) != preloaded->end() ||
                preloaded->find(rawPath) != preloaded->end())
            {
                return true;
            }
            if (!allowAssetFallback)
            {
                return false;
            }
        }
        return assets && assets->Exists(rawPath);
    }
};

bool EndsWithIgnoreCase(std::string_view value, std::string_view suffix)
{
    if (value.size() < suffix.size())
    {
        return false;
    }
    const size_t offset = value.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(value[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i])))
        {
            return false;
        }
    }
    return true;
}

std::string StripD3ImageExtension(std::string path)
{
    // StripEditorImageExtension in Scene.cpp intentionally omits .dds; Doom 3 assets
    // routinely reference both source .tga files and precompressed .dds files.
    static constexpr const char *kExts[] = {
        ".tga", ".jpg", ".jpeg", ".png", ".bmp", ".pcx", ".dds"
    };
    for (const char *ext : kExts)
    {
        const std::string_view extView(ext);
        if (path.size() > extView.size() && EndsWithIgnoreCase(path, extView))
        {
            path.resize(path.size() - extView.size());
            break;
        }
    }
    return path;
}

bool IsD3BuiltinImageName(const std::string &lowerExpr)
{
    return lowerExpr == "_white" || lowerExpr == "*white" || lowerExpr == "_black" ||
           lowerExpr == "*black" || lowerExpr == "_fog" || lowerExpr == "_flat" ||
           lowerExpr == "_quadratic" || lowerExpr == "_default" || lowerExpr == "_scratch" ||
           lowerExpr == "_nofalloff" || lowerExpr == "_cinematic" ||
           lowerExpr == "_currentrender";
}

bool IsD3BuiltinOrSolidImageExpr(const std::string &imageExpr)
{
    const std::string trimmed = TrimAscii(imageExpr);
    if (trimmed.empty())
    {
        return false;
    }
    if (trimmed.front() == '_' || trimmed.front() == '*')
    {
        return true;
    }
    return ToLowerAscii(trimmed) == "default";
}

void BuildD3DirectCandidateList(const std::string &rawPath, std::vector<std::string> &candidates)
{
    candidates.clear();
    const std::string norm = NormalizeD3RelativeImagePath(rawPath);
    if (norm.empty())
    {
        return;
    }

    const std::string lowerNorm = ToLowerAscii(norm);
    const std::string stem = StripD3ImageExtension(norm);
    std::string bareStem = stem;
    if (ToLowerAscii(bareStem).rfind("dds/", 0) == 0)
    {
        bareStem = bareStem.substr(4);
    }

    auto pushUnique = [&](const std::string &candidate)
    {
        if (!candidate.empty() &&
            std::find(candidates.begin(), candidates.end(), candidate) == candidates.end())
        {
            candidates.push_back(candidate);
        }
    };

    pushUnique(norm);
    if (EndsWithIgnoreCase(lowerNorm, ".dds"))
    {
        pushUnique("dds/" + bareStem + ".dds");
    }
    pushUnique(bareStem + ".tga");
    pushUnique(bareStem + ".png");
    pushUnique(bareStem + ".jpg");
    pushUnique(bareStem + ".bmp");
    pushUnique(bareStem + ".dds");
    pushUnique("dds/" + bareStem + ".dds");
}

bool CanResolveD3DirectImageFile(const D3ImageReader &reader, const std::string &rawPath)
{
    std::vector<std::string> candidates;
    BuildD3DirectCandidateList(rawPath, candidates);
    for (const std::string &candidate : candidates)
    {
        if (reader.Exists(candidate))
        {
            return true;
        }
    }
    return false;
}

void DecodeTgaPixel(const uint8_t *src, int pixelSize, bool grayscale, uint8_t dst[4])
{
    if (grayscale)
    {
        dst[0] = src[0];
        dst[1] = src[0];
        dst[2] = src[0];
        dst[3] = (pixelSize == 16) ? src[1] : 255;
        return;
    }
    if (pixelSize == 16)
    {
        const uint16_t v = static_cast<uint16_t>(src[0]) | (static_cast<uint16_t>(src[1]) << 8);
        const uint8_t r5 = static_cast<uint8_t>((v >> 10) & 0x1Fu);
        const uint8_t g5 = static_cast<uint8_t>((v >> 5) & 0x1Fu);
        const uint8_t b5 = static_cast<uint8_t>(v & 0x1Fu);
        dst[0] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
        dst[1] = static_cast<uint8_t>((g5 << 3) | (g5 >> 2));
        dst[2] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
        dst[3] = 255;
        return;
    }
    // 24-bit BGR or 32-bit BGRA
    dst[0] = src[2];
    dst[1] = src[1];
    dst[2] = src[0];
    dst[3] = (pixelSize == 32) ? src[3] : 255;
}

bool HasImageSignatureStbi(const uint8_t *data, size_t size)
{
    if (!data || size < 4)
    {
        return false;
    }
    // PNG: 89 50 4E 47
    if (data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47)
    {
        return true;
    }
    // JPEG: FF D8 FF
    if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
    {
        return true;
    }
    // BMP: 'BM'
    if (data[0] == 'B' && data[1] == 'M')
    {
        return true;
    }
    return false;
}

uint8_t ClampByteF(float v)
{
    if (v <= 0.0f)
    {
        return 0;
    }
    if (v >= 255.0f)
    {
        return 255;
    }
    return static_cast<uint8_t>(v + 0.5f);
}

void ApplyHeightmapToNormalMap(std::vector<uint8_t> &rgba, int width, int height, float bumpScale)
{
    if (width <= 0 || height <= 0 || rgba.size() < static_cast<size_t>(width) * height * 4)
    {
        return;
    }
    const float scale = bumpScale / 256.0f;
    std::vector<uint8_t> depth(static_cast<size_t>(width) * height);
    for (size_t i = 0; i < depth.size(); ++i)
    {
        const uint32_t sum = uint32_t(rgba[i * 4 + 0]) + uint32_t(rgba[i * 4 + 1]) + uint32_t(rgba[i * 4 + 2]);
        depth[i] = static_cast<uint8_t>(sum / 3u);
    }

    auto normalize3 = [](float &x, float &y, float &z)
    {
        const float len = std::sqrt(x * x + y * y + z * z);
        if (len > 1e-6f)
        {
            const float inv = 1.0f / len;
            x *= inv;
            y *= inv;
            z *= inv;
        }
        else
        {
            x = 0.0f;
            y = 0.0f;
            z = 1.0f;
        }
    };

    for (int y = 0; y < height; ++y)
    {
        const int ny = (y + 1) % height;
        for (int x = 0; x < width; ++x)
        {
            const int nx = (x + 1) % width;
            const float d1 = static_cast<float>(depth[y * width + x]);
            const float d2 = static_cast<float>(depth[y * width + nx]);
            const float d3 = static_cast<float>(depth[ny * width + x]);
            const float d4 = static_cast<float>(depth[ny * width + nx]);

            float gx1 = -(d2 - d1) * scale;
            float gy1 = -(d3 - d1) * scale;
            float gz1 = 1.0f;
            normalize3(gx1, gy1, gz1);

            float gx2 = -(d4 - d3) * scale;
            float gy2 = (d1 - d3) * scale;
            float gz2 = 1.0f;
            normalize3(gx2, gy2, gz2);

            float fx = gx1 + gx2;
            float fy = gy1 + gy2;
            float fz = gz1 + gz2;
            normalize3(fx, fy, fz);

            const size_t idx = (static_cast<size_t>(y) * width + x) * 4;
            rgba[idx + 0] = ClampByteF(fx * 127.0f + 128.0f);
            rgba[idx + 1] = ClampByteF(fy * 127.0f + 128.0f);
            rgba[idx + 2] = ClampByteF(fz * 127.0f + 128.0f);
            rgba[idx + 3] = 255;
        }
    }
}

void ApplyAddNormalMaps(std::vector<uint8_t> &dst, int dstW, int dstH,
                        const std::vector<uint8_t> &srcB, int srcBW, int srcBH)
{
    std::vector<uint8_t> resampled;
    const std::vector<uint8_t> *bPtr = &srcB;
    if (srcBW != dstW || srcBH != dstH)
    {
        ResampleD3Rgba8(srcB, srcBW, srcBH, dstW, dstH, resampled);
        bPtr = &resampled;
    }

    const size_t count = static_cast<size_t>(dstW) * dstH;
    for (size_t i = 0; i < count; ++i)
    {
        float nx = (static_cast<float>(dst[i * 4 + 0]) - 128.0f) / 127.0f;
        float ny = (static_cast<float>(dst[i * 4 + 1]) - 128.0f) / 127.0f;
        float nz = (static_cast<float>(dst[i * 4 + 2]) - 128.0f) / 127.0f;
        if (nx * nx + ny * ny + nz * nz < 0.99f)
        {
            nz = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
        }

        nx += (static_cast<float>((*bPtr)[i * 4 + 0]) - 128.0f) / 127.0f;
        ny += (static_cast<float>((*bPtr)[i * 4 + 1]) - 128.0f) / 127.0f;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-6f)
        {
            nx /= len;
            ny /= len;
            nz /= len;
        }
        else
        {
            nx = 0.0f;
            ny = 0.0f;
            nz = 1.0f;
        }
        dst[i * 4 + 0] = ClampByteF(nx * 127.0f + 128.0f);
        dst[i * 4 + 1] = ClampByteF(ny * 127.0f + 128.0f);
        dst[i * 4 + 2] = ClampByteF(nz * 127.0f + 128.0f);
        dst[i * 4 + 3] = 255;
    }
}

void ApplySmoothNormals(std::vector<uint8_t> &rgba, int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return;
    }
    const std::vector<uint8_t> orig = rgba;
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            float nx = 0.0f, ny = 0.0f, nz = 0.0f;
            for (int dy = -1; dy <= 1; ++dy)
            {
                const int sy = (y + dy + height) % height;
                for (int dx = -1; dx <= 1; ++dx)
                {
                    const int sx = (x + dx + width) % width;
                    const size_t sIdx = (static_cast<size_t>(sy) * width + sx) * 4;
                    if ((orig[sIdx] == 0 && orig[sIdx + 1] == 0 && orig[sIdx + 2] == 0) ||
                        (orig[sIdx] == 128 && orig[sIdx + 1] == 128 && orig[sIdx + 2] == 128))
                    {
                        continue;
                    }
                    nx += static_cast<float>(orig[sIdx + 0]) - 128.0f;
                    ny += static_cast<float>(orig[sIdx + 1]) - 128.0f;
                    nz += static_cast<float>(orig[sIdx + 2]) - 128.0f;
                }
            }
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (len > 1e-6f)
            {
                nx /= len;
                ny /= len;
                nz /= len;
            }
            else
            {
                nx = 0.0f;
                ny = 0.0f;
                nz = 1.0f;
            }
            const size_t dIdx = (static_cast<size_t>(y) * width + x) * 4;
            rgba[dIdx + 0] = ClampByteF(nx * 127.0f + 128.0f);
            rgba[dIdx + 1] = ClampByteF(ny * 127.0f + 128.0f);
            rgba[dIdx + 2] = ClampByteF(nz * 127.0f + 128.0f);
        }
    }
}

void ApplyImageAdd(std::vector<uint8_t> &dst, int dstW, int dstH,
                   const std::vector<uint8_t> &srcB, int srcBW, int srcBH)
{
    std::vector<uint8_t> resampled;
    const std::vector<uint8_t> *bPtr = &srcB;
    if (srcBW != dstW || srcBH != dstH)
    {
        ResampleD3Rgba8(srcB, srcBW, srcBH, dstW, dstH, resampled);
        bPtr = &resampled;
    }
    for (size_t i = 0; i < dst.size(); ++i)
    {
        dst[i] = static_cast<uint8_t>(std::min<int>(255, int(dst[i]) + int((*bPtr)[i])));
    }
}

bool SplitTopLevelCommaArgs(const std::string &inner, std::vector<std::string> &outArgs)
{
    outArgs.clear();
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < inner.size(); ++i)
    {
        if (inner[i] == '(')
        {
            ++depth;
        }
        else if (inner[i] == ')')
        {
            --depth;
            if (depth < 0)
            {
                return false;
            }
        }
        else if (inner[i] == ',' && depth == 0)
        {
            outArgs.push_back(TrimAscii(inner.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (depth != 0)
    {
        return false;
    }
    outArgs.push_back(TrimAscii(inner.substr(start)));
    return true;
}

bool ParseD3ImageProgramCall(const std::string &expr, std::string &outFnLower,
                             std::vector<std::string> &outArgs)
{
    const size_t openParen = expr.find('(');
    const size_t closeParen = expr.rfind(')');
    if (openParen == std::string::npos || closeParen == std::string::npos ||
        closeParen <= openParen || closeParen != expr.size() - 1)
    {
        return false;
    }
    const std::string fn = ToLowerAscii(TrimAscii(expr.substr(0, openParen)));
    if (fn.empty() || fn.find_first_of(" \t\r\n") != std::string::npos)
    {
        return false;
    }
    std::vector<std::string> args;
    if (!SplitTopLevelCommaArgs(expr.substr(openParen + 1, closeParen - openParen - 1), args) ||
        args.empty())
    {
        return false;
    }
    outFnLower = fn;
    outArgs = std::move(args);
    return true;
}

bool IsD3SingleInputProgramFn(const std::string &fn)
{
    return fn == "smoothnormals" || fn == "scale" || fn == "invertalpha" ||
           fn == "invertcolor" || fn == "makeintensity" || fn == "makealpha" ||
           fn == "d3lumaalpha" || fn == "downsize";
}

bool CanResolveD3ImageInternal(const D3ImageReader &reader, const std::string &imageExpr,
                               int depth);

bool CanResolveD3ProgramArgs(const D3ImageReader &reader, const std::string &fn,
                             const std::vector<std::string> &args, int depth)
{
    if (fn == "heightmap")
    {
        return !args.empty() && CanResolveD3ImageInternal(reader, args[0], depth + 1);
    }
    if (fn == "addnormals" || fn == "add")
    {
        return args.size() >= 2 && CanResolveD3ImageInternal(reader, args[0], depth + 1) &&
               CanResolveD3ImageInternal(reader, args[1], depth + 1);
    }
    if (IsD3SingleInputProgramFn(fn))
    {
        return !args.empty() && CanResolveD3ImageInternal(reader, args[0], depth + 1);
    }
    return false;
}

bool CanResolveD3ImageInternal(const D3ImageReader &reader, const std::string &imageExpr,
                               int depth)
{
    if ((!reader.assets && !reader.preloaded) || depth > 16)
    {
        return false;
    }
    const std::string expr = TrimAscii(imageExpr);
    if (expr.empty())
    {
        return false;
    }
    if (IsD3BuiltinImageName(ToLowerAscii(expr)))
    {
        return true;
    }

    std::string fn;
    std::vector<std::string> args;
    if (ParseD3ImageProgramCall(expr, fn, args) &&
        CanResolveD3ProgramArgs(reader, fn, args, depth))
    {
        return true;
    }
    if (CanResolveD3DirectImageFile(reader, expr))
    {
        return true;
    }
    const std::string ddsPath = BuildD3CompressedImageProgramDdsPath(expr);
    return !ddsPath.empty() && reader.Exists(ddsPath);
}

bool FindFirstD3LeafPath(const std::string &imageExpr, int depth, std::string &outPath)
{
    if (depth > 16)
    {
        return false;
    }
    const std::string expr = TrimAscii(imageExpr);
    if (expr.empty() || IsD3BuiltinOrSolidImageExpr(expr))
    {
        return false;
    }
    std::string fn;
    std::vector<std::string> args;
    if (!ParseD3ImageProgramCall(expr, fn, args))
    {
        outPath = expr;
        return true;
    }
    if (fn == "heightmap" || IsD3SingleInputProgramFn(fn))
    {
        return !args.empty() && FindFirstD3LeafPath(args[0], depth + 1, outPath);
    }
    if (fn == "addnormals" || fn == "add")
    {
        if (args.size() >= 2 && FindFirstD3LeafPath(args[0], depth + 1, outPath))
        {
            return true;
        }
        return args.size() >= 2 && FindFirstD3LeafPath(args[1], depth + 1, outPath);
    }
    return false;
}

bool ExtractD3HeightmapPathInternal(const std::string &imageExpr, int depth,
                                    std::string &outHeightPath)
{
    if (depth > 16)
    {
        return false;
    }
    const std::string expr = TrimAscii(imageExpr);
    if (expr.empty() || IsD3BuiltinOrSolidImageExpr(expr))
    {
        return false;
    }
    std::string fn;
    std::vector<std::string> args;
    if (!ParseD3ImageProgramCall(expr, fn, args))
    {
        return false;
    }
    if (fn == "heightmap")
    {
        return !args.empty() && FindFirstD3LeafPath(args[0], depth + 1, outHeightPath);
    }
    if (IsD3SingleInputProgramFn(fn))
    {
        return !args.empty() &&
               ExtractD3HeightmapPathInternal(args[0], depth + 1, outHeightPath);
    }
    if (fn == "addnormals" || fn == "add")
    {
        if (args.size() >= 2 && ExtractD3HeightmapPathInternal(args[0], depth + 1, outHeightPath))
        {
            return true;
        }
        return args.size() >= 2 &&
               ExtractD3HeightmapPathInternal(args[1], depth + 1, outHeightPath);
    }
    return false;
}

std::string StripD3TgaAndNormalizeSlashes(const std::string &raw)
{
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size())
    {
        if (i + 4 <= raw.size() && raw[i] == '.' &&
            std::tolower(static_cast<unsigned char>(raw[i + 1])) == 't' &&
            std::tolower(static_cast<unsigned char>(raw[i + 2])) == 'g' &&
            std::tolower(static_cast<unsigned char>(raw[i + 3])) == 'a')
        {
            i += 4;
            continue;
        }
        out.push_back(raw[i] == '\\' ? '/' : raw[i]);
        ++i;
    }
    return out;
}

struct D3ProgLexer
{
    std::string src;
    size_t pos = 0;

    static bool IsDecimalDigit(char c) { return c >= '0' && c <= '9'; }
    static bool IsHexDigit(char c)
    {
        return IsDecimalDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    bool SkipWhiteSpaceAndComments()
    {
        while (pos < src.size())
        {
            const unsigned char ch = static_cast<unsigned char>(src[pos]);
            if (ch <= ' ')
            {
                ++pos;
                continue;
            }
            if (src[pos] == '/' && pos + 1 < src.size() && src[pos + 1] == '/')
            {
                pos += 2;
                while (pos < src.size() && src[pos] != '\n')
                {
                    ++pos;
                }
                if (pos >= src.size())
                {
                    return false;
                }
                ++pos;
                continue;
            }
            if (src[pos] == '/' && pos + 1 < src.size() && src[pos + 1] == '*')
            {
                pos += 2;
                while (pos + 1 < src.size() && !(src[pos] == '*' && src[pos + 1] == '/'))
                {
                    ++pos;
                }
                if (pos + 1 >= src.size())
                {
                    pos = src.size();
                    return false;
                }
                pos += 2;
                continue;
            }
            return true;
        }
        return false;
    }

    bool ReadNumber(std::string &token)
    {
        const size_t start = pos;
        const char c = src[pos];
        const char c2 = (pos + 1 < src.size()) ? src[pos + 1] : '\0';
        if (c == '0' && c2 != '.')
        {
            if (c2 == 'x' || c2 == 'X')
            {
                pos += 2;
                while (pos < src.size() && IsHexDigit(src[pos]))
                {
                    ++pos;
                }
            }
            else if (c2 == 'b' || c2 == 'B')
            {
                pos += 2;
                while (pos < src.size() && (src[pos] == '0' || src[pos] == '1'))
                {
                    ++pos;
                }
            }
            else
            {
                ++pos;
                while (pos < src.size() && src[pos] >= '0' && src[pos] <= '7')
                {
                    ++pos;
                }
            }
        }
        else
        {
            int dot = 0;
            while (pos < src.size() && (IsDecimalDigit(src[pos]) || src[pos] == '.'))
            {
                if (src[pos] == '.')
                {
                    ++dot;
                }
                ++pos;
            }
            if (dot == 0 && pos < src.size() && (src[pos] == 'e' || src[pos] == 'E'))
            {
                ++dot;
            }
            if (dot == 1)
            {
                if (pos < src.size() && (src[pos] == 'e' || src[pos] == 'E'))
                {
                    ++pos;
                    if (pos < src.size() && (src[pos] == '-' || src[pos] == '+'))
                    {
                        ++pos;
                    }
                    while (pos < src.size() && IsDecimalDigit(src[pos]))
                    {
                        ++pos;
                    }
                }
                if (pos < src.size() &&
                    (src[pos] == 'f' || src[pos] == 'F' || src[pos] == 'l' || src[pos] == 'L'))
                {
                    ++pos;
                }
            }
        }
        token = src.substr(start, pos - start);
        return !token.empty();
    }

    bool ReadName(std::string &token)
    {
        const size_t start = pos;
        ++pos;
        while (pos < src.size())
        {
            const char c = src[pos];
            const bool allowed =
                (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '/' || c == '\\' ||
                c == ':' || c == '.';
            if (!allowed)
            {
                break;
            }
            ++pos;
        }
        token = src.substr(start, pos - start);
        return true;
    }

    bool ReadString(std::string &token)
    {
        const char quote = src[pos++];
        const size_t start = pos;
        while (pos < src.size() && src[pos] != quote)
        {
            ++pos;
        }
        if (pos >= src.size())
        {
            return false;
        }
        token = src.substr(start, pos - start);
        ++pos;
        return true;
    }

    bool ReadPunctuation(std::string &token)
    {
        static constexpr const char *kPunctuations[] = {
            ">>=", "<<=", "...", "##", "&&", "||", ">=", "<=", "==", "!=",
            "*=", "/=", "%=", "+=", "-=", "++", "--", "&=", "|=", "^=", ">>",
            "<<", "->", "::", ".*", "*", "/", "%", "+", "-", "=", "&", "|",
            "^", "~", "!", ">", "<", ".", ",", ";", ":", "?", "(", ")", "[",
            "]", "{", "}"
        };
        for (const char *punct : kPunctuations)
        {
            const size_t len = std::strlen(punct);
            if (src.compare(pos, len, punct) == 0)
            {
                token = punct;
                pos += len;
                return true;
            }
        }
        return false;
    }

    bool Next(std::string &token)
    {
        if (!SkipWhiteSpaceAndComments())
        {
            return false;
        }
        const char c = src[pos];
        const char next = (pos + 1 < src.size()) ? src[pos + 1] : '\0';
        if (IsDecimalDigit(c) || (c == '.' && IsDecimalDigit(next)))
        {
            return ReadNumber(token);
        }
        if (c == '"' || c == '\'')
        {
            return ReadString(token);
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
            c == '/' || c == '\\' || c == '.')
        {
            return ReadName(token);
        }
        return ReadPunctuation(token);
    }
};

struct D3ImageProgramCanonicalizer
{
    D3ProgLexer lexer;
    std::string buffer;

    explicit D3ImageProgramCanonicalizer(std::string expr) { lexer.src = std::move(expr); }

    void AppendToken(const std::string &token)
    {
        if (!buffer.empty())
        {
            buffer.push_back(' ');
        }
        buffer += token;
    }

    bool ReadAndAppend()
    {
        std::string token;
        if (!lexer.Next(token))
        {
            return false;
        }
        AppendToken(token);
        return true;
    }

    bool MatchAndAppend(const char *match)
    {
        std::string token;
        if (!lexer.Next(token) || token != match)
        {
            return false;
        }
        buffer += match;
        return true;
    }

    bool ParseExpr()
    {
        std::string token;
        if (!lexer.Next(token))
        {
            return false;
        }
        AppendToken(token);
        const std::string lower = ToLowerAscii(token);
        if (lower == "heightmap")
        {
            return MatchAndAppend("(") && ParseExpr() && MatchAndAppend(",") &&
                   ReadAndAppend() && MatchAndAppend(")");
        }
        if (lower == "addnormals" || lower == "add")
        {
            return MatchAndAppend("(") && ParseExpr() && MatchAndAppend(",") &&
                   ParseExpr() && MatchAndAppend(")");
        }
        if (lower == "smoothnormals")
        {
            return MatchAndAppend("(") && ParseExpr() && MatchAndAppend(")");
        }
        if (lower == "scale")
        {
            if (!MatchAndAppend("("))
            {
                return false;
            }
            ParseExpr();
            for (int i = 0; i < 4; ++i)
            {
                if (!MatchAndAppend(",") || !ReadAndAppend())
                {
                    return false;
                }
            }
            return MatchAndAppend(")");
        }
        if (lower == "invertalpha" || lower == "invertcolor" ||
            lower == "makeintensity" || lower == "makealpha" ||
            lower == "d3lumaalpha" || lower == "downsize")
        {
            if (!MatchAndAppend("("))
            {
                return false;
            }
            ParseExpr();
            return MatchAndAppend(")");
        }
        return true;
    }
};

std::string ConvertCanonicalImageProgramToDdsPath(const std::string &canonical)
{
    std::string out = "dds/";
    int depth = 0;
    for (const char ch : canonical)
    {
        if (ch == '/' || ch == '\\' || ch == '(')
        {
            if (depth < 4)
            {
                out.push_back('/');
                ++depth;
            }
            else
            {
                out.push_back(' ');
            }
        }
        else if (ch == '<' || ch == '>' || ch == ':' || ch == '|' || ch == '"' || ch == '.')
        {
            out.push_back('_');
        }
        else if (ch == ' ' && !out.empty() && out.back() == '/')
        {
            // Doom 3 ignores a space immediately after a slash.
        }
        else if (ch == ')' || ch == ',')
        {
            // Doom 3 always ignores ')' and ','.
        }
        else
        {
            out.push_back(ch);
        }
    }
    out += ".dds";
    return out;
}

std::string BuildD3CompressedImageProgramDdsPathInternal(const std::string &imageExpr)
{
    const std::string normalized = StripD3TgaAndNormalizeSlashes(imageExpr);
    D3ImageProgramCanonicalizer canonicalizer(normalized);
    if (!canonicalizer.ParseExpr() || canonicalizer.buffer.empty())
    {
        return {};
    }
    return ConvertCanonicalImageProgramToDdsPath(canonicalizer.buffer);
}

bool TryLoadSolidBuiltin(const std::string &lower, std::vector<uint8_t> &outRgba,
                         uint32_t &outWidth, uint32_t &outHeight, std::string &outResolvedPath)
{
    uint8_t r = 0, g = 0, b = 0, a = 255;
    if (lower == "_white" || lower == "*white")
    {
        r = g = b = 255;
    }
    else if (lower == "_black" || lower == "*black" || lower == "_fog")
    {
        r = g = b = 0;
    }
    else if (lower == "_flat")
    {
        r = 128;
        g = 128;
        b = 255;
    }
    else if (lower == "_quadratic")
    {
        // Radial quadratic falloff matching Doom 3 R_QuadraticImage (32x32 with zero border).
        outWidth = 32;
        outHeight = 32;
        outRgba.resize(32u * 32u * 4u);
        for (uint32_t y = 0; y < 32u; ++y)
        {
            for (uint32_t x = 0; x < 32u; ++x)
            {
                uint8_t v = 0;
                if (x > 0u && x < 31u && y > 0u && y < 31u)
                {
                    const float dx = (static_cast<float>(x) - 15.5f) / 15.5f;
                    const float dy = (static_cast<float>(y) - 15.5f) / 15.5f;
                    const float r2 = dx * dx + dy * dy;
                    const float f = (r2 < 1.0f) ? (1.0f - r2) * (1.0f - r2) : 0.0f;
                    v = static_cast<uint8_t>(std::clamp(std::lround(f * 255.0f), 0l, 255l));
                }
                const size_t idx = (static_cast<size_t>(y) * 32u + x) * 4u;
                outRgba[idx + 0u] = v;
                outRgba[idx + 1u] = v;
                outRgba[idx + 2u] = v;
                outRgba[idx + 3u] = 255u;
            }
        }
        outResolvedPath = lower;
        return true;
    }
    else if (lower == "_default" || lower == "_scratch" ||
             lower == "_nofalloff" || lower == "_cinematic" || lower == "_currentrender")
    {
        r = g = b = 192;
    }
    else
    {
        return false;
    }

    outWidth = 4;
    outHeight = 4;
    outRgba.resize(4u * 4u * 4u);
    for (size_t i = 0; i < outRgba.size(); i += 4)
    {
        outRgba[i + 0] = r;
        outRgba[i + 1] = g;
        outRgba[i + 2] = b;
        outRgba[i + 3] = a;
    }
    outResolvedPath = lower;
    return true;
}

bool TryLoadDirectImageFile(const D3ImageReader &reader, const std::string &rawPath,
                            std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                            std::string &outResolvedPath, bool *outIsRxgbNormal)
{
    std::vector<std::string> candidates;
    BuildD3DirectCandidateList(rawPath, candidates);

    for (const std::string &cand : candidates)
    {
        std::vector<uint8_t> bytes;
        if (!reader.ReadFile(cand, bytes) || bytes.empty())
        {
            continue;
        }
        int w = 0, h = 0;
        if (DecodeD3ImageBytesToRgba8(bytes.data(), bytes.size(), w, h, outRgba, outIsRxgbNormal) &&
            w > 0 && h > 0)
        {
            outWidth = static_cast<uint32_t>(w);
            outHeight = static_cast<uint32_t>(h);
            outResolvedPath = cand;
            return true;
        }
    }
    return false;
}

bool LoadD3ImageInternal(const D3ImageReader &reader, const std::string &imageExpr, int depth,
                         std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                         std::string &outResolvedPath, bool *outIsRxgbNormal);

bool LoadD3ImageInternalBody(const D3ImageReader &reader, const std::string &expr, int depth,
                             std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                             std::string &outResolvedPath, bool *outIsRxgbNormal)
{
    const std::string lowerExpr = ToLowerAscii(expr);
    if (TryLoadSolidBuiltin(lowerExpr, outRgba, outWidth, outHeight, outResolvedPath))
    {
        if (outIsRxgbNormal)
        {
            *outIsRxgbNormal = false;
        }
        return true;
    }

    const size_t openParen = expr.find('(');
    const size_t closeParen = expr.rfind(')');
    if (openParen != std::string::npos && closeParen != std::string::npos &&
        closeParen > openParen && closeParen == expr.size() - 1)
    {
        const std::string fn = ToLowerAscii(TrimAscii(expr.substr(0, openParen)));
        const std::string inner = expr.substr(openParen + 1, closeParen - openParen - 1);
        std::vector<std::string> args;
        if (!SplitTopLevelCommaArgs(inner, args) || args.empty())
        {
            return false;
        }

        if (!LoadD3ImageInternal(reader, args[0], depth + 1, outRgba, outWidth, outHeight,
                                 outResolvedPath, outIsRxgbNormal))
        {
            return false;
        }

        const int w = static_cast<int>(outWidth);
        const int h = static_cast<int>(outHeight);

        if (fn == "heightmap")
        {
            const float bumpScale = (args.size() >= 2) ? std::strtof(args[1].c_str(), nullptr) : 4.0f;
            ApplyHeightmapToNormalMap(outRgba, w, h, bumpScale);
            if (outIsRxgbNormal)
            {
                *outIsRxgbNormal = false;
            }
            outResolvedPath = "heightmap(" + outResolvedPath + ")";
            return true;
        }
        if (fn == "addnormals" && args.size() >= 2)
        {
            std::vector<uint8_t> rgba2;
            uint32_t w2 = 0, h2 = 0;
            std::string path2;
            if (!LoadD3ImageInternal(reader, args[1], depth + 1, rgba2, w2, h2, path2, nullptr))
            {
                return false;
            }
            ApplyAddNormalMaps(outRgba, w, h, rgba2, static_cast<int>(w2), static_cast<int>(h2));
            if (outIsRxgbNormal)
            {
                *outIsRxgbNormal = false;
            }
            outResolvedPath = "addnormals(" + outResolvedPath + "," + path2 + ")";
            return true;
        }
        if (fn == "smoothnormals")
        {
            ApplySmoothNormals(outRgba, w, h);
            return true;
        }
        if (fn == "add" && args.size() >= 2)
        {
            std::vector<uint8_t> rgba2;
            uint32_t w2 = 0, h2 = 0;
            std::string path2;
            if (!LoadD3ImageInternal(reader, args[1], depth + 1, rgba2, w2, h2, path2, nullptr))
            {
                return false;
            }
            ApplyImageAdd(outRgba, w, h, rgba2, static_cast<int>(w2), static_cast<int>(h2));
            return true;
        }
        if (fn == "scale")
        {
            float s[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            for (int c = 0; c < 4 && static_cast<size_t>(c + 1) < args.size(); ++c)
            {
                s[c] = std::strtof(args[c + 1].c_str(), nullptr);
            }
            for (size_t i = 0; i < outRgba.size(); ++i)
            {
                outRgba[i] = ClampByteF(static_cast<float>(outRgba[i]) * s[i & 3u]);
            }
            return true;
        }
        if (fn == "invertalpha")
        {
            for (size_t i = 0; i + 3 < outRgba.size(); i += 4)
            {
                outRgba[i + 3] = static_cast<uint8_t>(255 - outRgba[i + 3]);
            }
            return true;
        }
        if (fn == "invertcolor")
        {
            for (size_t i = 0; i + 3 < outRgba.size(); i += 4)
            {
                outRgba[i + 0] = static_cast<uint8_t>(255 - outRgba[i + 0]);
                outRgba[i + 1] = static_cast<uint8_t>(255 - outRgba[i + 1]);
                outRgba[i + 2] = static_cast<uint8_t>(255 - outRgba[i + 2]);
            }
            return true;
        }
        if (fn == "makeintensity")
        {
            for (size_t i = 0; i + 3 < outRgba.size(); i += 4)
            {
                const uint8_t v = outRgba[i + 0];
                outRgba[i + 1] = v;
                outRgba[i + 2] = v;
                outRgba[i + 3] = v;
            }
            return true;
        }
        if (fn == "makealpha")
        {
            for (size_t i = 0; i + 3 < outRgba.size(); i += 4)
            {
                const uint8_t avg = static_cast<uint8_t>(
                    (uint32_t(outRgba[i + 0]) + uint32_t(outRgba[i + 1]) + uint32_t(outRgba[i + 2])) / 3u);
                outRgba[i + 0] = 255;
                outRgba[i + 1] = 255;
                outRgba[i + 2] = 255;
                outRgba[i + 3] = avg;
            }
            return true;
        }
        if (fn == "d3lumaalpha")
        {
            ApplyD3LumaAlpha(outRgba);
            if (outIsRxgbNormal)
            {
                *outIsRxgbNormal = false;
            }
            outResolvedPath = "d3lumaalpha(" + outResolvedPath + ")";
            return true;
        }
        if (fn == "downsize")
        {
            return true;
        }
    }

    return TryLoadDirectImageFile(reader, expr, outRgba, outWidth, outHeight, outResolvedPath,
                                  outIsRxgbNormal);
}

bool LoadD3ImageInternal(const D3ImageReader &reader, const std::string &imageExpr, int depth,
                         std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                         std::string &outResolvedPath, bool *outIsRxgbNormal)
{
    if ((!reader.assets && !reader.preloaded) || depth > 16)
    {
        return false;
    }

    const std::string expr = TrimAscii(imageExpr);
    if (expr.empty())
    {
        return false;
    }

    if (LoadD3ImageInternalBody(reader, expr, depth, outRgba, outWidth, outHeight,
                                outResolvedPath, outIsRxgbNormal))
    {
        return true;
    }

    // Precompressed Doom 3 image programs live under dds/addnormals/... and dds/heightmap/...
    // and are used when the source .tga files are not shipped.
    std::string fn;
    std::vector<std::string> args;
    if (ParseD3ImageProgramCall(expr, fn, args))
    {
        const std::string ddsPath = BuildD3CompressedImageProgramDdsPath(expr);
        if (!ddsPath.empty() &&
            TryLoadDirectImageFile(reader, ddsPath, outRgba, outWidth, outHeight,
                                   outResolvedPath, outIsRxgbNormal))
        {
            return true;
        }
    }
    return false;
}

void CollectD3PredecodeLeafExprs(const std::string &expr, int depth,
                                 std::vector<std::string> &outLeaves)
{
    if (depth > 16)
    {
        return;
    }
    const std::string trimmed = TrimAscii(expr);
    if (trimmed.empty() || IsD3BuiltinOrSolidImageExpr(trimmed))
    {
        return;
    }
    std::string fn;
    std::vector<std::string> args;
    if (ParseD3ImageProgramCall(trimmed, fn, args) && !args.empty())
    {
        const std::string lowerFn = ToLowerAscii(fn);
        CollectD3PredecodeLeafExprs(args[0], depth + 1, outLeaves);
        if ((lowerFn == "addnormals" || lowerFn == "add") && args.size() >= 2)
        {
            CollectD3PredecodeLeafExprs(args[1], depth + 1, outLeaves);
        }
        const std::string ddsPath = BuildD3CompressedImageProgramDdsPathInternal(trimmed);
        if (!ddsPath.empty())
        {
            outLeaves.push_back(ddsPath);
        }
        return;
    }
    outLeaves.push_back(trimmed);
}

bool DecodeD3ImageWithReader(const D3ImageReader &reader, const std::string &imageExpr,
                             D3PredecodedImageEntry &outEntry)
{
    std::vector<uint8_t> rgba;
    uint32_t w = 0;
    uint32_t h = 0;
    std::string resolved;
    bool isRxgb = false;
    if (!LoadD3ImageInternal(reader, imageExpr, 0, rgba, w, h, resolved, &isRxgb))
    {
        return false;
    }
    if (w == 0u || h == 0u || rgba.empty())
    {
        return false;
    }
    outEntry.rgba = std::move(rgba);
    outEntry.width = w;
    outEntry.height = h;
    outEntry.resolvedPath = std::move(resolved);
    outEntry.isRxgbNormal = isRxgb;
    return true;
}

} // namespace

bool DecodeD3TgaToRgba8(const uint8_t *data, size_t size, int &outWidth, int &outHeight,
                        std::vector<uint8_t> &outRgba)
{
    outWidth = 0;
    outHeight = 0;
    outRgba.clear();

    if (!data || size < 18)
    {
        return false;
    }

    const uint8_t idLength = data[0];
    const uint8_t colormapType = data[1];
    const uint8_t imageType = data[2];
    const int width = static_cast<int>(data[12]) | (static_cast<int>(data[13]) << 8);
    const int height = static_cast<int>(data[14]) | (static_cast<int>(data[15]) << 8);
    const int pixelSize = data[16];
    const uint8_t descriptor = data[17];

    if (colormapType != 0 || width <= 0 || height <= 0 || width > 16384 || height > 16384)
    {
        return false;
    }
    const bool isUncompressed = (imageType == 2 || imageType == 3);
    const bool isRle = (imageType == 10 || imageType == 11);
    const bool isGray = (imageType == 3 || imageType == 11);
    if (!isUncompressed && !isRle)
    {
        return false;
    }
    if (isGray && pixelSize != 8 && pixelSize != 16)
    {
        return false;
    }
    if (!isGray && pixelSize != 16 && pixelSize != 24 && pixelSize != 32)
    {
        return false;
    }

    const size_t offset = 18u + idLength;
    if (offset >= size)
    {
        return false;
    }
    const size_t bpp = static_cast<size_t>(pixelSize / 8);
    const size_t totalPixels = static_cast<size_t>(width) * static_cast<size_t>(height);

    std::vector<uint8_t> decoded(totalPixels * 4u);
    const uint8_t *src = data + offset;
    const uint8_t *srcEnd = data + size;

    if (isUncompressed)
    {
        if (static_cast<size_t>(srcEnd - src) < totalPixels * bpp)
        {
            return false;
        }
        for (size_t i = 0; i < totalPixels; ++i)
        {
            DecodeTgaPixel(src + i * bpp, pixelSize, isGray, &decoded[i * 4]);
        }
    }
    else
    {
        size_t px = 0;
        while (px < totalPixels && src < srcEnd)
        {
            const uint8_t packet = *src++;
            const size_t count = static_cast<size_t>(packet & 0x7Fu) + 1u;
            if (px + count > totalPixels)
            {
                return false;
            }
            if (packet & 0x80u)
            {
                if (static_cast<size_t>(srcEnd - src) < bpp)
                {
                    return false;
                }
                uint8_t rgba[4]{};
                DecodeTgaPixel(src, pixelSize, isGray, rgba);
                src += bpp;
                for (size_t i = 0; i < count; ++i, ++px)
                {
                    std::memcpy(&decoded[px * 4], rgba, 4);
                }
            }
            else
            {
                if (static_cast<size_t>(srcEnd - src) < count * bpp)
                {
                    return false;
                }
                for (size_t i = 0; i < count; ++i, ++px)
                {
                    DecodeTgaPixel(src + i * bpp, pixelSize, isGray, &decoded[px * 4]);
                }
                src += count * bpp;
            }
        }
        if (px != totalPixels)
        {
            return false;
        }
    }

    const bool topDown = (descriptor & 0x20u) != 0;
    const bool rightToLeft = (descriptor & 0x10u) != 0;
    outWidth = width;
    outHeight = height;
    outRgba.resize(totalPixels * 4u);

    for (int y = 0; y < height; ++y)
    {
        const int srcY = topDown ? y : (height - 1 - y);
        for (int x = 0; x < width; ++x)
        {
            const int srcX = rightToLeft ? (width - 1 - x) : x;
            const size_t sIdx = (static_cast<size_t>(srcY) * width + srcX) * 4;
            const size_t dIdx = (static_cast<size_t>(y) * width + x) * 4;
            std::memcpy(&outRgba[dIdx], &decoded[sIdx], 4);
        }
    }
    return true;
}

bool DecodeD3ImageBytesToRgba8(const uint8_t *data, size_t size, int &outWidth, int &outHeight,
                                std::vector<uint8_t> &outRgba, bool *outIsRxgbNormal)
{
    if (outIsRxgbNormal)
    {
        *outIsRxgbNormal = false;
    }
    if (!data || size < 4)
    {
        outWidth = 0;
        outHeight = 0;
        outRgba.clear();
        return false;
    }

    if (ReadLe32(data) == kDdsMagic)
    {
        return DecodeD3DdsToRgba8(data, size, outWidth, outHeight, outRgba, outIsRxgbNormal);
    }

    if (HasImageSignatureStbi(data, size))
    {
        int w = 0, h = 0, comp = 0;
        stbi_uc *loaded = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &comp, 4);
        if (loaded && w > 0 && h > 0)
        {
            outWidth = w;
            outHeight = h;
            outRgba.assign(loaded, loaded + static_cast<size_t>(w) * h * 4);
            stbi_image_free(loaded);
            return true;
        }
        if (loaded)
        {
            stbi_image_free(loaded);
        }
    }

    if (DecodeD3TgaToRgba8(data, size, outWidth, outHeight, outRgba))
    {
        return true;
    }

    int w = 0, h = 0, comp = 0;
    stbi_uc *loaded = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &comp, 4);
    if (loaded && w > 0 && h > 0)
    {
        outWidth = w;
        outHeight = h;
        outRgba.assign(loaded, loaded + static_cast<size_t>(w) * h * 4);
        stbi_image_free(loaded);
        return true;
    }
    if (loaded)
    {
        stbi_image_free(loaded);
    }

    outWidth = 0;
    outHeight = 0;
    outRgba.clear();
    return false;
}

void ResampleD3Rgba8(const std::vector<uint8_t> &src, int srcW, int srcH, int dstW, int dstH,
                     std::vector<uint8_t> &outRgba)
{
    if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0 ||
        src.size() < static_cast<size_t>(srcW) * srcH * 4)
    {
        outRgba.clear();
        return;
    }
    if (srcW == dstW && srcH == dstH)
    {
        outRgba = src;
        return;
    }
    outRgba.resize(static_cast<size_t>(dstW) * dstH * 4);
    for (int y = 0; y < dstH; ++y)
    {
        const float v = (static_cast<float>(y) + 0.5f) * static_cast<float>(srcH) / static_cast<float>(dstH) - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(v)), 0, srcH - 1);
        const int y1 = std::min(y0 + 1, srcH - 1);
        const float fy = std::clamp(v - static_cast<float>(y0), 0.0f, 1.0f);
        for (int x = 0; x < dstW; ++x)
        {
            const float u =
                (static_cast<float>(x) + 0.5f) * static_cast<float>(srcW) / static_cast<float>(dstW) - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(u)), 0, srcW - 1);
            const int x1 = std::min(x0 + 1, srcW - 1);
            const float fx = std::clamp(u - static_cast<float>(x0), 0.0f, 1.0f);

            const size_t i00 = (static_cast<size_t>(y0) * srcW + x0) * 4;
            const size_t i10 = (static_cast<size_t>(y0) * srcW + x1) * 4;
            const size_t i01 = (static_cast<size_t>(y1) * srcW + x0) * 4;
            const size_t i11 = (static_cast<size_t>(y1) * srcW + x1) * 4;
            const size_t dstIdx = (static_cast<size_t>(y) * dstW + x) * 4;

            for (int ch = 0; ch < 4; ++ch)
            {
                const float top = (1.0f - fx) * src[i00 + ch] + fx * src[i10 + ch];
                const float bot = (1.0f - fx) * src[i01 + ch] + fx * src[i11 + ch];
                outRgba[dstIdx + ch] = ClampByteF((1.0f - fy) * top + fy * bot);
            }
        }
    }
}

bool D3RgbaHasTransparentAlpha(const std::vector<uint8_t> &rgba)
{
    for (size_t i = 3; i < rgba.size(); i += 4)
    {
        if (rgba[i] < 250u)
        {
            return true;
        }
    }
    return false;
}

void ApplyD3LumaAlpha(std::vector<uint8_t> &rgba)
{
    for (size_t i = 0; i + 3 < rgba.size(); i += 4)
    {
        uint8_t r = rgba[i + 0];
        uint8_t g = rgba[i + 1];
        uint8_t b = rgba[i + 2];
        const uint8_t peak = std::max(r, std::max(g, b));
        if (peak <= 6u)
        {
            rgba[i + 0] = 0u;
            rgba[i + 1] = 0u;
            rgba[i + 2] = 0u;
            rgba[i + 3] = 0u;
            continue;
        }
        if (peak < 18u)
        {
            const float scale = static_cast<float>(peak - 6u) / 12.0f;
            r = ClampByteF(static_cast<float>(r) * scale);
            g = ClampByteF(static_cast<float>(g) * scale);
            b = ClampByteF(static_cast<float>(b) * scale);
            rgba[i + 0] = r;
            rgba[i + 1] = g;
            rgba[i + 2] = b;
        }
        const uint8_t effPeak = std::max(r, std::max(g, b));
        const float norm = static_cast<float>(effPeak) / 255.0f;
        rgba[i + 3] = ClampByteF(std::pow(norm, 2.2f) * 255.0f);
    }
}

bool LoadD3ImageFromAssets(const EditorAssetSource *assets, const std::string &imageExpr,
                           std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                           std::string &outResolvedPath, bool *outIsRxgbNormal)
{
    if (!assets)
    {
        return false;
    }
    const std::string cacheKey = NormalizeD3PredecodeExprKey(imageExpr);
    if (!cacheKey.empty())
    {
        std::lock_guard<std::mutex> lock(g_d3PredecodedMutex);
        if (const auto it = g_d3PredecodedImages.find(cacheKey); it != g_d3PredecodedImages.end())
        {
            const D3PredecodedImageEntry &entry = it->second;
            outRgba = entry.rgba;
            outWidth = entry.width;
            outHeight = entry.height;
            outResolvedPath = entry.resolvedPath;
            if (outIsRxgbNormal)
            {
                *outIsRxgbNormal = entry.isRxgbNormal;
            }
            return true;
        }
    }
    const D3ImageReader reader{ assets, nullptr, true };
    return LoadD3ImageInternal(reader, imageExpr, 0, outRgba, outWidth, outHeight,
                               outResolvedPath, outIsRxgbNormal);
}

std::string BuildD3CompressedImageProgramDdsPath(const std::string &imageExpr)
{
    return BuildD3CompressedImageProgramDdsPathInternal(imageExpr);
}

bool CanResolveD3ImageFromAssets(const EditorAssetSource *assets, const std::string &imageExpr)
{
    const D3ImageReader reader{ assets, nullptr, true };
    return CanResolveD3ImageInternal(reader, imageExpr, 0);
}

void PredecodeD3ImagesForLevelLoad(const EditorAssetSource *assets,
                                   const std::vector<std::string> &imageExprs)
{
    if (!assets || imageExprs.empty())
    {
        return;
    }

    std::vector<std::string> uniqueExprs;
    std::vector<std::string> leafExprs;
    std::unordered_set<std::string> seenExprs;
    std::unordered_set<std::string> seenLeaves;
    uniqueExprs.reserve(imageExprs.size());
    leafExprs.reserve(imageExprs.size() * 2u);

    for (const std::string &rawExpr : imageExprs)
    {
        const std::string trimmed = TrimAscii(rawExpr);
        if (trimmed.empty())
        {
            continue;
        }
        const std::string key = NormalizeD3PredecodeExprKey(trimmed);
        if (!seenExprs.insert(key).second)
        {
            continue;
        }
        uniqueExprs.push_back(trimmed);

        std::vector<std::string> leaves;
        CollectD3PredecodeLeafExprs(trimmed, 0, leaves);
        for (const std::string &leaf : leaves)
        {
            const std::string trimmedLeaf = TrimAscii(leaf);
            if (trimmedLeaf.empty())
            {
                continue;
            }
            const std::string leafKey = NormalizeD3PredecodeExprKey(trimmedLeaf);
            if (seenLeaves.insert(leafKey).second)
            {
                leafExprs.push_back(trimmedLeaf);
            }
        }
    }
    if (uniqueExprs.empty())
    {
        return;
    }

    // Read raw file bytes on the calling (main/frame-owner) thread; EditorAssetSource::ReadFile
    // forwards to host VFS/PK4 callbacks that are not thread-safe.
    std::unordered_map<std::string, std::vector<uint8_t>> preloaded;
    preloaded.reserve(leafExprs.size() + 16u);
    for (const std::string &leaf : leafExprs)
    {
        std::vector<std::string> candidates;
        BuildD3DirectCandidateList(leaf, candidates);
        for (const std::string &candidate : candidates)
        {
            std::vector<uint8_t> bytes;
            if (assets->ReadFile(candidate, bytes) && !bytes.empty())
            {
                preloaded.emplace(NormalizeEditorAssetPath(candidate), std::move(bytes));
                break;
            }
        }
    }

    unsigned hw = std::thread::hardware_concurrency();
    size_t workerCount = (hw >= 4u) ? std::min<size_t>(4u, static_cast<size_t>(hw) - 1u) : 1u;
    workerCount = std::max<size_t>(1u, std::min<size_t>(workerCount, uniqueExprs.size()));

    struct DecodedPair
    {
        std::string key;
        D3PredecodedImageEntry entry;
    };
    std::vector<std::vector<DecodedPair>> workerResults(workerCount);
    const D3ImageReader workerReader{ nullptr, &preloaded, false };
    std::atomic<size_t> nextIndex{ 0u };

    auto worker = [&](size_t workerIdx) {
        auto &bucket = workerResults[workerIdx];
        bucket.reserve(uniqueExprs.size() / workerCount + 1u);
        for (;;)
        {
            const size_t idx = nextIndex.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= uniqueExprs.size())
            {
                break;
            }
            D3PredecodedImageEntry entry;
            if (DecodeD3ImageWithReader(workerReader, uniqueExprs[idx], entry))
            {
                bucket.push_back({ NormalizeD3PredecodeExprKey(uniqueExprs[idx]),
                                   std::move(entry) });
            }
        }
    };

    std::vector<std::thread> threads;
    if (workerCount > 1u)
    {
        threads.reserve(workerCount - 1u);
        for (size_t w = 1u; w < workerCount; ++w)
        {
            threads.emplace_back(worker, w);
        }
    }
    worker(0u);
    for (std::thread &t : threads)
    {
        t.join();
    }

    std::lock_guard<std::mutex> lock(g_d3PredecodedMutex);
    for (auto &bucket : workerResults)
    {
        for (DecodedPair &pair : bucket)
        {
            g_d3PredecodedImages[pair.key] = std::move(pair.entry);
        }
    }
}

void ClearD3PredecodedImageCache()
{
    std::lock_guard<std::mutex> lock(g_d3PredecodedMutex);
    g_d3PredecodedImages.clear();
}

size_t GetD3PredecodedImageCount()
{
    std::lock_guard<std::mutex> lock(g_d3PredecodedMutex);
    return g_d3PredecodedImages.size();
}

bool ExtractD3HeightmapPath(const std::string &bumpExpr, std::string &outHeightPath)
{
    outHeightPath.clear();
    return ExtractD3HeightmapPathInternal(bumpExpr, 0, outHeightPath);
}
