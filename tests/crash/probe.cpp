// The child process tests/crash runs. In its working directory it logs to logs/, installs the crash handler and
// dies the way its argument asks: `segfault`, `abort`, `throw` or `two-threads`. `log <name>` logs one line and
// exits instead, which is one session of the log rotation test.
//
// Each crash happens in a function of its own name, which the report's backtrace has to show.
#include <atomic>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <thread>
#include "UHE/Core/CrashHandler.h"
#include "UHE/Core/Log.h"
#include "UHE/Core/SystemInfo.h"
#include "UHE/RHI/RHICore.h"

#ifdef _WIN32
    #include <Windows.h>
#else
    #include <csignal>
    #include <unistd.h>
#endif

// Volatile, so the compiler cannot see the write is to null and replace it with a trap instruction.
int* volatile g_Nowhere = nullptr;
// Called through a pointer that drops abort's noreturn: a noreturn call that ends a function leaves a return address
// past its end, which a backtrace names as whatever function comes next.
void (*volatile g_Abort)() = std::abort;

void ProbeSegfault()
{
    *g_Nowhere = 1;
}

void ProbeAbort()
{
    g_Abort();
}

void ProbeThrow()
{
    throw std::runtime_error("probe exception");
}

// two-threads: the main thread segfaults, and a second thread aborts while the handler is still busy with the first
// crash. The handler calls the one installed before it once the report is written and before it ends the process;
// the probe installs that one, so it knows the handler is busy, sets off the second crash and gives it time to
// arrive. Only the first crash may end the process, so it dies of SIGSEGV and the line below gets printed.
std::atomic<bool> g_FirstCrashReported{false};
std::atomic<bool> g_SecondCrashStarted{false};
constexpr std::string_view kOutlivedSecondCrash = "probe: the reporter outlived the second crash\n";

void ProbeSecondThread()
{
    while (!g_FirstCrashReported.load())
        std::this_thread::yield();
    g_SecondCrashStarted.store(true);
    g_Abort();
}

void AfterFirstReport()
{
    g_FirstCrashReported.store(true);
    while (!g_SecondCrashStarted.load())
    {
    }
#ifdef _WIN32
    Sleep(200);
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), kOutlivedSecondCrash.data(), DWORD(kOutlivedSecondCrash.size()), &written,
              nullptr);
#else
    const timespec wait{.tv_sec = 0, .tv_nsec = 200'000'000};
    nanosleep(&wait, nullptr);
    [[maybe_unused]] const ssize_t written =
        write(STDERR_FILENO, kOutlivedSecondCrash.data(), kOutlivedSecondCrash.size());
#endif
}

#ifdef _WIN32
LONG WINAPI AfterFirstReportFilter(EXCEPTION_POINTERS*)
{
    AfterFirstReport();
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

void InstallAfterFirstReport()
{
#ifdef _WIN32
    SetUnhandledExceptionFilter(AfterFirstReportFilter);
#else
    struct sigaction action{};
    action.sa_handler = [](int) { AfterFirstReport(); };
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, nullptr);
#endif
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    // abort() would otherwise show a dialog (Debug) or hand over to Windows Error Reporting (Release) instead of
    // exiting with code 3.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    UHE::Log::Init();
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "log")
    {
        UHE_CORE_INFO("session {}", argc > 2 ? argv[2] : "");
        return 0;
    }

    if (mode == "two-threads")
        InstallAfterFirstReport();
    UHE::CrashHandler::Install(UHE::Log::GetLogDirectory());
    UHE::RHI::DeviceLimits gpu;
    gpu.DeviceName = "Probe GPU";
    gpu.VendorID = 0x10DE;
    gpu.DeviceID = 0x2704;
    gpu.ApiVersion = (1u << 22) | (3u << 12) | 280u;
    gpu.DriverName = "probe-driver";
    gpu.DriverInfo = "probe 1.0";
    gpu.DriverVersion = "1.0.0";
    UHE::ReportSystem(&gpu);
    UHE_CORE_INFO("probe: last line before the crash");

    if (mode == "segfault")
        ProbeSegfault();
    else if (mode == "abort")
        ProbeAbort();
    else if (mode == "throw")
        ProbeThrow();
    else if (mode == "two-threads")
    {
        std::thread(ProbeSecondThread).detach();
        ProbeSegfault();
    }
    return 2;
}
