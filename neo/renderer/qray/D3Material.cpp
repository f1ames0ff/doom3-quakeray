#include "D3Material.h"

#include "Assets.h"
#include "D3ImageDecoder.h"
#include "Scene.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string_view>
#include <unordered_set>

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

bool ContainsAsciiInsensitive(const std::string &haystack, const char *needle)
{
    return ToLowerAscii(haystack).find(needle) != std::string::npos;
}

bool StartsWithAsciiInsensitive(std::string_view s, std::string_view prefix)
{
    if (s.size() < prefix.size())
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i])))
        {
            return false;
        }
    }
    return true;
}

struct MtrToken
{
    std::string text;
    int line = 1;
    bool quoted = false;
};

std::vector<MtrToken> TokenizeMtr(const char *data, size_t size)
{
    std::vector<MtrToken> out;
    if (!data || size == 0)
    {
        return out;
    }

    int line = 1;
    size_t i = 0;
    while (i < size)
    {
        const char ch = data[i];
        if (ch == '\n')
        {
            ++line;
            ++i;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(ch)))
        {
            ++i;
            continue;
        }

        // Line comment //
        if (ch == '/' && i + 1 < size && data[i + 1] == '/')
        {
            i += 2;
            while (i < size && data[i] != '\n')
            {
                ++i;
            }
            continue;
        }

        // Block comment /* ... */
        if (ch == '/' && i + 1 < size && data[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < size && !(data[i] == '*' && data[i + 1] == '/'))
            {
                if (data[i] == '\n')
                {
                    ++line;
                }
                ++i;
            }
            i = std::min(size, i + 2);
            continue;
        }

        // Quoted string
        if (ch == '"')
        {
            ++i;
            std::string tok;
            while (i < size && data[i] != '"')
            {
                if (data[i] == '\n')
                {
                    ++line;
                }
                if (data[i] == '\\' && i + 1 < size && data[i + 1] == '"')
                {
                    tok.push_back('"');
                    i += 2;
                }
                else
                {
                    tok.push_back(data[i++]);
                }
            }
            if (i < size && data[i] == '"')
            {
                ++i;
            }
            out.push_back({ std::move(tok), line, true });
            continue;
        }

        // Single-char punctuators needed for brace matching & image programs
        if (ch == '{' || ch == '}' || ch == '(' || ch == ')' || ch == ',')
        {
            out.push_back({ std::string(1, ch), line, false });
            ++i;
            continue;
        }

        std::string tok;
        while (i < size)
        {
            const char c = data[i];
            if (std::isspace(static_cast<unsigned char>(c)) || c == '{' || c == '}' ||
                c == '(' || c == ')' || c == ',' || c == '"')
            {
                break;
            }
            if (c == '/' && i + 1 < size && (data[i + 1] == '/' || data[i + 1] == '*'))
            {
                break;
            }
            tok.push_back(c);
            ++i;
        }
        if (!tok.empty())
        {
            out.push_back({ std::move(tok), line, false });
        }
    }
    return out;
}

class TokenCursor
{
public:
    explicit TokenCursor(const std::vector<MtrToken> &tokens) : m_tokens(tokens) {}

    bool AtEnd() const { return m_pos >= m_tokens.size(); }
    const MtrToken &Peek(size_t offset = 0) const { return m_tokens[m_pos + offset]; }
    bool Has(size_t offset = 0) const { return m_pos + offset < m_tokens.size(); }
    const MtrToken &Consume() { return m_tokens[m_pos++]; }

    void SkipLine(int fromLine)
    {
        while (!AtEnd() && Peek().line == fromLine && Peek().text != "}" && Peek().text != "{")
        {
            Consume();
        }
    }

    void SkipBracedBlock()
    {
        if (AtEnd() || Peek().text != "{")
        {
            return;
        }
        Consume();
        int depth = 1;
        while (!AtEnd() && depth > 0)
        {
            const std::string &t = Consume().text;
            if (t == "{")
            {
                ++depth;
            }
            else if (t == "}")
            {
                --depth;
            }
        }
    }

    void SkipParenGroup()
    {
        if (AtEnd() || Peek().text != "(")
        {
            return;
        }
        Consume();
        int depth = 1;
        while (!AtEnd() && depth > 0)
        {
            const std::string &t = Consume().text;
            if (t == "(")
            {
                ++depth;
            }
            else if (t == ")")
            {
                --depth;
            }
        }
    }

private:
    const std::vector<MtrToken> &m_tokens;
    size_t m_pos = 0;
};

bool IsImageProgramFunc(const std::string &lower)
{
    return lower == "heightmap" || lower == "addnormals" || lower == "smoothnormals" ||
           lower == "makealpha" || lower == "makeintensity" || lower == "invertalpha" ||
           lower == "invertcolor" || lower == "scale" || lower == "add" || lower == "downsize";
}

std::string ReadImageExpr(TokenCursor &cur)
{
    if (cur.AtEnd())
    {
        return {};
    }
    const MtrToken &first = cur.Consume();
    std::string expr = first.text;
    const std::string lower = ToLowerAscii(expr);
    if (IsImageProgramFunc(lower) && !cur.AtEnd() && cur.Peek().text == "(")
    {
        cur.Consume();
        expr.push_back('(');
        int depth = 1;
        bool needSpace = false;
        while (!cur.AtEnd() && depth > 0)
        {
            const MtrToken &t = cur.Consume();
            if (t.text == "(")
            {
                ++depth;
                expr.push_back('(');
                needSpace = false;
            }
            else if (t.text == ")")
            {
                --depth;
                expr.push_back(')');
                needSpace = false;
            }
            else if (t.text == ",")
            {
                expr += ", ";
                needSpace = false;
            }
            else
            {
                if (needSpace && !expr.empty() && expr.back() != '(' && expr.back() != ' ')
                {
                    expr.push_back(' ');
                }
                expr += t.text;
                needSpace = true;
            }
        }
    }
    return expr;
}

bool ParseFiniteFloat(const std::string &s, float &outVal)
{
    if (s.empty())
    {
        return false;
    }
    char *endPtr = nullptr;
    outVal = std::strtof(s.c_str(), &endPtr);
    return endPtr != s.c_str() && *endPtr == '\0';
}

bool ShouldSkipStageForIfExpr(const std::vector<std::string> &condTokens)
{
    if (condTokens.size() == 1)
    {
        const std::string only = ToLowerAscii(condTokens[0]);
        return only == "parm7" || only == "parm5";
    }
    for (size_t i = 0; i + 2 < condTokens.size(); ++i)
    {
        const std::string lhs = ToLowerAscii(condTokens[i]);
        const std::string op = condTokens[i + 1];
        const std::string rhs = ToLowerAscii(condTokens[i + 2]);
        float rhsVal = 0.0f;
        const bool rhsNum = ParseFiniteFloat(rhs, rhsVal);
        if (!rhsNum)
        {
            continue;
        }
        if (lhs == "parm7" || lhs == "parm5")
        {
            if ((op == "==" && rhsVal > 0.0f) || (op == ">" && rhsVal >= 0.0f) ||
                (op == "!=" && rhsVal == 0.0f))
            {
                return true;
            }
        }
        else if (lhs == "parm6" || lhs == "global0")
        {
            if ((op == "==" && rhsVal > 0.0f) || (op == "!=" && rhsVal == 0.0f))
            {
                return true;
            }
        }
    }
    return false;
}

