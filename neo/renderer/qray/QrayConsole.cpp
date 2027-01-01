#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/FileSystem.h"
#include "renderer/qray/D3QrayParamRegistry.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayConsole.h"
#include "renderer/qray/QrayPhysics.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <Scene.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{

bool g_initialized = false;
bool g_preLoadCaptured = false;
bool g_hasMapBaseline = false;
uint32_t g_debugDrawFlags = 0u;
int32_t g_secondBounceOverride = -1;

std::vector<std::unique_ptr<idCVar>> g_ownedCvars;
std::deque<std::string> g_cvarDefaultStrings;
std::vector<idCVar *> g_paramCvars; // Parallel to GetQrayParamRegistry()
std::vector<std::pair<size_t, std::string>> g_preLoadOverrides;
std::vector<std::pair<std::string, std::string>> g_preLoadLegacyOverrides;
QrayRuntimeBridgeState g_mapBaseline{};

std::string LowerAsciiConsole(std::string_view sv)
{
    std::string out(sv);
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

idCVar *FindCvar(const char *name)
{
    return (cvarSystem && name) ? cvarSystem->Find(name) : nullptr;
}

void ArgCompletion_Tonemap(const idCmdArgs &args, void (*callback)(const char *s))
{
    static constexpr const char *kModes[] = {
        "q2rtx", "agx", "aces", "reinhard", "sdr", "off", "0", "1", "2", "3", "4", "5",
    };
    for (const char *m : kModes)
    {
        callback(va("%s %s", args.Argv(0), m));
    }
}

void ArgCompletion_SkyType(const idCmdArgs &args, void (*callback)(const char *s))
{
    static constexpr const char *kTypes[] = { "color", "cubemap", "rasterized", "procedural",
                                              "0", "1", "2", "3" };
    for (const char *t : kTypes)
    {
        callback(va("%s %s", args.Argv(0), t));
    }
}

void ArgCompletion_DebugView(const idCmdArgs &args, void (*callback)(const char *s))
{
    static constexpr const char *kViews[] = {
        "off", "direct", "indirect", "specular", "unfiltered_direct",
        "unfiltered_indirect", "unfiltered_specular", "albedo_white",
        "motion_vectors", "gradients", "god_rays", "stats", "luma",
        "pass_stats", "spec_history_len", "spec_gradient",
    };
    for (const char *v : kViews)
    {
        callback(va("%s %s", args.Argv(0), v));
    }
}

argCompletion_t CompletionForParam(const QrayParamDesc &desc)
{
    if (std::strcmp(desc.cvarName, "qray_tonemap") == 0)
    {
        return ArgCompletion_Tonemap;
    }
    if (std::strcmp(desc.cvarName, "qray_sky_type") == 0)
    {
        return ArgCompletion_SkyType;
    }
    if (std::strcmp(desc.cvarName, "qray_debug_view") == 0)
    {
        return ArgCompletion_DebugView;
    }
    return nullptr;
}

void RegisterSingleParamCvar(size_t idx, const QrayParamDesc &desc)
{
    g_cvarDefaultStrings.push_back(FormatQrayParamDefaultValue(desc));
    const char *defStr = g_cvarDefaultStrings.back().c_str();
    const argCompletion_t comp = CompletionForParam(desc);
    const int baseFlags = CVAR_RENDERER | CVAR_NOCHEAT;

    std::unique_ptr<idCVar> cvar;
    switch (desc.type)
    {
    case QrayParamType::Bool:
        cvar = std::make_unique<idCVar>(desc.cvarName, defStr, baseFlags | CVAR_BOOL,
                                        desc.description, comp);
        break;
    case QrayParamType::Int:
        cvar = std::make_unique<idCVar>(desc.cvarName, defStr, baseFlags | CVAR_INTEGER,
                                        desc.description, desc.minVal, desc.maxVal, comp);
        break;
    case QrayParamType::Float:
        cvar = std::make_unique<idCVar>(desc.cvarName, defStr, baseFlags | CVAR_FLOAT,
                                        desc.description, desc.minVal, desc.maxVal, comp);
        break;
    case QrayParamType::Enum:
    case QrayParamType::Vec3Color:
    case QrayParamType::Vec3Raw:
    case QrayParamType::String:
    default:
        cvar = std::make_unique<idCVar>(desc.cvarName, defStr, baseFlags,
                                        desc.description, comp);
        break;
    }

    g_paramCvars[idx] = cvar.get();
    g_ownedCvars.push_back(std::move(cvar));
}

QrayHostExtras ReadHostExtrasFromLegacyCvars()
{
    QrayHostExtras host;
    if (const idCVar *c = FindCvar("r_qrayLightScale"))
    {
        host.lightScale = c->GetFloat();
    }
    if (const idCVar *c = FindCvar("r_qrayUseMapLights"))
    {
        host.useMapLights = c->GetInteger();
    }
    if (const idCVar *c = FindCvar("r_qrayMinLuminance"))
    {
        host.minLuminance = c->GetFloat();
    }
    if (const idCVar *c = FindCvar("r_qrayLegacyFlares"))
    {
        host.legacyFlares = c->GetBool();
    }
    if (const idCVar *c = FindCvar("r_qrayPhysics"))
    {
        host.physicsEnable = c->GetBool();
    }
    if (const idCVar *c = FindCvar("r_qrayPhysicsObjects"))
    {
        host.physicsObjects = c->GetBool();
    }
    host.physicsCollisionBoxes = QrayPhysics_GetDrawCollisionBoxes();
    if (const idCVar *c = FindCvar("s_qrayAudio"))
    {
        host.audioEnable = c->GetBool();
    }
    if (const idCVar *c = FindCvar("s_qrayHrtfProfile"))
    {
        host.audioHrtf = c->GetString();
    }
    if (const idCVar *c = FindCvar("s_qrayAcousticsMode"))
    {
        host.audioAcoustics = c->GetInteger();
    }
    if (const idCVar *c = FindCvar("s_qrayAcousticsOverride"))
    {
        host.audioAcousticsOverride = c->GetBool();
    }
    if (const idCVar *c = FindCvar("s_qrayReverbGain"))
    {
        host.audioReverbGain = c->GetFloat();
    }
    if (const idCVar *c = FindCvar("s_qrayOcclusion"))
    {
        host.audioOcclusion = c->GetFloat();
    }
    if (const idCVar *c = FindCvar("s_qrayUnderwater"))
    {
        host.audioUnderwater = c->GetBool();
    }
    if (const idCVar *c = FindCvar("s_qrayLoudnessNorm"))
    {
        host.audioLoudnessNorm = c->GetBool();
    }
    QrayBackend_GetSmokeWindDirection(host.smokeWindDir.data());
    host.debugDrawFlags = g_debugDrawFlags;
    host.secondBounceOverride = g_secondBounceOverride;
    return host;
}

const char *TonemapModeToString(int32_t mode)
{
    switch (mode)
    {
    case QR_TONEMAP_MODE_AGX:
        return "agx";
    case QR_TONEMAP_MODE_ACES:
        return "aces";
    case QR_TONEMAP_MODE_REINHARD:
        return "reinhard";
    case QR_TONEMAP_MODE_SDR:
        return "sdr";
    case QR_TONEMAP_MODE_OFF:
        return "off";
    case QR_TONEMAP_MODE_Q2RTX:
    default:
        return "q2rtx";
    }
}

void UpsertPreLoadOverride(size_t idx, const char *val)
{
    const std::string valueStr = val ? val : "";
    for (auto &ov : g_preLoadOverrides)
    {
        if (ov.first == idx)
        {
            ov.second = valueStr;
            return;
        }
    }
    g_preLoadOverrides.emplace_back(idx, valueStr);
}

void UpsertPreLoadLegacyOverride(const char *name, const char *val)
{
    if (!name || !name[0])
    {
        return;
    }
    const std::string key(name);
    const std::string valueStr = val ? val : "";
    for (auto &ov : g_preLoadLegacyOverrides)
    {
        if (ov.first == key)
        {
            ov.second = valueStr;
            return;
        }
    }
    g_preLoadLegacyOverrides.emplace_back(key, valueStr);
}

void RemovePresetParamPreLoadOverrides()
{
    const auto &reg = GetQrayParamRegistry();
    g_preLoadOverrides.erase(
        std::remove_if(g_preLoadOverrides.begin(), g_preLoadOverrides.end(),
                       [&reg](const std::pair<size_t, std::string> &ov) {
                           return ov.first < reg.size() &&
                                  IsD3QualityPresetParamName(reg[ov.first].cvarName);
                       }),
        g_preLoadOverrides.end());
}

void ApplyUpscalerEnumToSettings(QrInstance inst, const char *mode, EditorRenderSettings &s)
{
    s.upscaleFsr4 = 0;
    s.upscaleFsr31 = 0;
    s.upscaleDlss = 0;
    s.renderScale = 100.0f;
    if (!inst || !mode)
    {
        return;
    }
    const bool availFsr4 =
        qrIsRenderUpscaleTechniqueAvailable(inst, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR4) == QR_TRUE;
    const bool availFsr3 =
        qrIsRenderUpscaleTechniqueAvailable(inst, QR_RENDER_UPSCALE_TECHNIQUE_AMD_FSR3) == QR_TRUE;
    const bool availDlss =
        qrIsRenderUpscaleTechniqueAvailable(inst, QR_RENDER_UPSCALE_TECHNIQUE_NVIDIA_DLSS) == QR_TRUE;

    int preset = 2;
    int dlssPreset = 1;
    bool wantFsr4 = false;
    bool wantFsr3 = false;
    bool wantDlss = false;

    if (idStr::Icmp(mode, "fsr4") == 0 || idStr::Icmp(mode, "fsr4_quality") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 2;
        dlssPreset = 1;
    }
    else if (idStr::Icmp(mode, "fsr4_balanced") == 0 || idStr::Icmp(mode, "balanced") == 0 ||
             idStr::Icmp(mode, "auto_balanced") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 3;
        dlssPreset = 2;
    }
    else if (idStr::Icmp(mode, "fsr4_performance") == 0 || idStr::Icmp(mode, "performance") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 4;
        dlssPreset = 3;
    }
    else if (idStr::Icmp(mode, "fsr4_ultra_performance") == 0 ||
             idStr::Icmp(mode, "ultra_performance") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 5;
        dlssPreset = 4;
    }
    else if (idStr::Icmp(mode, "fsr3") == 0 || idStr::Icmp(mode, "fsr3_quality") == 0)
    {
        wantFsr3 = true;
        preset = 2;
    }
    else if (idStr::Icmp(mode, "fsr3_balanced") == 0)
    {
        wantFsr3 = true;
        preset = 3;
    }
    else if (idStr::Icmp(mode, "fsr3_performance") == 0)
    {
        wantFsr3 = true;
        preset = 4;
    }
    else if (idStr::Icmp(mode, "fsr3_ultra_performance") == 0)
    {
        wantFsr3 = true;
        preset = 5;
    }
    else if (idStr::Icmp(mode, "dlss") == 0 || idStr::Icmp(mode, "dlss_quality") == 0)
    {
        wantDlss = true;
        dlssPreset = 1;
    }
    else if (idStr::Icmp(mode, "dlss_balanced") == 0)
    {
        wantDlss = true;
        dlssPreset = 2;
    }
    else if (idStr::Icmp(mode, "dlss_performance") == 0)
    {
        wantDlss = true;
        dlssPreset = 3;
    }
    else if (idStr::Icmp(mode, "dlss_ultra_performance") == 0)
    {
        wantDlss = true;
        dlssPreset = 4;
    }
    else if (idStr::Icmp(mode, "auto") == 0)
    {
        wantFsr4 = true;
        wantFsr3 = true;
        wantDlss = true;
        preset = 2;
        dlssPreset = 1;
    }

    if (wantFsr4 && availFsr4)
    {
        s.upscaleFsr4 = preset;
    }
    else if (wantFsr3 && availFsr3)
    {
        s.upscaleFsr31 = preset;
    }
    else if (wantDlss && availDlss)
    {
        s.upscaleDlss = dlssPreset;
    }
}

const char *DeriveUpscalerStringFromSettings(const EditorRenderSettings &s)
{
    if (s.upscaleFsr4 > 0)
    {
        switch (s.upscaleFsr4)
        {
        case 3:
            return "fsr4_balanced";
        case 4:
            return "fsr4_performance";
        case 5:
            return "fsr4_ultra_performance";
        default:
            return "fsr4";
        }
    }
    if (s.upscaleFsr31 > 0)
    {
        switch (s.upscaleFsr31)
        {
        case 3:
            return "fsr3_balanced";
        case 4:
            return "fsr3_performance";
        case 5:
            return "fsr3_ultra_performance";
        default:
            return "fsr3";
        }
    }
    if (s.upscaleDlss > 0)
    {
        switch (s.upscaleDlss)
        {
        case 2:
            return "dlss_balanced";
        case 3:
            return "dlss_performance";
        case 4:
            return "dlss_ultra_performance";
        default:
            return "dlss";
        }
    }
    return "native";
}

void SetLegacyCvarQuietString(const char *name, const char *val)
{
    if (idCVar *c = FindCvar(name))
    {
        c->SetString(val);
        c->ClearModified();
    }
}

void SetLegacyCvarQuietBool(const char *name, bool val)
{
    if (idCVar *c = FindCvar(name))
    {
        c->SetBool(val);
        c->ClearModified();
    }
}

void SetLegacyCvarQuietInt(const char *name, int val)
{
    if (idCVar *c = FindCvar(name))
    {
        c->SetInteger(val);
        c->ClearModified();
    }
}

void SetLegacyCvarQuietFloat(const char *name, float val)
{
    if (idCVar *c = FindCvar(name))
    {
        c->SetFloat(val);
        c->ClearModified();
    }
}

void PushStateToLegacyCvars(const QrayRuntimeBridgeState &state, bool syncUpscaler)
{
    SetLegacyCvarQuietFloat("r_qrayLightScale", state.host.lightScale);
    SetLegacyCvarQuietInt("r_qrayUseMapLights", state.host.useMapLights);
    SetLegacyCvarQuietFloat("r_qrayMinLuminance", state.host.minLuminance);
    SetLegacyCvarQuietBool("r_qrayLegacyFlares", state.host.legacyFlares);
    SetLegacyCvarQuietBool("r_qrayPhysics", state.host.physicsEnable);
    SetLegacyCvarQuietBool("r_qrayPhysicsObjects", state.host.physicsObjects);
    QrayPhysics_SetDrawCollisionBoxes(state.host.physicsCollisionBoxes);

    SetLegacyCvarQuietBool("s_qrayAudio", state.host.audioEnable);
    SetLegacyCvarQuietString("s_qrayHrtfProfile", state.host.audioHrtf.c_str());
    SetLegacyCvarQuietInt("s_qrayAcousticsMode", state.host.audioAcoustics);
    SetLegacyCvarQuietBool("s_qrayAcousticsOverride", state.host.audioAcousticsOverride);
    SetLegacyCvarQuietFloat("s_qrayReverbGain", state.host.audioReverbGain);
    SetLegacyCvarQuietFloat("s_qrayOcclusion", state.host.audioOcclusion);
    SetLegacyCvarQuietBool("s_qrayUnderwater", state.host.audioUnderwater);
    SetLegacyCvarQuietBool("s_qrayLoudnessNorm", state.host.audioLoudnessNorm);
    QrayBackend_SetSmokeWindDirection(state.host.smokeWindDir.data());

    SetLegacyCvarQuietBool("r_qrayNoTextures", state.settings.noTextures > 0.0f);
    SetLegacyCvarQuietFloat("r_qrayExposureBias", state.settings.exposureBias);
    SetLegacyCvarQuietString("r_qrayTonemap", TonemapModeToString(state.settings.tonemapType));
    SetLegacyCvarQuietFloat("r_qrayEmissionBoost", state.settings.emissionMapBoost);
    SetLegacyCvarQuietFloat("r_qrayTruelight", state.settings.truelight);
    if (syncUpscaler)
    {
        SetLegacyCvarQuietString("r_qrayUpscaler", DeriveUpscalerStringFromSettings(state.settings));
    }
}

void SyncAllQrayCvarsFromState(const QrayRuntimeBridgeState &state)
{
    const auto &reg = GetQrayParamRegistry();
    for (size_t i = 0; i < reg.size(); ++i)
    {
        idCVar *c = g_paramCvars[i];
        if (!c || !reg[i].formatValue)
        {
            continue;
        }
        const std::string val = reg[i].formatValue(state);
        c->SetString(val.c_str());
        c->ClearModified();
    }
}

bool ApplyLegacyCvarChange(const char *legacyName, QrInstance inst,
                           QrayRuntimeBridgeState &state, bool &outNeedDtal,
                           bool &outNeedStatic)
{
    idCVar *c = FindCvar(legacyName);
    if (!c || !c->IsModified())
    {
        return false;
    }

    if (std::strcmp(legacyName, "r_qrayNoTextures") == 0)
    {
        state.settings.noTextures = c->GetBool() ? 1.0f : 0.0f;
    }
    else if (std::strcmp(legacyName, "r_qrayExposureBias") == 0)
    {
        state.settings.exposureBias = std::clamp(c->GetFloat(), -8.0f, 8.0f);
    }
    else if (std::strcmp(legacyName, "r_qrayTonemap") == 0)
    {
        if (const QrayParamDesc *d = FindQrayParamByName("qray_tonemap"))
        {
            d->parseAndApply(c->GetString(), state);
        }
    }
    else if (std::strcmp(legacyName, "r_qrayEmissionBoost") == 0)
    {
        state.settings.emissionMapBoost = std::clamp(c->GetFloat(), 0.0f, 200.0f);
    }
    else if (std::strcmp(legacyName, "r_qrayTruelight") == 0)
    {
        state.settings.truelight = std::clamp(c->GetFloat(), 0.0f, 2.0f);
        outNeedDtal = true;
        outNeedStatic = true;
    }
    else if (std::strcmp(legacyName, "r_qrayUpscaler") == 0)
    {
        ApplyUpscalerEnumToSettings(inst, c->GetString(), state.settings);
    }
    else if (std::strcmp(legacyName, "r_qrayMinLuminance") == 0)
    {
        state.host.minLuminance = c->GetFloat();
        QrayScene_SetMinLuminanceLiveOverride(true);
    }
    else if (std::strcmp(legacyName, "r_qrayLightScale") == 0)
    {
        state.host.lightScale = std::max(0.0f, c->GetFloat());
    }
    else if (std::strcmp(legacyName, "r_qrayUseMapLights") == 0)
    {
        state.host.useMapLights = std::clamp(c->GetInteger(), -1, 1);
    }
    else if (std::strcmp(legacyName, "r_qrayLegacyFlares") == 0)
    {
        state.host.legacyFlares = c->GetBool();
    }
    else if (std::strcmp(legacyName, "r_qrayPhysics") == 0)
    {
        state.host.physicsEnable = c->GetBool();
    }
    else if (std::strcmp(legacyName, "r_qrayPhysicsObjects") == 0)
    {
        state.host.physicsObjects = c->GetBool();
    }
    else if (std::strcmp(legacyName, "s_qrayAudio") == 0)
    {
        state.host.audioEnable = c->GetBool();
        QrayAudio_RequestDeviceReset();
    }
    else if (std::strcmp(legacyName, "s_qrayHrtfProfile") == 0)
    {
        state.host.audioHrtf = c->GetString();
        QrayAudio_RequestDeviceReset();
    }
    else if (std::strcmp(legacyName, "s_qrayAcousticsMode") == 0)
    {
        state.host.audioAcoustics = std::clamp(c->GetInteger(), 0, 2);
    }
    else if (std::strcmp(legacyName, "s_qrayAcousticsOverride") == 0)
    {
        state.host.audioAcousticsOverride = c->GetBool();
    }
    else if (std::strcmp(legacyName, "s_qrayReverbGain") == 0)
    {
        state.host.audioReverbGain = std::clamp(c->GetFloat(), 0.0f, 1.0f);
    }
    else if (std::strcmp(legacyName, "s_qrayOcclusion") == 0)
    {
        state.host.audioOcclusion = std::clamp(c->GetFloat(), 0.0f, 1.0f);
    }
    else if (std::strcmp(legacyName, "s_qrayUnderwater") == 0)
    {
        state.host.audioUnderwater = c->GetBool();
    }
    else if (std::strcmp(legacyName, "s_qrayLoudnessNorm") == 0)
    {
        state.host.audioLoudnessNorm = c->GetBool();
    }

    c->ClearModified();
    return true;
}

const char *const kLegacyCvarNames[] = {
    "r_qrayNoTextures", "r_qrayExposureBias", "r_qrayTonemap", "r_qrayEmissionBoost",
    "r_qrayTruelight", "r_qrayUpscaler", "r_qrayMinLuminance", "r_qrayLightScale",
    "r_qrayUseMapLights", "r_qrayLegacyFlares", "r_qrayPhysics", "r_qrayPhysicsObjects", "s_qrayAudio",
    "s_qrayHrtfProfile", "s_qrayAcousticsMode", "s_qrayAcousticsOverride",
    "s_qrayReverbGain", "s_qrayOcclusion", "s_qrayUnderwater", "s_qrayLoudnessNorm",
};

void PrintSingleParamRow(const QrayParamDesc &desc, const idCVar *cvar,
                         const QrayRuntimeBridgeState &baselineState, bool verbose)
{
    if (!common || !cvar)
    {
        return;
    }
    const std::string curVal = cvar->GetString();
    std::string baseTag;
    if (g_hasMapBaseline && desc.formatValue)
    {
        const std::string baseVal = desc.formatValue(baselineState);
        if (baseVal != curVal)
        {
            baseTag = " [base=" + baseVal + "]";
        }
    }
    std::string rangeStr;
    if (desc.enumLabels && desc.enumLabels[0] != '\0')
    {
        rangeStr = std::string(" (") + desc.enumLabels + ")";
    }
    else if (desc.type == QrayParamType::Int || desc.type == QrayParamType::Float)
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), " [%.4g..%.4g]",
                      static_cast<double>(desc.minVal), static_cast<double>(desc.maxVal));
        rangeStr = buf;
    }

    if (verbose)
    {
        const std::string cfgTag = (desc.editorKey && desc.editorKey[0] != '\0')
                                       ? (std::string(" [cfg: ") + desc.editorKey + "]")
                                       : std::string();
        common->Printf("  %-32s = \"%s\"%s%s\n    %s%s\n",
                       desc.cvarName, curVal.c_str(), baseTag.c_str(), rangeStr.c_str(),
                       desc.description ? desc.description : "", cfgTag.c_str());
    }
    else
    {
        common->Printf("  %-32s = \"%s\"%s%s -- %s\n",
                       desc.cvarName, curVal.c_str(), baseTag.c_str(), rangeStr.c_str(),
                       desc.description ? desc.description : "");
    }
}

