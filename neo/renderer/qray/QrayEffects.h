#ifndef __QRAY_EFFECTS_H__
#define __QRAY_EFFECTS_H__

#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include <qray/qray.h>

struct D3CullingStats;
struct viewDef_s;

// Strict ordered raster FX upload passes (particles-fx-and-decals.md Section 2).
// QrayBackend calls them in this order every frame:
//   1. QrayEffects_BeginViewAndUploadDecals(vd, stats)
//   2. QrayEffects_UploadWorldFxPass(vd)
//   3. QrayEffects_UploadParticlesPass(vd)
//   4. QrayEffects_UploadSmokePass(vd)  (+ runtime.levelEffectsRuntime.SubmitSmoke)
//   5. QrayGameplayFx_UploadAndStep(...) (GPU particles / vector fields / bursts)
//   6. QrayEffects_UploadDistortionsPass()
void QrayEffects_BeginViewAndUploadDecals(const struct viewDef_s *vd, D3CullingStats *stats = nullptr);
void QrayEffects_UploadWorldFxPass(const struct viewDef_s *vd);
void QrayEffects_UploadParticlesPass(const struct viewDef_s *vd);
void QrayEffects_UploadSmokePass(const struct viewDef_s *vd);
void QrayEffects_UploadDistortionsPass(void);

// True when r_qrayGlassParticles is enabled (also drives the lit-particle proxy
// gate and g_frameParams.reflectRefract.glassParticles).
bool QrayEffects_GetGlassParticlesEnabled(void);

// Compatibility wrapper: executes all ordered passes in sequence.
void QrayEffects_UploadView(const struct viewDef_s *vd, D3CullingStats *stats = nullptr);
void QrayEffects_InvalidateMaterialCache(void);
void QrayEffects_DestroyGpuResources(void);
uint32_t QrayEffects_GetLastUploadedEffects(void);
uint32_t QrayEffects_GetLastUploadedSmokePuffs(void);

