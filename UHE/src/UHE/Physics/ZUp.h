#pragma once
/**
 * @file ZUp.h
 * @brief The one change of axes between Z-up robot formats and the engine.
 *
 * URDF and MuJoCo are Z-up; the engine is Y-up. Both importers convert with
 * these at the boundary, so one robot faces the same way in either backend:
 * forward (+X) stays +X, up (+Z) becomes +Y and left (+Y) becomes -Z. They
 * keep double precision; the caller narrows when the value reaches a component.
 */
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace UHE::Physics
{
/// @brief A Z-up position or direction in engine space: (x, y, z) -> (x, z, -y).
[[nodiscard]] inline glm::dvec3 ZUpToEngine(const glm::dvec3& v)
{
    return {v.x, v.z, -v.y};
}

/// @brief A Z-up scale per axis in engine space: (x, y, z) -> (x, z, y), since a scale has no direction.
[[nodiscard]] inline glm::dvec3 ZUpScaleToEngine(const glm::dvec3& s)
{
    return {s.x, s.z, s.y};
}

/// @brief A Z-up rotation in engine space.
[[nodiscard]] inline glm::dquat ZUpToEngine(const glm::dquat& q)
{
    // The change of axes is a rotation, so a quaternion's axis turns like a
    // vector and its angle stays: (w, x, y, z) -> (w, x, z, -y).
    return {q.w, q.x, q.z, -q.y};
}
} // namespace UHE::Physics