void PrintGroupParameters(QrayParamGroup group, const char *filterOpt = nullptr)
{
    if (!common)
    {
        return;
    }
    const auto &reg = GetQrayParamRegistry();
    const std::string filterLower = filterOpt ? LowerAsciiConsole(filterOpt) : std::string();
    size_t shown = 0u;
    for (size_t i = 0; i < reg.size(); ++i)
    {
        if (reg[i].group != group)
        {
            continue;
        }
        if (!filterLower.empty())
        {
            const std::string nameLow = LowerAsciiConsole(reg[i].cvarName);
            const std::string descLow = reg[i].description ? LowerAsciiConsole(reg[i].description) : "";
            if (nameLow.find(filterLower) == std::string::npos &&
                descLow.find(filterLower) == std::string::npos)
            {
                continue;
            }
        }
        PrintSingleParamRow(reg[i], g_paramCvars[i], g_mapBaseline, false);
        ++shown;
    }
    if (shown == 0u)
    {
        common->Printf("No matching parameters in group.\n");
    }
}

void HandleGroupCommand(QrayParamGroup group, const idCmdArgs &args)
{
    if (!common)
    {
        return;
    }
    QrayConsole_Init();
    const auto &metas = GetQrayParamGroupMetas();
    const QrayParamGroupMeta &meta = metas[static_cast<size_t>(group)];

    if (args.Argc() <= 1)
    {
        common->Printf("=== QuakeRay [%s] (%s) ===\n", meta.name, meta.summary);
        PrintGroupParameters(group);
        common->Printf("Tip: '%s <param> <value>' or set 'qray_<param> <value>' directly.\n",
                       meta.commandName);
        return;
    }

    const std::string paramToken = LowerAsciiConsole(args.Argv(1));
    std::string fullName = paramToken;
    if (fullName.rfind("qray_", 0) != 0)
    {
        fullName = "qray_" + paramToken;
    }

    const auto &reg = GetQrayParamRegistry();
    size_t matchIdx = reg.size();
    for (size_t i = 0; i < reg.size(); ++i)
    {
        if (reg[i].group == group &&
            (fullName == reg[i].cvarName || paramToken == reg[i].cvarName))
        {
            matchIdx = i;
            break;
        }
    }

    if (matchIdx >= reg.size())
    {
        common->Printf("Group [%s] matching '%s':\n", meta.name, args.Argv(1));
        PrintGroupParameters(group, args.Argv(1));
        return;
    }

    idCVar *cvar = g_paramCvars[matchIdx];
    if (args.Argc() == 2)
    {
        PrintSingleParamRow(reg[matchIdx], cvar, g_mapBaseline, true);
        return;
    }

    const std::string joined = args.Args(2);
    QrayRuntimeBridgeState testState;
    testState.settings = QrayScene_GetRuntime().settings;
    testState.sun = QrayScene_GetRuntime().sun;
    testState.host = ReadHostExtrasFromLegacyCvars();
    if (!reg[matchIdx].parseAndApply || !reg[matchIdx].parseAndApply(joined.c_str(), testState))
    {
        common->Printf("Invalid value '%s' for %s\n", joined.c_str(), reg[matchIdx].cvarName);
        return;
    }

    cvar->SetString(joined.c_str());
    cvar->SetModified();
    QrayScene_SyncSettings();
    common->Printf("%s = \"%s\"\n", reg[matchIdx].cvarName, cvar->GetString());
}

