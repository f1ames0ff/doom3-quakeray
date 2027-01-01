#pragma once

#include <EditorSession.h>
#include <EditorSettings.h>
#include <Scene.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

enum class QrayParamGroup : uint8_t
{
    Lighting = 0,
    Gi = 1,
    Dtal = 2,
    Sky = 3,
    Volumetrics = 4,
    Tonemap = 5,
    Upscale = 6,
    PostFx = 7,
    Water = 8,
    Materials = 9,
    Physics = 10,
    Debug = 11,
    Count = 12,
};

enum class QrayParamType : uint8_t
{
    Bool = 0,
    Int = 1,
    Float = 2,
    Vec3Color = 3, // Accepts 0..1 or 0..255 inputs; displays in 0..255 matching config.cfg
    Vec3Raw = 4,   // Raw float triplet (e.g. grade_lift, light_shafts_emissive)
    Enum = 5,      // Int enum with named aliases (e.g. qray_tonemap, qray_sky_type)
    String = 6,
};

struct QrayHostExtras
{
    float lightScale = 1.0f;
    int32_t useMapLights = -1;
    float minLuminance = -1.0f;
    bool legacyFlares = false;
    bool physicsEnable = true;
    bool physicsObjects = true;
    bool physicsCollisionBoxes = false;
    bool audioEnable = true;
    std::string audioHrtf = "neutral";
    int32_t audioAcoustics = 2;
    bool audioAcousticsOverride = true;
    float audioReverbGain = 0.35f;
    float audioOcclusion = 1.0f;
    bool audioUnderwater = true;
    bool audioLoudnessNorm = true;
    std::array<float, 3> smokeWindDir = { 0.45f, 0.20f, 0.87f };
    uint32_t debugDrawFlags = 0u;
    int32_t secondBounceOverride = -1;

    bool operator==(const QrayHostExtras &) const = default;
};

struct QrayRuntimeBridgeState
{
    EditorRenderSettings settings;
    EditorSunState sun;
    QrayHostExtras host;
};

struct QrayParamGroupMeta
{
    QrayParamGroup group = QrayParamGroup::Lighting;
    const char *name = "";
    const char *commandName = "";
    const char *summary = "";
};

struct QrayParamDesc
{
    const char *cvarName = nullptr;
    const char *editorKey = nullptr;
    QrayParamGroup group = QrayParamGroup::Lighting;
    QrayParamType type = QrayParamType::Float;
    float minVal = 0.0f;
    float maxVal = 0.0f;
    const char *enumLabels = nullptr; // Comma-separated ordered labels (index 0,1,...)
    const char *description = nullptr;
    bool needsDtalRebuild = false;
    bool needsStaticRebuild = false;
    std::string (*formatValue)(const QrayRuntimeBridgeState &state) = nullptr;
    bool (*parseAndApply)(const char *text, QrayRuntimeBridgeState &state) = nullptr;
};

const std::vector<QrayParamGroupMeta> &GetQrayParamGroupMetas();
const QrayParamGroupMeta *FindQrayParamGroupByName(std::string_view name);
const std::vector<QrayParamDesc> &GetQrayParamRegistry();
const QrayParamDesc *FindQrayParamByName(std::string_view name);
std::vector<const QrayParamDesc *> GetQrayParamsInGroup(QrayParamGroup group);

std::string FormatQrayParamDefaultValue(const QrayParamDesc &desc);
bool ValuesEqualForQrayParam(const QrayParamDesc &desc, const QrayRuntimeBridgeState &a,
                             const QrayRuntimeBridgeState &b);

// Parses and formats QrDebugDrawFlagBits expressions (e.g. "spec_history_len+spec_gradient").
uint32_t ParseQrayDebugDrawFlags(const char *text, bool &outValid);
std::string FormatQrayDebugDrawFlags(uint32_t flags);

// Serializes settings into QuakeRay editor config.cfg format (`rt_*` keys).
std::string SerializeEditorSettingsToConfigText(const EditorRenderSettings &settings,
                                                const EditorSunState &sun,
                                                const QrayHostExtras *host = nullptr);

// Applies editor-key (`rt_*`) config lines through the registry's own parsers (covers keys
// such as rt_sky_godrays_quality, rt_fog_* and rt_light_shafts_* not handled by ApplyEditorConfigText).
int ApplyD3ParamRegistryConfigText(const std::string &cfgText,
                                   EditorRenderSettings &settings,
                                   EditorSunState &sun);

// Remaps stale surface override ordinals in `qray.lights.yaml` by matching `<tex>` prefix and
// `@<x>_<y>_<z>` world center against rebuilt static islands in `scene`.
size_t RemapD3SurfaceOverridesByCoordinate(const EditorScene &scene,
                                           EditorSurfaceLevelState &surfaceState,
                                           float maxDistUnits = 2.5f);

// Resolves `qray.lights.yaml` surface override flags near a dynamic surface centroid.
bool ResolveD3SurfaceOverrideAtPosition(const EditorSurfaceLevelState &surfaceState,
                                        const std::string &normMatName,
                                        const float worldPos[3], float maxDistUnits,
                                        bool &outRenderEnabled, bool &outDtalEnabled);

struct D3IndexedSurfaceOverride
{
    float pos[3] = { 0.0f, 0.0f, 0.0f };
    bool renderEnabled = true;
    bool dtalEnabled = true;
};
using D3SurfaceOverrideIndex =
    std::unordered_map<std::string, std::vector<D3IndexedSurfaceOverride>>;

void BuildD3SurfaceOverrideIndex(const EditorSurfaceLevelState &surfaceState,
                                 D3SurfaceOverrideIndex &outIndex);
bool ResolveD3SurfaceOverrideIndexed(const D3SurfaceOverrideIndex &index,
                                     const std::string &normMatName,
                                     const float worldPos[3], float maxDistUnits,
                                     bool &outRenderEnabled, bool &outDtalEnabled);

// Runtime-only lighting quality presets (never modify level YAML).
enum class D3QualityPreset : uint8_t
{
    Custom = 0,
    High = 1,
    Balanced = 2,
    Performance = 3,
};

bool ParseD3QualityPresetName(const char *text, D3QualityPreset &outPreset);
const char *D3QualityPresetToString(D3QualityPreset preset);
bool ApplyD3LightingQualityPreset(D3QualityPreset preset, QrayRuntimeBridgeState &state);
bool IsD3QualityPresetParamName(const char *paramName);
