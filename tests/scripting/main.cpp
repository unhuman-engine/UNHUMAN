// Scripting harness (docs/architecture/scripting.md).
//
// Runs the real ScriptEngine against a real Scene with no window, no device and
// no ImGui -- the property the robotics path depends on, and the only way the
// lifecycle, the error handling and hot reload are testable at all.
//
// What it checks: the sandbox (no io/os/package/debug, no load/dofile), the
// lifecycle hooks and the order they run in, `self` keeping its fields across
// frames, the entity API a script drives (transform, name, find, spawn,
// destroy), a controller loop that converges on a target, an error being logged
// and disabling one instance without touching the frame, a missing file, hot
// reload restarting an instance, `Enabled = false` pausing one, the script
// surviving a scene save/load round trip, `math.random` drawing from a seeded
// stream per instance, and spawned entities taking UUIDs derived from the seed,
// so a headless run repeats and resets exactly.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <lua.hpp>
#include <sstream>
#include <string>
#include <vector>
#include "UHE/AssetsManager/Project.h"
#include "UHE/Physics/PhysicsSystem3D.h"
#include "UHE/Scene/Components.h"
#include "UHE/Scene/Entity.h"
#include "UHE/Scene/Scene.h"
#include "UHE/Scene/SceneSerializer.h"
#include "UHE/Scripting/ScriptEngine.h"
#include "UHE/Sim/SimSession.h"

using namespace UHE;

namespace UHE
{
extern bool g_StubHasDevice; // tests/scene/stubs.cpp
}

