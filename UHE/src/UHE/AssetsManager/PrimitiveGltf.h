#pragma once

#include <array>
#include <filesystem>
#include <glm/glm.hpp>
#include <span>
#include <string>
#include "UHE/Core/Core.h"

namespace UHE
{
/// @brief The shapes WritePrimitiveGltf can write.
enum class PrimitiveShape : u8
{
    Plane,    ///< 1 x 1 on XZ, facing +Y
    Cube,     ///< 1 x 1 x 1, centred on the origin
    Sphere,   ///< diameter 1, centred on the origin
    Cylinder, ///< diameter 1 and 1 tall along Y, centred on the origin
};

/**
 * @brief Writes a unit shape as `<path>` (.gltf) plus a `.bin` beside it.
 *
 * Positions, normals, UVs and 16-bit indices, with one material of colour
 * \p baseColor (linear RGBA) and the given roughness. Used for the starter
 * content of a new project, so it has something lit to look at without
 * depending on the engine's sample models, and for the visuals of an
 * imported robot, scaled by their entities.
 *
 * @return false (with \p error set) when a file cannot be written.
 */
UHE_API bool WritePrimitiveGltf(const std::filesystem::path& path, PrimitiveShape shape,
                                const std::array<float, 4>& baseColor, float roughness, std::string* error = nullptr);

/// @brief How WriteMeshGltf gives a mesh its normals.
enum class MeshShading : u8
{
    Smooth, ///< the vertices as given, shared between triangles, each normal area-weighted over them
    Flat,   ///< three vertices of its own per triangle, with its face normal, as CAD parts are drawn
};

/**
 * @brief Writes a triangle mesh as WritePrimitiveGltf writes a shape, with 32-bit indices.
 *
 * \p indices holds three per triangle into \p positions, counter-clockwise
 * seen from outside. UVs are zero: the mesh is coloured by its material.
 *
 * @return false (with \p error set) when a file cannot be written.
 */
UHE_API bool WriteMeshGltf(const std::filesystem::path& path, std::span<const glm::vec3> positions,
                           std::span<const u32> indices, MeshShading shading, const std::array<float, 4>& baseColor,
                           float roughness, std::string* error = nullptr);
} // namespace UHE
