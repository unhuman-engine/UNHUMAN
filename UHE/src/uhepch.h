#pragma once

#define VK_NO_PROTOTYPES
#define ENTT_STANDARD_CPP 1
#ifndef GLM_FORCE_DEPTH_ZERO_TO_ONE
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#endif

#include <UHE/Core/Log.h>
#include <UHE/Debug/TracySetup.h>
#include <algorithm>
#include <array>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef UHE_PLATFORM_WINDOWS
    // Its min and max macros break std::min, std::max and every vendored
    // header that calls them (basisu, for one).
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <Windows.h>
#endif // UHE_PLATFORM_WINDOWS
