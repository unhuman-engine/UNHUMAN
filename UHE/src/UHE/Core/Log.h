#pragma once

#ifndef GLM_ENABLE_EXPERIMENTAL
    #define GLM_ENABLE_EXPERIMENTAL
#endif
#include "Core.h"
#include "UHE/ImGui/ImGuiLogsink.h"
#include "glm/gtx/string_cast.hpp"
#include "spdlog/spdlog.h"

namespace UHE
{

class UHE_API Log
{
public:
    static void Init();
    inline static std::shared_ptr<spdlog::logger>& GetCoreLogger() { return s_CoreLogger; }
    inline static std::shared_ptr<spdlog::logger>& GetClientLogger() { return s_ClientLogger; }

public:
    static std::shared_ptr<ImGuiLogSink<std::mutex>> GetImGuiSink() { return s_ImGuiSink; }

    // Absolute path of the per-session console.log file (empty if the file
    // sink could not be created).
    static const std::string& GetLogFilePath() { return s_LogFilePath; }

    // The folder holding console.log and the sessions before it; crash reports go there too.
    static const std::string& GetLogDirectory() { return s_LogDirectory; }

    // Hands the last log lines to \p visit, oldest first, for a crash report. Safe in a signal
    // handler: it reads fixed storage and takes no lock, so a line another thread was writing
    // when the process crashed can come out torn.
    static void ForEachRecentLine(void (*visit)(std::string_view line, void* context), void* context);

private:
    static std::shared_ptr<ImGuiLogSink<std::mutex>> s_ImGuiSink;
    static std::string s_LogFilePath;
    static std::string s_LogDirectory;

private:
    static std::shared_ptr<spdlog::logger> s_CoreLogger;
    static std::shared_ptr<spdlog::logger> s_ClientLogger;
};

} // namespace UHE

#define UHE_CORE_ERROR(...) ::UHE::Log::GetCoreLogger()->error(__VA_ARGS__)
#define UHE_CORE_WARN(...) ::UHE::Log::GetCoreLogger()->warn(__VA_ARGS__)
#define UHE_CORE_INFO(...) ::UHE::Log::GetCoreLogger()->info(__VA_ARGS__)
#define UHE_CORE_TRACE(...) ::UHE::Log::GetCoreLogger()->trace(__VA_ARGS__)
#define UHE_CORE_CRITICAL(...) ::UHE::Log::GetCoreLogger()->critical(__VA_ARGS__)

#define UHE_TRACE(...) ::UHE::Log::GetClientLogger()->trace(__VA_ARGS__)
#define UHE_WARN(...) ::UHE::Log::GetClientLogger()->warn(__VA_ARGS__)
#define UHE_INFO(...) ::UHE::Log::GetClientLogger()->info(__VA_ARGS__)
#define UHE_CRITICAL(...) ::UHE::Log::GetClientLogger()->critical(__VA_ARGS__)
#define UHE_ERROR(...) ::UHE::Log::GetClientLogger()->error(__VA_ARGS__)