D3MaterialStage::BlendMode ClassifyBlendPair(const std::string &srcLower, const std::string &dstLower)
{
    if (srcLower == "add" || (srcLower == "gl_one" && dstLower == "gl_one") ||
        (srcLower == "gl_src_alpha" && dstLower == "gl_one"))
    {
        return D3MaterialStage::BlendMode::Add;
    }
    if (srcLower == "gl_zero" && dstLower == "gl_one_minus_src_color")
    {
        return D3MaterialStage::BlendMode::InverseFilter;
    }
    if (srcLower == "filter" || srcLower == "modulate" ||
        (srcLower == "gl_dst_color" && dstLower == "gl_zero") ||
        (srcLower == "gl_zero" && dstLower == "gl_src_color") ||
        (srcLower == "gl_dst_color" && dstLower == "gl_src_color"))
    {
        return D3MaterialStage::BlendMode::Filter;
    }
    if (srcLower == "blend" ||
        (srcLower == "gl_src_alpha" && dstLower == "gl_one_minus_src_alpha") ||
        (srcLower == "gl_one" && dstLower == "gl_one_minus_src_alpha"))
    {
        return D3MaterialStage::BlendMode::Blend;
    }
    if (srcLower == "gl_dst_color" || dstLower == "gl_dst_color")
    {
        return D3MaterialStage::BlendMode::Multiply;
    }
    return D3MaterialStage::BlendMode::Custom;
}

bool IsSolidOrFxMaterialForLiquidHeuristic(const D3MaterialDef &def, const std::string &lowerName)
{
    if (def.isDecal || def.noDraw || def.isMirror || def.forceOpaque || def.isSky ||
        def.isGlass || def.isFogLight || def.isBlendLight || def.isAmbientLight)
    {
        return true;
    }
    if (lowerName.rfind("textures/decals/", 0) == 0 || lowerName.rfind("decals/", 0) == 0 ||
        lowerName.rfind("textures/particles/", 0) == 0 || lowerName.rfind("models/", 0) == 0 ||
        lowerName.rfind("gui/", 0) == 0 || lowerName.rfind("guis/", 0) == 0 ||
        lowerName.rfind("fogs/", 0) == 0 ||
        (lowerName.rfind("textures/sfx/", 0) == 0 && lowerName != "textures/sfx/water"))
    {
        return true;
    }
    static constexpr const char *kSolidKeywords[] = {
        "rock", "wall", "sign", "trim", "stain", "splat", "spark", "smoke", "particle",
        "flare", "light", "lamp", "bulb", "pipe", "barrel", "crate", "door", "panel",
        "metal", "brick", "concrete", "stone", "flesh", "gore", "blood", "burn",
        "scorch", "explosion", "dust", "steam", "mist", "fog", "cloud", "muzzle",
        "beam", "trail", "sprite", "blend", "boney", "sharpy", "cracked", "fungus",
        "moss", "plant", "ivy"
    };
    for (const char *kw : kSolidKeywords)
    {
        if (ContainsAsciiInsensitive(lowerName, kw))
        {
            return true;
        }
    }
    // Solid opaque PBR walls with slime textures (e.g. textures/hell/slime_d05b) are not liquid.
    if (lowerName.rfind("textures/hell/slime_d", 0) == 0)
    {
        return true;
    }
    const bool hasExplicitLiquidPath =
        lowerName.rfind("textures/liquid", 0) == 0 ||
        lowerName.rfind("textures/pat/slime", 0) == 0 ||
        lowerName.rfind("textures/pat/patlava", 0) == 0 ||
        lowerName.rfind("textures/phook/dm3_slime", 0) == 0 ||
        lowerName.rfind("textures/hell/lava", 0) == 0 ||
        lowerName.rfind("textures/hell/slime", 0) == 0 ||
        lowerName.rfind("textures/hell/dirtywater", 0) == 0 ||
        lowerName.rfind("textures/helld3xp/lava", 0) == 0 ||
        lowerName.rfind("textures/david/lava", 0) == 0 ||
        ContainsAsciiInsensitive(lowerName, "/magma") ||
        lowerName == "textures/sfx/water";
    if (!hasExplicitLiquidPath)
    {
        bool hasLiquidBlend = def.isWater || def.translucent;
        if (!hasLiquidBlend)
        {
            for (const D3MaterialStage &s : def.stages)
            {
                if (s.blend == D3MaterialStage::BlendMode::Filter ||
                    s.blend == D3MaterialStage::BlendMode::Blend)
                {
                    hasLiquidBlend = true;
                    break;
                }
            }
        }
        if (!hasLiquidBlend)
        {
            return true;
        }
    }
    return false;
}

void ApplySurfaceKeywordClassification(D3MaterialDef &def)
{
    const std::string lowerName = ToLowerAscii(def.name);
    if (IsDoom3ToolNoDrawMaterialName(lowerName))
    {
        def.noDraw = true;
    }
    if (lowerName.rfind("textures/decals/", 0) == 0 || lowerName.rfind("decals/", 0) == 0)
    {
        def.isDecal = true;
    }
    if (lowerName.rfind("textures/skies/", 0) == 0 || lowerName == "textures/smf/portal_sky" ||
        lowerName == "textures/editor/portal_sky" || !def.skyCubeMap.empty() || def.isSky)
    {
        def.isSky = true;
    }
    if (lowerName.rfind("fogs/", 0) == 0 && !def.isBlendLight)
    {
        def.isFogLight = true;
    }
    if (!IsSolidOrFxMaterialForLiquidHeuristic(def, lowerName))
    {
        if (ContainsAsciiInsensitive(lowerName, "lava") ||
            ContainsAsciiInsensitive(lowerName, "magma"))
        {
            def.isLava = true;
            def.isWater = true;
        }
        else if (ContainsAsciiInsensitive(lowerName, "slime") ||
                 ContainsAsciiInsensitive(lowerName, "acid") ||
                 ContainsAsciiInsensitive(lowerName, "toxic"))
        {
            def.isSlime = true;
            def.isWater = true;
        }
        else if (ContainsAsciiInsensitive(lowerName, "/water") ||
                 ContainsAsciiInsensitive(lowerName, "liquid"))
        {
            def.isWater = true;
        }
    }
    const bool isGlassExcluded =
        def.isSky || def.isDecal || def.isWater || def.isMirror || def.forceOpaque ||
        lowerName.rfind("gui/", 0) == 0 || lowerName.rfind("guis/", 0) == 0 ||
        ContainsAsciiInsensitive(lowerName, "keypadglass") ||
        lowerName.rfind("models/monsters/", 0) == 0 ||
        lowerName.rfind("textures/particles/", 0) == 0;
    const bool hasGlassSignal =
        def.hasGlassKeyword || ContainsAsciiInsensitive(lowerName, "glass") ||
        ContainsAsciiInsensitive(lowerName, "window");
    if (!isGlassExcluded && hasGlassSignal &&
        (def.translucent || (!def.envCubeMap.empty() && def.diffuseMap.empty())))
    {
        def.isGlass = true;
    }
    const bool isBaseLight = (lowerName.rfind("textures/base_light/", 0) == 0);
    const bool isBulbOrLightFixture =
        (isBaseLight &&
         (ContainsAsciiInsensitive(lowerName, "bulb") ||
          ContainsAsciiInsensitive(lowerName, "tubelight") ||
          ContainsAsciiInsensitive(lowerName, "fixture") ||
          !def.emissiveMap.empty() || def.emissiveScale > 0.0f || def.diffuseMap.empty())) ||
        ContainsAsciiInsensitive(lowerName, "/bulb") ||
        ContainsAsciiInsensitive(lowerName, "lightbulb") ||
        ContainsAsciiInsensitive(lowerName, "lampbulb");
    if (def.noShadows && !def.isSky && !def.isDecal && !def.isGlass && !def.isWater && !def.isMirror &&
        isBulbOrLightFixture)
    {
        def.isLightFixtureNoShadow = true;
    }
}

