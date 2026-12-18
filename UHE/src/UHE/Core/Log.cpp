#include "Log.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <filesystem>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <uhepch.h>
#include "UHE/AssetsManager/VfsSystem.h"

namespace UHE
{
namespace
{
// console.log and the four sessions before it. A session that logs more than
// kMaxLogFileBytes goes on in a fresh file, so a runaway log cannot fill the disk.
constexpr size_t kKeptPreviousLogs = 4;
constexpr size_t kMaxLogFileBytes = size_t{64} * 1024 * 1024;

constexpr const char* kFilePattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] %n: %v";

// Fixed storage rather than a container, so a crash handler can read it without
// a lock or an allocation.
constexpr size_t kRecentLines = 200;
constexpr size_t kRecentLineBytes = 512;
char s_RecentLines[kRecentLines][kRecentLineBytes];
std::atomic<u64> s_RecentCount{0};

class RecentLinesSink final : public spdlog::sinks::base_sink<std::mutex>
{
protected:
    void sink_it_(const spdlog::details::log_msg& msg) override
    {
        spdlog::memory_buf_t formatted;
        formatter_->format(msg, formatted);

        // spdlog ends the line with the platform's eol, "\r\n" on Windows; the
        // crash report writes plain '\n' lines, so the text is stored with one.
        size_t text = formatted.size();
        while (text > 0 && (formatted[text - 1] == '\n' || formatted[text - 1] == '\r'))
            --text;
        const u64 index = s_RecentCount.load(std::memory_order_relaxed);
        char* line = s_RecentLines[index % kRecentLines];
        const size_t length = std::min(text, kRecentLineBytes - 2);
        std::memcpy(line, formatted.data(), length);
        line[length] = '\n';
        line[length + 1] = '\0';
        s_RecentCount.store(index + 1, std::memory_order_release);
    }

    void flush_() override {}
};
} // namespace

std::shared_ptr<spdlog::logger> Log::s_CoreLogger;
std::shared_ptr<spdlog::logger> Log::s_ClientLogger;

std::shared_ptr<ImGuiLogSink<std::mutex>> Log::s_ImGuiSink;
std::string Log::s_LogFilePath;
std::string Log::s_LogDirectory;

void Log::Init()
{
    spdlog::set_pattern("%^[%T] %n: %v%$");

    auto consoleSink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    s_ImGuiSink = std::make_shared<ImGuiLogSink<std::mutex>>();
    auto recentSink = std::make_shared<RecentLinesSink>();
    recentSink->set_pattern(kFilePattern);

    std::vector<spdlog::sink_ptr> sinks{consoleSink, s_ImGuiSink, recentSink};

    // Persist every message to <project>/logs/console.log. Each launch starts a
    // new file and shifts the previous ones to console.1.log, console.2.log, ...,
    // so the log of a session that crashed survives the restart that follows it.
    // Startup failures below still surface on stdout.
    try
    {
        std::filesystem::path root = FileSystem::Get().GetRootPath();
        if (root.empty())
            root = std::filesystem::current_path();

        std::filesystem::path logDir = root / "logs";
        s_LogDirectory = logDir.string();
        std::filesystem::create_directories(logDir);

        s_LogFilePath = (logDir / "console.log").string();

        auto fileSink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(s_LogFilePath, kMaxLogFileBytes,
                                                                               kKeptPreviousLogs, true);
        fileSink->set_pattern(kFilePattern);
        sinks.push_back(fileSink);
    }
    catch (const std::exception& e)
    {
        s_LogFilePath.clear();
        std::cerr << "[UHE::Log] WARNING: could not create console.log: " << e.what() << std::endl;
    }

    s_CoreLogger = std::make_shared<spdlog::logger>("UHE", sinks.begin(), sinks.end());
    s_CoreLogger->set_level(spdlog::level::trace);
    s_CoreLogger->flush_on(spdlog::level::err);

    s_ClientLogger = std::make_shared<spdlog::logger>("APP", sinks.begin(), sinks.end());
    s_ClientLogger->set_level(spdlog::level::trace);
    s_ClientLogger->flush_on(spdlog::level::err);

    // Register with the registry so the periodic flusher below reaches them
    // and console.log keeps up with the app without paying per-message I/O.
    spdlog::register_logger(s_CoreLogger);
    spdlog::register_logger(s_ClientLogger);
    spdlog::flush_every(std::chrono::seconds(1));

    if (!s_LogFilePath.empty())
        s_CoreLogger->info("Console log file: {}", s_LogFilePath);
}

void Log::ForEachRecentLine(void (*visit)(std::string_view line, void* context), void* context)
{
    const u64 count = s_RecentCount.load(std::memory_order_acquire);
    for (u64 i = count > kRecentLines ? count - kRecentLines : 0; i < count; ++i)
    {
        const char* line = s_RecentLines[i % kRecentLines];
        visit(std::string_view(line, strnlen(line, kRecentLineBytes)), context);
    }
}

} // namespace UHE
