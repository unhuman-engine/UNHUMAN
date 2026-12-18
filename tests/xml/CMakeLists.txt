# XML reader harness. Pure CPU: the reader and nothing else.
add_executable(xml_test
    main.cpp
    ${CMAKE_SOURCE_DIR}/UHE/src/UHE/Core/Xml.cpp
)

# uhepch.h pulls Log.h (spdlog, glm) and the Tracy header.
target_include_directories(xml_test PRIVATE
    ${CMAKE_SOURCE_DIR}/UHE/src
    ${CMAKE_SOURCE_DIR}/UHE/vendor/spdlog/include
    ${CMAKE_SOURCE_DIR}/UHE/vendor/glm
    ${CMAKE_SOURCE_DIR}/UHE/vendor/tracy/public
)

if(WIN32)
    target_compile_definitions(xml_test PRIVATE UHE_PLATFORM_WINDOWS)
elseif(UNIX)
    target_compile_definitions(xml_test PRIVATE UHE_PLATFORM_LINUX)
endif()

if(MSVC)
    target_compile_options(xml_test PRIVATE /utf-8)
endif()

add_test(NAME xml COMMAND xml_test)
set_tests_properties(xml PROPERTIES LABELS "unit")
