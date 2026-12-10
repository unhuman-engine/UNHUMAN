#include "MuJoCoWorld.h"
#include <array>
#include <cstddef>
#include <cstring>
#include <mujoco/mujoco.h>
#include <vector>

namespace UHE::Physics
{

namespace
{
/// @brief MuJoCo writes its compile errors into a caller's buffer; 1000 bytes is its own samples' size.
using ErrorBuffer = std::array<char, 1000>;
} // namespace

std::unique_ptr<MuJoCoWorld> MuJoCoWorld::LoadFile(const std::filesystem::path& path, std::string& error)
{
    ErrorBuffer message{};
    mjModel* model = mj_loadXML(path.string().c_str(), nullptr, message.data(), static_cast<int>(message.size()));
    if (model == nullptr)
    {
        error = message[0] != '\0' ? message.data() : "MuJoCo could not load " + path.string();
        return nullptr;
    }
    return std::unique_ptr<MuJoCoWorld>(new MuJoCoWorld(model, mj_makeData(model)));
}

std::unique_ptr<MuJoCoWorld> MuJoCoWorld::LoadString(std::string_view xml, std::string& error)
{
    // MuJoCo parses from a file name; a virtual file system holds the document under one.
    mjVFS vfs;
    mj_defaultVFS(&vfs);
    constexpr const char* kName = "model.xml";
    if (mj_addBufferVFS(&vfs, kName, xml.data(), static_cast<int>(xml.size())) != 0)
    {
        mj_deleteVFS(&vfs);
        error = "MuJoCo could not hold the document in memory";
        return nullptr;
    }
    ErrorBuffer message{};
    mjModel* model = mj_loadXML(kName, &vfs, message.data(), static_cast<int>(message.size()));
    mj_deleteVFS(&vfs);
    if (model == nullptr)
    {
        error = message[0] != '\0' ? message.data() : "MuJoCo could not load the document";
        return nullptr;
    }
    return std::unique_ptr<MuJoCoWorld>(new MuJoCoWorld(model, mj_makeData(model)));
}

MuJoCoWorld::MuJoCoWorld(mjModel_* model, mjData_* data) : m_Model(model), m_Data(data)
{
    // Body poses are valid from the start, before any step.
    mj_kinematics(m_Model, m_Data);
}

MuJoCoWorld::~MuJoCoWorld()
{
    mj_deleteData(m_Data);
    mj_deleteModel(m_Model);
}

void MuJoCoWorld::Reset()
{
    mj_resetData(m_Model, m_Data);
    mj_kinematics(m_Model, m_Data);
}

void MuJoCoWorld::Step(u32 count)
{
    for (u32 i = 0; i < count; ++i)
        mj_step(m_Model, m_Data);
    // mj_step leaves the body poses of the state it started from: it computes
    // them, then integrates. One kinematics pass makes them match the joint
    // positions again; the next mj_step recomputes everything from those, so
    // the simulation itself is unchanged.
    if (count > 0)
        mj_kinematics(m_Model, m_Data);
}

double MuJoCoWorld::GetTime() const
{
    return m_Data->time;
}

double MuJoCoWorld::GetTimestep() const
{
    return m_Model->opt.timestep;
}

int MuJoCoWorld::GetBodyCount() const
{
    return static_cast<int>(m_Model->nbody);
}

int MuJoCoWorld::FindBody(std::string_view name) const
{
    return mj_name2id(m_Model, mjOBJ_BODY, std::string(name).c_str());
}

int MuJoCoWorld::FindJoint(std::string_view name) const
{
    return mj_name2id(m_Model, mjOBJ_JOINT, std::string(name).c_str());
}

int MuJoCoWorld::FindActuator(std::string_view name) const
{
    return mj_name2id(m_Model, mjOBJ_ACTUATOR, std::string(name).c_str());
}

MuJoCoWorld::Pose MuJoCoWorld::GetBodyPose(int body) const
{
    if (body < 0 || body >= m_Model->nbody)
        return {};
    const auto index = static_cast<std::ptrdiff_t>(body);
    return {ToEngine(m_Data->xpos + 3 * index), ToEngineRotation(m_Data->xquat + 4 * index)};
}

int MuJoCoWorld::GetJointPositionIndex(int joint) const
{
    return joint >= 0 && joint < m_Model->njnt ? m_Model->jnt_qposadr[joint] : -1;
}

int MuJoCoWorld::GetJointVelocityIndex(int joint) const
{
    return joint >= 0 && joint < m_Model->njnt ? m_Model->jnt_dofadr[joint] : -1;
}

std::span<const double> MuJoCoWorld::GetJointPositions() const
{
    return {m_Data->qpos, static_cast<size_t>(m_Model->nq)};
}

std::span<const double> MuJoCoWorld::GetJointVelocities() const
{
    return {m_Data->qvel, static_cast<size_t>(m_Model->nv)};
}

std::span<double> MuJoCoWorld::GetControls()
{
    return {m_Data->ctrl, static_cast<size_t>(m_Model->nu)};
}

u64 MuJoCoWorld::GetStateHash() const
{
    const int size = mj_stateSize(m_Model, mjSTATE_FULLPHYSICS);
    std::vector<mjtNum> state(static_cast<size_t>(size));
    mj_getState(m_Model, m_Data, state.data(), mjSTATE_FULLPHYSICS);

    // FNV-1a over the bit patterns: a hash of the values would call 0.0 and
    // -0.0 equal, and a reproducible run is bit for bit.
    u64 hash = 1469598103934665603ull;
    for (const mjtNum value : state)
    {
        unsigned char bytes[sizeof(mjtNum)];
        std::memcpy(bytes, &value, sizeof(mjtNum));
        for (const unsigned char byte : bytes)
            hash = (hash ^ byte) * 1099511628211ull;
    }
    return hash;
}

glm::vec3 MuJoCoWorld::ToEngine(const double* xyz)
{
    return {static_cast<float>(xyz[0]), static_cast<float>(xyz[2]), static_cast<float>(-xyz[1])};
}

glm::quat MuJoCoWorld::ToEngineRotation(const double* wxyz)
{
    // The change of axes is a rotation, so a quaternion's axis turns like a
    // vector and its angle stays: (w, x, y, z) -> (w, x, z, -y).
    return {static_cast<float>(wxyz[0]), static_cast<float>(wxyz[1]), static_cast<float>(wxyz[3]),
            static_cast<float>(-wxyz[2])};
}

} // namespace UHE::Physics
