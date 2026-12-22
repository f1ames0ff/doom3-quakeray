#include "D3EditorAdapter.h"

#include "Assets.h"
#include "D3ImageDecoder.h"
#include "D3Material.h"
#include "D3Model.h"
#include "D3Proc.h"
#include "Scene.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace
{

bool EndsWithIgnoreCase(std::string_view value, std::string_view suffix)
{
    if (value.size() < suffix.size())
    {
        return false;
    }
    const size_t off = value.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(value[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i])))
        {
            return false;
        }
    }
    return true;
}

bool HasDoom3GameData(const std::filesystem::path &root)
{
    std::error_code ec;
    const std::filesystem::path baseDir = root / "base";
    if (!std::filesystem::is_directory(baseDir, ec))
    {
        return false;
    }
    if (std::filesystem::is_regular_file(baseDir / "pak000.pk4", ec))
    {
        return true;
    }
    for (const auto &entry : std::filesystem::directory_iterator(baseDir, ec))
    {
        if (entry.is_regular_file(ec) && EndsWithIgnoreCase(entry.path().filename().string(), ".pk4"))
        {
            return true;
        }
    }
    return false;
}

bool LoadD3ImageRgba(const EditorAssetSource *assets, const std::string &requestedPath,
                     std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                     std::string &outResolvedPath)
{
    if (LoadD3ImageFromAssets(assets, requestedPath, outRgba, outWidth, outHeight,
                              outResolvedPath, nullptr))
    {
        return true;
    }
    if (const auto matLib = GetCachedD3MaterialLibrary(assets))
    {
        if (const D3MaterialDef *def = matLib->Find(requestedPath))
        {
            const std::string albedo = def->PreferredAlbedoExpr();
            if (!albedo.empty() && albedo != requestedPath &&
                LoadD3ImageFromAssets(assets, albedo, outRgba, outWidth, outHeight,
                                      outResolvedPath, nullptr))
            {
                return true;
            }
            if (!def->editorImage.empty() && def->editorImage != albedo &&
                LoadD3ImageFromAssets(assets, def->editorImage, outRgba, outWidth, outHeight,
                                      outResolvedPath, nullptr))
            {
                return true;
            }
        }
    }
    return false;
}

std::string FindD3DefaultGameDir()
{
    const char *envCandidates[] = {
        std::getenv("D3_BASE_DIR"),
        std::getenv("DOOM3_DIR"),
    };
    for (const char *env : envCandidates)
    {
        if (env && env[0] != '\0' && HasDoom3GameData(env))
        {
            return env;
        }
    }

    std::vector<std::filesystem::path> dirs = {
        "/home/user/Games/Doom 3",
    };
    if (const char *home = std::getenv("HOME"))
    {
        const std::filesystem::path homePath(home);
        dirs.push_back(homePath / "Games/Doom 3");
        dirs.push_back(homePath / ".local/share/dhewm3");
        dirs.push_back(homePath / ".steam/steam/steamapps/common/Doom 3");
        dirs.push_back(homePath / ".local/share/Steam/steamapps/common/Doom 3");
    }

    for (const std::filesystem::path &dir : dirs)
    {
        if (HasDoom3GameData(dir))
        {
            return dir.string();
        }
    }
    return {};
}

std::string FindD3Executable(const EditorPlayLevelRequest &request)
{
    std::error_code ec;
    if (!request.gameExecutable.empty() && std::filesystem::is_regular_file(request.gameExecutable, ec))
    {
        return request.gameExecutable;
    }
    if (const char *envExe = std::getenv("QRAY_GAME_EXE"))
    {
        if (envExe[0] != '\0' && std::filesystem::is_regular_file(envExe, ec))
        {
            return envExe;
        }
    }
    if (!request.executableDir.empty())
    {
        const std::filesystem::path candidate = std::filesystem::path(request.executableDir) / "dhewm3";
        if (std::filesystem::is_regular_file(candidate, ec))
        {
            return candidate.string();
        }
    }

#if !defined(_WIN32)
    char selfPath[4096]{};
    const ssize_t n = readlink("/proc/self/exe", selfPath, sizeof(selfPath) - 1);
    if (n > 0)
    {
        selfPath[n] = '\0';
        const std::filesystem::path selfDir = std::filesystem::path(selfPath).parent_path();
        const std::filesystem::path sibling = selfDir / "dhewm3";
        if (std::filesystem::is_regular_file(sibling, ec))
        {
            return sibling.string();
        }
    }
#endif
    return {};
}

std::string StripMapExt(std::string s)
{
    for (const char *ext : { ".proc", ".bsp", ".map" })
    {
        if (EndsWithIgnoreCase(s, ext))
        {
            s.resize(s.size() - std::char_traits<char>::length(ext));
            break;
        }
    }
    return s;
}

