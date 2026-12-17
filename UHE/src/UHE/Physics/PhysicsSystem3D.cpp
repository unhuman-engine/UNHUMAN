#include "uhepch.h"
#include "PhysicsSystem3D.h"
#include "UHE/Core/Log.h"

// Jolt includes
// clang-format off
#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>
#include <algorithm>
#include <cstdarg>
#include <mutex>
// clang-format on
// Disable common warnings triggered by Jolt
#ifdef JPH_COMPILER_MSVC
    #pragma warning(disable : 4244)
#endif

namespace UHE
{
namespace Physics
{

// Layer definitions
namespace Layers
{
static constexpr JPH::ObjectLayer NON_MOVING = 0;
static constexpr JPH::ObjectLayer MOVING = 1;
static constexpr JPH::ObjectLayer NUM_LAYERS = 2;
} // namespace Layers

namespace BroadPhaseLayers
{
static constexpr JPH::BroadPhaseLayer NON_MOVING(0);
static constexpr JPH::BroadPhaseLayer MOVING(1);
static constexpr uint32_t NUM_LAYERS(2);
} // namespace BroadPhaseLayers

// Boilerplate Jolt interfaces
class BPLayerInterfaceImpl final : public JPH::BroadPhaseLayerInterface
{
public:
    BPLayerInterfaceImpl()
    {
        mObjectToBroadPhase[Layers::NON_MOVING] = BroadPhaseLayers::NON_MOVING;
        mObjectToBroadPhase[Layers::MOVING] = BroadPhaseLayers::MOVING;
    }

    uint32_t GetNumBroadPhaseLayers() const override { return BroadPhaseLayers::NUM_LAYERS; }

    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer inLayer) const override
    {
        UHE_CORE_ASSERT(inLayer < Layers::NUM_LAYERS, "Invalid layer");
        return mObjectToBroadPhase[inLayer];
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer inLayer) const override
    {
        switch (static_cast<JPH::BroadPhaseLayer::Type>(inLayer))
        {
            case static_cast<JPH::BroadPhaseLayer::Type>(BroadPhaseLayers::NON_MOVING):
                return "NON_MOVING";
            case static_cast<JPH::BroadPhaseLayer::Type>(BroadPhaseLayers::MOVING):
                return "MOVING";
            default:
                UHE_CORE_ASSERT(false, "Invalid broad phase layer");
                return "INVALID";
        }
    }
#endif

private:
    JPH::BroadPhaseLayer mObjectToBroadPhase[Layers::NUM_LAYERS];
};

class ObjectVsBroadPhaseLayerFilterImpl : public JPH::ObjectVsBroadPhaseLayerFilter
{
public:
    bool ShouldCollide(JPH::ObjectLayer inLayer1, JPH::BroadPhaseLayer inLayer2) const override
    {
        switch (inLayer1)
        {
            case Layers::NON_MOVING:
                return inLayer2 == BroadPhaseLayers::MOVING;
            case Layers::MOVING:
                return true;
            default:
                UHE_CORE_ASSERT(false, "Invalid layer");
                return false;
        }
    }
};

class ObjectLayerPairFilterImpl : public JPH::ObjectLayerPairFilter
{
public:
    bool ShouldCollide(JPH::ObjectLayer inObject1, JPH::ObjectLayer inObject2) const override
    {
        switch (inObject1)
        {
            case Layers::NON_MOVING:
                return inObject2 == Layers::MOVING;
            case Layers::MOVING:
                return true;
            default:
                UHE_CORE_ASSERT(false, "Invalid layer");
                return false;
        }
    }
};

static void TraceImpl(const char* inFMT, ...)
{
    va_list list;
    va_start(list, inFMT);
    char buffer[1024];
    vsnprintf(buffer, sizeof(buffer), inFMT, list);
    va_end(list);
    UHE_CORE_INFO("JoltPhysics: {0}", buffer);
}

#ifdef JPH_ENABLE_ASSERTS
static bool AssertFailedImpl(const char* inExpression, const char* inMessage, const char* inFile, uint32_t inLine)
{
    UHE_CORE_ERROR("JoltPhysics Assert: {0}:{1}: ({2}) {3}", inFile, inLine, inExpression,
                   (inMessage != nullptr ? inMessage : ""));
    return true; // Trigger breakpoint
}
#endif

namespace
{
u64 PairKey(u32 first, u32 second)
{
    return (static_cast<u64>(first) << 32) | second;
}
} // namespace

/// @brief Buffers the contacts Jolt reports from its worker threads, for CollectContactEvents.
class ContactRecorder final : public JPH::ContactListener
{
public:
    struct Record
    {
        u64 Pair = 0;      ///< PairKey of the two body ids; Jolt gives body 1 the lower one
        u64 SubShapes = 0; ///< PairKey of the two sub-shape ids
        bool Added = false;
        bool Trigger = false;
        ContactEvent Contact; ///< entities, point, normal and speed; added contacts only
    };

