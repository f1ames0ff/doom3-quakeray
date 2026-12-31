#include "D3QrayParamRegistry.h"

#include <EditorSpatial.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{

std::string ToLowerAsciiLocal(std::string_view sv)
{
    std::string out(sv);
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string FormatFloatClean(float value)
{
    if (!std::isfinite(value))
    {
        return "0";
    }
    if (std::fabs(value) < 1e-6f)
    {
        value = 0.0f;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", static_cast<double>(value));
    return std::string(buf);
}

std::string FormatColor255(const float v[3])
{
    const long r = std::clamp(std::lround(v[0] * 255.0f), 0l, 255l);
    const long g = std::clamp(std::lround(v[1] * 255.0f), 0l, 255l);
    const long b = std::clamp(std::lround(v[2] * 255.0f), 0l, 255l);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%ld %ld %ld", r, g, b);
    return std::string(buf);
}

std::string FormatVec3Raw(const float v[3])
{
    return FormatFloatClean(v[0]) + " " + FormatFloatClean(v[1]) + " " +
           FormatFloatClean(v[2]);
}

bool ParseBoolToken(const char *text, bool &outVal)
{
    if (!text)
    {
        return false;
    }
    std::string s = ToLowerAsciiLocal(text);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
    {
        s.erase(s.begin());
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
    {
        s.pop_back();
    }
    if (s == "true" || s == "on" || s == "yes")
    {
        outVal = true;
        return true;
    }
    if (s == "false" || s == "off" || s == "no")
    {
        outVal = false;
        return true;
    }
    char *end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || !std::isfinite(v))
    {
        return false;
    }
    outVal = (v != 0.0);
    return true;
}

bool ParseFloatStrict(const char *text, float lo, float hi, float &outVal)
{
    if (!text || text[0] == '\0')
    {
        return false;
    }
    char *end = nullptr;
    const float v = std::strtof(text, &end);
    if (end == text || !std::isfinite(v))
    {
        return false;
    }
    outVal = (hi > lo) ? std::clamp(v, lo, hi) : v;
    return true;
}

bool ParseIntStrict(const char *text, int32_t lo, int32_t hi, int32_t &outVal)
{
    if (!text || text[0] == '\0')
    {
        return false;
    }
    char *end = nullptr;
    const double v = std::strtod(text, &end);
    if (end == text || !std::isfinite(v))
    {
        return false;
    }
    const long rounded = std::lround(v);
    outVal = static_cast<int32_t>((hi >= lo) ? std::clamp<long>(rounded, lo, hi) : rounded);
    return true;
}

bool ParseColorVec3(const char *text, float outRgb[3])
{
    if (!text)
    {
        return false;
    }
    float c[3]{};
    if (std::sscanf(text, "%f %f %f", &c[0], &c[1], &c[2]) != 3)
    {
        return false;
    }
    const float scale = (c[0] > 1.0f || c[1] > 1.0f || c[2] > 1.0f) ? (1.0f / 255.0f) : 1.0f;
    for (int i = 0; i < 3; ++i)
    {
        outRgb[i] = std::clamp(std::isfinite(c[i]) ? (c[i] * scale) : 0.0f, 0.0f, 1.0f);
    }
    return true;
}

bool ParseRawVec3(const char *text, float lo, float hi, float out[3])
{
    if (!text)
    {
        return false;
    }
    float v[3]{};
    if (std::sscanf(text, "%f %f %f", &v[0], &v[1], &v[2]) != 3)
    {
        return false;
    }
    for (int i = 0; i < 3; ++i)
    {
        const float fin = std::isfinite(v[i]) ? v[i] : 0.0f;
        out[i] = (hi > lo) ? std::clamp(fin, lo, hi) : fin;
    }
    return true;
}

template <bool EditorRenderSettings::*Field>
std::string FmtSettingsBool(const QrayRuntimeBridgeState &s)
{
    return (s.settings.*Field) ? "1" : "0";
}

template <bool EditorRenderSettings::*Field>
bool ParseSettingsBool(const char *text, QrayRuntimeBridgeState &s)
{
    bool v = false;
    if (!ParseBoolToken(text, v))
    {
        return false;
    }
    s.settings.*Field = v;
    return true;
}

template <int32_t EditorRenderSettings::*Field>
std::string FmtSettingsInt(const QrayRuntimeBridgeState &s)
{
    return std::to_string(s.settings.*Field);
}

template <int32_t EditorRenderSettings::*Field, int32_t Lo, int32_t Hi>
bool ParseSettingsInt(const char *text, QrayRuntimeBridgeState &s)
{
    int32_t v = 0;
    if (!ParseIntStrict(text, Lo, Hi, v))
    {
        return false;
    }
    s.settings.*Field = v;
    return true;
}

template <float EditorRenderSettings::*Field>
std::string FmtSettingsFloat(const QrayRuntimeBridgeState &s)
{
    return FormatFloatClean(s.settings.*Field);
}

template <float EditorRenderSettings::*Field, int32_t LoMill, int32_t HiMill>
bool ParseSettingsFloat(const char *text, QrayRuntimeBridgeState &s)
{
    float v = 0.0f;
    const float lo = static_cast<float>(LoMill) * 0.001f;
    const float hi = static_cast<float>(HiMill) * 0.001f;
    if (!ParseFloatStrict(text, lo, hi, v))
    {
        return false;
    }
    s.settings.*Field = v;
    return true;
}

template <float (EditorRenderSettings::*Field)[3]>
std::string FmtSettingsColor(const QrayRuntimeBridgeState &s)
{
    return FormatColor255(s.settings.*Field);
}

template <float (EditorRenderSettings::*Field)[3]>
bool ParseSettingsColor(const char *text, QrayRuntimeBridgeState &s)
{
    return ParseColorVec3(text, s.settings.*Field);
}

template <float (EditorRenderSettings::*Field)[3]>
std::string FmtSettingsVec3Raw(const QrayRuntimeBridgeState &s)
{
    return FormatVec3Raw(s.settings.*Field);
}

template <float (EditorRenderSettings::*Field)[3], int32_t LoMill, int32_t HiMill>
bool ParseSettingsVec3Raw(const char *text, QrayRuntimeBridgeState &s)
{
    const float lo = static_cast<float>(LoMill) * 0.001f;
    const float hi = static_cast<float>(HiMill) * 0.001f;
    return ParseRawVec3(text, lo, hi, s.settings.*Field);
}

// Special handlers for uint32_t shadowRays, sun fields, enums, and host extras:
std::string FmtShadowRays(const QrayRuntimeBridgeState &s)
{
    return std::to_string(s.settings.shadowRays);
}
bool ParseShadowRays(const char *text, QrayRuntimeBridgeState &s)
{
    int32_t v = 0;
    if (!ParseIntStrict(text, 0, 8, v))
    {
        return false;
    }
    s.settings.shadowRays = static_cast<uint32_t>(v);
    return true;
}

std::string FmtSkyType(const QrayRuntimeBridgeState &s)
{
    return std::to_string(s.settings.skyType);
}
bool ParseSkyType(const char *text, QrayRuntimeBridgeState &s)
{
    if (!text)
    {
        return false;
    }
    const std::string lower = ToLowerAsciiLocal(text);
    if (lower == "color" || lower == "solid")
    {
        s.settings.skyType = QR_SKY_TYPE_COLOR;
        return true;
    }
    if (lower == "cubemap")
    {
        s.settings.skyType = QR_SKY_TYPE_CUBEMAP;
        return true;
    }
    if (lower == "raster" || lower == "rasterized")
    {
        s.settings.skyType = QR_SKY_TYPE_RASTERIZED_GEOMETRY;
        return true;
    }
    if (lower == "procedural" || lower == "physical")
    {
        s.settings.skyType = QR_SKY_TYPE_PROCEDURAL;
        return true;
    }
    int32_t v = 0;
    if (!ParseIntStrict(text, 0, 3, v))
    {
        return false;
    }
    s.settings.skyType = v;
    return true;
}

std::string FmtPhysicalSky(const QrayRuntimeBridgeState &s)
{
    return (s.settings.skyType == QR_SKY_TYPE_PROCEDURAL) ? "1" : "0";
}
bool ParsePhysicalSky(const char *text, QrayRuntimeBridgeState &s)
{
    bool v = false;
    if (!ParseBoolToken(text, v))
    {
        return false;
    }
    if (v)
    {
        s.settings.skyType = QR_SKY_TYPE_PROCEDURAL;
    }
    else if (s.settings.skyType == QR_SKY_TYPE_PROCEDURAL)
    {
        s.settings.skyType = QR_SKY_TYPE_RASTERIZED_GEOMETRY;
    }
    return true;
}

std::string FmtTonemapType(const QrayRuntimeBridgeState &s)
{
    return std::to_string(s.settings.tonemapType);
}
bool ParseTonemapType(const char *text, QrayRuntimeBridgeState &s)
{
    if (!text)
    {
        return false;
    }
    const std::string lower = ToLowerAsciiLocal(text);
    static constexpr std::pair<const char *, int32_t> kNames[] = {
        { "off", QR_TONEMAP_MODE_OFF },
        { "none", QR_TONEMAP_MODE_OFF },
        { "q2rtx", QR_TONEMAP_MODE_Q2RTX },
        { "reinhard", QR_TONEMAP_MODE_REINHARD },
        { "aces", QR_TONEMAP_MODE_ACES },
        { "agx", QR_TONEMAP_MODE_AGX },
        { "sdr", QR_TONEMAP_MODE_SDR },
    };
    for (const auto &entry : kNames)
    {
        if (lower == entry.first)
        {
            s.settings.tonemapType = entry.second;
            return true;
        }
    }
    int32_t v = 0;
    if (!ParseIntStrict(text, 0, int32_t(QR_TONEMAP_MODE_MAX), v))
    {
        return false;
    }
    s.settings.tonemapType = v;
    return true;
}

std::string FmtPhysicalSun(const QrayRuntimeBridgeState &s)
{
    return s.sun.enabled ? "1" : "0";
}
bool ParsePhysicalSun(const char *text, QrayRuntimeBridgeState &s)
{
    return ParseBoolToken(text, s.sun.enabled);
}

std::string FmtSkySun(const QrayRuntimeBridgeState &s)
{
    return FormatFloatClean(s.sun.radiance / kEditorSkySunRadiance);
}
bool ParseSkySun(const char *text, QrayRuntimeBridgeState &s)
{
    float v = 0.0f;
    if (!ParseFloatStrict(text, 0.0f, 100.0f, v))
    {
        return false;
    }
    s.sun.radiance = v * kEditorSkySunRadiance;
    return true;
}

template <float EditorSunState::*Field>
std::string FmtSunFloat(const QrayRuntimeBridgeState &s)
{
    return FormatFloatClean(s.sun.*Field);
}
template <float EditorSunState::*Field, int32_t LoMill, int32_t HiMill>
bool ParseSunFloat(const char *text, QrayRuntimeBridgeState &s)
{
    float v = 0.0f;
    const float lo = static_cast<float>(LoMill) * 0.001f;
    const float hi = static_cast<float>(HiMill) * 0.001f;
    if (!ParseFloatStrict(text, lo, hi, v))
    {
        return false;
    }
    s.sun.*Field = v;
    return true;
}

template <bool QrayHostExtras::*Field>
std::string FmtHostBool(const QrayRuntimeBridgeState &s)
{
    return (s.host.*Field) ? "1" : "0";
}
template <bool QrayHostExtras::*Field>
bool ParseHostBool(const char *text, QrayRuntimeBridgeState &s)
{
    return ParseBoolToken(text, s.host.*Field);
}

template <int32_t QrayHostExtras::*Field>
std::string FmtHostInt(const QrayRuntimeBridgeState &s)
{
    return std::to_string(s.host.*Field);
}
template <int32_t QrayHostExtras::*Field, int32_t Lo, int32_t Hi>
bool ParseHostInt(const char *text, QrayRuntimeBridgeState &s)
{
    return ParseIntStrict(text, Lo, Hi, s.host.*Field);
}

template <float QrayHostExtras::*Field>
std::string FmtHostFloat(const QrayRuntimeBridgeState &s)
{
    return FormatFloatClean(s.host.*Field);
}
template <float QrayHostExtras::*Field, int32_t LoMill, int32_t HiMill>
bool ParseHostFloat(const char *text, QrayRuntimeBridgeState &s)
{
    const float lo = static_cast<float>(LoMill) * 0.001f;
    const float hi = static_cast<float>(HiMill) * 0.001f;
    return ParseFloatStrict(text, lo, hi, s.host.*Field);
}

std::string FmtAudioHrtf(const QrayRuntimeBridgeState &s)
{
    return s.host.audioHrtf;
}
bool ParseAudioHrtf(const char *text, QrayRuntimeBridgeState &s)
{
    if (!text)
    {
        return false;
    }
    s.host.audioHrtf = text;
    return true;
}

std::string FmtHostSmokeWind(const QrayRuntimeBridgeState &s)
{
    return FormatVec3Raw(s.host.smokeWindDir.data());
}
bool ParseHostSmokeWind(const char *text, QrayRuntimeBridgeState &s)
{
    float parsed[3]{};
    if (!ParseRawVec3(text, -1000.0f, 1000.0f, parsed))
    {
        return false;
    }
    const float lenSq = parsed[0] * parsed[0] + parsed[1] * parsed[1] + parsed[2] * parsed[2];
    if (!std::isfinite(lenSq) || lenSq <= 1e-8f)
    {
        return false;
    }
    s.host.smokeWindDir = { parsed[0], parsed[1], parsed[2] };
    return true;
}

} // namespace

uint32_t ParseQrayDebugDrawFlags(const char *text, bool &outValid)
{
    outValid = false;
    if (!text)
    {
        return 0u;
    }
    const std::string lower = ToLowerAsciiLocal(text);
    size_t begin = 0;
    while (begin < lower.size() && std::isspace(static_cast<unsigned char>(lower[begin])))
    {
        ++begin;
    }
    size_t end = lower.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(lower[end - 1u])))
    {
        --end;
    }
    if (begin == end)
    {
        return 0u;
    }
    const std::string expr = lower.substr(begin, end - begin);
    if (expr == "off" || expr == "none" || expr == "0")
    {
        outValid = true;
        return 0u;
    }

    uint32_t flags = 0u;
    size_t pos = 0u;
    while (pos < expr.size())
    {
        while (pos < expr.size() &&
               (std::isspace(static_cast<unsigned char>(expr[pos])) || expr[pos] == ',' ||
                expr[pos] == '+' || expr[pos] == '|'))
        {
            ++pos;
        }
        if (pos >= expr.size())
        {
            break;
        }
        size_t tokEnd = pos;
        while (tokEnd < expr.size() && !std::isspace(static_cast<unsigned char>(expr[tokEnd])) &&
               expr[tokEnd] != ',' && expr[tokEnd] != '+' && expr[tokEnd] != '|')
        {
            ++tokEnd;
        }
        const std::string_view tok(expr.data() + pos, tokEnd - pos);
        pos = tokEnd;

        if (tok.rfind("0x", 0) == 0 || tok.rfind("0X", 0) == 0)
        {
            const std::string tokenStr(tok);
            char *parseEnd = nullptr;
            const unsigned long long v = std::strtoull(tokenStr.c_str(), &parseEnd, 16);
            if (parseEnd == tokenStr.c_str() || parseEnd != tokenStr.c_str() + tokenStr.size())
            {
                return 0u;
            }
            flags |= static_cast<uint32_t>(v);
            continue;
        }
        if (tok == "off" || tok == "none")
        {
            continue;
        }
        if (tok == "direct" || tok == "diffuse_direct" || tok == "only_direct" ||
            tok == "only_diffuse_direct")
        {
            flags |= QR_DEBUG_DRAW_ONLY_DIFFUSE_DIRECT_BIT;
        }
        else if (tok == "indirect" || tok == "diffuse_indirect" || tok == "only_indirect" ||
                 tok == "only_diffuse_indirect")
        {
            flags |= QR_DEBUG_DRAW_ONLY_DIFFUSE_INDIRECT_BIT;
        }
        else if (tok == "specular" || tok == "only_specular")
        {
            flags |= QR_DEBUG_DRAW_ONLY_SPECULAR_BIT;
        }
        else if (tok == "unfiltered_direct" || tok == "unfiltered_diffuse_direct")
        {
            flags |= QR_DEBUG_DRAW_UNFILTERED_DIFFUSE_DIRECT_BIT;
        }
        else if (tok == "unfiltered_indirect" || tok == "unfiltered_diffuse_indirect")
        {
            flags |= QR_DEBUG_DRAW_UNFILTERED_DIFFUSE_INDIRECT_BIT;
        }
        else if (tok == "unfiltered_specular")
        {
            flags |= QR_DEBUG_DRAW_UNFILTERED_SPECULAR_BIT;
        }
        else if (tok == "albedo_white" || tok == "white_albedo")
        {
            flags |= QR_DEBUG_DRAW_ALBEDO_WHITE_BIT;
        }
        else if (tok == "motion_vectors" || tok == "motion")
        {
            flags |= QR_DEBUG_DRAW_MOTION_VECTORS_BIT;
        }
        else if (tok == "gradients")
        {
            flags |= QR_DEBUG_DRAW_GRADIENTS_BIT;
        }
        else if (tok == "q2rtx_core" || tok == "core")
        {
            flags |= QR_DEBUG_DRAW_Q2RTX_CORE_BIT;
        }
        else if (tok == "god_rays" || tok == "godrays")
        {
            flags |= QR_DEBUG_DRAW_GOD_RAYS_BIT;
        }
        else if (tok == "stats" || tok == "ray_stats")
        {
            flags |= QR_DEBUG_DRAW_STATS_BIT;
        }
        else if (tok == "luma")
        {
            flags |= QR_DEBUG_DRAW_LUMA_BIT;
        }
        else if (tok == "pass_stats")
        {
            flags |= QR_DEBUG_DRAW_PASS_STATS_BIT;
        }
        else if (tok == "spec_history_len" || tok == "spec_history" ||
                 tok == "specular_history_len")
        {
            flags |= QR_DEBUG_DRAW_SPEC_HISTORY_LEN_BIT;
        }
        else if (tok == "spec_gradient" || tok == "specular_gradient")
        {
            flags |= QR_DEBUG_DRAW_SPEC_GRADIENT_BIT;
        }
        else
        {
            bool allDigits = true;
            for (char ch : tok)
            {
                if (!std::isdigit(static_cast<unsigned char>(ch)))
                {
                    allDigits = false;
                    break;
                }
            }
            if (!allDigits)
            {
                return 0u;
            }
            char *parseEnd = nullptr;
            const unsigned long long v = std::strtoull(std::string(tok).c_str(), &parseEnd, 10);
            flags |= static_cast<uint32_t>(v);
        }
    }
    outValid = true;
    return flags;
}

