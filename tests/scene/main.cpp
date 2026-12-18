// Scene-lifetime validation harness (issue #17 follow-up).
//
// Compiles the REAL Scene.cpp, SceneCamera.cpp, UUID.cpp, VfsSystem.cpp and
// PhysicsSystem3D.cpp plus the real box2d and Jolt libraries, and stubs only
// the GPU-facing renderer/font/texture layer (stubs.cpp). No GPU required;
// under the ASan preset this is the regression net for the entt lifetime
// crashes: script instances, parent/child links, deferred mutations, and the
// play-mode scene copy.
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/Shape/Shape.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include "UHE/AssetsManager/PrimitiveGltf.h"
#include "UHE/AssetsManager/VfsSystem.h"
#include "UHE/Core/SimulationClock.h"
#include "UHE/Math/Math.h"
#include "UHE/Physics/Joints3D.h"
#include "UHE/Physics/PhysicsSystem3D.h"
#include "UHE/Physics/UrdfImport.h"
#include "UHE/Physics/ZUp.h"
#include "UHE/Renderer/EditorCamera.h"
#include "UHE/Scene/Components.h"
#include "UHE/Scene/Entity.h"
#include "UHE/Scene/Scene.h"
#include "UHE/Scene/ScriptableEntity.h"
#include "UHE/Scene/Terrain.h"

using namespace UHE;

namespace UHE
{
extern bool g_StubHasDevice; // tests/scene/stubs.cpp
}

static int g_failures = 0;