void ParseStageBlock(TokenCursor &cur, D3MaterialDef &def)
{
    // Opening '{' was consumed by caller.
    D3MaterialStage stage;
    bool skipCondition = false;
    std::string stageCubeMap;

    while (!cur.AtEnd())
    {
        const MtrToken tok = cur.Consume();
        if (tok.text == "}")
        {
            break;
        }
        if (tok.text == "{")
        {
            // Unexpected nested block inside stage; balance safely.
            int depth = 1;
            while (!cur.AtEnd() && depth > 0)
            {
                const std::string &t = cur.Consume().text;
                if (t == "{")
                {
                    ++depth;
                }
                else if (t == "}")
                {
                    --depth;
                }
            }
            continue;
        }

        const std::string key = ToLowerAscii(tok.text);
        if (key == "if")
        {
            std::vector<std::string> cond;
            if (!cur.AtEnd() && cur.Peek().text == "(")
            {
                cur.Consume();
                int depth = 1;
                while (!cur.AtEnd() && depth > 0)
                {
                    const std::string &t = cur.Consume().text;
                    if (t == "(")
                    {
                        ++depth;
                    }
                    else if (t == ")")
                    {
                        --depth;
                    }
                    else
                    {
                        cond.push_back(t);
                    }
                }
            }
            else
            {
                while (!cur.AtEnd() && cur.Peek().line == tok.line && cur.Peek().text != "}")
                {
                    cond.push_back(cur.Consume().text);
                }
            }
            if (ShouldSkipStageForIfExpr(cond))
            {
                skipCondition = true;
            }
        }
        else if (key == "blend")
        {
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                const std::string arg1 = ToLowerAscii(cur.Consume().text);
                if (arg1 == "diffusemap" || arg1 == "bumpmap" || arg1 == "specularmap")
                {
                    stage.stageKind = arg1;
                    stage.blend = D3MaterialStage::BlendMode::None;
                }
                else if (arg1 == "none")
                {
                    stage.blend = D3MaterialStage::BlendMode::None;
                }
                else if (arg1 == "add" || arg1 == "blend" || arg1 == "filter" || arg1 == "modulate")
                {
                    stage.blend = ClassifyBlendPair(arg1, "");
                }
                else
                {
                    if (!cur.AtEnd() && cur.Peek().text == ",")
                    {
                        cur.Consume();
                    }
                    std::string arg2;
                    if (!cur.AtEnd() && cur.Peek().line == tok.line && cur.Peek().text != "}")
                    {
                        arg2 = ToLowerAscii(cur.Consume().text);
                    }
                    if (arg1 == "gl_zero" && arg2 == "gl_one")
                    {
                        stage.isNoDraw = true;
                    }
                    stage.blend = ClassifyBlendPair(arg1, arg2);
                }
            }
        }
        else if (key == "map")
        {
            stage.mapExpr = ReadImageExpr(cur);
            if (ToLowerAscii(stage.mapExpr) == "_currentrender")
            {
                stage.usesCurrentRender = true;
            }
        }
        else if (key == "cameracubemap" || key == "cubemap")
        {
            const std::string cubeExpr = ReadImageExpr(cur);
            if (stageCubeMap.empty())
            {
                stageCubeMap = cubeExpr;
            }
        }
        else if (key == "texgen")
        {
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                const std::string gen = ToLowerAscii(cur.Consume().text);
                if (gen == "skybox" || gen == "wobblesky")
                {
                    stage.isSkyBox = true;
                    def.isSky = true;
                }
            }
            cur.SkipLine(tok.line);
        }
        else if (key == "alphatest")
        {
            stage.hasAlphaTest = true;
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                stage.alphaTestThreshold = std::strtof(cur.Consume().text.c_str(), nullptr);
            }
            cur.SkipLine(tok.line);
        }
        else if (key == "rgb")
        {
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                const float val = std::strtof(cur.Consume().text.c_str(), nullptr);
                if (val > 0.0f)
                {
                    stage.rgbScale = val;
                }
            }
        }
        else if (key == "colored")
        {
            stage.colored = true;
        }
        else if (key == "maskcolor")
        {
            stage.maskColor = true;
        }
        else if (key == "maskalpha")
        {
            stage.maskAlpha = true;
        }
        else if (key == "fragmentmap")
        {
            // e.g. fragmentMap 0 _currentRender
            while (!cur.AtEnd() && cur.Peek().line == tok.line && cur.Peek().text != "}")
            {
                if (ToLowerAscii(cur.Consume().text) == "_currentrender")
                {
                    stage.usesCurrentRender = true;
                }
            }
        }
        else if (key == "mirrorrendermap")
        {
            def.isMirror = true;
            cur.SkipLine(tok.line);
        }
        else if (key == "program")
        {
            cur.SkipLine(tok.line);
        }
        else
        {
            cur.SkipLine(tok.line);
        }
    }

    if (stage.usesCurrentRender)
    {
        def.hasCurrentRenderStage = true;
    }
    if (skipCondition || stage.usesCurrentRender)
    {
        return;
    }

    if (!stageCubeMap.empty())
    {
        const std::string lowerDefName = ToLowerAscii(def.name);
        if (stage.isSkyBox || def.isSky || lowerDefName.rfind("textures/skies/", 0) == 0)
        {
            if (def.skyCubeMap.empty())
            {
                def.skyCubeMap = stageCubeMap;
            }
            def.isSky = true;
        }
        else if (def.envCubeMap.empty())
        {
            def.envCubeMap = stageCubeMap;
        }
    }

    if (!stage.isNoDraw)
    {
        if (stage.stageKind == "diffusemap")
        {
            if (def.diffuseMap.empty() && !stage.mapExpr.empty())
            {
                def.diffuseMap = stage.mapExpr;
            }
            if (stage.hasAlphaTest)
            {
                def.hasAlphaTest = true;
                def.alphaTestThreshold = stage.alphaTestThreshold;
            }
        }
        else if (stage.stageKind == "bumpmap")
        {
            if (def.bumpMap.empty() && !stage.mapExpr.empty())
            {
                def.bumpMap = stage.mapExpr;
            }
        }
        else if (stage.stageKind == "specularmap")
        {
            if (def.specularMap.empty() && !stage.mapExpr.empty())
            {
                def.specularMap = stage.mapExpr;
            }
        }
        else if (stage.blend == D3MaterialStage::BlendMode::None && !stage.mapExpr.empty() &&
                 !stage.isSkyBox && !stage.maskColor)
        {
            if (def.diffuseMap.empty())
            {
                def.diffuseMap = stage.mapExpr;
            }
            if (stage.hasAlphaTest)
            {
                def.hasAlphaTest = true;
                def.alphaTestThreshold = stage.alphaTestThreshold;
            }
        }
        else if (stage.blend == D3MaterialStage::BlendMode::Add && !stage.mapExpr.empty() && !stage.isSkyBox)
        {
            if (def.emissiveMap.empty())
            {
                def.emissiveMap = stage.mapExpr;
                def.emissiveScale = std::max(1.0f, stage.rgbScale);
            }
        }
    }

    def.stages.push_back(std::move(stage));
}