std::string FormatQrayDebugDrawFlags(uint32_t flags)
{
    if (flags == 0u)
    {
        return "off";
    }
    struct FlagName
    {
        uint32_t bit;
        const char *name;
    };
    static constexpr FlagName kFlags[] = {
        { QR_DEBUG_DRAW_ONLY_DIFFUSE_DIRECT_BIT, "direct" },
        { QR_DEBUG_DRAW_ONLY_DIFFUSE_INDIRECT_BIT, "indirect" },
        { QR_DEBUG_DRAW_ONLY_SPECULAR_BIT, "specular" },
        { QR_DEBUG_DRAW_UNFILTERED_DIFFUSE_DIRECT_BIT, "unfiltered_direct" },
        { QR_DEBUG_DRAW_UNFILTERED_DIFFUSE_INDIRECT_BIT, "unfiltered_indirect" },
        { QR_DEBUG_DRAW_UNFILTERED_SPECULAR_BIT, "unfiltered_specular" },
        { QR_DEBUG_DRAW_ALBEDO_WHITE_BIT, "albedo_white" },
        { QR_DEBUG_DRAW_MOTION_VECTORS_BIT, "motion_vectors" },
        { QR_DEBUG_DRAW_GRADIENTS_BIT, "gradients" },
        { QR_DEBUG_DRAW_Q2RTX_CORE_BIT, "q2rtx_core" },
        { QR_DEBUG_DRAW_GOD_RAYS_BIT, "god_rays" },
        { QR_DEBUG_DRAW_STATS_BIT, "stats" },
        { QR_DEBUG_DRAW_LUMA_BIT, "luma" },
        { QR_DEBUG_DRAW_PASS_STATS_BIT, "pass_stats" },
        { QR_DEBUG_DRAW_SPEC_HISTORY_LEN_BIT, "spec_history_len" },
        { QR_DEBUG_DRAW_SPEC_GRADIENT_BIT, "spec_gradient" },
    };
    std::string out;
    uint32_t remaining = flags;
    for (const FlagName &f : kFlags)
    {
        if ((remaining & f.bit) != 0u)
        {
            if (!out.empty())
            {
                out.push_back('+');
            }
            out += f.name;
            remaining &= ~f.bit;
        }
    }
    if (remaining != 0u)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%x", static_cast<unsigned>(remaining));
        if (!out.empty())
        {
            out.push_back('+');
        }
        out += buf;
    }
    return out;
}