    void OnContactAdded(const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold,
                        JPH::ContactSettings& /*settings*/) override
    {
        Record record;
        record.Pair = PairKey(body1.GetID().GetIndexAndSequenceNumber(), body2.GetID().GetIndexAndSequenceNumber());
        record.SubShapes = PairKey(manifold.mSubShapeID1.GetValue(), manifold.mSubShapeID2.GetValue());
        record.Added = true;
        record.Trigger = body1.IsSensor() || body2.IsSensor();
        record.Contact.EntityA = static_cast<u32>(body1.GetUserData());
        record.Contact.EntityB = static_cast<u32>(body2.GetUserData());

        const JPH::uint count = manifold.mRelativeContactPointsOn1.size();
        JPH::RVec3 point = manifold.mBaseOffset;
        if (count > 0)
        {
            // Halfway between the two surfaces, averaged over the manifold.
            JPH::Vec3 sum = JPH::Vec3::sZero();
            for (JPH::uint i = 0; i < count; ++i)
                sum += manifold.mRelativeContactPointsOn1[i] + manifold.mRelativeContactPointsOn2[i];
            point += sum / static_cast<float>(2 * count);
        }
        const JPH::Vec3 normal = manifold.mWorldSpaceNormal;
        // The velocities are from before the solver resolves this contact: the impact, not the rebound.
        const float approach = (body1.GetPointVelocity(point) - body2.GetPointVelocity(point)).Dot(normal);
        record.Contact.Point = glm::vec3(point.GetX(), point.GetY(), point.GetZ());
        record.Contact.Normal = glm::vec3(normal.GetX(), normal.GetY(), normal.GetZ());
        record.Contact.Speed = std::max(approach, 0.0f);

        const std::scoped_lock lock(m_Mutex);
        m_Records.push_back(record);
    }

    void OnContactRemoved(const JPH::SubShapeIDPair& pair) override
    {
        Record record;
        record.Pair =
            PairKey(pair.GetBody1ID().GetIndexAndSequenceNumber(), pair.GetBody2ID().GetIndexAndSequenceNumber());
        record.SubShapes = PairKey(pair.GetSubShapeID1().GetValue(), pair.GetSubShapeID2().GetValue());

        const std::scoped_lock lock(m_Mutex);
        m_Records.push_back(record);
    }

