#include "uhepch.h"
#include "SimApi.h"
#include <algorithm>
#include <exception>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include "UHE/AssetsManager/Project.h"
#include "UHE/AssetsManager/VfsSystem.h"
#include "UHE/Core/Log.h"
#include "UHE/Physics/Joints3D.h"
#include "UHE/Scene/Components.h"
#include "UHE/Scene/Entity.h"
#include "UHE/Scene/Scene.h"
#include "UHE/Sim/SimSession.h"

struct UheSession
{
    std::unique_ptr<UHE::SimSession> Sim;
};

namespace
{
using namespace UHE;

thread_local std::string t_LastError;
std::unique_ptr<HeadlessEngine> s_Engine;

int Fail(std::string message)
{
    t_LastError = std::move(message);
    return -1;
}

/// Runs \p body and turns an exception into an error: none may cross into C.
template <typename Body> int Guard(Body&& body)
{
    t_LastError.clear();
    try
    {
        return body();
    }
    catch (const std::exception& e)
    {
        return Fail(e.what());
    }
    catch (...)
    {
        return Fail("unknown exception");
    }
}

/// The running entity with \p uuid; sets the error and answers nothing when there is none.
std::optional<Entity> Resolve(UheSession* session, uint64_t uuid)
{
    if (session == nullptr)
    {
        Fail("no session");
        return std::nullopt;
    }
    Entity entity = session->Sim->GetScene().GetEntityWithUUID(uuid);
    if (!entity)
    {
        Fail("no entity " + std::to_string(uuid) + " in the scene");
        return std::nullopt;
    }
    return entity;
}

u32 Handle(Entity entity)
{
    return static_cast<u32>(static_cast<entt::entity>(entity));
}

int NoBody(Entity entity)
{
    return Fail("'" + entity.GetComponent<TagComponent>().Tag + "' has no running 3D rigid body");
}
} // namespace

// The declarations in SimApi.h give these definitions C linkage.
int uhe_api_version(void)
{
    return UHE_SIM_API_VERSION;
}

int uhe_init(const char* library_path)
{
    return Guard(
        [&]
        {
            if (s_Engine)
                return 0;
            if (library_path == nullptr)
                return Fail("uhe_init needs the path libUHE was loaded from");
            // The asset root and the loggers are per process and spdlog refuses
            // a second logger of a name, so only the engine follows init and shutdown.
            static const bool s_ProcessReady = [&]
            {
                FileSystem::Get().Initialize(library_path);
                Log::Init();
                return true;
            }();
            (void)s_ProcessReady;
            s_Engine = std::make_unique<HeadlessEngine>();
            return 0;
        });
}

void uhe_shutdown(void)
{
    s_Engine.reset();
}

const char* uhe_last_error(void)
{
    return t_LastError.c_str();
}

UheSession* uhe_open(const char* project_dir, const char* scene, uint64_t seed)
{
    std::unique_ptr<UheSession> session;
    Guard(
        [&]
        {
            if (!s_Engine)
                return Fail("call uhe_init first");
            if (project_dir == nullptr || !Project::IsProject(project_dir))
                return Fail(std::string("no project at '") + (project_dir ? project_dir : "") + "'");
            ProjectInfo project;
            std::string error;
            if (!Project::Load(project_dir, project, &error))
                return Fail(error);
            auto sim = SimSession::Open(project, scene ? scene : "", error, seed);
            if (!sim)
                return Fail(error);
            session = std::make_unique<UheSession>(UheSession{std::move(sim)});
            return 0;
        });
    return session.release();
}

void uhe_close(UheSession* session)
{
    delete session;
}

int uhe_step(UheSession* session, uint32_t ticks)
{
    return Guard(
        [&]
        {
            if (session == nullptr)
                return Fail("no session");
            session->Sim->Step(ticks);
            return 0;
        });
}

int uhe_reset(UheSession* session, uint64_t seed)
{
    return Guard(
        [&]
        {
            if (session == nullptr)
                return Fail("no session");
            session->Sim->Reset(seed);
            return 0;
        });
}

uint64_t uhe_tick(const UheSession* session)
{
    return session != nullptr ? session->Sim->GetTick() : 0;
}

double uhe_fixed_step(const UheSession* session)
{
    return session != nullptr ? session->Sim->GetFixedStep() : 0.0;
}

uint64_t uhe_state_hash(const UheSession* session)
{
    return session != nullptr ? session->Sim->GetStateHash() : 0;
}

