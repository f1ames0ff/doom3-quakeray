#pragma once

#include "Scene.h"
#include "EditorMaterial.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class EditorAssetSource;

// Pure C++20 Doom 3 .mtr declaration parser and surface classifier.
// Shared identically between dhewm3 and quakerayeditor via d3_qray_adapter.

struct D3MaterialStage
{
    enum class BlendMode
    {
        None,
        Add,
        Blend,
        Filter,
        InverseFilter,
        Multiply,
        Custom
    };

    BlendMode blend = BlendMode::None;
    std::string mapExpr;
    std::string stageKind; // diffusemap, bumpmap, specularmap, or empty
    bool hasAlphaTest = false;
    float alphaTestThreshold = 0.5f;
    float rgbScale = 1.0f;
    float colorTint[3] = { 1.0f, 1.0f, 1.0f };
    bool colored = false;
    bool maskColor = false;
    bool maskAlpha = false;
    bool isSkyBox = false;
    bool usesCurrentRender = false;
    bool isNoDraw = false;
};

struct D3MaterialDef
{
    std::string name;
    std::string diffuseMap;
    std::string bumpMap;
    std::string specularMap;
    std::string editorImage;
    std::string skyCubeMap;
    std::string envCubeMap;
    std::string emissiveMap;
    float emissiveScale = 0.0f;
    int spectrum = 0;

    bool twoSided = false;
    bool noShadows = false;
    bool noSelfShadow = false;
    bool translucent = false;
    bool nonSolid = false;
    bool noDraw = false;
    bool forceOpaque = false;
    bool isDecal = false;
    bool isMirror = false;
    bool hasCurrentRenderStage = false;
    bool isSky = false;
    bool isWater = false;
    bool isSlime = false;
    bool isLava = false;
    bool hasGlassKeyword = false;
    bool isGlass = false;
    bool isLightFixtureNoShadow = false;
    bool isFogLight = false;
    bool isBlendLight = false;
    bool isAmbientLight = false;
    bool isFlareDeform = false;
    bool isSpriteDeform = false;
    bool isTubeDeform = false;
    bool hasAlphaTest = false;
    float alphaTestThreshold = 0.5f;
    bool hasAnyStageBlock = false;
    bool isImplicitFallback = false;

    std::vector<D3MaterialStage> stages;

    bool HasZeroRenderStages() const;
    bool IsCurrentRenderDistortionOnly() const;
    bool IsHelperNoDraw() const;
    bool IsFakeLightFlare() const;
    bool IsNonLightDecal() const;
    bool IsLitDiffuseCutoutDecal() const;
    bool IsOverlayOnly() const;
    bool IsPhysicsNonSolid() const;
    std::string PreferredAlbedoExpr() const;
};

// FX-09: map D3MaterialDef liquid classification to the editor particle medium enum.
inline EditorParticleMediumType D3MaterialLiquidMedium(const D3MaterialDef &def)
{
    if (def.isLava)
    {
        return EditorParticleMediumType::Lava;
    }
    if (def.isSlime)
    {
        return EditorParticleMediumType::Slime;
    }
    if (def.isWater)
    {
        return EditorParticleMediumType::Water;
    }
    return EditorParticleMediumType::None;
}

class D3MaterialLibrary
{
public:
    void Clear();
    bool LoadFromAssets(const EditorAssetSource *assets);
    bool ParseMtrBuffer(const char *data, size_t size);

    const D3MaterialDef *Find(const std::string &name) const;
    D3MaterialDef ResolveOrImplicit(const std::string &name) const;
    std::vector<std::string> MaterialNames() const;
    size_t Count() const { return m_materials.size(); }

private:
    std::unordered_map<std::string, D3MaterialDef> m_materials;
};

std::string NormalizeD3MaterialName(const std::string &raw);
bool IsDoom3ToolNoDrawMaterialName(const std::string &normName);

std::shared_ptr<const D3MaterialLibrary> GetCachedD3MaterialLibrary(const EditorAssetSource *assets);

EditorOverlayStage BuildD3OverlayStage(const EditorAssetSource *assets,
                                       const D3MaterialDef &matDef,
                                       const EditorTexture *cachedTex);

bool BuildD3EditorTexture(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                          EditorTexture &outTex);

void ResolveD3DefaultPbrMaps(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                             std::string &outNormal, std::string &outHeight,
                             std::string &outGloss);

bool PopulateD3MaterialDefaults(const EditorAssetSource *assets, const std::string &materialName,
                                EditorTexture &outDefaults);

bool SanitizeD3ScreenshotPath(const std::string &rawPath, std::string &outSafePath);