#define CHECK(cond, msg)                                                                           \
    do                                                                                             \
    {                                                                                              \
        if (cond)                                                                                  \
            std::cout << "  ok  - " << msg << '\n';                                                \
        else                                                                                       \
        {                                                                                          \
            std::cout << "  FAIL - " << msg << '\n';                                               \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

// ---- script lifecycle counters ----
static int s_LiveInstances = 0;
static int s_OnCreateCalls = 0;
static int s_OnDestroyCalls = 0;
static int s_OnUpdateCalls = 0;

class TestScript : public ScriptableEntity
{
    void OnCreate() override { ++s_OnCreateCalls; ++s_LiveInstances; }
    void OnDestroy() override { --s_LiveInstances; ++s_OnDestroyCalls; }
    void OnUpdate(Timestep) override { ++s_OnUpdateCalls; }
};

static void ResetCounters()
{
    s_LiveInstances = s_OnCreateCalls = s_OnDestroyCalls = s_OnUpdateCalls = 0;
}

// Shared headless EditorCamera used to drive OnUpdateEditor frames.
static EditorCamera& cam()
{
    static EditorCamera c(45.0f, 1.766f, 0.1f, 1000.0f);
    return c;
}

// --- 1. entity creation + UUID index ---
static void TestCreationAndIndex()
{
    std::cout << "[creation + uuid index]\n";
    auto scene = CreateRef<Scene>();

    Entity a = scene->CreateEntity("A");
    Entity b = scene->CreateEntity("B");
    CHECK(a && b, "entities created valid");
    CHECK(a != b, "entity handles distinct");
    CHECK(a.GetUUID() != 0 && a.GetUUID() != b.GetUUID(), "UUIDs unique and nonzero");
    CHECK(scene->GetEntityWithUUID(a.GetUUID()) == a, "UUID index resolves A");
    CHECK(scene->GetEntityWithUUID(b.GetUUID()) == b, "UUID index resolves B");
    CHECK(!scene->GetEntityWithUUID(0xDEADBEEF), "unknown UUID yields empty entity");

    CHECK(scene->GetRootEntities().size() == 2, "both entities are roots");
}

// --- 2. deferred child creation + reparent + world transforms ---
static void TestHierarchy()
{
    std::cout << "[hierarchy]\n";
    auto scene = CreateRef<Scene>();
    EditorCamera cam;

    Entity parent = scene->CreateEntity("Parent");
    parent.GetComponent<TransformComponent>().Translation = {10.0f, 0.0f, 0.0f};

    // Deferred path (used by the editor UI): attach happens on next update.
    Entity child = scene->CreateChildEntity(parent, "Child");
    scene->OnUpdateEditor(Timestep(0.016f), cam); // flush pending mutations

    CHECK(scene->GetParentEntity(child) == parent, "deferred CreateChildEntity attached");
    CHECK(parent.GetUUID() == child.GetComponent<RelationshipComponent>().Parent, "parent UUID stored on child");
    CHECK(scene->GetRootEntities().size() == 1, "child not listed as root");

    // Child world transform must include the parent's.
    glm::mat4 childWorld = scene->GetWorldSpaceTransformMatrix(child);
    glm::vec3 translation, rotation, scale;
    Math::DecomposeTransform(childWorld, translation, rotation, scale);
    CHECK(translation.x > 9.999f && translation.x < 10.001f, "child world inherits parent translation");

    // Reparent to a new parent, world position must be preserved.
    Entity parent2 = scene->CreateEntity("Parent2");
    parent2.GetComponent<TransformComponent>().Translation = {0.0f, 5.0f, 0.0f};
    scene->ReparentEntity(child, parent2);
    scene->OnUpdateEditor(Timestep(0.016f), cam);

    childWorld = scene->GetWorldSpaceTransformMatrix(child);
    Math::DecomposeTransform(childWorld, translation, rotation, scale);
    CHECK(translation.x > 9.999f && translation.x < 10.001f, "reparent keeps world X");
    CHECK(translation.y > -0.001f && translation.y < 0.001f, "reparent keeps world Y (unchanged)");

    // Cycle rejection: parenting Parent2 under its own child must be refused.
    scene->ReparentEntity(parent2, child);
    CHECK(scene->GetParentEntity(parent2) == Entity{}, "cycle reparent rejected");

    // CollapseEntity detaches ONLY the entity; children stay attached to it.
    Entity grandchild = scene->CreateChildEntity(child, "Grandchild");
    scene->OnUpdateEditor(Timestep(0.016f), cam);
    scene->CollapseEntity(child);
    scene->OnUpdateEditor(Timestep(0.016f), cam);

    CHECK(scene->GetParentEntity(child) == Entity{}, "collapsed entity is a root");
    CHECK(scene->GetParentEntity(grandchild) == child, "collapse keeps children attached");
    scene->OnUpdateEditor(Timestep(0.016f), cam);
    glm::mat4 gcWorld = scene->GetWorldSpaceTransformMatrix(grandchild);
    Math::DecomposeTransform(gcWorld, translation, rotation, scale);
    CHECK(translation.x > 9.999f && translation.x < 10.001f, "subtree moved with collapsed entity");
}

// --- 3. recursive destroy + selection safety ---
static void TestRecursiveDestroy()
{
    std::cout << "[recursive destroy]\n";
    auto scene = CreateRef<Scene>();

    Entity root = scene->CreateEntity("Root");
    Entity mid = scene->CreateChildEntity(root, "Mid");
    Entity leaf = scene->CreateChildEntity(mid, "Leaf");
    scene->OnUpdateEditor(Timestep(0.016f), cam());

    u64 leafID = leaf.GetUUID();
    scene->DestroyEntity(root);

    CHECK(!scene->GetEntityWithUUID(leafID), "destroy removed the whole subtree from the UUID index");
    CHECK(scene->GetRootEntities().empty(), "no roots left after subtree destroy");
}

// --- 4. script instance lifetime (the entt crash class) ---
static void TestScriptLifetime()
{
    std::cout << "[script lifetime]\n";
    ResetCounters();
    {
        auto scene = CreateRef<Scene>();
        Entity e = scene->CreateEntity("Scripted");
        e.AddComponent<NativeScriptComponent>().Bind<TestScript>();

        scene->OnUpdateEditor(Timestep(0.016f), cam());
        CHECK(s_OnCreateCalls == 1, "OnCreate ran once on first update");
        CHECK(s_LiveInstances == 1, "instance alive after instantiate");

        scene->OnUpdateEditor(Timestep(0.016f), cam());
        CHECK(s_OnCreateCalls == 1, "instance not re-instantiated");
        CHECK(s_OnUpdateCalls == 2, "OnUpdate ran each frame");

        // Deleting the entity must destroy the instance (ASan verifies the
        // delete; the counter verifies OnDestroy ran while components lived).
        scene->DestroyEntity(e);
        CHECK(s_OnDestroyCalls == 1, "OnDestroy ran before handle died");
        CHECK(s_LiveInstances == 0, "no leaked instances after DestroyEntity");
    }
    {
        // Scene destruction with a live instance must also release it.
        ResetCounters();
        auto scene = CreateRef<Scene>();
        Entity e = scene->CreateEntity("Scripted");
        e.AddComponent<NativeScriptComponent>().Bind<TestScript>();
        scene->OnUpdateEditor(Timestep(0.016f), cam());
        CHECK(s_LiveInstances == 1, "instance alive before scene teardown");
    }
    CHECK(s_LiveInstances == 0, "~Scene destroyed remaining instances");

    {
        // Play-mode copy: runtime scene owns its own instances and
        // OnRuntimeStop must release them (they were leaked before).
        ResetCounters();
        auto editorScene = CreateRef<Scene>();
        Entity e = editorScene->CreateEntity("Scripted");
        e.AddComponent<NativeScriptComponent>().Bind<TestScript>();

        Ref<Scene> runtimeScene = Scene::Copy(editorScene);
        runtimeScene->OnRuntimeStart();
        runtimeScene->OnUpdateRuntime(Timestep(0.016f));
        CHECK(s_OnCreateCalls == 1, "runtime copy instantiated its own script");
        CHECK(s_LiveInstances == 1, "runtime instance alive during play");

        runtimeScene->OnRuntimeStop();
        CHECK(s_LiveInstances == 0, "OnRuntimeStop released runtime instances");
        CHECK(s_OnDestroyCalls == 1, "OnDestroy ran on runtime stop");
    }
    ResetCounters();
}

// --- 5. real 2D physics runtime (box2d world create/step/destroy) ---
static void TestRuntimePhysics()
{
    std::cout << "[runtime physics]\n";
    auto scene = CreateRef<Scene>();

    Entity body = scene->CreateEntity("FallingBox");
    auto& rb2d = body.AddComponent<RigidBody2DComponent>();
    rb2d.Type = RigidBody2DComponent::BodyType::Dynamic;
    body.AddComponent<BoxColliderComponent>();

    Entity floor = scene->CreateEntity("Floor");
    floor.GetComponent<TransformComponent>().Translation = {0.0f, -10.0f, 0.0f};
    floor.AddComponent<RigidBody2DComponent>(); // static by default
    floor.AddComponent<BoxColliderComponent>();

    scene->OnRuntimeStart();
    float yBefore = body.GetComponent<TransformComponent>().Translation.y;
    for (int i = 0; i < 30; i++)
        scene->OnUpdateRuntime(Timestep(1.0f / 60.0f));
    float yAfter = body.GetComponent<TransformComponent>().Translation.y;

    CHECK(yAfter < yBefore - 0.5f, "dynamic body fell under gravity (box2d world alive)");
    CHECK(!scene->GetRootEntities().empty(), "hierarchy intact across runtime frames");

    scene->OnRuntimeStop();
    // ASan: world destroyed, no leaks from body/shape user data.
}

// --- 6. relationship sanitization on deserialize-shaped data ---
static void TestStaleRelationships()
{
    std::cout << "[stale relationship repair]\n";
    auto scene = CreateRef<Scene>();
    Entity a = scene->CreateEntity("A");
    Entity b = scene->CreateEntity("B");

    // Corrupt state: A lists itself and B twice, B points at a dead parent.
    auto& relA = a.GetComponent<RelationshipComponent>();
    relA.Children.push_back(a.GetUUID());
    relA.Children.push_back(b.GetUUID());
    relA.Children.push_back(b.GetUUID());
    b.GetComponent<RelationshipComponent>().Parent = 0x1234567890ABCDEF;

    // The panel's root list must not duplicate or ghost anything.
    size_t roots = scene->GetRootEntities().size();
    CHECK(roots == 2, "root list dedupes stale child entries");

    scene->CollapseEntity(a); // self-parent repair path
    CHECK(scene->GetRootEntities().size() == 2, "self-parent repaired to root");
}

// --- 7. issue #49: the fixed-step clock ---
static void TestSimulationClock()
{
    std::cout << "[simulation clock]\n";
    SimulationClock clock; // 120 Hz, at most 30 ticks per advance
    CHECK(clock.GetFixedStepNanoseconds() == 8'333'333, "120 Hz is 8333333 ns per tick");
    CHECK(clock.Advance(1.0 / 60.0) == 2, "a 60 FPS frame runs two ticks");
    CHECK(clock.Advance(1.0 / 240.0) == 0, "half a tick runs none");
    CHECK(clock.Advance(1.0 / 240.0) == 1, "and the remainder carries into the next frame");

    SimulationClock counted;
    u64 ticks = 0;
    for (int i = 0; i < 1000; ++i)
        ticks += counted.Advance(1.0 / 144.0);
    // 1000 frames of llround(1e9 / 144) = 6944444 ns, over 8333333 ns ticks.
    CHECK(ticks == 6'944'444'000ull / 8'333'333ull, "1000 frames at 144 FPS give exactly the integer tick count");

    SimulationClock capped;
    CHECK(capped.Advance(10.0) == SimulationClock::kDefaultMaxTicksPerAdvance, "a 10 s hitch is capped");
    CHECK(capped.Alpha() >= 0.0f && capped.Alpha() < 1.0f, "and keeps less than one tick of backlog");

    SimulationClock paused;
    paused.SetPaused(true);
    CHECK(paused.Advance(1.0) == 0, "a paused clock runs no ticks");
    paused.SetPaused(false);
    CHECK(paused.Advance(1.0 / 240.0) == 0 && paused.Alpha() > 0.49f && paused.Alpha() < 0.51f,
          "and accumulated nothing while paused");

    SimulationClock indexed;
    indexed.OnTickCompleted();
    indexed.OnTickCompleted();
    CHECK(indexed.GetTickIndex() == 2, "the tick index counts completed ticks");
    indexed.Reset();
    CHECK(indexed.GetTickIndex() == 0 && indexed.Alpha() == 0.0f, "Reset returns to tick 0");
}

// A box falling onto a floor in both physics engines.
static Ref<Scene> MakeFallingScene()
{
    auto scene = CreateRef<Scene>();
    Entity box3d = scene->CreateEntity("Box3D");
    box3d.GetComponent<TransformComponent>().Translation = {0.3f, 5.0f, -0.2f};
    box3d.GetComponent<TransformComponent>().Rotation = {0.2f, 0.4f, 0.1f};
    box3d.AddComponent<RigidBody3DComponent>().Type = RigidBody3DComponent::BodyType::Dynamic;
    box3d.AddComponent<BoxCollider3DComponent>();

    Entity floor3d = scene->CreateEntity("Floor3D");
    floor3d.GetComponent<TransformComponent>().Scale = {20.0f, 1.0f, 20.0f};
    floor3d.AddComponent<RigidBody3DComponent>(); // static
    floor3d.AddComponent<BoxCollider3DComponent>();

    Entity box2d = scene->CreateEntity("Box2D");
    box2d.GetComponent<TransformComponent>().Translation = {0.0f, 4.0f, 0.0f};
    box2d.AddComponent<RigidBody2DComponent>().Type = RigidBody2DComponent::BodyType::Dynamic;
    box2d.AddComponent<BoxColliderComponent>();

    Entity floor2d = scene->CreateEntity("Floor2D");
    floor2d.GetComponent<TransformComponent>().Translation = {0.0f, -2.0f, 0.0f};
    floor2d.AddComponent<RigidBody2DComponent>();
    floor2d.AddComponent<BoxColliderComponent>();
    return scene;
}

static TransformComponent PoseOf(Scene& scene, const std::string& name)
{
    auto view = scene.GetRegistry().view<TagComponent, TransformComponent>();
    for (auto entity : view)
        if (view.get<TagComponent>(entity).Tag == name)
            return view.get<TransformComponent>(entity);
    return {};
}

static bool SamePose(const TransformComponent& a, const TransformComponent& b)
{
    return a.Translation == b.Translation && a.Rotation == b.Rotation; // bit-exact
}

// --- 8. issue #49 acceptance: frame rate does not change the simulation ---
static void TestFixedStepDeterminism()
{
    std::cout << "[fixed-step determinism]\n";
    constexpr u64 kTicks = 240; // two simulated seconds

    auto runAt = [&](double fps)
    {
        Ref<Scene> scene = MakeFallingScene();
        scene->OnRuntimeStart();
        while (scene->GetSimulationClock().GetTickIndex() < kTicks)
            scene->OnUpdateRuntimeSimulation(Timestep(static_cast<float>(1.0 / fps)));
        return scene;
    };

    Ref<Scene> slow = runAt(30.0);
    Ref<Scene> fast = runAt(144.0);
    Ref<Scene> stepped = MakeFallingScene();
    stepped->OnRuntimeStart();
    for (u64 i = 0; i < kTicks; ++i)
        stepped->StepSimulation();

    CHECK(slow->GetSimulationClock().GetTickIndex() == kTicks && fast->GetSimulationClock().GetTickIndex() == kTicks,
          "30 FPS and 144 FPS both land on tick 240");
    CHECK(PoseOf(*slow, "Box3D").Translation.y < 4.0f, "the 3D box fell");
    CHECK(PoseOf(*slow, "Box2D").Translation.y < 3.0f, "the 2D box fell");
    CHECK(SamePose(PoseOf(*slow, "Box3D"), PoseOf(*fast, "Box3D")), "3D pose is identical at 30 and 144 FPS");
    CHECK(SamePose(PoseOf(*slow, "Box2D"), PoseOf(*fast, "Box2D")), "2D pose is identical at 30 and 144 FPS");
    CHECK(SamePose(PoseOf(*slow, "Box3D"), PoseOf(*stepped, "Box3D")) &&
              SamePose(PoseOf(*slow, "Box2D"), PoseOf(*stepped, "Box2D")),
          "and identical to 240 manual single steps");

    // Pause: frames keep coming, the simulation does not move.
    const TransformComponent before = PoseOf(*fast, "Box3D");
    fast->GetSimulationClock().SetPaused(true);
    for (int i = 0; i < 30; ++i)
        fast->OnUpdateRuntimeSimulation(Timestep(1.0f / 60.0f));
    CHECK(fast->GetSimulationClock().GetTickIndex() == kTicks && SamePose(before, PoseOf(*fast, "Box3D")),
          "a paused clock freezes the simulation while frames continue");

    slow->OnRuntimeStop();
    fast->OnRuntimeStop();
    stepped->OnRuntimeStop();
}

// --- 3D contact events: one Enter and one Exit per body pair, in a fixed order ---
struct TickEvent
{
    u64 Tick = 0;
    Physics::ContactEvent Event;
};

static Entity AddContactBox(Scene& scene, const std::string& name, const glm::vec3& position,
                            RigidBody3DComponent::BodyType type, const glm::vec3& halfExtent)
{
    Entity e = scene.CreateEntity(name);
    e.GetComponent<TransformComponent>().Translation = position;
    e.AddComponent<RigidBody3DComponent>().Type = type;
    e.AddComponent<BoxCollider3DComponent>().HalfExtent = halfExtent;
    return e;
}

/// Runs \p ticks ticks and returns every contact event, with the tick it came in.
static std::vector<TickEvent> StepRecording(Scene& scene, int ticks)
{
    std::vector<TickEvent> events;
    for (int i = 0; i < ticks; ++i)
    {
        scene.StepSimulation();
        for (const Physics::ContactEvent& event : scene.GetContactEvents())
            events.push_back({scene.GetSimulationClock().GetTickIndex(), event});
    }
    return events;
}

static bool Between(const Physics::ContactEvent& event, Entity a, Entity b)
{
    const auto x = static_cast<u32>(a);
    const auto y = static_cast<u32>(b);
    return (event.EntityA == x && event.EntityB == y) || (event.EntityA == y && event.EntityB == x);
}

static bool IsAwake(Scene& scene, Entity e)
{
    return scene.GetPhysicsSystem3D().GetBodyInterface()->IsActive(
        JPH::BodyID(e.GetComponent<RigidBody3DComponent>().RuntimeBodyID));
}

static void TestContactEvents()
{
    std::cout << "[contact events]\n";
    using Type = Physics::ContactEvent::Type;
    using BodyType = RigidBody3DComponent::BodyType;
    const glm::vec3 floorHalf{10.0f, 0.5f, 10.0f}; // top face at y = 0.5
    const glm::vec3 crateHalf{0.5f};

    {
        // A crate dropped from 2 m above the floor lands at sqrt(2 g h).
        Ref<Scene> scene = CreateRef<Scene>();
        Entity floor = AddContactBox(*scene, "Floor", {0.0f, 0.0f, 0.0f}, BodyType::Static, floorHalf);
        Entity crate = AddContactBox(*scene, "Crate", {0.0f, 3.0f, 0.0f}, BodyType::Dynamic, crateHalf);
        scene->OnRuntimeStart();
        const std::vector<TickEvent> landing = StepRecording(*scene, 360);
        CHECK(landing.size() == 1 && landing[0].Event.Kind == Type::CollisionEnter &&
                  Between(landing[0].Event, crate, floor),
              "a crate dropped on the floor gives one Enter and nothing else while it settles");
        CHECK(!IsAwake(*scene, crate), "the crate fell asleep touching the floor without an Exit");
        if (!landing.empty())
        {
            const Physics::ContactEvent& hit = landing[0].Event;
            const glm::vec3 up = hit.EntityA == static_cast<u32>(crate) ? -hit.Normal : hit.Normal;
            std::cout << "  landing: speed " << hit.Speed << ", point (" << hit.Point.x << ", " << hit.Point.y << ", "
                      << hit.Point.z << "), normal towards the crate (" << up.x << ", " << up.y << ", " << up.z
                      << ")\n";
            CHECK(up.y > 0.999f, "the normal points from the floor to the crate");
            CHECK(std::fabs(hit.Speed - std::sqrt(2.0f * 9.81f * 2.0f)) < 0.3f, "the speed is the impact speed");
            CHECK(std::fabs(hit.Point.y - 0.5f) < 0.05f && std::fabs(hit.Point.x) < 0.05f &&
                      std::fabs(hit.Point.z) < 0.05f,
                  "the point is the centre of the face on the floor");
        }

        scene->GetPhysicsSystem3D().GetBodyInterface()->SetLinearVelocity(
            JPH::BodyID(crate.GetComponent<RigidBody3DComponent>().RuntimeBodyID), JPH::Vec3(0.0f, 8.0f, 0.0f));
        const std::vector<TickEvent> lift = StepRecording(*scene, 30);
        CHECK(lift.size() == 1 && lift[0].Event.Kind == Type::CollisionExit && Between(lift[0].Event, crate, floor),
              "lifting the sleeping crate away gives one Exit");
        scene->OnRuntimeStop();
    }

    {
        // A ball falling through a sensor slab triggers it and is not stopped.
        Ref<Scene> scene = CreateRef<Scene>();
        Entity sensor = AddContactBox(*scene, "Sensor", {0.0f, 2.0f, 0.0f}, BodyType::Static, {2.0f, 0.5f, 2.0f});
        sensor.GetComponent<RigidBody3DComponent>().IsSensor = true;
        Entity ball = scene->CreateEntity("Ball");
        ball.GetComponent<TransformComponent>().Translation = {0.0f, 5.0f, 0.0f};
        ball.AddComponent<RigidBody3DComponent>().Type = BodyType::Dynamic;
        ball.AddComponent<SphereCollider3DComponent>().Radius = 0.25f;
        scene->OnRuntimeStart();
        const std::vector<TickEvent> events = StepRecording(*scene, 240);
        CHECK(events.size() == 2 && events[0].Event.Kind == Type::TriggerEnter &&
                  events[1].Event.Kind == Type::TriggerExit && Between(events[0].Event, ball, sensor) &&
                  Between(events[1].Event, ball, sensor) && events[0].Tick < events[1].Tick,
              "a ball falling through a sensor gives TriggerEnter, then TriggerExit, and no collision");
        CHECK(ball.GetComponent<TransformComponent>().Translation.y < 0.0f, "and falls on through it");
        scene->OnRuntimeStop();
    }

    // Destroying an entity ends its contacts on the next tick, awake or asleep.
    for (const int settleTicks : {60, 360})
    {
        Ref<Scene> scene = CreateRef<Scene>();
        Entity floor = AddContactBox(*scene, "Floor", {0.0f, 0.0f, 0.0f}, BodyType::Static, floorHalf);
        Entity crate = AddContactBox(*scene, "Crate", {0.0f, 1.5f, 0.0f}, BodyType::Dynamic, crateHalf);
        scene->OnRuntimeStart();
        const std::vector<TickEvent> landed = StepRecording(*scene, settleTicks);
        const bool awake = IsAwake(*scene, crate);
        scene->DestroyEntity(crate);
        const std::vector<TickEvent> after = StepRecording(*scene, 1);
        const std::vector<TickEvent> later = StepRecording(*scene, 120);
        const std::string when = awake ? "an awake crate" : "a sleeping crate";
        CHECK(landed.size() == 1 && awake == (settleTicks == 60),
              when + ": the crate landed and is in the state tested");
        CHECK(after.size() == 1 && after[0].Event.Kind == Type::CollisionExit && Between(after[0].Event, crate, floor),
              when + " destroyed on the floor gives one Exit on the next tick");
        CHECK(!scene->GetRegistry().valid(static_cast<entt::entity>(crate)) && floor.IsValid(),
              "which names the destroyed entity and the live floor");
        CHECK(later.empty(), "and no stale pair: nothing after it");
        scene->OnRuntimeStop();
        CHECK(scene->GetContactEvents().empty(), "stopping Play drops the events");
    }

    {
        // A ball lands on a sleeping crate: the crate wakes, and its contact with the floor does not end.
        Ref<Scene> scene = CreateRef<Scene>();
        Entity floor = AddContactBox(*scene, "Floor", {0.0f, 0.0f, 0.0f}, BodyType::Static, floorHalf);
        Entity crate = AddContactBox(*scene, "Crate", {0.0f, 1.0f, 0.0f}, BodyType::Dynamic, crateHalf);
        Entity ball = scene->CreateEntity("Ball");
        ball.GetComponent<TransformComponent>().Translation = {0.1f, 40.0f, 0.0f};
        ball.AddComponent<RigidBody3DComponent>().Type = BodyType::Dynamic;
        ball.AddComponent<SphereCollider3DComponent>().Radius = 0.25f;
        scene->OnRuntimeStart();
        std::vector<TickEvent> events = StepRecording(*scene, 240);
        const bool slept = !IsAwake(*scene, crate);
        const std::vector<TickEvent> hit = StepRecording(*scene, 240);
        events.insert(events.end(), hit.begin(), hit.end());
        const auto count = [&](Type kind, Entity a, Entity b)
        {
            return std::count_if(events.begin(), events.end(),
                                 [&](const TickEvent& e) { return e.Event.Kind == kind && Between(e.Event, a, b); });
        };
        CHECK(slept && count(Type::CollisionEnter, ball, crate) == 1,
              "the ball hit the crate after the crate fell asleep");
        CHECK(count(Type::CollisionEnter, crate, floor) == 1 && count(Type::CollisionExit, crate, floor) == 0,
              "waking the crate does not end and restart its contact with the floor");
        scene->OnRuntimeStop();
    }

    {
        // Many contacts in the same ticks, reported by Jolt's worker threads in any order.
        auto run = []
        {
            Ref<Scene> scene = CreateRef<Scene>();
            AddContactBox(*scene, "Floor", {0.0f, 0.0f, 0.0f}, BodyType::Static, {10.0f, 0.5f, 10.0f});
            AddContactBox(*scene, "Gate", {0.0f, 2.0f, 0.0f}, BodyType::Static, {8.0f, 0.1f, 8.0f})
                .GetComponent<RigidBody3DComponent>()
                .IsSensor = true;
            for (int i = 0; i < 8; ++i)
                for (int level = 0; level < 3; ++level)
                    AddContactBox(*scene, "Crate", {-7.0f + 2.0f * static_cast<float>(i), 3.0f + 1.5f * level, 0.0f},
                                  BodyType::Dynamic, glm::vec3(0.5f));
            scene->OnRuntimeStart();
            const std::vector<TickEvent> events = StepRecording(*scene, 240);

            // Every Enter, then every Exit, each by body pair (Jolt's lower id first): the order a replay sees.
            const auto keyOf = [&](const Physics::ContactEvent& event)
            {
                const auto bodyOf = [&](u32 entity)
                {
                    return scene->GetRegistry()
                        .get<RigidBody3DComponent>(static_cast<entt::entity>(entity))
                        .RuntimeBodyID;
                };
                const bool ending = event.Kind == Type::CollisionExit || event.Kind == Type::TriggerExit;
                return std::tuple{ending, bodyOf(event.EntityA), bodyOf(event.EntityB)};
            };
            bool ordered = true;
            for (size_t i = 0; i < events.size(); ++i)
            {
                const auto key = keyOf(events[i].Event);
                ordered = ordered && std::get<1>(key) < std::get<2>(key);
                if (i > 0 && events[i - 1].Tick == events[i].Tick)
                    ordered = ordered && keyOf(events[i - 1].Event) < keyOf(events[i].Event);
            }
            scene->OnRuntimeStop();
            return std::pair{events, ordered};
        };
        const auto [first, firstOrdered] = run();
        const auto [second, secondOrdered] = run();

        size_t busiest = 0;
        for (size_t i = 0; i < first.size();)
        {
            size_t end = i;
            while (end < first.size() && first[end].Tick == first[i].Tick)
                ++end;
            busiest = std::max(busiest, end - i);
            i = end;
        }
        std::cout << "  " << first.size() << " events, at most " << busiest << " in one tick\n";
        const auto same = [](const TickEvent& a, const TickEvent& b)
        {
            return a.Tick == b.Tick && a.Event.Kind == b.Event.Kind && a.Event.EntityA == b.Event.EntityA &&
                   a.Event.EntityB == b.Event.EntityB && a.Event.Point == b.Event.Point &&
                   a.Event.Normal == b.Event.Normal && a.Event.Speed == b.Event.Speed; // bit-exact
        };
        CHECK(busiest >= 8, "several contacts begin in the same tick");
        CHECK(firstOrdered && secondOrdered, "a tick's events are Enters then Exits, each by body pair");
        CHECK(first.size() == second.size() && std::equal(first.begin(), first.end(), second.begin(), same),
              "two identical runs give identical event sequences");
    }
}

// The scene camera's clip planes, as the serializer and the inspector read them.
static void TestSceneCameraClipPlanes()
{
    SceneCamera camera;
    camera.SetViewportSize(1600, 900);
    camera.SetPerspective(glm::radians(50.0f), 0.1f, 500.0f);
    camera.SetOrthographic(10.0f, -1.0f, 1.0f);
    camera.SetProjectionType(SceneCamera::ProjectionType::Perpective);
    // GetProjectionFar returned the orthographic far plane (1), which every
    // saved scene then loaded as its perspective far plane.
    CHECK(camera.GetProjectionFar() == 500.0f, "perspective far plane is its own, not the orthographic one");
    CHECK(camera.GetProjectionNear() == 0.1f, "perspective near plane round-trips");
    CHECK(camera.GetOrthographicFarClip() == 1.0f, "orthographic far plane is unchanged");

    camera.SetProjectionType(SceneCamera::ProjectionType::Orhtographic);
    const glm::mat4 before = camera.GetProjection();
    camera.SetOrthoGraphicNearClip(-5.0f);
    CHECK(camera.GetOrthographicNearClip() == -5.0f, "orthographic near plane is set");
    CHECK(camera.GetProjection() != before, "changing the orthographic near plane updates the projection");

    // Scenes saved with the old getter load with a usable far plane.
    bool repaired = false;
    CHECK(SceneCamera::LoadedPerspectiveFar(0.01f, 1.0f, 1.0f, repaired) == SceneCamera::kDefaultPerspectiveFar &&
              repaired,
          "a far plane equal to the orthographic one (the old bug) is repaired");
    CHECK(SceneCamera::LoadedPerspectiveFar(0.5f, 0.2f, 1.0f, repaired) == SceneCamera::kDefaultPerspectiveFar &&
              repaired,
          "a far plane before the near plane is repaired");
    CHECK(SceneCamera::LoadedPerspectiveFar(0.1f, 500.0f, 1.0f, repaired) == 500.0f && !repaired,
          "a real far plane is kept");
}

// --- an Entity kept across frames: the scene or the entity may be gone ---
static void TestStaleEntityHandles()
{
    std::cout << "[stale entity handles]\n";
    Entity kept;
    u64 deadSceneId = 0;
    {
        auto scene = CreateRef<Scene>();
        kept = scene->CreateEntity("Hovered");
        deadSceneId = scene->GetInstanceId();
        CHECK(kept && kept.IsValid() && kept.HasComponent<TagComponent>(), "a live entity is valid");
        CHECK(kept.TryGetComponent<TagComponent>() != nullptr && kept.TryGetComponent<CameraComponent>() == nullptr,
              "TryGetComponent returns the component it has, null for one it lacks");
        CHECK(Scene::IsAlive(deadSceneId), "the scene is alive while it exists");
    } // the editor's Play/Stop: the scene the handle came from is destroyed
    CHECK(!Scene::IsAlive(deadSceneId), "a destroyed scene is not alive");
    // Each of these read the freed registry and crashed the status bar.
    CHECK(!kept && !kept.IsValid(), "a handle into a destroyed scene is invalid");
    CHECK(!kept.HasComponent<TagComponent>(), "and has no components");
    CHECK(kept.TryGetComponent<TagComponent>() == nullptr && kept.GetScene() == nullptr,
          "and gives no component and no scene");

    // A new scene at, possibly, the same address does not revive the old handle.
    auto next = CreateRef<Scene>();
    next->CreateEntity("Other");
    CHECK(next->GetInstanceId() != deadSceneId && !kept, "scene ids are never reused");

    // The entity destroyed, the scene alive.
    Entity doomed = next->CreateEntity("Doomed");
    Entity copy = doomed;
    next->DestroyEntity(doomed);
    CHECK(!copy && copy.TryGetComponent<TagComponent>() == nullptr, "a destroyed entity is invalid");
}

// --- terrain: heights, mesh, and a body that things land on ---
static void TestTerrain()
{
    std::cout << "[terrain]\n";
    TerrainComponent terrain;
    terrain.Size = 32.0f;
    terrain.Height = 6.0f;
    terrain.Resolution = 32;

    const Terrain::Heightfield a = Terrain::BuildHeightfield(terrain);
    const Terrain::Heightfield b = Terrain::BuildHeightfield(terrain);
    CHECK(a.Samples == 33 && a.Heights.size() == std::size_t{33} * 33, "a 32-quad grid has 33 x 33 samples");
    CHECK(a.Heights == b.Heights, "the same seed builds the same ground");
    const auto [low, high] = std::minmax_element(a.Heights.begin(), a.Heights.end());
    CHECK(std::fabs(*low) < 1e-4f && std::fabs(*high - 6.0f) < 1e-3f, "noise spans 0 to Height");
    terrain.Seed = 2;
    CHECK(Terrain::BuildHeightfield(terrain).Heights != a.Heights, "another seed builds other ground");
    terrain.Seed = 1;

    // HeightAt hits the samples exactly, and interpolates between them.
    const float step = a.Size / 32.0f;
    const float corner = Terrain::HeightAt(a, -16.0f, -16.0f);
    CHECK(std::fabs(corner - a.Heights[0]) < 1e-5f, "HeightAt reads the corner sample");
    const float mid = Terrain::HeightAt(a, -16.0f + step * 0.5f, -16.0f);
    CHECK(std::fabs(mid - (a.Heights[0] + a.Heights[1]) * 0.5f) < 1e-4f, "HeightAt interpolates between samples");
    CHECK(std::fabs(Terrain::HeightAt(a, -100.0f, -100.0f) - corner) < 1e-5f, "outside the edge clamps");

    const RD3d::Primitive prim = Terrain::BuildPrimitive(a, terrain);
    CHECK(prim.vertices.size() == std::size_t{33} * 33 && prim.indices.size() == std::size_t{32} * 32 * 6,
          "one vertex per sample");
    bool upward = true;
    for (const auto& v : prim.vertices)
        upward &= v.normal.y > 0.0f && std::fabs(glm::length(v.normal) - 1.0f) < 1e-4f;
    CHECK(upward, "normals are unit length and face up");
    // Triangle winding faces up (counter-clockwise from above), like the normals.
    const glm::vec3 p0 = prim.vertices[prim.indices[0]].position;
    const glm::vec3 p1 = prim.vertices[prim.indices[1]].position;
    const glm::vec3 p2 = prim.vertices[prim.indices[2]].position;
    CHECK(glm::cross(p1 - p0, p2 - p0).y > 0.0f, "triangles are front-facing from above");

    // A flat field: grass everywhere, normals straight up; a cliff is rock.
    Terrain::Heightfield flat;
    flat.Samples = 9;
    flat.Size = 8.0f;
    flat.Heights.assign(81, 3.0f);
    const RD3d::Primitive flatPrim = Terrain::BuildPrimitive(flat, terrain);
    CHECK(glm::length(flatPrim.vertices[40].normal - glm::vec3(0.0f, 1.0f, 0.0f)) < 1e-5f, "flat ground faces up");
    Terrain::Heightfield cliff = flat;
    for (u32 z = 0; z < 9; ++z)
        for (u32 x = 5; x < 9; ++x)
            cliff.Heights[z * 9 + x] = 6.0f; // a 3 m step over one metre
    const RD3d::Primitive cliffPrim = Terrain::BuildPrimitive(cliff, terrain);
    const glm::vec3 rock = glm::vec3(cliffPrim.vertices[4 * 9 + 4].color);
    const glm::vec3 grass = glm::vec3(flatPrim.vertices[40].color);
    CHECK(rock.g < grass.g * 0.8f, "steep ground takes the rock colour");

    // A heightmap image: white is Height, black is 0, rows run along +Z.
    const std::filesystem::path map = std::filesystem::temp_directory_path() / "uhe_terrain_map.pgm";
    {
        std::ofstream file(map, std::ios::binary);
        file << "P5\n4 4\n255\n";
        for (int z = 0; z < 4; ++z)
            for (int x = 0; x < 4; ++x)
                file.put(static_cast<char>(z == 0 ? 255 : 0));
    }
    terrain.Resolution = 8;
    const Terrain::Heightfield image = Terrain::BuildHeightfield(terrain, map.string());
    CHECK(std::fabs(Terrain::HeightAt(image, 0.0f, -16.0f) - 6.0f) < 1e-3f, "the image's top row is the -Z edge");
    CHECK(std::fabs(Terrain::HeightAt(image, 0.0f, 16.0f)) < 1e-3f, "and its bottom row the +Z edge");
    std::filesystem::remove(map);
    const Terrain::Heightfield missing = Terrain::BuildHeightfield(terrain, "/no/such/heightmap.png");
    CHECK(missing.Samples == 9 && !missing.Heights.empty(), "a missing heightmap falls back to noise");

    CHECK(Terrain::Resample(a, 34).Samples == 34, "resampling gives the asked sample count");

    // A rectangular heightmap is stretched, not cropped: an 8 x 4 image whose
    // right half is a plateau keeps the plateau on the +X side.
    const std::filesystem::path wide = std::filesystem::temp_directory_path() / "uhe_terrain_wide.pgm";
    {
        std::ofstream file(wide, std::ios::binary);
        file << "P5\n8 4\n255\n";
        for (int z = 0; z < 4; ++z)
            for (int x = 0; x < 8; ++x)
                file.put(static_cast<char>(x >= 4 ? 255 : 0));
    }
    const Terrain::Heightfield wideField = Terrain::BuildHeightfield(terrain, wide.string());
    CHECK(std::fabs(Terrain::HeightAt(wideField, 15.0f, 0.0f) - terrain.Height) < 1e-3f &&
              std::fabs(Terrain::HeightAt(wideField, -15.0f, 0.0f)) < 1e-3f,
          "a rectangular heightmap keeps its right half");
    std::filesystem::remove(wide);

    // A 45 degree ramp: the same slope at the edges as in the middle.
    Terrain::Heightfield ramp;
    ramp.Samples = 9;
    ramp.Size = 8.0f;
    for (u32 z = 0; z < 9; ++z)
        for (u32 x = 0; x < 9; ++x)
            ramp.Heights.push_back(static_cast<float>(x));
    const RD3d::Primitive rampPrim = Terrain::BuildPrimitive(ramp, terrain);
    const glm::vec3 edgeNormal = rampPrim.vertices[4 * 9 + 0].normal;
    const glm::vec3 middleNormal = rampPrim.vertices[4 * 9 + 4].normal;
    CHECK(glm::length(edgeNormal - middleNormal) < 1e-4f, "edge normals use the one cell they span");

    // In a scene: built on the first update, rebuilt only when a field changes,
    // and solid ground in Play.
    auto scene = CreateRef<Scene>();
    Entity ground = scene->CreateEntity("Ground");
    TerrainComponent& tc = ground.AddComponent<TerrainComponent>();
    tc.Size = 40.0f;
    tc.Height = 4.0f;
    tc.Resolution = 64;
    Entity ball = scene->CreateEntity("Ball");
    ball.GetComponent<TransformComponent>().Translation = {3.0f, 10.0f, -2.0f};
    auto& rb = ball.AddComponent<RigidBody3DComponent>();
    rb.Type = RigidBody3DComponent::BodyType::Dynamic;
    ball.AddComponent<SphereCollider3DComponent>().Radius = 0.5f;

    scene->OnUpdateEditorSimulation(Timestep(0.016f));
    CHECK(tc.Mesh != nullptr && tc.Heights != nullptr && tc.Heights->size() == std::size_t{65} * 65,
          "built on first update");
    const Ref<RD3d::Model> firstMesh = tc.Mesh;
    scene->OnUpdateEditorSimulation(Timestep(0.016f));
    CHECK(tc.Mesh == firstMesh, "not rebuilt while nothing changed");
    tc.Height = 5.0f;
    scene->OnUpdateEditorSimulation(Timestep(0.016f));
    CHECK(tc.Mesh != firstMesh, "rebuilt when a field changes");

    Terrain::Heightfield built;
    built.Samples = 65;
    built.Size = 40.0f;
    built.Heights = *tc.Heights;

    scene->OnRuntimeStart();
    for (int i = 0; i < 240; ++i)
        scene->OnUpdateRuntime(Timestep(1.0f / 60.0f));
    // The ball rolls downhill: compare with the ground where it ended up.
    const glm::vec3 at = ball.GetComponent<TransformComponent>().Translation;
    const float groundY = Terrain::HeightAt(built, at.x, at.z);
    std::cout << "  ball at (" << at.x << ", " << at.y << ", " << at.z << "), ground there " << groundY << " m\n";
    CHECK(at.y > groundY - 0.1f, "the ball does not fall through the terrain");
    CHECK(at.y < groundY + 1.0f, "it rests on the ground, not above it");
    CHECK(at.y < 9.0f, "the ball fell from where it started");

    // The terrain destroyed in Play takes its collider with it.
    scene->DestroyEntity(ground);
    for (int i = 0; i < 120; ++i)
        scene->OnUpdateRuntime(Timestep(1.0f / 60.0f));
    CHECK(ball.GetComponent<TransformComponent>().Translation.y < groundY - 2.0f,
          "a destroyed terrain's collider is removed: the ball falls through");
    scene->OnRuntimeStop();
}

// --- game UI: layout, clicks and sliders ---
/// Joints, motors and sensors for robot simulation (issue #69), checked against physics.
static Entity MakeBody(Ref<Scene>& scene, const char* name, glm::vec3 at, float radius, bool dynamic = true)
{
    Entity e = scene->CreateEntity(name);
    e.GetComponent<TransformComponent>().Translation = at;
    auto& rb = e.AddComponent<RigidBody3DComponent>();
    rb.Type = dynamic ? RigidBody3DComponent::BodyType::Dynamic : RigidBody3DComponent::BodyType::Static;
    rb.Mass = 1.0f;
    rb.LinearDamping = 0.0f;
    rb.AngularDamping = 0.0f;
    e.AddComponent<SphereCollider3DComponent>().Radius = radius;
    return e;
}

static void TestRobotJoints()
{
    std::cout << "TestRobotJoints\n";
    constexpr float kRate = 240.0f;

    // A pendulum: a small ball on a 1 m hinge to the world, released at 0.2 rad.
    // Small-angle period 2*pi*sqrt(L/g) = 2.006 s; the encoder must see it.
    const auto runPendulum = [&](std::vector<float>* angles) -> glm::vec3
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        const float theta = 0.2f;
        Entity bob = MakeBody(scene, "Bob", {std::sin(theta), -std::cos(theta), 0.0f}, 0.02f);
        auto& hinge = bob.AddComponent<Joint3DComponent>();
        hinge.Type = Joint3DComponent::JointType::Hinge;
        hinge.Anchor = -bob.GetComponent<TransformComponent>().Translation; // the world origin, in the bob's space
        hinge.Axis = {0.0f, 0.0f, 1.0f};
        scene->OnRuntimeStart();
        for (int i = 0; i < static_cast<int>(kRate * 6.0f); ++i)
        {
            scene->StepSimulation();
            if (angles != nullptr)
                angles->push_back(bob.GetComponent<Joint3DComponent>().RuntimePosition);
        }
        const glm::vec3 end = bob.GetComponent<TransformComponent>().Translation;
        scene->OnRuntimeStop();
        return end;
    };
    std::vector<float> angles;
    const glm::vec3 endA = runPendulum(&angles);
    // The encoder reads from the pose at Play start (0 at 0.2 rad off vertical),
    // so the swing is around -0.2: count crossings of its mean.
    float mean = 0.0f;
    for (const float a : angles)
        mean += a / static_cast<float>(angles.size());
    std::vector<int> crossings; // ticks where the angle crosses its mean
    for (std::size_t i = 1; i < angles.size(); ++i)
        if ((angles[i - 1] < mean) != (angles[i] < mean))
            crossings.push_back(static_cast<int>(i));
    const float period = crossings.size() >= 5 ? static_cast<float>(crossings[4] - crossings[0]) / 2.0f / kRate
                                               : 0.0f; // four half periods
    const float expected = 2.0f * 3.14159265f * std::sqrt(1.0f / 9.81f);
    std::cout << "  pendulum period " << period << " s, expected " << expected << " s\n";
    CHECK(std::abs(period - expected) < 0.02f * expected, "a hinged pendulum swings with T = 2 pi sqrt(L/g) (2%)");
    float amplitude = 0.0f;
    for (std::size_t i = angles.size() - static_cast<std::size_t>(kRate * 2.0f); i < angles.size(); ++i)
        amplitude = std::max(amplitude, std::abs(angles[i] - mean));
    CHECK(std::abs(mean + 0.2f) < 0.01f && amplitude > 0.18f && amplitude < 0.22f,
          "no damping: it still swings 0.2 rad either side of vertical after 6 s");

    const glm::vec3 endB = runPendulum(nullptr);
    CHECK(endA == endB, "two runs end bit-for-bit at the same place (deterministic)");

    // A wheel on a vertical axle: a velocity motor spins it up to 3 rad/s.
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        scene->GetPhysicsSettings().Gravity = {0.0f, 0.0f, 0.0f};
        Entity wheel = MakeBody(scene, "Wheel", {0.0f, 0.0f, 0.0f}, 0.3f);
        auto& axle = wheel.AddComponent<Joint3DComponent>();
        axle.Type = Joint3DComponent::JointType::Hinge;
        axle.Axis = {0.0f, 1.0f, 0.0f};
        axle.Motor = Joint3DComponent::MotorMode::Velocity;
        axle.MotorTarget = 3.0f;
        axle.MotorMaxForce = 50.0f;
        scene->OnRuntimeStart();
        for (int i = 0; i < static_cast<int>(kRate); ++i)
            scene->StepSimulation();
        const float speed = wheel.GetComponent<Joint3DComponent>().RuntimeVelocity;
        std::cout << "  wheel speed " << speed << " rad/s\n";
        CHECK(std::abs(speed - 3.0f) < 0.05f, "a velocity motor holds its target speed (encoder rate)");

        scene->OnRuntimeStop();
    }
    // Limits: a hinge limited to +-0.5 rad, driven hard past it, stays at the stop.
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        scene->GetPhysicsSettings().Gravity = {0.0f, 0.0f, 0.0f};
        Entity arm = MakeBody(scene, "Arm", {0.0f, 0.0f, 0.0f}, 0.1f);
        auto& joint = arm.AddComponent<Joint3DComponent>();
        joint.Type = Joint3DComponent::JointType::Hinge;
        joint.Axis = {0.0f, 0.0f, 1.0f};
        joint.LimitsEnabled = true;
        joint.LimitMin = -0.5f;
        joint.LimitMax = 0.5f;
        joint.Motor = Joint3DComponent::MotorMode::Velocity;
        joint.MotorTarget = 5.0f;
        joint.MotorMaxForce = 20.0f;
        scene->OnRuntimeStart();
        float highest = 0.0f;
        for (int i = 0; i < static_cast<int>(kRate); ++i)
        {
            scene->StepSimulation();
            highest = std::max(highest, arm.GetComponent<Joint3DComponent>().RuntimePosition);
        }
        CHECK(highest < 0.52f && highest > 0.45f, "a hinge limit stops a motor driving past it");
        // Re-targeted at run time, as a script would: position mode back to -0.3 rad.
        joint.Motor = Joint3DComponent::MotorMode::Position;
        joint.MotorTarget = -0.3f;
        Physics::ApplyMotor(*scene, joint);
        for (int i = 0; i < static_cast<int>(kRate * 3.0f); ++i)
            scene->StepSimulation();
        const float angle = arm.GetComponent<Joint3DComponent>().RuntimePosition;
        std::cout << "  arm angle " << angle << " rad\n";
        CHECK(std::abs(angle + 0.3f) < 0.01f, "a position motor reaches a new target set while running");
        scene->OnRuntimeStop();
    }

    // A slider: a carriage driven along x to 0.5 m by a position motor.
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        Entity carriage = MakeBody(scene, "Carriage", {0.0f, 1.0f, 0.0f}, 0.1f);
        auto& rail = carriage.AddComponent<Joint3DComponent>();
        rail.Type = Joint3DComponent::JointType::Slider;
        rail.Axis = {1.0f, 0.0f, 0.0f};
        rail.Motor = Joint3DComponent::MotorMode::Position;
        rail.MotorTarget = 0.5f;
        rail.MotorMaxForce = 200.0f;
        scene->OnRuntimeStart();
        for (int i = 0; i < static_cast<int>(kRate * 3.0f); ++i)
            scene->StepSimulation();
        const glm::vec3 at = carriage.GetComponent<TransformComponent>().Translation;
        std::cout << "  carriage at x " << at.x << ", y " << at.y << "\n";
        CHECK(std::abs(at.x - 0.5f) < 0.01f && std::abs(at.y - 1.0f) < 0.01f,
              "a slider moves only along its axis, to the motor's target, against gravity");
        scene->OnRuntimeStop();
    }

    // Two links hinged together while overlapping do not push each other apart,
    // and destroying one mid-run removes the joint cleanly.
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        scene->GetPhysicsSettings().Gravity = {0.0f, 0.0f, 0.0f};
        Entity base = MakeBody(scene, "Base", {0.0f, 0.0f, 0.0f}, 0.5f, false);
        Entity link = MakeBody(scene, "Link", {0.3f, 0.0f, 0.0f}, 0.5f);
        auto& elbow = link.AddComponent<Joint3DComponent>();
        elbow.Type = Joint3DComponent::JointType::Ball;
        elbow.ConnectedEntity = base.GetUUID();
        elbow.Anchor = {-0.3f, 0.0f, 0.0f};
        scene->OnRuntimeStart();
        for (int i = 0; i < static_cast<int>(kRate); ++i)
            scene->StepSimulation();
        const glm::vec3 at = link.GetComponent<TransformComponent>().Translation;
        CHECK(glm::length(at - glm::vec3(0.3f, 0.0f, 0.0f)) < 0.01f,
              "jointed bodies do not collide with each other (overlapping links stay put)");
        scene->DestroyEntity(base);
        for (int i = 0; i < 10; ++i)
            scene->StepSimulation();
        CHECK(link.GetComponent<Joint3DComponent>().RuntimeConstraint == nullptr,
              "destroying a jointed body removes its joint");
        scene->OnRuntimeStop();
    }

    // Sensors: an IMU at rest reads gravity, a falling one reads free fall; a
    // ray finds the floor and names it.
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        Entity floor = scene->CreateEntity("Floor");
        floor.GetComponent<TransformComponent>().Translation = {0.0f, -0.5f, 0.0f};
        floor.AddComponent<RigidBody3DComponent>(); // static
        floor.AddComponent<BoxCollider3DComponent>().HalfExtent = {10.0f, 0.5f, 10.0f};
        Entity drone = MakeBody(scene, "Drone", {0.0f, 5.0f, 0.0f}, 0.2f);
        scene->OnRuntimeStart();
        for (int i = 0; i < 24; ++i)
            scene->StepSimulation();
        const glm::vec3 falling = drone.GetComponent<RigidBody3DComponent>().RuntimeLinearAcceleration;
        CHECK(std::abs(falling.y + 9.81f) < 0.05f, "a falling body's IMU reads -9.81 m/s^2");
        const auto hit =
            Physics::CastRay(*scene, drone.GetComponent<TransformComponent>().Translation, {0.0f, -1.0f, 0.0f}, 50.0f,
                             static_cast<u32>(static_cast<entt::entity>(drone)));
        const float height = drone.GetComponent<TransformComponent>().Translation.y;
        CHECK(hit.has_value() && std::abs(hit->Distance - height) < 0.01f &&
                  hit->Entity == static_cast<u32>(static_cast<entt::entity>(floor)) && hit->Normal.y > 0.99f,
              "a downward ray finds the floor at the drone's height and names it");
        CHECK(!Physics::CastRay(*scene, {3.0f, 5.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 50.0f).has_value(),
              "a ray into the empty sky hits nothing");
        for (int i = 0; i < static_cast<int>(kRate * 3.0f); ++i)
            scene->StepSimulation();
        const glm::vec3 resting = drone.GetComponent<RigidBody3DComponent>().RuntimeLinearAcceleration;
        CHECK(glm::length(resting) < 0.05f, "at rest on the floor its acceleration is zero");
        scene->OnRuntimeStop();
    }
}

