#pragma once
#include <string>
#include <vector>
#include "UHE/Core/Core.h"

namespace UHE
{
namespace RHI
{
struct DeviceLimits;
}

/// @brief What a report from an unknown machine needs, one "Key: value" line each: the OS, CPU, memory and engine
/// build, then the GPU, its Vulkan version and driver when \p gpu is given (a headless process has none).
UHE_API std::vector<std::string> DescribeSystem(const RHI::DeviceLimits* gpu);

/// @brief Logs DescribeSystem as [SYSTEM] lines and makes it the system section of a crash report. Once per process,
/// when the device (if any) exists.
UHE_API void ReportSystem(const RHI::DeviceLimits* gpu);
} // namespace UHE
