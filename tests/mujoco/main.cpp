// MuJoCo backend harness: the real uhe_mujoco library against the real
// MuJoCo, no stubs. Checks what a robot simulation built on it relies on:
// models load from MJCF and URDF (and fail with a message), poses arrive in
// the engine's Y-up space, actuators move joints, and the same inputs give
// the same state bit for bit.
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include "UHE/Physics/MuJoCo/MuJoCoWorld.h"

using UHE::Physics::MuJoCoWorld;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            std::cout << "  ok  - " << msg << '\n';                                                                    \
        else                                                                                                           \
        {                                                                                                              \
            std::cout << "  FAIL - " << msg << '\n';                                                                   \
            ++g_failures;                                                                                              \
        }                                                                                                              \
    } while (0)

static bool Near(const glm::vec3& a, const glm::vec3& b, float tolerance)
{
    return glm::length(a - b) <= tolerance;
}

// A ball that falls freely, a turned static body, and an arm on a vertical
// hinge (so gravity does not swing it) with a torque motor.
static const char* kScene = R"(
<mujoco>
  <option timestep="0.002" gravity="0 0 -9.81"/>
  <worldbody>
    <body name="ball" pos="1 2 10">
      <freejoint/>
      <geom type="sphere" size="0.1" mass="1"/>
    </body>
    <body name="turned" pos="0 -3 0" euler="0 0 90">
      <geom type="box" size="0.1 0.1 0.1"/>
    </body>
    <body name="arm" pos="5 0 1">
      <joint name="shoulder" type="hinge" axis="0 0 1"/>
      <geom type="capsule" fromto="0 0 0 0.5 0 0" size="0.05" mass="1"/>
    </body>
  </worldbody>
  <actuator>
    <motor name="drive" joint="shoulder" gear="1"/>
  </actuator>
</mujoco>
)";

static std::unique_ptr<MuJoCoWorld> LoadScene()
{
    std::string error;
    auto world = MuJoCoWorld::LoadString(kScene, error);
    if (!world)
        std::cout << "  (load failed: " << error << ")\n";
    return world;
}

static void TestLoadErrors()
{
    std::cout << "[load errors]\n";
    std::string error;
    CHECK(!MuJoCoWorld::LoadString("<mujoco><worldbody><body></mujoco>", error) && !error.empty(),
          "a broken document fails with a message");
    error.clear();
    CHECK(!MuJoCoWorld::LoadFile("/no/such/robot.xml", error) && !error.empty(), "a missing file fails with a message");
}

static void TestAxes()
{
    std::cout << "[Z-up to Y-up]\n";
    const double up[3] = {0.0, 0.0, 1.0};
    const double left[3] = {0.0, 1.0, 0.0};
    CHECK(MuJoCoWorld::ToEngine(up) == glm::vec3(0.0f, 1.0f, 0.0f), "MuJoCo's up is the engine's +Y");
    CHECK(MuJoCoWorld::ToEngine(left) == glm::vec3(0.0f, 0.0f, -1.0f), "MuJoCo's +Y is the engine's -Z");

    auto world = LoadScene();
    if (!world)
    {
        ++g_failures;
        return;
    }
    const MuJoCoWorld::Pose turned = world->GetBodyPose(world->FindBody("turned"));
    CHECK(Near(turned.Position, {0.0f, 0.0f, 3.0f}, 1e-6f), "a body's position arrives in engine space");
    // 90 degrees about MuJoCo's up is 90 degrees about the engine's: +X turns to MuJoCo's +Y.
    CHECK(Near(turned.Rotation * glm::vec3(1.0f, 0.0f, 0.0f), {0.0f, 0.0f, -1.0f}, 1e-6f),
          "a body's rotation arrives in engine space");
    CHECK(world->GetBodyPose(-1).Position == glm::vec3(0.0f) && world->GetBodyPose(1000).Position == glm::vec3(0.0f),
          "an index out of range answers the identity pose");
}

static void TestFreeFall()
{
    std::cout << "[free fall]\n";
    auto world = LoadScene();
    if (!world)
    {
        ++g_failures;
        return;
    }
    const int ball = world->FindBody("ball");
    CHECK(ball > 0 && world->FindBody("no such body") == -1, "bodies are found by name");
    const glm::vec3 start = world->GetBodyPose(ball).Position;
    CHECK(Near(start, {1.0f, 10.0f, -2.0f}, 1e-6f), "the pose is valid before the first step");

    world->Step(500);
    const double t = world->GetTime();
    CHECK(std::abs(t - 1.0) < 1e-9, "500 steps of 2 ms are one simulated second");
    const glm::vec3 end = world->GetBodyPose(ball).Position;
    const float expectedDrop = static_cast<float>(0.5 * 9.81 * t * t);
    // Semi-implicit Euler overshoots 0.5 g t^2 by about g dt t / 2 (1 cm here).
    CHECK(std::abs((start.y - end.y) - expectedDrop) < 0.02f, "it fell 0.5 g t^2 along the engine's -Y");
    CHECK(Near({end.x, 0.0f, end.z}, {start.x, 0.0f, start.z}, 1e-6f), "and nowhere else");

    // The pose matches the joint positions after a step, not the state before it.
    const auto qpos = world->GetJointPositions();
    const double mujocoPosition[3] = {qpos[0], qpos[1], qpos[2]};
    CHECK(Near(end, MuJoCoWorld::ToEngine(mujocoPosition), 1e-6f), "the body pose is the current one");

    world->Reset();
    CHECK(world->GetTime() == 0.0 && Near(world->GetBodyPose(ball).Position, start, 1e-6f),
          "Reset returns to the start");
}

