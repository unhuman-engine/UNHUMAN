#pragma once
/**
 * @file UrdfImport.h
 * @brief Builds a URDF robot out of entities that simulate on the Jolt path.
 *
 * One entity per link, named after it, under a root entity named after the
 * robot. A link gets a rigid body with its first box, sphere or cylinder
 * collision as the collider, the mass properties of its `<inertial>`, and a
 * Joint3DComponent for the joint that makes it a child. Box, sphere and
 * cylinder visuals become glTF models on child entities of their link.
 * Meshes, planar joints and anything else Jolt or the components cannot
 * represent are skipped with a warning; malformed input is an error.
 *
 * URDF is Z-up and converted exactly as the MuJoCo backend converts
 * (Physics/ZUp.h), so one robot faces the same way in either backend.
 */
#include <filesystem>
#include <glm/glm.hpp>
#include <string>
#include "UHE/Core/Core.h"
#include "UHE/Scene/Entity.h"

namespace UHE::Physics
{
struct UrdfImportOptions
{
    glm::vec3 Position{0.0f}; ///< the root entity's, where the URDF origin goes
    glm::vec3 Rotation{0.0f}; ///< the root entity's, Euler radians like TransformComponent
    /// Welds the root link to the world, as for an arm bolted to a table. A
    /// root link named "world" is the world whatever this says, as in Gazebo.
    bool FixedBase = false;
    /// Visuals are written to `<VisualFolder>/<robot>/`; empty imports no visuals.
    std::filesystem::path VisualFolder;
    /// Model paths are stored relative to this folder (the project's assets) when they lie inside it.
    std::filesystem::path AssetRoot;
};

/**
 * @brief Imports the robot described by \p urdf into \p scene.
 *
 * The links with bodies are children of the root entity, which carries the
 * placement, each with its pose in the robot's frame.
 *
 * @return The root entity, or an empty entity with \p error set; nothing is
 *         added to the scene then.
 */
UHE_API Entity ImportUrdf(Scene& scene, const std::filesystem::path& urdf, const UrdfImportOptions& options,
                          std::string& error);
} // namespace UHE::Physics
