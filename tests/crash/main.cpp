// Crash harness: runs crash_probe as a child that dies of a segfault, an abort and an uncaught exception, and checks
// that each still dies as it would without the handler and leaves a report naming the cause, the crashing function,
// the machine and the last log lines. Then runs it as successive sessions to check console.log rotation.

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <Windows.h>
#else
    #include <fcntl.h>
    #include <sys/resource.h>
    #include <sys/wait.h>
    #include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
int g_failures = 0;

void check(bool condition, const std::string& what)
{
    std::cout << (condition ? "  ok   - " : "  FAIL - ") << what << '\n';
    g_failures += condition ? 0 : 1;
}

void section(const std::string& name)
{
    std::cout << "\n[ " << name << " ]\n";
}

std::string ReadFile(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

/// The text of a report section, from the line after \p header up to \p next, or to the end without one.
std::string_view Section(std::string_view report, std::string_view header, std::string_view next = {})
{
    const size_t begin = report.find(header);
    if (begin == std::string_view::npos)
        return {};
    report.remove_prefix(begin + header.size());
    return next.empty() ? report : report.substr(0, report.find(next));
}

struct Outcome
{
    bool Ran = false;
    int Signal = 0; ///< Linux: the signal it died of, 0 when it exited
    unsigned long ExitCode = 0;
};

/// Runs the probe in \p directory with its stdout and stderr in `<directory>/output.txt`.
Outcome RunProbe(const fs::path& directory, const std::vector<std::string>& arguments)
{
    const fs::path output = directory / "output.txt";
#ifdef _WIN32
    std::wstring commandLine = L"\"" + fs::path(UHE_CRASH_PROBE).wstring() + L"\"";
    for (const std::string& argument : arguments)
        commandLine += L" " + fs::path(argument).wstring();

    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    const HANDLE log = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = log;
    startup.hStdError = log;
    PROCESS_INFORMATION process{};
    const bool started = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                        directory.c_str(), &startup, &process) != 0;
    CloseHandle(log);
    if (!started)
        return {};
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return {true, 0, code};
#else
    std::string probe = UHE_CRASH_PROBE;
    std::vector<std::string> storage = arguments;
    std::vector<char*> argv{probe.data()};
    for (std::string& argument : storage)
        argv.push_back(argument.data());
    argv.push_back(nullptr);

    const pid_t child = fork();
    if (child == 0)
    {
        // No core files from crashes caused on purpose.
        const rlimit noCore{0, 0};
        setrlimit(RLIMIT_CORE, &noCore);
        const int log = open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log >= 0 && dup2(log, STDOUT_FILENO) >= 0 && dup2(log, STDERR_FILENO) >= 0 && chdir(directory.c_str()) == 0)
            execv(probe.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child)
        return {};
    return {true, WIFSIGNALED(status) ? WTERMSIG(status) : 0,
            WIFEXITED(status) ? static_cast<unsigned long>(WEXITSTATUS(status)) : 0};
#endif
}

std::vector<fs::path> CrashReports(const fs::path& logs)
{
    std::vector<fs::path> reports;
    for (const fs::directory_entry& entry : fs::directory_iterator(logs))
    {
        const std::string name = entry.path().filename().string();
        if (name.starts_with("crash-") && name.ends_with(".txt"))
            reports.push_back(entry.path());
    }
    return reports;
}

struct CrashCase
{
    std::string Mode;
    std::string HowItDies;          ///< for the check's message
    int Signal;                     ///< Linux
    unsigned long ExitCode;         ///< Windows
    std::vector<std::string> Cause; ///< what the report's header must say
    std::string Function;           ///< the frame the backtrace must show
    std::string Output = {};        ///< a line the probe's own output must also have
};

void CheckCrash(const fs::path& root, const CrashCase& crash)
{
    section(crash.Mode);
    const fs::path directory = root / crash.Mode;
    fs::create_directories(directory);
    const Outcome outcome = RunProbe(directory, {crash.Mode});
    check(outcome.Ran, "the probe ran");
#ifdef _WIN32
    check(outcome.ExitCode == crash.ExitCode,
          "it died " + crash.HowItDies + " (exit code " + std::to_string(outcome.ExitCode) + ")");
#else
    check(outcome.Signal == crash.Signal,
          "it died " + crash.HowItDies + " (signal " + std::to_string(outcome.Signal) + ")");
#endif

    const std::vector<fs::path> reports = CrashReports(directory / "logs");
    check(reports.size() == 1, "it wrote one crash report");
    if (reports.size() != 1)
        return;
    const std::string report = ReadFile(reports[0]);

    const std::string_view header = Section(report, "UHE crash report\n", "\n[Backtrace]\n");
    for (const std::string& cause : crash.Cause)
        check(header.find(cause) != std::string_view::npos, "the report says '" + cause + "'");

    const std::string_view backtrace = Section(report, "\n[Backtrace]\n", "\n[System]\n");
    check(backtrace.find(crash.Function) != std::string_view::npos, "a backtrace frame names " + crash.Function);

    const std::string_view system = Section(report, "\n[System]\n", "\n[Recent log]\n");
    check(system.starts_with("OS: ") && system.find("\nCPU: ") != std::string_view::npos &&
              system.find("\nMemory: ") != std::string_view::npos && system.find("\nBuild: ") != std::string_view::npos,
          "the system section describes the machine");
    check(system.find("\nGPU: Probe GPU (vendor 0x10de, device 0x2704)\nVulkan: 1.3.280\n"
                      "Driver: probe-driver, probe 1.0, version 1.0.0\n") != std::string_view::npos,
          "the system section has the GPU the probe reported");

    std::string_view log = Section(report, "\n[Recent log]\n");
    check(log.find("[SYSTEM] OS: ") != std::string_view::npos, "the recent log has the [SYSTEM] lines");
    while (log.ends_with('\n'))
        log.remove_suffix(1);
    check(log.substr(log.find_last_of('\n') + 1).ends_with("probe: last line before the crash"),
          "the recent log ends with the probe's last line");

    const std::string output = ReadFile(directory / "output.txt");
    check(output.find("report written to ") != std::string::npos &&
              output.find(reports[0].filename().string()) != std::string::npos,
          "stderr names the report");
    if (!crash.Output.empty())
        check(output.find(crash.Output) != std::string::npos, "the probe printed '" + crash.Output + "'");
#ifdef _WIN32
    fs::path dump = reports[0];
    dump.replace_extension(".dmp");
    check(fs::file_size(dump) > 0, "a minidump is beside it");
#endif
}