static Entity MakeFloor(Ref<Scene>& scene, const glm::vec3& tilt = glm::vec3(0.0f))
{
    Entity floor = scene->CreateEntity("Floor");
    auto& t = floor.GetComponent<TransformComponent>();
    t.Translation = {0.0f, -0.5f, 0.0f}; // top face at y = 0 when level
    t.Rotation = tilt;
    floor.AddComponent<RigidBody3DComponent>(); // static
    floor.AddComponent<BoxCollider3DComponent>().HalfExtent = {10.0f, 0.5f, 10.0f};
    return floor;
}

static RigidBody3DComponent& MakeDynamic(Entity e)
{
    auto& rb = e.AddComponent<RigidBody3DComponent>();
    rb.Type = RigidBody3DComponent::BodyType::Dynamic;
    rb.LinearDamping = 0.0f;
    rb.AngularDamping = 0.0f;
    return rb;
}

/// A model of one primitive, laid out the way the loader leaves it in memory.
static void SetModel(Entity e, std::vector<glm::vec3> positions, std::vector<u32> indices)
{
    RD3d::Primitive prim;
    for (const glm::vec3& p : positions)
        prim.vertices.push_back(RD3d::Vertex{.position = p});
    prim.indices = std::move(indices);
    auto& model = e.AddComponent<Model3DComponent>();
    model.IsLoaded = model.ModelData->LoadFromPrimitives(e.GetComponent<TagComponent>().Tag, {prim}, {});
}