void CompleteGroupCommand(QrayParamGroup group, const idCmdArgs &args, void (*cb)(const char *s))
{
    for (const QrayParamDesc *d : GetQrayParamsInGroup(group))
    {
        const char *shortName = (std::strncmp(d->cvarName, "qray_", 5) == 0) ? (d->cvarName + 5) : d->cvarName;
        cb(va("%s %s", args.Argv(0), shortName));
    }
}

void Cmd_QrayHelp_f(const idCmdArgs &)
{
    if (!common)
    {
        return;
    }
    QrayConsole_Init();
    common->Printf("QuakeRay Console Commands & Grouped CVars (1:1 with editor):\n");
    common->Printf("  qray_groups                 List all 12 parameter groups\n");
    common->Printf("  qray_list [group|filter]    List CVars matching group or substring\n");
    common->Printf("  qray_reset [all|defaults|<group>|<cvar>]  Restore map baseline or SDK defaults\n");
    common->Printf("  qray_config <reload|diff|save [relpath]>  Manage config.cfg values\n");
    common->Printf("  qray_mat <list|info|set>    Live inspect/edit material properties\n");
    common->Printf("  qray_light <list|info|toggle|set>         Live inspect/edit scene lights\n");
    common->Printf("  qray_surface_group <list|set>             Toggle qray.lights.yaml surface groups\n");
    common->Printf("  qray_stats / qray_probe / qray_physics_stats / qray_audio\n");
    common->Printf("Group shorthand commands:\n");
    for (const QrayParamGroupMeta &m : GetQrayParamGroupMetas())
    {
        common->Printf("  %-18s (%s)\n", m.commandName, m.summary);
    }
}

