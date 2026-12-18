/**
 * @file fuzz_mesh_file.cpp
 * @brief libFuzzer target: the STL and OBJ readers robot meshes go through.
 *
 * A URDF's meshes are files someone downloaded, read before anything checks
 * them. Every input goes to both readers. A mesh read must hold whole
 * triangles naming vertices it has, every vertex finite and used, within the
 * limits it was read with; a failure must say where.
 */
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "UHE/AssetsManager/MeshFile.h"

namespace
{
void Check(bool read, const UHE::MeshFile::Mesh& mesh, const std::string& error, const UHE::MeshFile::Limits& limits)
{
    if (!read)
    {
        if (!error.starts_with("line ") && !error.starts_with("offset "))
            __builtin_trap();
        return;
    }
    if (mesh.Indices.empty() || mesh.Indices.size() % 3 != 0 || mesh.Indices.size() / 3 > limits.MaxTriangles)
        __builtin_trap();
    std::vector<bool> used(mesh.Positions.size(), false);
    for (const u32 index : mesh.Indices)
    {
        if (index >= mesh.Positions.size())
            __builtin_trap();
        used[index] = true;
    }
    for (size_t i = 0; i < mesh.Positions.size(); ++i)
    {
        const glm::vec3& p = mesh.Positions[i];
        if (!used[i] || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            __builtin_trap();
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    // Small limits, so the fuzzer reaches them with inputs of the size it makes.
    UHE::MeshFile::Limits limits;
    limits.MaxBytes = 1 << 16;
    limits.MaxTriangles = 64;
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    UHE::MeshFile::Mesh mesh;
    std::string error;
    Check(UHE::MeshFile::ReadStl(bytes, mesh, error, limits), mesh, error, limits);
    Check(UHE::MeshFile::ReadObj(bytes, mesh, error, limits), mesh, error, limits);
    return 0;
}