namespace
{
int g_failures = 0;

void check(bool condition, const std::string& what)
{
    if (condition)
    {
        std::cout << "  ok   - " << what << '\n';
    }
    else
    {
        std::cout << "  FAIL - " << what << '\n';
        ++g_failures;
    }
}

void section(const std::string& name)
{
    std::cout << "\n[ " << name << " ]\n";
}

std::filesystem::path g_ScriptDir;

/// Writes a script and returns its path. The harness owns its own directory: a
/// test must never edit the project's scripts.
std::string WriteScript(const std::string& name, const std::string& source)
{
    const std::filesystem::path path = g_ScriptDir / name;
    std::ofstream file(path, std::ios::trunc);
    file << source;
    file.close();
    return path.string();
}

glm::vec3 PositionOf(Scene& scene, const std::string& name)
{
    auto view = scene.GetRegistry().view<TagComponent>();
    for (const entt::entity handle : view)
    {
        if (view.get<TagComponent>(handle).Tag == name)
        {
            Entity entity{handle, &scene};
            if (entity.HasComponent<TransformComponent>())
            {
                return entity.GetComponent<TransformComponent>().Translation;
            }
        }
    }
    return {NAN, NAN, NAN};
}

bool HasEntity(Scene& scene, const std::string& name)
{
    auto view = scene.GetRegistry().view<TagComponent>();
    for (const entt::entity handle : view)
    {
        if (view.get<TagComponent>(handle).Tag == name)
        {
            return true;
        }
    }
    return false;
}

/// Starts a scene the way play mode does, then steps it like a runtime frame.
void Start(Scene& scene)
{
    scene.OnRuntimeStart();
    ScriptEngine::Get().OnSceneStart(scene);
}

/// Runs `times` frames of `dt`, each exactly one simulation tick of `dt`: the
/// harness is a headless driver, so it sets the tick to the step it wants
/// instead of feeding frames to the default 120 Hz clock.
void Step(Scene& scene, float dt, int times = 1)
{
    scene.GetSimulationClock().SetFixedStep(dt);
    for (int i = 0; i < times; ++i)
    {
        scene.OnUpdateRuntimeSimulation(Timestep(dt));
    }
}

Entity SpawnScripted(Scene& scene, const std::string& name, const std::string& scriptPath)
{
    Entity entity = scene.CreateEntity(name);
    auto& script = entity.AddComponent<ScriptComponent>();
    script.ScriptPath = scriptPath;
    return entity;
}
} // namespace

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    g_ScriptDir = std::filesystem::temp_directory_path() / "uhe-scripting-test";
    std::error_code ec;
    std::filesystem::remove_all(g_ScriptDir, ec);
    std::filesystem::create_directories(g_ScriptDir, ec);

    // Jolt's global registration, without which creating a scene's physics world
    // walks into an unregistered allocator. Same call the scene harness makes.
    Physics::PhysicsSystem3D::Init();

    ScriptEngine& engine = ScriptEngine::Get();
    engine.Init();

    section("sandbox");
    {
        check(engine.IsInitialized(), "the engine initializes");
        check(engine.State() != nullptr, "and exposes its VM");

        // The libraries a script must not have.
        check(engine.Run("assert(io == nil)", "sandbox"), "io is not reachable");
        check(engine.Run("assert(os == nil)", "sandbox"), "os is not reachable");
        check(engine.Run("assert(package == nil)", "sandbox"), "package is not reachable");
        check(engine.Run("assert(debug == nil)", "sandbox"), "debug is not reachable");
        check(engine.Run("assert(load == nil and loadfile == nil and dofile == nil and require == nil)", "sandbox"),
              "code loading is not reachable");

        // The libraries it does have.
        check(engine.Run("assert(math.floor(2.7) == 2)", "sandbox"), "math works");
        check(engine.Run("assert(string.upper('a') == 'A')", "sandbox"), "string works");
        check(engine.Run("assert(#table.concat({'a','b'}) == 2)", "sandbox"), "table works");
        check(engine.Run("assert(Log ~= nil and Input ~= nil)", "sandbox"), "the engine API is bound");
    }

    section("chunks and errors");
    {
        check(engine.Run("local x = 1 + 1", "good_chunk"), "a good chunk runs");
        check(!engine.Run("error('boom')", "bad_chunk"), "a failing chunk reports failure");
        check(engine.LastError().find("bad_chunk") != std::string::npos, "the error names the chunk it came from");
        check(engine.LastError().find("boom") != std::string::npos, "and carries the message");
        check(!engine.RunFile(g_ScriptDir.string() + "/does-not-exist.lua"), "a missing file reports failure");
        check(!engine.LastError().empty(), "and says why");
    }

    section("lifecycle");
    {
        const std::string script = WriteScript("lifecycle.lua", R"(
-- OnCreate runs once; the reset to the origin is what proves it did not run again.
function OnCreate(self)
    self.speed = 2.0
    self:SetPosition(0, 0, 0)
end

function OnUpdate(self, dt)
    self.steps = (self.steps or 0) + 1
    self:Translate(self.speed * dt, 0, 0)
end

function OnDestroy(self)
    local marker = Find("Marker")
    if marker then marker:Translate(0, 1, 0) end
end
)");

        Scene scene;
        SpawnScripted(scene, "Mover", script);
        SpawnScripted(scene, "Marker", WriteScript("marker.lua", R"(
function OnUpdate(self, dt) end
)"));

        Start(scene);
        check(engine.InstanceCount() == 2, "both entities have an instance");

        Step(scene, 0.5f, 2);
        const glm::vec3 afterTwo = PositionOf(scene, "Mover");
        check(std::abs(afterTwo.x - 2.0f) < 1e-4f, "OnUpdate ran twice with dt: 2.0 speed * 0.5s * 2 steps");
        check(std::abs(afterTwo.y) < 1e-4f && std::abs(afterTwo.z) < 1e-4f, "and only moved on x");

        // `self` is the instance's own table, so a field written in OnCreate and
        // bumped in OnUpdate survives across frames.
        check(engine.ErroredInstanceCount() == 0, "nothing errored");

        const glm::vec3 markerBefore = PositionOf(scene, "Marker");
        Entity mover = scene.CreateEntity("Lookup");
        (void)mover;
        scene.DestroyEntity(
            [&]
            {
                auto view = scene.GetRegistry().view<TagComponent>();
                for (const entt::entity handle : view)
                {
                    if (view.get<TagComponent>(handle).Tag == "Mover")
                    {
                        return Entity{handle, &scene};
                    }
                }
                return Entity{};
            }());

        const glm::vec3 markerAfter = PositionOf(scene, "Marker");
        check(std::abs(markerAfter.y - (markerBefore.y + 1.0f)) < 1e-4f, "OnDestroy ran when the entity was destroyed");
        check(engine.InstanceCount() == 1, "the destroyed entity's instance was released");
        check(HasEntity(scene, "Lookup"), "the scene still has its other entities");
    }

    section("entity API");
    {
        const std::string script = WriteScript("api.lua", R"(
function OnCreate(self)
    self:SetName("Renamed")
    self:SetScale(2, 2, 2)
    self:SetRotation(0, 1.5707963, 0)
    local child = Spawn("Child")
    if child then child:SetPosition(5, 0, 0) end
    self.id = self:GetID()
    self.valid = self:IsValid()
end

function OnUpdate(self, dt)
    local found = Find("Child")
    if found then
        self.childX = found:GetPosition().x
    end
    self.name = self:GetName()
    self.scale = self:GetScale().x
    self.mass = self:HasRigidBody()
end
)");

        Scene scene;
        Entity entity = SpawnScripted(scene, "Api", script);
        Start(scene);
        Step(scene, 0.1f, 2);

        check(entity.GetComponent<TagComponent>().Tag == "Renamed", "SetName reached the tag");
        check(std::abs(entity.GetComponent<TransformComponent>().Scale.x - 2.0f) < 1e-4f,
              "SetScale reached the transform");
        check(HasEntity(scene, "Child"), "Spawn created an entity");
        check(std::abs(PositionOf(scene, "Child").x - 5.0f) < 1e-4f, "and the script positioned it");
        check(entity.GetComponent<IDComponent>().ID != 0 && engine.ErroredInstanceCount() == 0,
              "GetID answered with a value a Lua integer can hold");
        check(engine.ErroredInstanceCount() == 0, "nothing errored");
        check(engine.InstanceCount() == 1, "the spawned entity has no script of its own");
    }

    section("game UI");
    {
        // A button whose OnClick updates a label and a gauge, the way a game
        // or a simulation dashboard reacts to its UI.
        const std::string script = WriteScript("ui.lua", R"(
function OnCreate(self)
    self.count = 0
end

function OnClick(self)
    self.count = self.count + 1
    local label = Find("Label")
    if label then label:SetText("Clicked " .. self.count) end
    local gauge = Find("Gauge")
    if gauge then gauge:SetValue(gauge:GetValue() + 0.25) end
    if self.count == 2 then Find("Label"):SetVisible(false) end
    self:SetColor(1, 0, 0)
end
)");

        Scene scene;
        Entity button = SpawnScripted(scene, "Button", script);
        auto& rect = button.AddComponent<UIRectComponent>();
        rect.Size = {100.0f, 40.0f}; // centred: 350..450 x 280..320 on an 800 x 600 screen
        button.AddComponent<UIImageComponent>();
        auto& buttonState = button.AddComponent<UIButtonComponent>();
        Entity label = scene.CreateEntity("Label");
        label.AddComponent<UIRectComponent>();
        label.AddComponent<UITextComponent>().Text = "Idle";
        Entity gauge = scene.CreateEntity("Gauge");
        gauge.AddComponent<UIRectComponent>();
        gauge.AddComponent<UIProgressBarComponent>().Value = 0.25f;
        Start(scene);
        Step(scene, 0.1f, 1); // OnCreate

        const auto click = [&]
        {
            UI::Pointer pointer;
            pointer.Active = true;
            pointer.Position = {400.0f, 300.0f};
            pointer.Down = pointer.Pressed = true;
            scene.UpdateUI({800.0f, 600.0f}, pointer);
            pointer.Down = pointer.Pressed = false;
            pointer.Released = true;
            scene.UpdateUI({800.0f, 600.0f}, pointer);
        };
        scene.GetRenderSettings().UI.ScaleWithScreen = false;
        click();
        check(label.GetComponent<UITextComponent>().Text == "Clicked 1", "OnClick ran and SetText reached the label");
        check(std::abs(gauge.GetComponent<UIProgressBarComponent>().Value - 0.5f) < 1e-5f,
              "GetValue and SetValue reached the gauge");
        check(buttonState.NormalColor == glm::vec4(1.0f, 0.0f, 0.0f, 1.0f), "SetColor on a button sets its colour");
        click();
        check(!label.GetComponent<UIRectComponent>().Visible && buttonState.Clicks == 2,
              "a second click: SetVisible hid the label");
        check(engine.ErroredInstanceCount() == 0, "nothing errored");
    }

    section("sequencer");
    {
        // A door that a sequence opens, with events the script answers.
        const std::string script = WriteScript("sequence.lua", R"(
function OnCreate(self)
    self.heard = ""
end

function OnSequenceEvent(self, name)
    self.heard = self.heard .. name .. ";"
    if name == "opened" then
        Find("Label"):SetText(self.heard .. string.format("%.1f", self:GetSequenceTime()))
        self:PauseSequence()
    end
end
)");
        const std::string path = (g_ScriptDir / "sequence.unhuman").string();
        {
            Ref<Scene> source = CreateRef<Scene>();
            Entity door = source->CreateEntity("Door");
            Entity director = SpawnScripted(*source, "Director", script);
            source->CreateEntity("Label").AddComponent<UITextComponent>();
            auto& sequencer = director.AddComponent<SequencerComponent>();
            sequencer.Data.Duration = 2.0f;
            SequenceTrack slide;
            slide.Target = door.GetUUID();
            Sequence::SetKey(slide, 0.0f, glm::vec3(0.0f), SequenceInterp::Linear);
            Sequence::SetKey(slide, 1.0f, glm::vec3(0.0f, 3.0f, 0.0f), SequenceInterp::Linear);
            sequencer.Data.Tracks.push_back(slide);
            SequenceTrack events;
            events.Property = SequenceProperty::Event;
            for (const auto& [t, name] : {std::pair{0.25f, "moving"}, {1.0f, "opened"}})
            {
                SequenceKey key;
                key.Time = t;
                key.Event = name;
                events.Keys.push_back(key);
            }
            sequencer.Data.Tracks.push_back(events);
            SceneSerializer(source).Serialize(path);
        }

        Ref<Scene> loaded = CreateRef<Scene>();
        check(SceneSerializer(loaded).Deserialize(path), "a scene with a sequence loads");
        Entity door;
        Entity director;
        Entity label;
        for (auto handle : loaded->GetRegistry().view<TagComponent>())
        {
            const std::string& tag = loaded->GetRegistry().get<TagComponent>(handle).Tag;
            Entity entity{handle, loaded.get()};
            if (tag == "Door")
                door = entity;
            else if (tag == "Director")
                director = entity;
            else if (tag == "Label")
                label = entity;
        }
        auto* sequencer = director.TryGetComponent<SequencerComponent>();
        check(sequencer != nullptr && sequencer->Data.Tracks.size() == 2 &&
                  sequencer->Data.Tracks[0].Target == door.GetUUID() && sequencer->Data.Tracks[1].Keys.size() == 2 &&
                  sequencer->Data.Tracks[1].Keys[1].Event == "opened",
              "tracks, targets, keys and events survive save and load");

        // 1/8 s steps add up exactly, so the playhead lands on the key at 1 s.
        Start(*loaded);
        Step(*loaded, 0.125f, 1); // OnCreate
        Step(*loaded, 0.125f, 3);
        const float y = door.GetComponent<TransformComponent>().Translation.y;
        check(std::abs(y - 1.5f) < 1e-4f, "playing from Play start moves the door along its track");
        Step(*loaded, 0.125f, 10);
        check(label.GetComponent<UITextComponent>().Text == "moving;opened;1.0",
              "OnSequenceEvent heard both events in order, and the script read the time");
        check(sequencer->Time == 1.0f && !sequencer->Playing, "PauseSequence from the event stopped it there");
        // StopSequence rewinds and poses the start; PlaySequence plays again.
        ScriptEngine::Get().OnSceneStop(*loaded);
        check(engine.ErroredInstanceCount() == 0, "nothing errored");
    }

    section("robot joints and sensors from a script");
    {
        // A wheel on a hinge above a floor: the controller spins it with a
        // velocity motor, reads its encoder and IMU, and ranges the floor.
        const std::string script = WriteScript("robot.lua", R"(
function OnCreate(self)
    self.ticks = 0
end

function OnUpdate(self, dt)
    self.ticks = self.ticks + 1
    if self.ticks == 1 then
        self:SetJointMotor("velocity", 2.0, 30.0)
    end
    if self.ticks == 240 then
        local accel, gyro = self:GetIMU()
        local range, hit = self:Raycast(0, -1, 0, 20)
        local scan = self:Scan({beams = 8, channels = 2, minElevation = -math.pi / 2, maxRange = 10})
        Find("Report"):SetText(string.format("%.2f %.2f %.2f %.2f %s %d %.2f %.2f %s", self:GetJointVelocity(),
                                             gyro.y, accel.y, range or -1, hit and hit:GetName() or "none", #scan,
                                             scan[1], scan[16], tostring(self:Scan({beams = 0}))))
    end
end
)");
        const std::string path = (g_ScriptDir / "robot.unhuman").string();
        {
            Ref<Scene> source = CreateRef<Scene>();
            source->GetPhysicsSettings().TickRate = 240.0f;
            source->GetPhysicsSettings().CollisionSteps = 2;
            Entity floor = source->CreateEntity("Floor");
            floor.GetComponent<TransformComponent>().Translation = {0.0f, -0.5f, 0.0f};
            floor.AddComponent<RigidBody3DComponent>();
            floor.AddComponent<BoxCollider3DComponent>().HalfExtent = {5.0f, 0.5f, 5.0f};
            Entity wheel = SpawnScripted(*source, "Wheel", script);
            wheel.GetComponent<TransformComponent>().Translation = {0.0f, 3.0f, 0.0f};
            auto& rb = wheel.AddComponent<RigidBody3DComponent>();
            rb.Type = RigidBody3DComponent::BodyType::Dynamic;
            rb.AngularDamping = 0.0f;
            wheel.AddComponent<SphereCollider3DComponent>().Radius = 0.25f;
            auto& axle = wheel.AddComponent<Joint3DComponent>();
            axle.Type = Joint3DComponent::JointType::Hinge;
            axle.Axis = {0.0f, 1.0f, 0.0f};
            source->CreateEntity("Report").AddComponent<UITextComponent>();
            SceneSerializer(source).Serialize(path);
        }
        Ref<Scene> loaded = CreateRef<Scene>();
        check(SceneSerializer(loaded).Deserialize(path), "a robot scene loads");
        check(loaded->GetPhysicsSettings().TickRate == 240.0f && loaded->GetPhysicsSettings().CollisionSteps == 2,
              "the scene's physics settings survive save and load");
        Entity report;
        for (auto handle : loaded->GetRegistry().view<TagComponent>())
            if (loaded->GetRegistry().get<TagComponent>(handle).Tag == "Report")
                report = Entity{handle, loaded.get()};
        Start(*loaded);
        Step(*loaded, 1.0f / 240.0f, 241);
        const std::string text = report.GetComponent<UITextComponent>().Text;
        std::cout << "  controller reported: " << text << "\n";
        float speed = 0, gyroY = 0, accelY = 0, range = 0, scanDown = 0, scanLevel = 0;
        int scanCount = 0;
        std::string hit, emptyScan;
        std::istringstream fields(text);
        const bool parsed = static_cast<bool>(fields >> speed >> gyroY >> accelY >> range >> hit >> scanCount >>
                                              scanDown >> scanLevel >> emptyScan);
        check(parsed && std::abs(speed - 2.0f) < 0.05f && std::abs(gyroY - 2.0f) < 0.05f,
              "SetJointMotor spun the wheel to 2 rad/s; the encoder and the gyro both read it");
        check(parsed && std::abs(accelY - 9.81f) < 0.05f, "the IMU on a body held still reads +9.81 m/s^2 up");
        check(parsed && std::abs(range - 3.0f) < 0.01f && hit == "Floor",
              "Raycast down from the wheel ranges the floor at 3 m and names it");
        check(parsed && scanCount == 16 && std::abs(scanDown - 3.0f) < 0.01f && std::abs(scanLevel - 10.0f) < 1e-4f,
              "Scan returns beams * channels ranges, the lowest channel first: the floor below, nothing level");
        check(parsed && emptyScan == "nil", "a scan with no beams is nil, not an error");
        ScriptEngine::Get().OnSceneStop(*loaded);
        loaded->OnRuntimeStop();
        check(engine.ErroredInstanceCount() == 0, "nothing errored");
    }

    section("torque from a script");
    {
        // A ball of known inertia floating with no gravity: a constant torque
        // spins it up at tau / I, the way a flight controller turns a drone.
        const std::string script = WriteScript("torque.lua", R"(
function OnCreate(self)
    self.ticks = 0
end

function OnUpdate(self, dt)
    self.ticks = self.ticks + 1
    if self.ticks <= 120 then
        self:ApplyTorque(0, 0.5, 0)
    elseif self.ticks == 121 and self:HasRigidBody() then
        local spin = self:GetAngularVelocity()
        Find("Report"):SetText(string.format("%.4f %.4f %.4f", spin.x, spin.y, spin.z))
    end
end
)");
        Ref<Scene> scene = CreateRef<Scene>();
        scene->GetPhysicsSettings().Gravity = {0.0f, 0.0f, 0.0f};
        Entity ball = SpawnScripted(*scene, "Ball", script);
        auto& rb = ball.AddComponent<RigidBody3DComponent>();
        rb.Type = RigidBody3DComponent::BodyType::Dynamic;
        rb.Mass = 1.0f;
        rb.AngularDamping = 0.0f;
        ball.AddComponent<SphereCollider3DComponent>().Radius = 0.5f;
        SpawnScripted(*scene, "Marker", script); // no body: ApplyTorque does nothing
        Entity report = scene->CreateEntity("Report");
        report.AddComponent<UITextComponent>();

        Start(*scene);
        Step(*scene, 1.0f / 120.0f, 122);
        const std::string text = report.GetComponent<UITextComponent>().Text;
        std::cout << "  spin after 1 s: " << text << "\n";
        // A solid sphere: I = 2/5 m r^2 = 0.1 kg m^2, so one second of 0.5 N m is 5 rad/s.
        float x = NAN, y = NAN, z = NAN;
        std::istringstream fields(text);
        const bool parsed = static_cast<bool>(fields >> x >> y >> z);
        check(parsed && std::abs(y - 5.0f) < 0.05f && std::abs(x) < 1e-3f && std::abs(z) < 1e-3f,
              "ApplyTorque spins a body up at tau / I about the axis it names");
        check(PositionOf(*scene, "Ball") == glm::vec3(0.0f), "a torque alone does not move the body");
        ScriptEngine::Get().OnSceneStop(*scene);
        scene->OnRuntimeStop();
        check(engine.ErroredInstanceCount() == 0, "the call on an entity without a body did not error");
    }

    section("moving a body from a script");
    {
        // A box resting on the floor is put 4 m up: the body goes with it,
        // instead of the next tick snapping the entity back to the floor.
        const std::string script = WriteScript("lift.lua", R"(
function OnCreate(self)
    self.ticks = 0
end

function OnUpdate(self, dt)
    self.ticks = self.ticks + 1
    if self.ticks == 120 then
        self:SetPosition(1, 4, 0)
    elseif self.ticks == 122 then
        local at = self:GetPosition()
        Find("Report"):SetText(string.format("%.3f %.3f", at.x, at.y))
    end
end
)");
        Ref<Scene> scene = CreateRef<Scene>();
        Entity floor = scene->CreateEntity("Floor");
        floor.GetComponent<TransformComponent>().Translation = {0.0f, -0.5f, 0.0f};
        floor.AddComponent<RigidBody3DComponent>();
        floor.AddComponent<BoxCollider3DComponent>().HalfExtent = {5.0f, 0.5f, 5.0f};
        Entity box = SpawnScripted(*scene, "Box", script);
        box.GetComponent<TransformComponent>().Translation = {0.0f, 0.5f, 0.0f};
        box.AddComponent<RigidBody3DComponent>().Type = RigidBody3DComponent::BodyType::Dynamic;
        box.AddComponent<BoxCollider3DComponent>();
        Entity report = scene->CreateEntity("Report");
        report.AddComponent<UITextComponent>();

        Start(*scene);
        Step(*scene, 1.0f / 120.0f, 123);
        const std::string text = report.GetComponent<UITextComponent>().Text;
        std::cout << "  two ticks after SetPosition: " << text << "\n";
        float x = NAN, y = NAN;
        std::istringstream fields(text);
        const bool parsed = static_cast<bool>(fields >> x >> y);
        check(parsed && std::abs(x - 1.0f) < 1e-3f && y > 3.9f && y < 4.0f,
              "SetPosition moves a resting body, which then falls from where it was put");
        ScriptEngine::Get().OnSceneStop(*scene);
        scene->OnRuntimeStop();

        // The same for a 2D body, which the tick reads back whether it moved or not.
        Ref<Scene> flat = CreateRef<Scene>();
        Entity ground = flat->CreateEntity("Ground");
        ground.GetComponent<TransformComponent>().Translation = {0.0f, -0.5f, 0.0f};
        ground.AddComponent<RigidBody2DComponent>();
        ground.AddComponent<BoxColliderComponent>().Size = {5.0f, 0.5f};
        Entity crate = SpawnScripted(*flat, "Crate", script);
        crate.GetComponent<TransformComponent>().Translation = {0.0f, 0.5f, 0.0f};
        crate.AddComponent<RigidBody2DComponent>().Type = RigidBody2DComponent::BodyType::Dynamic;
        crate.AddComponent<BoxColliderComponent>();
        Entity flatReport = flat->CreateEntity("Report");
        flatReport.AddComponent<UITextComponent>();
        Start(*flat);
        Step(*flat, 1.0f / 120.0f, 123);
        std::istringstream flatFields(flatReport.GetComponent<UITextComponent>().Text);
        const bool flatParsed = static_cast<bool>(flatFields >> x >> y);
        check(flatParsed && std::abs(x - 1.0f) < 1e-3f && y > 3.9f && y < 4.0f,
              "SetPosition moves a 2D body the same way");
        ScriptEngine::Get().OnSceneStop(*flat);
        flat->OnRuntimeStop();
    }

    section("contact hooks");
    {
        // Every hook appends a line to the report, from its own side of the contact.
        const std::string logHooks = R"(
local function log(line)
    local report = Find("Report")
    report:SetText(report:GetText() .. line .. ";")
end

function OnCollisionEnter(self, other, contact)
    log(string.format("%s enter %s %.2f %.1f %.0f", self:GetName(), other:GetName(), contact.normal.y,
                      contact.point.y, contact.speed))
end
function OnCollisionExit(self, other) log(self:GetName() .. " exit " .. other:GetName()) end
function OnTriggerEnter(self, other) log(self:GetName() .. " trigger-enter " .. other:GetName()) end
function OnTriggerExit(self, other) log(self:GetName() .. " trigger-exit " .. other:GetName()) end
)";
        const std::string logger = WriteScript("contacts.lua", logHooks);
        // Lands, rests, then is thrown up off the floor.
        const std::string thrown = WriteScript("thrown.lua", logHooks + R"(
function OnUpdate(self, dt)
    self.ticks = (self.ticks or 0) + 1
    if self.ticks == 200 then self:SetLinearVelocity(0, 8, 0) end
end
)");
        const std::string bomb = WriteScript("bomb.lua", R"(
function OnCollisionEnter(self, other, contact) error("boom on " .. other:GetName()) end
)");
        const std::string kamikaze = WriteScript("kamikaze.lua", R"(
function OnCollisionEnter(self, other, contact) self:Destroy() end
)");
        const std::string crusher = WriteScript("crusher.lua", logHooks + R"(
local enter = OnCollisionEnter
function OnCollisionEnter(self, other, contact)
    enter(self, other, contact)
    if other:GetName() == "Victim" then other:Destroy() end
end
)");

        Ref<Scene> scene = CreateRef<Scene>();
        const auto body = [&](const std::string& name, const std::string& script, glm::vec3 position,
                              RigidBody3DComponent::BodyType type, glm::vec3 halfExtent)
        {
            Entity entity = script.empty() ? scene->CreateEntity(name) : SpawnScripted(*scene, name, script);
            entity.GetComponent<TransformComponent>().Translation = position;
            entity.AddComponent<RigidBody3DComponent>().Type = type;
            entity.AddComponent<BoxCollider3DComponent>().HalfExtent = halfExtent;
            return entity;
        };
        using BodyType = RigidBody3DComponent::BodyType;
        body("Floor", logger, {0.0f, 0.0f, 0.0f}, BodyType::Static, {20.0f, 0.5f, 20.0f}); // top at 0.5
        body("Crate", thrown, {-4.0f, 3.0f, 0.0f}, BodyType::Dynamic, glm::vec3(0.5f));
        body("Bomb", bomb, {0.0f, 3.0f, 0.0f}, BodyType::Dynamic, glm::vec3(0.5f));
        body("Kamikaze", kamikaze, {4.0f, 3.0f, 0.0f}, BodyType::Dynamic, glm::vec3(0.5f));
        body("Victim", logger, {8.0f, 1.5f, 0.0f}, BodyType::Static, glm::vec3(0.5f));
        body("Crusher", crusher, {8.0f, 4.0f, 0.0f}, BodyType::Dynamic, glm::vec3(0.4f));
        body("Sensor", logger, {12.0f, 2.0f, 0.0f}, BodyType::Static, {1.0f, 0.25f, 1.0f})
            .GetComponent<RigidBody3DComponent>()
            .IsSensor = true;
        Entity ball = SpawnScripted(*scene, "Ball", logger);
        ball.GetComponent<TransformComponent>().Translation = {12.0f, 4.0f, 0.0f};
        ball.AddComponent<RigidBody3DComponent>().Type = BodyType::Dynamic;
        ball.AddComponent<SphereCollider3DComponent>().Radius = 0.25f;
        Entity report = scene->CreateEntity("Report");
        report.AddComponent<UITextComponent>().Text.clear();

        Start(*scene);
        Step(*scene, 1.0f / 120.0f, 240);
        const std::string text = report.GetComponent<UITextComponent>().Text;
        std::cout << "  hooks reported: " << text << "\n";
        std::vector<std::string> lines;
        std::istringstream split(text);
        for (std::string line; std::getline(split, line, ';');)
            lines.push_back(line);
        const auto count = [&](const std::string& line) { return std::count(lines.begin(), lines.end(), line); };
        const auto index = [&](const std::string& line)
        { return std::find(lines.begin(), lines.end(), line) - lines.begin(); };

        // A 2 m drop lands at sqrt(2 g h) = 6.3 m/s, on the floor's top face.
        check(count("Crate enter Floor 1.00 0.5 6") == 1 && count("Floor enter Crate -1.00 0.5 6") == 1,
              "OnCollisionEnter runs once on each side, naming the other; the normal points away from it");
        check(count("Crate exit Floor") == 1 && count("Floor exit Crate") == 1 &&
                  index("Crate exit Floor") > index("Crate enter Floor 1.00 0.5 6"),
              "OnCollisionExit runs once on each side when the crate is thrown off the floor");
        check(count("Ball trigger-enter Sensor") == 1 && count("Sensor trigger-enter Ball") == 1 &&
                  count("Ball trigger-exit Sensor") == 1 && count("Sensor trigger-exit Ball") == 1 &&
                  index("Ball trigger-exit Sensor") > index("Ball trigger-enter Sensor"),
              "a ball falling through a sensor gets OnTriggerEnter, then OnTriggerExit, on both sides");
        check(text.find("Sensor enter") == std::string::npos && text.find("Ball enter Sensor") == std::string::npos,
              "and no collision hooks with the sensor");
        check(count("Floor enter Bomb -1.00 0.5 6") == 1, "a hook that errors does not stop the other side's");
        check(engine.ErroredInstanceCount() == 1 && engine.LastError().find("OnCollisionEnter") != std::string::npos &&
                  engine.LastError().find("boom on Floor") != std::string::npos,
              "and disables only its own instance, with the hook named");
        check(!HasEntity(*scene, "Kamikaze") && text.find("Floor exit Kamikaze") == std::string::npos,
              "a hook that destroys its own entity is safe; the Exit naming it is skipped");
        check(!HasEntity(*scene, "Victim") && text.find("Floor enter Crusher") != std::string::npos,
              "a hook that destroys the other entity is safe, and the destroyer lands on the floor later");
        ScriptEngine::Get().OnSceneStop(*scene);
        scene->OnRuntimeStop();
    }

    section("headless session: a project's scene with no device");
    {
        // A project on disk, as the server opens one: a box falls onto a
        // floor under a script that counts its ticks, and a terrain with a
        // collider sits off to the side.
        g_StubHasDevice = false;
        const std::filesystem::path root = g_ScriptDir / "HeadlessProject";
        ProjectInfo project;
        std::string error;
        check(Project::Create(root, "Headless", project, &error), "a project is created: " + error);
        std::filesystem::create_directories(project.AssetPath / "Scripts");
        std::filesystem::create_directories(project.AssetPath / "Scenes");
        {
            std::ofstream script(project.AssetPath / "Scripts" / "Count.lua");
            script << "function OnCreate(self) self.ticks = 0 end\n"
                      "function OnUpdate(self, dt)\n"
                      "    self.ticks = self.ticks + 1\n"
                      "    Find('Report'):SetText(tostring(self.ticks))\n"
                      "end\n";
        }
        {
            Ref<Scene> source = CreateRef<Scene>();
            Entity floor = source->CreateEntity("Floor");
            floor.GetComponent<TransformComponent>().Translation = {0.0f, -0.5f, 0.0f};
            floor.AddComponent<RigidBody3DComponent>();
            floor.AddComponent<BoxCollider3DComponent>().HalfExtent = {5.0f, 0.5f, 5.0f};
            Entity box = source->CreateEntity("Box");
            box.GetComponent<TransformComponent>().Translation = {0.0f, 5.0f, 0.0f};
            box.GetComponent<TransformComponent>().Rotation = {0.3f, 0.2f, 0.1f};
            box.AddComponent<RigidBody3DComponent>().Type = RigidBody3DComponent::BodyType::Dynamic;
            box.AddComponent<BoxCollider3DComponent>();
            // Project-relative, so it resolves only through the mount the session makes.
            box.AddComponent<ScriptComponent>().ScriptPath = "Scripts/Count.lua";
            source->CreateEntity("Report").AddComponent<UITextComponent>();
            Entity terrain = source->CreateEntity("Terrain");
            terrain.GetComponent<TransformComponent>().Translation = {100.0f, 0.0f, 0.0f};
            auto& tc = terrain.AddComponent<TerrainComponent>();
            tc.Size = 16.0f;
            tc.Resolution = 16;
            tc.Collider = true;
            SceneSerializer(source).Serialize((project.AssetPath / "Scenes" / "Fall.unhuman").string());
        }
        project.StartScene = "Assets/Scenes/Fall.unhuman";
        check(Project::Save(project, &error), "its start scene is saved: " + error);

        const auto find = [](Scene& scene, const std::string& name)
        {
            for (auto handle : scene.GetRegistry().view<TagComponent>())
                if (scene.GetRegistry().get<TagComponent>(handle).Tag == name)
                    return Entity{handle, &scene};
            return Entity{};
        };

        u64 hash = 0;
        {
            std::unique_ptr<SimSession> session = SimSession::Open(project, {}, error);
            check(session != nullptr, "Open plays the start scene: " + error);
            if (session)
            {
                session->Step(240);
                Scene& scene = session->GetScene();
                check(session->GetTick() == 240 && std::abs(session->GetSimulatedSeconds() - 2.0) < 1e-6,
                      "240 ticks are two simulated seconds at the default 120 Hz");
                // OnCreate takes the first tick, OnUpdate every one after it.
                check(find(scene, "Report").GetComponent<UITextComponent>().Text == "239",
                      "the script ran every tick, found through the project mount");
                const float y = find(scene, "Box").GetComponent<TransformComponent>().Translation.y;
                check(y > 0.3f && y < 1.0f, "the box fell onto the floor");
                const auto& terrain = find(scene, "Terrain").GetComponent<TerrainComponent>();
                check(terrain.Heights != nullptr && terrain.Mesh == nullptr,
                      "with no device a terrain builds its collider heights and no mesh");
                hash = session->GetStateHash();
            }
        }
        {
            // Stepped in other chunks: a tick is a tick however the caller groups them.
            std::unique_ptr<SimSession> session = SimSession::Open(project, "Assets/Scenes/Fall.unhuman", error);
            check(session != nullptr, "Open plays a scene named relative to the project");
            if (session)
            {
                for (int i = 0; i < 100; ++i)
                    session->Step();
                // Mid-fall: a state that differs from the one after 240 ticks.
                const u64 midway = session->GetStateHash();
                session->Step(140);
                check(session->GetStateHash() == hash, "the same ticks in other chunks give the same state hash");
                check(midway != hash, "and a different state gives a different hash");
            }
        }
        {
            // A script shoves a box at random every tick, so where it ends up
            // is a function of the seed.
            std::ofstream script(project.AssetPath / "Scripts" / "Shove.lua");
            script << "function OnUpdate(self, dt)\n"
                      "    self:ApplyForce(math.random(-50, 50), math.random() * 20, math.random(-50, 50))\n"
                      "end\n";
        }
        {
            Ref<Scene> source = CreateRef<Scene>();
            Entity floor = source->CreateEntity("Floor");
            floor.GetComponent<TransformComponent>().Translation = {0.0f, -0.5f, 0.0f};
            floor.AddComponent<RigidBody3DComponent>();
            floor.AddComponent<BoxCollider3DComponent>().HalfExtent = {50.0f, 0.5f, 50.0f};
            Entity box = source->CreateEntity("Box");
            box.GetComponent<TransformComponent>().Translation = {0.0f, 0.5f, 0.0f};
            box.AddComponent<RigidBody3DComponent>().Type = RigidBody3DComponent::BodyType::Dynamic;
            box.AddComponent<BoxCollider3DComponent>();
            box.AddComponent<ScriptComponent>().ScriptPath = "Scripts/Shove.lua";
            SceneSerializer(source).Serialize((project.AssetPath / "Scenes" / "Shove.unhuman").string());
        }
        const std::filesystem::path shove = "Assets/Scenes/Shove.unhuman";
        const auto finalHash = [&](u64 seed)
        {
            std::unique_ptr<SimSession> session = SimSession::Open(project, shove, error, seed);
            if (!session)
                return u64{0};
            session->Step(120);
            return session->GetStateHash();
        };
        const u64 seven = finalHash(7);
        check(seven != 0 && finalHash(7) == seven, "two sessions with the same seed end in the same state");
        check(finalHash(8) != seven, "a different seed ends in a different one");
        {
            std::unique_ptr<SimSession> session = SimSession::Open(project, shove, error, 3);
            check(session != nullptr, "a session opens with a seed: " + error);
            if (session)
            {
                session->Step(120);
                session->Reset(7);
                check(session->GetTick() == 0 && session->GetScene().GetSeed() == 7,
                      "Reset goes back to tick 0 with the new seed");
                session->Step(120);
                check(session->GetStateHash() == seven, "and then runs bit for bit as a fresh Open with that seed");
                session->Reset(7);
                session->Step(120);
                check(session->GetStateHash() == seven, "every time it is reset");
            }
        }
        {
            // A script spawns an entity on each of its first ticks: the UUIDs
            // the running scene gives them are part of the state hash.
            std::ofstream script(project.AssetPath / "Scripts" / "Spawner.lua");
            script << "function OnCreate(self) self.ticks = 0 end\n"
                      "function OnUpdate(self, dt)\n"
                      "    self.ticks = self.ticks + 1\n"
                      "    if self.ticks <= 3 then Spawn('Spawned'):SetPosition(math.random(), self.ticks, 0) end\n"
                      "end\n";
        }
        const auto writeSpawner = [&project](const std::string& file, u64 takenID)
        {
            Ref<Scene> source = CreateRef<Scene>();
            source->CreateEntity("Spawner").AddComponent<ScriptComponent>().ScriptPath = "Scripts/Spawner.lua";
            if (takenID != 0)
                source->CreateEntity("Taken").GetComponent<IDComponent>().ID = takenID;
            SceneSerializer(source).Serialize((project.AssetPath / "Scenes" / file).string());
        };
        writeSpawner("Spawn.unhuman", 0);
        const auto spawnedIDs = [](Scene& scene)
        {
            // In spawn order, which the registry does not keep: the n-th one stands at y = n.
            std::vector<std::pair<float, u64>> spawned;
            auto view = scene.GetRegistry().view<IDComponent, TagComponent, TransformComponent>();
            for (auto handle : view)
                if (view.get<TagComponent>(handle).Tag == "Spawned")
                    spawned.emplace_back(view.get<TransformComponent>(handle).Translation.y,
                                         view.get<IDComponent>(handle).ID);
            std::ranges::sort(spawned);
            std::vector<u64> ids;
            for (const auto& [y, id] : spawned)
                ids.push_back(id);
            return ids;
        };
        struct SpawnRun
        {
            u64 Hash = 0;
            std::vector<u64> IDs;
        };
        const auto spawnRun = [&](const std::filesystem::path& scene, u64 seed)
        {
            SpawnRun run;
            std::unique_ptr<SimSession> session = SimSession::Open(project, scene, error, seed);
            if (session)
            {
                session->Step(10);
                run.Hash = session->GetStateHash();
                run.IDs = spawnedIDs(session->GetScene());
            }
            return run;
        };
        const std::filesystem::path spawn = "Assets/Scenes/Spawn.unhuman";
        const SpawnRun five = spawnRun(spawn, 5);
        const SpawnRun again = spawnRun(spawn, 5);
        check(five.IDs.size() == 3 && again.IDs == five.IDs, "two loads with the same seed spawn the same UUIDs");
        check(five.Hash != 0 && again.Hash == five.Hash, "and end with the same state hash");
        check(spawnRun(spawn, 6).IDs != five.IDs, "another seed spawns other UUIDs");
        {
            std::unique_ptr<SimSession> session = SimSession::Open(project, spawn, error, 5);
            if (session)
            {
                session->Step(10);
                session->Reset(5);
                session->Step(10);
                check(spawnedIDs(session->GetScene()) == five.IDs && session->GetStateHash() == five.Hash,
                      "a reset replays the same UUIDs");
            }
        }
        if (five.IDs.size() == 3)
        {
            writeSpawner("SpawnTaken.unhuman", five.IDs[0]);
            const SpawnRun taken = spawnRun("Assets/Scenes/SpawnTaken.unhuman", 5);
            check(taken.IDs.size() == 3 && taken.IDs[0] == five.IDs[1] && taken.IDs[1] == five.IDs[2],
                  "a derived UUID a loaded entity already has is skipped");
        }
        error.clear();
        check(SimSession::Open(project, "Assets/Scenes/Missing.unhuman", error) == nullptr &&
                  error.find("Missing.unhuman") != std::string::npos,
              "a missing scene fails with its path in the message");
        project.StartScene.clear();
        error.clear();
        check(SimSession::Open(project, {}, error) == nullptr && error.find("StartScene") != std::string::npos,
              "a project with no start scene says so");
        check(engine.ErroredInstanceCount() == 0, "nothing errored");
        g_StubHasDevice = true;
    }

    section("math.random keeps Lua 5.4's semantics");
    {
        check(engine.Run("for _ = 1, 1000 do local x = math.random() "
                         "assert(math.type(x) == 'float' and x >= 0 and x < 1) end",
                         "random_float"),
              "random() is a float in [0, 1)");
        check(engine.Run("local seen = {} for _ = 1, 1000 do local x = math.random(6) "
                         "assert(math.type(x) == 'integer' and x >= 1 and x <= 6) seen[x] = true end "
                         "assert(#seen == 6)",
                         "random_m"),
              "random(m) is an integer in [1, m] and reaches every one");
        check(engine.Run("for _ = 1, 1000 do local x = math.random(-3, 3) assert(x >= -3 and x <= 3) end "
                         "assert(math.random(5, 5) == 5) "
                         "assert(math.type(math.random(math.mininteger, math.maxinteger)) == 'integer')",
                         "random_mn"),
              "random(m, n) is an integer in [m, n], across the whole integer range too");
        check(engine.Run("local a, b = math.random(0), math.random(0) "
                         "assert(math.type(a) == 'integer' and a ~= b)",
                         "random_0"),
              "random(0) is a whole random integer");

        const auto fails = [&engine](const std::string& call, const std::string& message)
        { return !engine.Run(call, "random_error") && engine.LastError().find(message) != std::string::npos; };
        check(fails("math.random(2, 1)", "interval is empty"), "an empty interval is an error");
        check(fails("math.random(-5)", "interval is empty"), "and so is random(m) with m < 1");
        check(fails("math.random(1.5)", "number has no integer representation"), "a fraction is an error");
        check(fails("math.random(1, 2, 3)", "wrong number of arguments"), "three arguments are an error");
        check(fails("math.randomseed(0.5)", "number has no integer representation"), "randomseed takes integers only");

        check(engine.Run("local a, b = math.randomseed(42, 7) assert(a == 42 and b == 7) "
                         "local x = math.random(0) math.randomseed(42, 7) assert(math.random(0) == x)",
                         "randomseed"),
              "randomseed returns its seeds and makes the stream repeat");

        // Upstream's generator in an untouched VM, for a seed both are given:
        // the same numbers, float bits and the rejection loop of a range
        // whose size is not a power of two included.
        const std::string draws = "math.randomseed(42, 7) local t = {} for _ = 1, 50 do "
                                  "t[#t + 1] = string.format('%a', math.random()) t[#t + 1] = math.random(1000) "
                                  "t[#t + 1] = math.random(-1000000, 3) t[#t + 1] = math.random(1, 8) "
                                  "t[#t + 1] = math.random(0) end return table.concat(t, ' ')";
        // String keys hash with the VM's seed, which the vendored build fixes,
        // so pairs() visits them in one order in every VM and every process.
        const std::string order = "local t = {} for i = 1, 64 do t['key' .. i] = i end "
                                  "local keys = {} for k in pairs(t) do keys[#keys + 1] = k end "
                                  "return table.concat(keys, ' ')";
        lua_State* stock = luaL_newstate();
        luaL_openlibs(stock);
        const auto stockResult = [stock](const std::string& chunk)
        {
            std::string result;
            if (luaL_dostring(stock, chunk.c_str()) == LUA_OK)
                result = lua_tostring(stock, -1);
            lua_settop(stock, 0);
            return result;
        };
        const std::string stockDraws = stockResult(draws);
        const std::string stockOrder = stockResult(order);
        check(!stockDraws.empty() &&
                  engine.Run("local got = (function() " + draws + " end)() assert(got == '" + stockDraws + "', got)",
                             "random_stock"),
              "math.randomseed(n) gives the numbers stock Lua 5.4 gives");
        check(!stockOrder.empty() &&
                  engine.Run("local got = (function() " + order + " end)() assert(got == '" + stockOrder + "', got)",
                             "pairs_order"),
              "pairs() visits string keys in the same order in two VMs");
        lua_close(stock);
    }

    section("each script draws from its own seeded stream");
    {
        const std::string draw = WriteScript("draw.lua", R"(
function OnCreate(self)
    self:SetPosition(math.random(), math.random(), math.random())
end
)");
        Ref<Scene> source = CreateRef<Scene>();
        SpawnScripted(*source, "First", draw);
        // A run plays a copy, as editor Play and a session do: the UUIDs stay.
        const auto play = [&source](u64 seed)
        {
            Ref<Scene> run = Scene::Copy(source);
            run->SetSeed(seed);
            Start(*run);
            return run;
        };
        const auto firstDraw = [&play](u64 seed)
        {
            Ref<Scene> run = play(seed);
            const glm::vec3 drawn = PositionOf(*run, "First");
            run->OnRuntimeStop();
            return drawn;
        };

        const glm::vec3 alone = firstDraw(0);
        check(alone.x >= 0.0f && alone.x < 1.0f && firstDraw(0) == alone,
              "the same seed and entity draw the same numbers");
        check(firstDraw(1) != alone, "another seed draws others");

        SpawnScripted(*source, "Second", draw);
        Ref<Scene> both = play(0);
        check(PositionOf(*both, "First") == alone, "a script added on another entity leaves this one's numbers alone");
        check(PositionOf(*both, "Second") != alone, "and draws its own");
        engine.ReloadAll(*both);
        check(PositionOf(*both, "First") == alone, "a reloaded script starts its stream again");
        both->OnRuntimeStop();

        Scene scene;
        SpawnScripted(scene, "Reseeded", WriteScript("reseed.lua", R"(
function OnCreate(self)
    local first = math.random(0)
    math.randomseed(7)
    local a, b = math.random(0), math.random()
    math.randomseed(7)
    assert(math.random(0) == a and math.random() == b, 'randomseed(7) did not repeat')
    math.randomseed()
    assert(math.random(0) == first, 'randomseed() did not go back to the engine seed')
end
)"));
        Start(scene);
        check(engine.ErroredInstanceCount() == 0,
              "math.randomseed makes a script's stream repeat, and with no seed restarts it");
        scene.OnRuntimeStop();
    }

    section("camera far plane across save and load");
    {
        // A camera whose two far planes are equal on purpose keeps them after
        // a save and a load (format 2); a format 1 file with the old bug's
        // value is repaired.
        const std::string path = (g_ScriptDir / "camera.unhuman").string();
        {
            Ref<Scene> source = CreateRef<Scene>();
            Entity e = source->CreateEntity("Camera");
            auto& c = e.AddComponent<CameraComponent>();
            c.Camera.SetPerspective(0.8f, 0.01f, 100.0f);
            c.Camera.SetOrthographic(10.0f, -1.0f, 100.0f);
            c.Camera.SetProjectionType(SceneCamera::ProjectionType::Perpective);
            SceneSerializer(source).Serialize(path);
        }
        Ref<Scene> loaded = CreateRef<Scene>();
        check(SceneSerializer(loaded).Deserialize(path), "the scene loads");
        float farPlane = 0.0f;
        for (auto handle : loaded->GetRegistry().view<CameraComponent>())
            farPlane = loaded->GetRegistry().get<CameraComponent>(handle).Camera.GetProjectionFar();
        check(std::abs(farPlane - 100.0f) < 1e-4f, "a deliberate far plane equal to the orthographic one is kept");

        // The same file as format 1 with the old bug's value: repaired.
        std::string text;
        {
            std::ifstream in(path);
            text.assign(std::istreambuf_iterator<char>(in), {});
        }
        const auto replace = [&](const std::string& from, const std::string& to)
        {
            const size_t at = text.find(from);
            if (at != std::string::npos)
                text.replace(at, from.size(), to);
        };
        replace("SceneFormat: 2\n", "");
        replace("PerspectiveFar: 100", "PerspectiveFar: 1");
        replace("OrthographicFar: 100", "OrthographicFar: 1");
        {
            std::ofstream out(path);
            out << text;
        }
        Ref<Scene> legacy = CreateRef<Scene>();
        check(SceneSerializer(legacy).Deserialize(path), "the legacy scene loads");
        for (auto handle : legacy->GetRegistry().view<CameraComponent>())
            farPlane = legacy->GetRegistry().get<CameraComponent>(handle).Camera.GetProjectionFar();
        check(farPlane == SceneCamera::kDefaultPerspectiveFar, "a format 1 camera with the old value is repaired");
    }

    section("collider shapes and mass properties across save and load");
    {
        const std::string path = (g_ScriptDir / "colliders.unhuman").string();
        {
            Ref<Scene> source = CreateRef<Scene>();
            Entity wheel = source->CreateEntity("Wheel");
            auto& rb = wheel.AddComponent<RigidBody3DComponent>();
            rb.Type = RigidBody3DComponent::BodyType::Dynamic;
            rb.CenterOfMassOffset = {0.1f, -0.25f, 0.5f};
            rb.OverrideInertia = true;
            rb.Inertia = {0.5f, 2.0f, 0.75f};
            auto& cylinder = wheel.AddComponent<CylinderCollider3DComponent>();
            cylinder.Offset = {0.0f, 0.125f, 0.0f};
            cylinder.Rotation = {1.5708f, 0.0f, -0.25f};
            cylinder.Radius = 0.3f;
            cylinder.HalfHeight = 0.05f;
            cylinder.Friction = 0.9f;
            cylinder.Restitution = 0.25f;
            Entity rock = source->CreateEntity("Rock");
            auto& mesh = rock.AddComponent<MeshCollider3DComponent>();
            mesh.ModelPath = "Models/robot/rock_collision.gltf";
            mesh.Convex = false;
            mesh.Friction = 0.6f;
            mesh.Restitution = 0.1f;
            auto& glide = rock.AddComponent<Joint3DComponent>();
            glide.Type = Joint3DComponent::JointType::Planar;
            glide.Axis = {0.0f, 0.0f, 1.0f};
            glide.Friction = 2.5f;
            SceneSerializer(source).Serialize(path);
        }
        Ref<Scene> loaded = CreateRef<Scene>();
        check(SceneSerializer(loaded).Deserialize(path), "the scene loads");
        auto& registry = loaded->GetRegistry();
        bool wheelMatches = false;
        for (auto handle : registry.view<RigidBody3DComponent, CylinderCollider3DComponent>())
        {
            const auto& rb = registry.get<RigidBody3DComponent>(handle);
            const auto& cylinder = registry.get<CylinderCollider3DComponent>(handle);
            wheelMatches = rb.CenterOfMassOffset == glm::vec3(0.1f, -0.25f, 0.5f) && rb.OverrideInertia &&
                           rb.Inertia == glm::vec3(0.5f, 2.0f, 0.75f) &&
                           cylinder.Offset == glm::vec3(0.0f, 0.125f, 0.0f) &&
                           cylinder.Rotation == glm::vec3(1.5708f, 0.0f, -0.25f) && cylinder.Radius == 0.3f &&
                           cylinder.HalfHeight == 0.05f && cylinder.Friction == 0.9f && cylinder.Restitution == 0.25f;
        }
        check(wheelMatches, "the cylinder and the mass properties come back as saved");
        bool rockMatches = false;
        for (auto handle : registry.view<MeshCollider3DComponent>())
        {
            const auto& mesh = registry.get<MeshCollider3DComponent>(handle);
            const auto* glide = registry.try_get<Joint3DComponent>(handle);
            rockMatches = mesh.ModelPath == "Models/robot/rock_collision.gltf" && !mesh.Convex &&
                          mesh.Friction == 0.6f && mesh.Restitution == 0.1f && glide != nullptr &&
                          glide->Type == Joint3DComponent::JointType::Planar &&
                          glide->Axis == glm::vec3(0.0f, 0.0f, 1.0f) && glide->Friction == 2.5f;
        }
        check(rockMatches, "the mesh collider, its own model and a planar joint come back as saved");

        // Written before these fields existed, plus sizes no shape can have.
        const std::string legacyPath = (g_ScriptDir / "colliders-legacy.unhuman").string();
        {
            std::ofstream out(legacyPath);
            out << R"(Scene: Legacy
Entities:
  - Entity: 4242
    TagComponent:
      Tag: Old
    RigidBody3DComponent:
      BodyType: 2
      Mass: 3
    CylinderCollider3DComponent:
      Radius: -1
      HalfHeight: 0
    MeshCollider3DComponent: {}
  - Entity: 4243
    TagComponent:
      Tag: Flat
    RigidBody3DComponent:
      BodyType: 2
      OverrideInertia: true
      Inertia: [1, 0, 1]
)";
        }
        Ref<Scene> legacy = CreateRef<Scene>();
        check(SceneSerializer(legacy).Deserialize(legacyPath), "an older scene loads");
        const RigidBody3DComponent bodyDefaults;
        const CylinderCollider3DComponent cylinderDefaults;
        const MeshCollider3DComponent meshDefaults;
        Entity old = legacy->GetEntityWithUUID(4242);
        Entity flat = legacy->GetEntityWithUUID(4243);
        const auto* oldBody = old ? old.TryGetComponent<RigidBody3DComponent>() : nullptr;
        check(oldBody != nullptr && oldBody->Mass == 3.0f &&
                  oldBody->CenterOfMassOffset == bodyDefaults.CenterOfMassOffset && !oldBody->OverrideInertia &&
                  oldBody->Inertia == bodyDefaults.Inertia,
              "a body without mass properties gets the defaults");
        const auto* oldCylinder = old ? old.TryGetComponent<CylinderCollider3DComponent>() : nullptr;
        check(oldCylinder != nullptr && oldCylinder->Radius == cylinderDefaults.Radius &&
                  oldCylinder->HalfHeight == cylinderDefaults.HalfHeight &&
                  oldCylinder->Friction == cylinderDefaults.Friction && oldCylinder->Rotation == glm::vec3(0.0f),
              "a cylinder with a negative radius and no height loads with the default size, unrotated");
        const auto* oldMesh = old ? old.TryGetComponent<MeshCollider3DComponent>() : nullptr;
        check(oldMesh != nullptr && oldMesh->ModelPath.empty() && oldMesh->Convex == meshDefaults.Convex &&
                  oldMesh->Friction == meshDefaults.Friction,
              "an empty mesh collider loads with the defaults, colliding as the entity's own model");
        const auto* flatBody = flat ? flat.TryGetComponent<RigidBody3DComponent>() : nullptr;
        check(flatBody != nullptr && !flatBody->OverrideInertia && flatBody->Inertia == bodyDefaults.Inertia,
              "an inertia override with a zero moment is dropped");
    }

    section("controller loop");
    {
        // A stand-in for the robotics case: a script that steers an entity
        // toward a target, one step at a time, with no renderer involved.
        const std::string script = WriteScript("controller.lua", R"(
local targetX = 10.0
local gain = 0.5

function OnCreate(self)
    self.error = 0.0
end

function OnUpdate(self, dt)
    local p = self:GetPosition()
    local dx = targetX - p.x
    self.error = math.abs(dx)
    local step = dx * gain * dt
    self:Translate(step, 0, 0)
end
)");

        Scene scene;
        SpawnScripted(scene, "Drone", script);
        Start(scene);

        Step(scene, 0.1f, 200);
        const float x = PositionOf(scene, "Drone").x;
        check(x > 9.0f && x <= 10.0f, "the controller converged on its target: x = " + std::to_string(x));
        check(engine.ErroredInstanceCount() == 0, "and ran without error");
    }

    section("errors are contained");
    {
        const std::string broken = WriteScript("broken.lua", R"(
function OnCreate(self)
    self.ok = true
end

function OnUpdate(self, dt)
    error("this script is broken")
end
)");

        Scene scene;
        SpawnScripted(scene, "Broken", broken);
        SpawnScripted(scene, "Healthy", WriteScript("healthy.lua", R"(
function OnUpdate(self, dt)
    self:Translate(1 * dt, 0, 0)
end
)"));

        Start(scene);
        Step(scene, 1.0f, 3);

        check(engine.ErroredInstanceCount() == 1, "the broken instance is disabled");
        check(engine.LastError().find("this script is broken") != std::string::npos, "the error is reported");
        check(engine.LastError().find("broken.lua") != std::string::npos, "with the file it came from");
        check(std::abs(PositionOf(scene, "Healthy").x - 3.0f) < 1e-4f,
              "the healthy instance kept running, on the same frames");
        check(std::abs(PositionOf(scene, "Broken").x) < 1e-4f, "the broken one stopped");

        // A script that fails to load is disabled too, and says why.
        Scene other;
        SpawnScripted(other, "Missing", g_ScriptDir.string() + "/not-here.lua");
        Start(other);
        Step(other, 0.1f);
        check(engine.LastError().find("cannot read") != std::string::npos, "a missing script reports why");
        engine.OnSceneStop(other);
    }

    section("disabled components and hot reload");
    {
        const std::string path = WriteScript("reload.lua", R"(
function OnCreate(self)
    self:SetPosition(0, 0, 0)
end

function OnUpdate(self, dt)
    self:Translate(1 * dt, 0, 0)
end
)");

        Scene scene;
        Entity entity = SpawnScripted(scene, "Reloaded", path);
        Start(scene);
        Step(scene, 1.0f, 2);
        check(std::abs(PositionOf(scene, "Reloaded").x - 2.0f) < 1e-4f, "the script ran");

        // Disabling pauses it without dropping its state.
        entity.GetComponent<ScriptComponent>().Enabled = false;
        Step(scene, 1.0f, 2);
        check(std::abs(PositionOf(scene, "Reloaded").x - 2.0f) < 1e-4f, "a disabled component does not update");
        entity.GetComponent<ScriptComponent>().Enabled = true;
        Step(scene, 1.0f);
        check(std::abs(PositionOf(scene, "Reloaded").x - 3.0f) < 1e-4f, "and resumes where it left off");

        // An edit is what hot reload is for: OnCreate runs again, which resets
        // the position to the origin.
        engine.SetHotReloadEnabled(true);
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5),
                                         ec);
        engine.Tick(scene);
        check(std::abs(PositionOf(scene, "Reloaded").x) < 1e-4f, "a changed script restarts from OnCreate");
        check(engine.ErroredInstanceCount() == 0, "and stays healthy");

        // ReloadAll does the same for an unchanged file.
        Step(scene, 1.0f);
        engine.ReloadAll(scene);
        check(std::abs(PositionOf(scene, "Reloaded").x) < 1e-4f, "an explicit reload restarts it too");
        engine.SetHotReloadEnabled(false);
    }

    section("scene round trip");
    {
        const std::string path = WriteScript("saved.lua", "function OnUpdate(self, dt) end\n");

        Scene scene;
        Entity entity = SpawnScripted(scene, "Saved", path);
        entity.GetComponent<ScriptComponent>().Enabled = false;

        const std::string scenePath = (g_ScriptDir / "round-trip.unhuman").string();
        SceneSerializer serializer(Ref<Scene>(&scene, [](Scene*) {}));
        serializer.Serialize(scenePath);

        Ref<Scene> loaded = CreateRef<Scene>();
        SceneSerializer loader(loaded);
        check(loader.Deserialize(scenePath), "the scene deserializes");

        auto view = loaded->GetRegistry().view<ScriptComponent>();
        check(view.size() == 1, "the script component survived the round trip");
        if (view.size() == 1)
        {
            const auto& component = view.get<ScriptComponent>(view.front());
            check(component.ScriptPath == path, "with its path");
            check(!component.Enabled, "and its enabled flag");
            check(component.RuntimeIndex == 0xFFFFFFFFu, "and no stale runtime slot");
        }
    }

    section("a malformed scene is refused, not thrown");
    {
        const auto write = [](const std::string& name, const std::string& text)
        {
            const std::filesystem::path path = g_ScriptDir / name;
            std::ofstream(path, std::ios::trunc) << text;
            return path.string();
        };
        // A camera missing the fields the deserializer reads with as<T>().
        const std::string missingField = write("missing_field.unhuman", R"(Scene: Untitled
Entities:
  - Entity: 42
    CameraComponent:
      Camera:
        ProjectionType: 0
)");
        const std::string notYaml = write("not_yaml.unhuman", "Scene: [unclosed\n  - {");
        const std::string wrongType =
            write("wrong_type.unhuman", "Scene: Untitled\nEntities:\n  - Entity: not-a-number\n");

        Ref<Scene> scene = CreateRef<Scene>();
        check(!SceneSerializer(scene).Deserialize(missingField), "a missing component field returns false");
        check(!SceneSerializer(CreateRef<Scene>()).Deserialize(notYaml), "a file that is not YAML returns false");
        check(!SceneSerializer(CreateRef<Scene>()).Deserialize(wrongType), "a mistyped entity id returns false");
        check(!SceneSerializer(CreateRef<Scene>()).Deserialize((g_ScriptDir / "absent.unhuman").string()),
              "a missing file returns false");
    }

    section("editor diagnostics");
    {
        // What the editor's Scripts panel reads: one row per attached script,
        // with the state that tells "running" from "failed", and a per-entity
        // reload for its Reload button.
        const std::string healthy = WriteScript("diag-ok.lua", "function OnUpdate(self, dt) end\n");
        const std::string broken = WriteScript("diag-bad.lua", "function OnUpdate(self, dt) error('nope') end\n");

        Scene scene;
        Entity good = SpawnScripted(scene, "Alpha", healthy);
        Entity bad = SpawnScripted(scene, "Beta", broken);
        Entity plain = scene.CreateEntity("Plain"); // no script at all
        Start(scene);
        Step(scene, 0.1f, 2);

        const std::vector<ScriptEngine::InstanceInfo> infos = engine.Instances(scene);
        check(infos.size() == 2, "one row per attached script");

        auto find = [&infos](const std::string& name) -> const ScriptEngine::InstanceInfo*
        {
            for (const auto& info : infos)
            {
                if (info.EntityName == name)
                {
                    return &info;
                }
            }
            return nullptr;
        };

        const ScriptEngine::InstanceInfo* alpha = find("Alpha");
        const ScriptEngine::InstanceInfo* beta = find("Beta");
        check(alpha != nullptr && beta != nullptr, "both entities are listed by name");
        check(alpha != nullptr && alpha->Started && !alpha->Errored, "the healthy one reads as running");
        check(alpha != nullptr && alpha->Path == healthy, "and carries its path");
        check(beta != nullptr && beta->Errored && !beta->Error.empty(), "the broken one reads as failed");
        check(alpha != nullptr && alpha->ReloadCount == 0, "nothing has reloaded it yet");

        check(engine.ReloadEntity(scene, static_cast<u32>(good)), "reloading one entity reports success");
        const std::vector<ScriptEngine::InstanceInfo> afterReload = engine.Instances(scene);
        for (const auto& info : afterReload)
        {
            if (info.EntityName == "Alpha")
            {
                check(info.ReloadCount == 1, "and the reload is visible to the panel");
            }
        }

        check(!engine.ReloadEntity(scene, static_cast<u32>(plain)), "an entity with no script is not reloaded");

        // Retargeting the component (what "Attach to selected entity" does) gives
        // the entity a fresh instance on the next step.
        bad.GetComponent<ScriptComponent>().ScriptPath = healthy;
        bad.GetComponent<ScriptComponent>().RuntimeIndex = 0xFFFFFFFFu;
        Step(scene, 0.1f, 2);
        for (const auto& info : engine.Instances(scene))
        {
            if (info.EntityName == "Beta")
            {
                check(!info.Errored && info.Started, "a retargeted script starts clean");
            }
        }
    }

    section("teardown");
    {
        Scene scene;
        SpawnScripted(scene, "Teardown", WriteScript("teardown.lua", R"(
function OnCreate(self) self.started = true end
function OnUpdate(self, dt) end
)"));
        Start(scene);
        check(engine.InstanceCount() == 1, "one instance");
        engine.OnSceneStop(scene);
        check(engine.InstanceCount() == 0, "stopping the scene releases it");
    }

    section("an instance that ends while its own hook runs");
    {
        // "Counter" counts OnDestroy calls on its x position: script envs are
        // separate, so a shared global cannot.
        const std::string countDestroy = R"(
function OnDestroy(self) Find("Counter"):Translate(1, 0, 0) end
)";
        Scene scene;
        scene.CreateEntity("Counter");
        SpawnScripted(scene, "SelfDestroyUpdate", WriteScript("self_destroy_update.lua", countDestroy + R"(
function OnUpdate(self, dt) self:Destroy() end
)"));
        SpawnScripted(scene, "SelfDestroyThenError", WriteScript("self_destroy_error.lua", countDestroy + R"(
function OnUpdate(self, dt) self:Destroy(); error("after destroy") end
)"));
        SpawnScripted(scene, "SelfDestroyInOnDestroy", WriteScript("self_destroy_ondestroy.lua", R"(
function OnDestroy(self)
    Find("Counter"):Translate(1, 0, 0)
    self:Destroy()
end
)"));
        Start(scene);
        check(engine.InstanceCount() == 3, "three scripted entities");

        // Under ASan this is the use-after-free regression: the instance whose
        // OnUpdate is running is released from inside that call.
        Step(scene, 0.016f, 2);
        check(!HasEntity(scene, "SelfDestroyUpdate"), "self:Destroy() in OnUpdate destroys the entity");
        check(!HasEntity(scene, "SelfDestroyThenError"), "and so does one that errors afterwards");
        check(std::abs(PositionOf(scene, "Counter").x - 2.0f) < 1e-4f, "each ran OnDestroy exactly once");
        check(engine.InstanceCount() == 1, "both instances are released once the hook returns");

        Entity last = [&]
        {
            auto view = scene.GetRegistry().view<TagComponent>();
            for (const entt::entity handle : view)
            {
                if (view.get<TagComponent>(handle).Tag == "SelfDestroyInOnDestroy")
                {
                    return Entity{handle, &scene};
                }
            }
            return Entity{};
        }();
        scene.DestroyEntity(last);
        check(!HasEntity(scene, "SelfDestroyInOnDestroy"), "an OnDestroy that destroys its own entity ends it");
        check(std::abs(PositionOf(scene, "Counter").x - 3.0f) < 1e-4f, "without running OnDestroy twice");
        check(engine.InstanceCount() == 0, "and its instance is released");
        engine.OnSceneStop(scene);
    }

    section("changing a script's path");
    {
        Scene scene;
        scene.CreateEntity("Counter");
        Entity entity = SpawnScripted(scene, "Retargeted", WriteScript("path_old.lua", R"(
function OnDestroy(self) Find("Counter"):Translate(1, 0, 0) end
)"));
        const std::string next = WriteScript("path_new.lua", R"(
function OnCreate(self) Find("Counter"):Translate(0, 1, 0) end
)");
        Start(scene);
        Step(scene, 0.016f);
        entity.GetComponent<ScriptComponent>().ScriptPath = next;
        Step(scene, 0.016f);
        const glm::vec3 counter = PositionOf(scene, "Counter");
        check(std::abs(counter.x - 1.0f) < 1e-4f, "the old script's OnDestroy runs");
        check(std::abs(counter.y - 1.0f) < 1e-4f, "and the new script starts");
        check(engine.InstanceCount() == 1, "one instance remains");
        engine.OnSceneStop(scene);
    }

    section("bytecode is refused");
    {
        Scene scene;
        // The signature Lua uses to recognize a precompiled chunk.
        SpawnScripted(scene, "Binary", WriteScript("binary.lua", std::string("\x1bLua\x54\x00", 6) + "payload"));
        Start(scene);
        check(engine.ErroredInstanceCount() == 1, "a binary chunk does not load");
        check(engine.LastError().find("binary") != std::string::npos, "and the error says why");
        check(!engine.Run(std::string("\x1bLua\x54\x00", 6), "binary_run"), "Run refuses one too");
        engine.OnSceneStop(scene);
    }

    section("each errored instance keeps its own error");
    {
        Scene scene;
        SpawnScripted(scene, "FailsFirst",
                      WriteScript("fails_first.lua", "function OnCreate(self) error('first') end\n"));
        SpawnScripted(scene, "FailsSecond",
                      WriteScript("fails_second.lua", "function OnCreate(self) error('second') end\n"));
        Start(scene);
        for (const ScriptEngine::InstanceInfo& info : engine.Instances(scene))
        {
            const std::string expected = info.EntityName == "FailsFirst" ? "first" : "second";
            check(info.Errored && info.Error.find(expected) != std::string::npos,
                  info.EntityName + " reports its own error");
        }
        engine.OnSceneStop(scene);
    }

    section("an endless loop is stopped by the instruction budget");
    {
        check(engine.GetInstructionBudget() == ScriptEngine::kDefaultInstructionBudget, "a budget is on by default");
        engine.SetInstructionBudget(1'000'000);
        check(!engine.Run("while true do end", "spin"), "an endless chunk fails instead of hanging");
        check(engine.LastError().find("instruction budget") != std::string::npos, "and says why");
        check(!engine.Run("local co = coroutine.wrap(function() while true do end end) co()", "spin_co"),
              "a loop inside a coroutine is stopped too");
        check(engine.Run("local n = 0 for i = 1, 100000 do n = n + i end", "short"), "a call under the budget runs");

        Scene scene;
        Entity looper = SpawnScripted(scene, "Looper",
                                      WriteScript("looper.lua", "function OnUpdate(self, dt) while true do end end\n"));
        Entity healthy =
            SpawnScripted(scene, "Healthy",
                          WriteScript("healthy.lua", "function OnCreate(self) self.n = 0 end\n"
                                                     "function OnUpdate(self, dt) self.n = self.n + 1 end\n"));
        (void)looper;
        (void)healthy;
        Start(scene);
        Step(scene, 1.0f / 60.0f, 2);
        check(engine.ErroredInstanceCount() == 1, "only the looping instance is disabled");
        engine.OnSceneStop(scene);
        engine.SetInstructionBudget(ScriptEngine::kDefaultInstructionBudget);
    }

    section("scripts cannot change each other's globals");
    {
        check(!engine.Run("math.floor = nil", "patch_math"), "library tables are read-only");
        check(engine.Run("assert(math.floor(2.5) == 2)", "math_intact"), "and stay intact");
        check(engine.Run("assert(rawset == nil)", "no_rawset"), "rawset is not reachable");
        check(engine.Run("assert(getmetatable('') == false)", "string_mt"), "the string metatable is hidden");
        check(engine.Run("local n = 0 for _ in pairs(math) do n = n + 1 end assert(n > 10)", "pairs_math"),
              "a read-only library still iterates");

        // Every way back to a shared table must stay read-only. pairs() hands
        // out its iteration state, and if that state is the real library the
        // proxy is bypassed: one script could then rewrite string.upper for all.
        engine.Run("local _, state = pairs(string) "
                   "pcall(function() state.upper = function() return 'patched' end end)",
                   "escape_pairs");
        check(engine.Run("assert(string.upper('a') == 'A')", "string_intact"),
              "pairs() does not expose a writable library table");
        check(engine.Run("assert(('a'):upper() == 'A')", "method_intact"), "string methods are intact as well");
        engine.Run("pcall(function() local mt = getmetatable(math) mt.__newindex = nil end)", "escape_mt");
        check(!engine.Run("math.floor = nil", "patch_after_mt"), "a proxy's metatable cannot be reached to unlock it");

        Scene scene;
        SpawnScripted(scene, "Writer",
                      WriteScript("writer.lua", "_G.Shared = 42\n"
                                                "Log = nil\n"
                                                // Every route back to a shared table, each tried quietly:
                                                // iteration state, the environment's metatable, and the
                                                // proxy it falls back to.
                                                "local function try(f) pcall(f) end\n"
                                                "local _, s = pairs(string)\n"
                                                "try(function() s.upper = function() return 'patched' end end)\n"
                                                "local mt = getmetatable(_G)\n"
                                                "if type(mt) == 'table' then\n"
                                                "  local shared = mt.__index\n"
                                                "  try(function() shared.math = nil end)\n"
                                                "  try(function() local _, g = pairs(shared) g.math = nil end)\n"
                                                "  try(function() setmetatable(shared, nil) end)\n"
                                                "end\n"
                                                "function OnCreate(self) end\n"));
        SpawnScripted(scene, "Reader",
                      WriteScript("reader.lua",
                                  "function OnCreate(self)\n"
                                  "  assert(Shared == nil, 'saw another script global')\n"
                                  "  assert(Log ~= nil, 'lost the Log API')\n"
                                  "  assert(getmetatable(self) == false, 'reached the methods table')\n"
                                  "  assert(string.upper('a') == 'A', 'string library was patched')\n"
                                  "  assert(math ~= nil and math.floor(2.5) == 2, 'shared math was removed')\n"
                                  "end\n"));
        Start(scene);
        check(engine.ErroredInstanceCount() == 0, "one script's globals are invisible to another");
        check(engine.ErroredInstanceCount() == 0, "and no route through pairs or metatables reaches shared tables");
        engine.OnSceneStop(scene);
    }

    engine.Shutdown();
    check(!engine.IsInitialized(), "the engine shuts down");
    // Shutdown closes the VM; the static engine dying at exit must not touch
    // it again (under ASan that was a use-after-free in sol's finalizers).
    engine.Init();
    check(engine.Run("assert(math.floor(2.5) == 2)", "reinit"), "it initializes again on a fresh VM");
    engine.Shutdown();

    Physics::PhysicsSystem3D::Shutdown();

    std::filesystem::remove_all(g_ScriptDir, ec);

    std::cout << (g_failures == 0 ? "\nALL CHECKS PASSED\n" : "\nFAILURES PRESENT\n");
    return g_failures == 0 ? 0 : 1;
}