void Cmd_QrayGroups_f(const idCmdArgs &)
{
    if (!common)
    {
        return;
    }
    QrayConsole_Init();
    const auto &reg = GetQrayParamRegistry();
    common->Printf("QuakeRay Parameter Groups (%zu total qray_* CVars):\n", reg.size());
    for (const QrayParamGroupMeta &m : GetQrayParamGroupMetas())
    {
        size_t total = 0u;
        size_t changed = 0u;
        for (size_t i = 0; i < reg.size(); ++i)
        {
            if (reg[i].group != m.group)
            {
                continue;
            }
            ++total;
            if (g_hasMapBaseline && reg[i].formatValue && g_paramCvars[i] &&
                reg[i].formatValue(g_mapBaseline) != g_paramCvars[i]->GetString())
            {
                ++changed;
            }
        }
        common->Printf("  %-13s cmd=%-18s count=%2zu changed=%2zu  %s\n",
                       m.name, m.commandName, total, changed, m.summary);
    }
}

void Cmd_QrayList_f(const idCmdArgs &args)
{
    if (!common)
    {
        return;
    }
    QrayConsole_Init();
    const char *filter = (args.Argc() >= 2) ? args.Argv(1) : "";
    if (const QrayParamGroupMeta *grp = FindQrayParamGroupByName(filter))
    {
        common->Printf("=== QuakeRay [%s] ===\n", grp->name);
        PrintGroupParameters(grp->group, (args.Argc() >= 3) ? args.Argv(2) : nullptr);
        return;
    }

    const std::string lowFilter = LowerAsciiConsole(filter);
    const auto &reg = GetQrayParamRegistry();
    size_t count = 0u;
    for (size_t i = 0; i < reg.size(); ++i)
    {
        const std::string nameLow = LowerAsciiConsole(reg[i].cvarName);
        const std::string descLow = reg[i].description ? LowerAsciiConsole(reg[i].description) : "";
        const std::string edLow = reg[i].editorKey ? LowerAsciiConsole(reg[i].editorKey) : "";
        if (!lowFilter.empty() &&
            nameLow.find(lowFilter) == std::string::npos &&
            descLow.find(lowFilter) == std::string::npos &&
            edLow.find(lowFilter) == std::string::npos)
        {
            continue;
        }
        PrintSingleParamRow(reg[i], g_paramCvars[i], g_mapBaseline, false);
        ++count;
    }
    common->Printf("Listed %zu QuakeRay parameter(s).\n", count);
}

void Cmd_QrayReset_f(const idCmdArgs &args)
{
    if (!common)
    {
        return;
    }
    QrayConsole_Init();
    const std::string target = (args.Argc() >= 2) ? LowerAsciiConsole(args.Argv(1)) : "all";
    const bool toSdkDefaults = (target == "defaults" || target == "sdk");
    const QrayRuntimeBridgeState &srcState =
        (toSdkDefaults || !g_hasMapBaseline) ? QrayRuntimeBridgeState{} : g_mapBaseline;
    const QrayParamGroupMeta *grpFilter = FindQrayParamGroupByName(target);
    const bool resetAll = (target == "all" || toSdkDefaults);

    const auto &reg = GetQrayParamRegistry();
    size_t resetCount = 0u;
    for (size_t i = 0; i < reg.size(); ++i)
    {
        const QrayParamDesc &d = reg[i];
        const bool match = resetAll ||
                           (grpFilter && d.group == grpFilter->group) ||
                           (target == d.cvarName) ||
                           (("qray_" + target) == d.cvarName);
        if (!match || !g_paramCvars[i] || !d.formatValue)
        {
            continue;
        }
        g_paramCvars[i]->SetString(d.formatValue(srcState).c_str());
        g_paramCvars[i]->SetModified();
        ++resetCount;
    }

    if (resetCount == 0u)
    {
        common->Printf("qray_reset: unknown target '%s' (use all, defaults, <group>, or <cvar>)\n",
                       target.c_str());
        return;
    }
    QrayScene_SyncSettings();
    common->Printf("qray_reset: restored %zu parameter(s) to %s.\n",
                   resetCount, (toSdkDefaults || !g_hasMapBaseline) ? "SDK defaults" : "map baseline");
}

