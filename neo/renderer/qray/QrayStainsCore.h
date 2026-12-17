#ifndef __QRAY_STAINS_CORE_H__
#define __QRAY_STAINS_CORE_H__

#include <qray/qray.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

// Host-independent Doom 3 -> QuakeRay surface stain helpers.
// Kept header-only so both the runtime bridge and the headless parity tests
// use the exact same classification/persistence rules.

namespace qrayd3
{

constexpr uint32_t kMaxStainJournalRecords = 32768u;
constexpr float kStainWetDecayRate = 0.018f;
constexpr float kStainHeatDecayRate = 0.11f;
constexpr uint32_t kStainJournalVersion = 1u;
constexpr size_t kStainRecordBytes = 72u;
constexpr size_t kStainJournalHeaderBytes = 12u;

struct StainRecord
{
    QrSurfaceStainInfo info = {};
    double stampTimeSec = 0.0;
};

inline bool ContainsLowerAscii(const char *lower, const char *needle)
{
    return lower != nullptr && needle != nullptr && std::strstr(lower, needle) != nullptr;
}

inline QrSurfaceStainKind ClassifyStainMaterial(const char *materialName)
{
    if (materialName == nullptr || materialName[0] == '\0')
    {
        return QR_SURFACE_STAIN_NONE;
    }

    char lower[512];
    size_t n = 0;
    for (const char *p = materialName; *p != '\0' && n + 1u < sizeof(lower); ++p)
    {
        char ch = *p;
        if (ch == '\\')
        {
            ch = '/';
        }
        if (ch >= 'A' && ch <= 'Z')
        {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        lower[n++] = ch;
    }
    lower[n] = '\0';

    // Bullet holes (textures/decals/bulleth02, testbulletglass1) stay classic
    // decals; only blood and scorch/burn/explosion marks become RT stains.
    if (ContainsLowerAscii(lower, "dsplat") || ContainsLowerAscii(lower, "bloodsplat") ||
        ContainsLowerAscii(lower, "blood_splat") || ContainsLowerAscii(lower, "blood"))
    {
        return QR_SURFACE_STAIN_BLOOD;
    }
    if (ContainsLowerAscii(lower, "ballburn") || ContainsLowerAscii(lower, "burnmark") ||
        ContainsLowerAscii(lower, "burn_mark") || ContainsLowerAscii(lower, "scorch") ||
        ContainsLowerAscii(lower, "bfg_wallmark"))
    {
        return QR_SURFACE_STAIN_SCORCH;
    }
    if (ContainsLowerAscii(lower, "acid") || ContainsLowerAscii(lower, "slime"))
    {
        return QR_SURFACE_STAIN_ACID;
    }
    if (ContainsLowerAscii(lower, "lava") || ContainsLowerAscii(lower, "magma"))
    {
        return QR_SURFACE_STAIN_LAVA;
    }
    return QR_SURFACE_STAIN_NONE;
}

inline float StainEffectiveWetness(const StainRecord &record, double nowSec)
{
    const double age = std::max(0.0, nowSec - record.stampTimeSec);
    return std::clamp(record.info.wetness - static_cast<float>(age) * kStainWetDecayRate, 0.0f, 1.0f);
}

inline float StainEffectiveHeat(const StainRecord &record, double nowSec)
{
    const double age = std::max(0.0, nowSec - record.stampTimeSec);
    return std::clamp(record.info.heat - static_cast<float>(age) * kStainHeatDecayRate, 0.0f, 1.0f);
}

inline void WriteU32LE(std::vector<uint8_t> &out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24u) & 0xFFu));
}

inline void WriteF32LE(std::vector<uint8_t> &out, float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    WriteU32LE(out, bits);
}

inline uint32_t ReadU32LE(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) |
           (static_cast<uint32_t>(data[1]) << 8u) |
           (static_cast<uint32_t>(data[2]) << 16u) |
           (static_cast<uint32_t>(data[3]) << 24u);
}

