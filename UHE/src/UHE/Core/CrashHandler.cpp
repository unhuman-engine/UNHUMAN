#include "uhepch.h"
#include "CrashHandler.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <concepts>
#include <csignal>
#include <exception>
#include <filesystem>
#include <iterator>
#include <string_view>
#include "UHE/Core/Log.h"
#include "UHE/Core/SystemInfo.h"

#ifdef UHE_PLATFORM_LINUX
    #include <cerrno>
    #include <execinfo.h>
    #include <fcntl.h>
    #include <sys/syscall.h>
    #include <unistd.h>
#else
// clang-format off
    #include <Windows.h>
    #include <DbgHelp.h>
// clang-format on
#endif

namespace UHE::CrashHandler
{
namespace
{
#ifdef UHE_PLATFORM_LINUX
using NativeFile = int;
using ThreadId = pid_t;
#else
using NativeFile = HANDLE;
using ThreadId = DWORD;
#endif

constexpr int kMaxFrames = 128;

/// Text in a fixed buffer, truncated when full. A report is built without the heap, which the crash may have
/// corrupted, and on Linux inside a signal handler, where allocating is not allowed.
template <size_t Capacity> class FixedText
{
public:
    FixedText& operator<<(std::string_view text)
    {
        const size_t count = std::min(text.size(), Capacity - 1 - m_Size);
        std::copy_n(text.begin(), count, m_Data + m_Size);
        m_Size += count;
        m_Data[m_Size] = '\0';
        return *this;
    }

    /// \p value in \p base, zero-padded to \p width digits.
    template <std::integral T> FixedText& Number(T value, int base = 10, int width = 0)
    {
        char digits[72];
        const char* end = std::to_chars(digits, digits + sizeof(digits), value, base).ptr;
        for (auto count = end - digits; count < width; ++count)
            *this << "0";
        return *this << std::string_view(digits, end);
    }

    void Clear()
    {
        m_Size = 0;
        m_Data[0] = '\0';
    }

    std::string_view View() const { return {m_Data, m_Size}; }
    const char* CStr() const { return m_Data; }

private:
    char m_Data[Capacity] = {};
    size_t m_Size = 0;
};

// Fixed storage, set up before any crash: a crash during static destruction still finds it intact.
FixedText<4096> s_ReportDirectory; ///< absolute, ending in a separator
FixedText<4096> s_SystemReport;
FixedText<1024> s_Termination; ///< what std::terminate was called for, written just before the abort it reports
std::atomic<ThreadId> s_ReportingThread{0}; ///< the thread writing the report; 0 before a crash
std::terminate_handler s_PreviousTerminate = nullptr;

void Write(NativeFile file, std::string_view text)
{
#ifdef UHE_PLATFORM_LINUX
    while (!text.empty())
    {
        const ssize_t written = write(file, text.data(), text.size());
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return;
        text.remove_prefix(static_cast<size_t>(written));
    }
#else
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
#endif
}

/// True for the first thread to crash, which then writes the report. A crash on that thread while it reports returns
/// false, so it goes on to the default action. A crash on any other thread never returns: with heap corruption a
/// second thread often crashes right after the first, and ending the process then would cut the report short. It
/// waits for the reporter to end the process instead.
bool BeginReport()
{
#ifdef UHE_PLATFORM_LINUX
    const auto self = static_cast<ThreadId>(syscall(SYS_gettid));
#else
    const ThreadId self = GetCurrentThreadId();
#endif
    ThreadId reporter = 0;
    if (s_ReportingThread.compare_exchange_strong(reporter, self))
        return true;
    if (reporter == self)
        return false;
    for (;;)
    {
#ifdef UHE_PLATFORM_LINUX
        pause();
#else
        Sleep(INFINITE);
#endif
    }
}

NativeFile StandardError()
{
#ifdef UHE_PLATFORM_LINUX
    return STDERR_FILENO;
#else
    return GetStdHandle(STD_ERROR_HANDLE);
#endif
}

struct UtcTime
{
    std::chrono::year_month_day Date;
    std::chrono::hh_mm_ss<std::chrono::seconds> Time;
};

// Calendar arithmetic only: gmtime is not async-signal-safe.
UtcTime Now()
{
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const auto day = std::chrono::floor<std::chrono::days>(now);
    return {std::chrono::year_month_day(day), std::chrono::hh_mm_ss(now - day)};
}

template <size_t N>
void AppendTime(FixedText<N>& text, const UtcTime& time, std::string_view dateTimeSeparator,
                std::string_view timeSeparator)
{
    text.Number(static_cast<int>(time.Date.year()), 10, 4) << "-";
    text.Number(static_cast<unsigned>(time.Date.month()), 10, 2) << "-";
    text.Number(static_cast<unsigned>(time.Date.day()), 10, 2) << dateTimeSeparator;
    text.Number(time.Time.hours().count(), 10, 2) << timeSeparator;
    text.Number(time.Time.minutes().count(), 10, 2) << timeSeparator;
    text.Number(time.Time.seconds().count(), 10, 2);
}

FixedText<4096> ReportPath(const UtcTime& time, std::string_view extension)
{
    FixedText<4096> path;
    path << s_ReportDirectory.View() << "crash-";
    AppendTime(path, time, "_", "-");
    path << extension;
    return path;
}

void WriteHeader(NativeFile file, const UtcTime& time, std::string_view cause)
{
    FixedText<512> header;
    header << "UHE crash report\nTime: ";
    AppendTime(header, time, " ", ":");
    header << " UTC\n" << cause << "\n";
    Write(file, header.View());
    if (!s_Termination.View().empty())
    {
        Write(file, s_Termination.View());
        Write(file, "\n");
    }
}

void WriteSystemAndLog(NativeFile file)
{
    Write(file, "\n[System]\n");
    Write(file, s_SystemReport.View());
    Write(file, "\n[Recent log]\n");
    Log::ForEachRecentLine([](std::string_view line, void* context)
                           { Write(*static_cast<NativeFile*>(context), line); }, &file);
}

void Announce(std::string_view path, bool written)
{
    FixedText<4200> note;
    if (written)
        note << "UHE crashed; report written to " << path << "\n";
    else
        note << "UHE crashed; could not create " << path << ", so the report is above\n";
    Write(StandardError(), note.View());
}

[[noreturn]] void OnTerminate()
{
    if (const std::exception_ptr current = std::current_exception())
    {
        try
        {
            std::rethrow_exception(current);
        }
        catch (const std::exception& e)
        {
            s_Termination << "Uncaught exception: " << e.what();
        }
        catch (...)
        {
            s_Termination << "Uncaught exception of a type not derived from std::exception";
        }
    }
    else
    {
        s_Termination << "std::terminate called without an active exception";
    }
    // The default handler prints the exception as well and aborts; either way the SIGABRT handler writes the report.
    if (s_PreviousTerminate != nullptr)
        s_PreviousTerminate();
    std::abort();
}

#ifdef UHE_PLATFORM_LINUX
constexpr int kFatalSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
struct sigaction s_PreviousActions[std::size(kFatalSignals)];
alignas(16) char s_AlternateStack[64 * 1024];

std::string_view SignalName(int number)
{
    switch (number)
    {
        case SIGSEGV:
            return "SIGSEGV (invalid memory access)";
        case SIGBUS:
            return "SIGBUS (bus error)";
        case SIGILL:
            return "SIGILL (illegal instruction)";
        case SIGFPE:
            return "SIGFPE (arithmetic error)";
        case SIGABRT:
            return "SIGABRT (abort)";
        default:
            return "signal";
    }
}

// Async-signal-safe throughout: fixed buffers, open and write, and backtrace, which Install has already warmed up.
void OnFatalSignal(int number, siginfo_t* info, void* context)
{
    if (BeginReport())
    {
        const UtcTime time = Now();
        const auto path = ReportPath(time, ".txt");
        const int file = open(path.CStr(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const int out = file >= 0 ? file : STDERR_FILENO;

        FixedText<256> cause;
        cause << "Signal: " << SignalName(number) << ", code ";
        cause.Number(info->si_code);
        if (number != SIGABRT)
        {
            cause << ", address 0x";
            cause.Number(reinterpret_cast<uintptr_t>(info->si_addr), 16);
        }
        WriteHeader(out, time, cause.View());

        Write(out, "\n[Backtrace]\n");
        void* frames[kMaxFrames];
        backtrace_symbols_fd(frames, backtrace(frames, kMaxFrames), out);
        WriteSystemAndLog(out);
        if (file >= 0)
            close(file);
        Announce(path.View(), file >= 0);

        // A handler that was there first (a sanitizer's) still gets to report.
        const auto index = std::find(std::begin(kFatalSignals), std::end(kFatalSignals), number) - kFatalSignals;
        const struct sigaction& previous = s_PreviousActions[index];
        if ((previous.sa_flags & SA_SIGINFO) != 0 && previous.sa_sigaction != nullptr)
            previous.sa_sigaction(number, info, context);
        else if ((previous.sa_flags & SA_SIGINFO) == 0 && previous.sa_handler != SIG_DFL &&
                 previous.sa_handler != SIG_IGN)
            previous.sa_handler(number);
    }
    // Die of the same signal by its default action, so the exit status and a core dump are what they would have been
    // without the handler. The signal stays blocked until the handler returns and is delivered then.
    std::signal(number, SIG_DFL);
    std::raise(number);
}
#else
constexpr DWORD kMsvcCppException = 0xE06D7363; ///< what `throw` raises
LPTOP_LEVEL_EXCEPTION_FILTER s_PreviousFilter = nullptr;

std::string_view ExceptionName(DWORD code)
{
    switch (code)
    {
        case EXCEPTION_ACCESS_VIOLATION:
            return "EXCEPTION_ACCESS_VIOLATION";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_BREAKPOINT:
            return "EXCEPTION_BREAKPOINT";
        case EXCEPTION_DATATYPE_MISALIGNMENT:
            return "EXCEPTION_DATATYPE_MISALIGNMENT";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
            return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
        case EXCEPTION_ILLEGAL_INSTRUCTION:
            return "EXCEPTION_ILLEGAL_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR:
            return "EXCEPTION_IN_PAGE_ERROR";
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
            return "EXCEPTION_INT_DIVIDE_BY_ZERO";
        case EXCEPTION_PRIV_INSTRUCTION:
            return "EXCEPTION_PRIV_INSTRUCTION";
        case EXCEPTION_STACK_OVERFLOW:
            return "EXCEPTION_STACK_OVERFLOW";
        default:
            return "exception";
    }
}

void WriteBacktrace(HANDLE file, CONTEXT context)
{
    STACKFRAME64 frame{};
    #if defined(_M_X64) || defined(__x86_64__)
    constexpr DWORD kMachine = IMAGE_FILE_MACHINE_AMD64;
    frame.AddrPC.Offset = context.Rip;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrFrame.Offset = context.Rbp;
    #elif defined(_M_ARM64) || defined(__aarch64__)
    constexpr DWORD kMachine = IMAGE_FILE_MACHINE_ARM64;
    frame.AddrPC.Offset = context.Pc;
    frame.AddrStack.Offset = context.Sp;
    frame.AddrFrame.Offset = context.Fp;
    #else
        #error "WriteBacktrace needs this architecture's stack registers"
    #endif
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrStack.Mode = AddrModeFlat;
    frame.AddrFrame.Mode = AddrModeFlat;

    const HANDLE process = GetCurrentProcess();
    const HANDLE thread = GetCurrentThread();
    alignas(SYMBOL_INFO) char symbolStorage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME];
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolStorage);
    for (int depth = 0; depth < kMaxFrames; ++depth)
    {
        if (!StackWalk64(kMachine, process, thread, &frame, &context, nullptr, SymFunctionTableAccess64,
                         SymGetModuleBase64, nullptr) ||
            frame.AddrPC.Offset == 0)
            break;
        const DWORD64 address = frame.AddrPC.Offset;
        // Past the first frame the address is a return address, the instruction after the call: when the call was a
        // function's last instruction, that is already the next function.
        const DWORD64 lookup = depth == 0 ? address : address - 1;

        FixedText<1024> line;
        line << "0x";
        line.Number(address, 16);
        const DWORD64 moduleBase = SymGetModuleBase64(process, lookup);
        char modulePath[MAX_PATH];
        if (moduleBase != 0 &&
            GetModuleFileNameA(reinterpret_cast<HMODULE>(moduleBase), modulePath, sizeof(modulePath)) != 0)
        {
            const std::string_view module(modulePath);
            line << " " << module.substr(module.find_last_of("\\/") + 1) << "+0x";
            line.Number(address - moduleBase, 16);
        }
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;
        DWORD64 displacement = 0;
        if (SymFromAddr(process, lookup, &displacement, symbol))
            line << " " << std::string_view(symbol->Name, symbol->NameLen);
        IMAGEHLP_LINE64 source{};
        source.SizeOfStruct = sizeof(source);
        DWORD column = 0;
        if (SymGetLineFromAddr64(process, lookup, &column, &source))
        {
            line << " (" << source.FileName << ":";
            line.Number(source.LineNumber) << ")";
        }
        line << "\n";
        Write(file, line.View());
    }
}

void WriteMinidump(const char* path, EXCEPTION_POINTERS* exception)
{
    const HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), exception, FALSE};
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                      static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo),
                      exception != nullptr ? &info : nullptr, nullptr, nullptr);
    CloseHandle(file);
}

