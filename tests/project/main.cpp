// Project system harness: creates, loads, saves and mounts a project, and checks
// that asset paths resolve through the project ("game:") and engine ("engine:")
// mounts. No GPU, no ImGui.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include "UHE/AssetsManager/AssetCatalog.h"
#include "UHE/AssetsManager/AssetImport.h"
#include "UHE/AssetsManager/GameExporter.h"
#include "UHE/AssetsManager/Project.h"
#include "UHE/AssetsManager/VfsSystem.h"
#include "UHE/Audio/CookedAudio.h"
#include "UHE/Core/CommandLine.h"

namespace fs = std::filesystem;
using namespace UHE;

static int g_failures = 0;

static void Check(bool ok, const char* msg)
{
    std::printf(ok ? "ok   : %s\n" : "FAIL : %s\n", msg);
    if (!ok)
        ++g_failures;
}

static void WriteFile(const fs::path& path, const std::string& content)
{
    fs::create_directories(path.parent_path());
    std::ofstream file(path);
    file << content;
}

int main()
{
    const fs::path sandbox = fs::temp_directory_path() / "uhe_project_test";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    fs::create_directories(sandbox, ec);

    // ── create ──────────────────────────────────────────────────────────────
    const fs::path gameRoot = sandbox / "GameSnake";
    ProjectInfo snake;
    std::string error;
    Check(Project::Create(gameRoot, "GameSnake", snake, &error), "create: a new project is written");
    Check(error.empty(), "create: no error reported");
    Check(fs::exists(gameRoot / Project::kManifestName), "create: manifest exists");
    Check(fs::is_directory(gameRoot / Project::kAssetFolderName), "create: Assets folder exists");
    Check(snake.Name == "GameSnake", "create: name is stored");
    Check(snake.AssetPath == gameRoot / Project::kAssetFolderName, "create: asset path points at Assets/");

    Check(Project::IsProject(gameRoot), "is-project: recognises a project folder");
    Check(Project::IsProject(gameRoot / Project::kManifestName), "is-project: accepts the manifest path too");
    Check(!Project::IsProject(sandbox), "is-project: rejects a plain folder");

    error.clear();
    Check(!Project::Create(gameRoot, "GameSnake", snake, &error), "create: refuses to overwrite");
    Check(!error.empty(), "create: reports why it refused");

    // ── load / save ─────────────────────────────────────────────────────────
    ProjectInfo loaded;
    Check(Project::Load(gameRoot, loaded, &error), "load: reads the manifest back");
    Check(loaded.Name == "GameSnake", "load: name round-trips");
    Check(loaded.RootPath == gameRoot, "load: root is the manifest's folder");
    Check(loaded.StartScene.empty(), "load: start scene defaults to empty");

    loaded.StartScene = "Assets/Scenes/Main.unhuman";
    Check(Project::Save(loaded, &error), "save: writes the manifest");
    ProjectInfo reloaded;
    Check(Project::Load(gameRoot, reloaded, &error) && reloaded.StartScene == loaded.StartScene,
          "save: start scene round-trips");
    Check(Project::StartScenePath(reloaded) == gameRoot / "Assets/Scenes/Main.unhuman",
          "start scene: resolved against the project root");

    // A manifest without a name still opens, using the folder name.
    const fs::path unnamed = sandbox / "Unnamed";
    WriteFile(unnamed / Project::kManifestName, "Project:\n  EngineVersion: \"0.1\"\n");
    ProjectInfo fallback;
    Check(Project::Load(unnamed, fallback, &error) && fallback.Name == "Unnamed",
          "load: a nameless manifest falls back to the folder name");
    Check(fallback.Window.Width == 1280 && fallback.Window.Height == 720 &&
              fallback.Window.Mode == WindowMode::Windowed && fallback.Window.VSync && fallback.Window.Title.empty(),
          "window: a manifest without a Window block gets the defaults");

    // ── one spelling per project folder ─────────────────────────────────────
    {
        const fs::path root = Project::NormalizeRoot(gameRoot);
        Check(root.is_absolute(), "normalize: absolute");
        Check(Project::NormalizeRoot(gameRoot.string() + "/") == root, "normalize: a trailing slash is dropped");
        Check(Project::NormalizeRoot(gameRoot / Project::kManifestName) == root, "normalize: the manifest path too");
        Check(Project::NormalizeRoot(gameRoot / "Assets" / "..") == root, "normalize: dot-dot is resolved");
        const fs::path previous = fs::current_path();
        fs::current_path(sandbox);
        ProjectInfo relative;
        Check(Project::Load("GameSnake", relative, &error) && relative.RootPath == root &&
                  relative.AssetPath == root / Project::kAssetFolderName,
              "load: a relative path gives an absolute root");
        Check(Project::NormalizeRoot("GameSnake") == root, "normalize: relative to the working directory");
        fs::current_path(root);
        ProjectInfo bare;
        Check(Project::Load(Project::kManifestName, bare, &error) && bare.RootPath == root &&
                  Project::NormalizeRoot(Project::kManifestName) == root,
              "load: a bare manifest name is the project in the working directory");
        fs::current_path(sandbox);
        fs::current_path(previous);
    }

    // ── checking a new project's name and folder ────────────────────────────
    {
        const fs::path parent = sandbox / "new_projects";
        fs::create_directories(parent);
        Check(Project::CheckNewProject(parent, "My Game").empty(), "new: a plain name in an empty spot is fine");
        Check(!Project::CheckNewProject(parent, "").empty(), "new: an empty name is refused");
        Check(!Project::CheckNewProject(parent, "a/b").empty() && !Project::CheckNewProject(parent, "a\\b").empty(),
              "new: separators are refused");
        Check(!Project::CheckNewProject(parent, "What?").empty() && !Project::CheckNewProject(parent, "x:y").empty(),
              "new: characters Windows forbids are refused");
        Check(!Project::CheckNewProject(parent, "..").empty() && !Project::CheckNewProject(parent, " pad").empty() &&
                  !Project::CheckNewProject(parent, "dot.").empty(),
              "new: '..', leading spaces and a trailing dot are refused");
        Check(!Project::CheckNewProject({}, "Game").empty(), "new: no folder is refused");
        WriteFile(parent / "Busy" / "notes.txt", "mine");
        Check(!Project::CheckNewProject(parent, "Busy").empty(), "new: a folder with files in it is refused");
        fs::create_directories(parent / "Empty");
        Check(Project::CheckNewProject(parent, "Empty").empty(), "new: an existing empty folder is fine");
        Check(!Project::CheckNewProject(sandbox, "GameSnake").empty(), "new: an existing project is refused");
    }

    // ── the game window ─────────────────────────────────────────────────────
    reloaded.Window = {.Title = "Snake!", .Width = 1600, .Height = 900, .Mode = WindowMode::Borderless, .VSync = false};
    Check(Project::Save(reloaded, &error), "window: saved with the manifest");
    ProjectInfo windowed;
    Check(Project::Load(gameRoot, windowed, &error) && windowed.Window.Title == "Snake!" &&
              windowed.Window.Width == 1600 && windowed.Window.Height == 900 &&
              windowed.Window.Mode == WindowMode::Borderless && !windowed.Window.VSync,
          "window: every field round-trips");

    const fs::path oddWindow = sandbox / "windows" / "OddWindow"; // not in the scanned folder
    WriteFile(oddWindow / Project::kManifestName, "Project:\n  Name: Odd\n  Window:\n    Width: 0\n"
                                                  "    Height: 999999\n    Mode: FULLSCREEN\n    VSync: maybe\n");
    ProjectInfo odd;
    Check(Project::Load(oddWindow, odd, &error), "window: an odd block still loads");
    Check(odd.Window.Width == ProjectWindowSettings::kMinSize && odd.Window.Height == ProjectWindowSettings::kMaxSize,
          "window: sizes are clamped");
    Check(odd.Window.Mode == WindowMode::Fullscreen, "window: the mode is read in any case");
    Check(odd.Window.VSync, "window: an unreadable value keeps its default");
    Check(ParseWindowMode("Exclusive", WindowMode::Windowed) == WindowMode::Windowed,
          "window: an unknown mode falls back");

    // ── failure modes ───────────────────────────────────────────────────────
    error.clear();
    Check(!Project::Load(sandbox, fallback, &error), "load: fails without a manifest");
    Check(!error.empty(), "load: explains the missing manifest");

    const fs::path broken = sandbox / "Broken";
    WriteFile(broken / Project::kManifestName, "Project: [this is not a map\n");
    error.clear();
    Check(!Project::Load(broken, fallback, &error), "load: fails on a corrupt manifest");
    Check(!error.empty(), "load: explains the corrupt manifest");

    // A project whose Assets folder was deleted gets it back.
    const fs::path droneRoot = sandbox / "SimulationDrone";
    ProjectInfo drone;
    Check(Project::Create(droneRoot, "SimulationDrone", drone, &error), "create: second project");
    fs::remove_all(droneRoot / Project::kAssetFolderName, ec);
    Check(Project::EnsureAssetFolder(drone, &error) && fs::is_directory(drone.AssetPath),
          "ensure: recreates a missing Assets folder");

    // ── mounting + asset resolution ─────────────────────────────────────────
    WriteFile(snake.AssetPath / "Textures" / "wall.png", "project texture");
    WriteFile(snake.AssetPath / "shared.txt", "project copy");
    const fs::path engineAssets = sandbox / "engine_assets";
    WriteFile(engineAssets / "shared.txt", "engine copy");
    WriteFile(engineAssets / "shaders" / "basic.slang", "engine shader");
    WriteFile(engineAssets / "shaders" / "basic.vertex.default.spv", "spirv"); // compiled, as a build leaves it

    Project::Mount(snake, engineAssets);

    const fs::path projectHit = ResolveAssetPath("Textures/wall.png");
    Check(projectHit == snake.AssetPath / "Textures" / "wall.png",
          "resolve: a project-relative path lands inside the project");
    Check(ResolveAssetPath("shaders/basic.slang") == engineAssets / "shaders" / "basic.slang",
          "resolve: engine assets stay reachable through the engine mount");
    Check(ResolveAssetPath("shared.txt") == snake.AssetPath / "shared.txt",
          "resolve: the project wins over the engine folder for the same name");

    const std::string absolute = (engineAssets / "shaders" / "basic.slang").string();
    Check(ResolveAssetPath(absolute) == fs::path(absolute), "resolve: absolute paths pass through");
    Check(ResolveAssetPath("") == fs::path(), "resolve: an empty path stays empty");
    Check(ResolveAssetPath("missing.png") == fs::path("missing.png"),
          "resolve: an unresolved path is returned unchanged");

    Check(ResolveAssetPath("engine:/shared.txt") == engineAssets / "shared.txt" &&
              ResolveAssetPath("engine:shared.txt") == engineAssets / "shared.txt",
          "resolve: an explicit engine: picks the engine copy over the project's");
    Check(ResolveAssetPath("game:/Textures/wall.png") == snake.AssetPath / "Textures" / "wall.png",
          "resolve: an explicit game: resolves in the project");
    Check(ResolveAssetPath("game:/shaders/basic.slang") == fs::path("game:/shaders/basic.slang"),
          "resolve: an explicit game: does not fall back to the engine");

    const fs::path escaped = ResolveAssetPath("../escape.png");
    Check(!fs::exists(escaped), "resolve: traversal cannot escape the mounts");

    // ── command line ────────────────────────────────────────────────────────
    {
        std::array<const char*, 5> argv{"UHE_EDITOR", "-project", "/tmp/SomeProject", "--launcher", "-verbose=1"};
        CommandLine::Init(static_cast<int>(argv.size()), const_cast<char**>(argv.data()));
        Check(CommandLine::GetValue("-project") == "/tmp/SomeProject", "cli: -project <path>");
        Check(CommandLine::GetValue("--project") == "/tmp/SomeProject", "cli: option names ignore dashes");
        Check(CommandLine::GetValue("-nope").empty(), "cli: absent option has no value");
        Check(CommandLine::HasFlag("-launcher") && CommandLine::HasFlag("launcher"), "cli: flags match both forms");
        Check(!CommandLine::HasFlag("-nope"), "cli: unknown flag is not present");
        Check(CommandLine::GetArgs().size() == argv.size() - 1, "cli: argv[0] is not stored");

        std::array<const char*, 2> attached{"UHE_EDITOR", "-project=/tmp/Attached"};
        CommandLine::Init(static_cast<int>(attached.size()), const_cast<char**>(attached.data()));
        Check(CommandLine::GetValue("-project") == "/tmp/Attached", "cli: -option=value form");
    }

    // ── folder scan ─────────────────────────────────────────────────────────
    // The launcher scans the same folder through two spellings; that must not
    // produce duplicate entries.
    {
        std::vector<ProjectInfo> found;
        // The sandbox holds GameSnake, SimulationDrone and Unnamed (a manifest
        // without a name); Broken has a corrupt manifest and is skipped.
        Check(Project::ScanFolder(sandbox, found) == 3, "scan: finds every project in a folder");
        Check(Project::ScanFolder(sandbox, found) == 0, "scan: a second scan of the same folder adds nothing");
        Check(Project::ScanFolder(sandbox / "GameSnake", found) == 0,
              "scan: a project is not itself a folder of projects");
        Check(Project::ScanFolder(sandbox / "does_not_exist", found) == 0, "scan: a missing folder adds nothing");
        Check(found.size() == 3, "scan: the list stays deduplicated");
        Check(std::none_of(found.begin(), found.end(), [](const ProjectInfo& info) { return info.Name == "Broken"; }),
              "scan: folders that are not projects are skipped");
    }

    // ── asset import (OS drops and the Content Browser's Import button) ─────
    {
        const fs::path incoming = sandbox / "incoming";
        WriteFile(incoming / "wall.png", "dropped texture");
        const fs::path target = sandbox / "ImportTarget";
        std::string error;

        const fs::path first = ImportAssetFile(incoming / "wall.png", target, &error);
        Check(first == target / "wall.png" && fs::exists(first), "import: copies the file into the folder");
        Check(fs::file_size(first) == fs::file_size(incoming / "wall.png"), "import: the copy is complete");

        const fs::path second = ImportAssetFile(incoming / "wall.png", target, &error);
        Check(second == target / "wall_1.png" && fs::exists(second),
              "import: a name clash is numbered instead of overwritten");

        Check(ImportAssetFile(first, target, &error) == first, "import: re-importing an owned file is a no-op");

        error.clear();
        Check(ImportAssetFile(sandbox / "missing.png", target, &error).empty(), "import: a missing source fails");
        Check(!error.empty(), "import: the failure is explained");

        Check(MakeAssetRelativePath(first, target) == "wall.png", "import: project-owned file gets a relative path");
        Check(MakeAssetRelativePath(incoming / "wall.png", target) == (incoming / "wall.png").generic_string(),
              "import: a file outside the base keeps its full path");
    }

    // ── shipped examples ────────────────────────────────────────────────────
    // The repository ships starter projects; they must stay loadable.
    {
        const fs::path examplesRoot = fs::path(UHE_REPO_DIR) / "projects";
        std::size_t exampleCount = 0;
        std::error_code iterEc;
        if (fs::is_directory(examplesRoot, iterEc))
        {
            for (const fs::directory_entry& entry : fs::directory_iterator(examplesRoot, iterEc))
            {
                if (!entry.is_directory())
                    continue;
                ProjectInfo example;
                std::string exampleError;
                const bool ok = Project::Load(entry.path(), example, &exampleError);
                if (!ok)
                    std::printf("      (example '%s' failed: %s)\n", entry.path().filename().string().c_str(),
                                exampleError.c_str());
                Check(ok && !example.Name.empty(), "examples: every projects/ folder is a loadable project");
                ++exampleCount;
            }
        }
        Check(exampleCount >= 2, "examples: the shipped starter projects are present");
    }

    // ── export a game ───────────────────────────────────────────────────────
    {
        // A stand-in build: the runtime, shared libraries, Slang's compile-only
        // modules, a linker-name stand-in and an unrelated tool.
        const fs::path bin = sandbox / "bin";
        const std::string elf = "\x7f"
                                "ELF lib";
        WriteFile(bin / "UHE_RUNTIME", "runtime");
        WriteFile(bin / "UHE_RUNTIME.exe", "runtime");
        WriteFile(bin / "libUHE.so", elf);
        WriteFile(bin / "libslang-compiler.so.0.2026.10", elf);
        WriteFile(bin / "libslang-compiler.so", "libslang-compiler.so.0.2026.10");
        WriteFile(bin / "libslang-llvm.so", elf);
        WriteFile(bin / "libslang-glslang-2026.10.so", elf);
        WriteFile(bin / "slang-glsl-module-2026.10.dll", "MZ dll");
        WriteFile(bin / "libgfx.so.0.2026.10", elf);
        WriteFile(bin / "glfw3.dll", "MZ dll");
        WriteFile(bin / "THIRD_PARTY_NOTICES.txt", "licenses");
        WriteFile(bin / "uhe_shaderc", "tool");
        const fs::path engine = sandbox / "engine_assets";
        WriteFile(engine / "shaders/Basic3D.slang", "source");
        WriteFile(engine / "shaders/Basic3D.vertex.default.spv", "spirv");
        WriteFile(engine / "shaders/variants.txt", "default:");
        WriteFile(engine / "icon/pointLight.png", "png");
        WriteFile(engine / "Inter/static/Inter_18pt-Bold.ttf", "font");
        WriteFile(engine / "Inter/static/Inter_18pt-Regular.ttf", "font");
        WriteFile(engine / "Inter/static/Inter_24pt-Thin.ttf", "unused font");
        WriteFile(engine / "Inter/OFL.txt", "font licence");
        // A minimal valid GLB: header, then a 4-byte JSON chunk "{}  ".
        {
            const std::uint32_t words[5] = {0x46546C67u, 2u, 24u, 4u, 0x4E4F534Au};
            std::string glb(reinterpret_cast<const char*>(words), sizeof(words));
            glb += "{}  ";
            WriteFile(engine / "model/hero.glb", glb);
        }
        WriteFile(engine / "model/license.txt", "model licence");
        WriteFile(engine / "model/unused.glb", "glb");

        const fs::path gameRoot2 = sandbox / "Pond Demo";
        ProjectInfo pond;
        Check(Project::Create(gameRoot2, "Pond Demo", pond, &error), "export: a project to export");
        WriteFile(pond.AssetPath / "Scenes/Pond.unhuman", "Scene: Pond\n"
                                                          "Entities:\n"
                                                          "  - Entity: 1\n"
                                                          "    TagComponent:\n"
                                                          "      Tag: Ground.gltf\n"
                                                          "    Model3DComponent:\n"
                                                          "      ModelPath: Models/Ground.gltf\n"
                                                          "  - Entity: 2\n"
                                                          "    Model3DComponent:\n"
                                                          "      ModelPath: model/hero.glb\n"
                                                          "  - Entity: 3\n"
                                                          "    SpriteRendererComponent:\n"
                                                          "      TexturePath: engine:/icon/pointLight.png\n"
                                                          "  - Entity: 4\n"
                                                          "    Model3DComponent:\n"
                                                          "      ModelPath: Models/Gone.gltf\n"
                                                          "  - Entity: 5\n"
                                                          "    Model3DComponent:\n"
                                                          "      ModelPath: /home/someone/tree.glb\n");
        WriteFile(pond.AssetPath / "Models/Ground.gltf",
                  R"({"buffers":[{"uri":"Ground%20Mesh.bin"}],"images":[{"uri":"../Textures/grass.png"},)"
                  R"({"uri":"data:image/png;base64,AAAA"},{"uri":"lost.png"}]})");
        WriteFile(pond.AssetPath / "Models/Ground Mesh.bin", "bin");
        WriteFile(pond.AssetPath / "Textures/grass.png", "png");
        WriteFile(pond.AssetPath / "Textures/unused.png", "png");
        WriteFile(pond.AssetPath / "Scripts/Spawner.lua",
                  "local path = \"Textures/rock.png\"\nlocal splash = \"Sounds/splash.wav\"\nprint('hello')\n");
        WriteFile(pond.AssetPath / "Sounds/splash.wav", "wav");
        WriteFile(pond.AssetPath / "Textures/rock.png", "png");
        WriteFile(pond.AssetPath / "Big/Unused.glb", "glb");

        {
            const AssetManifest manifest = GameExporter::CollectAssets(pond.AssetPath, engine);
            const auto has = [](const std::vector<fs::path>& files, const char* file)
            { return std::find(files.begin(), files.end(), fs::path(file)) != files.end(); };
            const auto warned = [&](const char* text)
            {
                return std::any_of(manifest.Warnings.begin(), manifest.Warnings.end(),
                                   [&](const std::string& w) { return w.find(text) != std::string::npos; });
            };
            Check(has(manifest.ProjectFiles, "Scenes/Pond.unhuman") &&
                      has(manifest.ProjectFiles, "Scripts/Spawner.lua"),
                  "collect: every scene and script is kept");
            Check(has(manifest.ProjectFiles, "Models/Ground.gltf"), "collect: a model a scene names is kept");
            Check(has(manifest.ProjectFiles, "Models/Ground Mesh.bin") &&
                      has(manifest.ProjectFiles, "Textures/grass.png"),
                  "collect: a glTF brings its buffers and images (decoded, relative to it)");
            Check(has(manifest.ProjectFiles, "Textures/rock.png"), "collect: a file a script names is kept");
            Check(!has(manifest.ProjectFiles, "Textures/unused.png") && !has(manifest.ProjectFiles, "Big/Unused.glb"),
                  "collect: files nothing names are left out");
            Check(has(manifest.EngineFiles, "model/hero.glb") && !has(manifest.EngineFiles, "model/unused.glb"),
                  "collect: an engine model a scene names is kept, the others are not");
            Check(has(manifest.EngineFiles, "model/license.txt") && has(manifest.EngineFiles, "Inter/OFL.txt"),
                  "collect: licences travel with their assets");
            Check(has(manifest.EngineFiles, "shaders/Basic3D.vertex.default.spv") &&
                      has(manifest.EngineFiles, "icon/pointLight.png") &&
                      has(manifest.EngineFiles, "Inter/static/Inter_18pt-Bold.ttf") &&
                      !has(manifest.EngineFiles, "Inter/static/Inter_24pt-Thin.ttf"),
                  "collect: the engine files the runtime loads itself are always in, other fonts are not");
            Check(!has(manifest.EngineFiles, "shaders/Basic3D.slang"), "collect: shader sources are left out");
            Check(warned("Models/Gone.gltf") && warned("lost.png"), "collect: a missing reference is a warning");
            Check(warned("/home/someone/tree.glb"), "collect: an absolute path is a warning");
            Check(!warned("'Ground.gltf'") && !warned("data:"), "collect: tags and data URIs are not warned about");
            Check(manifest.Warnings.size() == 3, "collect: exactly the three bad references are warned about");
        }

        ExportOptions options;
        options.RuntimeDir = bin;
        options.EngineAssets = engine;
        options.OutputDir = sandbox / "out";

        // Shader artifacts: without a manifest every source needs one; with
        // uhe_shaderc's manifest only the sources it lists do.
        {
            const fs::path shaders = sandbox / "shader_check" / "shaders";
            WriteFile(shaders / "lit.slang", "shader");
            WriteFile(shaders / "lit.fragment.default.spv", "spirv");
            WriteFile(shaders / "wip" / "draft.slang", "unfinished");
            const auto missing = GameExporter::MissingShaderArtifacts(shaders.parent_path());
            Check(missing.size() == 1 && missing[0] == "shaders/wip/draft.slang",
                  "export: without a manifest, every source needs an artifact");
            WriteFile(shaders / GameExporter::kShaderManifestName, "lit.slang\n");
            Check(GameExporter::MissingShaderArtifacts(shaders.parent_path()).empty(),
                  "export: a source the manifest does not list is not required");
            WriteFile(shaders / GameExporter::kShaderManifestName, "lit.slang\nwip/draft.slang\n");
            Check(GameExporter::MissingShaderArtifacts(shaders.parent_path()).size() == 1,
                  "export: a listed source without an artifact is still missing");
        }

        ExportReport report = GameExporter::Export(pond, options);
        Check(!report.Ok, "export: refused without a start scene");

        pond.StartScene = "Assets/Scenes/Pond.unhuman";
        report = GameExporter::Export(pond, options);
        for (const std::string& error : report.Errors)
            std::printf("  export error: %s\n", error.c_str());
        Check(report.Ok, "export: succeeds with a start scene");
        const fs::path out = options.OutputDir;
#ifdef _WIN32
        Check(fs::exists(out / "Pond_Demo.exe"), "export: the runtime is renamed after the project");
#else
        Check(fs::exists(out / "Pond_Demo"), "export: the runtime is renamed after the project");
#endif
        Check(fs::exists(out / "libUHE.so") && fs::exists(out / "libslang-compiler.so.0.2026.10") &&
                  fs::exists(out / "glfw3.dll"),
              "export: shared libraries ship");
        Check(!fs::exists(out / "libslang-llvm.so") && !fs::exists(out / "libslang-glslang-2026.10.so") &&
                  !fs::exists(out / "slang-glsl-module-2026.10.dll") && !fs::exists(out / "libgfx.so.0.2026.10"),
              "export: Slang's compile-only modules do not");
        Check(!fs::exists(out / "libslang-compiler.so"), "export: linker-name stand-ins do not");
        Check(!fs::exists(out / "uhe_shaderc"), "export: other tools in the build folder do not");
        Check(fs::exists(out / "THIRD_PARTY_NOTICES.txt"), "export: the third-party licenses beside the runtime ship");
        Check(fs::exists(out / GameExporter::kEngineFolderName / "shaders/Basic3D.vertex.default.spv") &&
                  fs::exists(out / GameExporter::kEngineFolderName / "shaders/variants.txt") &&
                  fs::exists(out / GameExporter::kEngineFolderName / "model/hero.glb"),
              "export: engine assets ship, compiled shaders included");
        Check(!fs::exists(out / GameExporter::kEngineFolderName / "shaders/Basic3D.slang"),
              "export: shader sources do not ship");
        Check(!fs::exists(out / GameExporter::kEngineFolderName / "model/unused.glb") &&
                  !fs::exists(out / "Assets/Big/Unused.glb"),
              "export: unreferenced assets do not ship");
        Check(fs::exists(out / Project::kManifestName) && fs::exists(out / "Assets/Scenes/Pond.unhuman") &&
                  fs::exists(out / "Assets/Models/Ground Mesh.bin"),
              "export: the project's manifest and assets ship");
        {
            std::error_code ec;
            Check(!fs::equivalent(out / GameExporter::kEngineFolderName, out / Project::kAssetFolderName, ec) && !ec,
                  "export: engine and project assets ship in distinct folders, on any filesystem");
        }
        Check(report.Warnings.size() == 3, "export: the collector's warnings reach the report");
        Check(fs::exists(out / GameExporter::kMarkerName), "export: the folder is marked as an export");

        report = GameExporter::Export(pond, options);
        Check(report.Ok, "export: exporting again over a previous export works");

        // Cooking: a model ships as <model>.uhemodel, and the files only it
        // used do not; a model that fails to cook ships as it is, with its files.
        {
            ExportOptions cooking = options;
            cooking.OutputDir = sandbox / "out_cooked";
            cooking.CookModel = [](const fs::path& source, const fs::path& cooked, std::string& why)
            {
                if (source.filename() == "hero.glb")
                {
                    why = "a fake failure";
                    return false;
                }
                WriteFile(cooked, "cooked " + source.filename().string());
                return true;
            };
            cooking.CookTexture = [](const fs::path& source, const fs::path& cooked, std::string&)
            {
                WriteFile(cooked, "ktx2 " + source.filename().string());
                return true;
            };
            cooking.CookAudio = [](const fs::path& source, const fs::path& cooked, std::string&)
            {
                WriteFile(cooked, "pcm " + source.filename().string());
                return true;
            };
            const ExportReport cookedReport = GameExporter::Export(pond, cooking);
            const fs::path game = cooking.OutputDir;
            Check(cookedReport.Ok && cookedReport.ModelsCooked == 1 &&
                      fs::exists(game / "Assets/Models/Ground.gltf.uhemodel") &&
                      !fs::exists(game / "Assets/Models/Ground.gltf"),
                  "export: a cooked model ships as its cook, not as glTF");
            Check(!fs::exists(game / "Assets/Models/Ground Mesh.bin") &&
                      !fs::exists(game / "Assets/Textures/grass.png"),
                  "export: the buffer and image only the cooked model used do not ship");
            Check(fs::exists(game / "Assets/Textures/rock.png.ktx2") &&
                      !fs::exists(game / "Assets/Textures/rock.png") && cookedReport.ImagesCooked == 1,
                  "export: an image a script names ships cooked to KTX2, not as PNG");
            Check(fs::exists(game / "Assets/Sounds/splash.wav.uheaudio") &&
                      !fs::exists(game / "Assets/Sounds/splash.wav") && cookedReport.SoundsCooked == 1,
                  "export: a WAV a script names ships cooked to PCM");
            Check(fs::exists(game / GameExporter::kEngineFolderName / "model/hero.glb") &&
                      !fs::exists(game / GameExporter::kEngineFolderName / "model/hero.glb.uhemodel") &&
                      std::any_of(cookedReport.Warnings.begin(), cookedReport.Warnings.end(), [](const std::string& w)
                                  { return w.find("hero.glb was not cooked") != std::string::npos; }),
                  "export: a model that fails to cook ships as glTF, with a warning");

            // Stable asset IDs (issue #45): the project's registry and the game's manifest.
            AssetCatalog registry;
            Check(registry.Load(pond.RootPath / AssetCatalog::kRegistryName) && registry.Size() > 0,
                  "ids: the export writes the project's AssetRegistry.yaml");
            AssetCatalog manifest;
            Check(manifest.Load(game / "Assets" / AssetCatalog::kManifestName) && manifest.Platform == "desktop",
                  "ids: the game ships Assets/AssetManifest.yaml, with its platform");
            const AssetCatalogEntry* scene = manifest.FindByPath("Scenes/Pond.unhuman");
            Check(scene != nullptr && scene->ID == registry.IdFor("Scenes/Pond.unhuman") && scene->Type == "scene",
                  "ids: a project file has the registry's ID");
            const AssetCatalogEntry* model = manifest.FindByPath("Models/Ground.gltf");
            Check(model != nullptr && model->Stored == "Models/Ground.gltf.uhemodel" && model->Type == "model" &&
                      model->ID == registry.IdFor("Models/Ground.gltf"),
                  "ids: a cooked model is listed under its glTF path, stored as its cook");
            const AssetCatalogEntry* sprite = manifest.FindByPath("Textures/rock.png");
            Check(sprite != nullptr && sprite->Stored == "Textures/rock.png.ktx2" && sprite->Type == "texture",
                  "ids: a cooked image is listed under its PNG path, stored as its KTX2");
            const AssetCatalogEntry* engine = manifest.FindByPath("model/hero.glb");
            Check(engine != nullptr && engine->Root == "engine" &&
                      engine->ID == AssetCatalog::DerivedID("engine", "model/hero.glb"),
                  "ids: an engine file has an ID derived from its path");
            AssetCatalog plain; // the export without cooking: Ground.gltf ships as glTF
            Check(plain.Load(out / "Assets" / AssetCatalog::kManifestName), "ids: the uncooked export has one too");
            const AssetCatalogEntry* gltf = plain.FindByPath("Models/Ground.gltf");
            Check(gltf != nullptr && gltf->Stored.empty() &&
                      std::find(gltf->Dependencies.begin(), gltf->Dependencies.end(),
                                plain.IdFor("Models/Ground Mesh.bin")) != gltf->Dependencies.end() &&
                      std::find(gltf->Dependencies.begin(), gltf->Dependencies.end(),
                                plain.IdFor("Textures/grass.png")) != gltf->Dependencies.end(),
                  "ids: a glTF shipped as it is lists the buffer and image it reads");
            const ExportReport again = GameExporter::Export(pond, cooking);
            AssetCatalog second;
            Check(again.Ok && second.Load(game / "Assets" / AssetCatalog::kManifestName) &&
                      second.IdFor("Scenes/Pond.unhuman") == scene->ID &&
                      second.IdFor("Models/Ground.gltf") == model->ID,
                  "ids: a second export gives every asset the same ID");
        }

        // Cooked audio (issue #45): WAV decoding, and the cooked file round trip.
        {
            const auto wav = [](u16 format, u16 bits, u16 channels, const std::vector<u8>& samples)
            {
                std::vector<u8> bytes;
                const auto put32 = [&](u32 v)
                {
                    for (int i = 0; i < 4; ++i)
                        bytes.push_back(static_cast<u8>(v >> (8 * i)));
                };
                const auto put16 = [&](u16 v)
                {
                    bytes.push_back(static_cast<u8>(v));
                    bytes.push_back(static_cast<u8>(v >> 8));
                };
                bytes.insert(bytes.end(), {'R', 'I', 'F', 'F'});
                put32(static_cast<u32>(36 + samples.size()));
                bytes.insert(bytes.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
                put32(16);
                put16(format);
                put16(channels);
                put32(48000);
                put32(48000u * channels * (bits / 8));
                put16(static_cast<u16>(channels * (bits / 8)));
                put16(bits);
                bytes.insert(bytes.end(), {'d', 'a', 't', 'a'});
                put32(static_cast<u32>(samples.size()));
                bytes.insert(bytes.end(), samples.begin(), samples.end());
                return bytes;
            };
            AudioPcm pcm;
            std::string why;
            // Stereo 16-bit: (0, max), (min, half).
            Check(DecodeWav(wav(1, 16, 2, {0x00, 0x00, 0xFF, 0x7F, 0x00, 0x80, 0x00, 0x40}), pcm, why) &&
                      pcm.Channels == 2 && pcm.SampleRate == 48000 && pcm.Frames() == 2 && pcm.Samples[0] == 0.0f &&
                      pcm.Samples[1] > 0.999f && pcm.Samples[2] == -1.0f && pcm.Samples[3] == 0.5f,
                  "audio: 16-bit stereo WAV decodes to floats");
            Check(DecodeWav(wav(1, 8, 1, {128, 255, 0}), pcm, why) && pcm.Samples[0] == 0.0f && pcm.Samples[2] == -1.0f,
                  "audio: 8-bit WAV is unsigned");
            Check(DecodeWav(wav(1, 24, 1, {0x00, 0x00, 0xC0}), pcm, why) && pcm.Samples[0] == -0.5f,
                  "audio: 24-bit WAV sign-extends");
            const float quarter = 0.25f;
            std::vector<u8> floatBytes(4);
            std::memcpy(floatBytes.data(), &quarter, 4);
            Check(DecodeWav(wav(3, 32, 1, floatBytes), pcm, why) && pcm.Samples[0] == 0.25f,
                  "audio: float WAV is taken as is");
            std::vector<u8> truncated = wav(1, 16, 1, {1, 2, 3, 4});
            truncated.resize(truncated.size() - 3);
            Check(!DecodeWav(truncated, pcm, why) && !why.empty(), "audio: a chunk running past the end is refused");
            Check(!DecodeWav(wav(2, 4, 1, {0}), pcm, why), "audio: compressed WAV (ADPCM) is refused");

            const fs::path source = sandbox / "beep.wav";
            const std::vector<u8> beep = wav(1, 16, 1, {0x00, 0x40, 0x00, 0xC0});
            {
                std::ofstream out(source, std::ios::binary);
                out.write(reinterpret_cast<const char*>(beep.data()), static_cast<std::streamsize>(beep.size()));
            }
            const fs::path cooked = CookedAudioPathFor(source);
            AudioPcm loaded;
            Check(CookAudioFile(source, cooked, why) && LoadCookedAudio(cooked, loaded, why) && loaded.Channels == 1 &&
                      loaded.Frames() == 2 && loaded.Samples[0] == 0.5f && loaded.Samples[1] == -0.5f,
                  "audio: a cooked WAV loads back sample for sample");
            WriteFile(cooked, "not a cook");
            Check(!LoadCookedAudio(cooked, loaded, why), "audio: a damaged cook is refused");
        }

        // The registry's rules, on their own.
        {
            AssetCatalog ids;
            ids.Assign({{"a.png", 1}, {"b.png", 2}});
            const AssetID a = ids.IdFor("a.png"), b = ids.IdFor("b.png");
            Check(static_cast<u64>(a) != 0 && static_cast<u64>(b) != 0 && a != b, "ids: each file gets its own ID");
            Check(ids.Assign({{"a.png", 1}, {"moved/b.png", 2}}) && ids.IdFor("moved/b.png") == b &&
                      ids.FindByPath("b.png") == nullptr,
                  "ids: a moved file (same bytes, new path) keeps its ID");
            Check(!ids.Assign({{"a.png", 1}, {"moved/b.png", 2}}), "ids: nothing changed, nothing to save");
            ids.Assign({{"a.png", 5}, {"c.png", 2}});
            Check(ids.IdFor("a.png") == a && ids.IdFor("c.png") == b,
                  "ids: an edited file keeps its ID, and a move is still found by its bytes");
            ids.Assign({{"d.png", 2}, {"e.png", 2}});
            Check(ids.IdFor("d.png") == b && ids.IdFor("e.png") != b,
                  "ids: one vanished file hands its ID to one file");
            const fs::path file = sandbox / "ids.yaml";
            Check(ids.Save(file), "ids: the registry saves");
            AssetCatalog loaded;
            Check(loaded.Load(file) && loaded.IdFor("d.png") == b && loaded.IdFor("e.png") == ids.IdFor("e.png") &&
                      loaded.FindByPath("d.png")->Hash == 2,
                  "ids: and loads back the same");
            WriteFile(sandbox / "broken.yaml", "Assets: [ {ID: not-a-number} ]");
            std::string why;
            Check(!loaded.Load(sandbox / "broken.yaml", &why) && !why.empty(), "ids: a broken file is refused");
            Check(AssetCatalog::DerivedID("engine", "x") == AssetCatalog::DerivedID("engine", "x") &&
                      AssetCatalog::DerivedID("engine", "x") != AssetCatalog::DerivedID("project", "x"),
                  "ids: a derived ID is the same every time, and differs per root");
        }

        WriteFile(sandbox / "notes/todo.txt", "mine");
        options.OutputDir = sandbox / "notes";
        report = GameExporter::Export(pond, options);
        Check(!report.Ok && fs::exists(sandbox / "notes/todo.txt"),
              "export: a folder with someone's files in it is refused and left alone");

        options.OutputDir = gameRoot2 / "Build";
        report = GameExporter::Export(pond, options);
        Check(!report.Ok, "export: an output folder inside the project is refused");

        // Refusals: a shader with no compiled stage (a game cannot compile it),
        // and a start scene outside the project.
        WriteFile(engine / "shaders/Orphan.slang", "uncompiled");
        options.OutputDir = sandbox / "out_refused";
        report = GameExporter::Export(pond, options);
        Check(!report.Ok && !report.Errors.empty() && report.Errors[0].find("Orphan.slang") != std::string::npos,
              "export: a shader without a compiled .spv is refused, by name");
        fs::remove(engine / "shaders/Orphan.slang");
        ProjectInfo outside = pond;
        outside.StartScene = "../elsewhere.unhuman";
        WriteFile(sandbox / "elsewhere.unhuman", "Scene: X");
        report = GameExporter::Export(outside, options);
        Check(!report.Ok, "export: a start scene outside the project is refused");

        // Unsaved settings are what ships: the manifest is written from the ProjectInfo given.
        ProjectInfo unsaved = pond;
        unsaved.Window.Title = "Not Saved Yet";
        options.OutputDir = sandbox / "out_unsaved";
        report = GameExporter::Export(unsaved, options);
        ProjectInfo shipped;
        Check(report.Ok && Project::Load(options.OutputDir, shipped) && shipped.Window.Title == "Not Saved Yet" &&
                  shipped.StartScene == "Assets/Scenes/Pond.unhuman",
              "export: the manifest carries the given settings, saved or not");

        // A start scene beside the manifest, not in Assets/, ships at the same place.
        ProjectInfo beside = pond;
        WriteFile(gameRoot2 / "Start.unhuman", "Scene: Start\nEntities:\n  - Entity: 1\n    Model3DComponent:\n"
                                               "      ModelPath: Models/Ground.gltf\n");
        beside.StartScene = "Start.unhuman";
        options.OutputDir = sandbox / "out_beside";
        report = GameExporter::Export(beside, options);
        Check(report.Ok && fs::exists(options.OutputDir / "Start.unhuman") &&
                  fs::exists(options.OutputDir / "Assets/Models/Ground.gltf"),
              "export: a start scene beside the manifest ships there, with what it references");

#ifndef _WIN32
        // A symlink in the assets pointing outside them is exported as its own
        // place in the tree (the target's content), never outside the output.
        WriteFile(sandbox / "secret.txt", "outside");
        std::error_code linkError;
        fs::create_symlink(sandbox / "secret.txt", pond.AssetPath / "Scripts" / "linked.lua", linkError);
        options.OutputDir = sandbox / "out_link";
        report = GameExporter::Export(pond, options);
        Check(!linkError && report.Ok && fs::exists(options.OutputDir / "Assets/Scripts/linked.lua") &&
                  !fs::exists(sandbox / "secret.txt.exported"),
              "export: a symlinked asset lands inside the export");
        fs::remove(pond.AssetPath / "Scripts" / "linked.lua");
#endif

        // A truncated GLB whose header claims 4 GB is a warning, not an allocation.
        {
            const std::uint32_t words[5] = {0x46546C67u, 2u, 0xffffffffu, 0xfffffff0u, 0x4E4F534Au};
            WriteFile(engine / "model/broken.glb", std::string(reinterpret_cast<const char*>(words), sizeof(words)));
            WriteFile(pond.AssetPath / "Scenes/Broken.unhuman",
                      "Scene: B\nEntities:\n  - Entity: 2\n    Model3DComponent:\n      ModelPath: model/broken.glb\n");
            const AssetManifest manifest = GameExporter::CollectAssets(pond.AssetPath, engine);
            Check(std::any_of(manifest.Warnings.begin(), manifest.Warnings.end(),
                              [](const std::string& w) { return w.find("broken.glb") != std::string::npos; }),
                  "collect: a GLB whose header does not fit the file is a warning");
            fs::remove(pond.AssetPath / "Scenes/Broken.unhuman");
            fs::remove(engine / "model/broken.glb");
        }

        options.OutputDir = sandbox / "out_all";
        options.AllAssets = true;
        report = GameExporter::Export(pond, options);
        Check(report.Ok && fs::exists(options.OutputDir / "Assets/Big/Unused.glb") &&
                  fs::exists(options.OutputDir / GameExporter::kEngineFolderName / "model/unused.glb") &&
                  !fs::exists(options.OutputDir / GameExporter::kEngineFolderName / "shaders/Basic3D.slang"),
              "export: AllAssets copies every asset but shader sources");
        options.AllAssets = false;

        Check(GameExporter::ExecutableName("My Game: 2!") == "My_Game__2_", "export: names are made file-safe");
    }

    fs::remove_all(sandbox, ec);
    std::printf(g_failures == 0 ? "\nALL CHECKS PASSED\n" : "\n%d CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
