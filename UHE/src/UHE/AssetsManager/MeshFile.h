#pragma once
/**
 * @file MeshFile.h
 * @brief Readers for the triangle mesh formats robot descriptions use: STL and Wavefront OBJ.
 *
 * Both read positions and triangles only; normals, texture coordinates and
 * materials are left to whoever draws the mesh. The input is bounded, because
 * it comes from files a user downloaded, and every error names where it was
 * found: "line N: ..." in text, "offset N: ..." in a binary STL.
 */
#include <glm/glm.hpp>
#include <string>
#include <string_view>
#include <vector>
#include "UHE/Core/Core.h"

namespace UHE::MeshFile
{
struct Mesh
{
    std::vector<glm::vec3> Positions; ///< every one used by a triangle
    std::vector<u32> Indices;         ///< three per triangle, counter-clockwise seen from outside
};

struct Limits
{
    size_t MaxBytes = size_t{256} << 20;
    u32 MaxTriangles = u32{8} << 20;
};

/**
 * @brief Reads a binary or an ASCII STL.
 *
 * A file whose size is exactly what its triangle count implies is binary,
 * whatever its header says (binary headers often start with "solid" too);
 * any other is ASCII when it starts with "solid" and holds no NUL byte, and
 * a binary file of the wrong size otherwise. Corners at the same position
 * share a vertex.
 */
UHE_API bool ReadStl(std::string_view bytes, Mesh& mesh, std::string& error, const Limits& limits = {});

/**
 * @brief Reads the vertices and faces of a Wavefront OBJ.
 *
 * Faces may give their corners as `v`, `v/vt`, `v//vn` or `v/vt/vn`, with
 * negative indices counting back from the last vertex so far; a polygon is
 * split into a fan of triangles. Every other statement (groups, materials,
 * texture coordinates, normals, lines) is skipped.
 */
UHE_API bool ReadObj(std::string_view text, Mesh& mesh, std::string& error, const Limits& limits = {});
} // namespace UHE::MeshFile
