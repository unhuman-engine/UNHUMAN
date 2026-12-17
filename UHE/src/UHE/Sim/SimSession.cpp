#include "uhepch.h"
#include "SimSession.h"
#include <algorithm>
#include <vector>
#include "UHE/AssetsManager/Project.h"
#include "UHE/AssetsManager/VfsSystem.h"
#include "UHE/Physics/PhysicsSystem3D.h"
#include "UHE/Scene/Components.h"
#include "UHE/Scene/Scene.h"
#include "UHE/Scene/SceneSerializer.h"
#include "UHE/Scripting/ScriptEngine.h"

namespace UHE
{

HeadlessEngine::HeadlessEngine()
{
    Physics::PhysicsSystem3D::Init();
    // Scripts drive the simulation, so the VM is part of it; Input reports
    // nothing without a window, which is what a headless run wants.
    ScriptEngine::Get().Init();
}

HeadlessEngine::~HeadlessEngine()
{
    ScriptEngine::Get().Shutdown();
    Physics::PhysicsSystem3D::Shutdown();
}

std::unique_ptr<SimSession> SimSession::Open(const ProjectInfo& project, const std::filesystem::path& scenePath,
                                             std::string& error, u64 seed)
{
    // Before the scene is read: its models resolve through the mount.
    Project::Mount(project, FileSystem::Get().GetRootPath() / "assets");

    std::filesystem::path path = scenePath;
    if (path.empty())
        path = Project::StartScenePath(project);
    else if (path.is_relative())
        path = project.RootPath / path;
    if (path.empty())
    {
        error = "project '" + project.Name + "' has no StartScene; pass a scene or set one in Project.uheproject";
        return nullptr;
    }
    if (!std::filesystem::exists(path))
    {
        error = "no scene at '" + path.string() + "'";
        return nullptr;
    }

    Ref<Scene> loaded = CreateRef<Scene>();
    if (!SceneSerializer(loaded).Deserialize(path.string()))
    {
        error = "could not load the scene '" + path.string() + "'";
        return nullptr;
    }
    std::unique_ptr<SimSession> session(new SimSession(project, std::move(loaded), std::move(path)));
    session->Start(seed);
    return session;
}

SimSession::SimSession(ProjectInfo project, Ref<Scene> loaded, std::filesystem::path scenePath)
    : m_Project(std::move(project)), m_Loaded(std::move(loaded)), m_ScenePath(std::move(scenePath))
{
}

void SimSession::MountProject() const
{
    Project::Mount(m_Project, FileSystem::Get().GetRootPath() / "assets");
}

void SimSession::Start(u64 seed)
{
    MountProject();
    m_Scene = Scene::Copy(m_Loaded);
    m_Scene->SetSeed(seed);
    m_Scene->OnRuntimeStart();
}

void SimSession::Reset(u64 seed)
{
    m_Scene->OnRuntimeStop();
    // Released before the copy is made: two worlds would be alive at once for nothing.
    m_Scene.reset();
    Start(seed);
}

SimSession::~SimSession()
{
    m_Scene->OnRuntimeStop();
}

void SimSession::Step(u32 ticks)
{
    // A script loads, or hot-reloads, on the tick that first runs it.
    MountProject();
    m_Scene->AdvanceTicks(ticks);
}

u64 SimSession::GetTick() const
{
    return m_Scene->GetSimulationClock().GetTickIndex();
}

double SimSession::GetFixedStep() const
{
    return m_Scene->GetSimulationClock().GetFixedStep();
}

double SimSession::GetSimulatedSeconds() const
{
    return m_Scene->GetSimulationClock().GetSimulatedSeconds();
}

u64 SimSession::GetStateHash() const
{
    struct Pose
    {
        u64 ID;
        TransformComponent Transform;
    };
    std::vector<Pose> poses;
    auto view = m_Scene->GetRegistry().view<IDComponent, TransformComponent>();
    for (auto entity : view)
        poses.push_back({view.get<IDComponent>(entity).ID, view.get<TransformComponent>(entity)});
    // Registry order follows creation and destruction; UUIDs are the stable order.
    std::sort(poses.begin(), poses.end(), [](const Pose& a, const Pose& b) { return a.ID < b.ID; });

    u64 hash = 1469598103934665603ull;
    const auto mix = [&hash](const void* data, std::size_t size)
    {
        const auto* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;
    };
    for (const Pose& pose : poses)
    {
        mix(&pose.ID, sizeof(pose.ID));
        mix(&pose.Transform.Translation, sizeof(pose.Transform.Translation));
        mix(&pose.Transform.Rotation, sizeof(pose.Transform.Rotation));
        mix(&pose.Transform.Scale, sizeof(pose.Transform.Scale));
    }
    return hash;
}

} // namespace UHE