static glm::vec3 UpOf(Entity e)
{
    return glm::quat(e.GetComponent<TransformComponent>().Rotation) * glm::vec3(0.0f, 1.0f, 0.0f);
}

static JPH::BodyID BodyOf(Entity e)
{
    return JPH::BodyID(e.GetComponent<RigidBody3DComponent>().RuntimeBodyID);
}

static Entity MakeWall(Ref<Scene>& scene, const glm::vec3& center, const glm::vec3& halfExtent)
{
    Entity wall = scene->CreateEntity("Wall");
    wall.GetComponent<TransformComponent>().Translation = center;
    wall.AddComponent<RigidBody3DComponent>(); // static
    wall.AddComponent<BoxCollider3DComponent>().HalfExtent = halfExtent;
    return wall;
}

/// A scan in a corner: a wall 5 m ahead, another 3 m to the left, open space
/// behind and to the right, the floor 1 m below.
static void TestLidar()
{
    std::cout << "TestLidar\n";
    auto scene = CreateRef<Scene>();
    MakeFloor(scene);
    MakeWall(scene, {0.0f, 1.0f, -5.5f}, {2.0f, 1.0f, 0.5f});
    MakeWall(scene, {-3.5f, 1.0f, 0.0f}, {0.5f, 1.0f, 2.0f});
    Entity sensor = scene->CreateEntity("Sensor");
    sensor.GetComponent<TransformComponent>().Translation = {0.0f, 1.0f, 0.0f};
    // A body of its own, which every beam starts inside.
    sensor.AddComponent<RigidBody3DComponent>();
    sensor.AddComponent<SphereCollider3DComponent>().Radius = 0.2f;
    scene->OnRuntimeStart();
    scene->StepSimulation();
    const auto id = static_cast<u32>(static_cast<entt::entity>(sensor));

    const auto matches = [](const std::vector<float>& got, const std::vector<float>& want)
    {
        return got.size() == want.size() && std::equal(got.begin(), got.end(), want.begin(),
                                                       [](float a, float b) { return std::abs(a - b) < 1e-3f; });
    };
    const auto scan = [&](const Physics::LidarPattern& pattern, u32& hits)
    {
        std::vector<float> ranges(static_cast<size_t>(pattern.Beams) * pattern.Channels, -1.0f);
        hits = Physics::ScanLidar(*scene, id, pattern, ranges).value_or(~0u);
        return ranges;
    };

    u32 hits = 0;
    Physics::LidarPattern ring;
    ring.Beams = 4;
    ring.MaxRange = 10.0f;
    // A full turn starts behind: back, right, forward, left.
    CHECK(matches(scan(ring, hits), {10.0f, 10.0f, 5.0f, 3.0f}) && hits == 2,
          "a full turn reads the walls ahead and to the left, max range elsewhere, and not its own body");

    Physics::LidarPattern half = ring;
    half.Beams = 3;
    half.HorizontalFov = glm::pi<float>();
    CHECK(matches(scan(half, hits), {10.0f, 5.0f, 3.0f}), "a half turn sweeps right to left with beams on both edges");

    Physics::LidarPattern layers = ring;
    layers.Channels = 3;
    layers.MinElevation = -glm::quarter_pi<float>();
    layers.MaxElevation = glm::quarter_pi<float>();
    const float down = std::sqrt(2.0f);
    CHECK(matches(scan(layers, hits), {down, down, down, down, 10.0f, 10.0f, 5.0f, 3.0f, 10.0f, 10.0f, 10.0f, 10.0f}) &&
              hits == 6,
          "channels go from the lowest, which meets the floor, to the highest, which clears the walls");

    sensor.GetComponent<TransformComponent>().Rotation = {0.0f, glm::half_pi<float>(), 0.0f};
    CHECK(matches(scan(ring, hits), {10.0f, 5.0f, 3.0f, 10.0f}), "the beams turn with the sensor");

    scene->OnRuntimeStop();
    std::vector<float> ranges(4);
    CHECK(!Physics::ScanLidar(*scene, id, ring, ranges).has_value(), "a stopped scene has nothing to scan");
}

