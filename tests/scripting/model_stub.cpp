// The model and texture half of the GPU-facing stubs, for the scripting harness
// only: tests/scene compiles the real glTF loader instead, with tests/gltf's
// GPU stubs, because its mesh colliders read their geometry from model files.
#include "UHE/Renderer/Texture.h"
#include "UHE/Renderer3D/LoadModel.h"

namespace UHE
{
// Pure factories in the real engine; the harness never creates GPU textures,
// so every factory returns null (callers null-check already).
Ref<Texture2D> Texture2D::Create(const std::string&, const RHI::SamplerDesc&)
{
    return nullptr;
}
Ref<Texture2D> Texture2D::Create(u32, u32, const RHI::SamplerDesc&)
{
    return nullptr;
}
Ref<Texture2D> Texture2D::CreateFromMemory(const void*, size_t, const RHI::SamplerDesc&)
{
    return nullptr;
}
} // namespace UHE

namespace UHE::RD3d
{
// Kept on the CPU only (no device to upload to), laid out as the real model
// lays it out: the geometry owns the vertices and the mesh borrows them, so a
// mesh collider reads it as it would a loaded model.
bool Model::LoadFromPrimitives(const std::string& name, std::vector<Primitive> primitives,
                               std::vector<Material> materials)
{
    m_LoadedMaterials = std::move(materials);
    Geometry geometry;
    geometry.name = name;
    for (Primitive& prim : primitives)
        if (!prim.vertices.empty() && !prim.indices.empty())
            geometry.primitive.push_back(std::move(prim));
    if (geometry.primitive.empty())
        return false;
    Mesh mesh;
    mesh.name = name;
    mesh.geometryIndex = m_Geometry.size();
    mesh.primitive.resize(geometry.primitive.size());
    m_Geometry.push_back(std::move(geometry));
    m_LoadedMeshes.push_back(std::move(mesh));
    return true;
}
// SceneSerializer loads the models a scene declares; nothing here looks at them.
bool Model::loadModel(const std::filesystem::path&, const ModelLoadOptions&)
{
    return false;
}
Model::~Model()
{
    // Real dtor destroys GPU buffers via the device; headless tests never
    // load a model, so releasing the CPU-side vectors is enough.
    m_LoadedMeshes.clear();
    m_LoadedMaterials.clear();
    m_Nodes.clear();
    m_RootNodes.clear();
    m_NodeToMesh.clear();
}
} // namespace UHE::RD3d
