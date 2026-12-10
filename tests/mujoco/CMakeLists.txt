# MuJoCo backend harness (UHE_MUJOCO): loading MJCF and URDF, the Z-up to
# Y-up conversion, actuators, and that equal inputs give an equal state.
# Pure CPU, like every unit harness: MuJoCo needs no GPU to simulate.

add_executable(mujoco_test main.cpp)
target_link_libraries(mujoco_test PRIVATE uhe_mujoco)

if(MSVC)
    target_compile_options(mujoco_test PRIVATE /utf-8)
endif()

add_test(NAME mujoco COMMAND mujoco_test)
set_tests_properties(mujoco PROPERTIES LABELS "unit")