/// Teleporting a body and changing its physical properties mid-run.
static void TestBodyControl()
{
    std::cout << "TestBodyControl\n";
    constexpr int kSecond = 120; // the engine's tick rate when a scene sets none
    const auto id = [](Entity e) { return static_cast<u32>(static_cast<entt::entity>(e)); };
    const auto makeBox = [](Ref<Scene>& scene, const char* name, const glm::vec3& at)
    {
        Entity box = scene->CreateEntity(name);
        box.GetComponent<TransformComponent>().Translation = at;
        MakeDynamic(box);
        box.AddComponent<BoxCollider3DComponent>().HalfExtent = glm::vec3(0.5f);
        return box;
    };

    {
        auto scene = CreateRef<Scene>();
        Entity floor = MakeFloor(scene);
        Entity box = makeBox(scene, "Box", {0.0f, 0.5f, 0.0f});
        scene->OnRuntimeStart();
        for (int i = 0; i < 2 * kSecond; ++i)
            scene->StepSimulation();
        // Asleep by now: a pose written only to the transform would leave the body behind.
        CHECK(Physics::SetBodyPose(*scene, id(box), {3.0f, 2.0f, 0.0f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)),
              "a running body can be teleported");
        CHECK(box.GetComponent<TransformComponent>().Translation == glm::vec3(3.0f, 2.0f, 0.0f),
              "its transform moves with it at once");
        const auto hit = Physics::CastRay(*scene, {3.0f, 5.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 10.0f);
        CHECK(hit && hit->Entity == id(box) && std::abs(hit->Distance - 2.5f) < 1e-3f,
              "a ray finds the body where it was put, before any tick");
        for (int i = 0; i < kSecond; ++i)
            scene->StepSimulation();
        const glm::vec3 landed = box.GetComponent<TransformComponent>().Translation;
        CHECK(std::abs(landed.x - 3.0f) < 0.01f && std::abs(landed.y - 0.5f) < 0.01f,
              "it falls from there and lands on the floor below");
        CHECK(!Physics::SetBodyMass(*scene, id(floor), 5.0f), "a static body has no mass to set");
        CHECK(!Physics::SetBodyMass(*scene, id(box), 0.0f), "a mass of zero is refused");
        scene->OnRuntimeStop();
    }

    {
        // With no gravity, the same push moves four times the mass a quarter as fast.
        auto scene = CreateRef<Scene>();
        Entity light = makeBox(scene, "Light", {-2.0f, 2.0f, 0.0f});
        Entity heavy = makeBox(scene, "Heavy", {2.0f, 2.0f, 0.0f});
        scene->OnRuntimeStart();
        Physics::SetGravity(*scene, glm::vec3(0.0f));
        CHECK(Physics::SetBodyMass(*scene, id(heavy), 4.0f), "a dynamic body takes a new mass");
        for (int i = 0; i < 10; ++i)
        {
            Physics::AddForce(*scene, id(light), {0.0f, 0.0f, 8.0f});
            Physics::AddForce(*scene, id(heavy), {0.0f, 0.0f, 8.0f});
            scene->StepSimulation();
        }
        const float vLight = Physics::GetBodyState(*scene, id(light))->LinearVelocity.z;
        const float vHeavy = Physics::GetBodyState(*scene, id(heavy))->LinearVelocity.z;
        CHECK(vLight > 0.0f && std::abs(vHeavy * 4.0f - vLight) < 1e-3f, "the heavier body gains a quarter the speed");
        const auto imu = Physics::ReadImu(*scene, id(light));
        CHECK(std::abs(light.GetComponent<TransformComponent>().Translation.y - 2.0f) < 1e-4f && imu &&
                  std::abs(imu->SpecificForce.y) < 1e-3f,
              "with gravity off nothing falls, and the IMU no longer reads 9.81 up");
        scene->OnRuntimeStop();
    }

    {
        // Two boxes slide off at 3 m/s; the one with no friction keeps going.
        auto scene = CreateRef<Scene>();
        MakeFloor(scene);
        Entity rough = makeBox(scene, "Rough", {-2.0f, 0.5f, 0.0f});
        Entity slick = makeBox(scene, "Slick", {2.0f, 0.5f, 0.0f});
        scene->OnRuntimeStart();
        CHECK(Physics::SetBodyFriction(*scene, id(slick), 0.0f) && Physics::SetBodyFriction(*scene, id(rough), 1.0f),
              "friction can be set per body");
        Physics::SetLinearVelocity(*scene, id(rough), {0.0f, 0.0f, 3.0f});
        Physics::SetLinearVelocity(*scene, id(slick), {0.0f, 0.0f, 3.0f});
        for (int i = 0; i < kSecond; ++i)
            scene->StepSimulation();
        const float roughZ = rough.GetComponent<TransformComponent>().Translation.z;
        const float slickZ = slick.GetComponent<TransformComponent>().Translation.z;
        std::cout << "  after a second: rough at z " << roughZ << ", slick at z " << slickZ << "\n";
        CHECK(roughZ < 1.5f && slickZ > 2.9f, "the slick box slides on, the rough one stops short");
        scene->OnRuntimeStop();
    }
}

/// A body under a parent: simulated where it is seen, its entity's local pose
/// following it.
static void TestParentedBodies()
{
    std::cout << "TestParentedBodies\n";
    constexpr int kSecond = 120;
    const auto id = [](Entity e) { return static_cast<u32>(static_cast<entt::entity>(e)); };
    const auto worldOf = [](Ref<Scene>& scene, Entity e)
    { return glm::vec3(scene->GetWorldSpaceTransformMatrix(e)[3]); };
    const auto close = [](const glm::vec3& a, const glm::vec3& b) { return glm::length(a - b) < 1e-3f; };

    auto scene = CreateRef<Scene>();
    // Jolt multiplies frictions: a slick floor lets the cart slide, and the
    // crate still grips the cart.
    MakeFloor(scene).GetComponent<BoxCollider3DComponent>().Friction = 0.0f;
    // A rig 5 m along x, turned a quarter about +Y: its local +x points along world -z.
    Entity rig = scene->CreateEntity("Rig");
    rig.GetComponent<TransformComponent>().Translation = {5.0f, 0.0f, 0.0f};
    rig.GetComponent<TransformComponent>().Rotation = {0.0f, glm::half_pi<float>(), 0.0f};
    Entity box = scene->CreateChildEntity(rig, "Box");
    // A cart sliding along x with a crate riding on it: a body under a body.
    Entity cart = scene->CreateEntity("Cart");
    cart.GetComponent<TransformComponent>().Translation = {-4.0f, 0.5f, 3.0f};
    Entity crate = scene->CreateChildEntity(cart, "Crate");
    // A box under a parent drawn twice as large: its collider is too.
    Entity big = scene->CreateEntity("Big");
    big.GetComponent<TransformComponent>().Translation = {-5.0f, 0.0f, -5.0f};
    big.GetComponent<TransformComponent>().Scale = glm::vec3(2.0f);
    Entity bigBox = scene->CreateChildEntity(big, "Big Box");
    EditorCamera camera;
    scene->OnUpdateEditor(Timestep(0.016f), camera); // attaches the deferred children
    box.GetComponent<TransformComponent>().Translation = {1.0f, 2.0f, 0.0f};
    crate.GetComponent<TransformComponent>().Translation = {0.0f, 1.0f, 0.0f};
    bigBox.GetComponent<TransformComponent>().Translation = {0.0f, 1.0f, 0.0f};
    for (Entity e : {box, cart, crate, bigBox})
    {
        MakeDynamic(e);
        e.AddComponent<BoxCollider3DComponent>().HalfExtent = glm::vec3(0.5f);
    }
    cart.GetComponent<BoxCollider3DComponent>().HalfExtent = {1.0f, 0.5f, 1.0f};
    cart.GetComponent<BoxCollider3DComponent>().Friction = 1.0f;
    crate.GetComponent<BoxCollider3DComponent>().Friction = 1.0f;

    scene->OnRuntimeStart();
    CHECK(close(Physics::GetBodyState(*scene, id(box))->Position, {5.0f, 2.0f, -1.0f}),
          "a body starts where its parents put it, not at its local translation");
    Physics::SetLinearVelocity(*scene, id(cart), {2.0f, 0.0f, 0.0f});
    for (int i = 0; i < kSecond; ++i)
        scene->StepSimulation();

    // A resting contact may sink up to Jolt's penetration slop, 2 cm.
    const auto landed = [](const glm::vec3& a, const glm::vec3& b) { return glm::length(a - b) < 0.02f; };
    CHECK(landed(worldOf(scene, box), {5.0f, 0.5f, -1.0f}) &&
              landed(box.GetComponent<TransformComponent>().Translation, {1.0f, 0.5f, 0.0f}),
          "it lands below where it started, and its local pose says so in its parent's frame");
    CHECK(landed(worldOf(scene, bigBox), {-5.0f, 1.0f, -5.0f}) &&
              landed(bigBox.GetComponent<TransformComponent>().Translation, {0.0f, 0.5f, 0.0f}),
          "a box under a parent scaled 2x rests on a collider of the size it is drawn at");
    const glm::vec3 crateBody = Physics::GetBodyState(*scene, id(crate))->Position;
    std::cout << "  crate body at x " << crateBody.x << ", seen at x " << worldOf(scene, crate).x << "\n";
    // The cart shares its momentum with the crate it carries: both end near x = -3.
    CHECK(crateBody.x > -3.5f && close(worldOf(scene, crate), crateBody),
          "a body riding a moving body is drawn where it is, its parent placed first");

    CHECK(Physics::SetBodyPose(*scene, id(box), {6.0f, 3.0f, 0.0f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)) &&
              close(worldOf(scene, box), {6.0f, 3.0f, 0.0f}),
          "a teleport of a parented body puts its entity there too");
    scene->OnRuntimeStop();
}

/// Cylinder and mesh colliders, checked by how the bodies move.
static void TestColliderShapes()
{
    std::cout << "TestColliderShapes\n";
    constexpr int kTwoSeconds = 240;

    // On an 8 degree slope falling toward +Z, with friction 0.2, a flat face holds and a round one rolls.
    {
        auto scene = CreateRef<Scene>();
        const float slope = glm::radians(8.0f);
        MakeFloor(scene, {slope, 0.0f, 0.0f});
        Entity standing = scene->CreateEntity("Standing");
        standing.GetComponent<TransformComponent>().Translation = {-3.0f, 0.55f, 0.0f};
        standing.GetComponent<TransformComponent>().Rotation = {slope, 0.0f, 0.0f};
        MakeDynamic(standing);
        auto& upright = standing.AddComponent<CylinderCollider3DComponent>();
        upright.Radius = 0.3f;
        upright.HalfHeight = 0.5f;
        Entity lying = scene->CreateEntity("Lying");
        lying.GetComponent<TransformComponent>().Translation = {3.0f, 0.35f, 0.0f};
        lying.GetComponent<TransformComponent>().Rotation = {0.0f, 0.0f, glm::half_pi<float>()}; // axis along X
        MakeDynamic(lying);
        auto& side = lying.AddComponent<CylinderCollider3DComponent>();
        side.Radius = 0.3f;
        side.HalfHeight = 0.5f;
        // Laid down by its collider's Rotation instead of the entity's, as an imported wheel is.
        Entity turned = scene->CreateEntity("Turned");
        turned.GetComponent<TransformComponent>().Translation = {0.0f, 0.35f, 0.0f};
        MakeDynamic(turned);
        auto& turnedSide = turned.AddComponent<CylinderCollider3DComponent>();
        turnedSide.Radius = 0.3f;
        turnedSide.HalfHeight = 0.5f;
        turnedSide.Rotation = {0.0f, 0.0f, glm::half_pi<float>()};

        scene->OnRuntimeStart();
        const glm::vec3 standingStart = standing.GetComponent<TransformComponent>().Translation;
        for (int i = 0; i < kTwoSeconds; ++i)
            scene->StepSimulation();
        const glm::vec3 slopeNormal = glm::quat(glm::vec3(slope, 0.0f, 0.0f)) * glm::vec3(0.0f, 1.0f, 0.0f);
        CHECK(glm::dot(UpOf(standing), slopeNormal) > 0.999f, "a cylinder standing on its end stays upright");
        CHECK(glm::length(standing.GetComponent<TransformComponent>().Translation - standingStart) < 0.1f,
              "and stays where it stood");
        const glm::vec3 at = lying.GetComponent<TransformComponent>().Translation;
        CHECK(at.z > 1.0f, "a cylinder on its side rolls down the slope");
        JPH::BodyInterface& bodies = *scene->GetPhysicsSystem3D().GetBodyInterface();
        const float speed = bodies.GetLinearVelocity(BodyOf(lying)).Length();
        const float spin = std::fabs(bodies.GetAngularVelocity(BodyOf(lying)).GetX());
        std::cout << "  rolled to z = " << at.z << " at " << speed << " m/s, " << spin << " rad/s\n";
        CHECK(std::fabs(spin * 0.3f - speed) < 0.1f * speed, "rolling, not sliding: speed = spin * radius");
        const float turnedZ = turned.GetComponent<TransformComponent>().Translation.z;
        CHECK(std::fabs(turnedZ - at.z) < 0.05f * at.z,
              "a cylinder laid down by its collider's Rotation rolls as far as one laid down by its entity's");
        scene->OnRuntimeStop();
    }

    // The Rotation turns a collider about its own centre, which the Offset places.
    {
        auto scene = CreateRef<Scene>();
        Entity post = scene->CreateEntity("Post");
        post.AddComponent<RigidBody3DComponent>(); // static
        auto& box = post.AddComponent<BoxCollider3DComponent>();
        box.HalfExtent = {1.0f, 0.1f, 0.1f};
        box.Offset = {2.0f, 0.0f, 0.0f};
        box.Rotation = {0.0f, 0.0f, glm::half_pi<float>()}; // the long side stands up
        scene->OnRuntimeStart();
        scene->StepSimulation();
        const auto top = Physics::CastRay(*scene, {2.0f, 5.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 10.0f);
        CHECK(top.has_value() && std::fabs(top->Distance - 4.0f) < 1e-3f,
              "a box turned by its collider's Rotation stands 1 m tall, at its offset");
        CHECK(!Physics::CastRay(*scene, {2.5f, 5.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 10.0f).has_value(),
              "and no longer lies along the entity's X");
        scene->OnRuntimeStop();
    }

    // A static triangle ramp, 30 degrees down toward +X, and a sphere that slides down it.
    {
        auto scene = CreateRef<Scene>();
        const float drop = std::tan(glm::radians(30.0f));
        const auto surface = [&](float x) { return -x * drop; };
        Entity ramp = scene->CreateEntity("Ramp");
        ramp.AddComponent<RigidBody3DComponent>(); // static
        ramp.AddComponent<MeshCollider3DComponent>().Convex = false;
        SetModel(ramp,
                 {{-4.0f, surface(-4.0f), -2.0f},
                  {4.0f, surface(4.0f), -2.0f},
                  {4.0f, surface(4.0f), 2.0f},
                  {-4.0f, surface(-4.0f), 2.0f}},
                 {0, 2, 1, 0, 3, 2}); // counter-clockwise from above: facing up

        Entity ball = scene->CreateEntity("Ball");
        ball.GetComponent<TransformComponent>().Translation = {-2.0f, surface(-2.0f) + 0.6f, 0.0f};
        MakeDynamic(ball);
        ball.AddComponent<SphereCollider3DComponent>().Radius = 0.25f;

        // The same triangles on a dynamic body cannot be simulated: it gets their hull.
        Entity tumbling = scene->CreateEntity("Tumbling");
        tumbling.GetComponent<TransformComponent>().Translation = {0.0f, 20.0f, 30.0f};
        MakeDynamic(tumbling);
        tumbling.AddComponent<MeshCollider3DComponent>().Convex = false;
        SetModel(tumbling, {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {0, 2, 1, 0, 1, 3, 0, 3, 2, 1, 2, 3});
        Entity carried = scene->CreateEntity("Carried");
        carried.GetComponent<TransformComponent>().Translation = {0.0f, 0.0f, 30.0f};
        carried.AddComponent<RigidBody3DComponent>().Type = RigidBody3DComponent::BodyType::Kinematic;
        carried.AddComponent<MeshCollider3DComponent>().Convex = false;
        SetModel(carried, {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}}, {0, 2, 1});
        Entity empty = scene->CreateEntity("Empty");
        empty.AddComponent<RigidBody3DComponent>();
        empty.AddComponent<MeshCollider3DComponent>();
        empty.AddComponent<Model3DComponent>();

        scene->OnRuntimeStart();
        CHECK(ramp.GetComponent<RigidBody3DComponent>().RuntimeBodyID != 0xFFFFFFFFu, "the ramp has a body");
        CHECK(carried.GetComponent<RigidBody3DComponent>().RuntimeBodyID != 0xFFFFFFFFu,
              "a kinematic body takes a triangle mesh");
        CHECK(empty.GetComponent<RigidBody3DComponent>().RuntimeBodyID == 0xFFFFFFFFu,
              "a model with no geometry gives no body");
        JPH::BodyInterface& bodies = *scene->GetPhysicsSystem3D().GetBodyInterface();
        CHECK(bodies.GetShape(BodyOf(tumbling))->GetSubType() == JPH::EShapeSubType::ConvexHull,
              "a dynamic body asking for a triangle mesh gets a convex hull");
        for (int i = 0; i < 180; ++i)
            scene->StepSimulation();
        const glm::vec3 at = ball.GetComponent<TransformComponent>().Translation;
        std::cout << "  ball at (" << at.x << ", " << at.y << ", " << at.z << "), ramp there " << surface(at.x)
                  << " m\n";
        CHECK(at.x > 0.0f, "the ball went down the ramp");
        CHECK(at.y > surface(at.x) + 0.2f, "on the ramp, not through it");
        scene->OnRuntimeStop();
    }

    // The hull of a unit cube is the box: same rest height and inertia, at any scale.
    {
        auto scene = CreateRef<Scene>();
        MakeFloor(scene);
        Entity box = scene->CreateEntity("Box");
        box.GetComponent<TransformComponent>().Translation = {-3.0f, 3.0f, 0.0f};
        box.GetComponent<TransformComponent>().Scale = glm::vec3(2.0f);
        MakeDynamic(box);
        box.AddComponent<BoxCollider3DComponent>();
        Entity hull = scene->CreateEntity("Hull");
        hull.GetComponent<TransformComponent>().Translation = {3.0f, 3.0f, 0.0f};
        hull.GetComponent<TransformComponent>().Scale = glm::vec3(2.0f);
        MakeDynamic(hull);
        hull.AddComponent<MeshCollider3DComponent>();
        std::vector<glm::vec3> corners;
        for (int i = 0; i < 8; ++i)
            corners.emplace_back(i & 1 ? 0.5f : -0.5f, i & 2 ? 0.5f : -0.5f, i & 4 ? 0.5f : -0.5f);
        SetModel(hull, corners, {0, 1, 2}); // a hull reads only the points

        scene->OnRuntimeStart();
        JPH::BodyInterface& bodies = *scene->GetPhysicsSystem3D().GetBodyInterface();
        const JPH::Mat44 boxInertia = bodies.GetInverseInertia(BodyOf(box));
        const JPH::Mat44 hullInertia = bodies.GetInverseInertia(BodyOf(hull));
        bool sameInertia = true;
        for (JPH::uint axis = 0; axis < 3; ++axis)
            sameInertia = sameInertia &&
                          std::fabs(hullInertia(axis, axis) - boxInertia(axis, axis)) < 0.01f * boxInertia(axis, axis);
        CHECK(sameInertia, "the hull's inertia is the box's");
        for (int i = 0; i < kTwoSeconds; ++i)
            scene->StepSimulation();
        const float boxY = box.GetComponent<TransformComponent>().Translation.y;
        const float hullY = hull.GetComponent<TransformComponent>().Translation.y;
        std::cout << "  box rests at " << boxY << " m, hull at " << hullY << " m\n";
        CHECK(std::fabs(boxY - 1.0f) < 0.02f && std::fabs(hullY - boxY) < 0.01f,
              "both rest on the floor at their scaled half height");
        CHECK(UpOf(hull).y > 0.999f, "and the hull lands flat like the box");
        scene->OnRuntimeStop();
    }
}

/// Centre-of-mass offset and inertia override on dynamic bodies.
static void TestMassProperties()
{
    std::cout << "TestMassProperties\n";

    // A post 0.2 m wide balances on its base until its mass centre moves outside it.
    {
        auto scene = CreateRef<Scene>();
        MakeFloor(scene);
        const auto post = [&](const char* name, float x, glm::vec3 centerOfMass)
        {
            Entity e = scene->CreateEntity(name);
            e.GetComponent<TransformComponent>().Translation = {x, 1.0f, 0.0f};
            MakeDynamic(e).CenterOfMassOffset = centerOfMass;
            e.AddComponent<BoxCollider3DComponent>().HalfExtent = {0.1f, 1.0f, 0.1f};
            return e;
        };
        Entity balanced = post("Balanced", -3.0f, glm::vec3(0.0f));
        Entity heavy = post("Heavy", 3.0f, {0.3f, 0.0f, 0.0f});
        scene->OnRuntimeStart();
        for (int i = 0; i < 240; ++i)
            scene->StepSimulation();
        CHECK(UpOf(balanced).y > 0.999f, "a post with its own centre of mass stays upright");
        CHECK(UpOf(heavy).x > 0.5f, "one with the centre moved to +X tips toward +X");
        scene->OnRuntimeStop();
    }

    // No gravity, a known torque for one tick: the spin is tau / I * dt.
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().Gravity = glm::vec3(0.0f);
        const auto cube = [&](const char* name, float x)
        {
            Entity e = scene->CreateEntity(name);
            e.GetComponent<TransformComponent>().Translation = {x, 0.0f, 0.0f};
            MakeDynamic(e).Mass = 2.0f;
            e.AddComponent<BoxCollider3DComponent>(); // 1 m cube
            return e;
        };
        Entity computed = cube("Computed", -3.0f);
        Entity given = cube("Given", 3.0f);
        auto& rb = given.GetComponent<RigidBody3DComponent>();
        rb.OverrideInertia = true;
        rb.Inertia = {1.0f, 4.0f, 1.0f};
        scene->OnRuntimeStart();
        JPH::BodyInterface& bodies = *scene->GetPhysicsSystem3D().GetBodyInterface();
        const float torque = 2.0f;
        bodies.AddTorque(BodyOf(computed), JPH::Vec3(0.0f, torque, 0.0f));
        bodies.AddTorque(BodyOf(given), JPH::Vec3(0.0f, torque, 0.0f));
        scene->StepSimulation();
        const float dt = static_cast<float>(scene->GetSimulationClock().GetFixedStep());
        const float solidCube = 2.0f * (1.0f + 1.0f) / 12.0f; // m (a^2 + b^2) / 12
        const float spinComputed = bodies.GetAngularVelocity(BodyOf(computed)).GetY();
        const float spinGiven = bodies.GetAngularVelocity(BodyOf(given)).GetY();
        std::cout << "  spin " << spinComputed << " rad/s from the shape, " << spinGiven << " rad/s overridden\n";
        CHECK(std::fabs(spinComputed - torque / solidCube * dt) < 1e-3f * spinComputed,
              "without an override the cube spins up by its own inertia");
        CHECK(std::fabs(spinGiven - torque / 4.0f * dt) < 1e-3f * spinGiven, "with one, by the given moment");
        scene->OnRuntimeStop();
    }
}

/// The sequencer's timeline logic: sampling, keys, playback and events.
static void TestSequence()
{
    std::cout << "TestSequence\n";
    SequenceTrack track;
    CHECK(Sequence::Sample(track, 1.0f, glm::vec3(7.0f)) == glm::vec3(7.0f), "no keys: the fallback");
    Sequence::SetKey(track, 2.0f, glm::vec3(10.0f), SequenceInterp::Linear);
    Sequence::SetKey(track, 0.0f, glm::vec3(0.0f), SequenceInterp::Linear);
    CHECK(track.Keys.size() == 2 && track.Keys[0].Time == 0.0f, "keys stay sorted on insert");
    CHECK(Sequence::SetKey(track, 2.0002f, glm::vec3(20.0f)) == 1 && track.Keys.size() == 2 &&
              track.Keys[1].Value == glm::vec3(20.0f),
          "a key at the same time is replaced, not duplicated");
    CHECK(std::abs(Sequence::Sample(track, 1.0f, {}).x - 10.0f) < 1e-5f, "linear halfway");
    CHECK(Sequence::Sample(track, -1.0f, {}).x == 0.0f && Sequence::Sample(track, 9.0f, {}).x == 20.0f,
          "held before the first key and after the last");
    track.Keys[0].Interp = SequenceInterp::Step;
    CHECK(Sequence::Sample(track, 1.9f, {}).x == 0.0f, "step holds until the next key");

    // Smooth passes through every key and has no corner at a middle key.
    SequenceTrack smooth;
    Sequence::SetKey(smooth, 0.0f, glm::vec3(0.0f));
    Sequence::SetKey(smooth, 1.0f, glm::vec3(1.0f));
    Sequence::SetKey(smooth, 2.0f, glm::vec3(0.0f));
    CHECK(std::abs(Sequence::Sample(smooth, 1.0f, {}).x - 1.0f) < 1e-5f, "smooth passes through its keys");
    const float before = Sequence::Sample(smooth, 0.999f, {}).x;
    const float after = Sequence::Sample(smooth, 1.001f, {}).x;
    CHECK(std::abs(before - after) < 1e-3f, "smooth: no corner at the middle key");
    CHECK(Sequence::Sample(smooth, 0.5f, {}).x > 0.5f, "smooth bulges towards the peak, unlike linear");

    // Playback: once through, then stopped at the end.
    Sequence sequence;
    sequence.Duration = 2.0f;
    SequenceTrack events;
    events.Property = SequenceProperty::Event;
    for (const auto& [t, name] : {std::pair{0.0f, "start"}, {0.5f, "half"}, {1.5f, "late"}, {2.0f, "end"}})
    {
        SequenceKey key;
        key.Time = t;
        key.Event = name;
        events.Keys.push_back(key);
    }
    sequence.Tracks.push_back(events);
    float time = 0.0f;
    bool playing = true;
    std::vector<std::string> fired;
    sequence.Advance(time, playing, 0.6f, &fired);
    CHECK(fired == std::vector<std::string>({"start", "half"}), "a key at 0 fires when playback starts there");
    fired.clear();
    sequence.Advance(time, playing, 5.0f, &fired);
    CHECK(fired == std::vector<std::string>({"late", "end"}) && !playing && time == 2.0f,
          "once through: stops at the end after the last events");

    // Looping: a step across the end fires the events on both sides, in order.
    sequence.Loop = true;
    time = 1.4f;
    playing = true;
    fired.clear();
    sequence.Advance(time, playing, 1.2f, &fired);
    CHECK(fired == std::vector<std::string>({"late", "end", "start", "half"}) && playing &&
              std::abs(time - 0.6f) < 1e-5f,
          "a loop wraps and fires across the wrap in order");
    fired.clear();
    sequence.Advance(time, playing, -1.0f, &fired);
    CHECK(fired.empty() && std::abs(time - 1.6f) < 1e-5f, "reverse playback wraps back without events");

    // In a scene: tracks move their targets by UUID; a missing target is skipped.
    auto scene = CreateRef<Scene>();
    Entity door = scene->CreateEntity("Door");
    SequenceTrack slide;
    slide.Target = door.GetUUID();
    Sequence::SetKey(slide, 0.0f, glm::vec3(0.0f), SequenceInterp::Linear);
    Sequence::SetKey(slide, 1.0f, glm::vec3(0.0f, 3.0f, 0.0f), SequenceInterp::Linear);
    SequenceTrack ghost = slide;
    ghost.Target = 12345;
    Sequence opening;
    opening.Duration = 1.0f;
    opening.Tracks = {slide, ghost};
    scene->ApplySequence(opening, 0.5f);
    CHECK(std::abs(door.GetComponent<TransformComponent>().Translation.y - 1.5f) < 1e-5f,
          "ApplySequence moves the target");
}

static void TestUI()
{
    std::cout << "[ui]\n";
    auto scene = CreateRef<Scene>();
    const glm::vec2 screen(800.0f, 600.0f);
    const auto closeTo = [](glm::vec2 a, glm::vec2 b) { return glm::length(a - b) < 1e-3f; };

    // Pinned to the top-right corner, 20 px in from both edges.
    Entity corner = scene->CreateEntity("Corner");
    auto& cr = corner.AddComponent<UIRectComponent>();
    cr.AnchorMin = cr.AnchorMax = {1.0f, 0.0f};
    cr.Pivot = {1.0f, 0.0f};
    cr.Position = {-20.0f, 20.0f};
    cr.Size = {100.0f, 30.0f};
    // Stretched across the bottom, 10 px margins, 50 px tall.
    Entity bar = scene->CreateEntity("Bottom");
    auto& br = bar.AddComponent<UIRectComponent>();
    br.AnchorMin = {0.0f, 1.0f};
    br.AnchorMax = {1.0f, 1.0f};
    br.Pivot = {0.5f, 1.0f};
    br.Position = {0.0f, -10.0f};
    br.Size = {-20.0f, 50.0f};
    bar.AddComponent<UIImageComponent>();
    // A centred panel with a button in it.
    Entity panel = scene->CreateEntity("Panel");
    auto& pr = panel.AddComponent<UIRectComponent>();
    pr.Size = {300.0f, 200.0f};
    panel.AddComponent<UIImageComponent>();
    Entity button = scene->CreateChildEntity(panel, "Button");
    auto& bt = button.AddComponent<UIRectComponent>();
    bt.AnchorMin = bt.AnchorMax = {0.5f, 1.0f};
    bt.Pivot = {0.5f, 1.0f};
    bt.Position = {0.0f, -10.0f};
    bt.Size = {120.0f, 40.0f};
    button.AddComponent<UIImageComponent>();
    auto& bc = button.AddComponent<UIButtonComponent>();
    button.AddComponent<UITextComponent>().Text = "Go";
    scene->OnUpdateEditorSimulation(Timestep(0.016f)); // applies the deferred child attach

    UI::Pointer idle;
    std::vector<UI::DrawCommand> list = UI::Update(*scene, screen, idle);
    CHECK(closeTo(cr.ComputedMin, {680.0f, 20.0f}) && closeTo(cr.ComputedMax, {780.0f, 50.0f}),
          "a corner anchor keeps its distance from that corner");
    CHECK(closeTo(br.ComputedMin, {10.0f, 540.0f}) && closeTo(br.ComputedMax, {790.0f, 590.0f}),
          "stretched anchors follow the screen's width, minus the margins");
    CHECK(closeTo(pr.ComputedMin, {250.0f, 200.0f}), "a centre anchor centres");
    CHECK(closeTo(bt.ComputedMin, {340.0f, 350.0f}) && closeTo(bt.ComputedMax, {460.0f, 390.0f}),
          "a child is laid out inside its parent");
    UI::Update(*scene, {1000.0f, 600.0f}, idle);
    CHECK(closeTo(cr.ComputedMin, {880.0f, 20.0f}), "and moves with the corner when the screen resizes");
    list = UI::Update(*scene, screen, idle);
    CHECK(list.size() == 4 && list.back().Type == UI::DrawCommand::Kind::Text && list.back().Text == "Go",
          "the draw list is back to front: bar, panel, button, its text");

    // Clicks: press and release on the button, with the pointer active.
    UI::Pointer over;
    over.Active = true;
    over.Position = {400.0f, 370.0f};
    UI::Events events;
    UI::Update(*scene, screen, over, &events);
    CHECK(bc.Hovered && !bc.Pressed && events.PointerOverUI, "hovering marks the button");
    over.Down = over.Pressed = true;
    UI::Update(*scene, screen, over, &events);
    over.Pressed = false;
    CHECK(bc.Pressed, "pressing holds it down");
    over.Down = false;
    over.Released = true;
    events = {};
    UI::Update(*scene, screen, over, &events);
    over.Released = false;
    CHECK(bc.Clicks == 1 && events.Clicked.size() == 1 && events.Clicked[0] == static_cast<entt::entity>(button),
          "a press and release on it is one click");
    // Pressed on the button, released elsewhere: no click.
    over.Down = over.Pressed = true;
    UI::Update(*scene, screen, over);
    over.Pressed = false;
    over.Position = {50.0f, 50.0f};
    over.Down = false;
    over.Released = true;
    UI::Update(*scene, screen, over);
    over.Released = false;
    CHECK(bc.Clicks == 1, "releasing off the button cancels the click");
    // Hidden: neither drawn nor clickable.
    pr.Visible = false;
    over.Position = {400.0f, 370.0f};
    list = UI::Update(*scene, screen, over);
    CHECK(!bc.Hovered && list.size() == 1, "a hidden panel hides its children too");
    pr.Visible = true;

    // A slider follows the mouse from the press, even past its ends.
    Entity slider = scene->CreateEntity("Slider");
    auto& sr = slider.AddComponent<UIRectComponent>();
    sr.AnchorMin = sr.AnchorMax = {0.0f, 0.0f};
    sr.Pivot = {0.0f, 0.0f};
    sr.Position = {100.0f, 100.0f};
    sr.Size = {200.0f, 20.0f};
    sr.Order = 10;
    auto& sb = slider.AddComponent<UIProgressBarComponent>();
    sb.Interactable = true;
    UI::Pointer drag;
    drag.Active = true;
    drag.Position = {150.0f, 110.0f};
    drag.Down = drag.Pressed = true;
    UI::Update(*scene, screen, drag);
    CHECK(std::fabs(sb.Value - 0.25f) < 1e-4f && sb.Dragging, "pressing a slider sets its value there");
    drag.Pressed = false;
    drag.Position = {500.0f, 300.0f};
    UI::Update(*scene, screen, drag);
    CHECK(sb.Value == 1.0f, "dragging past the end clamps to 1");
    drag.Down = false;
    drag.Released = true;
    UI::Update(*scene, screen, drag);
    CHECK(!sb.Dragging, "releasing ends the drag");
    list = UI::Update(*scene, screen, idle);
    CHECK(list.size() == 6 && list[4].Max.x == 300.0f && list[5].Max.x == 300.0f,
          "a bar draws its background and a fill as wide as its value");

    // Scaled UI: laid out at 720 px tall, drawn at 1440: everything doubles,
    // and the mouse is mapped back (the button is under the same spot).
    CHECK(UI::Scale(true, 720.0f, {2560.0f, 1440.0f}) == 2.0f && UI::Scale(false, 720.0f, {2560.0f, 1440.0f}) == 1.0f,
          "scale is the screen height over the reference height, when on");
    CHECK(UI::Scale(true, 720.0f, {3440.0f, 1440.0f}) == 2.0f, "a wider screen is fitted by its height");
    CHECK(UI::Scale(true, 720.0f, {640.0f, 1440.0f}) == 0.5f, "a portrait screen is fitted by its width");
    list = UI::Update(*scene, {1600.0f, 1200.0f}, idle, nullptr, 2.0f);
    CHECK(closeTo(cr.ComputedMin, {680.0f, 20.0f}), "rects stay in UI pixels");
    const auto cornerBox = std::find_if(list.begin(), list.end(), [&](const UI::DrawCommand& c)
                                        { return c.Entity == static_cast<entt::entity>(button); });
    CHECK(cornerBox != list.end() && closeTo(cornerBox->Min, {680.0f, 700.0f}) && cornerBox->CornerRadius == 12.0f,
          "the draw list is scaled to the screen");
    UI::Pointer scaled;
    scaled.Active = true;
    scaled.Position = {800.0f, 740.0f}; // the button's centre at twice the size
    UI::Update(*scene, {1600.0f, 1200.0f}, scaled, nullptr, 2.0f);
    CHECK(bc.Hovered, "the pointer is mapped into UI pixels");
}

// ---- URDF import: a robot from its description, simulated on the Jolt path ----
static const std::filesystem::path& UrdfDir()
{
    static const std::filesystem::path dir = std::filesystem::temp_directory_path() / "uhe_urdf_test";
    return dir;
}

static std::filesystem::path WriteUrdf(const std::string& name, const std::string& text)
{
    std::filesystem::create_directories(UrdfDir());
    const std::filesystem::path path = UrdfDir() / name;
    std::ofstream(path) << text;
    return path;
}

static Entity ChildNamed(Ref<Scene>& scene, Entity parent, const std::string& name)
{
    for (const u64 id : parent.GetComponent<RelationshipComponent>().Children)
    {
        Entity child = scene->GetEntityWithUUID(id);
        if (child && child.GetComponent<TagComponent>().Tag == name)
            return child;
    }
    return {};
}

static bool Near(const glm::vec3& a, const glm::vec3& b, float tolerance = 1e-4f)
{
    return glm::length(a - b) < tolerance;
}

static glm::vec3 WorldPositionOf(Ref<Scene>& scene, Entity e)
{
    return glm::vec3(scene->GetWorldSpaceTransformMatrix(e)[3]);
}

/// The angle between the rotation Euler angles describe and the exact one, in degrees.
static double DegreesOff(const glm::vec3& euler, const glm::dquat& exact)
{
    // From the difference's vector part: acos of a dot product near 1 cannot resolve a hundredth of a degree.
    const glm::dquat difference = glm::conjugate(exact) * glm::dquat(glm::quat(euler));
    return glm::degrees(2.0 *
                        std::asin(std::min(1.0, glm::length(glm::dvec3(difference.x, difference.y, difference.z)))));
}

/// Heading about +Y of an entity's +X, in radians: positive turns +X toward -Z.
static float YawOf(Entity e)
{
    const glm::vec3 forward = glm::quat(e.GetComponent<TransformComponent>().Rotation) * glm::vec3(1.0f, 0.0f, 0.0f);
    return std::atan2(-forward.z, forward.x);
}

// A differential drive: a 0.4 x 0.3 x 0.1 base whose centre of mass sits 5 cm
// back, two 10 cm wheels 0.4 m apart on continuous joints (cylinders turned
// onto their side by rpy), and a caster ball welded under the back.
static const char* kDiffDrive = R"(<?xml version="1.0"?>
<robot name="diffbot">
  <material name="blue"><color rgba="0.1 0.2 0.8 1"/></material>
  <link name="base">
    <inertial>
      <origin xyz="-0.05 0 0"/>
      <mass value="4"/>
      <inertia ixx="0.033" ixy="0" ixz="0" iyy="0.057" iyz="0" izz="0.083"/>
    </inertial>
    <visual><geometry><box size="0.4 0.3 0.1"/></geometry><material name="blue"/></visual>
    <collision><geometry><box size="0.4 0.3 0.1"/></geometry></collision>
  </link>
  <link name="left_wheel">
    <inertial>
      <origin rpy="1.5708 0 0"/>
      <mass value="0.5"/>
      <inertia ixx="0.0013" iyy="0.0013" izz="0.0025"/>
    </inertial>
    <visual>
      <origin rpy="1.5708 0 0"/>
      <geometry><cylinder radius="0.1" length="0.04"/></geometry>
      <material name="black"><color rgba="0 0 0 1"/></material>
    </visual>
    <collision><origin rpy="1.5708 0 0"/><geometry><cylinder radius="0.1" length="0.04"/></geometry></collision>
  </link>
  <link name="right_wheel">
    <inertial>
      <origin rpy="1.5708 0 0"/>
      <mass value="0.5"/>
      <inertia ixx="0.0013" iyy="0.0013" izz="0.0025"/>
    </inertial>
    <collision><origin rpy="1.5708 0 0"/><geometry><cylinder radius="0.1" length="0.04"/></geometry></collision>
  </link>
  <link name="caster">
    <inertial><mass value="0.1"/><inertia ixx="0.0001" iyy="0.0001" izz="0.0001"/></inertial>
    <collision><geometry><sphere radius="0.05"/></geometry></collision>
  </link>
  <joint name="left_joint" type="continuous">
    <parent link="base"/><child link="left_wheel"/>
    <origin xyz="0 0.2 -0.05"/>
    <axis xyz="0 1 0"/>
    <limit effort="5" velocity="20"/>
  </joint>
  <joint name="right_joint" type="continuous">
    <parent link="base"/><child link="right_wheel"/>
    <origin xyz="0 -0.2 -0.05"/>
    <axis xyz="0 1 0"/>
    <limit effort="5" velocity="20"/>
  </joint>
  <joint name="caster_joint" type="fixed">
    <parent link="base"/><child link="caster"/>
    <origin xyz="-0.15 0 -0.1"/>
  </joint>
</robot>
)";

static void TestUrdfImport()
{
    std::cout << "TestUrdfImport\n";
    std::filesystem::remove_all(UrdfDir());
    constexpr float kRate = 240.0f;
    Physics::UrdfImportOptions options;
    options.Position = {0.0f, 0.15f, 0.0f}; // wheels and caster on the floor
    options.ModelFolder = UrdfDir() / "Models";
    options.AssetRoot = UrdfDir();
    const std::filesystem::path diffDrive = WriteUrdf("diffbot.urdf", kDiffDrive);

    {
        auto scene = CreateRef<Scene>();
        std::string error;
        Entity root = Physics::ImportUrdf(*scene, diffDrive, options, error);
        CHECK(root && error.empty(), "the differential drive imports: " + error);
        if (!root)
            return;
        CHECK(root.GetComponent<TagComponent>().Tag == "diffbot" &&
                  root.GetComponent<RelationshipComponent>().Children.size() == 4,
              "one root named after the robot, one child per link");
        Entity base = ChildNamed(scene, root, "base");
        Entity left = ChildNamed(scene, root, "left_wheel");
        Entity right = ChildNamed(scene, root, "right_wheel");
        Entity caster = ChildNamed(scene, root, "caster");
        if (!base || !left || !right || !caster)
        {
            CHECK(false, "every link is an entity named after it");
            return;
        }
        // URDF (x, y, z) is the engine's (x, z, -y): left (+Y) is -Z, up is +Y.
        CHECK(root.GetComponent<TransformComponent>().Translation == options.Position &&
                  Near(base.GetComponent<TransformComponent>().Translation, {0.0f, 0.0f, 0.0f}) &&
                  Near(WorldPositionOf(scene, base), {0.0f, 0.15f, 0.0f}) &&
                  Near(WorldPositionOf(scene, left), {0.0f, 0.1f, -0.2f}) &&
                  Near(WorldPositionOf(scene, right), {0.0f, 0.1f, 0.2f}) &&
                  Near(WorldPositionOf(scene, caster), {-0.15f, 0.05f, 0.0f}),
              "poses compose down the joint tree, converted from Z-up, under a root the options place");
        const auto& box = base.GetComponent<BoxCollider3DComponent>();
        CHECK(Near(box.HalfExtent, {0.2f, 0.05f, 0.15f}) && box.Rotation == glm::vec3(0.0f),
              "the base box's height becomes Y");
        const auto& tyre = left.GetComponent<CylinderCollider3DComponent>();
        const glm::vec3 axle = glm::quat(tyre.Rotation) * glm::vec3(0.0f, 1.0f, 0.0f);
        CHECK(std::abs(std::abs(axle.z) - 1.0f) < 1e-4f && std::abs(tyre.Radius - 0.1f) < 1e-6f &&
                  std::abs(tyre.HalfHeight - 0.02f) < 1e-6f,
              "rpy turns the wheel's cylinder onto its side: its axle along Z");
        CHECK(caster.HasComponent<SphereCollider3DComponent>(), "the caster is a sphere");

        const auto& baseBody = base.GetComponent<RigidBody3DComponent>();
        const auto& wheelBody = left.GetComponent<RigidBody3DComponent>();
        CHECK(baseBody.Type == RigidBody3DComponent::BodyType::Dynamic && baseBody.Mass == 4.0f &&
                  wheelBody.Mass == 0.5f && caster.GetComponent<RigidBody3DComponent>().Mass == 0.1f,
              "masses come from <inertial>");
        CHECK(Near(baseBody.CenterOfMassOffset, {-0.05f, 0.0f, 0.0f}) && baseBody.OverrideInertia &&
                  Near(baseBody.Inertia, {0.033f, 0.083f, 0.057f}, 1e-6f),
              "the base's centre of mass and its inertia, URDF z becoming Y");
        CHECK(wheelBody.OverrideInertia && Near(wheelBody.Inertia, {0.0013f, 0.0013f, 0.0025f}, 1e-6f),
              "the wheel's tensor is turned from its inertial frame into the link's: the axle's moment on Z");

        CHECK(!base.HasComponent<Joint3DComponent>(), "a floating base has no joint");
        const auto& axleJoint = left.GetComponent<Joint3DComponent>();
        CHECK(axleJoint.Type == Joint3DComponent::JointType::Hinge && !axleJoint.LimitsEnabled &&
                  axleJoint.ConnectedEntity == base.GetUUID() && axleJoint.Anchor == glm::vec3(0.0f) &&
                  Near(axleJoint.Axis, {0.0f, 0.0f, -1.0f}) && axleJoint.MotorMaxForce == 5.0f,
              "a continuous joint is an unlimited hinge on the child, about the converted axis, to its parent");
        const auto& weld = caster.GetComponent<Joint3DComponent>();
        CHECK(weld.Type == Joint3DComponent::JointType::Fixed && weld.ConnectedEntity == base.GetUUID(),
              "a fixed joint welds the caster to the base");

        Entity look = ChildNamed(scene, base, "base visual");
        const auto* model = look ? look.TryGetComponent<Model3DComponent>() : nullptr;
        CHECK(model != nullptr && model->ModelPath == "Models/diffbot/base.gltf" &&
                  std::filesystem::is_regular_file(UrdfDir() / "Models" / "diffbot" / "base.gltf") &&
                  Near(look.GetComponent<TransformComponent>().Scale, {0.4f, 0.1f, 0.3f}),
              "a box visual is a glTF under the visual folder, on a child of its link, scaled to size");
        Entity wheelLook = ChildNamed(scene, left, "left_wheel visual");
        CHECK(wheelLook && Near(wheelLook.GetComponent<TransformComponent>().Scale, {0.2f, 0.04f, 0.2f}) &&
                  std::abs(std::abs((glm::quat(wheelLook.GetComponent<TransformComponent>().Rotation) *
                                     glm::vec3(0.0f, 1.0f, 0.0f))
                                        .z) -
                           1.0f) < 1e-4f,
              "the wheel's visual is turned like its collider");
    }

    // Drive: equal wheel speeds move it forward (URDF +X, the engine's +X), opposite ones turn it about +Y.
    // asPlayed runs a Scene::Copy of the imported scene, as the editor's Play does.
    const auto drive = [&](float leftSpeed, float rightSpeed, float seconds, Entity* baseOut,
                           bool asPlayed = false) -> Ref<Scene>
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        MakeFloor(scene).GetComponent<BoxCollider3DComponent>().Friction = 1.0f;
        std::string error;
        Entity root = Physics::ImportUrdf(*scene, diffDrive, options, error);
        Entity base = ChildNamed(scene, root, "base");
        for (const auto& [name, speed] : {std::pair{"left_wheel", leftSpeed}, std::pair{"right_wheel", rightSpeed}})
        {
            auto& joint = ChildNamed(scene, root, name).GetComponent<Joint3DComponent>();
            joint.Motor = Joint3DComponent::MotorMode::Velocity;
            joint.MotorTarget = speed;
        }
        if (asPlayed)
        {
            const u64 baseID = base.GetUUID();
            scene = Scene::Copy(scene);
            base = scene->GetEntityWithUUID(baseID);
        }
        scene->OnRuntimeStart();
        for (int i = 0; i < static_cast<int>(kRate * seconds); ++i)
            scene->StepSimulation();
        *baseOut = base;
        return scene;
    };
    {
        Entity base;
        Ref<Scene> scene = drive(5.0f, 5.0f, 2.0f, &base);
        const glm::vec3 at = WorldPositionOf(scene, base);
        std::cout << "  driven to (" << at.x << ", " << at.y << ", " << at.z << "), yaw " << YawOf(base) << "\n";
        CHECK(at.x > 0.6f && std::abs(at.z) < 0.05f && std::abs(at.y - 0.15f) < 0.02f && std::abs(YawOf(base)) < 0.05f,
              "both wheels forward at 5 rad/s drive it about 1 m along +X, straight and level");
        scene->OnRuntimeStop();
    }
    {
        Entity direct;
        Entity played;
        Ref<Scene> directScene = drive(5.0f, 3.0f, 1.0f, &direct);
        Ref<Scene> playedScene = drive(5.0f, 3.0f, 1.0f, &played, true);
        // Bit for bit: a copy that created its bodies in another order drifted by a millimetre in a second.
        CHECK(played && WorldPositionOf(directScene, direct) == WorldPositionOf(playedScene, played) &&
                  direct.GetComponent<TransformComponent>().Rotation ==
                      played.GetComponent<TransformComponent>().Rotation,
              "the copy the editor's Play runs drives exactly like the imported scene itself");
        directScene->OnRuntimeStop();
        playedScene->OnRuntimeStop();
    }
    {
        Entity base;
        Ref<Scene> scene = drive(-5.0f, 5.0f, 0.5f, &base);
        const glm::vec3 at = WorldPositionOf(scene, base);
        const float spin = scene->GetPhysicsSystem3D().GetBodyInterface()->GetAngularVelocity(BodyOf(base)).GetY();
        std::cout << "  turned to yaw " << YawOf(base) << " at " << spin << " rad/s, centre moved "
                  << glm::length(glm::vec2(at.x, at.z)) << " m\n";
        CHECK(YawOf(base) > 0.5f && spin > 1.0f && glm::length(glm::vec2(at.x, at.z)) < 0.1f,
              "left back, right forward turns it on the spot, counter-clockwise about +Y");
        scene->OnRuntimeStop();
    }

    // Rotations at and near 90 degrees of pitch in the engine's Euler angles, where yawed URDF frames land
    // (a camera's optical frame): the link and its collider keep them to well under a tenth of a degree.
    {
        const auto rpy = [](double roll, double pitch, double yaw)
        {
            return glm::angleAxis(yaw, glm::dvec3(0.0, 0.0, 1.0)) * glm::angleAxis(pitch, glm::dvec3(0.0, 1.0, 0.0)) *
                   glm::angleAxis(roll, glm::dvec3(1.0, 0.0, 0.0));
        };
        const std::filesystem::path frames = WriteUrdf("frames.urdf", R"(<robot name="frames">
  <link name="base">
    <inertial><mass value="1"/><inertia ixx="0.01" iyy="0.01" izz="0.01"/></inertial>
    <collision><origin rpy="1.5708 0 1.5708"/><geometry><box size="0.1 0.2 0.3"/></geometry></collision>
  </link>
  <link name="optical"/>
  <joint name="o" type="fixed"><parent link="base"/><child link="optical"/><origin rpy="1.5708 0 1.5708"/></joint>
  <link name="near"/>
  <joint name="n" type="fixed"><parent link="base"/><child link="near"/><origin rpy="1.598 0 -1.5708"/></joint>
</robot>
)");
        auto scene = CreateRef<Scene>();
        std::string error;
        Entity root = Physics::ImportUrdf(*scene, frames, {}, error);
        Entity base = root ? ChildNamed(scene, root, "base") : Entity{};
        Entity optical = base ? ChildNamed(scene, base, "optical") : Entity{};
        Entity close = base ? ChildNamed(scene, base, "near") : Entity{};
        if (!optical || !close)
        {
            CHECK(false, "the frames import, riding on the base: " + error);
            return;
        }
        const glm::dquat optical90 = Physics::ZUpToEngine(rpy(1.5708, 0.0, 1.5708));
        const double opticalOff = DegreesOff(optical.GetComponent<TransformComponent>().Rotation, optical90);
        const double nearOff = DegreesOff(close.GetComponent<TransformComponent>().Rotation,
                                          Physics::ZUpToEngine(rpy(1.598, 0.0, -1.5708)));
        const double colliderOff = DegreesOff(base.GetComponent<BoxCollider3DComponent>().Rotation, optical90);
        std::cout << "  off by " << opticalOff << ", " << nearOff << " and " << colliderOff << " degrees\n";
        CHECK(opticalOff < 0.1 && nearOff < 0.1 && colliderOff < 0.1,
              "rpy 1.5708 0 1.5708 and 1.598 0 -1.5708 come out within 0.1 degrees, links and colliders");
    }

    // An arm bolted to the world: a "world" link fixes the base whatever the options say.
    const std::filesystem::path arm = WriteUrdf("arm.urdf", R"(<robot name="arm">
  <link name="world"/>
  <link name="base"><collision><geometry><cylinder radius="0.1" length="0.1"/></geometry></collision></link>
  <joint name="mount" type="fixed"><parent link="world"/><child link="base"/><origin xyz="0 0 0.05"/></joint>
  <link name="upper">
    <inertial><origin xyz="0.25 0 0"/><mass value="1"/><inertia ixx="0.0005" iyy="0.021" izz="0.021"/></inertial>
    <collision><origin xyz="0.25 0 0"/><geometry><box size="0.5 0.05 0.05"/></geometry></collision>
  </link>
  <joint name="shoulder" type="revolute">
    <parent link="base"/><child link="upper"/>
    <origin xyz="0 0 0.1"/>
    <axis xyz="0 0 1"/>
    <limit lower="-4" upper="1.2" effort="20" velocity="2"/>
    <dynamics friction="0.1" damping="0.5"/>
  </joint>
  <link name="finger"><inertial><mass value="0.05"/><inertia ixx="1e-5" iyy="1e-5" izz="1e-5"/></inertial></link>
  <joint name="grip" type="prismatic">
    <parent link="upper"/><child link="finger"/>
    <origin xyz="0.5 0 0"/>
    <axis xyz="1 0 0"/>
    <limit lower="0.01" upper="0.04" effort="10" velocity="0.1"/>
  </joint>
</robot>
)");
    {
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = kRate;
        std::string error;
        Entity root = Physics::ImportUrdf(*scene, arm, {}, error);
        CHECK(root, "the arm imports: " + error);
        if (!root)
            return;
        Entity world = ChildNamed(scene, root, "world");
        Entity base = ChildNamed(scene, root, "base");
        Entity upper = ChildNamed(scene, root, "upper");
        Entity finger = ChildNamed(scene, root, "finger");
        if (!world || !base || !upper || !finger)
        {
            CHECK(false, "every link of the arm is an entity");
            return;
        }
        CHECK(!world.HasComponent<RigidBody3DComponent>() &&
                  base.GetComponent<RigidBody3DComponent>().Type == RigidBody3DComponent::BodyType::Static &&
                  !base.HasComponent<Joint3DComponent>(),
              "the world link is only a frame and the massless base bolted to it is static");
        auto& shoulder = upper.GetComponent<Joint3DComponent>();
        CHECK(shoulder.Type == Joint3DComponent::JointType::Hinge && shoulder.LimitsEnabled &&
                  std::abs(shoulder.LimitMin + glm::pi<float>()) < 1e-6f &&
                  std::abs(shoulder.LimitMax - 1.2f) < 1e-6f && shoulder.ConnectedEntity == base.GetUUID() &&
                  Near(shoulder.Axis, {0.0f, 1.0f, 0.0f}) && shoulder.MotorMaxForce == 20.0f &&
                  std::abs(shoulder.Friction - 0.1f) < 1e-6f,
              "a revolute joint is a limited hinge, its lower limit clamped to -pi");
        const auto& grip = finger.GetComponent<Joint3DComponent>();
        CHECK(grip.Type == Joint3DComponent::JointType::Slider && grip.LimitMin == 0.0f &&
                  std::abs(grip.LimitMax - 0.04f) < 1e-6f && grip.ConnectedEntity == upper.GetUUID(),
              "a prismatic joint is a slider whose limits hold the start pose");
        CHECK(finger.GetComponent<RigidBody3DComponent>().IsSensor && finger.HasComponent<SphereCollider3DComponent>(),
              "a link with mass and no collision gets a sensor shape to carry it");

        shoulder.Motor = Joint3DComponent::MotorMode::Position;
        shoulder.MotorTarget = 0.8f;
        scene->OnRuntimeStart();
        for (int i = 0; i < static_cast<int>(kRate * 3.0f); ++i)
            scene->StepSimulation();
        const float angle = upper.GetComponent<Joint3DComponent>().RuntimePosition;
        std::cout << "  shoulder at " << angle << " rad, arm yaw " << YawOf(upper) << " rad\n";
        CHECK(std::abs(angle - 0.8f) < 0.02f && std::abs(YawOf(upper) - 0.8f) < 0.02f,
              "a position motor turns the shoulder to 0.8 rad: the encoder and the arm agree, about +Y");
        CHECK(std::abs(upper.GetComponent<TransformComponent>().Translation.y - 0.15f) < 0.01f,
              "the bolted base holds the arm up against gravity");
        scene->OnRuntimeStop();
    }

    // Malformed input is refused with the file, the line and the reason, and adds nothing.
    struct Bad
    {
        const char* what;
        std::string text;
        std::string error;
    };
    const std::string link = R"(<link name="a"/><link name="b"/>)";
    const Bad bad[] = {
        {"a joint with no parent",
         "<robot name='r'>" + link + "<joint name='j' type='fixed'><child link='b'/></joint></robot>",
         "bad.urdf: line 1: joint 'j' has no <parent link=\"...\">"},
        {"a joint naming a missing link",
         "<robot name='r'>" + link +
             "<joint name='j' type='fixed'>\n<parent link='a'/>\n<child link='ghost'/></joint></robot>",
         "bad.urdf: line 3: joint 'j' names link 'ghost', which does not exist"},
        {"two roots", "<robot name='r'>" + link + "</robot>", "two roots, links 'a' and 'b'"},
        {"a cycle with no root",
         "<robot name='r'>" + link +
             "<joint name='j' type='fixed'><parent link='a'/><child link='b'/></joint>"
             "<joint name='k' type='fixed'><parent link='b'/><child link='a'/></joint></robot>",
         "the joints form a cycle"},
        {"a cycle beside the root",
         "<robot name='r'><link name='root'/>" + link +
             "<joint name='j' type='fixed'><parent link='a'/><child link='b'/></joint>"
             "<joint name='k' type='fixed'><parent link='b'/><child link='a'/></joint></robot>",
         "the joints form a cycle through link"},
        {"a link with two parents",
         "<robot name='r'><link name='c'/>" + link +
             "<joint name='j' type='fixed'><parent link='a'/><child link='c'/></joint>"
             "<joint name='k' type='fixed'><parent link='b'/><child link='c'/></joint></robot>",
         "link 'c' is the child of two joints, 'j' and 'k'"},
        {"a non-numeric attribute",
         "<robot name='r'>\n<link name='a'><inertial><origin xyz='0 zero 0'/></inertial></link></robot>",
         "bad.urdf: line 2: <origin> xyz=\"0 zero 0\" is not 3 numbers"},
        {"a revolute joint without limits",
         "<robot name='r'>" + link +
             "<joint name='j' type='revolute'><parent link='a'/><child link='b'/></joint></robot>",
         "joint 'j' needs a <limit>"},
        {"broken XML", "<robot name='r'>\n<link name='a'>\n</robot>", "bad.urdf: line 3: </robot> closes <link>"},
        {"not a robot", "<sdf/>", "the root element is <sdf>, not <robot>"},
    };
    for (const Bad& b : bad)
    {
        auto scene = CreateRef<Scene>();
        std::string error;
        const Entity root = Physics::ImportUrdf(*scene, WriteUrdf("bad.urdf", b.text), options, error);
        const bool refused = !root && error.find(b.error) != std::string::npos && scene->GetRootEntities().empty();
        if (!refused)
            std::cout << "  error was: " << error << "\n";
        CHECK(refused, std::string("refused: ") + b.what);
    }
    std::string error;
    auto scene = CreateRef<Scene>();
    CHECK(!Physics::ImportUrdf(*scene, UrdfDir() / "missing.urdf", options, error) && !error.empty(),
          "a missing file is an error");
    std::filesystem::remove_all(UrdfDir());
}

