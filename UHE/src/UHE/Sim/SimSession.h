#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include "UHE/Core/Core.h"

namespace UHE
{
class Scene;
struct ProjectInfo;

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
 * give the same state whatever the wall clock did. A headless server, a
 * trainer and a test all drive the engine through this.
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
     * @return the session, or null with \p error saying why
     */
    static std::unique_ptr<SimSession> Open(const ProjectInfo& project, const std::filesystem::path& scenePath,
                                            std::string& error);

    ~SimSession();
    SimSession(const SimSession&) = delete;
    SimSession& operator=(const SimSession&) = delete;

    /// @brief Advances \p ticks fixed simulation ticks.
    void Step(u32 ticks = 1);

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
    SimSession(Ref<Scene> scene, std::filesystem::path scenePath);

    Ref<Scene> m_Scene;
    std::filesystem::path m_ScenePath;
};

} // namespace UHE
