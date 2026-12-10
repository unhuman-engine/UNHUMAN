# UHE_SERVER: plays a project's scene headless (no window, GPU or audio).
# The behaviour is UHE/src/UHE/Sim/SimSession; this is only its command line.

add_executable(UHE_SERVER src/ServerMain.cpp)

target_include_directories(UHE_SERVER PRIVATE
    "${CMAKE_SOURCE_DIR}/UHE/src"
    "${CMAKE_SOURCE_DIR}/UHE/vendor"
    "${CMAKE_SOURCE_DIR}/UHE/vendor/glm"
    "${CMAKE_SOURCE_DIR}/UHE/vendor/entt/include"
    "${CMAKE_SOURCE_DIR}/UHE/vendor/spdlog/include"
)

target_link_libraries(UHE_SERVER PRIVATE UHE)

if(WIN32)
    target_compile_definitions(UHE_SERVER PRIVATE UHE_PLATFORM_WINDOWS UHE_DYNAMIC_LINK ENTT_API_IMPORT)
elseif(UNIX)
    target_compile_definitions(UHE_SERVER PRIVATE UHE_PLATFORM_LINUX ENTT_API_IMPORT)
endif()

if(UHE_PROFILE)
    target_compile_definitions(UHE_SERVER PRIVATE TRACY_ENABLE=1 TRACY_IMPORTS=1)
endif()

if(MSVC)
    target_compile_options(UHE_SERVER PRIVATE /utf-8)
endif()