/// \p exception is null for an abort, which is reported from the stack it was called on.
void WriteReport(std::string_view cause, EXCEPTION_POINTERS* exception)
{
    const UtcTime time = Now();
    const auto path = ReportPath(time, ".txt");
    const HANDLE file =
        CreateFileA(path.CStr(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool created = file != INVALID_HANDLE_VALUE;
    const HANDLE out = created ? file : StandardError();

    WriteHeader(out, time, cause);
    Write(out, "\n[Backtrace]\n");
    CONTEXT context{};
    if (exception != nullptr)
        context = *exception->ContextRecord;
    else
        RtlCaptureContext(&context);
    WriteBacktrace(out, context);
    WriteSystemAndLog(out);
    if (created)
        CloseHandle(file);

    WriteMinidump(ReportPath(time, ".dmp").CStr(), exception);
    Announce(path.View(), created);
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* exception)
{
    const EXCEPTION_RECORD& record = *exception->ExceptionRecord;
    // An uncaught C++ exception arrives here first. The CRT's filter turns it into std::terminate, whose handler
    // records the message and reports through abort.
    if (record.ExceptionCode != kMsvcCppException && BeginReport())
    {
        FixedText<256> cause;
        cause << "Exception: " << ExceptionName(record.ExceptionCode) << " (0x";
        cause.Number(record.ExceptionCode, 16) << ") at 0x";
        cause.Number(reinterpret_cast<uintptr_t>(record.ExceptionAddress), 16);
        if ((record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION || record.ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
            record.NumberParameters >= 2)
        {
            const ULONG_PTR access = record.ExceptionInformation[0];
            cause << (access == 1 ? ", writing 0x" : access == 8 ? ", executing 0x" : ", reading 0x");
            cause.Number(record.ExceptionInformation[1], 16);
        }
        WriteReport(cause.View(), exception);
    }
    // Then on to Windows Error Reporting, which ends the process with the exception's code.
    return s_PreviousFilter != nullptr ? s_PreviousFilter(exception) : EXCEPTION_CONTINUE_SEARCH;
}

// abort() raises SIGABRT and, when the handler returns, ends the process as it always does.
void OnAbort(int)
{
    if (BeginReport())
        WriteReport("Signal: SIGABRT (abort)", nullptr);
}
#endif
} // namespace

void Install(const std::string& reportDirectory)
{
    std::error_code error;
    s_ReportDirectory << (std::filesystem::absolute(reportDirectory, error) / "").string();
    SetSystemReport(DescribeSystem(nullptr));
    // Per thread on Windows: an uncaught exception elsewhere aborts without its message, and is still reported.
    s_PreviousTerminate = std::set_terminate(OnTerminate);

#ifdef UHE_PLATFORM_LINUX
    stack_t stack{};
    stack.ss_sp = s_AlternateStack;
    stack.ss_size = sizeof(s_AlternateStack);
    sigaltstack(&stack, nullptr);

    // backtrace() loads the unwinder on its first call, which allocates: do that here rather than in the handler.
    void* frame = nullptr;
    backtrace(&frame, 1);

    struct sigaction action{};
    action.sa_sigaction = OnFatalSignal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < std::size(kFatalSignals); ++i)
        sigaction(kFatalSignals[i], &action, &s_PreviousActions[i]);
#else
    // Symbols are loaded lazily inside the filter, but initialising dbghelp there would be too late.
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    // Stack for the filter to run on after a stack overflow, on this thread.
    ULONG guarantee = 64 * 1024;
    SetThreadStackGuarantee(&guarantee);
    s_PreviousFilter = SetUnhandledExceptionFilter(OnUnhandledException);
    std::signal(SIGABRT, OnAbort);
#endif
    UHE_CORE_INFO("Crash reports go to {}", s_ReportDirectory.View());
}

void SetSystemReport(const std::vector<std::string>& lines)
{
    s_SystemReport.Clear();
    for (const std::string& line : lines)
        s_SystemReport << line << "\n";
}
} // namespace UHE::CrashHandler