void ParseMaterialBody(TokenCursor &cur, D3MaterialDef &def)
{
    if (cur.AtEnd() || cur.Peek().text != "{")
    {
        return;
    }
    cur.Consume(); // '{'

    while (!cur.AtEnd())
    {
        const MtrToken tok = cur.Consume();
        if (tok.text == "}")
        {
            break;
        }
        if (tok.text == "{")
        {
            def.hasAnyStageBlock = true;
            ParseStageBlock(cur, def);
            continue;
        }

        const std::string key = ToLowerAscii(tok.text);
        if (key == "diffusemap")
        {
            const std::string expr = ReadImageExpr(cur);
            if (def.diffuseMap.empty())
            {
                def.diffuseMap = expr;
            }
        }
        else if (key == "bumpmap")
        {
            const std::string expr = ReadImageExpr(cur);
            if (def.bumpMap.empty())
            {
                def.bumpMap = expr;
            }
        }
        else if (key == "specularmap")
        {
            const std::string expr = ReadImageExpr(cur);
            if (def.specularMap.empty())
            {
                def.specularMap = expr;
            }
        }
        else if (key == "qer_editorimage")
        {
            const std::string expr = ReadImageExpr(cur);
            if (def.editorImage.empty())
            {
                def.editorImage = expr;
            }
        }
        else if (key == "twosided")
        {
            def.twoSided = true;
        }
        else if (key == "noshadows")
        {
            def.noShadows = true;
        }
        else if (key == "noselfshadow")
        {
            def.noSelfShadow = true;
        }
        else if (key == "translucent")
        {
            def.translucent = true;
        }
        else if (key == "nonsolid")
        {
            def.nonSolid = true;
        }
        else if (key == "nodraw" || key == "nondraw")
        {
            def.noDraw = true;
        }
        else if (key == "forceopaque")
        {
            def.forceOpaque = true;
        }
        else if (key == "decal_macro")
        {
            def.isDecal = true;
            def.noShadows = true;
        }
        else if (key == "polygonoffset")
        {
            def.isDecal = true;
            cur.SkipLine(tok.line);
        }
        else if (key == "mirror")
        {
            def.isMirror = true;
        }
        else if (key == "portalsky")
        {
            def.isSky = true;
        }
        else if (key == "sort")
        {
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                const std::string sortArg = ToLowerAscii(cur.Consume().text);
                if (sortArg == "portalsky")
                {
                    def.isSky = true;
                }
            }
            cur.SkipLine(tok.line);
        }
        else if (key == "water")
        {
            def.isWater = true;
        }
        else if (key == "glass")
        {
            def.hasGlassKeyword = true;
        }
        else if (key == "foglight")
        {
            def.isFogLight = true;
        }
        else if (key == "blendlight")
        {
            def.isBlendLight = true;
        }
        else if (key == "ambientlight")
        {
            def.isAmbientLight = true;
        }
        else if (key == "spectrum")
        {
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                def.spectrum = std::atoi(cur.Consume().text.c_str());
            }
            cur.SkipLine(tok.line);
        }
        else if (key == "deform")
        {
            if (!cur.AtEnd() && cur.Peek().line == tok.line)
            {
                const std::string deformKind = ToLowerAscii(cur.Consume().text);
                if (deformKind == "flare")
                {
                    def.isFlareDeform = true;
                }
                else if (deformKind == "sprite")
                {
                    def.isSpriteDeform = true;
                }
                else if (deformKind == "tube")
                {
                    def.isTubeDeform = true;
                }
            }
            cur.SkipLine(tok.line);
        }
        else
        {
            cur.SkipLine(tok.line);
        }
    }

    ApplySurfaceKeywordClassification(def);
}

enum class OverlayAlphaProbe
{
    Unknown,
    HasTransparentAlpha,
    OpaqueAlpha,
};

OverlayAlphaProbe ProbeOverlayMapAlpha(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                                       const EditorTexture *cachedTex, const std::string &mapExpr)
{
    if (mapExpr.empty())
    {
        return OverlayAlphaProbe::Unknown;
    }
    const bool cachedPreservesAlpha = matDef.hasAlphaTest || matDef.translucent ||
                                      matDef.isGlass || matDef.isWater || matDef.isDecal;
    if (cachedPreservesAlpha && cachedTex && !cachedTex->rgba.empty() &&
        !(cachedTex->width == 4u && cachedTex->height == 4u) &&
        mapExpr == cachedTex->defaultBaseTexture)
    {
        return D3RgbaHasTransparentAlpha(cachedTex->rgba)
                   ? OverlayAlphaProbe::HasTransparentAlpha
                   : OverlayAlphaProbe::OpaqueAlpha;
    }
    if (!assets)
    {
        return OverlayAlphaProbe::Unknown;
    }
    std::vector<uint8_t> rgba;
    uint32_t w = 0u;
    uint32_t h = 0u;
    std::string resolved;
    if (!LoadD3ImageFromAssets(assets, mapExpr, rgba, w, h, resolved) || w == 0u || h == 0u ||
        rgba.empty())
    {
        return OverlayAlphaProbe::Unknown;
    }
    return D3RgbaHasTransparentAlpha(rgba) ? OverlayAlphaProbe::HasTransparentAlpha
                                           : OverlayAlphaProbe::OpaqueAlpha;
}

void ApplyAlphaOverlayStage(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                            const EditorTexture *cachedTex, const std::string &mapExpr,
                            EditorOverlayStage &stage)
{
    stage.alphaBlend = true;
    const bool useLumaAlpha =
        !matDef.hasAlphaTest && !mapExpr.empty() &&
        !StartsWithAsciiInsensitive(mapExpr, "d3lumaalpha(") &&
        ProbeOverlayMapAlpha(assets, matDef, cachedTex, mapExpr) == OverlayAlphaProbe::OpaqueAlpha;
    if (useLumaAlpha)
    {
        stage.blendSrc = QR_BLEND_FACTOR_ONE;
        stage.blendDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        stage.map = "d3lumaalpha(" + mapExpr + ")";
    }
    else
    {
        stage.blendSrc = QR_BLEND_FACTOR_SRC_ALPHA;
        stage.blendDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        stage.map = mapExpr;
    }
}

void ApplyNormalizedLumaCutoutAlpha(std::vector<uint8_t> &rgba)
{
    uint8_t maxPeak = 0u;
    for (size_t i = 0; i + 3u < rgba.size(); i += 4u)
    {
        const uint8_t peak = std::max(rgba[i + 0u], std::max(rgba[i + 1u], rgba[i + 2u]));
        maxPeak = std::max(maxPeak, peak);
    }

    float rgbBoost = 1.0f;
    if (maxPeak >= 64u && maxPeak < 215u)
    {
        rgbBoost = std::min(1.5f, 225.0f / static_cast<float>(maxPeak));
    }

    for (size_t i = 0; i + 3u < rgba.size(); i += 4u)
    {
        const uint8_t peak = std::max(rgba[i + 0u], std::max(rgba[i + 1u], rgba[i + 2u]));
        uint8_t alpha = 0u;
        if (peak >= 48u)
        {
            alpha = 255u;
        }
        else if (peak > 16u)
        {
            const float t = static_cast<float>(peak - 16u) / 32.0f;
            alpha = static_cast<uint8_t>(std::clamp(std::lround(t * 255.0f), 0l, 255l));
        }
        rgba[i + 3u] = alpha;

        if (alpha > 0u && rgbBoost > 1.0f)
        {
            rgba[i + 0u] = static_cast<uint8_t>(
                std::clamp(std::lround(static_cast<float>(rgba[i + 0u]) * rgbBoost), 0l, 255l));
            rgba[i + 1u] = static_cast<uint8_t>(
                std::clamp(std::lround(static_cast<float>(rgba[i + 1u]) * rgbBoost), 0l, 255l));
            rgba[i + 2u] = static_cast<uint8_t>(
                std::clamp(std::lround(static_cast<float>(rgba[i + 2u]) * rgbBoost), 0l, 255l));
        }
    }
}

bool EndsWithAsciiInsensitive(std::string_view value, std::string_view suffix)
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

std::string TrimAsciiWhitespace(std::string s)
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
    return s.substr(start, end - start);
}

bool IsD3DefaultPbrSkipMaterial(const D3MaterialDef &matDef)
{
    return matDef.IsOverlayOnly() || matDef.IsHelperNoDraw() || matDef.isSky ||
           matDef.isWater || matDef.isFogLight || matDef.isBlendLight ||
           matDef.isAmbientLight;
}