void Cmd_QrayConfig_f(const idCmdArgs &args)
{
    if (!common)
    {
        return;
    }
    QrayConsole_Init();
    const std::string sub = (args.Argc() >= 2) ? LowerAsciiConsole(args.Argv(1)) : "diff";

    if (sub == "reload")
    {
        if (!QrayScene_HasLoadedWorld())
        {
            common->Printf("qray_config reload: no world loaded\n");
            return;
        }
        g_preLoadOverrides.clear();
        g_preLoadLegacyOverrides.clear();
        QrayScene_ReloadConfigAndSkyFromDisk();
        common->Printf("qray_config: reloaded config & sky for '%s'\n",
                       QrayScene_GetLoadedProcPath());
        return;
    }

    if (sub == "diff")
    {
        const auto &reg = GetQrayParamRegistry();
        size_t diffs = 0u;
        for (size_t i = 0; i < reg.size(); ++i)
        {
            if (!g_paramCvars[i] || !reg[i].formatValue)
            {
                continue;
            }
            const std::string cur = g_paramCvars[i]->GetString();
            const std::string base = reg[i].formatValue(g_mapBaseline);
            if (cur != base)
            {
                common->Printf("  %-32s : \"%s\" -> \"%s\"\n",
                               reg[i].cvarName, base.c_str(), cur.c_str());
                ++diffs;
            }
        }
        if (diffs == 0u)
        {
            common->Printf("qray_config diff: all parameters match map baseline.\n");
        }
        else
        {
            common->Printf("qray_config diff: %zu parameter(s) differ from baseline.\n", diffs);
        }
        return;
    }

    if (sub == "save")
    {
        if (!fileSystem)
        {
            common->Printf("qray_config save: filesystem unavailable\n");
            return;
        }
        std::string relPath = (args.Argc() >= 3) ? args.Argv(2) : "config.cfg";
        for (char &ch : relPath)
        {
            if (ch == '\\')
            {
                ch = '/';
            }
        }
        if (relPath.empty() || relPath[0] == '/' || relPath.find("..") != std::string::npos)
        {
            common->Printf("qray_config save: rejected unsafe relative path '%s'\n", relPath.c_str());
            return;
        }
        QrayScene_SyncSettings();
        const EditorSceneRuntime &rt = QrayScene_GetRuntime();
        const QrayHostExtras host = ReadHostExtrasFromLegacyCvars();
        const std::string text = SerializeEditorSettingsToConfigText(rt.settings, rt.sun, &host);
        const int written = fileSystem->WriteFile(relPath.c_str(), text.data(),
                                                  static_cast<int>(text.size()), "fs_savepath");
        if (written < 0)
        {
            common->Printf("qray_config save: failed writing '%s' under fs_savepath\n",
                           relPath.c_str());
        }
        else
        {
            common->Printf("qray_config save: wrote %d bytes to '%s' (fs_savepath)\n",
                           written, relPath.c_str());
        }
        return;
    }

    if (sub == "defaults")
    {
        g_preLoadOverrides.clear();
        g_preLoadLegacyOverrides.clear();
        QrayRuntimeBridgeState state;
        EditorSceneRuntime &rt = QrayScene_GetRuntime();
        state.settings = EditorRenderSettings{};
        state.sun = rt.sun;
        state.host = ReadHostExtrasFromLegacyCvars();
        if (QrayScene_HasLoadedWorld())
        {
            state.settings.skyType = rt.settings.skyType;
        }
        state.settings.clouds = false;
        state.settings.cirrusEnabled = false;
        state.settings.dtalDebug = 0;
        state.settings.dtalGroups = 0;
        state.settings.dtalSpacing = 32.0f;
        state.settings.ssdo = false;
        state.host.audioAcoustics = 2;
        state.settings.truelight = 1.0f;
        state.settings.emissionMapBoost = 30.0f;
        state.settings.emissionLightIntensity = 1.0f;
        state.settings.tonemapType = QR_TONEMAP_MODE_Q2RTX;
        state.settings.tonemapWhite = 20.0f;
        state.settings.tonemapChroma = 0.8f;
        state.settings.autoExposure = true;
        state.settings.exposureBias = 0.0f;
        state.settings.bloomEnabled = true;
        state.settings.bloomIntensity = 0.4f;
        state.settings.vignetteIntensity = 0.0f;
        state.settings.filmGrainIntensity = 0.0f;
        state.settings.chromaticAberration = 0.0f;
        state.settings.sharpenMode = 2;
        state.settings.sharpenStrength = 1.0f;
        state.settings.motionBlurEnabled = true;
        state.settings.restir = 1.0f;
        state.settings.giLevel = 1.0f;
        state.settings.finalGather = true;
        state.settings.lightShafts = true;
        state.settings.volumeType = 0;
        state.settings.godRays = false;
        ApplyD3LightingQualityPreset(D3QualityPreset::Balanced, state);
        QrInstance inst = QrayBackend_GetInstance();
        ApplyUpscalerEnumToSettings(inst, "fsr4_balanced", state.settings);
        const bool dtalChanged = (rt.settings.dtalGroups != state.settings.dtalGroups ||
                                  std::fabs(rt.settings.dtalSpacing - state.settings.dtalSpacing) > 1e-3f);
        rt.settings = state.settings;
        rt.sun = state.sun;
        g_secondBounceOverride = state.host.secondBounceOverride;
        if (idCVar *qp = FindCvar("r_qrayQualityPreset"))
        {
            qp->SetString("balanced");
            qp->ClearModified();
        }
        if (idCVar *cull = FindCvar("r_qrayDtalCullDist"))
        {
            cull->SetFloat(1004.0f);
            cull->ClearModified();
        }
        SetLegacyCvarQuietString("r_qrayUpscaler", DeriveUpscalerStringFromSettings(state.settings));
        SyncAllQrayCvarsFromState(state);
        PushStateToLegacyCvars(state, true);
        if (dtalChanged)
        {
            QrayScene_RebuildDtalAndLights(true);
        }
        common->Printf("qray_config defaults: restored 4K FSR4 Balanced defaults (restir=8, shadowRays=1, fgQuality=1, dtalGroups=0, dtalSpacing=32, dtalCull=1004, motionBlur=1, ssdo=0, audioAcoustics=2).\n");
        return;
    }

    common->Printf("Usage: qray_config <reload|defaults|diff|save [relpath]>\n");
}

void HandleQrayMatList(const EditorSceneRuntime &rt, const char *filter)
{
    const std::string low = filter ? LowerAsciiConsole(filter) : std::string();
    size_t count = 0u;
    for (size_t i = 0; i < rt.materials.Count(); ++i)
    {
        const std::string &name = rt.materials.NameAt(i);
        if (!low.empty() && LowerAsciiConsole(name).find(low) == std::string::npos)
        {
            continue;
        }
        const EditorMaterialParams &p = rt.materials.At(i);
        common->Printf("  %-44s en=%d base=%.2f rough=%.2f met=%.2f emis=%d(%.2f) light=%d(%.2f) mir=%d rstr=%d\n",
                       name.c_str(), p.enabled ? 1 : 0, p.baseFactor, p.roughnessOverride,
                       p.metalnessFactor, p.emissiveEnabled ? 1 : 0, p.emissiveFactor,
                       p.luma ? 1 : 0, p.lightBrightness, p.mirror ? 1 : 0, p.forceRasterize ? 1 : 0);
        if (++count >= 60u)
        {
            common->Printf("  ... (truncated after 60; pass a substring filter)\n");
            break;
        }
    }
    common->Printf("Total listed: %zu / %zu materials\n", count, rt.materials.Count());
}