namespace {

std::string FmtDebugDrawFlags(const QrayRuntimeBridgeState &s)
{
    return FormatQrayDebugDrawFlags(s.host.debugDrawFlags);
}
bool ParseDebugDrawFlags(const char *text, QrayRuntimeBridgeState &s)
{
    bool valid = false;
    const uint32_t flags = ParseQrayDebugDrawFlags(text, valid);
    if (!valid)
    {
        return false;
    }
    s.host.debugDrawFlags = flags;
    return true;
}

#define QRAY_BOOL(cvar, edKey, grp, field, dtal, stRebuild, desc) \
    { cvar, edKey, QrayParamGroup::grp, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", desc, dtal, stRebuild, &FmtSettingsBool<&EditorRenderSettings::field>, &ParseSettingsBool<&EditorRenderSettings::field> }

#define QRAY_INT(cvar, edKey, grp, field, lo, hi, labels, dtal, stRebuild, desc) \
    { cvar, edKey, QrayParamGroup::grp, QrayParamType::Int, float(lo), float(hi), labels, desc, dtal, stRebuild, &FmtSettingsInt<&EditorRenderSettings::field>, &ParseSettingsInt<&EditorRenderSettings::field, lo, hi> }

#define QRAY_FLOAT(cvar, edKey, grp, field, lo, hi, dtal, stRebuild, desc) \
    { cvar, edKey, QrayParamGroup::grp, QrayParamType::Float, float(lo), float(hi), nullptr, desc, dtal, stRebuild, &FmtSettingsFloat<&EditorRenderSettings::field>, &ParseSettingsFloat<&EditorRenderSettings::field, int32_t((lo) * 1000.0), int32_t((hi) * 1000.0)> }

#define QRAY_COLOR(cvar, edKey, grp, field, desc) \
    { cvar, edKey, QrayParamGroup::grp, QrayParamType::Vec3Color, 0.0f, 255.0f, nullptr, desc, false, false, &FmtSettingsColor<&EditorRenderSettings::field>, &ParseSettingsColor<&EditorRenderSettings::field> }

#define QRAY_VEC3(cvar, edKey, grp, field, lo, hi, desc) \
    { cvar, edKey, QrayParamGroup::grp, QrayParamType::Vec3Raw, float(lo), float(hi), nullptr, desc, false, false, &FmtSettingsVec3Raw<&EditorRenderSettings::field>, &ParseSettingsVec3Raw<&EditorRenderSettings::field, int32_t((lo) * 1000.0), int32_t((hi) * 1000.0)> }

std::vector<QrayParamDesc> BuildParamRegistry()
{
    return {
        // 1. Lighting
        QRAY_FLOAT("qray_truelight", "rt_truelight", Lighting, truelight, 0.0, 2.0, true, true, "Emissive/DTAL lighting mode (0=map lights, 1=truelight, 2=truelight+shadows)"),
        QRAY_BOOL("qray_level_lights", "rt_level_lights", Lighting, levelLights, true, false, "Enable area light extraction from static world level surfaces"),
        QRAY_BOOL("qray_model_lights", "rt_model_lights", Lighting, modelLights, true, false, "Enable area light extraction from dynamic entities & models"),
        QRAY_FLOAT("qray_brightness", "rt_brightness", Lighting, brightness, 0.0, 10.0, false, false, "Global lighting & sky brightness multiplier"),
        QRAY_FLOAT("qray_globallight_mult", "rt_globallight_mult", Lighting, globalLightMult, 0.0, 100.0, false, false, "Global light intensity multiplier (default 10 = 1.0x editor scale)"),
        QRAY_BOOL("qray_light_grid", "rt_light_grid", Lighting, lightGrid, false, false, "Enable idTech 8 LightGrid spatial direct-light acceleration"),
        QRAY_FLOAT("qray_restir", "rt_restir", Lighting, restir, 0.0, 1.0, false, false, "Enable ReSTIR direct-illumination reservoir resampling"),
        QRAY_BOOL("qray_restir_adaptive", "rt_restir_adaptive", Lighting, restirAdaptive, false, false, "Enable adaptive candidate count scaling for Direct ReSTIR"),
        QRAY_FLOAT("qray_restir_candidates", "rt_restir_candidates", Lighting, restirCandidates, 1.0, 64.0, false, false, "Direct ReSTIR initial candidate sample budget (1..64)"),
        QRAY_FLOAT("qray_nee_samples", "rt_nee_samples", Lighting, neeSamples, 1.0, 4.0, false, false, "Direct Next-Event Estimation sample multiplier"),
        QRAY_BOOL("qray_emissive_nee", "rt_emissive_nee", Lighting, emissiveNee, true, true, "Treat un-authored emissive surface texels as NEE area sources"),
        { "qray_shadowrays", "rt_shadowrays", QrayParamGroup::Lighting, QrayParamType::Int, 0.0f, 8.0f, nullptr, "Bounce shadow ray budget per pixel (0..8)", false, false, &FmtShadowRays, &ParseShadowRays },
        QRAY_FLOAT("qray_sensit_dir", "rt_sensit_dir", Lighting, sensitivityDirect, 0.0, 1.0, false, false, "SVGF/temporal gradient sensitivity for direct diffuse lighting"),
        QRAY_FLOAT("qray_sensit_indir", "rt_sensit_indir", Lighting, sensitivityIndirect, 0.0, 1.0, false, false, "Temporal gradient sensitivity for indirect GI"),
        QRAY_FLOAT("qray_sensit_spec", "rt_sensit_spec", Lighting, sensitivitySpecular, 0.0, 1.0, false, false, "Temporal gradient sensitivity for specular reflections"),
        QRAY_FLOAT("qray_gradient_cell_meters", nullptr, Lighting, gradientCellMeters, 0.1, 32.0, false, false, "Temporal shading gradient cell size in meters"),
        QRAY_FLOAT("qray_antifirefly", "rt_antifirefly", Lighting, antifirefly, 0.0, 1.0, false, false, "Enable anti-firefly luminance outlier clamping"),
        QRAY_INT("qray_q2_depthgrad", "rt_q2_depthgrad", Lighting, q2DepthGrad, 0, 2, "0=off,1=on", false, false, "Depth-aware gradient estimation mode"),
        QRAY_BOOL("qray_reflrefr_earlyout", "rt_reflrefr_earlyout", Lighting, reflRefrEarlyOut, false, false, "Enable early-out optimization in reflection/refraction trace"),
        { "qray_light_scale", nullptr, QrayParamGroup::Lighting, QrayParamType::Float, 0.0f, 100.0f, nullptr, "Live Doom 3 dynamic/map light intensity scale (mirrors r_qrayLightScale)", false, false, &FmtHostFloat<&QrayHostExtras::lightScale>, &ParseHostFloat<&QrayHostExtras::lightScale, 0, 100000> },
        { "qray_use_map_lights", nullptr, QrayParamGroup::Lighting, QrayParamType::Int, -1.0f, 1.0f, "-1=auto,0=off,1=on", "Doom 3 .map entity lights (-1=auto suppress when YAML replaces lights, 0=off, 1=on)", false, false, &FmtHostInt<&QrayHostExtras::useMapLights>, &ParseHostInt<&QrayHostExtras::useMapLights, -1, 1> },

        // 2. GI & Denoiser
        QRAY_FLOAT("qray_denoiser", "rt_denoiser", Gi, denoiser, 0.0, 1.0, false, false, "Enable spatial/temporal path-traced denoiser"),
        QRAY_FLOAT("qray_gi_level", "rt_gi_level", Gi, giLevel, 0.0, 2.0, false, false, "Global illumination bounce level (0=off, 0.5=half-res, 1=1-bounce, 2=2-bounce)"),
        { "qray_second_bounce", nullptr, QrayParamGroup::Gi, QrayParamType::Int, -1.0f, 1.0f, "-1=auto,0=off,1=on", "Override second indirect bounce independently (at gi_level=2; -1=auto from gi_level>=1.5)", false, false, &FmtHostInt<&QrayHostExtras::secondBounceOverride>, &ParseHostInt<&QrayHostExtras::secondBounceOverride, -1, 1> },
        QRAY_BOOL("qray_restir_gi", "rt_restir_gi", Gi, restirGi, false, false, "Enable ReSTIR GI spatiotemporal indirect resampling"),
        QRAY_BOOL("qray_light_volume", "rt_light_volume", Gi, lightVolume, false, false, "Enable idTech 8 LightVolume irradiance cache"),
        QRAY_FLOAT("qray_light_volume_weight", "rt_light_volume_weight", Gi, lightVolumeWeight, 0.0, 1.0, false, false, "Blend weight of LightVolume indirect lighting contribution"),
        QRAY_INT("qray_light_volume_rays", "rt_light_volume_rays", Gi, lightVolumeRays, 16, 64, nullptr, false, false, "Rays per probe during LightVolume warmup (16..64)"),
        QRAY_BOOL("qray_radiance_cache", "rt_radiance_cache", Gi, radianceCache, false, false, "Enable multi-bounce World Radiance Cache (WRC)"),
        QRAY_BOOL("qray_radiance_cache_split", "rt_radiance_cache_split", Gi, radianceCacheSplit, false, false, "Split near/far hash grid LOD in World Radiance Cache"),
        QRAY_FLOAT("qray_radiance_cache_cell_size", "rt_radiance_cache_cell_size", Gi, radianceCacheCellSize, 1.0, 256.0, false, false, "WRC near cell size in game units"),
        QRAY_FLOAT("qray_radiance_cache_lod_distance", "rt_radiance_cache_lod_distance", Gi, radianceCacheLodDistance, 32.0, 8192.0, false, false, "WRC LOD transition distance in game units"),
        QRAY_FLOAT("qray_radiance_cache_age", "rt_radiance_cache_age", Gi, radianceCacheAge, 0.0, 600.0, false, false, "WRC stale entry eviction frame age"),
        QRAY_BOOL("qray_final_gather", "rt_final_gather", Gi, finalGather, false, false, "Enable screen-space/checkerboard Final Gather for indirect GI"),
        QRAY_INT("qray_final_gather_quality", "rt_final_gather_quality", Gi, finalGatherQuality, 0, 1, "0=half-res,1=quarter-res", false, false, "Final Gather resolution tier (0=1/2 res, 1=1/4 res)"),
        QRAY_BOOL("qray_ssdo", "rt_ssdo", Gi, ssdo, false, false, "Enable Screen-Space Directional Occlusion"),
        QRAY_FLOAT("qray_ssdo_strength", "rt_ssdo_strength", Gi, ssdoStrength, 0.0, 2.0, false, false, "SSDO contact darkening strength"),
        QRAY_FLOAT("qray_ssdo_radius", "rt_ssdo_radius", Gi, ssdoRadius, 2.0, 160.0, false, false, "SSDO sample radius in game units"),
        QRAY_BOOL("qray_transparency_froxel", "rt_transparency_froxel", Gi, transparencyFroxel, false, false, "Enable froxel-accelerated translucent/fog volumetric lighting"),
        QRAY_INT("qray_transparency_froxel_quality", "rt_transparency_froxel_quality", Gi, transparencyFroxelQuality, 0, 2, "0=low,1=medium,2=high", false, false, "Transparency froxel grid quality (0..2)"),
        QRAY_FLOAT("qray_transparency_froxel_blend", "rt_transparency_froxel_blend", Gi, transparencyFroxelBlend, 0.0, 1.0, false, false, "Temporal blend factor for transparency froxels"),
        QRAY_BOOL("qray_async_compute", "rt_async_compute", Gi, asyncCompute, false, false, "Run LightGrid/WRC/FinalGather compute passes on async compute queue"),

        // 3. DTAL Area Lights
        QRAY_BOOL("qray_dtal_proxy", "rt_dtal_proxy", Dtal, dtalProxy, true, false, "Enable merged proxy emitter lights for small/distant DTAL fixtures"),
        QRAY_FLOAT("qray_dtal_clearance", "rt_dtal_clearance", Dtal, dtalClearance, 0.0, 32.0, true, false, "DTAL emitter surface normal clearance offset in units"),
        QRAY_INT("qray_dtal_maxpolys", "rt_dtal_maxpolys", Dtal, dtalMaxPolys, 1, 2048, nullptr, true, false, "Max polygons per static DTAL surface batch"),
        QRAY_FLOAT("qray_dtal_minarea", "rt_dtal_minarea", Dtal, dtalMinArea, 0.0, 100000.0, true, false, "Minimum polygon area for individual static DTAL emission"),
        QRAY_FLOAT("qray_dtal_proxy_minarea", "rt_dtal_proxy_minarea", Dtal, dtalProxyMinArea, 0.0, 100000.0, true, false, "Minimum cluster area to spawn a static DTAL proxy light"),
        QRAY_FLOAT("qray_dtal_proxy_model_minarea", "rt_dtal_proxy_model_minarea", Dtal, dtalProxyModelMinArea, 0.0, 100000.0, true, false, "Minimum model area to spawn a DTAL proxy light"),
        QRAY_INT("qray_dtal_groups", "rt_dtal_groups", Dtal, dtalGroups, 0, 2, "0=off,1=spatial,2=material", true, false, "Enable spatial DTAL triangle/emitter clustering (0=off, 1=on)"),
        QRAY_FLOAT("qray_dtal_spacing", "rt_dtal_spacing", Dtal, dtalSpacing, 1.0, 4096.0, true, false, "DTAL spatial grouping cluster spacing in units"),
        QRAY_INT("qray_dtal_maxgroups", "rt_dtal_maxgroups", Dtal, dtalMaxGroups, 1, 65536, nullptr, true, false, "Maximum static DTAL groups per level"),
        QRAY_INT("qray_level_light_maxpolys", "rt_level_light_maxpolys", Dtal, levelLightMaxPolys, 1, 256, nullptr, true, false, "Max area polygons emitted by a single level surface"),
        QRAY_INT("qray_dtal_debug", "rt_dtal_debug", Dtal, dtalDebug, 0, 4, "0=off,1..4=debug", true, false, "DTAL area light debug visualization mode"),
        QRAY_FLOAT("qray_dtal_model_minarea", "rt_dtal_model_minarea", Dtal, dtalModelMinArea, 0.0, 100000.0, true, false, "Minimum polygon area for dynamic model DTAL lights"),
        QRAY_INT("qray_dtal_model_maxpolys", "rt_dtal_model_maxpolys", Dtal, dtalModelMaxPolys, 1, 512, nullptr, true, false, "Max polygons per dynamic model DTAL mesh"),
        QRAY_INT("qray_dtal_model_budget", "rt_dtal_model_budget", Dtal, dtalModelBudget, 0, 8192, nullptr, true, false, "Per-frame dynamic DTAL polygon budget"),

        // 4. Sky, Sun, Clouds & Space
        { "qray_sky_type", nullptr, QrayParamGroup::Sky, QrayParamType::Enum, 0.0f, 3.0f, "0=color,1=cubemap,2=rasterized,3=procedural", "Sky rendering mode (0=color, 1=cubemap, 2=rasterized, 3=procedural)", false, false, &FmtSkyType, &ParseSkyType },
        { "qray_physical_sky", "rt_physical_sky", QrayParamGroup::Sky, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Enable physically-based Nishita/atmosphere procedural sky", false, false, &FmtPhysicalSky, &ParsePhysicalSky },
        QRAY_FLOAT("qray_sky", "rt_sky", Sky, skyScale, 0.0, 10.0, false, false, "Overall sky emission multiplier"),
        QRAY_FLOAT("qray_sky_brightness", "rt_sky_brightness", Sky, skyBrightness, 0.0, 20.0, false, false, "Visible sky radiance scale"),
        QRAY_COLOR("qray_sky_color", "rt_sky_color", Sky, skyColor, "Base sky tint RGB (0..255 or 0..1)"),
        QRAY_INT("qray_sky_ambient_lod", "rt_sky_ambient_lod", Sky, skyAmbientLod, 0, 8, nullptr, false, false, "Sky environment mip LOD sampled for distant ambient"),
        QRAY_FLOAT("qray_sky_light_mult", "rt_sky_light_mult", Sky, skyLightMultiplier, 0.0, 20.0, false, false, "Indirect sky illumination multiplier"),
        QRAY_BOOL("qray_sky_nee", "rt_sky_nee", Sky, skyNee, false, false, "Enable Next-Event Estimation sky importance sampling"),
        { "qray_physical_sun", "rt_physical_sun", QrayParamGroup::Sky, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Enable directional sun light source", false, false, &FmtPhysicalSun, &ParsePhysicalSun },
        { "qray_sky_sun", "rt_sky_sun", QrayParamGroup::Sky, QrayParamType::Float, 0.0f, 100.0f, nullptr, "Directional sun light intensity multiplier", false, false, &FmtSkySun, &ParseSkySun },
        { "qray_sky_sun_pitch", "rt_sky_sun_pitch", QrayParamGroup::Sky, QrayParamType::Float, -180.0f, 180.0f, nullptr, "Sun pitch angle in degrees (when time-of-day disabled)", false, false, &FmtSunFloat<&EditorSunState::pitch>, &ParseSunFloat<&EditorSunState::pitch, -180000, 180000> },
        { "qray_sky_sun_yaw", "rt_sky_sun_yaw", QrayParamGroup::Sky, QrayParamType::Float, -360.0f, 360.0f, nullptr, "Sun azimuth yaw angle in degrees", false, false, &FmtSunFloat<&EditorSunState::yaw>, &ParseSunFloat<&EditorSunState::yaw, -360000, 360000> },
        QRAY_FLOAT("qray_sky_sun_disc", "rt_sky_sun_disc", Sky, sunDiscScale, 0.0, 50.0, false, false, "Visible solar disc brightness scale"),
        QRAY_COLOR("qray_sky_sun_color", "rt_sky_sun_color", Sky, sunColor, "Sun tint RGB (0..255 or 0..1)"),
        QRAY_FLOAT("qray_sky_sun_size", "rt_sky_sun_size", Sky, sunDiscSize, 0.0, 10.0, false, false, "Visible solar disc angular size multiplier"),
        { "qray_sky_sun_angular_diameter", nullptr, QrayParamGroup::Sky, QrayParamType::Float, 0.001f, 5.0f, nullptr, "Directional sun soft-shadow angular diameter", false, false, &FmtSunFloat<&EditorSunState::angularDiameter>, &ParseSunFloat<&EditorSunState::angularDiameter, 1, 5000> },
        QRAY_FLOAT("qray_sky_sun_bounce_range", "rt_sky_sun_bounce_range", Sky, sunBounceRange, 0.0, 20000.0, false, false, "Max indirect sun-bounce trace range in units"),
        QRAY_FLOAT("qray_sky_sun_bounce_scale", "rt_sky_sun_bounce_scale", Sky, sunBounceScale, 0.0, 10.0, false, false, "Indirect sun-bounce contribution multiplier"),
        QRAY_BOOL("qray_sky_time_enable", "rt_sky_time_enable", Sky, timeOfDayEnable, false, false, "Drive sun/moon arc from time of day"),
        QRAY_FLOAT("qray_sky_time", "rt_sky_time", Sky, timeOfDay, 0.0, 24.0, false, false, "Solar time of day in hours (0..24)"),
        QRAY_FLOAT("qray_sky_time_speed", "rt_sky_time_speed", Sky, timeOfDaySpeed, 0.0, 60.0, false, false, "Time-of-day speed (hours per real minute)"),
        QRAY_FLOAT("qray_sky_latitude", "rt_sky_latitude", Sky, skyLatitude, -80.0, 80.0, false, false, "Observer latitude in degrees (-80..80)"),
        QRAY_FLOAT("qray_sky_azimuth", "rt_sky_azimuth", Sky, skyAzimuth, -180.0, 180.0, false, false, "Celestial compass rotation in degrees"),
        QRAY_FLOAT("qray_sky_atmosphere_density", "rt_sky_atmosphere_density", Sky, atmosphereDensity, 0.0, 4.0, false, false, "Rayleigh/atmospheric air density multiplier (0=vacuum)"),
        QRAY_FLOAT("qray_sky_mie", "rt_sky_mie", Sky, atmosphereMie, 0.0, 4.0, false, false, "Atmospheric Mie haze/aerosol density"),
        QRAY_FLOAT("qray_sky_ozone", "rt_sky_ozone", Sky, atmosphereOzone, 0.0, 4.0, false, false, "Upper-atmosphere ozone absorption multiplier"),
        QRAY_BOOL("qray_sky_stars_enable", "rt_sky_stars_enable", Sky, starsEnabled, false, false, "Render procedural night starfield"),
        QRAY_FLOAT("qray_sky_stars_density", "rt_sky_stars_density", Sky, starDensity, 0.0, 4.0, false, false, "Night starfield density"),
        QRAY_FLOAT("qray_sky_stars", "rt_sky_stars", Sky, starIntensity, 0.0, 5.0, false, false, "Night starfield brightness"),
        QRAY_FLOAT("qray_sky_moon", "rt_sky_moon", Sky, moonIntensity, 0.0, 4.0, false, false, "Procedural moon brightness multiplier"),
        QRAY_COLOR("qray_sky_moon_color", "rt_sky_moon_color", Sky, moonColor, "Moon tint RGB (0..255 or 0..1)"),
        QRAY_FLOAT("qray_sky_moon_size", "rt_sky_moon_size", Sky, moonSize, 0.0, 10.0, false, false, "Moon disc angular size multiplier"),
        QRAY_FLOAT("qray_sky_moon_phase", "rt_sky_moon_phase", Sky, moonPhase, -1.0, 1.0, false, false, "Lunar illumination phase (0..1, <0 auto)"),
        QRAY_BOOL("qray_sky_clouds", "rt_sky_clouds", Sky, clouds, false, false, "Enable volumetric cumulus clouds in procedural sky"),
        QRAY_COLOR("qray_sky_clouds_color", "rt_sky_clouds_color", Sky, cloudsColor, "Cloud albedo tint RGB (0..255 or 0..1)"),
        QRAY_FLOAT("qray_sky_clouds_alpha", "rt_sky_clouds_alpha", Sky, cloudsAlpha, 0.0, 1.0, false, false, "Volumetric cloud opacity"),
        QRAY_FLOAT("qray_sky_clouds_coverage", "rt_sky_clouds_coverage", Sky, cloudsCoverage, 0.0, 1.0, false, false, "Cumulus cloud sky coverage (0..1)"),
        QRAY_FLOAT("qray_sky_clouds_density", "rt_sky_clouds_density", Sky, cloudsDensity, 0.0, 10.0, false, false, "Cumulus cloud optical density (0..10)"),
        QRAY_FLOAT("qray_sky_clouds_speed", "rt_sky_clouds_speed", Sky, cloudsSpeed, 0.0, 20.0, false, false, "Cloud wind drift speed"),
        QRAY_INT("qray_sky_clouds_quality", "rt_sky_clouds_quality", Sky, cloudsQuality, 0, 3, "0=low,1=medium,2=high,3=ultra", false, false, "Volumetric cloud raymarch quality (0..3)"),
        QRAY_FLOAT("qray_sky_clouds_height", "rt_sky_clouds_height", Sky, cloudsHeight, 1000.0, 1000000.0, false, false, "Cloud base altitude in units"),
        QRAY_FLOAT("qray_sky_clouds_thickness", "rt_sky_clouds_thickness", Sky, cloudsThickness, 1000.0, 1000000.0, false, false, "Cloud layer vertical thickness in units"),
        QRAY_FLOAT("qray_sky_clouds_scale", "rt_sky_clouds_scale", Sky, cloudsScale, 0.25, 4.0, false, false, "Cloud horizontal noise scale (0.25..4.0)"),
        QRAY_FLOAT("qray_sky_clouds_detail", "rt_sky_clouds_detail", Sky, cloudsDetail, 0.0, 1.0, false, false, "Cloud billow FBM detail intensity (0..1)"),
        QRAY_FLOAT("qray_sky_clouds_type", "rt_sky_clouds_type", Sky, cloudsType, 0.0, 1.0, false, false, "Cloud silhouette morph (0=stratus, 1=cumulus)"),
        QRAY_FLOAT("qray_sky_clouds_silver_lining", "rt_sky_clouds_silver_lining", Sky, cloudsSilverLining, 0.0, 2.0, false, false, "Cloud forward-scattering silver lining intensity (0..2)"),
        QRAY_FLOAT("qray_sky_clouds_softness", "rt_sky_clouds_softness", Sky, cloudsSoftness, 0.0, 1.0, false, false, "Cloud edge softness (0..1)"),
        QRAY_BOOL("qray_sky_cirrus", "rt_sky_cirrus", Sky, cirrusEnabled, false, false, "Enable high-altitude cirrus cloud layer"),
        QRAY_FLOAT("qray_sky_cirrus_coverage", "rt_sky_cirrus_coverage", Sky, cirrusCoverage, 0.0, 0.99, false, false, "Cirrus layer sky coverage"),
        QRAY_FLOAT("qray_sky_cirrus_density", "rt_sky_cirrus_density", Sky, cirrusDensity, 0.0, 4.0, false, false, "Cirrus layer optical density"),
        QRAY_FLOAT("qray_sky_cirrus_height", "rt_sky_cirrus_height", Sky, cirrusHeight, 100.0, 2000000.0, false, false, "Cirrus layer altitude in units"),
        QRAY_FLOAT("qray_sky_cirrus_speed", "rt_sky_cirrus_speed", Sky, cirrusSpeed, 0.0, 8.0, false, false, "Cirrus wind speed"),
        QRAY_INT("qray_sky_cosmic_preset", "rt_sky_cosmic_preset", Sky, cosmicPreset, 0, 5, "0=Custom,1..5=Preset", false, false, "Cosmic sky preset (0=Custom, 1..5=Nebula/Galaxy presets)"),
        QRAY_INT("qray_sky_cosmic_style", "rt_sky_cosmic_style", Sky, cosmicStyle, 0, 4, "0..4", false, false, "Cosmic backdrop noise style when preset=0"),
        QRAY_FLOAT("qray_sky_cosmic_intensity", "rt_sky_cosmic_intensity", Sky, cosmicIntensity, 0.0, 4.0, false, false, "Cosmic nebula brightness"),
        QRAY_FLOAT("qray_sky_cosmic_seed", "rt_sky_cosmic_seed", Sky, cosmicSeed, 0.0, 100.0, false, false, "Cosmic backdrop & planet surface seed"),
        QRAY_FLOAT("qray_sky_cosmic_scale", "rt_sky_cosmic_scale", Sky, cosmicScale, 0.15, 4.0, false, false, "Cosmic nebula pattern scale"),
        QRAY_COLOR("qray_sky_cosmic_color1", "rt_sky_cosmic_color1", Sky, cosmicColor1, "Cosmic primary color RGB"),
        QRAY_COLOR("qray_sky_cosmic_color2", "rt_sky_cosmic_color2", Sky, cosmicColor2, "Cosmic secondary color RGB"),
        QRAY_FLOAT("qray_sky_space_factor", "rt_sky_space_factor", Sky, spaceFactor, 0.0, 1.0, false, false, "Blend factor toward deep-space backdrop"),
        QRAY_BOOL("qray_sky_planet", "rt_sky_planet", Sky, planetEnabled, false, false, "Render analytic 4K foreground planet in sky"),
        QRAY_INT("qray_sky_planet_type", "rt_sky_planet_type", Sky, planetType, 0, 2, "0=rocky,1=gas,2=volcanic", false, false, "Procedural sky planet surface class"),
        QRAY_FLOAT("qray_sky_planet_size", "rt_sky_planet_size", Sky, planetSize, 0.2, 3.0, false, false, "Procedural planet angular size"),
        QRAY_FLOAT("qray_sky_planet_pitch", "rt_sky_planet_pitch", Sky, planetPitch, -89.0, 89.0, false, false, "Procedural planet sky pitch degrees"),
        QRAY_FLOAT("qray_sky_planet_yaw", "rt_sky_planet_yaw", Sky, planetYaw, 0.0, 360.0, false, false, "Procedural planet sky yaw degrees"),
        QRAY_BOOL("qray_sky_planet_rings", "rt_sky_planet_rings", Sky, planetRings, false, false, "Enable planetary ring system"),
        QRAY_FLOAT("qray_sky_planet_ring_tilt", "rt_sky_planet_ring_tilt", Sky, planetRingTilt, 0.0, 85.0, false, false, "Planetary ring tilt angle degrees"),

        // 5. Volumetrics, Fog & Light Shafts
        QRAY_BOOL("qray_sky_godrays", "rt_sky_godrays", Volumetrics, godRays, false, false, "Enable sun/sky god rays scattering"),
        QRAY_FLOAT("qray_sky_godrays_intensity", "rt_sky_godrays_intensity", Volumetrics, godRaysIntensity, 0.0, 10.0, false, false, "Sun/sky god ray intensity"),
        QRAY_INT("qray_sky_godrays_quality", "rt_sky_godrays_quality", Volumetrics, godRaysQuality, 0, 4, "0=very_low,1=low,2=medium,3=high,4=ultra", false, false, "God rays step quality (0..4 -> sunStepScale)"),
        QRAY_FLOAT("qray_sky_godrays_sky_threshold", "rt_sky_godrays_sky_threshold", Volumetrics, godRaysSkyThreshold, 0.0, 1.0, false, false, "Sky luminance threshold for god rays"),
        QRAY_INT("qray_volume_type", "rt_volume_type", Volumetrics, volumeType, 0, 2, "0=off,1=simple,2=volumetric", false, false, "Volumetric air scattering mode (bypassed under coreQ2RTX=1u; only qray_volume_far is active)"),
        QRAY_FLOAT("qray_volume_scatter", "rt_volume_scatter", Volumetrics, volumeScatter, 0.0, 2.0, false, false, "Volumetric air scattering coefficient (bypassed under coreQ2RTX=1u)"),
        QRAY_FLOAT("qray_volume_ambient", "rt_volume_ambient", Volumetrics, volumeAmbient, 0.0, 20.0, false, false, "Volumetric ambient illumination multiplier (bypassed under coreQ2RTX=1u)"),
        QRAY_FLOAT("qray_volume_far", "rt_volume_far", Volumetrics, volumeFar, 10.0, 20000.0, false, false, "Volumetric frustum far plane distance in units (active via ResolveVolumetricCameraFar)"),
        QRAY_FLOAT("qray_volume_lintensity", "rt_volume_lintensity", Volumetrics, volumeLightIntensity, 0.0, 5000.0, false, false, "Volumetric sunlight scatter intensity (bypassed under coreQ2RTX=1u)"),
        QRAY_FLOAT("qray_volume_lassymetry", "rt_volume_lassymetry", Volumetrics, volumeAsymmetry, -1.0, 1.0, false, false, "Henyey-Greenstein phase asymmetry (-1..1; bypassed under coreQ2RTX=1u)"),
        QRAY_BOOL("qray_fog_enable", "rt_fog_enable", Volumetrics, fogEnabled, false, false, "Enable global exponential distance fog"),
        QRAY_COLOR("qray_fog_color", "rt_fog_color", Volumetrics, fogColor, "Global fog color RGB (0..255 or 0..1)"),
        QRAY_FLOAT("qray_fog_density", "rt_fog_density", Volumetrics, fogDensity, 0.0, 10.0, false, false, "Global distance fog density"),
        QRAY_FLOAT("qray_fog_sky_blend", "rt_fog_sky_blend", Volumetrics, fogSkyBlend, 0.0, 1.0, false, false, "Blend fog extinction into sky dome"),
        QRAY_BOOL("qray_light_shafts", "rt_light_shafts", Volumetrics, lightShafts, false, false, "Enable volumetric local light shafts"),
        QRAY_FLOAT("qray_light_shafts_intensity", "rt_light_shafts_intensity", Volumetrics, lightShaftsIntensity, 0.0, 10.0, false, false, "Volumetric light shafts brightness"),
        QRAY_INT("qray_light_shafts_resolution", "rt_light_shafts_resolution", Volumetrics, lightShaftsResolution, 0, 2, "0=quarter,1=half,2=full", false, false, "Light shafts internal trace resolution"),
        QRAY_FLOAT("qray_light_shafts_density", "rt_light_shafts_density", Volumetrics, lightShaftsDensity, 0.0, 1.0, false, false, "Light shafts media density (1/unit)"),
        QRAY_FLOAT("qray_light_shafts_albedo", "rt_light_shafts_albedo", Volumetrics, lightShaftsAlbedo, 0.0, 1.0, false, false, "Light shafts single-scattering albedo"),
        QRAY_FLOAT("qray_light_shafts_local_fog", "rt_light_shafts_local_fog", Volumetrics, lightShaftsLocalFogScale, 0.0, 16.0, false, false, "Per-volume local fog density multiplier for shafts"),
        QRAY_VEC3("qray_light_shafts_emissive", "rt_light_shafts_emissive", Volumetrics, lightShaftsEmissive, 0.0, 16.0, "Ambient emissive mist color RGB for light shafts"),
        QRAY_BOOL("qray_light_shafts_temporal", "rt_light_shafts_temporal", Volumetrics, lightShaftsTemporal, false, false, "Enable temporal reprojection on volumetric light shafts"),
        QRAY_BOOL("qray_light_shafts_sun", "rt_light_shafts_sun", Volumetrics, lightShaftsSun, false, false, "Include directional sun in light shafts pass"),
        QRAY_INT("qray_light_shafts_debug", "rt_light_shafts_debug", Volumetrics, lightShaftsDebug, 0, 5, "0=off,1..5=debug", false, false, "Light shafts diagnostic visualization mode"),
        QRAY_INT("qray_light_shafts_rays", "rt_light_shafts_rays", Volumetrics, lightShaftsRayBudget, 0, 1048576, nullptr, false, false, "Per-frame volumetric light shaft ray budget"),
        { "qray_smoke_wind", nullptr, QrayParamGroup::Volumetrics, QrayParamType::Vec3Raw, -1000.0f, 1000.0f, nullptr, "Volumetric smoke wind direction vector in host scene space (+Z up)", false, false, &FmtHostSmokeWind, &ParseHostSmokeWind },

        // 6. Tonemapping & HDR Display
        { "qray_tonemap", "rt_tonemap", QrayParamGroup::Tonemap, QrayParamType::Enum, 0.0f, float(QR_TONEMAP_MODE_MAX), "0=off,1=q2rtx,2=reinhard,3=aces,4=agx,5=sdr", "Tonemapper curve (0/off, 1/q2rtx, 2/reinhard, 3/aces, 4/agx, 5/sdr)", false, false, &FmtTonemapType, &ParseTonemapType },
        QRAY_BOOL("qray_auto_exposure", "rt_auto_exposure", Tonemap, autoExposure, false, false, "Enable histogram eye-adaptation auto exposure"),
        QRAY_FLOAT("qray_exposure_bias", "rt_exposure_bias", Tonemap, exposureBias, -8.0, 8.0, false, false, "Manual exposure compensation in EV stops (-8..8)"),
        QRAY_FLOAT("qray_tonemap_white", "rt_tonemap_white", Tonemap, tonemapWhite, 0.1, 100.0, false, false, "Tonemapper white point luminance"),
        QRAY_FLOAT("qray_tonemap_chroma", "rt_tonemap_chroma", Tonemap, tonemapChroma, 0.0, 1.0, false, false, "Highlight chroma preservation factor"),
        QRAY_FLOAT("qray_tonemap_desat", "rt_tonemap_desat", Tonemap, tonemapDesat, 0.0, 1.0, false, false, "Highlight desaturation roll-off"),
        QRAY_FLOAT("qray_tonemap_max_log", "rt_tonemap_max_log", Tonemap, tonemapMaxLog, -4.0, 16.0, false, false, "Histogram upper log2 luminance bound"),
        QRAY_FLOAT("qray_tonemap_min_log", "rt_tonemap_min_log", Tonemap, tonemapMinLog, -16.0, 0.0, false, false, "Histogram lower log2 luminance bound"),
        QRAY_FLOAT("qray_local_exposure", "rt_local_exposure", Tonemap, localExposure, 0.0, 1.0, false, false, "Local shadow/highlight tone mapping strength"),
        { "qray_min_luminance", nullptr, QrayParamGroup::Tonemap, QrayParamType::Float, -1.0f, 4.0f, nullptr, "Eye-adaptation min luminance floor (-1=default 0.08/0.25)", false, false, &FmtHostFloat<&QrayHostExtras::minLuminance>, &ParseHostFloat<&QrayHostExtras::minLuminance, -1000, 4000> },
        QRAY_INT("qray_hdr_mode", "rt_hdr_mode", Tonemap, hdrDisplayMode, 0, 3, "0=off,1=HDR10_PQ,2=scRGB,3=auto", false, false, "HDR swapchain output mode"),
        QRAY_FLOAT("qray_hdr_peak_nits", "rt_hdr_peak_nits", Tonemap, hdrPeakNits, 80.0, 10000.0, false, false, "Display peak brightness in nits for HDR output"),
        QRAY_FLOAT("qray_hdr_paper_white", "rt_hdr_paper_white", Tonemap, hdrPaperWhiteNits, 50.0, 1000.0, false, false, "HDR reference UI/diffuse paper white in nits"),

        // 7. Upscaling, FrameGen & Sharpening
        QRAY_FLOAT("qray_renderscale", "rt_renderscale", Upscale, renderScale, 25.0, 200.0, false, false, "Internal render resolution percentage when upscalers off (25..200)"),
        QRAY_INT("qray_upscale_fsr4", "rt_upscale_fsr4", Upscale, upscaleFsr4, 0, 6, "0=off,1=NativeAA,2=Quality,3=Balanced,4=Perf,5=UltraPerf,6=Custom", false, false, "AMD FSR 4 ML upscaler preset"),
        QRAY_INT("qray_upscale_fsr31", "rt_upscale_fsr31", Upscale, upscaleFsr31, 0, 6, "0=off,1=NativeAA,2=Quality,3=Balanced,4=Perf,5=UltraPerf,6=Custom", false, false, "AMD FSR 3.1 upscaler preset"),
        QRAY_INT("qray_upscale_dlss", "rt_upscale_dlss", Upscale, upscaleDlss, 0, 5, "0=off,1=Quality,2=Balanced,3=Perf,4=UltraPerf,5=Custom", false, false, "NVIDIA DLSS upscaler preset"),
        QRAY_INT("qray_framegen", "rt_framegen", Upscale, frameGenMode, 0, 2, "0=off,1=FSR4,2=FSR3", false, false, "Optical frame generation mode"),
        QRAY_BOOL("qray_framegen_async", "rt_framegen_async", Upscale, frameGenAsync, false, false, "Run frame generation on async compute"),
        QRAY_INT("qray_sharpen", "rt_sharpen", Upscale, sharpenMode, 0, 2, "0=off,1=CAS,2=RCAS", false, false, "Post-upscale sharpening filter"),
        QRAY_FLOAT("qray_sharpen_strength", "rt_sharpen_strength", Upscale, sharpenStrength, 0.0, 1.0, false, false, "Post-process sharpening intensity (0..1)"),

        // 8. Post Effects (Bloom, Lens, Motion Blur, Distortion, Water/Underwater, Color Grading)
        QRAY_BOOL("qray_bloom", "rt_bloom", PostFx, bloomEnabled, false, false, "Enable HDR screen-space bloom halos"),
        QRAY_FLOAT("qray_bloom_emis_mult", "rt_bloom_emis_mult", PostFx, bloomEmissionMultiplier, 0.0, 200.0, false, false, "Emissive contribution multiplier fed into bloom"),
        QRAY_FLOAT("qray_bloom_intensity", "rt_bloom_intensity", PostFx, bloomIntensity, 0.0, 1.5, false, false, "Post-effect bloom halo intensity"),
        QRAY_FLOAT("qray_bloom_threshold", "rt_bloom_threshold", PostFx, bloomThreshold, 0.0, 20.0, false, false, "HDR brightness threshold for bloom"),
        QRAY_FLOAT("qray_bloom_knee", "rt_bloom_knee", PostFx, bloomKnee, 0.0, 1.0, false, false, "Soft threshold knee transition for bloom"),
        QRAY_FLOAT("qray_bloom_scatter", "rt_bloom_scatter", PostFx, bloomScatter, 0.0, 1.0, false, false, "Mip pyramid scatter weight for bloom"),
        QRAY_FLOAT("qray_bloom_radius", "rt_bloom_radius", PostFx, bloomRadius, 0.005, 0.15, false, false, "Bloom filter radius"),
        QRAY_INT("qray_bloom_quality", "rt_bloom_quality", PostFx, bloomQuality, 0, 2, "0=low,1=medium,2=high", false, false, "Bloom quality preset"),
        QRAY_FLOAT("qray_vignette", "rt_vignette", PostFx, vignetteIntensity, 0.0, 1.0, false, false, "Screen edge vignette darkening intensity"),
        QRAY_FLOAT("qray_vignette_start", "rt_vignette_start", PostFx, vignetteStart, 0.0, 0.99, false, false, "Vignette inner falloff radius"),
        QRAY_FLOAT("qray_vignette_end", "rt_vignette_end", PostFx, vignetteEnd, 0.01, 2.0, false, false, "Vignette outer falloff radius"),
        QRAY_FLOAT("qray_vignette_roundness", "rt_vignette_roundness", PostFx, vignetteRoundness, 0.0, 1.0, false, false, "Vignette corner roundness"),
        QRAY_FLOAT("qray_filmgrain", "rt_filmgrain", PostFx, filmGrainIntensity, 0.0, 1.0, false, false, "Subtle cinema film grain intensity"),
        QRAY_FLOAT("qray_filmgrain_size", "rt_filmgrain_size", PostFx, filmGrainSize, 0.25, 8.0, false, false, "Film grain texel scale"),
        QRAY_FLOAT("qray_chromatic_aberration", "rt_chromatic_aberration", PostFx, chromaticAberration, 0.0, 4.0, false, false, "Edge lens chromatic aberration strength"),
        QRAY_BOOL("qray_distortion", "rt_distortion", PostFx, distortionEnabled, false, false, "Enable screen heat-haze / shockwave distortion"),
        QRAY_FLOAT("qray_distortion_heathaze", "rt_distortion_heathaze", PostFx, heatHazeScale, 0.0, 4.0, false, false, "Heat-haze distortion multiplier"),
        QRAY_FLOAT("qray_distortion_shockwave", "rt_distortion_shockwave", PostFx, shockwaveScale, 0.0, 4.0, false, false, "Shockwave distortion multiplier"),
        QRAY_FLOAT("qray_distortion_vortex", "rt_distortion_vortex", PostFx, vortexScale, 0.0, 4.0, false, false, "Vortex distortion multiplier"),
        QRAY_FLOAT("qray_distortion_chromatic", "rt_distortion_chromatic", PostFx, distortionChromatic, 0.0, 4.0, false, false, "RGB split dispersion inside distortions"),
        QRAY_FLOAT("qray_distortion_max_offset", "rt_distortion_max_offset", PostFx, distortionMaxOffset, 0.0, 64.0, false, false, "Max distortion UV displacement in pixels"),
        QRAY_INT("qray_distortion_quality", "rt_distortion_quality", PostFx, distortionQuality, 0, 2, "0=low,1=medium,2=high", false, false, "Screen distortion quality preset"),
        QRAY_BOOL("qray_motionblur", "rt_motionblur", PostFx, motionBlurEnabled, false, false, "Enable per-object velocity motion blur"),
        QRAY_FLOAT("qray_motionblur_intensity", "rt_motionblur_intensity", PostFx, motionBlurIntensity, 0.0, 2.0, false, false, "Motion blur streak length multiplier"),
        QRAY_FLOAT("qray_motionblur_camera_scale", "rt_motionblur_camera_scale", PostFx, motionBlurCameraScale, 0.0, 1.0, false, false, "Camera-turn motion blur scale"),
        QRAY_FLOAT("qray_motionblur_max_radius", "rt_motionblur_max_radius", PostFx, motionBlurMaxRadius, 1.0, 64.0, false, false, "Max motion blur radius in pixels"),
        QRAY_INT("qray_motionblur_samples", "rt_motionblur_samples", PostFx, motionBlurSamples, 4, 16, nullptr, false, false, "Motion blur tap count (4..16)"),
        QRAY_BOOL("qray_motionblur_weapon", "rt_motionblur_weapon", PostFx, motionBlurWeapon, false, false, "Apply motion blur to first-person weapon"),
        QRAY_BOOL("qray_waterdrops", "rt_waterdrops", PostFx, waterDropsEnabled, false, false, "Enable screen lens droplets after exiting liquid"),
        QRAY_FLOAT("qray_waterdrops_intensity", "rt_waterdrops_intensity", PostFx, waterDropsIntensity, 0.0, 2.0, false, false, "Lens water droplet refraction intensity"),
        QRAY_FLOAT("qray_waterdrops_duration", "rt_waterdrops_duration", PostFx, waterDropsDuration, 1.0, 12.0, false, false, "Lens droplet evaporation duration in seconds"),
        QRAY_FLOAT("qray_waterdrops_density", "rt_waterdrops_density", PostFx, waterDropsDensity, 0.25, 2.0, false, false, "Lens droplet coverage density"),
        QRAY_BOOL("qray_underwater", "rt_underwater", PostFx, underwaterEnabled, false, false, "Enable underwater murk, particles, and blur"),
        QRAY_FLOAT("qray_underwater_murk", "rt_underwater_murk", PostFx, underwaterMurkIntensity, 0.0, 2.0, false, false, "Underwater murk absorption tint strength"),
        QRAY_FLOAT("qray_underwater_murk_density", "rt_underwater_murk_density", PostFx, underwaterMurkDensity, 0.0, 3.0, false, false, "Underwater murk distance density"),
        QRAY_FLOAT("qray_underwater_blur", "rt_underwater_blur", PostFx, underwaterBlurStrength, 0.0, 2.0, false, false, "Underwater refraction blur strength"),
        QRAY_FLOAT("qray_underwater_particles", "rt_underwater_particles", PostFx, underwaterParticleIntensity, 0.0, 2.0, false, false, "Underwater suspended mote brightness"),
        QRAY_FLOAT("qray_underwater_particles_density", "rt_underwater_particles_density", PostFx, underwaterParticleDensity, 0.0, 2.0, false, false, "Underwater suspended mote density"),
        QRAY_BOOL("qray_color_grading", "rt_color_grading", PostFx, colorGradingEnabled, false, false, "Enable filmic color grading (Lift/Gamma/Gain/Temp)"),
        QRAY_FLOAT("qray_grade_temperature", "rt_grade_temperature", PostFx, gradeTemperature, -1.0, 1.0, false, false, "White-balance color temperature shift (-1..1)"),
        QRAY_FLOAT("qray_grade_tint", "rt_grade_tint", PostFx, gradeTint, -1.0, 1.0, false, false, "Green/magenta color tint shift (-1..1)"),
        QRAY_FLOAT("qray_grade_contrast", "rt_grade_contrast", PostFx, gradeContrast, 0.0, 3.0, false, false, "Filmic contrast slope (default 1.0)"),
        QRAY_FLOAT("qray_grade_contrast_pivot", "rt_grade_contrast_pivot", PostFx, gradeContrastPivot, 0.01, 1.0, false, false, "Contrast mid-grey pivot point"),
        QRAY_FLOAT("qray_grade_saturation", "rt_grade_saturation", PostFx, gradeSaturation, 0.0, 3.0, false, false, "Color saturation multiplier"),
        QRAY_FLOAT("qray_grade_vibrance", "rt_grade_vibrance", PostFx, gradeVibrance, -1.0, 2.0, false, false, "Selective low-chroma vibrance adjustment"),
        QRAY_VEC3("qray_grade_lift", "rt_grade_lift", PostFx, gradeLift, -1.0, 1.0, "Shadows Lift RGB (-1..1)"),
        QRAY_VEC3("qray_grade_gamma", "rt_grade_gamma", PostFx, gradeGamma, 0.1, 4.0, "Midtones Gamma RGB (0.1..4)"),
        QRAY_VEC3("qray_grade_gain", "rt_grade_gain", PostFx, gradeGain, 0.0, 4.0, "Highlights Gain RGB (0..4)"),

        // 9. Water & Caustics
        QRAY_FLOAT("qray_water_speed", "rt_water_speed", Water, waterSpeed, 0.0, 10.0, false, false, "Animated water wave ripple speed"),
        QRAY_FLOAT("qray_water_normstren", "rt_water_normstren", Water, waterNormalStrength, 0.0, 5.0, false, false, "Water surface normal perturbation strength"),
        QRAY_FLOAT("qray_water_normsharp", "rt_water_normsharp", Water, waterNormalSharpness, 0.1, 20.0, false, false, "Water wave normal crispness"),
        QRAY_FLOAT("qray_water_scale", "rt_water_scale", Water, waterScale, 0.05, 16.0, false, false, "Water wave world texture tile scale"),
        QRAY_COLOR("qray_water_color", "rt_water_color", Water, waterColor, "Water transmission absorption color RGB (0..255 or 0..1)"),
        QRAY_COLOR("qray_water_acidcolor", "rt_water_acidcolor", Water, acidColor, "Slime/acid transmission color RGB (0..255 or 0..1)"),
        QRAY_BOOL("qray_caustics", "rt_caustics", Water, causticsEnabled, false, false, "Enable refractive underwater & reflected water caustics"),
        QRAY_FLOAT("qray_caustics_intensity", "rt_caustics_intensity", Water, causticsIntensity, 0.0, 10.0, false, false, "Underwater caustic pattern brightness"),
        QRAY_FLOAT("qray_caustics_reflected", "rt_caustics_reflected", Water, causticsReflectedIntensity, 0.0, 10.0, false, false, "Reflected caustic ceiling/wall bounce brightness"),
        QRAY_FLOAT("qray_caustics_scale", "rt_caustics_scale", Water, causticsScale, 0.1, 10.0, false, false, "Caustic projection frequency scale"),
        QRAY_FLOAT("qray_caustics_dispersion", "rt_caustics_dispersion", Water, causticsDispersion, 0.0, 5.0, false, false, "Chromatic prism dispersion in water caustics"),
        QRAY_FLOAT("qray_caustics_max_distance", "rt_caustics_max_distance", Water, causticsMaxDistance, 0.5, 100.0, false, false, "Max caustic trace depth in meters"),

        // 10. Materials & Surface Emission
        QRAY_FLOAT("qray_normalmap_stren", "rt_normalmap_stren", Materials, normalMapStrength, 0.0, 4.0, false, false, "Global bump/normal map detail strength"),
        QRAY_FLOAT("qray_emis_mapboost", "rt_emis_mapboost", Materials, emissionMapBoost, 0.0, 200.0, false, false, "Global emissive map radiance multiplier"),
        QRAY_FLOAT("qray_emis_light_intensity", "rt_emis_light_intensity", Materials, emissionLightIntensity, 0.0, 20.0, false, false, "Additional emissive light intensity scale"),
        QRAY_FLOAT("qray_emis_maxscrcolor", "rt_emis_maxscrcolor", Materials, emissionMaxScreenColor, 0.0, 100.0, false, false, "Max HDR screen color cap for emissive pixels"),
        QRAY_FLOAT("qray_emis_sharpmask", "rt_emis_sharpmask", Materials, emissionSharpMask, 0.0, 4.0, false, false, "Emissive luma mask sharpness"),
        QRAY_FLOAT("qray_tal_selflit", "rt_tal_selflit", Materials, talSelfLitOffset, 0.0, 64.0, false, false, "Self-lit surface radiance boost on TAL emitters"),
        QRAY_FLOAT("qray_roughmin", "rt_roughmin", Materials, minRoughness, 0.0, 1.0, false, false, "Global minimum surface roughness clamp"),
        { "qray_legacy_flares", nullptr, QrayParamGroup::Materials, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Show legacy Doom 3 fake sprite flares (mirrors r_qrayLegacyFlares)", false, false, &FmtHostBool<&QrayHostExtras::legacyFlares>, &ParseHostBool<&QrayHostExtras::legacyFlares> },

        // 11. Physics & Ray Acoustics
        { "qray_physics_enable", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Enable QuakeRay Jolt physics/dismemberment core (mirrors r_qrayPhysics)", false, false, &FmtHostBool<&QrayHostExtras::physicsEnable>, &ParseHostBool<&QrayHostExtras::physicsEnable> },
        { "qray_physics_objects", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Enable Jolt rigid-body physics for Doom 3 level objects (mirrors r_qrayPhysicsObjects)", false, false, &FmtHostBool<&QrayHostExtras::physicsObjects>, &ParseHostBool<&QrayHostExtras::physicsObjects> },
        { "qray_physics_collision_boxes", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Draw wireframe debug collision AABBs around active Jolt bodies", false, false, &FmtHostBool<&QrayHostExtras::physicsCollisionBoxes>, &ParseHostBool<&QrayHostExtras::physicsCollisionBoxes> },
        { "qray_audio_enable", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Enable QuakeRay HRTF & ray acoustics (mirrors s_qrayAudio)", false, false, &FmtHostBool<&QrayHostExtras::audioEnable>, &ParseHostBool<&QrayHostExtras::audioEnable> },
        { "qray_audio_hrtf", nullptr, QrayParamGroup::Physics, QrayParamType::String, 0.0f, 0.0f, nullptr, "HRTF profile name (mirrors s_qrayHrtfProfile)", false, false, &FmtAudioHrtf, &ParseAudioHrtf },
        { "qray_audio_acoustics", nullptr, QrayParamGroup::Physics, QrayParamType::Int, 0.0f, 2.0f, "0=off,1=subtle,2=normal", "Ray-probed acoustic EFX mode (mirrors s_qrayAcousticsMode)", false, false, &FmtHostInt<&QrayHostExtras::audioAcoustics>, &ParseHostInt<&QrayHostExtras::audioAcoustics, 0, 2> },
        { "qray_audio_acoustics_override", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Override native Doom 3 EFX zones with procedural acoustics", false, false, &FmtHostBool<&QrayHostExtras::audioAcousticsOverride>, &ParseHostBool<&QrayHostExtras::audioAcousticsOverride> },
        { "qray_audio_reverb_gain", nullptr, QrayParamGroup::Physics, QrayParamType::Float, 0.0f, 1.0f, nullptr, "QuakeRay procedural EFX wet reverb gain scalar (mirrors s_qrayReverbGain)", false, false, &FmtHostFloat<&QrayHostExtras::audioReverbGain>, &ParseHostFloat<&QrayHostExtras::audioReverbGain, 0, 1000> },
        { "qray_audio_occlusion", nullptr, QrayParamGroup::Physics, QrayParamType::Float, 0.0f, 1.0f, nullptr, "QuakeRay wall/portal occlusion strength (mirrors s_qrayOcclusion)", false, false, &FmtHostFloat<&QrayHostExtras::audioOcclusion>, &ParseHostFloat<&QrayHostExtras::audioOcclusion, 0, 1000> },
        { "qray_audio_underwater", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Enable underwater & air-water audio filtering (mirrors s_qrayUnderwater)", false, false, &FmtHostBool<&QrayHostExtras::audioUnderwater>, &ParseHostBool<&QrayHostExtras::audioUnderwater> },
        { "qray_audio_loudness_norm", nullptr, QrayParamGroup::Physics, QrayParamType::Bool, 0.0f, 1.0f, "0=off,1=on", "Normalize per-sample PCM loudness (-10 dBFS) for consistent volume (mirrors s_qrayLoudnessNorm)", false, false, &FmtHostBool<&QrayHostExtras::audioLoudnessNorm>, &ParseHostBool<&QrayHostExtras::audioLoudnessNorm> },

        // 12. Debug
        QRAY_FLOAT("qray_no_textures", "rt_no_textures", Debug, noTextures, 0.0, 1.0, false, false, "Gray lighting diagnostic mode (1=flat white albedo without textures)"),
        QRAY_BOOL("qray_pause_world", "rt_pause_world", Debug, pauseWorld, false, false, "Freeze animated world effects/textures for inspection"),
        { "qray_debug_view", nullptr, QrayParamGroup::Debug, QrayParamType::String, 0.0f, 0.0f, nullptr, "GI/denoiser/specular debug draw flags (off, direct, indirect, specular, unfiltered_*, albedo_white, motion_vectors, gradients, stats, luma, pass_stats, spec_history_len, spec_gradient)", false, false, &FmtDebugDrawFlags, &ParseDebugDrawFlags },
    };
}

std::string NormalizeOverrideMatPrefix(std::string_view key, float *outCenter = nullptr,
                                       bool *outHasCenter = nullptr)
{
    if (outHasCenter)
    {
        *outHasCenter = false;
    }
    const size_t at = key.rfind('@');
    if (at != std::string_view::npos && outCenter && outHasCenter)
    {
        long x = 0, y = 0, z = 0;
        const std::string coordStr(key.substr(at + 1));
        if (std::sscanf(coordStr.c_str(), "%ld_%ld_%ld", &x, &y, &z) == 3)
        {
            outCenter[0] = static_cast<float>(x);
            outCenter[1] = static_cast<float>(y);
            outCenter[2] = static_cast<float>(z);
            *outHasCenter = true;
        }
    }
    const size_t hash = key.find('#');
    const size_t end = (hash != std::string_view::npos) ? hash : at;
    return NormalizeEditorAssetPath(key.substr(0, end));
}

void ApplySurfaceOverrideMatch(const EditorSurfaceLevelState &state,
                               const EditorSurfaceOverride &ov,
                               bool &outRenderEnabled, bool &outDtalEnabled)
{
    outRenderEnabled = true;
    outDtalEnabled = true;
    if (!ov.group.empty())
    {
        const int32_t grpIdx = FindEditorSurfaceGroupIndex(state, ov.group);
        if (grpIdx >= 0 && static_cast<size_t>(grpIdx) < state.groups.size())
        {
            const EditorSurfaceGroup &grp = state.groups[static_cast<size_t>(grpIdx)];
            outRenderEnabled = grp.enabled;
            outDtalEnabled = grp.allowDtal;
        }
    }
    if (ov.hasEnabled)
    {
        outRenderEnabled = ov.enabled;
    }
    if (ov.hasAllowDtal)
    {
        outDtalEnabled = ov.allowDtal;
    }
    outDtalEnabled = outRenderEnabled && outDtalEnabled;
}

} // namespace

const std::vector<QrayParamGroupMeta> &GetQrayParamGroupMetas()
{
    static const std::vector<QrayParamGroupMeta> kGroups = {
        { QrayParamGroup::Lighting, "lighting", "qray_lighting", "Direct lighting, ReSTIR DI, NEE, truelight, shadow rays" },
        { QrayParamGroup::Gi, "gi", "qray_gi", "Denoiser, GI bounces, LightVolume, WRC, Final Gather, SSDO" },
        { QrayParamGroup::Dtal, "dtal", "qray_dtal", "Direct Triangular Area Lights (DTAL) thresholds & budgets" },
        { QrayParamGroup::Sky, "sky", "qray_atmosphere", "Sky type, sun, procedural atmosphere, clouds, stars, moon, planet" },
        { QrayParamGroup::Volumetrics, "volumetrics", "qray_volumetrics", "Volumetric fog, god rays, distance fog, light shafts" },
        { QrayParamGroup::Tonemap, "tonemap", "qray_tonemapping", "Tonemapping curve, auto-exposure, exposure bias, HDR display" },
        { QrayParamGroup::Upscale, "upscale", "qray_upscale", "Render scale, FSR 4, FSR 3.1, DLSS, sharpening" },
        { QrayParamGroup::PostFx, "postfx", "qray_postfx", "Bloom, vignette, film grain, distortion, motion blur, color grading" },
        { QrayParamGroup::Water, "water", "qray_water", "Water ripples, water/acid absorption tint, caustics" },
        { QrayParamGroup::Materials, "materials", "qray_materials", "Normal strength, emission boost/cap, min roughness, flares" },
        { QrayParamGroup::Physics, "physics", "qray_physics_cfg", "Jolt physics, collision wireframe overlay, ray acoustics/HRTF" },
        { QrayParamGroup::Debug, "debug", "qray_debug", "Diagnostic gray mode, pause world, and GI/denoiser debug draw probes" },
    };
    return kGroups;
}

const QrayParamGroupMeta *FindQrayParamGroupByName(std::string_view name)
{
    const std::string want = ToLowerAsciiLocal(name);
    for (const QrayParamGroupMeta &meta : GetQrayParamGroupMetas())
    {
        if (want == meta.name)
        {
            return &meta;
        }
    }
    return nullptr;
}

const std::vector<QrayParamDesc> &GetQrayParamRegistry()
{
    static const std::vector<QrayParamDesc> kRegistry = BuildParamRegistry();
    return kRegistry;
}

const QrayParamDesc *FindQrayParamByName(std::string_view name)
{
    const std::string want = ToLowerAsciiLocal(name);
    for (const QrayParamDesc &desc : GetQrayParamRegistry())
    {
        if (want == desc.cvarName)
        {
            return &desc;
        }
    }
    return nullptr;
}

std::vector<const QrayParamDesc *> GetQrayParamsInGroup(QrayParamGroup group)
{
    std::vector<const QrayParamDesc *> out;
    for (const QrayParamDesc &desc : GetQrayParamRegistry())
    {
        if (desc.group == group)
        {
            out.push_back(&desc);
        }
    }
    return out;
}

std::string FormatQrayParamDefaultValue(const QrayParamDesc &desc)
{
    static const QrayRuntimeBridgeState kDefaults{};
    return desc.formatValue ? desc.formatValue(kDefaults) : std::string();
}

bool ValuesEqualForQrayParam(const QrayParamDesc &desc, const QrayRuntimeBridgeState &a,
                             const QrayRuntimeBridgeState &b)
{
    if (!desc.formatValue)
    {
        return true;
    }
    return desc.formatValue(a) == desc.formatValue(b);
}

std::string SerializeEditorSettingsToConfigText(const EditorRenderSettings &settings,
                                                const EditorSunState &sun,
                                                const QrayHostExtras *host)
{
    QrayRuntimeBridgeState state;
    state.settings = settings;
    state.sun = sun;
    if (host)
    {
        state.host = *host;
    }

    std::ostringstream out;
    for (const QrayParamDesc &desc : GetQrayParamRegistry())
    {
        if (!desc.editorKey || desc.editorKey[0] == '\0' || !desc.formatValue)
        {
            continue;
        }
        // Never persist temporary diagnostic gray-mode flag if disabled.
        if (std::strcmp(desc.editorKey, "rt_no_textures") == 0 && settings.noTextures <= 0.0f)
        {
            continue;
        }
        out << desc.editorKey << " \"" << desc.formatValue(state) << "\"\n";
    }
    return out.str();
}

int ApplyD3ParamRegistryConfigText(const std::string &cfgText,
                                   EditorRenderSettings &settings,
                                   EditorSunState &sun)
{
    QrayRuntimeBridgeState state;
    state.settings = settings;
    state.sun = sun;
    int applied = 0;

    size_t pos = 0;
    while (pos < cfgText.size())
    {
        size_t lineEnd = cfgText.find('\n', pos);
        if (lineEnd == std::string::npos)
        {
            lineEnd = cfgText.size();
        }
        std::string line = cfgText.substr(pos, lineEnd - pos);
        pos = lineEnd + 1;
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        size_t start = 0;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
        {
            ++start;
        }
        if (start >= line.size() || line[start] == '/' || line[start] == '#')
        {
            continue;
        }
        line.erase(0, start);
        for (const char *prefix : { "seta ", "seta\t", "set ", "set\t" })
        {
            const size_t plen = std::strlen(prefix);
            if (line.compare(0, plen, prefix) == 0)
            {
                line.erase(0, plen);
                while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
                {
                    line.erase(line.begin());
                }
                break;
            }
        }
        const size_t open = line.find('"');
        if (open == std::string::npos || open == 0)
        {
            continue;
        }
        const size_t close = line.find('"', open + 1);
        if (close == std::string::npos)
        {
            continue;
        }
        std::string key = line.substr(0, open);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
        {
            key.pop_back();
        }
        const std::string val = line.substr(open + 1, close - open - 1);
        if (key.empty() || val.empty())
        {
            continue;
        }
        for (const QrayParamDesc &desc : GetQrayParamRegistry())
        {
            if (desc.editorKey && key == desc.editorKey && desc.parseAndApply)
            {
                if (desc.parseAndApply(val.c_str(), state))
                {
                    ++applied;
                }
                break;
            }
        }
    }

    settings = state.settings;
    sun = state.sun;
    return applied;
}

size_t RemapD3SurfaceOverridesByCoordinate(const EditorScene &scene,
                                           EditorSurfaceLevelState &surfaceState,
                                           float maxDistUnits)
{
    if (surfaceState.overrides.empty() || scene.surfaceIslands.empty())
    {
        return 0u;
    }

    std::unordered_map<std::string, size_t> exactKeys;
    exactKeys.reserve(scene.surfaceIslands.size());
    for (size_t i = 0; i < scene.surfaceIslands.size(); ++i)
    {
        exactKeys.emplace(scene.surfaceIslands[i].islandKey, i);
    }

    std::vector<bool> usedIsland(scene.surfaceIslands.size(), false);
    for (const EditorSurfaceOverride &ov : surfaceState.overrides)
    {
        if (ov.granularity == EditorSurfaceTargetGranularity::Face)
        {
            continue;
        }
        if (const auto it = exactKeys.find(ov.key); it != exactKeys.end())
        {
            usedIsland[it->second] = true;
        }
    }

    const float maxDistSq = maxDistUnits * maxDistUnits;
    size_t remapped = 0u;
    for (EditorSurfaceOverride &ov : surfaceState.overrides)
    {
        if (ov.granularity == EditorSurfaceTargetGranularity::Face ||
            exactKeys.count(ov.key) != 0u)
        {
            continue;
        }

        float targetCenter[3]{};
        bool hasCenter = false;
        const std::string wantPrefix =
            NormalizeOverrideMatPrefix(ov.key, targetCenter, &hasCenter);
        if (wantPrefix.empty() || !hasCenter)
        {
            continue;
        }

        size_t bestIdx = std::numeric_limits<size_t>::max();
        float bestDistSq = maxDistSq;
        for (size_t i = 0; i < scene.surfaceIslands.size(); ++i)
        {
            if (usedIsland[i])
            {
                continue;
            }
            const EditorSurfaceIsland &island = scene.surfaceIslands[i];
            const std::string islPrefix = NormalizeOverrideMatPrefix(island.islandKey);
            if (islPrefix != wantPrefix)
            {
                continue;
            }
            const float dx = island.center[0] - targetCenter[0];
            const float dy = island.center[1] - targetCenter[1];
            const float dz = island.center[2] - targetCenter[2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (distSq <= bestDistSq)
            {
                bestDistSq = distSq;
                bestIdx = i;
            }
        }

        if (bestIdx != std::numeric_limits<size_t>::max())
        {
            ov.key = scene.surfaceIslands[bestIdx].islandKey;
            usedIsland[bestIdx] = true;
            ++remapped;
        }
    }
    return remapped;
}

bool ResolveD3SurfaceOverrideAtPosition(const EditorSurfaceLevelState &surfaceState,
                                        const std::string &normMatName,
                                        const float worldPos[3], float maxDistUnits,
                                        bool &outRenderEnabled, bool &outDtalEnabled)
{
    outRenderEnabled = true;
    outDtalEnabled = true;
    if (normMatName.empty() || !worldPos || surfaceState.overrides.empty())
    {
        return false;
    }

    const std::string want = NormalizeEditorAssetPath(normMatName);
    const EditorSurfaceOverride *bestOv = nullptr;
    float bestDistSq = maxDistUnits * maxDistUnits;

    for (const EditorSurfaceOverride &ov : surfaceState.overrides)
    {
        float ovPos[3]{};
        bool hasCenter = false;
        const std::string prefix = NormalizeOverrideMatPrefix(ov.key, ovPos, &hasCenter);
        if (!hasCenter || prefix != want)
        {
            continue;
        }
        const float dx = ovPos[0] - worldPos[0];
        const float dy = ovPos[1] - worldPos[1];
        const float dz = ovPos[2] - worldPos[2];
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq <= bestDistSq)
        {
            bestDistSq = distSq;
            bestOv = &ov;
        }
    }

    if (!bestOv)
    {
        return false;
    }
    ApplySurfaceOverrideMatch(surfaceState, *bestOv, outRenderEnabled, outDtalEnabled);
    return true;
}

void BuildD3SurfaceOverrideIndex(const EditorSurfaceLevelState &surfaceState,
                                 D3SurfaceOverrideIndex &outIndex)
{
    outIndex.clear();
    for (const EditorSurfaceOverride &ov : surfaceState.overrides)
    {
        float ovPos[3]{};
        bool hasCenter = false;
        std::string prefix = NormalizeOverrideMatPrefix(ov.key, ovPos, &hasCenter);
        if (!hasCenter || prefix.empty())
        {
            continue;
        }
        D3IndexedSurfaceOverride item{};
        item.pos[0] = ovPos[0];
        item.pos[1] = ovPos[1];
        item.pos[2] = ovPos[2];
        ApplySurfaceOverrideMatch(surfaceState, ov, item.renderEnabled, item.dtalEnabled);
        outIndex[std::move(prefix)].push_back(item);
    }
}

bool ResolveD3SurfaceOverrideIndexed(const D3SurfaceOverrideIndex &index,
                                     const std::string &normMatName,
                                     const float worldPos[3], float maxDistUnits,
                                     bool &outRenderEnabled, bool &outDtalEnabled)
{
    outRenderEnabled = true;
    outDtalEnabled = true;
    if (normMatName.empty() || !worldPos || index.empty())
    {
        return false;
    }

    auto it = index.find(normMatName);
    if (it == index.end())
    {
        const std::string normalized = NormalizeEditorAssetPath(normMatName);
        if (normalized != normMatName)
        {
            it = index.find(normalized);
        }
        if (it == index.end())
        {
            return false;
        }
    }

    const D3IndexedSurfaceOverride *best = nullptr;
    float bestDistSq = maxDistUnits * maxDistUnits;
    for (const D3IndexedSurfaceOverride &ov : it->second)
    {
        const float dx = ov.pos[0] - worldPos[0];
        const float dy = ov.pos[1] - worldPos[1];
        const float dz = ov.pos[2] - worldPos[2];
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq <= bestDistSq)
        {
            bestDistSq = distSq;
            best = &ov;
        }
    }

    if (!best)
    {
        return false;
    }
    outRenderEnabled = best->renderEnabled;
    outDtalEnabled = best->dtalEnabled;
    return true;
}

bool ParseD3QualityPresetName(const char *text, D3QualityPreset &outPreset)
{
    if (!text)
    {
        return false;
    }
    std::string lower;
    lower.reserve(std::strlen(text));
    for (const char *p = text; *p; ++p)
    {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (!std::isspace(c))
        {
            lower.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    if (lower == "custom")
    {
        outPreset = D3QualityPreset::Custom;
        return true;
    }
    if (lower == "high")
    {
        outPreset = D3QualityPreset::High;
        return true;
    }
    if (lower == "balanced")
    {
        outPreset = D3QualityPreset::Balanced;
        return true;
    }
    if (lower == "performance" || lower == "perf")
    {
        outPreset = D3QualityPreset::Performance;
        return true;
    }
    return false;
}

const char *D3QualityPresetToString(D3QualityPreset preset)
{
    switch (preset)
    {
    case D3QualityPreset::High:
        return "high";
    case D3QualityPreset::Balanced:
        return "balanced";
    case D3QualityPreset::Performance:
        return "performance";
    case D3QualityPreset::Custom:
    default:
        return "custom";
    }
}

bool ApplyD3LightingQualityPreset(D3QualityPreset preset, QrayRuntimeBridgeState &state)
{
    switch (preset)
    {
    case D3QualityPreset::High:
        state.settings.restirCandidates = 16.0f;
        state.settings.shadowRays = 2u;
        state.settings.neeSamples = 2.0f;
        state.settings.restirAdaptive = true;
        state.settings.finalGatherQuality = 0;
        state.settings.ssdo = true;
        state.settings.lightShaftsResolution = 1;
        state.settings.motionBlurEnabled = true;
        state.settings.dtalGroups = 0;
        state.host.secondBounceOverride = -1;
        return true;
    case D3QualityPreset::Balanced:
        state.settings.restirCandidates = 8.0f;
        state.settings.shadowRays = 1u;
        state.settings.neeSamples = 1.0f;
        state.settings.restirAdaptive = true;
        state.settings.finalGatherQuality = 1;
        state.settings.ssdo = false;
        state.settings.lightShaftsResolution = 0;
        state.settings.transparencyFroxel = false;
        state.settings.bloomQuality = 1;
        state.settings.motionBlurEnabled = true;
        state.settings.causticsEnabled = false;
        state.settings.dtalGroups = 0;
        state.host.secondBounceOverride = 0;
        return true;
    case D3QualityPreset::Performance:
        state.settings.restirCandidates = 6.0f;
        state.settings.shadowRays = 1u;
        state.settings.neeSamples = 1.0f;
        state.settings.restirAdaptive = true;
        state.settings.finalGatherQuality = 1;
        state.settings.ssdo = false;
        state.settings.lightShafts = false;
        state.settings.transparencyFroxel = false;
        state.settings.bloomQuality = 0;
        state.settings.motionBlurEnabled = true;
        state.settings.causticsEnabled = false;
        state.settings.dtalGroups = 0;
        state.host.secondBounceOverride = 0;
        return true;
    case D3QualityPreset::Custom:
    default:
        return false;
    }
}

bool IsD3QualityPresetParamName(const char *paramName)
{
    if (!paramName)
    {
        return false;
    }
    return std::strcmp(paramName, "qray_restir_candidates") == 0 ||
           std::strcmp(paramName, "qray_shadowrays") == 0 ||
           std::strcmp(paramName, "qray_nee_samples") == 0 ||
           std::strcmp(paramName, "qray_restir_adaptive") == 0 ||
           std::strcmp(paramName, "qray_second_bounce") == 0;
}