std::string DeriveD3DiffuseStem(const D3MaterialDef &matDef, bool stripDiffuseSuffix)
{
    std::string source = matDef.diffuseMap;
    if (source.empty())
    {
        source = matDef.PreferredAlbedoExpr();
    }
    if (source.empty())
    {
        source = matDef.name;
    }
    std::string stem = TrimAsciiWhitespace(std::move(source));
    for (char &ch : stem)
    {
        if (ch == '\\')
        {
            ch = '/';
        }
    }
    if (StartsWithAsciiInsensitive(stem, "dds/"))
    {
        stem.erase(0, 4);
    }

    static constexpr const char *kExtensions[] = {
        ".tga", ".dds", ".png", ".jpg", ".bmp", ".pcx"
    };
    for (const char *ext : kExtensions)
    {
        const std::string_view extView(ext);
        if (stem.size() > extView.size() && EndsWithAsciiInsensitive(stem, extView))
        {
            stem.resize(stem.size() - extView.size());
            break;
        }
    }

    if (stripDiffuseSuffix)
    {
        static constexpr const char *kSuffixes[] = { "_diffuse", "_diff", "_d" };
        for (const char *suffix : kSuffixes)
        {
            const std::string_view suffixView(suffix);
            if (stem.size() > suffixView.size() && EndsWithAsciiInsensitive(stem, suffixView))
            {
                stem.resize(stem.size() - suffixView.size());
                break;
            }
        }
    }
    return stem;
}

std::string RepairD3SpecularTypo(const std::string &specExpr)
{
    const std::string s = TrimAsciiWhitespace(specExpr);
    std::string base = s;
    if (EndsWithAsciiInsensitive(s, ".tga_s.tga"))
    {
        base.resize(s.size() - 10);
    }
    else if (EndsWithAsciiInsensitive(s, ".tga_s"))
    {
        base.resize(s.size() - 6);
    }
    else
    {
        return {};
    }
    if (base.empty())
    {
        return {};
    }
    return base + "_s";
}

bool IsD3DefaultPbrBuiltinExpr(const std::string &expr)
{
    const std::string trimmed = TrimAsciiWhitespace(expr);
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

bool CanResolveD3DefaultPbrAsset(const EditorAssetSource *assets, const std::string &expr)
{
    return !expr.empty() && !IsD3DefaultPbrBuiltinExpr(expr) &&
           CanResolveD3ImageFromAssets(assets, expr);
}

bool ShouldUseD3DefaultEmissive(const EditorAssetSource *assets, const D3MaterialDef &matDef)
{
    if (assets == nullptr || matDef.IsNonLightDecal() || matDef.emissiveMap.empty())
    {
        return false;
    }
    return CanResolveD3ImageFromAssets(assets, matDef.emissiveMap);
}

bool TryProbeD3PbrCandidate(const EditorAssetSource *assets, const std::string &baseStem,
                            const std::string &rawStem, const char *suffix, std::string &outFound)
{
    if (!baseStem.empty())
    {
        const std::string primary = baseStem + suffix;
        if (CanResolveD3DefaultPbrAsset(assets, primary))
        {
            outFound = primary;
            return true;
        }
    }
    if (rawStem != baseStem && !rawStem.empty())
    {
        const std::string secondary = rawStem + suffix;
        if (CanResolveD3DefaultPbrAsset(assets, secondary))
        {
            outFound = secondary;
            return true;
        }
    }
    return false;
}

bool TryProbeD3PbrSuffixList(const EditorAssetSource *assets, const std::string &baseStem,
                             const std::string &rawStem, const char *const *suffixes,
                             size_t suffixCount, std::string &outFound)
{
    for (size_t i = 0; i < suffixCount; ++i)
    {
        if (TryProbeD3PbrCandidate(assets, baseStem, rawStem, suffixes[i], outFound))
        {
            return true;
        }
    }
    return false;
}

} // namespace

std::string NormalizeD3MaterialName(const std::string &raw)
{
    std::string out = NormalizeEditorAssetPath(raw);
    return ToLowerAscii(std::move(out));
}

bool IsDoom3ToolNoDrawMaterialName(const std::string &normName)
{
    if (normName.empty())
    {
        return false;
    }
    const std::string lower = ToLowerAscii(normName);
    if (lower == "_nodraw" || lower == "nodraw" || lower == "caulk" ||
        lower == "invisible" || lower == "_tracemodel")
    {
        return true;
    }
    if ((lower.rfind("textures/editor/", 0) == 0 && lower != "textures/editor/portal_sky") ||
        lower.rfind("textures/gui/remap", 0) == 0 ||
        lower.rfind("guisurfs/guiremap", 0) == 0)
    {
        return true;
    }
    if (lower.rfind("textures/common/", 0) != 0)
    {
        return false;
    }
    const std::string tail = lower.substr(16);
    return tail == "caulk" || tail == "clip" || tail == "player_clip" || tail == "monster_clip" ||
           tail == "full_clip" || tail == "movables_clip" || tail == "moveable_clip" ||
           tail == "moveableclipmodel" || tail == "clip_plusmovables" || tail == "ik_clip" ||
           tail == "nodraw" || tail == "trigger" || tail == "visportal" ||
           tail == "areaportal" || tail == "origin" || tail == "shadow" || tail == "shadow2" ||
           tail == "cushion" || tail == "slick" || tail == "nodrop" || tail == "noimpact" ||
           tail == "ladder" || tail == "speaker" || tail == "particle" ||
           tail.rfind("collision", 0) == 0 || tail.rfind("trig", 0) == 0 ||
           tail.rfind("entitygui", 0) == 0 || tail.rfind("nodraw", 0) == 0;
}

bool D3MaterialDef::HasZeroRenderStages() const
{
    return !isImplicitFallback && !hasAnyStageBlock &&
           diffuseMap.empty() && bumpMap.empty() &&
           specularMap.empty() && emissiveMap.empty() && skyCubeMap.empty() &&
           envCubeMap.empty() && stages.empty() && !isSky && !isMirror && !isWater &&
           !isGlass && !isFogLight && !isBlendLight && !isAmbientLight;
}

bool D3MaterialDef::IsCurrentRenderDistortionOnly() const
{
    if (!hasCurrentRenderStage || isImplicitFallback || isSky || isMirror || isWater ||
        isGlass || isDecal || isLightFixtureNoShadow || isFogLight || isBlendLight ||
        isAmbientLight)
    {
        return false;
    }
    if (!diffuseMap.empty() || !bumpMap.empty() || !specularMap.empty() ||
        !skyCubeMap.empty() || !envCubeMap.empty() || !editorImage.empty())
    {
        return false;
    }
    for (const D3MaterialStage &s : stages)
    {
        if (s.usesCurrentRender || s.isNoDraw || s.mapExpr.empty() ||
            s.blend == D3MaterialStage::BlendMode::Add ||
            (s.stageKind != "diffusemap" && s.stageKind != "bumpmap" &&
             s.stageKind != "specularmap" && s.blend == D3MaterialStage::BlendMode::None &&
             s.maskColor))
        {
            continue;
        }
        return false;
    }
    return true;
}

bool D3MaterialDef::IsHelperNoDraw() const
{
    if (isSky)
    {
        return false;
    }
    return noDraw || HasZeroRenderStages() || IsDoom3ToolNoDrawMaterialName(name);
}

bool D3MaterialDef::IsFakeLightFlare() const
{
    if (isFlareDeform)
    {
        return true;
    }
    if (isSpriteDeform || isTubeDeform)
    {
        const std::string lower = ToLowerAscii(name);
        return lower.rfind("textures/sfx/", 0) == 0 &&
               (ContainsAsciiInsensitive(lower, "flare") ||
                ContainsAsciiInsensitive(lower, "smallglow"));
    }
    return false;
}

bool D3MaterialDef::IsNonLightDecal() const
{
    if (!isDecal)
    {
        return false;
    }
    const std::string lower = ToLowerAscii(name);
    return lower.rfind("textures/base_light/", 0) != 0;
}