int uhe_find(UheSession* session, const char* name, uint64_t* entity)
{
    return Guard(
        [&]
        {
            if (session == nullptr || name == nullptr || entity == nullptr)
                return Fail("uhe_find needs a session, a name and somewhere to write the entity");
            Scene& scene = session->Sim->GetScene();
            auto view = scene.GetRegistry().view<TagComponent, IDComponent>();
            uint64_t found = 0;
            for (auto handle : view)
            {
                if (view.get<TagComponent>(handle).Tag != name)
                    continue;
                // A name is how a trainer addresses a part of the robot; two
                // with the same name would make it drive whichever came first.
                if (found != 0)
                    return Fail(std::string("more than one entity is called '") + name + "'");
                found = view.get<IDComponent>(handle).ID;
            }
            if (found == 0)
                return Fail(std::string("no entity is called '") + name + "'");
            *entity = found;
            return 0;
        });
}

int uhe_body_state(UheSession* session, uint64_t entity, float out[13])
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            const auto state = Physics::GetBodyState(session->Sim->GetScene(), Handle(*resolved));
            if (!state)
                return NoBody(*resolved);
            const float values[13] = {state->Position.x,       state->Position.y,        state->Position.z,
                                      state->Rotation.x,       state->Rotation.y,        state->Rotation.z,
                                      state->Rotation.w,       state->LinearVelocity.x,  state->LinearVelocity.y,
                                      state->LinearVelocity.z, state->AngularVelocity.x, state->AngularVelocity.y,
                                      state->AngularVelocity.z};
            std::copy(std::begin(values), std::end(values), out);
            return 0;
        });
}

int uhe_apply_force(UheSession* session, uint64_t entity, float x, float y, float z)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            return Physics::AddForce(session->Sim->GetScene(), Handle(*resolved), {x, y, z}) ? 0 : NoBody(*resolved);
        });
}

int uhe_apply_torque(UheSession* session, uint64_t entity, float x, float y, float z)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            return Physics::AddTorque(session->Sim->GetScene(), Handle(*resolved), {x, y, z}) ? 0 : NoBody(*resolved);
        });
}

int uhe_imu(UheSession* session, uint64_t entity, float out[6])
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            const auto imu = Physics::ReadImu(session->Sim->GetScene(), Handle(*resolved));
            if (!imu)
                return NoBody(*resolved);
            const float values[6] = {imu->SpecificForce.x,   imu->SpecificForce.y,   imu->SpecificForce.z,
                                     imu->AngularVelocity.x, imu->AngularVelocity.y, imu->AngularVelocity.z};
            std::copy(std::begin(values), std::end(values), out);
            return 0;
        });
}

int uhe_raycast(UheSession* session, uint64_t entity, float dx, float dy, float dz, float max_distance, float* distance,
                uint64_t* hit_entity)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (distance == nullptr)
                return Fail("uhe_raycast needs somewhere to write the distance");
            Scene& scene = session->Sim->GetScene();
            // Walked now rather than read from the render cache, as the Lua Raycast does.
            const glm::mat4 world = scene.GetWorldSpaceTransformMatrix(*resolved);
            const glm::vec3 direction = glm::mat3(world) * glm::vec3(dx, dy, dz);
            const auto hit = Physics::CastRay(scene, glm::vec3(world[3]), direction, max_distance, Handle(*resolved));
            if (!hit)
                return 0;
            *distance = hit->Distance;
            if (hit_entity != nullptr)
            {
                const auto other = static_cast<entt::entity>(hit->Entity);
                const auto* id =
                    scene.GetRegistry().valid(other) ? scene.GetRegistry().try_get<IDComponent>(other) : nullptr;
                *hit_entity = id != nullptr ? id->ID : 0;
            }
            return 1;
        });
}

int uhe_set_body_pose(UheSession* session, uint64_t entity, const float pose[7])
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (pose == nullptr)
                return Fail("uhe_set_body_pose needs a pose");
            const glm::quat rotation(pose[6], pose[3], pose[4], pose[5]); // glm takes w first
            if (!(glm::length(rotation) > 1e-6f))
                return Fail("uhe_set_body_pose needs a non-zero rotation quaternion");
            return Physics::SetBodyPose(session->Sim->GetScene(), Handle(*resolved), {pose[0], pose[1], pose[2]},
                                        rotation)
                       ? 0
                       : NoBody(*resolved);
        });
}

