#pragma once
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <map>
#include <span>
#include <vector>
#include "UHE/Core/Core.h"
#include "UHE/Core/Timestep.h"

// Forward declarations to avoid including Jolt headers everywhere
namespace JPH
{
class PhysicsSystem;
class JobSystemThreadPool;
class TempAllocatorImpl;
class BodyInterface;
} // namespace JPH

namespace UHE::Physics
{

class ContactRecorder;

/**
 * @brief Two bodies started or stopped touching during one PhysicsSystem3D::Update.
 *
 * One pair of bodies gives one Enter and, later, one Exit, however many
 * sub-shapes touch. A pair at rest stays touching while its bodies sleep. A
 * body removed from the world ends its contacts on the next Update, so an
 * Exit can name an entity that no longer exists.
 */
struct ContactEvent
{
    enum class Type : u8
    {
        CollisionEnter,
        CollisionExit,
        TriggerEnter, ///< one of the bodies is a sensor (RigidBody3DComponent::IsSensor)
        TriggerExit,
    };

    Type Kind = Type::CollisionEnter;
    u32 EntityA = 0;        ///< entt::entity of one body, as an integer
    u32 EntityB = 0;        ///< and of the other
    glm::vec3 Point{0.0f};  ///< world-space centre of the contact; Enter only
    glm::vec3 Normal{0.0f}; ///< unit, pointing away from A towards B; Enter only
    float Speed = 0.0f;     ///< how fast A and B approached along Normal, m/s; Enter only
};

class UHE_API PhysicsSystem3D
{
public:
    PhysicsSystem3D() = default;
    // Releases the scene's world if it is still running: a scene destroyed in
    // play mode (closed, or replaced by another) never reaches OnRuntimeStop.
    ~PhysicsSystem3D();
    // Owns raw Jolt objects; a copy would release them twice.
    PhysicsSystem3D(const PhysicsSystem3D&) = delete;
    PhysicsSystem3D& operator=(const PhysicsSystem3D&) = delete;

    static void Init();
    /// @brief Unregisters Jolt and joins the shared worker pool; destroy every scene first.
    static void Shutdown();

    void InitializeScene();
    /// Safe to call when no world exists, and more than once.
    void ShutdownScene();
    [[nodiscard]] bool IsSceneInitialized() const { return m_PhysicsSystem != nullptr; }
    /// @brief Steps the world and collects the contacts that began or ended (GetContactEvents).
    void Update(Timestep ts);

    /**
     * @brief The contacts the last Update began and ended: every Enter, then
     *        every Exit, each in body-id order.
     *
     * Jolt reports contacts from its worker threads in whatever order they
     * finish; sorted, a replay sees the same events in the same order.
     */
    [[nodiscard]] std::span<const ContactEvent> GetContactEvents() const { return m_ContactEvents; }

    /// @brief Collision sub-steps per Update (1..8): stiff joint chains and fast bodies want more.
    void SetCollisionSteps(int steps) { m_CollisionSteps = steps < 1 ? 1 : (steps > 8 ? 8 : steps); }
    [[nodiscard]] int GetCollisionSteps() const { return m_CollisionSteps; }
    /// @brief World gravity, m/s^2; applied to the running world and kept for the next one.
    void SetGravity(const glm::vec3& gravity);
    [[nodiscard]] const glm::vec3& GetGravity() const { return m_Gravity; }

    // Getters for internal Jolt classes
    JPH::PhysicsSystem* GetJoltPhysicsSystem() { return m_PhysicsSystem; }
    JPH::BodyInterface* GetBodyInterface();

    // Helper conversions
    static glm::vec3 JoltToGlm(const float* joltVec3);     // JPH::Vec3
    static glm::quat JoltToGlmQuat(const float* joltQuat); // JPH::Quat

private:
    /// @brief A body pair in contact, keyed by both body ids (the lower one high).
    struct ContactPair
    {
        u32 EntityA = 0;
        u32 EntityB = 0;
        u32 Contacts = 0; ///< sub-shape pairs touching; 0 while the pair sleeps
        bool Trigger = false;
    };

    void CollectContactEvents();

    JPH::PhysicsSystem* m_PhysicsSystem = nullptr;
    JPH::TempAllocatorImpl* m_TempAllocator = nullptr;
    JPH::JobSystemThreadPool* m_JobSystem = nullptr; ///< @brief The shared pool, borrowed.
    ContactRecorder* m_ContactRecorder = nullptr;
    std::map<u64, ContactPair> m_ContactPairs;
    std::vector<ContactEvent> m_ContactEvents;

    int m_CollisionSteps = 1;
    glm::vec3 m_Gravity{0.0f, -9.81f, 0.0f};

    void* m_BPLayerInterface = nullptr;
    void* m_BroadPhaseLayerFilter = nullptr;
    void* m_ObjectLayerPairFilter = nullptr;
};

} // namespace UHE::Physics