inline float ReadF32LE(const uint8_t *data)
{
    const uint32_t bits = ReadU32LE(data);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline void WriteStainFloat3(std::vector<uint8_t> &out, const QrFloat3D &v)
{
    WriteF32LE(out, v.data[0]);
    WriteF32LE(out, v.data[1]);
    WriteF32LE(out, v.data[2]);
}

inline bool ReadStainFloat3(const uint8_t *data, QrFloat3D &out)
{
    out.data[0] = ReadF32LE(data + 0u);
    out.data[1] = ReadF32LE(data + 4u);
    out.data[2] = ReadF32LE(data + 8u);
    return std::isfinite(out.data[0]) && std::isfinite(out.data[1]) && std::isfinite(out.data[2]);
}

// Serializes the host stain journal as the saved tile-map state. Wetness and
// heat are baked to their current decayed values so reloading the save resumes
// from the same visual state instead of making old blood fresh again.
inline bool SerializeStainJournal(const std::vector<StainRecord> &records, double nowSec,
                                  std::vector<uint8_t> &out)
{
    out.clear();
    const uint32_t count = static_cast<uint32_t>(
        std::min<size_t>(records.size(), kMaxStainJournalRecords));
    const size_t first = records.size() - count;
    out.reserve(kStainJournalHeaderBytes + static_cast<size_t>(count) * kStainRecordBytes);
    out.push_back('Q');
    out.push_back('R');
    out.push_back('S');
    out.push_back('T');
    WriteU32LE(out, kStainJournalVersion);
    WriteU32LE(out, count);
    for (size_t i = first; i < records.size(); ++i)
    {
        const StainRecord &rec = records[i];
        const QrSurfaceStainInfo &info = rec.info;
        WriteStainFloat3(out, info.position);
        WriteStainFloat3(out, info.normal);
        WriteStainFloat3(out, info.velocity);
        WriteF32LE(out, info.radius);
        WriteStainFloat3(out, info.color);
        WriteF32LE(out, info.opacity);
        WriteF32LE(out, StainEffectiveWetness(rec, nowSec));
        WriteF32LE(out, StainEffectiveHeat(rec, nowSec));
        WriteU32LE(out, static_cast<uint32_t>(info.kind));
        WriteU32LE(out, info.seed);
    }
    return out.size() == kStainJournalHeaderBytes + static_cast<size_t>(count) * kStainRecordBytes;
}

inline bool DeserializeStainJournal(const uint8_t *data, size_t size, double nowSec,
                                    std::vector<StainRecord> &out)
{
    out.clear();
    if (data == nullptr || size < kStainJournalHeaderBytes ||
        data[0] != 'Q' || data[1] != 'R' || data[2] != 'S' || data[3] != 'T')
    {
        return false;
    }
    if (ReadU32LE(data + 4u) != kStainJournalVersion)
    {
        return false;
    }
    const uint32_t count = ReadU32LE(data + 8u);
    const size_t required = kStainJournalHeaderBytes + static_cast<size_t>(count) * kStainRecordBytes;
    if (count > kMaxStainJournalRecords || required != size)
    {
        return false;
    }

    out.reserve(count);
    const uint8_t *p = data + kStainJournalHeaderBytes;
    for (uint32_t i = 0u; i < count; ++i, p += kStainRecordBytes)
    {
        StainRecord rec{};
        QrSurfaceStainInfo &info = rec.info;
        if (!ReadStainFloat3(p + 0u, info.position) ||
            !ReadStainFloat3(p + 12u, info.normal) ||
            !ReadStainFloat3(p + 24u, info.velocity))
        {
            out.clear();
            return false;
        }
        const float nlen = std::sqrt(info.normal.data[0] * info.normal.data[0] +
                                     info.normal.data[1] * info.normal.data[1] +
                                     info.normal.data[2] * info.normal.data[2]);
        if (!(nlen > 1e-5f) || !std::isfinite(nlen))
        {
            out.clear();
            return false;
        }
        info.normal.data[0] /= nlen;
        info.normal.data[1] /= nlen;
        info.normal.data[2] /= nlen;

        const float radius = ReadF32LE(p + 36u);
        if (!ReadStainFloat3(p + 40u, info.color))
        {
            out.clear();
            return false;
        }
        const float opacity = ReadF32LE(p + 52u);
        const float wetness = ReadF32LE(p + 56u);
        const float heat = ReadF32LE(p + 60u);
        const uint32_t kind = ReadU32LE(p + 64u);
        info.kind = static_cast<QrSurfaceStainKind>(kind);
        info.seed = ReadU32LE(p + 68u);
        if (!std::isfinite(radius) || radius <= 0.0f ||
            !std::isfinite(opacity) || !std::isfinite(wetness) || !std::isfinite(heat) ||
            kind > static_cast<uint32_t>(QR_SURFACE_STAIN_CUSTOM))
        {
            out.clear();
            return false;
        }
        info.radius = std::clamp(radius, 0.015f, 0.40f);
        info.opacity = std::clamp(opacity, 0.0f, 1.0f);
        info.wetness = std::clamp(wetness, 0.0f, 1.0f);
        info.heat = std::clamp(heat, 0.0f, 1.0f);
        info.color.data[0] = std::clamp(info.color.data[0], 0.0f, 1.0f);
        info.color.data[1] = std::clamp(info.color.data[1], 0.0f, 1.0f);
        info.color.data[2] = std::clamp(info.color.data[2], 0.0f, 1.0f);
        rec.stampTimeSec = nowSec;
        out.push_back(rec);
    }
    return true;
}

} // namespace qrayd3

#endif // __QRAY_STAINS_CORE_H__