int uhe_set_body_velocity(UheSession* session, uint64_t entity, const float velocity[6])
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (velocity == nullptr)
                return Fail("uhe_set_body_velocity needs a velocity");
            Scene& scene = session->Sim->GetScene();
            const u32 handle = Handle(*resolved);
            if (!Physics::SetLinearVelocity(scene, handle, {velocity[0], velocity[1], velocity[2]}))
                return NoBody(*resolved);
            Physics::SetAngularVelocity(scene, handle, {velocity[3], velocity[4], velocity[5]});
            return 0;
        });
}

int uhe_set_body_mass(UheSession* session, uint64_t entity, float mass)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (!(mass > 0.0f) || !std::isfinite(mass))
                return Fail("a mass must be positive and finite");
            if (Physics::SetBodyMass(session->Sim->GetScene(), Handle(*resolved), mass))
                return 0;
            return Fail("'" + resolved->GetComponent<TagComponent>().Tag + "' has no running dynamic 3D body");
        });
}

int uhe_set_body_friction(UheSession* session, uint64_t entity, float friction)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (!(friction >= 0.0f) || !std::isfinite(friction))
                return Fail("a friction must be zero or more, and finite");
            return Physics::SetBodyFriction(session->Sim->GetScene(), Handle(*resolved), friction) ? 0
                                                                                                   : NoBody(*resolved);
        });
}

int uhe_set_body_restitution(UheSession* session, uint64_t entity, float restitution)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (!(restitution >= 0.0f && restitution <= 1.0f))
                return Fail("a restitution must be from 0 to 1");
            return Physics::SetBodyRestitution(session->Sim->GetScene(), Handle(*resolved), restitution)
                       ? 0
                       : NoBody(*resolved);
        });
}

int uhe_set_gravity(UheSession* session, float x, float y, float z)
{
    return Guard(
        [&]
        {
            if (session == nullptr)
                return Fail("no session");
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
                return Fail("gravity must be finite");
            Physics::SetGravity(session->Sim->GetScene(), {x, y, z});
            return 0;
        });
}

int uhe_lidar(UheSession* session, uint64_t entity, uint32_t beams, float fov, uint32_t channels, float min_elevation,
              float max_elevation, float max_range, float* ranges)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (ranges == nullptr || beams == 0 || channels == 0)
                return Fail("uhe_lidar needs at least one beam and one channel, and somewhere to write them");
            if (!(max_range > 0.0f) || !std::isfinite(max_range))
                return Fail("uhe_lidar needs a positive, finite max_range");
            const Physics::LidarPattern pattern{beams, fov, channels, min_elevation, max_elevation, max_range};
            const auto hits = Physics::ScanLidar(session->Sim->GetScene(), Handle(*resolved), pattern,
                                                 {ranges, static_cast<size_t>(beams) * channels});
            if (!hits)
                return Fail("the scene has no running 3D physics world");
            return static_cast<int>(*hits);
        });
}

int uhe_set_joint_motor(UheSession* session, uint64_t entity, int mode, float target, float max_force)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            if (mode < 0 || mode > 2)
                return Fail("joint motor mode " + std::to_string(mode) + " is not 0, 1 or 2");
            auto* joint = resolved->TryGetComponent<Joint3DComponent>();
            if (joint == nullptr)
                return Fail("'" + resolved->GetComponent<TagComponent>().Tag + "' has no joint");
            joint->Motor = static_cast<Joint3DComponent::MotorMode>(mode);
            joint->MotorTarget = target;
            joint->MotorMaxForce = max_force;
            Physics::ApplyMotor(session->Sim->GetScene(), *joint);
            return 0;
        });
}

int uhe_joint_state(UheSession* session, uint64_t entity, float out[2])
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            const auto* joint = resolved->TryGetComponent<Joint3DComponent>();
            if (joint == nullptr || joint->RuntimeConstraint == nullptr)
                return Fail("'" + resolved->GetComponent<TagComponent>().Tag + "' has no running joint");
            out[0] = joint->RuntimePosition;
            out[1] = joint->RuntimeVelocity;
            return 0;
        });
}

int uhe_set_script_enabled(UheSession* session, uint64_t entity, int enabled)
{
    return Guard(
        [&]
        {
            auto resolved = Resolve(session, entity);
            if (!resolved)
                return -1;
            auto* script = resolved->TryGetComponent<ScriptComponent>();
            if (script == nullptr)
                return Fail("'" + resolved->GetComponent<TagComponent>().Tag + "' has no script");
            script->Enabled = enabled != 0;
            return 0;
        });
}
