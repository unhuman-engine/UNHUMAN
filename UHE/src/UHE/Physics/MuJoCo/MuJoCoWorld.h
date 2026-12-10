#pragma once

#include <filesystem>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include "UHE/Core/Core.h"

struct mjModel_;
struct mjData_;

namespace UHE::Physics
{

/**
 * @brief One MuJoCo simulation: a compiled MJCF or URDF model and its state.
 *
 * The optional physics backend for articulated robots (UHE_MUJOCO; see
 * docs/BUILDING.md). It lives in its own library, uhe_mujoco, so libUHE and
 * the games it exports never need MuJoCo.
 *
 * MuJoCo is Z-up and the engine is Y-up: everything this class returns in
 * engine space is MuJoCo's (x, y, z) as (x, z, -y), a rotation about X.
 * Joint positions, velocities and controls are MuJoCo's own, unconverted.
 */
class MuJoCoWorld
{
public:
    struct Pose
    {
        glm::vec3 Position{0.0f};
        glm::quat Rotation{1.0f, 0.0f, 0.0f, 0.0f};
    };

    /// @brief Loads an MJCF or URDF file; assets resolve relative to it. Null and \p error on failure.
    static std::unique_ptr<MuJoCoWorld> LoadFile(const std::filesystem::path& path, std::string& error);
    /// @brief Loads an MJCF or URDF document held in memory. Null and \p error on failure.
    static std::unique_ptr<MuJoCoWorld> LoadString(std::string_view xml, std::string& error);

    ~MuJoCoWorld();
    MuJoCoWorld(const MuJoCoWorld&) = delete;
    MuJoCoWorld& operator=(const MuJoCoWorld&) = delete;

    /// @brief Back to the model's initial state, time 0.
    void Reset();
    /// @brief Advances \p count timesteps with the current controls.
    void Step(u32 count = 1);

    [[nodiscard]] double GetTime() const;
    [[nodiscard]] double GetTimestep() const;

    [[nodiscard]] int GetBodyCount() const;
    /// @return the body's index, or -1
    [[nodiscard]] int FindBody(std::string_view name) const;
    /// @return the joint's index, or -1
    [[nodiscard]] int FindJoint(std::string_view name) const;
    /// @return the actuator's index into GetControls(), or -1
    [[nodiscard]] int FindActuator(std::string_view name) const;

    /// @brief A body's world pose in engine space, for the current joint positions.
    [[nodiscard]] Pose GetBodyPose(int body) const;
    /// @brief Where joint \p joint starts in GetJointPositions(); a free joint spans 7 entries, a hinge 1.
    [[nodiscard]] int GetJointPositionIndex(int joint) const;
    /// @brief Where joint \p joint starts in GetJointVelocities(); a free joint spans 6 entries, a hinge 1.
    [[nodiscard]] int GetJointVelocityIndex(int joint) const;

    [[nodiscard]] std::span<const double> GetJointPositions() const;
    [[nodiscard]] std::span<const double> GetJointVelocities() const;
    /// @brief Actuator inputs, applied from the next Step on.
    [[nodiscard]] std::span<double> GetControls();

    /// @brief A hash of the full physical state (time, positions, velocities, activations).
    /// Equal hashes after equal inputs are what a reproducible run means.
    [[nodiscard]] u64 GetStateHash() const;

    /// @brief A MuJoCo position or direction in engine space.
    [[nodiscard]] static glm::vec3 ToEngine(const double* xyz);
    /// @brief A MuJoCo quaternion (w, x, y, z) in engine space.
    [[nodiscard]] static glm::quat ToEngineRotation(const double* wxyz);

private:
    MuJoCoWorld(mjModel_* model, mjData_* data);

    mjModel_* m_Model;
    mjData_* m_Data;
};

} // namespace UHE::Physics
