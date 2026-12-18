#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/quaternion.hpp>
#include <optional>
#include <span>
#include "UHE/Core/Core.h"

namespace UHE
{
class Scene;
class Entity;
struct Joint3DComponent;
} // namespace UHE

namespace UHE::Physics
{
// ─── Joints and sensors for robot simulation (issue #69) ────────────────
// Jolt constraints built from Joint3DComponents, and the per-tick sensor
// readings (joint encoders, IMU) scripts read. Everything here runs on the
// simulation tick, so a run is reproducible tick for tick.

/// @brief Builds every Joint3DComponent's constraint. Call after the bodies exist (Scene::OnRuntimeStart).
UHE_API void CreateJoints(Scene& scene);

/// @brief Removes the constraints attached to \p entity, its own and those naming it. Before its body goes.
UHE_API void DestroyJointsOf(Scene& scene, Entity entity);

/// @brief Removes every constraint (Scene::OnRuntimeStop, before the world goes).
UHE_API void DestroyAllJoints(Scene& scene);

/// @brief Reads encoders and IMUs after a physics step of \p dt seconds.
UHE_API void UpdateSensors(Scene& scene, float dt);

/// @brief Applies the component's Motor, MotorTarget and MotorMaxForce to its running constraint.
UHE_API void ApplyMotor(Scene& scene, Joint3DComponent& joint);

/// @brief What a ray from \p origin along \p direction hit first.
struct RayHit
{
    float Distance = 0.0f;
    glm::vec3 Point{0.0f};
    glm::vec3 Normal{0.0f};
    u32 Entity = 0; ///< entt::entity of the body hit, as an integer
};

/**
 * @brief Casts a ray against the running 3D world (a range sensor, one lidar beam).
 * @param ignoreEntity an entt::entity whose body the ray passes through (the sensor's own), or ~0u
 * @return the nearest hit within \p maxDistance, or nothing
 */
UHE_API std::optional<RayHit> CastRay(Scene& scene, const glm::vec3& origin, const glm::vec3& direction,
                                      float maxDistance, u32 ignoreEntity = ~0u);

/**
 * @brief The beams of a scanning range finder, in the sensor's frame: forward
 * is -Z, up is +Y, azimuth grows to the left (counter-clockwise seen from above).
 */
struct LidarPattern
{
    /// Azimuths per channel, from -HorizontalFov/2 to +HorizontalFov/2. A full
    /// turn spaces them evenly with no beam repeated, starting behind the sensor.
    u32 Beams = 360;
    float HorizontalFov = glm::two_pi<float>(); ///< radians
    /// Elevations, evenly from MinElevation to MaxElevation (radians, positive
    /// up); a single channel looks along their middle.
    u32 Channels = 1;
    float MinElevation = 0.0f;
    float MaxElevation = 0.0f;
    float MaxRange = 30.0f; ///< metres; a beam that hits nothing reads this
};

/**
 * @brief Scans from \p sensor's pose this tick, past its own body.
 * @param ranges Beams * Channels distances, a channel at a time from the
 * lowest, each channel's beams in azimuth order
 * @return how many beams hit, or nothing when there is no running 3D world
 */
UHE_API std::optional<u32> ScanLidar(Scene& scene, u32 sensor, const LidarPattern& pattern, std::span<float> ranges);

// ─── Rigid bodies from outside the scene step ───────────────────────────
// What a controller reads and drives: a Lua script, a trainer through the
// C API (Sim/SimApi.h). Each takes an entt::entity as an integer and answers
// nothing (or false) for an entity with no running 3D body.

/// @brief A body's pose and velocities, world space, as the last tick left them.
struct BodyState
{
    glm::vec3 Position{0.0f};
    glm::quat Rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 LinearVelocity{0.0f};  ///< m/s
    glm::vec3 AngularVelocity{0.0f}; ///< rad/s
};
UHE_API std::optional<BodyState> GetBodyState(Scene& scene, u32 entity);

/// @brief Adds a world-space force (N) for the next tick, waking the body.
UHE_API bool AddForce(Scene& scene, u32 entity, const glm::vec3& force);
/// @brief Adds a world-space torque (N·m) for the next tick, waking the body.
UHE_API bool AddTorque(Scene& scene, u32 entity, const glm::vec3& torque);
/// @brief Sets the world-space velocity outright (m/s), waking the body.
UHE_API bool SetLinearVelocity(Scene& scene, u32 entity, const glm::vec3& velocity);
/// @brief Sets the world-space spin outright (rad/s), waking the body.
UHE_API bool SetAngularVelocity(Scene& scene, u32 entity, const glm::vec3& velocity);
/**
 * @brief Moves the body to a world-space pose at once, waking it, and its
 * transform with it, so a ray or a script this tick already sees it there.
 * A teleport: it keeps its velocity and pushes nothing on the way.
 */
UHE_API bool SetBodyPose(Scene& scene, u32 entity, const glm::vec3& position, const glm::quat& rotation);

// Physical properties for domain randomization. They last until the run
// ends: SimSession::Reset plays a fresh copy of the scene as loaded.

/// @brief Scales a dynamic body's mass and inertia together to \p mass (kg).
UHE_API bool SetBodyMass(Scene& scene, u32 entity, float mass);
UHE_API bool SetBodyFriction(Scene& scene, u32 entity, float friction);
UHE_API bool SetBodyRestitution(Scene& scene, u32 entity, float restitution);
/// @brief The world's gravity and the IMUs' reference for it (m/s^2).
UHE_API void SetGravity(Scene& scene, const glm::vec3& gravity);

/// @brief What an IMU fixed to the body reads, in the body's frame.
struct ImuReading
{
    /// Accelerometer: acceleration minus gravity, so +9.81 up at rest (m/s^2).
    glm::vec3 SpecificForce{0.0f};
    glm::vec3 AngularVelocity{0.0f}; ///< gyro, rad/s
};
UHE_API std::optional<ImuReading> ReadImu(Scene& scene, u32 entity);

} // namespace UHE::Physics