    /// @brief What the last step reported; read and cleared on the main thread once the step is over.
    std::vector<Record>& Records() { return m_Records; }

private:
    std::mutex m_Mutex;
    std::vector<Record> m_Records;
};

// -- Engine System --

namespace
{
/// @brief One worker pool for every scene's world. A pool per scene meant an
/// editor in play mode (edit scene + runtime copy) ran two sets of cores-1
/// threads. Worlds are stepped one after another on the main thread, so they
/// can share it.
JPH::JobSystemThreadPool* s_JobSystem = nullptr;

JPH::JobSystemThreadPool* SharedJobSystem()
{
    if (s_JobSystem == nullptr)
    {
        // hardware_concurrency() may be 0 ("unknown"): at least one worker.
        const int cores = static_cast<int>(std::thread::hardware_concurrency());
        s_JobSystem =
            new JPH::JobSystemThreadPool(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, std::max(1, cores - 1));
    }
    return s_JobSystem;
}
} // namespace

void PhysicsSystem3D::Init()
{
    JPH::RegisterDefaultAllocator();

    JPH::Trace = TraceImpl;
    JPH_IF_ENABLE_ASSERTS(JPH::AssertFailed = AssertFailedImpl;)

    JPH::Factory::sInstance = new JPH::Factory();
    JPH::RegisterTypes();

    UHE_CORE_INFO("JoltPhysics initialized successfully.");
}

void PhysicsSystem3D::Shutdown()
{
    // Every world must be gone by now; the pool's threads are joined here.
    delete s_JobSystem;
    s_JobSystem = nullptr;

    JPH::UnregisterTypes();
    delete JPH::Factory::sInstance;
    JPH::Factory::sInstance = nullptr;
}

PhysicsSystem3D::~PhysicsSystem3D()
{
    ShutdownScene();
}

void PhysicsSystem3D::InitializeScene()
{
    // A second play session on the same scene must not leak the first world.
    ShutdownScene();

    m_TempAllocator = new JPH::TempAllocatorImpl(size_t{10} * 1024 * 1024);
    m_JobSystem = SharedJobSystem(); // borrowed, never deleted here

    m_BPLayerInterface = new BPLayerInterfaceImpl();
    m_BroadPhaseLayerFilter = new ObjectVsBroadPhaseLayerFilterImpl();
    m_ObjectLayerPairFilter = new ObjectLayerPairFilterImpl();

    const uint32_t cMaxBodies = 10240;
    const uint32_t cNumBodyMutexes = 0;
    const uint32_t cMaxBodyPairs = 10240;
    const uint32_t cMaxContactConstraints = 10240;

    m_PhysicsSystem = new JPH::PhysicsSystem();
    m_PhysicsSystem->Init(cMaxBodies, cNumBodyMutexes, cMaxBodyPairs, cMaxContactConstraints,
                          *static_cast<BPLayerInterfaceImpl*>(m_BPLayerInterface),
                          *static_cast<ObjectVsBroadPhaseLayerFilterImpl*>(m_BroadPhaseLayerFilter),
                          *static_cast<ObjectLayerPairFilterImpl*>(m_ObjectLayerPairFilter));
    m_PhysicsSystem->SetGravity(JPH::Vec3(m_Gravity.x, m_Gravity.y, m_Gravity.z));
    m_ContactRecorder = new ContactRecorder();
    m_PhysicsSystem->SetContactListener(m_ContactRecorder);
}

void PhysicsSystem3D::ShutdownScene()
{
    delete m_PhysicsSystem;
    m_PhysicsSystem = nullptr;
    // A world that stops ends its contacts without events: no body is left to have parted.
    delete m_ContactRecorder;
    m_ContactRecorder = nullptr;
    m_ContactPairs.clear();
    m_ContactEvents.clear();

    delete static_cast<ObjectLayerPairFilterImpl*>(m_ObjectLayerPairFilter);
    delete static_cast<ObjectVsBroadPhaseLayerFilterImpl*>(m_BroadPhaseLayerFilter);
    delete static_cast<BPLayerInterfaceImpl*>(m_BPLayerInterface);
    m_ObjectLayerPairFilter = nullptr;
    m_BroadPhaseLayerFilter = nullptr;
    m_BPLayerInterface = nullptr;

    m_JobSystem = nullptr; // shared: owned by Init/Shutdown
    delete m_TempAllocator;
    m_TempAllocator = nullptr;
}

void PhysicsSystem3D::Update(Timestep ts)
{
    if (m_PhysicsSystem == nullptr || m_JobSystem == nullptr || s_JobSystem == nullptr)
    {
        return;
    }
    m_PhysicsSystem->Update(ts, m_CollisionSteps, m_TempAllocator, m_JobSystem);
    CollectContactEvents();
}

void PhysicsSystem3D::CollectContactEvents()
{
    m_ContactEvents.clear();
    std::vector<ContactRecorder::Record>& records = m_ContactRecorder->Records();
    // Stable: a sub-shape pair that touches, parts and touches again over the
    // collision steps of one Update keeps that order.
    std::stable_sort(records.begin(), records.end(),
                     [](const ContactRecorder::Record& a, const ContactRecorder::Record& b)
                     { return a.Pair != b.Pair ? a.Pair < b.Pair : a.SubShapes < b.SubShapes; });

    // Jolt reports every sub-shape pair; a body pair is one contact, which
    // begins with its first sub-shape pair and ends with its last.
    for (size_t first = 0; first < records.size();)
    {
        const u64 key = records[first].Pair;
        const ContactRecorder::Record* added = nullptr;
        u32 addedCount = 0;
        u32 removedCount = 0;
        for (; first < records.size() && records[first].Pair == key; ++first)
        {
            if (!records[first].Added)
            {
                ++removedCount;
                continue;
            }
            if (added == nullptr)
                added = &records[first];
            ++addedCount;
        }

        auto pair = m_ContactPairs.find(key);
        if (pair == m_ContactPairs.end())
        {
            if (added == nullptr)
                continue;
            pair = m_ContactPairs
                       .emplace(key, ContactPair{added->Contact.EntityA, added->Contact.EntityB, 0, added->Trigger})
                       .first;
            ContactEvent& began = m_ContactEvents.emplace_back(added->Contact);
            began.Kind = added->Trigger ? ContactEvent::Type::TriggerEnter : ContactEvent::Type::CollisionEnter;
        }
        const u32 touching = pair->second.Contacts + addedCount;
        pair->second.Contacts = touching - std::min(removedCount, touching);
    }
    records.clear();

    // A pair with no contacts left has parted, unless both bodies rest: Jolt
    // ends a body's contacts when it falls asleep and reports them again when
    // it wakes. A removed body never wakes, so its pairs end here too. The
    // step is over, so the bodies are read without locks.
    const JPH::BodyInterface& bodies = m_PhysicsSystem->GetBodyInterfaceNoLock();
    for (auto pair = m_ContactPairs.begin(); pair != m_ContactPairs.end();)
    {
        const JPH::BodyID body1(static_cast<u32>(pair->first >> 32));
        const JPH::BodyID body2(static_cast<u32>(pair->first));
        const bool resting =
            bodies.IsAdded(body1) && bodies.IsAdded(body2) && !bodies.IsActive(body1) && !bodies.IsActive(body2);
        if (pair->second.Contacts > 0 || resting)
        {
            ++pair;
            continue;
        }
        ContactEvent& ended = m_ContactEvents.emplace_back();
        ended.Kind = pair->second.Trigger ? ContactEvent::Type::TriggerExit : ContactEvent::Type::CollisionExit;
        ended.EntityA = pair->second.EntityA;
        ended.EntityB = pair->second.EntityB;
        pair = m_ContactPairs.erase(pair);
    }
}

void PhysicsSystem3D::SetGravity(const glm::vec3& gravity)
{
    m_Gravity = gravity;
    if (m_PhysicsSystem != nullptr)
        m_PhysicsSystem->SetGravity(JPH::Vec3(gravity.x, gravity.y, gravity.z));
}

JPH::BodyInterface* PhysicsSystem3D::GetBodyInterface()
{
    return m_PhysicsSystem != nullptr ? &m_PhysicsSystem->GetBodyInterface() : nullptr;
}

glm::vec3 PhysicsSystem3D::JoltToGlm(const float* joltVec3)
{
    return glm::vec3(joltVec3[0], joltVec3[1], joltVec3[2]);
}

glm::quat PhysicsSystem3D::JoltToGlmQuat(const float* joltQuat)
{
    return glm::quat(joltQuat[3], joltQuat[0], joltQuat[1], joltQuat[2]); // JPH::Quat stores x,y,z,w
}

} // namespace Physics
} // namespace UHE