bool D3MaterialDef::IsLitDiffuseCutoutDecal() const
{
    if (IsHelperNoDraw() || isSky || isWater || isGlass || isMirror || forceOpaque || hasAlphaTest)
    {
        return false;
    }
    if (!isDecal || !translucent || diffuseMap.empty() || !emissiveMap.empty() || !envCubeMap.empty())
    {
        return false;
    }

    static constexpr const char *kSoftDecalKeywords[] = {
        "glass", "frost", "stain", "blood", "splat", "spectrum", "scorch", "burn",
        "smoke", "dust",  "web",   "fog",   "mist",  "water",    "puddle", "slime",
        "drip",
    };
    const std::string lowerName = ToLowerAscii(name);
    for (const char *kw : kSoftDecalKeywords)
    {
        if (lowerName.find(kw) != std::string::npos)
        {
            return false;
        }
    }

    bool hasDiffuseStage = false;
    bool hasAmbientStage = false;
    for (const D3MaterialStage &s : stages)
    {
        if (s.isNoDraw || s.maskColor || s.stageKind == "bumpmap" || s.stageKind == "specularmap" ||
            s.mapExpr.empty())
        {
            continue;
        }
        if (s.usesCurrentRender || s.isSkyBox || s.blend != D3MaterialStage::BlendMode::None)
        {
            return false;
        }
        if (s.stageKind == "diffusemap")
        {
            hasDiffuseStage = true;
        }
        else if (s.stageKind.empty())
        {
            hasAmbientStage = true;
        }
    }
    return hasDiffuseStage || !hasAmbientStage;
}

bool D3MaterialDef::IsOverlayOnly() const
{
    if (IsHelperNoDraw() || isSky || isWater || isGlass || isMirror || forceOpaque)
    {
        return false;
    }
    if (!diffuseMap.empty() && hasAlphaTest)
    {
        return false;
    }
    if (IsLitDiffuseCutoutDecal())
    {
        return false;
    }
    if (isDecal)
    {
        return translucent || diffuseMap.empty();
    }
    if (translucent)
    {
        return true;
    }
    if (!diffuseMap.empty())
    {
        return false;
    }
    bool hasOverlayBlend = false;
    for (const D3MaterialStage &s : stages)
    {
        if (s.usesCurrentRender || s.isSkyBox || s.isNoDraw || s.mapExpr.empty())
        {
            continue;
        }
        if (s.blend == D3MaterialStage::BlendMode::Add ||
            s.blend == D3MaterialStage::BlendMode::Blend ||
            s.blend == D3MaterialStage::BlendMode::Filter ||
            s.blend == D3MaterialStage::BlendMode::InverseFilter ||
            s.blend == D3MaterialStage::BlendMode::Multiply)
        {
            hasOverlayBlend = true;
        }
    }
    return hasOverlayBlend;
}

bool D3MaterialDef::IsPhysicsNonSolid() const
{
    return IsHelperNoDraw() || IsOverlayOnly() || isSky || isWater || isLava ||
           isDecal || nonSolid || isGlass || translucent;
}

std::string D3MaterialDef::PreferredAlbedoExpr() const
{
    if (!diffuseMap.empty())
    {
        return diffuseMap;
    }
    if (!emissiveMap.empty() && !translucent && !isDecal)
    {
        return emissiveMap;
    }
    for (const D3MaterialStage &s : stages)
    {
        if (!s.usesCurrentRender && !s.isSkyBox && !s.isNoDraw && !s.maskColor &&
            s.stageKind != "bumpmap" && s.stageKind != "specularmap" && !s.mapExpr.empty())
        {
            return s.mapExpr;
        }
    }
    if (!editorImage.empty())
    {
        return editorImage;
    }
    return name;
}

void D3MaterialLibrary::Clear()
{
    m_materials.clear();
}

bool D3MaterialLibrary::ParseMtrBuffer(const char *data, size_t size)
{
    const std::vector<MtrToken> tokens = TokenizeMtr(data, size);
    TokenCursor cur(tokens);

    while (!cur.AtEnd())
    {
        const MtrToken first = cur.Consume();
        const std::string lower = ToLowerAscii(first.text);
        if (lower == "table" || lower == "skin" || lower == "guide")
        {
            // Consume optional decl name and optional paren param list before brace block
            while (!cur.AtEnd() && cur.Peek().text != "{" && cur.Peek().text != "}")
            {
                if (cur.Peek().text == "(")
                {
                    cur.SkipParenGroup();
                }
                else
                {
                    cur.Consume();
                }
            }
            cur.SkipBracedBlock();
            continue;
        }

        std::string declName = first.text;
        if (lower == "material" && !cur.AtEnd() && cur.Peek().text != "{")
        {
            declName = cur.Consume().text;
        }

        if (!cur.AtEnd() && cur.Peek().text == "(")
        {
            cur.SkipParenGroup();
        }
        if (cur.AtEnd() || cur.Peek().text != "{")
        {
            continue;
        }

        D3MaterialDef def;
        def.name = NormalizeD3MaterialName(declName);
        ParseMaterialBody(cur, def);
        if (!def.name.empty())
        {
            m_materials[def.name] = std::move(def);
        }
    }

    return true;
}

bool D3MaterialLibrary::LoadFromAssets(const EditorAssetSource *assets)
{
    Clear();
    if (!assets)
    {
        return false;
    }

    std::vector<std::string> mtrPaths;
    std::unordered_set<std::string> seenLower;
    auto pushUniquePath = [&](const std::string &rawPath)
    {
        const std::string norm = NormalizeEditorAssetPath(rawPath);
        const std::string lower = ToLowerAscii(norm);
        if (!lower.empty() && seenLower.insert(lower).second)
        {
            mtrPaths.push_back(norm);
        }
    };

    if (assets->Directories().empty() && assets->Archives().empty())
    {
        // Pure VFS callback mode without directory/archive roots
        std::vector<EditorAssetCatalogEntry> mtrEntries;
        assets->ListFilesWithPrefixAndExtension("materials/", ".mtr", mtrEntries);
        for (const EditorAssetCatalogEntry &entry : mtrEntries)
        {
            pushUniquePath(entry.path);
        }
    }
    else
    {
        // Only scan `dir/materials` when that subdirectory exists so ancestor/root dirs
        // (e.g. $HOME mounted by EditorApp::OpenSceneNow) never trigger unbounded filesystem walks.
        std::error_code ec;
        for (const std::string &dir : assets->Directories())
        {
            const std::filesystem::path matRoot = std::filesystem::path(dir) / "materials";
            if (!std::filesystem::is_directory(matRoot, ec))
            {
                continue;
            }
            for (const auto &entry : std::filesystem::recursive_directory_iterator(
                     matRoot, std::filesystem::directory_options::skip_permission_denied, ec))
            {
                if (!entry.is_regular_file(ec))
                {
                    continue;
                }
                const std::string ext = ToLowerAscii(entry.path().extension().string());
                if (ext != ".mtr")
                {
                    continue;
                }
                const std::filesystem::path rel = std::filesystem::relative(entry.path(), matRoot, ec);
                if (!ec && !rel.empty())
                {
                    pushUniquePath("materials/" + rel.generic_string());
                }
            }
        }

        if (!assets->Archives().empty())
        {
            EditorAssetSource archiveOnly;
            for (const std::string &arch : assets->Archives())
            {
                archiveOnly.AddArchiveOrDirectory(arch);
            }
            std::vector<EditorAssetCatalogEntry> archEntries;
            archiveOnly.ListFilesWithPrefixAndExtension("materials/", ".mtr", archEntries);
            for (const EditorAssetCatalogEntry &entry : archEntries)
            {
                pushUniquePath(entry.path);
            }
        }
    }

    std::sort(mtrPaths.begin(), mtrPaths.end());

    for (const std::string &path : mtrPaths)
    {
        std::vector<uint8_t> bytes;
        if (assets->ReadFile(path, bytes) && !bytes.empty())
        {
            ParseMtrBuffer(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }
    }
    return !m_materials.empty();
}

const D3MaterialDef *D3MaterialLibrary::Find(const std::string &name) const
{
    const std::string key = NormalizeD3MaterialName(name);
    if (key.empty())
    {
        return nullptr;
    }
    auto it = m_materials.find(key);
    if (it != m_materials.end())
    {
        return &it->second;
    }
    const std::string stripped = StripEditorImageExtension(key);
    if (stripped != key)
    {
        it = m_materials.find(stripped);
        if (it != m_materials.end())
        {
            return &it->second;
        }
    }
    return nullptr;
}

std::vector<std::string> D3MaterialLibrary::MaterialNames() const
{
    std::vector<std::string> names;
    names.reserve(m_materials.size());
    for (const auto &kv : m_materials)
    {
        names.push_back(kv.first);
    }
    return names;
}

D3MaterialDef D3MaterialLibrary::ResolveOrImplicit(const std::string &name) const
{
    if (const D3MaterialDef *found = Find(name))
    {
        return *found;
    }
    D3MaterialDef def;
    def.name = NormalizeD3MaterialName(name);
    def.isImplicitFallback = true;
    def.diffuseMap = def.name;
    ApplySurfaceKeywordClassification(def);
    return def;
}

std::shared_ptr<const D3MaterialLibrary> GetCachedD3MaterialLibrary(const EditorAssetSource *assets)
{
    if (!assets)
    {
        return nullptr;
    }

    static std::mutex cacheMutex;
    static std::string cachedKey;
    static std::shared_ptr<const D3MaterialLibrary> cachedLib;

    std::string key;
    for (const std::string &d : assets->Directories())
    {
        key += "D:" + d + ";";
    }
    for (const std::string &a : assets->Archives())
    {
        key += "A:" + a + ";";
    }

    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (cachedLib && cachedKey == key)
        {
            return cachedLib;
        }
    }

    auto lib = std::make_shared<D3MaterialLibrary>();
    lib->LoadFromAssets(assets);

    std::lock_guard<std::mutex> lock(cacheMutex);
    cachedKey = std::move(key);
    cachedLib = lib;
    return cachedLib;
}

