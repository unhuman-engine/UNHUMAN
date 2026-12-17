#pragma once
#include <string>
#include <vector>
#include "UHE/Core/Core.h"

namespace UHE::CrashHandler
{
/// @brief Writes `<reportDirectory>/crash-<UTC time>.txt` when the process dies of a fatal signal (Linux), an
/// unhandled structured exception (Windows, with a `.dmp` minidump beside it) or an uncaught C++ exception, then
/// lets it die the way it would have, so exit codes and core dumps stay what they were.
///
/// The report holds the cause, a backtrace, the system section and the last log lines. Call once, as early as
/// possible and from the main thread: on Linux only the calling thread gets an alternate stack to report a stack
/// overflow on.
UHE_API void Install(const std::string& reportDirectory);

/// @brief Replaces the system section of reports written from now on (ReportSystem sets it once the GPU is known).
UHE_API void SetSystemReport(const std::vector<std::string>& lines);
} // namespace UHE::CrashHandler
