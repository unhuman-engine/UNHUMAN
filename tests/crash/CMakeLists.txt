# Crash harness. crash_probe compiles the real crash handler, log and system
# report and crashes on request; crash_test runs it as a child process and
# reads what it left behind.
set(CRASH_SRC_DIR ${CMAKE_SOURCE_DIR}/UHE/src/UHE)

add_executable(crash_probe
    probe.cpp
    ${CRASH_SRC_DIR}/Core/CrashHandler.cpp
    ${CRASH_SRC_DIR}/Core/Log.cpp
    ${CRASH_SRC_DIR}/Core/SystemInfo.cpp
)

target_include_directories(crash_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/UHE/src
    ${CMAKE_SOURCE_DIR}/UHE/vendor/spdlog/include
    ${CMAKE_SOURCE_DIR}/UHE/vendor/glm
    ${CMAKE_SOURCE_DIR}/UHE/vendor/tracy/public
)

# Export the probe's symbols so backtrace_symbols can name its functions.
set_target_properties(crash_probe PROPERTIES ENABLE_EXPORTS ON)
# Unoptimised, so the functions the test looks for in the backtrace are not
# inlined, tail-called or split into .cold parts in a Release build.
if(MSVC)
    set_source_files_properties(probe.cpp PROPERTIES COMPILE_OPTIONS "/Od")
    # The backtrace names frames from the PDB, which Release does not write by default.
    target_compile_options(crash_probe PRIVATE /Zi)
    target_link_options(crash_probe PRIVATE /DEBUG)
else()
    set_source_files_properties(probe.cpp PROPERTIES COMPILE_OPTIONS "-O0")
endif()

if(WIN32)
    target_compile_definitions(crash_probe PRIVATE UHE_PLATFORM_WINDOWS)
    target_link_libraries(crash_probe PRIVATE dbghelp)
elseif(UNIX)
    target_compile_definitions(crash_probe PRIVATE UHE_PLATFORM_LINUX)
endif()
target_compile_definitions(crash_probe PRIVATE $<$<CONFIG:Debug>:UHE_DEBUG>)

find_package(Threads REQUIRED)
target_link_libraries(crash_probe PRIVATE Threads::Threads)

add_executable(crash_test main.cpp)
target_compile_definitions(crash_test PRIVATE UHE_CRASH_PROBE="$<TARGET_FILE:crash_probe>")
add_dependencies(crash_test crash_probe)

if(MSVC)
    target_compile_options(crash_probe PRIVATE /utf-8)
    target_compile_options(crash_test PRIVATE /utf-8)
endif()

add_test(NAME crash COMMAND crash_test)
set_tests_properties(crash PROPERTIES LABELS "unit")