using Triangles = std::vector<std::array<glm::vec3, 3>>;

/// A box from \p low to \p high, each face two triangles wound counter-clockwise seen from outside.
static Triangles BoxTriangles(const glm::vec3& low, const glm::vec3& high)
{
    // Corner i takes high along x, y and z where bits 0, 1 and 2 of i are set.
    const auto corner = [&](int i)
    { return glm::vec3(i & 1 ? high.x : low.x, i & 2 ? high.y : low.y, i & 4 ? high.z : low.z); };
    static constexpr int kFaces[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4},
                                         {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    Triangles triangles;
    for (const auto& face : kFaces)
    {
        triangles.push_back({corner(face[0]), corner(face[1]), corner(face[2])});
        triangles.push_back({corner(face[0]), corner(face[2]), corner(face[3])});
    }
    return triangles;
}

static std::string BinaryStl(const Triangles& triangles)
{
    // A header starting "solid", as many exporters write: the size, not the header, makes it binary.
    std::string bytes = "solid binary";
    bytes.resize(80, ' ');
    const auto put = [&bytes](const void* data, size_t size) { bytes.append(static_cast<const char*>(data), size); };
    const auto count = static_cast<u32>(triangles.size());
    put(&count, sizeof(count));
    for (const auto& triangle : triangles)
    {
        const glm::vec3 normal(0.0f);
        put(&normal, sizeof(normal));
        put(triangle.data(), sizeof(triangle));
        const u16 attributes = 0;
        put(&attributes, sizeof(attributes));
    }
    return bytes;
}

static std::string AsciiStl(const Triangles& triangles)
{
    std::ostringstream out;
    out << "solid cap\n";
    for (const auto& triangle : triangles)
    {
        out << "  facet normal 0 0 0\n    outer loop\n";
        for (const glm::vec3& p : triangle)
            out << "      vertex " << p.x << ' ' << p.y << ' ' << p.z << '\n';
        out << "    endloop\n  endfacet\n";
    }
    out << "endsolid cap\n";
    return out.str();
}

/// The 100 x 60 x 40 mm box of the binary STL as quads, in every corner form OBJ has.
static const char* kBoxObj = R"(# its bottom face on z = 0
o lid
v 0 -30 0
v 100 -30 0
v 0 30 0
v 100 30 0
v 0 -30 40
v 100 -30 40
v 0 30 40
v 100 30 40
vt 0 0
vn 0 0 1
f 1/1 3/1 4/1 2/1
f 5//1 6//1 8//1 7//1
f 1/1/1 2/1/1 6/1/1 5/1/1
f -6 -2 -1 -5
f 1 5 7 3
f 2 4 8 6
)";