// Engine-free inline helpers shared with qray_d3_parity_tests and used by QrayEffects.cpp.
namespace QrayEffects
{

// FX-03: multiplicative / darken decal blend pairs. Includes ZERO / ONE_MINUS_SRC_ALPHA
// (plasma_burn, ballburn01) in addition to ZERO / ONE_MINUS_SRC_COLOR and DST_COLOR / ZERO.
inline bool IsDarkenBlend(QrBlendFactor src, QrBlendFactor dst)
{
    return (src == QR_BLEND_FACTOR_ZERO && dst == QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR) ||
           (src == QR_BLEND_FACTOR_ZERO && dst == QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) ||
           (src == QR_BLEND_FACTOR_DST_COLOR && dst == QR_BLEND_FACTOR_ZERO);
}

// FX-04: name keyword heuristic for particle/sprite/beam/additive materials.
inline bool MatchesParticleOrSpriteKeywords(const std::string &lowerName)
{
    static const char *const kKeywords[] = {
        "particle", "spark", "flare", "flame", "fire", "muzzle", "plasma", "beam",
        "laser", "sprite", "explosion", "blast", "bolt", "arc", "electric", "lightning",
        "shock", "corona", "glow", "fireball", "bfg", "rocket", "trail",
    };
    for (const char *needle : kKeywords)
    {
        if (lowerName.find(needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

// FX-06: smoke/steam/dust/mist/fog material keyword heuristic.
inline bool MatchesSmokeKeywords(const std::string &lowerName)
{
    static const char *const kKeywords[] = { "smoke", "steam", "dust", "mist", "fog", "cloud" };
    for (const char *needle : kKeywords)
    {
        if (lowerName.find(needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

// FX-03: fake engine blob-shadow materials that must be dropped.
inline bool IsFakeBlobShadowName(const std::string &lowerName)
{
    return lowerName.find("blobshadow") != std::string::npos ||
           lowerName.find("roundshadow") != std::string::npos ||
           lowerName.find("markshadow") != std::string::npos ||
           lowerName.find("projectionshadow") != std::string::npos ||
           lowerName == "textures/sfx/shadow";
}

// FX-04: environment / cubemap shells must never go through near-black noise cleanup.
inline bool IsEnvOrCubemapShellName(const std::string &lowerName)
{
    return lowerName.find("env") != std::string::npos ||
           lowerName.find("cubemap") != std::string::npos ||
           lowerName.find("sky") != std::string::npos ||
           lowerName.find("_cube") != std::string::npos;
}

// FX-04: zeroed vertex RGBA under SVC_MODULATE (rgbGen identity) must fall back to white.
inline bool IsZeroedVertexRgba(const unsigned char rgba[4])
{
    return rgba[0] == 0u && rgba[1] == 0u && rgba[2] == 0u && rgba[3] == 0u;
}

// FX-03: uniform per-surface anti-Z-fight offset along normalize(vieworg - centroid).
inline void ApplyUniformCentroidOffset(float (*worldPts)[3], int count,
                                       const float vieworg[3], float biasUnits)
{
    if (!worldPts || count <= 0 || biasUnits <= 0.0f)
    {
        return;
    }
    double cx = 0.0, cy = 0.0, cz = 0.0;
    for (int i = 0; i < count; ++i)
    {
        cx += worldPts[i][0];
        cy += worldPts[i][1];
        cz += worldPts[i][2];
    }
    const double invCount = 1.0 / static_cast<double>(count);
    const double dx = static_cast<double>(vieworg[0]) - cx * invCount;
    const double dy = static_cast<double>(vieworg[1]) - cy * invCount;
    const double dz = static_cast<double>(vieworg[2]) - cz * invCount;
    const double len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (len <= 1e-6)
    {
        return;
    }
    const float ox = static_cast<float>(dx / len) * biasUnits;
    const float oy = static_cast<float>(dy / len) * biasUnits;
    const float oz = static_cast<float>(dz / len) * biasUnits;
    for (int i = 0; i < count; ++i)
    {
        worldPts[i][0] += ox;
        worldPts[i][1] += oy;
        worldPts[i][2] += oz;
    }
}

// FX-05: lit raster particle pipeline state. PARTICLE_SPRITE always tags sprites
// (traced glass proxies); PARTICLE selects the lit pipeline only when enabled.
inline uint32_t LitParticlePipelineState(bool lightingEnabled, bool isSprite)
{
    uint32_t state = 0u;
    if (isSprite)
    {
        state |= QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE;
        if (lightingEnabled)
        {
            state |= QR_RASTERIZED_GEOMETRY_STATE_PARTICLE;
        }
    }
    return state;
}

// FX-05: non-zero particleLook {debugFlag=0, directGain, lightGain, lightFloor}.
inline QrFloat4D LitParticleSmokeLook()
{
    QrFloat4D look{};
    look.data[0] = 0.0f;
    look.data[1] = 1.0f;
    look.data[2] = 1.0f;
    look.data[3] = 0.08f;
    return look;
}

// FX-05: self-lit cluster marker (matches HLSL QR_PARTICLE_CLUSTER_SELF_LIT).
inline uint32_t SelfLitCluster(void)
{
    return QR_CLUSTER_NONE;
}

inline bool ShouldUseAuthoredFxScreenEmission(bool fxAuthored, bool emissiveEnabled)
{
    return fxAuthored && emissiveEnabled;
}

inline bool ShouldUseFxStageScreenEmission(bool useAuthoredScreenEmission, bool isGuiSurface,
                                           bool effectiveAdditive, bool isEnvMap,
                                           bool isDarkenBlend, bool stageAlphaTested)
{
    return useAuthoredScreenEmission && !isGuiSurface && effectiveAdditive && !isEnvMap &&
           !isDarkenBlend && !stageAlphaTested;
}

// FX-05: additive blend pairs accepted by SDK CaptureParticleProxies (SRC_ALPHA/ONE or
// SRC_COLOR/ONE). Doom 3 ONE/ONE must be converted to SRC_ALPHA/ONE so behind-glass
// particles are not rejected and double-rendered.
inline bool IsBehindGlassProxyAdditiveBlend(QrBlendFactor src, QrBlendFactor dst)
{
    return dst == QR_BLEND_FACTOR_ONE &&
           (src == QR_BLEND_FACTOR_SRC_ALPHA || src == QR_BLEND_FACTOR_SRC_COLOR);
}

// FX-06: smoke drawSurf geometry consists of 4-vertex quads (idRenderModelPrt stages or
// single/multi-quad billboards). Each quad must produce its own volumetric puff.
inline bool IsQuadStripSmokeMesh(int numVerts, int numIndexes)
{
    return numVerts >= 4 && (numVerts & 3) == 0 &&
           (numIndexes == 0 || numIndexes == 6 * (numVerts / 4));
}

// FX-06: reset smoke birth time only when a surface is newly born or was absent > 1 frame;
// seeing the same surface on consecutive frames must preserve its birth time (age01 grows).
inline bool ShouldResetSmokeBirth(uint64_t lastSeenFrame, uint64_t currentFrame)
{
    return lastSeenFrame == 0u || lastSeenFrame + 2u < currentFrame;
}

// FX-06: smoke pipeline state with strict mutual exclusion of PARTICLE* / DEPTH_ONLY.
inline uint32_t SmokePipelineState(uint32_t extraFlags = 0u)
{
    const uint32_t excluded = QR_RASTERIZED_GEOMETRY_STATE_PARTICLE |
                              QR_RASTERIZED_GEOMETRY_STATE_PARTICLE_SPRITE |
                              QR_RASTERIZED_GEOMETRY_STATE_DEPTH_ONLY;
    return (extraFlags & ~excluded) | QR_RASTERIZED_GEOMETRY_STATE_SMOKE;
}

inline QrFloat4D DefaultSmokeNoise(void)
{
    QrFloat4D v{};
    v.data[0] = 2.0f;
    v.data[1] = 4.0f;
    v.data[2] = 4.0f;
    v.data[3] = 0.2f;
    return v;
}

inline QrFloat4D DefaultSmokeLook(void)
{
    QrFloat4D v{};
    v.data[0] = 1.0f;
    v.data[1] = 0.25f;
    v.data[2] = 2.0f;
    v.data[3] = 1.0f;
    return v;
}

// FX-06: volumetric smoke billboard vertex packing.
inline QrVertex SmokeVertex(float cx, float cy, float cz, float cornerU, float cornerV,
                            float age01, float sizeMeters, float seed,
                            float alpha, float density, uint32_t packedColor, uint32_t cluster)
{
    QrVertex v{};
    v.position[0] = cx;
    v.position[1] = cy;
    v.position[2] = cz;
    v.normal[0] = age01;
    v.normal[1] = sizeMeters;
    v.normal[2] = seed;
    v.texCoord[0] = cornerU;
    v.texCoord[1] = cornerV;
    v.texCoordLayer1[0] = alpha;
    v.texCoordLayer1[1] = density;
    v.packedColor = packedColor;
    v.cluster = cluster;
    v.lightStyles = 0u;
    return v;
}

} // namespace QrayEffects

#endif // __QRAY_EFFECTS_H__
