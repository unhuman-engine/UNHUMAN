#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include "UHE/AssetsManager/Project.h"
#include "UHE/Core/Core.h"

namespace UHE
{
class Scene;

/**
 * @brief The engine systems a simulation needs with no window and no GPU:
 *        the shared physics registration and the script VM. One per process,
 *        alive for as long as any SimSession is.
 *
 * What Application sets up for a game, minus the renderer, audio and ImGui.
 */
class UHE_API HeadlessEngine
{
public:
    HeadlessEngine();
    ~HeadlessEngine();
    HeadlessEngine(const HeadlessEngine&) = delete;
    HeadlessEngine& operator=(const HeadlessEngine&) = delete;
};

/**
 * @brief A project's scene playing with no window, no GPU and no audio.
 *
 * Open loads the scene the way the game runtime does and starts it as Play
 * would; Step then advances it by whole simulation ticks, so the same ticks
 * and the same seed give the same state whatever the wall clock did, and
 * Reset starts the next episode. A headless server, a trainer and a test all
 * drive the engine through this.
 *
 * Models load their geometry, skeletons and animations but nothing goes to a
 * GPU (Renderer::HasDevice() is false in such a process), terrains build
 * their colliders but no mesh, and scripts run as they do in the game.
 */
class UHE_API SimSession
{
public:
    /**
     * @brief Mounts \p project and plays \p scenePath, or its StartScene when empty.
     * @param scenePath absolute, or relative to the project folder
     * @param seed what every random stream of the run derives from (Scene::SetSeed)
     * @return the session, or null with \p error saying why
     */
    static std::unique_ptr<SimSession> Open(const ProjectInfo& project, const std::filesystem::path& scenePath,
                                            std::string& error, u64 seed = 0);

    ~SimSession();
    SimSession(const SimSession&) = delete;
    SimSession& operator=(const SimSession&) = delete;

    /// @brief Advances \p ticks fixed simulation ticks.
    void Step(u32 ticks = 1);

    /**
     * @brief Starts again from the scene as Open loaded it, at tick 0, with
     *        \p seed: what a fresh Open with \p seed gives, bit for bit,
     *        without reading the file again.
     *
     * The running scene is stopped (scripts get OnDestroy) and replaced, so
     * an Entity or reference taken from GetScene() before names a scene that
     * is gone.
     */
    void Reset(u64 seed);

    [[nodiscard]] Scene& GetScene() { return *m_Scene; }
    [[nodiscard]] const std::filesystem::path& GetScenePath() const { return m_ScenePath; }
    [[nodiscard]] u64 GetTick() const;
    [[nodiscard]] double GetFixedStep() const;
    [[nodiscard]] double GetSimulatedSeconds() const;

    /**
     * @brief A hash of every entity's transform, in UUID order, by bit pattern.
     *
     * Two runs of the same scene with the same inputs end with the same hash;
     * any difference in any pose changes it. What a determinism check compares.
     */
    [[nodiscard]] u64 GetStateHash() const;

private:
    SimSession(ProjectInfo project, Ref<Scene> loaded, std::filesystem::path scenePath);

    /// Plays a copy of m_Loaded with \p seed.
    void Start(u64 seed);

    /// Scripts and models resolve through the process-wide "game:" mount, and
    /// another session may have mounted its own project since this one last
    /// ran: Start and Step point it back here first.
    void MountProject() const;

    ProjectInfo m_Project;

    /// The scene as it was read, never played: every run, the first included,
    /// is a copy of it, so a Reset starts from exactly what Open started from.
    Ref<Scene> m_Loaded;
    Ref<Scene> m_Scene;
    std::filesystem::path m_ScenePath;
};

} // namespace UHE
