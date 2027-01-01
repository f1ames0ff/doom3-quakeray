#include "D3Decl.h"

#include "Assets.h"
#include "D3Material.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <mutex>

namespace
{

std::string ToLowerDecl(std::string_view s)
{
    std::string out(s);
    for (char &c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string NormalizeSkinName(std::string_view raw)
{
    return ToLowerDecl(NormalizeEditorAssetPath(raw));
}

std::string StripSkinsPrefixAndExt(std::string_view raw)
{
    std::string s = NormalizeSkinName(raw);
    if (s.rfind("skins/", 0u) == 0u)
    {
        s.erase(0u, 6u);
    }
    if (s.size() > 5u && s.compare(s.size() - 5u, 5u, ".skin") == 0)
    {
        s.resize(s.size() - 5u);
    }
    return s;
}

struct DeclLexer
{
    const char *data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    void SkipWhitespaceAndComments()
    {
        while (pos < size)
        {
            const unsigned char c = static_cast<unsigned char>(data[pos]);
            if (std::isspace(c))
            {
                ++pos;
                continue;
            }
            if (c == '/' && pos + 1 < size && data[pos + 1] == '/')
            {
                pos += 2;
                while (pos < size && data[pos] != '\n')
                {
                    ++pos;
                }
                continue;
            }
            if (c == '/' && pos + 1 < size && data[pos + 1] == '*')
            {
                pos += 2;
                while (pos + 1 < size && !(data[pos] == '*' && data[pos + 1] == '/'))
                {
                    ++pos;
                }
                pos = std::min(size, pos + 2);
                continue;
            }
            break;
        }
    }

    bool ReadToken(std::string &out, bool *wasQuoted = nullptr)
    {
        if (wasQuoted != nullptr)
        {
            *wasQuoted = false;
        }
        SkipWhitespaceAndComments();
        if (pos >= size)
        {
            return false;
        }
        const char c = data[pos];
        if (c == '{' || c == '}' || c == '(' || c == ')')
        {
            out.assign(1, c);
            ++pos;
            return true;
        }
        if (c == '"')
        {
            if (wasQuoted != nullptr)
            {
                *wasQuoted = true;
            }
            ++pos;
            out.clear();
            while (pos < size && data[pos] != '"')
            {
                if (data[pos] == '\\' && pos + 1 < size &&
                    (data[pos + 1] == '"' || data[pos + 1] == '\\'))
                {
                    out.push_back(data[pos + 1]);
                    pos += 2;
                    continue;
                }
                out.push_back(data[pos++]);
            }
            if (pos < size && data[pos] == '"')
            {
                ++pos;
            }
            return true;
        }
        out.clear();
        while (pos < size)
        {
            const unsigned char ch = static_cast<unsigned char>(data[pos]);
            if (std::isspace(ch) || ch == '{' || ch == '}' || ch == '(' || ch == ')' || ch == '"')
            {
                break;
            }
            if (ch == '/' && pos + 1 < size && (data[pos + 1] == '/' || data[pos + 1] == '*'))
            {
                break;
            }
            out.push_back(static_cast<char>(ch));
            ++pos;
        }
        return !out.empty();
    }

    bool PeekToken(std::string &out)
    {
        const size_t saved = pos;
        const bool ok = ReadToken(out);
        pos = saved;
        return ok;
    }

    void SkipBracedBlock()
    {
        int depth = 1;
        std::string tok;
        while (depth > 0 && ReadToken(tok))
        {
            if (tok == "{")
            {
                ++depth;
            }
            else if (tok == "}")
            {
                --depth;
            }
        }
    }
};

void SkipToEndOfLine(DeclLexer &lex)
{
    while (lex.pos < lex.size && lex.data[lex.pos] != '\n')
    {
        if (lex.data[lex.pos] == '{')
        {
            ++lex.pos;
            lex.SkipBracedBlock();
            continue;
        }
        if (lex.data[lex.pos] == '}')
        {
            break;
        }
        ++lex.pos;
    }
}

void ParseEntityDefBlock(DeclLexer &lex, const std::string &rawName,
                         std::unordered_map<std::string, D3EntityDef> &outDefs)
{
    std::string tok;
    if (!lex.ReadToken(tok) || tok != "{")
    {
        return;
    }
    D3EntityDef def;
    def.name = ToLowerDecl(rawName);
    std::string key;
    std::string val;
    while (lex.ReadToken(key))
    {
        if (key == "}")
        {
            break;
        }
        if (key == "{")
        {
            lex.SkipBracedBlock();
            continue;
        }
        if (!lex.ReadToken(val))
        {
            break;
        }
        const std::string keyLower = ToLowerDecl(key);
        if (keyLower == "inherit")
        {
            def.inheritName = ToLowerDecl(val);
        }
        def.dict[keyLower] = val;
    }
    outDefs[def.name] = std::move(def);
}

void ParseModelOffset(DeclLexer &lex, D3ModelDecl &decl)
{
    std::string tok;
    if (!lex.PeekToken(tok) || tok != "(")
    {
        SkipToEndOfLine(lex);
        return;
    }
    lex.ReadToken(tok); // "("
    for (int i = 0; i < 3; ++i)
    {
        if (!lex.ReadToken(tok) || tok == ")")
        {
            return;
        }
        decl.offset[i] = std::strtof(tok.c_str(), nullptr);
    }
    if (lex.PeekToken(tok) && tok == ")")
    {
        lex.ReadToken(tok);
    }
    decl.hasOffset = true;
}

void ParseModelAnim(DeclLexer &lex, D3ModelDecl &decl)
{
    std::string alias;
    std::string animPath;
    if (!lex.ReadToken(alias) || alias == "}")
    {
        return;
    }
    if (!lex.ReadToken(animPath) || animPath == "}")
    {
        return;
    }
    // Some model defs have comma-separated blend anim lists or trailing { frame ... } event blocks.
    const size_t comma = animPath.find(',');
    if (comma != std::string::npos)
    {
        animPath.resize(comma);
    }
    const std::string normPath = ToLowerDecl(NormalizeEditorAssetPath(animPath));
    if (!normPath.empty() && normPath.rfind(".md5anim") != std::string::npos)
    {
        decl.anims.push_back({ alias, normPath });
    }
    SkipToEndOfLine(lex);
}

void ParseModelDefBlock(DeclLexer &lex, const std::string &rawName,
                        std::unordered_map<std::string, D3ModelDecl> &outModels)
{
    std::string tok;
    if (!lex.ReadToken(tok) || tok != "{")
    {
        return;
    }
    D3ModelDecl decl;
    decl.name = ToLowerDecl(rawName);
    std::string key;
    while (lex.ReadToken(key))
    {
        if (key == "}")
        {
            break;
        }
        if (key == "{")
        {
            lex.SkipBracedBlock();
            continue;
        }
        const std::string keyLower = ToLowerDecl(key);
        if (keyLower == "inherit")
        {
            std::string val;
            if (lex.ReadToken(val))
            {
                decl.inheritName = ToLowerDecl(val);
            }
        }
        else if (keyLower == "mesh")
        {
            std::string val;
            if (lex.ReadToken(val))
            {
                decl.mesh = ToLowerDecl(NormalizeEditorAssetPath(val));
            }
        }
        else if (keyLower == "skin")
        {
            std::string val;
            if (lex.ReadToken(val))
            {
                decl.skin = NormalizeSkinName(val);
            }
        }
        else if (keyLower == "offset")
        {
            ParseModelOffset(lex, decl);
        }
        else if (keyLower == "anim")
        {
            ParseModelAnim(lex, decl);
        }
        else
        {
            SkipToEndOfLine(lex);
        }
    }
    outModels[decl.name] = std::move(decl);
}

void ParseSkinDefBlock(DeclLexer &lex, const std::string &rawName,
                       std::unordered_map<std::string, D3SkinDecl> &outSkins)
{
    std::string tok;
    if (!lex.ReadToken(tok) || tok != "{")
    {
        return;
    }
    D3SkinDecl skin;
    skin.name = NormalizeSkinName(rawName);
    std::string first;
    std::string second;
    while (lex.ReadToken(first))
    {
        if (first == "}")
        {
            break;
        }
        if (first == "{")
        {
            lex.SkipBracedBlock();
            continue;
        }
        if (!lex.ReadToken(second) || second == "}")
        {
            break;
        }
        if (ToLowerDecl(first) == "model")
        {
            skin.associatedModels.push_back(ToLowerDecl(NormalizeEditorAssetPath(second)));
            continue;
        }
        const std::string fromNorm = (first == "*") ? std::string("*")
                                                    : NormalizeD3MaterialName(first);
        const std::string toNorm = NormalizeD3MaterialName(second);
        if (!fromNorm.empty() && !toNorm.empty())
        {
            skin.remaps.emplace_back(fromNorm, toNorm);
        }
    }
    outSkins[skin.name] = std::move(skin);
}

bool ContainsInsensitive(std::string_view hay, std::string_view needle)
{
    return hay.find(needle) != std::string_view::npos;
}

bool StartsWithDecl(std::string_view s, std::string_view prefix)
{
    return s.size() >= prefix.size() && s.compare(0u, prefix.size(), prefix) == 0;
}

} // namespace

void D3DeclLibrary::Clear()
{
    m_entityDefs.clear();
    m_modelDecls.clear();
    m_skinDecls.clear();
}

bool D3DeclLibrary::ParseDefBuffer(const char *data, size_t size)
{
    if (data == nullptr || size == 0u)
    {
        return false;
    }
    DeclLexer lex{ data, size, 0u };
    std::string tok;
    std::string name;
    while (lex.ReadToken(tok))
    {
        if (tok == "{")
        {
            lex.SkipBracedBlock();
            continue;
        }
        const std::string kw = ToLowerDecl(tok);
        if (kw == "entitydef")
        {
            if (lex.ReadToken(name))
            {
                ParseEntityDefBlock(lex, name, m_entityDefs);
            }
        }
        else if (kw == "model")
        {
            if (lex.ReadToken(name))
            {
                ParseModelDefBlock(lex, name, m_modelDecls);
            }
        }
        else if (kw == "skin")
        {
            if (lex.ReadToken(name))
            {
                ParseSkinDefBlock(lex, name, m_skinDecls);
            }
        }
    }
    return true;
}

bool D3DeclLibrary::ParseSkinBuffer(const char *data, size_t size)
{
    if (data == nullptr || size == 0u)
    {
        return false;
    }
    DeclLexer lex{ data, size, 0u };
    std::string tok;
    std::string name;
    while (lex.ReadToken(tok))
    {
        if (tok == "{")
        {
            lex.SkipBracedBlock();
            continue;
        }
        if (ToLowerDecl(tok) == "skin" && lex.ReadToken(name))
        {
            ParseSkinDefBlock(lex, name, m_skinDecls);
        }
    }
    return true;
}

bool D3DeclLibrary::LoadFromAssets(const EditorAssetSource *assets)
{
    Clear();
    if (assets == nullptr)
    {
        return false;
    }
    std::vector<EditorAssetCatalogEntry> files;
    std::vector<uint8_t> bytes;

    assets->ListFilesWithPrefixAndExtension("def/", ".def", files);
    std::sort(files.begin(), files.end(),
              [](const EditorAssetCatalogEntry &a, const EditorAssetCatalogEntry &b) {
                  return a.path < b.path;
              });
    for (const EditorAssetCatalogEntry &entry : files)
    {
        if (assets->ReadFile(entry.path, bytes) && !bytes.empty())
        {
            ParseDefBuffer(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }
    }

    files.clear();
    assets->ListFilesWithPrefixAndExtension("skins/", ".skin", files);
    std::sort(files.begin(), files.end(),
              [](const EditorAssetCatalogEntry &a, const EditorAssetCatalogEntry &b) {
                  return a.path < b.path;
              });
    for (const EditorAssetCatalogEntry &entry : files)
    {
        if (assets->ReadFile(entry.path, bytes) && !bytes.empty())
        {
            ParseSkinBuffer(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }
    }
    return !m_entityDefs.empty() || !m_modelDecls.empty() || !m_skinDecls.empty();
}

const D3EntityDef *D3DeclLibrary::FindEntityDef(const std::string &name) const
{
    const auto it = m_entityDefs.find(ToLowerDecl(name));
    return it != m_entityDefs.end() ? &it->second : nullptr;
}

const D3ModelDecl *D3DeclLibrary::FindModelDecl(const std::string &name) const
{
    const auto it = m_modelDecls.find(ToLowerDecl(name));
    return it != m_modelDecls.end() ? &it->second : nullptr;
}

const D3SkinDecl *D3DeclLibrary::FindSkinDecl(const std::string &name) const
{
    if (name.empty())
    {
        return nullptr;
    }
    const std::string exact = NormalizeSkinName(name);
    if (const auto it = m_skinDecls.find(exact); it != m_skinDecls.end())
    {
        return &it->second;
    }
    const std::string stripped = StripSkinsPrefixAndExt(name);
    for (const auto &kv : m_skinDecls)
    {
        if (StripSkinsPrefixAndExt(kv.first) == stripped)
        {
            return &kv.second;
        }
    }
    return nullptr;
}

void D3DeclLibrary::ResolveEntityDefRecursive(
    const std::string &nameLower, std::unordered_set<std::string> &visiting,
    std::unordered_map<std::string, std::string> &outDict) const
{
    if (nameLower.empty() || !visiting.insert(nameLower).second)
    {
        return;
    }
    const auto it = m_entityDefs.find(nameLower);
    if (it != m_entityDefs.end())
    {
        if (!it->second.inheritName.empty())
        {
            ResolveEntityDefRecursive(it->second.inheritName, visiting, outDict);
        }
        for (const auto &kv : it->second.dict)
        {
            if (kv.first != "inherit")
            {
                outDict[kv.first] = kv.second;
            }
        }
    }
    visiting.erase(nameLower);
}

std::unordered_map<std::string, std::string> D3DeclLibrary::ResolveEntityDict(
    const std::string &className,
    const std::vector<std::pair<std::string, std::string>> &instanceKeyValues) const
{
    std::unordered_map<std::string, std::string> out;
    std::unordered_set<std::string> visiting;
    ResolveEntityDefRecursive(ToLowerDecl(className), visiting, out);
    for (const auto &kv : instanceKeyValues)
    {
        out[ToLowerDecl(kv.first)] = kv.second;
    }
    return out;
}

bool D3DeclLibrary::ResolveModelDeclRecursive(const std::string &nameLower,
                                              std::unordered_set<std::string> &visiting,
                                              D3ModelDecl &outDecl) const
{
    if (nameLower.empty() || !visiting.insert(nameLower).second)
    {
        return false;
    }
    const auto it = m_modelDecls.find(nameLower);
    if (it == m_modelDecls.end())
    {
        visiting.erase(nameLower);
        return false;
    }
    const D3ModelDecl &cur = it->second;
    if (!cur.inheritName.empty())
    {
        ResolveModelDeclRecursive(cur.inheritName, visiting, outDecl);
    }
    outDecl.name = cur.name;
    if (!cur.mesh.empty())
    {
        outDecl.mesh = cur.mesh;
    }
    if (!cur.skin.empty())
    {
        outDecl.skin = cur.skin;
    }
    if (cur.hasOffset)
    {
        outDecl.offset[0] = cur.offset[0];
        outDecl.offset[1] = cur.offset[1];
        outDecl.offset[2] = cur.offset[2];
        outDecl.hasOffset = true;
    }
    for (const D3ModelAnimDecl &anim : cur.anims)
    {
        bool replaced = false;
        const std::string aliasLower = ToLowerDecl(anim.alias);
        for (D3ModelAnimDecl &existing : outDecl.anims)
        {
            if (ToLowerDecl(existing.alias) == aliasLower)
            {
                existing = anim;
                replaced = true;
                break;
            }
        }
        if (!replaced)
        {
            outDecl.anims.push_back(anim);
        }
    }
    visiting.erase(nameLower);
    return true;
}

bool D3DeclLibrary::ResolveModelDecl(const std::string &name, D3ModelDecl &outDecl) const
{
    outDecl = D3ModelDecl{};
    std::unordered_set<std::string> visiting;
    return ResolveModelDeclRecursive(ToLowerDecl(name), visiting, outDecl);
}

std::vector<D3ModelDecl> D3DeclLibrary::FindModelDeclsForMesh(const std::string &meshPath) const
{
    std::vector<D3ModelDecl> out;
    const std::string want = ToLowerDecl(NormalizeEditorAssetPath(meshPath));
    if (want.empty())
    {
        return out;
    }
    for (const auto &kv : m_modelDecls)
    {
        D3ModelDecl resolved;
        if (ResolveModelDecl(kv.first, resolved) && resolved.mesh == want)
        {
            out.push_back(std::move(resolved));
        }
    }
    std::sort(out.begin(), out.end(),
              [](const D3ModelDecl &a, const D3ModelDecl &b) { return a.name < b.name; });
    return out;
}

std::string D3DeclLibrary::RemapSkinMaterial(const std::string &skinName,
                                             const std::string &materialName) const
{
    const std::string normMat = NormalizeD3MaterialName(materialName);
    const D3SkinDecl *skin = FindSkinDecl(skinName);
    if (skin == nullptr || skin->remaps.empty())
    {
        return normMat;
    }
    const std::string *wildcardTo = nullptr;
    for (const auto &remap : skin->remaps)
    {
        if (remap.first == "*")
        {
            wildcardTo = &remap.second;
        }
        else if (remap.first == normMat)
        {
            return remap.second;
        }
    }
    return wildcardTo != nullptr ? *wildcardTo : normMat;
}

std::vector<const D3SkinDecl *> D3DeclLibrary::FindSkinsMatchingMaterials(
    const std::string &modelPath, const std::unordered_set<std::string> &materials) const
{
    std::vector<const D3SkinDecl *> out;
    const std::string modelLower = ToLowerDecl(NormalizeEditorAssetPath(modelPath));
    for (const auto &kv : m_skinDecls)
    {
        const D3SkinDecl &skin = kv.second;
        bool matched = false;
        if (!modelLower.empty())
        {
            for (const std::string &m : skin.associatedModels)
            {
                if (m == modelLower)
                {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
        {
            for (const auto &remap : skin.remaps)
            {
                if (remap.first != "*" && materials.count(remap.first) != 0u)
                {
                    matched = true;
                    break;
                }
            }
        }
        if (matched)
        {
            out.push_back(&skin);
        }
    }
    std::sort(out.begin(), out.end(),
              [](const D3SkinDecl *a, const D3SkinDecl *b) { return a->name < b->name; });
    return out;
}

std::shared_ptr<const D3DeclLibrary> GetCachedD3DeclLibrary(const EditorAssetSource *assets)
{
    if (assets == nullptr)
    {
        return nullptr;
    }
    static std::mutex cacheMutex;
    static std::string cachedKey;
    static std::shared_ptr<const D3DeclLibrary> cachedLib;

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

    auto lib = std::make_shared<D3DeclLibrary>();
    lib->LoadFromAssets(assets);
    std::lock_guard<std::mutex> lock(cacheMutex);
    cachedKey = std::move(key);
    cachedLib = lib;
    return cachedLib;
}

EditorEntityCategory ClassifyD3EntityCategory(
    const std::string &className, const std::unordered_map<std::string, std::string> &resolvedDict)
{
    const std::string cls = ToLowerDecl(className);
    const auto scIt = resolvedDict.find("spawnclass");
    const std::string sc = scIt != resolvedDict.end() ? ToLowerDecl(scIt->second) : std::string();

    if (cls == "light" || StartsWithDecl(cls, "light_") || ContainsInsensitive(cls, "swinglight") ||
        ContainsInsensitive(cls, "lamp") || ContainsInsensitive(cls, "fixture") ||
        ContainsInsensitive(cls, "lantern") || ContainsInsensitive(cls, "chandelier") ||
        ContainsInsensitive(cls, "sconce"))
    {
        return EditorEntityCategory::LightFixture;
    }
    if (StartsWithDecl(cls, "monster_") || StartsWithDecl(cls, "char_") ||
        StartsWithDecl(cls, "npc_") || StartsWithDecl(cls, "env_ragdoll") ||
        StartsWithDecl(cls, "ai_") || ContainsInsensitive(sc, "idai") ||
        ContainsInsensitive(sc, "idactor") || ContainsInsensitive(sc, "idafentity_base"))
    {
        return EditorEntityCategory::CharacterMonster;
    }
    if (StartsWithDecl(cls, "item_") || StartsWithDecl(cls, "ammo_") ||
        StartsWithDecl(cls, "weapon_") || StartsWithDecl(cls, "powerup_") ||
        ContainsInsensitive(sc, "iditem") || ContainsInsensitive(sc, "idmoveableitem"))
    {
        return EditorEntityCategory::ItemWeapon;
    }
    if (StartsWithDecl(cls, "moveable_") || cls == "func_fracture" ||
        ContainsInsensitive(sc, "idmoveable"))
    {
        return EditorEntityCategory::MoveableProp;
    }
    return EditorEntityCategory::Environment;
}
