#pragma once

#include "Scene.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class EditorAssetSource;

// Pure C++20 Doom 3 def/*.def (entityDef, model) and skins/*.skin declaration library.
// Shared identically between dhewm3 and quakerayeditor via d3_qray_adapter.

struct D3EntityDef
{
    std::string name;
    std::string inheritName;
    std::unordered_map<std::string, std::string> dict;
};

struct D3ModelAnimDecl
{
    std::string alias;
    std::string path; // normalized lowercase path to .md5anim
};

struct D3ModelDecl
{
    std::string name;
    std::string inheritName;
    std::string mesh; // normalized path to .md5mesh / .lwo / .ase
    std::string skin; // optional default skin name
    float offset[3] = { 0.0f, 0.0f, 0.0f };
    bool hasOffset = false;
    std::vector<D3ModelAnimDecl> anims;
};

struct D3SkinDecl
{
    std::string name; // normalized lowercase skin name (e.g. "skins/storagecabgen")
    std::vector<std::string> associatedModels;
    std::vector<std::pair<std::string, std::string>> remaps; // (from, to), "*" wildcard supported
};

class D3DeclLibrary
{
public:
    void Clear();
    bool LoadFromAssets(const EditorAssetSource *assets);
    bool ParseDefBuffer(const char *data, size_t size);
    bool ParseSkinBuffer(const char *data, size_t size);

    const D3EntityDef *FindEntityDef(const std::string &name) const;
    const D3ModelDecl *FindModelDecl(const std::string &name) const;
    const D3SkinDecl *FindSkinDecl(const std::string &name) const;

    // Resolves entityDef inheritance (cycle-safe), merging instanceKeyValues on top.
    std::unordered_map<std::string, std::string> ResolveEntityDict(
        const std::string &className,
        const std::vector<std::pair<std::string, std::string>> &instanceKeyValues = {}) const;

    // Resolves model decl inheritance (cycle-safe). Returns false if not found.
    bool ResolveModelDecl(const std::string &name, D3ModelDecl &outDecl) const;

    // Finds all model decls whose resolved mesh matches the given normalized mesh path.
    std::vector<D3ModelDecl> FindModelDeclsForMesh(const std::string &meshPath) const;

    // Remaps a material name using a skin declaration (exact match first, then "*" wildcard).
    std::string RemapSkinMaterial(const std::string &skinName,
                                  const std::string &materialName) const;

    // Finds all skin decls relevant to the given model path and/or material set.
    std::vector<const D3SkinDecl *> FindSkinsMatchingMaterials(
        const std::string &modelPath, const std::unordered_set<std::string> &materials) const;

    size_t EntityDefCount() const { return m_entityDefs.size(); }
    size_t ModelDeclCount() const { return m_modelDecls.size(); }
    size_t SkinDeclCount() const { return m_skinDecls.size(); }

private:
    void ResolveEntityDefRecursive(const std::string &nameLower,
                                   std::unordered_set<std::string> &visiting,
                                   std::unordered_map<std::string, std::string> &outDict) const;
    bool ResolveModelDeclRecursive(const std::string &nameLower,
                                   std::unordered_set<std::string> &visiting,
                                   D3ModelDecl &outDecl) const;

    std::unordered_map<std::string, D3EntityDef> m_entityDefs;
    std::unordered_map<std::string, D3ModelDecl> m_modelDecls;
    std::unordered_map<std::string, D3SkinDecl> m_skinDecls;
};

std::shared_ptr<const D3DeclLibrary> GetCachedD3DeclLibrary(const EditorAssetSource *assets);

EditorEntityCategory ClassifyD3EntityCategory(
    const std::string &className, const std::unordered_map<std::string, std::string> &resolvedDict);