EditorOverlayStage BuildD3OverlayStage(const EditorAssetSource *assets,
                                       const D3MaterialDef &matDef,
                                       const EditorTexture *cachedTex)
{
    const D3MaterialStage *chosen = nullptr;
    for (const D3MaterialStage &s : matDef.stages)
    {
        if (s.usesCurrentRender || s.isSkyBox || s.maskColor || s.isNoDraw ||
            s.stageKind == "bumpmap" || s.stageKind == "specularmap" || s.mapExpr.empty())
        {
            continue;
        }
        chosen = &s;
        if (s.blend != D3MaterialStage::BlendMode::None)
        {
            break;
        }
    }

    std::string mapExpr = chosen ? chosen->mapExpr : matDef.PreferredAlbedoExpr();
    if (mapExpr.empty())
    {
        mapExpr = matDef.name;
    }

    EditorOverlayStage stage;
    stage.map = mapExpr;
    stage.blended = true;
    stage.alphaTested = matDef.hasAlphaTest;

    if (!chosen)
    {
        ApplyAlphaOverlayStage(assets, matDef, cachedTex, mapExpr, stage);
        return stage;
    }

    switch (chosen->blend)
    {
    case D3MaterialStage::BlendMode::Add:
        if (matDef.IsNonLightDecal())
        {
            ApplyAlphaOverlayStage(assets, matDef, cachedTex, mapExpr, stage);
        }
        else
        {
            stage.additive = true;
            stage.blendSrc = QR_BLEND_FACTOR_ONE;
            stage.blendDst = QR_BLEND_FACTOR_ONE;
        }
        break;
    case D3MaterialStage::BlendMode::Filter:
    case D3MaterialStage::BlendMode::Multiply:
        stage.filter = true;
        stage.darkenDecal = matDef.isDecal;
        stage.blendSrc = QR_BLEND_FACTOR_DST_COLOR;
        stage.blendDst = QR_BLEND_FACTOR_ZERO;
        break;
    case D3MaterialStage::BlendMode::InverseFilter:
        stage.filter = true;
        stage.darkenDecal = true;
        stage.blendSrc = QR_BLEND_FACTOR_ZERO;
        stage.blendDst = QR_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        break;
    case D3MaterialStage::BlendMode::Blend:
    case D3MaterialStage::BlendMode::Custom:
    case D3MaterialStage::BlendMode::None:
        ApplyAlphaOverlayStage(assets, matDef, cachedTex, mapExpr, stage);
        break;
    }
    return stage;
}

void ResolveD3DefaultPbrMaps(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                             std::string &outNormal, std::string &outHeight,
                             std::string &outGloss)
{
    outNormal.clear();
    outHeight.clear();
    outGloss.clear();
    if (!assets || IsD3DefaultPbrSkipMaterial(matDef))
    {
        return;
    }

    const std::string rawStem = DeriveD3DiffuseStem(matDef, false);
    const std::string baseStem = DeriveD3DiffuseStem(matDef, true);

    if (!matDef.bumpMap.empty())
    {
        if (!IsD3DefaultPbrBuiltinExpr(matDef.bumpMap) &&
            CanResolveD3ImageFromAssets(assets, matDef.bumpMap))
        {
            outNormal = matDef.bumpMap;
        }
    }
    if (outNormal.empty())
    {
        std::string found;
        if (TryProbeD3PbrCandidate(assets, baseStem, rawStem, "_local", found))
        {
            outNormal = found;
        }
        else
        {
            static constexpr const char *kHeightSuffixes[] = { "_h", "_bmp", "_b" };
            if (TryProbeD3PbrSuffixList(assets, baseStem, rawStem, kHeightSuffixes,
                                        std::size(kHeightSuffixes), found))
            {
                outNormal = "heightmap(" + found + ", 4)";
            }
        }
    }

    if (!outNormal.empty())
    {
        std::string extracted;
        if (ExtractD3HeightmapPath(outNormal, extracted) &&
            CanResolveD3DefaultPbrAsset(assets, extracted))
        {
            outHeight = extracted;
        }
    }
    if (outHeight.empty())
    {
        static constexpr const char *kHeightSuffixes[] = { "_h", "_bmp", "_b" };
        TryProbeD3PbrSuffixList(assets, baseStem, rawStem, kHeightSuffixes,
                                std::size(kHeightSuffixes), outHeight);
    }

    if (!matDef.isGlass && !matDef.isMirror)
    {
        if (!matDef.specularMap.empty() && !IsD3DefaultPbrBuiltinExpr(matDef.specularMap))
        {
            if (CanResolveD3ImageFromAssets(assets, matDef.specularMap))
            {
                outGloss = matDef.specularMap;
            }
            else
            {
                const std::string repaired = RepairD3SpecularTypo(matDef.specularMap);
                if (!repaired.empty() && CanResolveD3DefaultPbrAsset(assets, repaired))
                {
                    outGloss = repaired;
                }
            }
        }
        if (outGloss.empty())
        {
            static constexpr const char *kGlossSuffixes[] = { "_s", "_spec" };
            TryProbeD3PbrSuffixList(assets, baseStem, rawStem, kGlossSuffixes,
                                    std::size(kGlossSuffixes), outGloss);
        }
    }
}