void CheckRotation(const fs::path& root)
{
    section("log rotation");
    const fs::path directory = root / "rotation";
    fs::create_directories(directory);
    constexpr int kSessions = 7;
    bool exited = true;
    for (int session = 1; session <= kSessions; ++session)
    {
        const Outcome outcome = RunProbe(directory, {"log", std::to_string(session)});
        exited = exited && outcome.Ran && outcome.Signal == 0 && outcome.ExitCode == 0;
    }
    check(exited, "every session exited cleanly");

    const fs::path logs = directory / "logs";
    const std::string current = ReadFile(logs / "console.log");
    check(current.find("session 7") != std::string::npos && current.find("session 6") == std::string::npos,
          "console.log holds the last session alone");
    for (int previous = 1; previous <= 4; ++previous)
    {
        const std::string name = "console." + std::to_string(previous) + ".log";
        const std::string text = ReadFile(logs / name);
        check(text.find("session " + std::to_string(kSessions - previous)) != std::string::npos,
              name + " holds session " + std::to_string(kSessions - previous));
    }
    size_t files = 0;
    for ([[maybe_unused]] const fs::directory_entry& entry : fs::directory_iterator(logs))
        ++files;
    check(files == 5 && !fs::exists(logs / "console.5.log"), "older sessions are dropped: 5 logs kept");
}

void SetEnvironment(const char* name, const std::string& value)
{
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

unsigned long ProcessId()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}
} // namespace

int main()
{
    // ASan's SIGSEGV handler would run after UHE's and exit with ASan's own status instead of dying of the signal.
    // Off for the probe, so it ends by the signal's default action as a build without sanitizers does.
    const char* asanOptions = std::getenv("ASAN_OPTIONS");
    SetEnvironment("ASAN_OPTIONS",
                   std::string(asanOptions != nullptr ? asanOptions : "") + ":handle_segv=0:handle_abort=0");
#ifdef _WIN32
    // Inherited by the probe: its crashes must not wait on an error dialog.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    constexpr unsigned long kAccessViolation = 0xC0000005;
    constexpr unsigned long kAbortExitCode = 3;
    const std::string segfaultCause = "EXCEPTION_ACCESS_VIOLATION";
    const std::string segfaultAddress = "writing 0x0";
#else
    constexpr unsigned long kAccessViolation = 0;
    constexpr unsigned long kAbortExitCode = 0;
    const std::string segfaultCause = "Signal: SIGSEGV";
    const std::string segfaultAddress = "address 0x0";
#endif

    const fs::path root = fs::temp_directory_path() / ("uhe_crash_test_" + std::to_string(ProcessId()));
    fs::remove_all(root);

    CheckCrash(
        root,
        {"segfault", "of a segfault", SIGSEGV, kAccessViolation, {segfaultCause, segfaultAddress}, "ProbeSegfault"});
    CheckCrash(root, {"abort", "of an abort", SIGABRT, kAbortExitCode, {"Signal: SIGABRT"}, "ProbeAbort"});
    CheckCrash(root, {"throw",
                      "of an abort",
                      SIGABRT,
                      kAbortExitCode,
                      {"Signal: SIGABRT", "Uncaught exception: probe exception"},
                      "ProbeThrow"});
    // The second thread's abort waits for the first crash's report; the process dies of the first crash.
    CheckCrash(root, {"two-threads",
                      "of the first thread's segfault",
                      SIGSEGV,
                      kAccessViolation,
                      {segfaultCause},
                      "ProbeSegfault",
                      "probe: the reporter outlived the second crash"});
    CheckRotation(root);

    std::error_code ignored;
    fs::remove_all(root, ignored);

    std::cout << '\n' << (g_failures == 0 ? "all crash tests passed" : "crash tests FAILED") << '\n';
    return g_failures == 0 ? 0 : 1;
}