void Cmd_QrayMat_f(const idCmdArgs &args)
{
    if (!common)
    {
        return;
    }
    if (!QrayScene_HasLoadedWorld())
    {
        common->Printf("qray_mat: no world loaded\n");
        return;
    }
    EditorSceneRuntime &rt = QrayScene_GetRuntime();
    const std::string sub = (args.Argc() >= 2) ? LowerAsciiConsole(args.Argv(1)) : "list";
    if (sub == "list")
    {
        HandleQrayMatList(rt, (args.Argc() >= 3) ? args.Argv(2) : nullptr);
        return;
    }
    if ((sub == "info" && args.Argc() < 3) || (sub == "set" && args.Argc() < 5) ||
        (sub != "info" && sub != "set"))
    {
        common->Printf("Usage: qray_mat <list [filter]|info <name>|set <name> <field> <value>>\n");
        return;
    }

    const std::string norm = NormalizeEditorAssetPath(args.Argv(2));
    const int32_t idx = rt.materials.IndexOf(norm);
    if (idx < 0)
    {
        common->Printf("qray_mat: material '%s' not found in scene table\n", norm.c_str());
        return;
    }
    EditorMaterialParams &p = rt.materials.At(static_cast<size_t>(idx));
    if (sub == "info")
    {
        common->Printf("Material '%s': enabled=%d base=%.3f rough=%.3f met=%.3f emis=%d factor=%.3f luma=%d is_light=%d light_bright=%.3f mirror=%d force_raster=%d bump=%.2f\n",
                       norm.c_str(), p.enabled ? 1 : 0, p.baseFactor, p.roughnessOverride,
                       p.metalnessFactor, p.emissiveEnabled ? 1 : 0, p.emissiveFactor,
                       p.luma ? 1 : 0, p.luma ? 1 : 0, p.lightBrightness, p.mirror ? 1 : 0,
                       p.forceRasterize ? 1 : 0, p.bumpScale);
        return;
    }

    const std::string field = LowerAsciiConsole(args.Argv(3));
    const float val = std::strtof(args.Argv(4), nullptr);
    const bool bVal = (std::strtof(args.Argv(4), nullptr) != 0.0f) ||
                      (LowerAsciiConsole(args.Argv(4)) == "true");
    bool matched = true;
    bool needStatic = false;
    if (field == "enabled") { p.enabled = bVal; needStatic = true; }
    else if (field == "base_factor") { p.baseFactor = std::clamp(val, 0.0f, 16.0f); needStatic = true; }
    else if (field == "roughness" || field == "roughness_override") { p.roughnessOverride = std::clamp(val, -1.0f, 1.0f); needStatic = true; }
    else if (field == "metallic" || field == "metalness") { p.metalnessFactor = std::clamp(val, 0.0f, 1.0f); needStatic = true; }
    else if (field == "emissive_enabled") { p.emissiveEnabled = bVal; needStatic = true; }
    else if (field == "emissive_factor") { p.emissiveFactor = std::clamp(val, 0.0f, 100.0f); needStatic = true; }
    else if (field == "luma" || field == "is_light") { p.luma = bVal; needStatic = true; }
    else if (field == "light_brightness") { p.lightBrightness = std::clamp(val, 0.0f, 100.0f); }
    else if (field == "mirror") { p.mirror = bVal; needStatic = true; }
    else if (field == "force_rasterize") { p.forceRasterize = bVal; needStatic = true; }
    else if (field == "bump_scale") { p.bumpScale = std::clamp(val, 0.0f, 10.0f); needStatic = true; }
    else { matched = false; }

    if (!matched)
    {
        common->Printf("qray_mat set: unknown field '%s'\n", field.c_str());
        return;
    }
    QrayScene_RebuildDtalAndLights(needStatic);
    common->Printf("qray_mat: updated '%s'.%s -> %s\n", norm.c_str(), field.c_str(), args.Argv(4));
}

void Cmd_QrayLight_f(const idCmdArgs &args)
{
    if (!common || !QrayScene_HasLoadedWorld())
    {
        if (common)
        {
            common->Printf("qray_light: no world loaded\n");
        }
        return;
    }
    EditorSceneRuntime &rt = QrayScene_GetRuntime();
    const std::string sub = (args.Argc() >= 2) ? LowerAsciiConsole(args.Argv(1)) : "list";
    if (sub == "list")
    {
        common->Printf("Custom authored lights (%zu):\n", rt.customLights.size());
        for (size_t i = 0; i < rt.customLights.size(); ++i)
        {
            const EditorLight &l = rt.customLights[i];
            common->Printf("  [%zu] en=%d pos=(%.1f,%.1f,%.1f) int=%.2f r=%.2f col=(%.2f,%.2f,%.2f)\n",
                           i, l.enabled ? 1 : 0, l.position[0], l.position[1], l.position[2],
                           l.intensity, l.radius, l.color[0], l.color[1], l.color[2]);
        }
        return;
    }

    if (args.Argc() < 3)
    {
        common->Printf("Usage: qray_light <list|info <idx>|toggle <idx>|set <idx> <brightness|radius|enabled> <val>>\n");
        return;
    }
    const size_t idx = static_cast<size_t>(std::max(0, std::atoi(args.Argv(2))));
    if (idx >= rt.customLights.size())
    {
        common->Printf("qray_light: index %zu out of range (0..%zu)\n",
                       idx, rt.customLights.empty() ? 0 : (rt.customLights.size() - 1));
        return;
    }
    EditorLight &l = rt.customLights[idx];
    if (sub == "info")
    {
        common->Printf("Light[%zu]: en=%d spot=%d pos=(%.1f,%.1f,%.1f) int=%.2f radius=%.2f col=(%.2f,%.2f,%.2f)\n",
                       idx, l.enabled ? 1 : 0, l.spot ? 1 : 0,
                       l.position[0], l.position[1], l.position[2],
                       l.intensity, l.radius, l.color[0], l.color[1], l.color[2]);
    }
    else if (sub == "toggle")
    {
        l.enabled = !l.enabled;
        common->Printf("qray_light[%zu].enabled = %d\n", idx, l.enabled ? 1 : 0);
    }
    else if (sub == "set" && args.Argc() >= 5)
    {
        const std::string field = LowerAsciiConsole(args.Argv(3));
        const float val = std::strtof(args.Argv(4), nullptr);
        if (field == "brightness" || field == "intensity")
        {
            SetEditorLightIntensity(l, std::max(0.0f, val));
        }
        else if (field == "radius")
        {
            l.radius = std::clamp(val, 0.1f, 50.0f);
        }
        else if (field == "enabled")
        {
            l.enabled = (val != 0.0f);
        }
        else
        {
            common->Printf("qray_light set: unknown field '%s'\n", field.c_str());
        }
    }
}

void Cmd_QraySurfaceGroup_f(const idCmdArgs &args)
{
    if (!common || !QrayScene_HasLoadedWorld())
    {
        if (common)
        {
            common->Printf("qray_surface_group: no world loaded\n");
        }
        return;
    }
    EditorSceneRuntime &rt = QrayScene_GetRuntime();
    const std::string sub = (args.Argc() >= 2) ? LowerAsciiConsole(args.Argv(1)) : "list";
    if (sub == "list")
    {
        common->Printf("Surface groups (%zu) & overrides (%zu):\n",
                       rt.surfaceState.groups.size(), rt.surfaceState.overrides.size());
        for (const EditorSurfaceGroup &g : rt.surfaceState.groups)
        {
            common->Printf("  %-28s enabled=%d dtal=%d\n",
                           g.name.c_str(), g.enabled ? 1 : 0, g.allowDtal ? 1 : 0);
        }
        return;
    }
    if (sub != "set" || args.Argc() < 5)
    {
        common->Printf("Usage: qray_surface_group <list|set <group> <enabled|dtal> <0|1>>\n");
        return;
    }
    const int32_t grpIdx = FindEditorSurfaceGroupIndex(rt.surfaceState, args.Argv(2));
    if (grpIdx < 0)
    {
        common->Printf("qray_surface_group: unknown group '%s'\n", args.Argv(2));
        return;
    }
    EditorSurfaceGroup &g = rt.surfaceState.groups[static_cast<size_t>(grpIdx)];
    const std::string field = LowerAsciiConsole(args.Argv(3));
    const bool val = (std::atoi(args.Argv(4)) != 0);
    if (field == "enabled")
    {
        g.enabled = val;
    }
    else if (field == "dtal")
    {
        g.allowDtal = val;
    }
    else
    {
        common->Printf("qray_surface_group: unknown field '%s' (expected enabled or dtal)\n",
                       field.c_str());
        return;
    }
    rt.RebuildSurfaceMask();
    QrayScene_RebuildDtalAndLights(true);
    common->Printf("qray_surface_group '%s'.%s = %d\n", g.name.c_str(), field.c_str(), val ? 1 : 0);
}

