# UHE Shared Library
project(UHE)



file(GLOB_RECURSE UHE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/stb_image/*.cpp"
)

list(FILTER UHE_SOURCES EXCLUDE REGEX "src/UHE/Renderer/Shader.cpp")
# The optional MuJoCo backend is a library of its own (uhe_mujoco, below), so
# libUHE and the games it exports never need MuJoCo.
list(FILTER UHE_SOURCES EXCLUDE REGEX "src/UHE/Physics/MuJoCo/.*")

if(WIN32)
    list(FILTER UHE_SOURCES EXCLUDE REGEX "src/Platform/Linux/.*")
elseif(UNIX)
    # Only exclude Windows-specific files (Win32 file dialogs etc.)
    # WindowsWindow.h/cpp is pure GLFW and works on Linux
    list(FILTER UHE_SOURCES EXCLUDE REGEX "WindowPlatformUtils\\.cpp")
endif()

find_package(Vulkan REQUIRED)
if(WIN32)
    set(SLANG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bin/windows/slang")
else()
    set(SLANG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bin/linux/slang")
endif()
find_package(slang REQUIRED CONFIG PATHS "${SLANG_DIR}" NO_DEFAULT_PATH)

file(GLOB_RECURSE GLM_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/glm/glm/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/glm/glm/*.inl"
)

set(ALL_UHE_FILES ${UHE_SOURCES} ${GLM_FILES})


add_library(UHE SHARED ${ALL_UHE_FILES}  )


source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "" FILES ${ALL_UHE_FILES})


target_include_directories(UHE PUBLIC
    "src"
    "vendor/spdlog/include"
    "vendor/GLFW/include"
    "vendor/imgui"
    "vendor/imGuizmo"
    "vendor/glm"
    "vendor/stb_image"
    "vendor/renderdoc"
    "vendor/entt/include"
    "vendor/volk"
    "vendor/VulkanMemoryAllocator/include"
    "vendor/yaml-cpp/include"
    "vendor/tracy/public"
    "vendor/slang/include"
    "vendor/box2d/include"
    "vendor/jolt"
    "vendor/miniaudio"
    "vendor/meshoptimizer/src"
)

target_sources(UHE PRIVATE
    vendor/tracy/public/TracyClient.cpp
)

if(WIN32)
    target_compile_definitions(UHE PUBLIC UHE_PLATFORM_WINDOWS)
    target_compile_definitions(UHE PUBLIC UHE_DYNAMIC_LINK WINDLL)
elseif(UNIX)
    target_compile_definitions(UHE PUBLIC UHE_PLATFORM_LINUX)
endif()

target_compile_definitions(UHE PUBLIC
    GLFW_INCLUDE_NONE
    _CRT_SECURE_NO_WARNINGS
    GLM_FORCE_DEPTH_ZERO_TO_ONE
    $<$<CONFIG:Debug>:UHE_DEBUG>
)

# Tracy's client is compiled in only with UHE_PROFILE, which is what emits its
# zones. Compiled in without it, it still started its threads in every process,
# and its allocator's initial-exec TLS kept libUHE from being loaded with
# dlopen ("cannot allocate memory in static TLS block"), as the Python package does.
target_compile_definitions(UHE PRIVATE UHE_BUILD_DLL ENTT_API_EXPORT)

if(UHE_PROFILE)
    target_compile_definitions(UHE PUBLIC UHE_PROFILE=1 TRACY_ENABLE=1)
    target_compile_definitions(UHE PRIVATE TRACY_EXPORTS=1)
endif()

if(MSVC)
    target_compile_options(UHE PRIVATE /utf-8)
endif()

# Enable precompiled headers for ALL compilers (MSVC, GCC, Clang)
target_precompile_headers(UHE PRIVATE src/uhepch.h)

# Net/Socket.cpp includes <winsock2.h>, which must come before the
# <Windows.h> in uhepch.h: that one pulls in the old winsock.h it conflicts with.
set_source_files_properties(src/UHE/Net/Socket.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

# sol2 is header-only and included by ScriptEngine.cpp alone, so it stays a
# private include rather than something every engine client compiles.
target_include_directories(UHE PRIVATE "vendor/sol2/include")

target_link_libraries(UHE PUBLIC
    glfw Vulkan::Vulkan fastgltf::fastgltf
PRIVATE
    lua
    VulkanMemoryAllocator volk ImGui ImGuizmo
    yaml-cpp
    TracyClient
    slang::slang
    box2d
    Jolt
    msdf-atlas-gen
    meshoptimizer
    basisu_transcoder
)

if(UNIX)
    target_link_libraries(UHE PRIVATE dl X11)
endif()

if(WIN32)
    target_link_libraries(UHE PRIVATE ws2_32)
endif()

# The crash handler's backtrace symbols and minidumps.
if(WIN32)
    target_link_libraries(UHE PRIVATE dbghelp)
endif()

if(WIN32)
    set(SLANG_BIN_DIR "${SLANG_DIR}/bin")
else()
    set(SLANG_BIN_DIR "${SLANG_DIR}/lib")
endif()

# Slang's shared libraries next to the binaries. One target owns the copy and
# everything that loads Slang at run time depends on it: the engine, and
# uhe_shaderc, which RUNS during the build (uhe_shaders). As a POST_BUILD step of
# UHE alone, a fresh parallel build could start uhe_shaderc before the copy
# existed ("cannot open libslang-compiler.so"); two copies into one directory
# would race each other instead.
# The destination is spelled out rather than $<TARGET_FILE_DIR:UHE>, which
# would make this target depend on UHE and close a cycle. It is the binary
# directory the top-level CMakeLists.txt assigns, per config when there are
# several (Visual Studio).
get_property(UHE_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(UHE_MULTI_CONFIG)
    set(UHE_SLANG_RUNTIME_DEST
        "${CMAKE_SOURCE_DIR}/bin/$<CONFIG>-${SYS_NAME}-${ARCH}${UHE_SANITIZER_TAG}")
else()
    set(UHE_SLANG_RUNTIME_DEST "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
endif()
add_custom_target(uhe_slang_runtime
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${SLANG_BIN_DIR}" "${UHE_SLANG_RUNTIME_DEST}"
    COMMENT "Copying the Slang runtime next to the binaries"
    VERBATIM
)
add_dependencies(UHE uhe_slang_runtime)
set_target_properties(UHE PROPERTIES DEBUG_POSTFIX d)

# MuJoCo (https://github.com/google-deepmind/mujoco) - Apache 2.0, prebuilt by
# script/Setup.py --mujoco. Linked only by what simulates robots with it; its
# headers stay private to uhe_mujoco because its include folder also carries
# an imgui.h that must not shadow the engine's.
if(UHE_MUJOCO)
    if(WIN32)
        set(MUJOCO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bin/windows/mujoco")
        set(MUJOCO_RUNTIME "${MUJOCO_DIR}/bin/mujoco.dll")
    else()
        set(MUJOCO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bin/linux/mujoco")
        # The file named by the library's SONAME, which is what the loader looks for.
        set(MUJOCO_RUNTIME "${MUJOCO_DIR}/lib/libmujoco.so.4.1.0")
    endif()
    if(NOT EXISTS "${MUJOCO_DIR}/include/mujoco/mujoco.h" OR NOT EXISTS "${MUJOCO_RUNTIME}")
        message(FATAL_ERROR "UHE_MUJOCO is ON but MuJoCo 4.1.0 is not in ${MUJOCO_DIR}: "
                            "run `python script/Setup.py --mujoco` (delete the folder first to update it).")
    endif()

    add_library(mujoco::mujoco SHARED IMPORTED)
    set_target_properties(mujoco::mujoco PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${MUJOCO_DIR}/include"
        IMPORTED_LOCATION "${MUJOCO_RUNTIME}")
    if(WIN32)
        set_target_properties(mujoco::mujoco PROPERTIES IMPORTED_IMPLIB "${MUJOCO_DIR}/lib/mujoco.lib")
    endif()

    # Next to the binaries, as the Slang runtime is: executables find their
    # shared libraries through $ORIGIN, not through the vendor folder.
    add_custom_target(uhe_mujoco_runtime
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${MUJOCO_RUNTIME}" "${UHE_SLANG_RUNTIME_DEST}"
        COMMENT "Copying the MuJoCo runtime next to the binaries"
        VERBATIM
    )

    add_library(uhe_mujoco STATIC
        src/UHE/Physics/MuJoCo/MuJoCoWorld.cpp
        src/UHE/Physics/MuJoCo/MuJoCoWorld.h
    )
    target_include_directories(uhe_mujoco PUBLIC src vendor/glm)
    target_compile_definitions(uhe_mujoco PUBLIC GLM_FORCE_DEPTH_ZERO_TO_ONE)
    if(WIN32)
        target_compile_definitions(uhe_mujoco PUBLIC UHE_PLATFORM_WINDOWS)
    else()
        target_compile_definitions(uhe_mujoco PUBLIC UHE_PLATFORM_LINUX)
    endif()
    if(MSVC)
        target_compile_options(uhe_mujoco PRIVATE /utf-8)
    endif()
    target_link_libraries(uhe_mujoco PRIVATE mujoco::mujoco)
    add_dependencies(uhe_mujoco uhe_mujoco_runtime)
endif()
