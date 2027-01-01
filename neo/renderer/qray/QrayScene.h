#ifndef __QRAY_SCENE_H__
#define __QRAY_SCENE_H__

#include <cstdint>
#include <string>
#include <vector>

class idCVar;
class idRenderWorldLocal;
class EditorSceneRuntime;
class EditorAssetSource;
class EditorMaterialsDocument;
struct EditorCameraBasis;
struct EditorEmissiveLight;
struct EditorLight;
struct EditorMaterialParams;
struct D3CullingStats;
struct D3MapLightSpawnDesc;
struct viewDef_s;
typedef struct QrInstance_T *QrInstance;

extern idCVar r_qrayUpscaler;
extern idCVar r_qrayExposureBias;
extern idCVar r_qrayTonemap;
extern idCVar r_qrayMinLuminance;
extern idCVar r_qrayEmissionBoost;
extern idCVar r_qrayTruelight;
extern idCVar r_qrayPortalCullStatic;
extern idCVar r_qrayDtalCullDist;
extern idCVar r_qrayDtalMaxReach;
extern idCVar r_qrayLightCullDist;
extern idCVar r_qrayOverlayCullDist;
extern idCVar r_qrayMaterialsPath;
extern idCVar r_qrayLightsPath;
extern idCVar r_qrayModelsPath;
extern idCVar r_qrayConfigPath;

float QrayScene_GetMinLuminance(void);
bool QrayScene_HasCustomMinLuminance(float *outValue);
const char *QrayScene_GetTonemapName(void);
const char *QrayScene_GetTonemapMenuLabel(void);
void QrayScene_StepTonemapMenu(int dir);
int QrayScene_QueryCameraMediaType(const float eyePosQu[3]);
int QrayScene_QueryPointLiquidKind(const float posQu[3], float *outSurfaceZ = nullptr);

// Static world scene bridge (shared EditorSceneRuntime static pipeline between dhewm3 and editor).
void QrayScene_OnWorldLoaded(const idRenderWorldLocal *world, const char *procFilename);
void QrayScene_OnWorldFreed(const idRenderWorldLocal *world);
void QrayScene_OnEndLevelLoad(const idRenderWorldLocal *world);
void QrayScene_OnPostSpawnPrewarm(const idRenderWorldLocal *world);
void QrayScene_EnsureGpuUploaded(void);
void QrayScene_DestroyGpuResources(void);
void QrayScene_SyncSettings(void);
bool QrayScene_IsUploading(void);
bool QrayScene_IsWorldReady(const idRenderWorldLocal *world);
bool QrayScene_HasLoadedWorld(void);
bool QrayScene_HasAuthoredStandardLights(void);
bool QrayScene_HasAuthoredSky(void);
bool QrayScene_HasActiveSun(void);
bool QrayScene_MatchesStaticMapLightOrigin(const float pos[3], float toleranceUnits);
const std::vector<D3MapLightSpawnDesc> &QrayScene_GetMapLightSpawnDescs(void);
const EditorLight *QrayScene_FindAuthoredLightByEntityName(const std::string &entityName);
bool QrayScene_MaterialUsesAuthoredDtal(const std::string &normName);
bool QrayScene_GetAuthoredMaterialOverride(const std::string &normName,
                                           EditorMaterialParams &outParams);
bool QrayScene_IsBakedStaticEntity(const class idRenderEntityLocal *entDef);
bool QrayScene_IsBakedStaticModel(const char *modelName, const float origin[3], const float axis9[9]);
bool QrayScene_ResolveDynamicSurfaceOverride(const std::string &normName,
                                            const float worldCentroid[3],
                                            bool &outRenderEnabled,
                                            bool &outDtalEnabled);
void QrayScene_RebuildDtalAndLights(bool rebuildStaticGeometry = false);
void QrayScene_ReloadConfigAndSkyFromDisk(void);
bool QrayScene_CreateSkyCubemap(QrInstance inst);
void QrayScene_DestroySkyCubemap(QrInstance inst);
bool QrayScene_HasSkyCubemap(void);
uint32_t QrayScene_GetSkyCubemap(void);
uint32_t QrayScene_GetSkyCubemapSize(void);
bool QrayScene_GetSkyBrightPoint(float lumaThreshold, float outDir[3], float outLinearRgb[3]);
void QrayScene_UploadWorldOverlays(QrInstance inst, const struct viewDef_s *vd,
                                   const EditorCameraBasis &cam, float timeSeconds,
                                   D3CullingStats *stats = nullptr);
void QrayScene_UploadAuthoredLights(QrInstance inst, const struct viewDef_s *vd,
                                    double timeSeconds, bool animateLightStyles,
                                    std::vector<uint64_t> &outReachIds,
                                    std::vector<float> &outReachMeters,
                                    D3CullingStats *stats = nullptr);
void QrayScene_UploadEmissiveLights(QrInstance inst, const struct viewDef_s *vd,
                                    float timeSeconds,
                                    const std::vector<EditorEmissiveLight> *dynLights,
                                    std::vector<uint64_t> &outReachIds,
                                    std::vector<float> &outReachMeters,
                                    D3CullingStats *stats = nullptr);
bool QrayScene_LastFrameHasActiveLightShafts(void);
size_t QrayScene_GetBakedStaticEntityCount(void);
void QrayScene_SetMinLuminanceLiveOverride(bool active);
const char *QrayScene_GetLoadedProcPath(void);
bool QrayScene_HasAuthoredConfig(void);

EditorSceneRuntime &QrayScene_GetRuntime(void);
EditorAssetSource &QrayScene_GetAssets(void);
const EditorMaterialsDocument *QrayScene_GetActiveMaterialsDoc(void);

#endif // __QRAY_SCENE_H__