static void WriteFile(const std::filesystem::path& path, const std::string& bytes)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}

/// The lowest and highest vertex of a loaded model's first primitive.
static std::pair<glm::vec3, glm::vec3> BoundsOf(const Model3DComponent& model)
{
    glm::vec3 low(1e9f);
    glm::vec3 high(-1e9f);
    for (const RD3d::Vertex& vertex : model.ModelData->GetGeometry()[0].primitive[0].vertices)
    {
        low = glm::min(low, vertex.position);
        high = glm::max(high, vertex.position);
    }
    return {low, high};
}

// A box robot whose links are mesh files in a ROS package: a 100 x 60 x 40 mm
// base standing on its bottom face (binary STL, OBJ visual), a 40 x 40 x 10 mm
// cap welded on top (ASCII STL), a 20 mm glTF knob on the cap, and a COLLADA
// camera that is skipped.
static const char* kMeshBot = R"(<robot name="meshbot">
  <link name="base">
    <inertial>
      <origin xyz="0.05 0 0.02"/>
      <mass value="1"/>
      <inertia ixx="4.33e-4" iyy="9.67e-4" izz="1.13e-3"/>
    </inertial>
    <visual><geometry><mesh filename="package://mesh_pkg/meshes/base.obj" scale="0.001 0.001 0.001"/></geometry></visual>
    <collision><geometry><mesh filename="package://mesh_pkg/meshes/base.stl" scale="0.001 0.001 0.001"/></geometry></collision>
  </link>
  <link name="cap">
    <inertial>
      <origin xyz="0 0 0.005"/>
      <mass value="0.1"/>
      <inertia ixx="1.4e-5" iyy="1.4e-5" izz="2.7e-5"/>
    </inertial>
    <visual><geometry><mesh filename="package://mesh_pkg/meshes/cap.stl" scale="0.001 0.001 0.001"/></geometry></visual>
    <collision><geometry><mesh filename="package://mesh_pkg/meshes/cap.stl" scale="0.001 0.001 0.001"/></geometry></collision>
  </link>
  <joint name="cap_joint" type="fixed"><parent link="base"/><child link="cap"/><origin xyz="0.05 0 0.04"/></joint>
  <link name="knob">
    <inertial><origin xyz="0 0 0.01"/><mass value="0.01"/><inertia ixx="6.7e-7" iyy="6.7e-7" izz="6.7e-7"/></inertial>
    <visual><origin xyz="0 0 0.01"/><geometry><mesh filename="package://mesh_pkg/meshes/knob.gltf" scale="0.02 0.02 0.02"/></geometry></visual>
    <collision><origin xyz="0 0 0.01"/><geometry><mesh filename="package://mesh_pkg/meshes/knob.gltf" scale="0.02 0.02 0.02"/></geometry></collision>
  </link>
  <joint name="knob_joint" type="fixed"><parent link="cap"/><child link="knob"/><origin xyz="0 0 0.01"/></joint>
  <link name="camera">
    <visual><geometry><mesh filename="package://mesh_pkg/meshes/camera.dae"/></geometry></visual>
  </link>
  <joint name="camera_joint" type="fixed"><parent link="base"/><child link="camera"/><origin xyz="0.1 0 0.02"/></joint>
