#include "uhepch.h"
#include "SystemInfo.h"
#include <format>
#include <thread>
#include "UHE/Core/CrashHandler.h"
#include "UHE/RHI/RHICore.h"

#ifdef UHE_PLATFORM_LINUX
    #include <fstream>
    #include <sys/utsname.h>
    #include <unistd.h>
#endif

namespace UHE
{
namespace
{
#ifdef UHE_PLATFORM_LINUX
/// The value of the first `key <separator> value` line of a text file, trimmed of blanks and quotes.
std::string ReadField(const char* path, std::string_view key, char separator)
{
    std::ifstream file(path);
    for (std::string line; std::getline(file, line);)
    {
        if (!line.starts_with(key))
            continue;
        const size_t at = line.find_first_not_of(" \t", key.size());
        if (at == std::string::npos || line[at] != separator)
            continue;
        const size_t begin = line.find_first_not_of(" \t\"", at + 1);
        if (begin == std::string::npos)
            return {};
        return line.substr(begin, line.find_last_not_of(" \t\"") - begin + 1);
    }
    return {};
}

std::string OperatingSystem()
{
    utsname name{};
    if (uname(&name) != 0)
        return "Linux";
    const std::string kernel = std::format("{} {}, {}", name.sysname, name.release, name.machine);
    const std::string distribution = ReadField("/etc/os-release", "PRETTY_NAME", '=');
    return distribution.empty() ? kernel : std::format("{} ({})", distribution, kernel);
}

std::string CpuModel()
{
    return ReadField("/proc/cpuinfo", "model name", ':');
}

u64 MemoryBytes()
{
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long pageSize = sysconf(_SC_PAGESIZE);
    return pages > 0 && pageSize > 0 ? static_cast<u64>(pages) * static_cast<u64>(pageSize) : 0;
}
#else
std::string OperatingSystem()
{
    // GetVersionEx reports what the executable's manifest claims to support; RtlGetVersion reports what runs.
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto rtlGetVersion =
        reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (rtlGetVersion == nullptr || rtlGetVersion(&version) != 0)
        return "Windows";
    return std::format("Windows {}.{} build {}", version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber);
}

std::string CpuModel()
{
    char name[256] = {};
    DWORD size = sizeof(name);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, name, &size) != ERROR_SUCCESS)
        return {};
    const std::string_view text(name);
    const size_t begin = text.find_first_not_of(' ');
    return begin == std::string_view::npos ? std::string()
                                           : std::string(text.substr(begin, text.find_last_not_of(' ') - begin + 1));
}

u64 MemoryBytes()
{
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    return GlobalMemoryStatusEx(&status) ? status.ullTotalPhys : 0;
}
#endif

std::string Compiler()
{
#if defined(__clang__)
    return std::format("Clang {}.{}.{}", __clang_major__, __clang_minor__, __clang_patchlevel__);
#elif defined(__GNUC__)
    return std::format("GCC {}.{}.{}", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#elif defined(_MSC_VER)
    return std::format("MSVC {}", _MSC_FULL_VER);
#endif
}

std::string Build()
{
#ifdef UHE_DEBUG
    std::string build = "Debug";
#else
    std::string build = "Release";
#endif
    build += ", " + Compiler();
#if defined(__SANITIZE_ADDRESS__)
    build += ", AddressSanitizer";
#elif defined(__SANITIZE_THREAD__)
    build += ", ThreadSanitizer";
#endif
    return build;
}

std::string ApiVersion(u32 version)
{
    // VK_MAKE_API_VERSION packing, decoded here because nothing above the backend includes Vulkan headers.
    return std::format("{}.{}.{}", (version >> 22) & 0x7F, (version >> 12) & 0x3FF, version & 0xFFF);
}
} // namespace

std::vector<std::string> DescribeSystem(const RHI::DeviceLimits* gpu)
{
    std::string cpu = CpuModel();
    if (cpu.empty())
        cpu = "unknown model";

    std::vector<std::string> lines{
        "OS: " + OperatingSystem(),
        std::format("CPU: {}, {} logical cores", cpu, std::thread::hardware_concurrency()),
        std::format("Memory: {:.1f} GiB", static_cast<double>(MemoryBytes()) / (1024.0 * 1024.0 * 1024.0)),
        "Build: " + Build(),
    };
    if (gpu != nullptr)
    {
        lines.push_back(
            std::format("GPU: {} (vendor 0x{:04x}, device 0x{:04x})", gpu->DeviceName, gpu->VendorID, gpu->DeviceID));
        lines.push_back("Vulkan: " + ApiVersion(gpu->ApiVersion));
        std::string driver;
        for (const std::string* part : {&gpu->DriverName, &gpu->DriverInfo})
            if (!part->empty())
                driver += *part + ", ";
        lines.push_back(std::format("Driver: {}version {}", driver, gpu->DriverVersion));
    }
    return lines;
}

void ReportSystem(const RHI::DeviceLimits* gpu)
{
    const std::vector<std::string> lines = DescribeSystem(gpu);
    for (const std::string& line : lines)
        UHE_CORE_INFO("[SYSTEM] {}", line);
    CrashHandler::SetSystemReport(lines);
}
} // namespace UHE