#define DEFINE_GROUP_CMD(Suffix, GroupEnum) \
    void Cmd_Group_##Suffix(const idCmdArgs &args) { HandleGroupCommand(QrayParamGroup::GroupEnum, args); } \
    void Comp_Group_##Suffix(const idCmdArgs &args, void (*cb)(const char *)) { CompleteGroupCommand(QrayParamGroup::GroupEnum, args, cb); }

DEFINE_GROUP_CMD(Lighting, Lighting)
DEFINE_GROUP_CMD(Gi, Gi)
DEFINE_GROUP_CMD(Dtal, Dtal)
DEFINE_GROUP_CMD(Sky, Sky)
DEFINE_GROUP_CMD(Volumetrics, Volumetrics)
DEFINE_GROUP_CMD(Tonemap, Tonemap)
DEFINE_GROUP_CMD(Upscale, Upscale)
DEFINE_GROUP_CMD(PostFx, PostFx)
DEFINE_GROUP_CMD(Water, Water)
DEFINE_GROUP_CMD(Materials, Materials)
DEFINE_GROUP_CMD(Physics, Physics)
DEFINE_GROUP_CMD(Debug, Debug)

void ArgCompletion_GroupNames(const idCmdArgs &args, void (*callback)(const char *s))
{
    for (const QrayParamGroupMeta &m : GetQrayParamGroupMetas())
    {
        callback(va("%s %s", args.Argv(0), m.name));
    }
}

void ArgCompletion_ConfigSub(const idCmdArgs &args, void (*callback)(const char *s))
{
    callback(va("%s reload", args.Argv(0)));
    callback(va("%s defaults", args.Argv(0)));
    callback(va("%s diff", args.Argv(0)));
    callback(va("%s save", args.Argv(0)));
}

void RegisterAllGroupCommands()
{
    if (!cmdSystem)
    {
        return;
    }
    cmdSystem->AddCommand("qray_help", Cmd_QrayHelp_f, CMD_FL_RENDERER,
                          "print QuakeRay console commands and parameter groups");
    cmdSystem->AddCommand("qray_groups", Cmd_QrayGroups_f, CMD_FL_RENDERER,
                          "list all QuakeRay parameter groups");
    cmdSystem->AddCommand("qray_list", Cmd_QrayList_f, CMD_FL_RENDERER,
                          "list QuakeRay qray_* CVars by group or substring filter",
                          ArgCompletion_GroupNames);
    cmdSystem->AddCommand("qray_reset", Cmd_QrayReset_f, CMD_FL_RENDERER,
                          "reset QuakeRay settings (all, defaults, <group>, or <cvar>)",
                          ArgCompletion_GroupNames);
    cmdSystem->AddCommand("qray_config", Cmd_QrayConfig_f, CMD_FL_RENDERER,
                          "manage QuakeRay config.cfg (reload|defaults|diff|save)",
                          ArgCompletion_ConfigSub);
    cmdSystem->AddCommand("qray_mat", Cmd_QrayMat_f, CMD_FL_RENDERER,
                          "inspect or live-edit QuakeRay material overrides");
    cmdSystem->AddCommand("qray_light", Cmd_QrayLight_f, CMD_FL_RENDERER,
                          "inspect or live-edit QuakeRay authored scene lights");
    cmdSystem->AddCommand("qray_surface_group", Cmd_QraySurfaceGroup_f, CMD_FL_RENDERER,
                          "list or toggle qray.lights.yaml surface groups");

    cmdSystem->AddCommand("qray_lighting", Cmd_Group_Lighting, CMD_FL_RENDERER,
                          "view or set QuakeRay direct lighting / ReSTIR CVars", Comp_Group_Lighting);
    cmdSystem->AddCommand("qray_gi", Cmd_Group_Gi, CMD_FL_RENDERER,
                          "view or set QuakeRay GI & denoiser CVars", Comp_Group_Gi);
    cmdSystem->AddCommand("qray_dtal", Cmd_Group_Dtal, CMD_FL_RENDERER,
                          "view or set QuakeRay DTAL area light CVars", Comp_Group_Dtal);
    cmdSystem->AddCommand("qray_atmosphere", Cmd_Group_Sky, CMD_FL_RENDERER,
                          "view or set QuakeRay sky, sun, clouds & space CVars", Comp_Group_Sky);
    cmdSystem->AddCommand("qray_volumetrics", Cmd_Group_Volumetrics, CMD_FL_RENDERER,
                          "view or set QuakeRay volumetrics, fog & light shaft CVars", Comp_Group_Volumetrics);
    cmdSystem->AddCommand("qray_tonemapping", Cmd_Group_Tonemap, CMD_FL_RENDERER,
                          "view or set QuakeRay tonemapping & HDR display CVars", Comp_Group_Tonemap);
    cmdSystem->AddCommand("qray_upscale", Cmd_Group_Upscale, CMD_FL_RENDERER,
                          "view or set QuakeRay FSR4/FSR3/DLSS & render scale CVars", Comp_Group_Upscale);
    cmdSystem->AddCommand("qray_postfx", Cmd_Group_PostFx, CMD_FL_RENDERER,
                          "view or set QuakeRay post-processing CVars", Comp_Group_PostFx);
    cmdSystem->AddCommand("qray_water", Cmd_Group_Water, CMD_FL_RENDERER,
                          "view or set QuakeRay water & caustics CVars", Comp_Group_Water);
    cmdSystem->AddCommand("qray_materials", Cmd_Group_Materials, CMD_FL_RENDERER,
                          "view or set QuakeRay material boost & normal strength CVars", Comp_Group_Materials);
    cmdSystem->AddCommand("qray_physics_cfg", Cmd_Group_Physics, CMD_FL_RENDERER,
                          "view or set QuakeRay physics, wireframe colliders & audio CVars", Comp_Group_Physics);
    cmdSystem->AddCommand("qray_debug", Cmd_Group_Debug, CMD_FL_RENDERER,
                          "view or set QuakeRay debug CVars (no_textures, pause_world)", Comp_Group_Debug);
}

} // namespace

idCVar r_qrayQualityPreset(
    "r_qrayQualityPreset", "balanced", CVAR_RENDERER | CVAR_ARCHIVE,
    "Runtime lighting quality preset: high, balanced, performance, custom (never modifies level YAML)");

void QrayConsole_Init(void)
{
    if (g_initialized)
    {
        return;
    }
    const auto &reg = GetQrayParamRegistry();
    g_paramCvars.assign(reg.size(), nullptr);
    for (size_t i = 0; i < reg.size(); ++i)
    {
        RegisterSingleParamCvar(i, reg[i]);
    }
    RegisterAllGroupCommands();
    g_initialized = true;
}

void QrayConsole_CapturePreLoadOverrides(void)
{
    if (g_preLoadCaptured)
    {
        return;
    }
    QrayConsole_Init();
    g_preLoadOverrides.clear();
    g_preLoadLegacyOverrides.clear();

    const auto &reg = GetQrayParamRegistry();
    for (size_t i = 0; i < reg.size(); ++i)
    {
        idCVar *c = g_paramCvars[i];
        if (c && c->IsModified())
        {
            g_preLoadOverrides.emplace_back(i, std::string(c->GetString()));
        }
    }
    for (const char *legacyName : kLegacyCvarNames)
    {
        if (idCVar *c = FindCvar(legacyName); c && c->IsModified())
        {
            g_preLoadLegacyOverrides.emplace_back(std::string(legacyName), std::string(c->GetString()));
        }
    }
    g_preLoadCaptured = true;
}

