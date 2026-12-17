// UHE_SERVER: plays a project's scene with no window, no GPU and no audio.
//
//   UHE_SERVER -project <folder> [-scene <file>] [-ticks N | -seconds S] [-seed N] [-realtime] [-report S]
//
// With -ticks or -seconds it runs that much simulated time as fast as the CPU
// allows and exits, printing the rate and a hash of the final state: what a
// CI job, a benchmark or a batch of training rollouts wants. Without either
// it runs until Ctrl+C or SIGTERM, which is the shape of a game server.
// -seed picks the run's random streams (0 by default): the same seed gives the
// same state hash. -realtime holds the simulation to the wall clock instead of racing it.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <optional>
#include <thread>
#include "UHE/AssetsManager/Project.h"
#include "UHE/AssetsManager/VfsSystem.h"
#include "UHE/Core/CommandLine.h"
#include "UHE/Core/CrashHandler.h"
#include "UHE/Core/Log.h"
#include "UHE/Core/SystemInfo.h"
#include "UHE/Scene/Components.h"
#include "UHE/Scene/Scene.h"
#include "UHE/Scripting/ScriptEngine.h"
#include "UHE/Sim/SimSession.h"

using namespace UHE;

namespace
{
std::atomic<bool> s_StopRequested{false};

void RequestStop(int)
{
    s_StopRequested = true;
}

/// A positive number from the command line, or nullopt when the option is absent; false in \p ok when malformed.
std::optional<double> PositiveOption(const char* name, bool& ok)
{
    const std::string text = CommandLine::GetValue(name);
    if (text.empty())
        return std::nullopt;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0' || !(value > 0.0))
    {
        UHE_CORE_ERROR("[SERVER] -{0} needs a positive number, not '{1}'", name, text);
        ok = false;
        return std::nullopt;
    }
    return value;
}

/// The -seed option, 0 when absent; false in \p ok when it is not a whole number that fits 64 bits.
u64 SeedOption(bool& ok)
{
    const std::string text = CommandLine::GetValue("seed");
    u64 seed = 0;
    if (text.empty())
        return seed;
    const char* last = text.data() + text.size();
    const auto [end, failure] = std::from_chars(text.data(), last, seed);
    if (failure != std::errc() || end != last)
    {
        UHE_CORE_ERROR("[SERVER] -seed needs a whole number from 0 to 18446744073709551615, not '{0}'", text);
        ok = false;
    }
    return seed;
}

int Run()
{
    const std::filesystem::path root = CommandLine::GetValue("project");
    if (root.empty() || !Project::IsProject(root))
    {
        UHE_CORE_ERROR("[SERVER] no project at '{0}'; pass -project <folder with {1}>", root.string(),
                       Project::kManifestName);
        return 1;
    }
    ProjectInfo project;
    std::string error;
    if (!Project::Load(root, project, &error))
    {
        UHE_CORE_ERROR("[SERVER] could not load the project at '{0}': {1}", root.string(), error);
        return 1;
    }

    bool optionsOk = true;
    const std::optional<double> ticksOption = PositiveOption("ticks", optionsOk);
    const std::optional<double> secondsOption = PositiveOption("seconds", optionsOk);
    const double reportEvery = PositiveOption("report", optionsOk).value_or(5.0);
    const u64 seed = SeedOption(optionsOk);
    if (!optionsOk)
        return 1;
    if (ticksOption && secondsOption)
    {
        UHE_CORE_ERROR("[SERVER] pass -ticks or -seconds, not both");
        return 1;
    }
    const bool realtime = CommandLine::HasFlag("realtime");

    HeadlessEngine engine;
    std::unique_ptr<SimSession> session = SimSession::Open(project, CommandLine::GetValue("scene"), error, seed);
    if (!session)
    {
        UHE_CORE_ERROR("[SERVER] {0}", error);
        return 1;
    }

    Scene& scene = session->GetScene();
    const double step = session->GetFixedStep();
    std::optional<u64> limit;
    if (ticksOption)
        limit = static_cast<u64>(*ticksOption);
    else if (secondsOption)
        limit = static_cast<u64>(std::llround(*secondsOption / step));
    UHE_CORE_INFO("[SERVER] project '{0}', scene '{1}': {2} entities, {3} rigid bodies, {4:.0f} ticks/s{5}",
                  project.Name, session->GetScenePath().filename().string(),
                  scene.GetRegistry().view<IDComponent>().size(),
                  scene.GetRegistry().view<RigidBody3DComponent>().size(), 1.0 / step,
                  realtime ? ", paced to the wall clock" : "");

    std::signal(SIGINT, RequestStop);
    std::signal(SIGTERM, RequestStop);

    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = Clock::now();
    Clock::time_point reportedAt = started;
    u64 reportedTick = 0;
    const u64 reportTicks = std::max<u64>(1, static_cast<u64>(std::llround(reportEvery / step)));

    while (!s_StopRequested && (!limit || session->GetTick() < *limit))
    {
        session->Step();
        const u64 tick = session->GetTick();
        if (realtime)
            std::this_thread::sleep_until(started +
                                          std::chrono::duration_cast<Clock::duration>(
                                              std::chrono::duration<double>(static_cast<double>(tick) * step)));
        if (tick % reportTicks == 0)
        {
            const Clock::time_point now = Clock::now();
            const double wall = std::chrono::duration<double>(now - reportedAt).count();
            const double rate = wall > 0.0 ? static_cast<double>(tick - reportedTick) / wall : 0.0;
            UHE_CORE_INFO("[SERVER] tick {0}, {1:.1f} s simulated, {2:.0f} ticks/s ({3:.1f}x real time)", tick,
                          session->GetSimulatedSeconds(), rate, rate * step);
            reportedAt = now;
            reportedTick = tick;
        }
    }

    const double wall = std::chrono::duration<double>(Clock::now() - started).count();
    const u64 ticks = session->GetTick();
    const double rate = wall > 0.0 ? static_cast<double>(ticks) / wall : 0.0;
    UHE_CORE_INFO("[SERVER] done: {0} ticks, {1:.2f} s simulated in {2:.2f} s, {3:.0f} ticks/s ({4:.1f}x real time)",
                  ticks, session->GetSimulatedSeconds(), wall, rate, rate * step);
    UHE_CORE_INFO("[SERVER] seed {0}, state hash {1:016x}, {2} script error(s)", seed, session->GetStateHash(),
                  ScriptEngine::Get().ErroredInstanceCount());
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    FileSystem::Get().Initialize(argv[0]);
    CommandLine::Init(argc, argv);
    Log::Init();
    CrashHandler::Install(Log::GetLogDirectory());
    ReportSystem(nullptr);
    return Run();
}