static void TestActuator()
{
    std::cout << "[actuator]\n";
    auto world = LoadScene();
    if (!world)
    {
        ++g_failures;
        return;
    }
    const int drive = world->FindActuator("drive");
    const int shoulder = world->GetJointVelocityIndex(world->FindJoint("shoulder"));
    CHECK(drive == 0 && world->GetControls().size() == 1, "the motor is control 0");
    CHECK(shoulder >= 0 && world->GetJointVelocityIndex(-1) == -1, "the hinge has a velocity entry");
    if (drive < 0 || shoulder < 0)
        return;

    world->GetControls()[static_cast<size_t>(drive)] = 1.0;
    world->Step(100);
    const double forward = world->GetJointVelocities()[static_cast<size_t>(shoulder)];
    world->Reset();
    world->GetControls()[static_cast<size_t>(drive)] = -1.0;
    world->Step(100);
    const double backward = world->GetJointVelocities()[static_cast<size_t>(shoulder)];
    CHECK(forward > 0.1 && backward < -0.1, "a positive torque turns the hinge forward, a negative one back");
}

/// The same controls from the same start: the state every RL run is replayed from.
static u64 RunEpisode(MuJoCoWorld& world, double phase)
{
    for (int i = 0; i < 300; ++i)
    {
        world.GetControls()[0] = std::sin(phase + 0.05 * i);
        world.Step();
    }
    return world.GetStateHash();
}

static void TestDeterminism()
{
    std::cout << "[determinism]\n";
    auto a = LoadScene();
    auto b = LoadScene();
    if (!a || !b)
    {
        ++g_failures;
        return;
    }
    CHECK(a->GetStateHash() == b->GetStateHash(), "two loads start in the same state");
    const u64 first = RunEpisode(*a, 0.0);
    CHECK(first == RunEpisode(*b, 0.0), "two worlds given the same controls end bit for bit equal");
    a->Reset();
    CHECK(first == RunEpisode(*a, 0.0), "a reset world replays the episode bit for bit");
    a->Reset();
    CHECK(first != RunEpisode(*a, 1.0), "other controls give another state");
}

static void TestUrdf()
{
    std::cout << "[URDF]\n";
    const char* robot = R"(
<robot name="two_link">
  <link name="base">
    <inertial><mass value="1"/><inertia ixx="0.01" iyy="0.01" izz="0.01" ixy="0" ixz="0" iyz="0"/></inertial>
  </link>
  <link name="tip">
    <inertial><mass value="0.5"/><inertia ixx="0.01" iyy="0.01" izz="0.01" ixy="0" ixz="0" iyz="0"/></inertial>
  </link>
  <joint name="elbow" type="revolute">
    <parent link="base"/><child link="tip"/>
    <origin xyz="0 0 0.5"/><axis xyz="0 1 0"/>
    <limit lower="-1" upper="1" effort="10" velocity="1"/>
  </joint>
</robot>
)";
    // From a file, as a robot package ships it.
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "uhe_mujoco_test_robot.urdf";
    {
        std::ofstream file(path);
        file << robot;
    }
    std::string error;
    auto world = MuJoCoWorld::LoadFile(path, error);
    std::filesystem::remove(path);
    CHECK(world != nullptr, "a URDF file loads" + (error.empty() ? "" : ": " + error));
    if (!world)
        return;
    const int tip = world->FindBody("tip");
    CHECK(tip > 0 && world->FindJoint("elbow") >= 0, "its links are bodies and its joint a joint");
    CHECK(Near(world->GetBodyPose(tip).Position, {0.0f, 0.5f, 0.0f}, 1e-6f), "the joint origin's Z is the engine's Y");
}

int main()
{
    TestLoadErrors();
    TestAxes();
    TestFreeFall();
    TestActuator();
    TestDeterminism();
    TestUrdf();

    if (g_failures == 0)
    {
        std::cout << "\nALL MUJOCO TESTS PASSED\n";
        return 0;
    }
    std::cout << "\n" << g_failures << " MUJOCO TEST(S) FAILED\n";
    return 1;
}