bool BuildD3EditorTexture(const EditorAssetSource *assets, const D3MaterialDef &matDef,
                          EditorTexture &outTex)
{
    outTex = EditorTexture{};
    outTex.name = matDef.name;
    outTex.twoSided = matDef.twoSided;
    outTex.isMirrorShader = matDef.isMirror;
    outTex.isCutoutUnderlay = matDef.hasAlphaTest;
    outTex.isNonTracedOverlay = matDef.IsOverlayOnly();
    outTex.defaultBaseTexture = matDef.PreferredAlbedoExpr();
    const bool allowAutoEmissive = !matDef.IsNonLightDecal();
    outTex.defaultEmissiveTexture =
        ShouldUseD3DefaultEmissive(assets, matDef) ? matDef.emissiveMap : std::string();
    outTex.isEmissiveShader = allowAutoEmissive && !matDef.emissiveMap.empty();
    ResolveD3DefaultPbrMaps(assets, matDef, outTex.defaultNormalTexture,
                            outTex.defaultHeightTexture, outTex.defaultGlossTexture);

    std::string resolved;
    const std::string primaryExpr = matDef.PreferredAlbedoExpr();
    bool loaded = false;
    if (!primaryExpr.empty())
    {
        loaded = LoadD3ImageFromAssets(assets, primaryExpr, outTex.rgba, outTex.width, outTex.height,
                                       resolved, nullptr);
    }
    if (!loaded && !matDef.editorImage.empty() && matDef.editorImage != primaryExpr)
    {
        loaded = LoadD3ImageFromAssets(assets, matDef.editorImage, outTex.rgba, outTex.width,
                                       outTex.height, resolved, nullptr);
    }
    if (!loaded && !matDef.name.empty() && matDef.name != primaryExpr)
    {
        loaded = LoadD3ImageFromAssets(assets, matDef.name, outTex.rgba, outTex.width,
                                       outTex.height, resolved, nullptr);
    }
    if (!loaded || outTex.width == 0 || outTex.height == 0 || outTex.rgba.empty())
    {
        outTex.width = 4;
        outTex.height = 4;
        outTex.rgba.assign(4u * 4u * 4u, 192u);
        for (size_t i = 3; i < outTex.rgba.size(); i += 4)
        {
            outTex.rgba[i] = 255u;
        }
    }

    const bool litCutoutDecal = matDef.IsLitDiffuseCutoutDecal();
    const bool keepAlpha = matDef.hasAlphaTest || matDef.translucent || matDef.isGlass ||
                           matDef.isWater || matDef.isDecal || litCutoutDecal;
    if (!keepAlpha)
    {
        for (size_t i = 3; i < outTex.rgba.size(); i += 4)
        {
            outTex.rgba[i] = 255u;
        }
    }
    else if (litCutoutDecal && !D3RgbaHasTransparentAlpha(outTex.rgba))
    {
        ApplyNormalizedLumaCutoutAlpha(outTex.rgba);
    }

    const size_t pixelCount = static_cast<size_t>(outTex.width) * static_cast<size_t>(outTex.height);

    if (allowAutoEmissive && !matDef.emissiveMap.empty() && assets)
    {
        std::vector<uint8_t> emRgba;
        uint32_t emW = 0, emH = 0;
        std::string emPath;
        if (LoadD3ImageFromAssets(assets, matDef.emissiveMap, emRgba, emW, emH, emPath, nullptr) &&
            emW > 0 && emH > 0)
        {
            if (emW != outTex.width || emH != outTex.height)
            {
                std::vector<uint8_t> resampled;
                ResampleD3Rgba8(emRgba, static_cast<int>(emW), static_cast<int>(emH),
                                static_cast<int>(outTex.width), static_cast<int>(outTex.height), resampled);
                emRgba = std::move(resampled);
            }
            if (emRgba.size() >= pixelCount * 4u)
            {
                const bool blendEmissiveIntoAlbedo = (primaryExpr != matDef.emissiveMap);
                outTex.fullbright.resize(pixelCount, 0u);
                double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumW = 0.0;
                for (size_t i = 0; i < pixelCount; ++i)
                {
                    const uint8_t r = emRgba[i * 4 + 0];
                    const uint8_t g = emRgba[i * 4 + 1];
                    const uint8_t b = emRgba[i * 4 + 2];
                    const uint8_t lum = std::max(r, std::max(g, b));
                    if (lum > 16u)
                    {
                        outTex.fullbright[i] = lum;
                        if (blendEmissiveIntoAlbedo)
                        {
                            outTex.rgba[i * 4 + 0] = static_cast<uint8_t>(
                                std::min<int>(255, static_cast<int>(outTex.rgba[i * 4 + 0]) + r));
                            outTex.rgba[i * 4 + 1] = static_cast<uint8_t>(
                                std::min<int>(255, static_cast<int>(outTex.rgba[i * 4 + 1]) + g));
                            outTex.rgba[i * 4 + 2] = static_cast<uint8_t>(
                                std::min<int>(255, static_cast<int>(outTex.rgba[i * 4 + 2]) + b));
                        }
                        const double w = static_cast<double>(lum) / 255.0;
                        sumR += static_cast<double>(r) * w;
                        sumG += static_cast<double>(g) * w;
                        sumB += static_cast<double>(b) * w;
                        sumW += w;
                    }
                }
                outTex.surfaceLightValue = std::max(1.0f, matDef.emissiveScale);
                if (sumW > 0.0)
                {
                    outTex.hasSurfaceLightColor = true;
                    outTex.surfaceLightColor[0] = static_cast<float>(sumR / (sumW * 255.0));
                    outTex.surfaceLightColor[1] = static_cast<float>(sumG / (sumW * 255.0));
                    outTex.surfaceLightColor[2] = static_cast<float>(sumB / (sumW * 255.0));
                }
            }
        }
    }

    if (outTex.isNonTracedOverlay)
    {
        outTex.shaderStages.clear();
        outTex.shaderStages.push_back(BuildD3OverlayStage(assets, matDef, &outTex));
        outTex.baseStageIndex = 0u;
    }

    return true;
}

bool PopulateD3MaterialDefaults(const EditorAssetSource *assets, const std::string &materialName,
                                EditorTexture &outDefaults)
{
    outDefaults.isMirrorShader = false;
    outDefaults.isEmissiveShader = false;
    outDefaults.defaultNormalTexture.clear();
    outDefaults.defaultHeightTexture.clear();
    outDefaults.defaultGlossTexture.clear();
    outDefaults.defaultEmissiveTexture.clear();
    if (!assets || materialName.empty())
    {
        return false;
    }
    const std::shared_ptr<const D3MaterialLibrary> matLib = GetCachedD3MaterialLibrary(assets);
    if (!matLib)
    {
        return false;
    }
    const D3MaterialDef matDef = matLib->ResolveOrImplicit(materialName);
    outDefaults.isMirrorShader = matDef.isMirror;
    const bool allowAutoEmissive = !matDef.IsNonLightDecal();
    outDefaults.defaultEmissiveTexture =
        ShouldUseD3DefaultEmissive(assets, matDef) ? matDef.emissiveMap : std::string();
    outDefaults.isEmissiveShader = allowAutoEmissive && !matDef.emissiveMap.empty();
    ResolveD3DefaultPbrMaps(assets, matDef, outDefaults.defaultNormalTexture,
                            outDefaults.defaultHeightTexture, outDefaults.defaultGlossTexture);
    return true;
}

bool SanitizeD3ScreenshotPath(const std::string &rawPath, std::string &outSafePath)
{
    outSafePath.clear();
    if (rawPath.empty())
    {
        return false;
    }

    for (char ch : rawPath)
    {
        if (static_cast<unsigned char>(ch) < 32u || ch == ':')
        {
            return false;
        }
    }

    if (rawPath.front() == '/' || rawPath.front() == '\\')
    {
        return false;
    }

    std::string normalized;
    normalized.reserve(rawPath.size());
    bool prevSlash = false;
    for (char ch : rawPath)
    {
        char mapped = (ch == '\\') ? '/' : ch;
        if (mapped == '/')
        {
            if (prevSlash)
            {
                continue;
            }
            prevSlash = true;
        }
        else
        {
            prevSlash = false;
        }
        normalized.push_back(mapped);
    }

    while (!normalized.empty() && normalized.back() == '/')
    {
        normalized.pop_back();
    }
    if (normalized.empty())
    {
        return false;
    }

    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= normalized.size())
    {
        const size_t slash = normalized.find('/', start);
        const std::string seg =
            (slash == std::string::npos) ? normalized.substr(start)
                                         : normalized.substr(start, slash - start);
        if (seg.empty() || seg == "." || seg == "..")
        {
            return false;
        }
        segments.push_back(seg);
        if (slash == std::string::npos)
        {
            break;
        }
        start = slash + 1;
    }

    if (segments.empty())
    {
        return false;
    }

    for (size_t i = 0; i < segments.size(); ++i)
    {
        if (i > 0)
        {
            outSafePath.push_back('/');
        }
        outSafePath += segments[i];
    }
    return true;
}