</robot>
)";

static void TestUrdfMeshes()
{
    std::cout << "TestUrdfMeshes\n";
    std::filesystem::remove_all(UrdfDir());
    // The URDF sits in the package's urdf/ folder, as in a ROS workspace; package:// finds the package above it.
    const std::filesystem::path package = UrdfDir() / "mesh_pkg";
    const std::filesystem::path meshes = package / "meshes";
    WriteFile(meshes / "base.stl", BinaryStl(BoxTriangles({0.0f, -30.0f, 0.0f}, {100.0f, 30.0f, 40.0f})));
    WriteFile(meshes / "base.obj", kBoxObj);
    WriteFile(meshes / "cap.stl", AsciiStl(BoxTriangles({-20.0f, -20.0f, 0.0f}, {20.0f, 20.0f, 10.0f})));
    std::string error;
    CHECK(WritePrimitiveGltf(meshes / "knob.gltf", PrimitiveShape::Cube, {0.8f, 0.1f, 0.1f, 1.0f}, 0.5f, &error),
          "the knob's glTF is written: " + error);
    WriteFile(package / "urdf" / "meshbot.urdf", kMeshBot);
    // The editor mounts the project's assets; the collider's model path resolves through that mount.
    Vfs::Get().Mount("game:", UrdfDir());

    Physics::UrdfImportOptions options;
    options.Position = {0.0f, 0.2f, 0.0f};
    options.ModelFolder = UrdfDir() / "Models";
    options.AssetRoot = UrdfDir();
    for (const bool device : {true, false})
    {
        g_StubHasDevice = device;
        const std::string with = device ? " (with a device)" : " (with no device)";
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = 240.0f;
        MakeFloor(scene);
        Entity root = Physics::ImportUrdf(*scene, package / "urdf" / "meshbot.urdf", options, error);
        CHECK(root, "the mesh robot imports through package://" + with + ": " + error);
        if (!root)
            continue;
        Entity base = ChildNamed(scene, root, "base");
        Entity cap = ChildNamed(scene, root, "cap");
        Entity knob = ChildNamed(scene, root, "knob");
        Entity camera = base ? ChildNamed(scene, base, "camera") : Entity{};
        if (!base || !cap || !knob || !camera)
        {
            CHECK(false, "every link of the mesh robot is an entity");
            continue;
        }

        const auto* collider = base.TryGetComponent<MeshCollider3DComponent>();
        CHECK(collider != nullptr && collider->ModelPath == "Models/meshbot/base_collision.gltf" && collider->Convex &&
                  collider->Friction == 1.0f && std::filesystem::is_regular_file(UrdfDir() / collider->ModelPath),
              "a mesh collision is a convex mesh collider on the dynamic link, its own model written beside the "
              "visuals");
        CHECK(Near(base.GetComponent<RigidBody3DComponent>().CenterOfMassOffset, glm::vec3(0.0f), 1e-3f) &&
                  Near(cap.GetComponent<RigidBody3DComponent>().CenterOfMassOffset, glm::vec3(0.0f), 1e-3f),
              "the centres of mass sit where <inertial> puts them, at the middle of each hull");
        CHECK(cap.GetComponent<MeshCollider3DComponent>().ModelPath == "Models/meshbot/cap_collision.gltf" &&
                  knob.HasComponent<MeshCollider3DComponent>(),
              "ASCII STL and glTF collisions become mesh colliders too");

        Entity look = ChildNamed(scene, base, "base visual");
        const auto* model = look ? look.TryGetComponent<Model3DComponent>() : nullptr;
        if (model != nullptr && model->IsLoaded)
        {
            // Flat: a box corner is a vertex of each of its three faces, with that face's normal. The loader
            // merges the corners a face's two triangles share, so 24 remain of the 36 written; smooth would be 8.
            const RD3d::Primitive& primitive = model->ModelData->GetGeometry()[0].primitive[0];
            const auto [low, high] = BoundsOf(*model);
            CHECK(model->ModelPath == "Models/meshbot/base.gltf" && primitive.indices.size() == 36 &&
                      primitive.vertices.size() == 24 && Near(low, {0.0f, 0.0f, -0.03f}) &&
                      Near(high, {0.1f, 0.04f, 0.03f}),
                  "the OBJ's six quads are twelve flat triangles, in metres, URDF z up along Y");
        }
        else
        {
            CHECK(false, "the OBJ visual is written as a glTF that loads");
        }
        Entity knobLook = ChildNamed(scene, knob, "knob visual");
        CHECK(knobLook && knobLook.GetComponent<Model3DComponent>().ModelPath == "mesh_pkg/meshes/knob.gltf" &&
                  Near(knobLook.GetComponent<TransformComponent>().Scale, glm::vec3(0.02f)),
              "a glTF visual is drawn from its own file, scaled by the entity");
        CHECK(ChildNamed(scene, cap, "cap visual") && !ChildNamed(scene, camera, "camera visual"),
              "an ASCII STL visual is imported; a COLLADA one is skipped");

        // Dropped from 20 cm, the base comes to rest on its bottom face: its origin, a corner of the mesh, on the
        // floor, where a box centred on the origin would leave it 2 cm up.
        scene->OnRuntimeStart();
        CHECK(base.GetComponent<RigidBody3DComponent>().RuntimeBodyID != 0xFFFFFFFF &&
                  knob.GetComponent<RigidBody3DComponent>().RuntimeBodyID != 0xFFFFFFFF,
              "Play builds the colliders from their models" + with);
        for (int i = 0; i < 480; ++i)
            scene->StepSimulation();
        const glm::vec3 at = WorldPositionOf(scene, base);
        const glm::vec3 capAt = WorldPositionOf(scene, cap);
        const glm::vec3 knobAt = WorldPositionOf(scene, knob);
        std::cout << "  base at " << at.y << ", cap at " << capAt.y << ", knob at " << knobAt.y << with << "\n";
        CHECK(std::abs(at.y) < 0.005f && std::abs(capAt.y - 0.04f) < 0.005f && std::abs(knobAt.y - 0.05f) < 0.005f &&
                  std::abs(UpOf(base).y - 1.0f) < 1e-3f,
              "the base rests flat on its mesh's bottom face, the cap and the knob stacked on it" + with);
        scene->OnRuntimeStop();
    }
    g_StubHasDevice = true;

    // A bolted stand: a massless link that collides with triangles, its mesh named by file:// and its visual
    // by a path relative to the URDF.
    {
        const std::string stand = R"(<robot name="stand">
  <link name="world"/>
  <link name="stand">
    <visual><geometry><mesh filename="../meshes/base.obj" scale="0.001 0.001 0.001"/></geometry></visual>
    <collision><geometry><mesh filename="file://)" +
                                  (meshes / "base.stl").generic_string() +
                                  R"(" scale="0.001 0.001 0.001"/></geometry></collision>
  </link>
  <joint name="bolt" type="fixed"><parent link="world"/><child link="stand"/></joint>
</robot>
)";
        WriteFile(package / "urdf" / "stand.urdf", stand);
        auto scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().TickRate = 240.0f;
        Physics::UrdfImportOptions onFloor = options;
        onFloor.Position = glm::vec3(0.0f);
        Entity root = Physics::ImportUrdf(*scene, package / "urdf" / "stand.urdf", onFloor, error);
        Entity link = root ? ChildNamed(scene, root, "stand") : Entity{};
        const auto* collider = link ? link.TryGetComponent<MeshCollider3DComponent>() : nullptr;
        CHECK(collider != nullptr && !collider->Convex &&
                  link.GetComponent<RigidBody3DComponent>().Type == RigidBody3DComponent::BodyType::Static &&
                  ChildNamed(scene, link, "stand visual"),
              "file:// and relative mesh paths resolve; a static link collides with the triangles themselves: " +
                  error);
        Entity ball = MakeBody(scene, "Ball", {0.05f, 0.3f, 0.0f}, 0.01f);
        scene->OnRuntimeStart();
        for (int i = 0; i < 480; ++i)
            scene->StepSimulation();
        const float y = WorldPositionOf(scene, ball).y;
        std::cout << "  ball on the stand at " << y << "\n";
        CHECK(std::abs(y - 0.05f) < 0.005f, "a ball dropped on the stand rests on its top face, 4 cm up");
        scene->OnRuntimeStop();
    }

    // A broken mesh refuses the robot with the URDF's line, the file and where in it.
    struct Bad
    {
        const char* what;
        const char* file;
        std::string bytes;
        std::string error;
    };
    std::string truncated = BinaryStl(BoxTriangles(glm::vec3(0.0f), glm::vec3(1.0f)));
    truncated.resize(84 + 50 * 2 - 10);
    const Bad bad[] = {
        {"an ASCII facet with two corners", "two.stl",
         "solid s\nfacet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\nendloop\nendfacet\nendsolid s\n",
         "line 2: mesh 'two.stl': line 6: expected 'vertex', found 'endloop'"},
        {"a binary STL cut short", "cut.stl", truncated,
         "mesh 'cut.stl': offset 80: 12 triangles need 684 bytes, the file has 174"},
        {"an OBJ face naming a missing vertex", "hole.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 4\n",
         "mesh 'hole.obj': line 4: corner '4' names a vertex that is not defined (3 so far)"},
        {"an OBJ vertex that is not a number", "nan.obj", "v 0 0 0\nv 1 zero 0\n",
         "mesh 'nan.obj': line 2: a vertex needs three finite numbers"},
        {"an OBJ with no faces", "empty.obj", "v 0 0 0\n", "mesh 'empty.obj': line 1: the file has no faces"},
    };
    for (const Bad& b : bad)
    {
        WriteFile(meshes / b.file, b.bytes);
        const std::string urdf = std::string("<robot name='r'>\n<link name='a'><visual><geometry><mesh "
                                             "filename='package://mesh_pkg/meshes/") +
                                 b.file + "'/></geometry></visual></link></robot>";
        WriteFile(package / "urdf" / "bad.urdf", urdf);
        auto scene = CreateRef<Scene>();
        const Entity root = Physics::ImportUrdf(*scene, package / "urdf" / "bad.urdf", options, error);
        const bool refused = !root && error.find(b.error) != std::string::npos && scene->GetRootEntities().empty();
        if (!refused)
            std::cout << "  error was: " << error << "\n";
        CHECK(refused, std::string("refused: ") + b.what);
    }
    const std::pair<const char*, const char*> unresolved[] = {
        {"package://no_pkg/meshes/base.stl", "the package of mesh 'package://no_pkg/meshes/base.stl' is not found"},
        {"package://mesh_pkg/meshes/gone.stl", "mesh 'package://mesh_pkg/meshes/gone.stl' is not found at"},
    };
    for (const auto& [filename, message] : unresolved)
    {
        WriteFile(package / "urdf" / "bad.urdf", std::string("<robot name='r'><link name='a'><collision><geometry>"
                                                             "<mesh filename='") +
                                                     filename + "'/></geometry></collision></link></robot>");
        auto scene = CreateRef<Scene>();
        const bool refused = !Physics::ImportUrdf(*scene, package / "urdf" / "bad.urdf", options, error) &&
                             error.find(message) != std::string::npos;
        if (!refused)
            std::cout << "  error was: " << error << "\n";
        CHECK(refused, std::string("refused: ") + filename);
    }
    std::filesystem::remove_all(UrdfDir());
}

// A puck on a planar joint across URDF z: free to slide on the engine's XZ plane, held at its height against
// gravity, and kept from turning.
static void TestUrdfPlanarJoint()
{
    std::cout << "TestUrdfPlanarJoint\n";
    const std::filesystem::path table = WriteUrdf("table.urdf", R"(<robot name="table">
  <link name="world"/>
  <link name="puck">
    <inertial><mass value="1"/><inertia ixx="0.01" iyy="0.01" izz="0.01"/></inertial>
    <collision><geometry><box size="0.2 0.2 0.05"/></geometry></collision>
  </link>
  <joint name="glide" type="planar">
    <parent link="world"/><child link="puck"/>
    <origin xyz="0 0 0.5"/>
    <axis xyz="0 0 1"/>
  </joint>
</robot>
)");
    auto scene = CreateRef<Scene>();
    scene->GetPhysicsSettings().TickRate = 240.0f;
    std::string error;
    Entity root = Physics::ImportUrdf(*scene, table, {}, error);
    Entity puck = root ? ChildNamed(scene, root, "puck") : Entity{};
    const auto* joint = puck ? puck.TryGetComponent<Joint3DComponent>() : nullptr;
    CHECK(joint != nullptr && joint->Type == Joint3DComponent::JointType::Planar && joint->ConnectedEntity == 0 &&
              Near(joint->Axis, {0.0f, 1.0f, 0.0f}),
          "a planar joint is a Planar joint to the world across the converted axis: " + error);
    if (joint == nullptr)
        return;

    // One second of 2 N along X and -1 N along Z moves 1 kg 1 m and 0.5 m; the push up and the twist do nothing.
    scene->OnRuntimeStart();
    const auto id = static_cast<u32>(static_cast<entt::entity>(puck));
    for (int i = 0; i < 240; ++i)
    {
        Physics::AddForce(*scene, id, {2.0f, 30.0f, -1.0f});
        Physics::AddTorque(*scene, id, {0.1f, 0.2f, 0.3f});
        scene->StepSimulation();
    }
    const glm::vec3 at = WorldPositionOf(scene, puck);
    const glm::vec3 rotation = puck.GetComponent<TransformComponent>().Rotation;
    std::cout << "  puck at (" << at.x << ", " << at.y << ", " << at.z << "), turned " << glm::length(rotation)
              << " rad\n";
    CHECK(std::abs(at.x - 1.0f) < 0.02f && std::abs(at.z + 0.5f) < 0.02f,
          "a push slides the puck along both axes of the plane");
    CHECK(std::abs(at.y - 0.5f) < 1e-3f && glm::length(rotation) < 1e-3f,
          "it does not leave the plane, under gravity and a push, nor turn under a torque");
    scene->OnRuntimeStop();
    std::filesystem::remove_all(UrdfDir());
}

int main()
{
    Scene::GetEditorOverlays().LightIcons = false; // no texture loading in headless tests
    Physics::PhysicsSystem3D::Init();   // Jolt global registration (Factory/RegisterTypes)

    TestCreationAndIndex();
    TestSceneCameraClipPlanes();
    TestTerrain();
    TestStaleEntityHandles();
    TestUI();
    TestSequence();
    TestRobotJoints();
    TestColliderShapes();
    TestMassProperties();
    TestLidar();
    TestBodyControl();
    TestParentedBodies();
    TestHierarchy();
    TestRecursiveDestroy();
    TestScriptLifetime();
    TestRuntimePhysics();
    TestStaleRelationships();
    TestSimulationClock();
    TestFixedStepDeterminism();
    TestContactEvents();
    TestUrdfImport();
    TestUrdfMeshes();
    TestUrdfPlanarJoint();

    Physics::PhysicsSystem3D::Shutdown();

    if (g_failures == 0)
    {
        std::cout << "\nALL SCENE TESTS PASSED\n";
        return 0;
    }
    std::cout << "\n" << g_failures << " SCENE TEST(S) FAILED\n";
    return 1;
}