std::string ResolveD3PlayMapName(const EditorPlayLevelRequest &request)
{
    std::string normScene = request.scenePath;
    std::replace(normScene.begin(), normScene.end(), '\\', '/');
    std::string lowerScene = normScene;
    std::transform(lowerScene.begin(), lowerScene.end(), lowerScene.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

    const size_t slashMapsPos = lowerScene.rfind("/maps/");
    if (slashMapsPos != std::string::npos)
    {
        std::string rel = StripMapExt(normScene.substr(slashMapsPos + 6));
        if (!rel.empty())
        {
            return rel;
        }
    }
    else if (lowerScene.rfind("maps/", 0) == 0)
    {
        std::string rel = StripMapExt(normScene.substr(5));
        if (!rel.empty())
        {
            return rel;
        }
    }

    std::string level = request.levelName;
    std::replace(level.begin(), level.end(), '\\', '/');
    level = StripMapExt(std::move(level));
    if (level.find('/') != std::string::npos)
    {
        return level;
    }

    if (!request.gameDir.empty() && !level.empty())
    {
        EditorAssetSource probe;
        MountEditorGameDirectory(probe, request.gameDir);
        if (probe.Exists("maps/" + level + ".proc"))
        {
            return level;
        }
        if (probe.Exists("maps/game/" + level + ".proc"))
        {
            return "game/" + level;
        }
        if (probe.Exists("maps/game/mp/" + level + ".proc"))
        {
            return "game/mp/" + level;
        }
        if (probe.Exists("maps/testmaps/" + level + ".proc"))
        {
            return "testmaps/" + level;
        }
    }

    return level;
}

bool BuildD3PlayLevelCommand(const EditorPlayLevelRequest &request, EditorLaunchCommand &outCommand,
                             std::string &outError)
{
    outCommand = EditorLaunchCommand{};
    if (request.levelName.empty())
    {
        outError = "no level loaded to launch";
        return false;
    }

    const std::string exe = FindD3Executable(request);
    if (exe.empty())
    {
        outError = "dhewm3 executable not found (pass --game-exe or set QRAY_GAME_EXE)";
        return false;
    }

    outCommand.executable = exe;
    outCommand.workingDirectory = std::filesystem::path(exe).parent_path().string();
    if (!request.gameDir.empty())
    {
        const std::filesystem::path gamePath(request.gameDir);
        const std::string tail = gamePath.filename().string();
        std::filesystem::path basePath = gamePath;
        std::string modName;
        if (EndsWithIgnoreCase(tail, "base") || EndsWithIgnoreCase(tail, "d3xp"))
        {
            basePath = gamePath.parent_path();
            if (!EndsWithIgnoreCase(tail, "base"))
            {
                modName = tail;
            }
        }
        outCommand.arguments.emplace_back("+set");
        outCommand.arguments.emplace_back("fs_basepath");
        outCommand.arguments.push_back(basePath.empty() ? request.gameDir : basePath.string());
        if (!modName.empty())
        {
            outCommand.arguments.emplace_back("+set");
            outCommand.arguments.emplace_back("fs_game");
            outCommand.arguments.push_back(modName);
        }
    }
    if (!request.materialsPath.empty())
    {
        outCommand.arguments.emplace_back("+set");
        outCommand.arguments.emplace_back("r_qrayMaterialsPath");
        outCommand.arguments.push_back(request.materialsPath);
    }
    if (!request.lightsPath.empty())
    {
        outCommand.arguments.emplace_back("+set");
        outCommand.arguments.emplace_back("r_qrayLightsPath");
        outCommand.arguments.push_back(request.lightsPath);
    }
    if (!request.modelsPath.empty())
    {
        outCommand.arguments.emplace_back("+set");
        outCommand.arguments.emplace_back("r_qrayModelsPath");
        outCommand.arguments.push_back(request.modelsPath);
    }
    if (!request.configPath.empty())
    {
        outCommand.arguments.emplace_back("+set");
        outCommand.arguments.emplace_back("r_qrayConfigPath");
        outCommand.arguments.push_back(request.configPath);
    }
    outCommand.arguments.emplace_back("+set");
    outCommand.arguments.emplace_back("r_backend");
    outCommand.arguments.emplace_back("qray");
    outCommand.arguments.emplace_back("+map");
    outCommand.arguments.push_back(ResolveD3PlayMapName(request));

#if !defined(_WIN32)
    outCommand.envOverrides.emplace_back("SDL_VIDEODRIVER", "x11");
#endif
    return true;
}

struct D3EditorAdapterAutoRegistrar
{
    D3EditorAdapterAutoRegistrar() { RegisterD3EditorFormatAdapter(); }
};

[[maybe_unused]] const D3EditorAdapterAutoRegistrar g_d3EditorAdapterAutoRegistrar;

} // namespace

void RegisterD3EditorFormatAdapter()
{
    EditorFormatAdapter adapter;
    adapter.extraArchiveExtensions = { ".pk4" };
    adapter.extraMapExtensions = { ".proc" };
    adapter.extraModelExtensions = { ".lwo", ".ase", ".md5mesh" };
    adapter.extraMapExtensions = { ".proc" };
    adapter.extraBaseGameDirs = { "base", "d3xp" };
    adapter.extraModSubdirs = { "d3xp", "materials", "models", "textures" };
    adapter.modDirectoryDescription =
        "Mount a Doom 3 game or expansion folder (base, d3xp, custom mods).";
    adapter.canLoadBspMemory = &IsDoom3ProcMemory;
    adapter.loadBspSceneMemory = &LoadD3ProcSceneMemory;
    adapter.extractBspLightsMemory = &ExtractD3ProcLightsMemory;
    adapter.canLoadPreviewModel = &CanLoadD3PreviewModel;
    adapter.loadPreviewModel = &LoadD3PreviewModel;
    adapter.loadExternalImageRgba = &LoadD3ImageRgba;
    adapter.populateMaterialDefaults = &PopulateD3MaterialDefaults;
    adapter.buildPlayLevelCommand = &BuildD3PlayLevelCommand;
    adapter.findDefaultGameDir = &FindD3DefaultGameDir;
    RegisterEditorFormatAdapter(adapter);
}