void QrayConsole_SyncCvarsFromRuntime(EditorSceneRuntime &runtime, bool applyPreLoadOverrides)
{
    QrayConsole_Init();

    QrayRuntimeBridgeState state;
    state.settings = runtime.settings;
    state.sun = runtime.sun;
    state.host = ReadHostExtrasFromLegacyCvars();
    g_mapBaseline = state;
    g_hasMapBaseline = true;

    bool dummyDtal = false;
    bool dummyStatic = false;
    bool upscalerOverridden = false;
    if (applyPreLoadOverrides)
    {
        const auto &reg = GetQrayParamRegistry();
        for (const auto &ov : g_preLoadOverrides)
        {
            if (ov.first < reg.size() && reg[ov.first].parseAndApply)
            {
                reg[ov.first].parseAndApply(ov.second.c_str(), state);
                if (std::strcmp(reg[ov.first].cvarName, "qray_min_luminance") == 0)
                {
                    QrayScene_SetMinLuminanceLiveOverride(true);
                }
                if (std::strcmp(reg[ov.first].cvarName, "qray_upscale_fsr4") == 0 ||
                    std::strcmp(reg[ov.first].cvarName, "qray_upscale_fsr31") == 0 ||
                    std::strcmp(reg[ov.first].cvarName, "qray_upscale_dlss") == 0)
                {
                    upscalerOverridden = true;
                }
            }
        }
        QrInstance inst = QrayBackend_GetInstance();
        for (const auto &lov : g_preLoadLegacyOverrides)
        {
            if (idCVar *c = FindCvar(lov.first.c_str()))
            {
                c->SetString(lov.second.c_str());
                c->SetModified();
                ApplyLegacyCvarChange(lov.first.c_str(), inst, state, dummyDtal, dummyStatic);
                if (lov.first == "r_qrayUpscaler")
                {
                    upscalerOverridden = true;
                }
            }
        }
        runtime.settings = state.settings;
        runtime.sun = state.sun;
    }

    D3QualityPreset activePreset = D3QualityPreset::Custom;
    if (ParseD3QualityPresetName(r_qrayQualityPreset.GetString(), activePreset) &&
        activePreset != D3QualityPreset::Custom)
    {
        ApplyD3LightingQualityPreset(activePreset, state);
        if (!upscalerOverridden &&
            (activePreset == D3QualityPreset::Balanced ||
             activePreset == D3QualityPreset::Performance))
        {
            if (QrInstance inst = QrayBackend_GetInstance())
            {
                ApplyUpscalerEnumToSettings(inst, r_qrayUpscaler.GetString(), state.settings);
            }
        }
        runtime.settings = state.settings;
        runtime.sun = state.sun;
        r_qrayQualityPreset.ClearModified();
    }

    g_debugDrawFlags = state.host.debugDrawFlags;
    g_secondBounceOverride = state.host.secondBounceOverride;

    const bool syncLegacyUpscaler =
        QrayScene_HasAuthoredConfig() && activePreset == D3QualityPreset::Custom &&
        !upscalerOverridden;
    SyncAllQrayCvarsFromState(state);
    PushStateToLegacyCvars(state, syncLegacyUpscaler);
}

void QrayConsole_SyncModifiedCvarsToRuntime(EditorSceneRuntime &runtime, QrInstance inst)
{
    if (!g_initialized)
    {
        QrayConsole_Init();
    }

    QrayRuntimeBridgeState state;
    state.settings = runtime.settings;
    state.sun = runtime.sun;
    state.host = ReadHostExtrasFromLegacyCvars();

    bool anyChanged = false;
    bool needDtalRebuild = false;
    bool needStaticRebuild = false;
    bool upscalerChanged = false;
    bool presetAppliedThisFrame = false;

    if (r_qrayQualityPreset.IsModified())
    {
        D3QualityPreset preset = D3QualityPreset::Custom;
        const bool parsed = ParseD3QualityPresetName(r_qrayQualityPreset.GetString(), preset);
        r_qrayQualityPreset.ClearModified();
        if (!parsed)
        {
            if (common)
            {
                common->Warning("QuakeRay: invalid r_qrayQualityPreset '%s' (expected high, balanced, performance, custom)\n",
                                r_qrayQualityPreset.GetString());
            }
            r_qrayQualityPreset.SetString("custom");
            r_qrayQualityPreset.ClearModified();
        }
        else if (preset != D3QualityPreset::Custom)
        {
            const int32_t prevDtalGroups = state.settings.dtalGroups;
            if (ApplyD3LightingQualityPreset(preset, state))
            {
                anyChanged = true;
                presetAppliedThisFrame = true;
                RemovePresetParamPreLoadOverrides();
                if (state.settings.dtalGroups != prevDtalGroups)
                {
                    needDtalRebuild = true;
                }
                r_qrayQualityPreset.SetString(D3QualityPresetToString(preset));
                r_qrayQualityPreset.ClearModified();
                if (common)
                {
                    common->Printf("QuakeRay: lighting quality preset '%s' applied (candidates=%.0f shadowRays=%u secondBounce=%d)\n",
                                   D3QualityPresetToString(preset),
                                   state.settings.restirCandidates,
                                   state.settings.shadowRays,
                                   state.host.secondBounceOverride);
                }
            }
        }
    }

    for (const char *legacyName : kLegacyCvarNames)
    {
        if (ApplyLegacyCvarChange(legacyName, inst, state, needDtalRebuild, needStaticRebuild))
        {
            anyChanged = true;
            if (idCVar *lc = FindCvar(legacyName))
            {
                UpsertPreLoadLegacyOverride(legacyName, lc->GetString());
            }
            if (std::strcmp(legacyName, "r_qrayUpscaler") == 0)
            {
                upscalerChanged = true;
            }
        }
    }

    const auto &reg = GetQrayParamRegistry();
    for (size_t i = 0; i < reg.size(); ++i)
    {
        idCVar *c = g_paramCvars[i];
        if (!c || !c->IsModified())
        {
            continue;
        }
        const QrayParamDesc &desc = reg[i];
        if (desc.parseAndApply && desc.parseAndApply(c->GetString(), state))
        {
            anyChanged = true;
            UpsertPreLoadOverride(i, c->GetString());
            needDtalRebuild = needDtalRebuild || desc.needsDtalRebuild;
            needStaticRebuild = needStaticRebuild || desc.needsStaticRebuild;
            if (std::strcmp(desc.cvarName, "qray_min_luminance") == 0)
            {
                QrayScene_SetMinLuminanceLiveOverride(true);
            }
            if (std::strcmp(desc.cvarName, "qray_audio_enable") == 0 ||
                std::strcmp(desc.cvarName, "qray_audio_hrtf") == 0)
            {
                QrayAudio_RequestDeviceReset();
            }
            if (std::strcmp(desc.cvarName, "qray_upscale_fsr4") == 0 ||
                std::strcmp(desc.cvarName, "qray_upscale_fsr31") == 0 ||
                std::strcmp(desc.cvarName, "qray_upscale_dlss") == 0)
            {
                upscalerChanged = true;
            }
            if (!presetAppliedThisFrame && IsD3QualityPresetParamName(desc.cvarName))
            {
                r_qrayQualityPreset.SetString("custom");
                r_qrayQualityPreset.ClearModified();
            }
        }
        else if (common)
        {
            common->Warning("QuakeRay: invalid value '%s' for %s\n", c->GetString(), desc.cvarName);
        }
        c->ClearModified();
    }

    if (!anyChanged)
    {
        return;
    }

    runtime.settings = state.settings;
    runtime.sun = state.sun;
    g_debugDrawFlags = state.host.debugDrawFlags;
    g_secondBounceOverride = state.host.secondBounceOverride;
    SyncAllQrayCvarsFromState(state);
    PushStateToLegacyCvars(state, upscalerChanged);

    if (needDtalRebuild || needStaticRebuild)
    {
        QrayScene_RebuildDtalAndLights(needStaticRebuild);
    }
}

uint32_t QrayConsole_GetDebugDrawFlags(void)
{
    return g_debugDrawFlags;
}

int32_t QrayConsole_GetSecondBounceOverride(void)
{
    return g_secondBounceOverride;
}
