# WebSocket transport harness. Pure CPU: the Net units and nothing else; the
# loopback part opens sockets on 127.0.0.1 with ports the system picks, so
# parallel runs do not collide.
set(NET_SRC_DIR ${CMAKE_SOURCE_DIR}/UHE/src/UHE/Net)

add_executable(net_test
    main.cpp
    ${NET_SRC_DIR}/Encoding.cpp
    ${NET_SRC_DIR}/WebSocketProtocol.cpp
    ${NET_SRC_DIR}/Socket.cpp
    ${NET_SRC_DIR}/WebSocket.cpp
)

# uhepch.h pulls Log.h (spdlog, glm) and the Tracy header.
target_include_directories(net_test PRIVATE
    ${CMAKE_SOURCE_DIR}/UHE/src
    ${CMAKE_SOURCE_DIR}/UHE/vendor/spdlog/include
    ${CMAKE_SOURCE_DIR}/UHE/vendor/glm
    ${CMAKE_SOURCE_DIR}/UHE/vendor/tracy/public
)

if(WIN32)
    target_compile_definitions(net_test PRIVATE UHE_PLATFORM_WINDOWS)
    target_link_libraries(net_test PRIVATE ws2_32)
elseif(UNIX)
    target_compile_definitions(net_test PRIVATE UHE_PLATFORM_LINUX)
endif()
target_compile_definitions(net_test PRIVATE $<$<CONFIG:Debug>:UHE_DEBUG>)

if(MSVC)
    target_compile_options(net_test PRIVATE /utf-8)
endif()

add_test(NAME net COMMAND net_test)
set_tests_properties(net PROPERTIES LABELS "unit" TIMEOUT 60)
