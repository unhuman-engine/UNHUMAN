#pragma once

#include <box2d/types.h>
#include <example/stb_image.h>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include "UHE/Core/SimulationClock.h"
#include "UHE/Core/Timestep.h"
#include "UHE/Physics/PhysicsSystem3D.h"
#include "UHE/Renderer/EditorCamera.h"
#include "UHE/Renderer3D/RenderSettings.h"
#include "UHE/Scene/Components.h"
#include "UHE/UI/UISystem.h"
#include "entt.hpp"
class b2World;

namespace UHE
{

class Entity;
struct TransformComponent;
struct CameraComponent;
struct TagComponent;
struct SpriteRendererComponent;
struct SpriteAnimationComponent;
struct NativeScriptComponent;
struct ScriptComponent;
struct RigidBody2DComponent;
struct BoxColliderComponent;
struct IDComponent;
struct Model3DComponent;
struct ModelNodeComponent;
struct RelationshipComponent;
struct RigidBody3DComponent;
struct BoxCollider3DComponent;
struct SphereCollider3DComponent;
struct CapsuleCollider3DComponent;
struct CylinderCollider3DComponent;
struct MeshCollider3DComponent;
struct TerrainComponent;
struct SequencerComponent;
struct Joint3DComponent;

/// @brief A scene's simulation settings: what a robot scene tunes (issue #69).
struct PhysicsSettings
{
    float TickRate = 0.0f;  ///< simulation ticks per second; 0 keeps the engine's (120 Hz)
    int CollisionSteps = 1; ///< Jolt sub-steps per tick, 1..8: stiff joint chains want more
    glm::vec3 Gravity{0.0f, -9.81f, 0.0f};
};
struct Sequence;
struct UIRectComponent;
struct UIImageComponent;
struct UITextComponent;
struct UIButtonComponent;
struct UIProgressBarComponent;

class UHE_API Scene
{
public:
    Scene();
    ~Scene();
    // A scene is one instance: Entity handles name it by its id, so a copy
    // would alias them. Scene::Copy builds a new scene instead.
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    /// @brief This scene's id: unique for the life of the process, never reused.
    [[nodiscard]] u64 GetInstanceId() const { return m_InstanceId; }
    /// @brief Whether the scene with \p instanceId still exists (Entity::IsValid).
    [[nodiscard]] static bool IsAlive(u64 instanceId);

    Entity CreateEntity(const std::string& name = std::string());
    // Issue #17: create an entity parented under 'parent' (world-space
    // transform is preserved).
    Entity CreateChildEntity(Entity parent, const std::string& name = std::string());

    void DestroyEntity(Entity entity);

    /**
     * @brief Sets every unmuted track's target to its value at \p time.
     *
     * Used by playback in Play and by the editor's Sequencer preview. A track
     * whose target does not exist (deleted, or in another scene) is skipped.
     */
    void ApplySequence(const Sequence& sequence, float time);

    // Issue #17: hierarchy helpers operating on RelationshipComponent.
    Entity GetEntityWithUUID(u64 uuid);
    // True when 'entity' is a strict descendant of 'parent' (self returns false).
    bool IsEntityParentOf(Entity parent, Entity entity);
    Entity GetParentEntity(Entity entity);
    void ReparentEntity(Entity entity, Entity newParent);
    // Detach 'entity' from its parent (making it a root) while keeping its
    // world transform; its children stay attached and move along with it.
    void CollapseEntity(Entity entity);

    // Issue #17: expand a model's glTF node tree into child entities so every
    // node is individually controllable in the editor. Idempotent: a model
    // that is already expanded is left untouched.
    void ExpandModelNodes(Entity modelEntity);
    // Fold an expanded model back into a single entity: glTF node entities are
    // removed; user-created entities under them are re-attached to the model
    // with their world transforms preserved.
    void CollapseExpandedModel(Entity modelEntity);
    // True when 'modelEntity' currently has expanded glTF node entities.
    bool IsModelExpanded(Entity modelEntity);

    // Issue #17 hardening: model expand/collapse requested from the editor UI
    // is queued and applied at a safe point in the frame.
    void QueueModelExpand(u64 modelEntityID) { if (modelEntityID) m_PendingModelExpands.push_back(modelEntityID); }
    void QueueModelCollapse(u64 modelEntityID) { if (modelEntityID) m_PendingModelCollapses.push_back(modelEntityID); }

    // Definitive root list: every entity whose Parent is 0 or dangling.
    // Deduplicates against the Children lists, so UI/serialization must use
    // this instead of iterating the registry (prevents ghost duplicates when
    // a stale child entry exists on two parents).
    std::vector<Entity> GetRootEntities();

    // Issue #17 hardening: hierarchy mutations queued from the editor UI and
    // applied at a safe point in the frame (start of the next update).
    void QueueReparent(u64 entityID, u64 newParentID)
    {
        m_PendingReparents.push_back({entityID, newParentID, true});
    }
    void QueueCollapse(u64 entityID)
    {
        if (entityID != 0)
            m_PendingCollapses.push_back(entityID);
    }

    // World-space transform matrix accumulated over the parent chain.
    glm::mat4 GetWorldSpaceTransformMatrix(Entity entity);
    // Cached variant (fresh only after UpdateWorldTransformCache ran this
    // frame); falls back to walking the chain. Safe to call while iterating.
    glm::mat4 GetWorldTransformByUUID(u64 uuid);
    // Local transform of 'entity' that yields 'worldTransform' under its
    // current parent chain.
    void SetLocalTransformFromWorld(Entity entity, const glm::mat4& worldTransform);
    /// The world position and rotation the parent chain gives \p entity, scale left out.
    std::pair<glm::vec3, glm::quat> GetWorldPose(Entity entity);
    /// The scale \p entity is drawn at: its own times its parents'.
    glm::vec3 GetWorldScale(Entity entity);
    /// Writes the local translation and rotation that put \p entity at a world
    /// pose under its parents, keeping its scale, and its Euler angles when
    /// they already give that rotation. A rigid body's pose reaches its entity
    /// through this.
    void SetLocalPoseFromWorld(Entity entity, const glm::vec3& position, const glm::quat& rotation);

    void OnViewportResize(u32 width, u32 height);

    void OnUpdateEditor(Timestep ts, EditorCamera& camera);
    void OnUpdateRuntime(Timestep ts);

    // Update and render are split so a render graph pass can own the recording
    // step while the simulation/timestep still runs on the main thread. The
    // combined OnUpdate* functions keep the immediate path unchanged.
    void OnUpdateEditorSimulation(Timestep ts);
    /// @param drawGrid false when the grid is drawn later, as an overlay (RenderEditorGrid)
    void RenderEditorScene(Timestep ts, EditorCamera& camera, bool drawGrid = true);
    /// @brief The ground grid per GetEditorOverlays(), with the last Renderer3D::BeginScene's camera.
    void RenderEditorGrid();
    /// One rendered frame of play mode: feeds `frame` to the simulation clock,
    /// runs the fixed ticks it is due (StepSimulation), then advances the
    /// per-frame systems (animators, audio) by the frame time.
    void OnUpdateRuntimeSimulation(Timestep frame);
    /// Draws the runtime scene. Physics-driven transforms are blended between
    /// the last two ticks by the clock's Alpha(), so a display rate that does
    /// not divide the tick rate does not judder.
    void RenderRuntimeScene(Timestep ts);

    /// Runs exactly one fixed tick (issue #49): native and Lua scripts with the
    /// fixed step as their dt, then 2D and 3D physics. This is the unit of
    /// simulated time: the editor's Step button runs one, and a headless
    /// server can call it directly to step a scene deterministically.
    /// Requires OnRuntimeStart().
    void StepSimulation();
    /**
     * @brief Runs exactly \p ticks fixed ticks as one frame, then the per-frame
     *        systems (animators, sequences, audio) by the time those ticks span.
     *
     * What OnUpdateRuntimeSimulation does for a frame of that length, with no
     * wall clock in between: a headless server or a trainer steps with this so
     * a tick is never lost to rounding a frame time. Requires OnRuntimeStart().
     */
    void AdvanceTicks(u32 ticks);
    [[nodiscard]] SimulationClock& GetSimulationClock() { return m_SimulationClock; }
    [[nodiscard]] const SimulationClock& GetSimulationClock() const { return m_SimulationClock; }

    /**
     * @brief The seed every random stream of a run derives from (each script's `math.random`).
     *
     * Runtime state, not saved with the scene, read when scripts start: set it
     * before OnRuntimeStart. It is 0 unless set, so editor Play repeats too.
     */
    void SetSeed(u64 seed) { m_Seed = seed; }
    [[nodiscard]] u64 GetSeed() const { return m_Seed; }

    void OnRuntimeStart();
    void OnRuntimeStop();

    Entity GetPrimaryCameraEntity();

    /// @brief How this scene is rendered (environment, shadows, SSAO, bloom, wind); saved with the scene.
    [[nodiscard]] PhysicsSettings& GetPhysicsSettings() { return m_PhysicsSettings; }
    [[nodiscard]] const PhysicsSettings& GetPhysicsSettings() const { return m_PhysicsSettings; }
    [[nodiscard]] RenderSettings& GetRenderSettings() { return m_RenderSettings; }
    [[nodiscard]] const RenderSettings& GetRenderSettings() const { return m_RenderSettings; }

    /**
     * @brief Builds this frame's world transforms once, for every pass that draws the scene.
     *
     * A frame that draws the scene in several passes (shadow cascades, a depth
     * prepass, the colour pass) has to use the same transforms in all of them:
     * a prepass and a colour pass that disagree leave holes. The first call of
     * a frame builds the cache (blending physics bodies in play mode, as
     * RenderRuntimeScene does); later calls and the next RenderEditorScene or
     * RenderRuntimeScene reuse it, and that call ends the frame.
     */
    void PrepareRenderFrame(bool runtime);

    /// @brief The primary camera's view from the current transforms; nullopt when there is none.
    [[nodiscard]] std::optional<SceneRenderView> GetPrimaryCameraView();

    /// @brief Submits every model with the current transforms, between Renderer3D::BeginDepthPass and EndDepthPass.
    void RenderDepth();

    /// @brief The wind this frame: the first WindComponent's, or the Environment's when there is none.
    [[nodiscard]] WindSettings GetEffectiveWind();

    /// @brief Whether any entity has a WaterComponent (the renderer adds its water pass only then).
    [[nodiscard]] bool HasWater();
    /// @brief Submits every water surface with the current transforms, between WaterRenderer::Begin and End.
    void RenderWater();

    static Ref<Scene> Copy(Ref<Scene> other);
    entt::registry& GetRegistry() { return m_registry; }

    /**
     * @brief Lays out the game UI for a screen of \p screenSize pixels and
     *        applies the mouse (UI::Update); a clicked button calls its
     *        script's `OnClick`. Once per frame, before the UI is drawn.
     */
    void UpdateUI(glm::vec2 screenSize, const UI::Pointer& pointer);
    /// @brief What UpdateUI last laid out, back to front (UIRenderer draws it).
    [[nodiscard]] const std::vector<UI::DrawCommand>& GetUIDrawList() const { return m_UIDrawList; }
    /// @brief The mouse was over a UI element at the last UpdateUI: a game should not also act on that click.
    [[nodiscard]] bool IsPointerOverUI() const { return m_PointerOverUI; }

    /// The scene's physics system. Scripts drive rigid bodies through it
    /// (velocity and force), so it is reachable rather than private.
    [[nodiscard]] Physics::PhysicsSystem3D& GetPhysicsSystem3D() { return m_PhysicsSystem3D; }
    /**
     * @brief The 3D contacts the last StepSimulation began and ended, in a
     *        deterministic order (Physics::PhysicsSystem3D::GetContactEvents).
     *
     * Replaced by the next tick, so a native consumer that wants every event
     * reads after each StepSimulation. Scripts get them as hooks
     * (ScriptEngine::OnContactEvents). An Exit may name an entity destroyed
     * since: check before using it.
     */
    [[nodiscard]] std::span<const Physics::ContactEvent> GetContactEvents() const
    {
        return m_PhysicsSystem3D.GetContactEvents();
    }

    /// @brief What the editor viewport draws besides the scene itself (Blender's "overlays").
    struct EditorOverlays
    {
        bool Grid = true;         ///< the ground grid
        bool GridAxes = true;     ///< its red X and blue Z axis lines
        float GridOpacity = 1.0f; ///< 0..1
        bool LightIcons = true;   ///< billboards where lights are
    };
    /// @brief The overlays RenderEditorScene draws; the editor's viewport header edits them.
    static EditorOverlays& GetEditorOverlays();

public:
    template <typename T> void OnComponentAdded(Entity entity, T& components);

private:
    // Issue #17 lifetime fix: NativeScriptComponent::Instance is heap-owned
    // (created by InstantiateScript) and must be released via OnDestroy() +
    // DestroyScript on entity deletion AND scene teardown, or every script
    // leaks and keeps a dangling Entity handle.
    void DestroyScriptInstances();

    // Issue #17 hardening: hierarchy mutations requested from the editor UI
    // while it iterates the registry are queued here and applied at a safe
    // point in the frame (start of OnUpdateEditor / OnUpdateRuntime).
    void FlushPendingReparents();
    void FlushPendingCollapses();
    void FlushPendingModelOps();
    /// Rebuilds the mesh and heights of every TerrainComponent whose fields
    /// changed. The vertex upload is a copy into host-visible memory, not a
    /// recorded command, so it is safe at start-up too; it runs from the
    /// scene updates (and OnRuntimeStart), never from inside a pass.
    void UpdateTerrains();
    /// Adds a static Jolt heightfield body for every terrain with a collider (OnRuntimeStart).
    void CreateTerrainBodies();
    // Attach 'child' under 'parent' WITHOUT preserving its world transform:
    // the local transform is kept as-is (new entities appear at the parent's
    // origin). ReparentEntity is the world-preserving variant.
    void AttachChildEntity(Entity child, Entity parent);
    struct PendingReparent
    {
        u64 ChildID;
        u64 ParentID;
        bool PreserveWorld; // true = drag-drop re-parent, false = fresh child
    };
    std::vector<PendingReparent> m_PendingReparents;
    std::vector<u64> m_PendingCollapses;
    std::vector<u64> m_PendingModelExpands;
    std::vector<u64> m_PendingModelCollapses;

    // Issue #17: cached world-space transforms for every entity, built once
    // per frame from the RelationshipComponent tree.
    void UpdateWorldTransformCache();

    /// @brief What a runtime frame does before its ticks: deferred edits, terrains, script hot reload.
    void BeginRuntimeFrame();
    /// @brief What it does after them: animators, sequences and audio, by \p elapsed.
    void EndRuntimeFrame(Timestep elapsed);

    // Advances every AnimatorComponent, including the animation graph. Shared
    // by the editor and runtime update paths so both see identical behaviour.
    void StepAnimators(Timestep ts);

    /// Advances every playing SequencerComponent, applies it and fires its
    /// events into the entity's script (after the loop: a script may change the registry).
    void StepSequences(Timestep ts);

    // Starts/stops AudioSourceComponents and mirrors their options to the live
    // voice. Editor mode only honours explicit Play buttons; runtime also runs
    // Autoplay sources.
    void UpdateAudioSources(Timestep ts, bool runtime);
    void StopAudioSources();

    /// Builds the world cache with physics bodies blended between their last two ticks.
    void BuildRuntimeRenderCache();

    void RenderSprites(Timestep ts, const std::unordered_map<entt::entity, glm::mat4>& worldTransforms);
    void RenderModels(Timestep ts, const std::unordered_map<entt::entity, glm::mat4>& worldTransforms);
    void RenderLightIcons(EditorCamera& camera, const std::unordered_map<entt::entity, glm::mat4>& worldTransforms);

    u64 m_InstanceId = 0;
    entt::registry m_registry;
    u32 m_ViewportWidth = 0, m_ViewportHeight = 0;
    std::vector<UI::DrawCommand> m_UIDrawList;
    bool m_PointerOverUI = false;

    // Issue #17: world-space transform cache, rebuilt each frame.
    std::unordered_map<entt::entity, glm::mat4> m_WorldTransformCache;
    // UUID-keyed view of the same cache; used by the editor UI (stable across
    // entity destruction during iteration).
    std::unordered_map<u64, glm::mat4> m_WorldTransformByUUID;

    // UUID index maintenance (friends SceneSerializer/Entity also rely on it
    // via Copy/Deserialize restoring IDs).
    void IndexEntity(Entity entity, u64 uuid);
    void UnindexEntity(u64 uuid);
    /// The id CreateEntity gives a new entity: random in the editor, derived
    /// from the seed while running, so a run that spawns repeats in every process.
    UUID NextEntityUUID();

    // Issue #17 hardening: UUID -> entity index so hierarchy lookups are O(1)
    // instead of a full IDComponent scan per call (the old scan ran inside
    // tree iteration, rendering, and every reparent).
    std::unordered_map<u64, entt::entity> m_UUIDIndex;

    b2WorldId m_PhysicsWorldId = b2_nullWorldId;
    Physics::PhysicsSystem3D m_PhysicsSystem3D;
    PhysicsSettings m_PhysicsSettings;

    // Issue #49: simulated time, decoupled from the render delta.
    SimulationClock m_SimulationClock;
    u64 m_Seed = 0;
    // Between OnRuntimeStart and OnRuntimeStop; new entities then take
    // NextEntityUUID's derived ids, the count of which restarts with every run.
    bool m_Running = false;
    u64 m_RuntimeUUIDCount = 0;
    // Local transforms of the entities the simulation moves (2D and 3D bodies
    // that are not static) as they were before the most recent tick; rendering
    // blends from these to the current ones. Refilled every tick into the same
    // storage, so a tick allocates nothing for it.
    std::vector<std::pair<entt::entity, TransformComponent>> m_PreviousTickPose;
    // The bodies with a parent that moved this tick, written back after the
    // others in depth order; kept to reuse its storage.
    struct ParentedBodyPose
    {
        entt::entity Entity;
        glm::vec3 Position;
        glm::quat Rotation;
        u32 Depth;
    };
    std::vector<ParentedBodyPose> m_ParentedBodyPoses;
    // False after a manual StepSimulation(): the user asked to see exactly
    // that tick, not a blend toward it.
    bool m_InterpolateRender = false;
    // Set while RenderRuntimeScene builds the world cache: blended local
    // transforms that override TransformComponent for that build only.
    std::unordered_map<entt::entity, glm::mat4> m_RenderLocalOverride;

    RenderSettings m_RenderSettings;
    /// PrepareRenderFrame built this frame's cache; the next Render*Scene uses it and clears this.
    bool m_RenderFramePrepared = false;

    Ref<Texture2D> m_DirLightIcon;
    Ref<Texture2D> m_PointLightIcon;

    friend class SceneSerializer;
    friend class Entity;
    friend class SceneHierarchyPanel;
};

template <> UHE_API void Scene::OnComponentAdded<TransformComponent>(Entity entity, TransformComponent& components);
template <> UHE_API void Scene::OnComponentAdded<CameraComponent>(Entity entity, CameraComponent& components);
template <> UHE_API void Scene::OnComponentAdded<TagComponent>(Entity entity, TagComponent& components);
template <> UHE_API void Scene::OnComponentAdded<SpriteRendererComponent>(Entity entity, SpriteRendererComponent& components);
template <> UHE_API void Scene::OnComponentAdded<TextComponent>(Entity entity, TextComponent& components);
template <> UHE_API void Scene::OnComponentAdded<SpriteAnimationComponent>(Entity entity, SpriteAnimationComponent& components);
template <> UHE_API void Scene::OnComponentAdded<NativeScriptComponent>(Entity entity, NativeScriptComponent& components);
template <> UHE_API void Scene::OnComponentAdded<ScriptComponent>(Entity entity, ScriptComponent& components);
template <> UHE_API void Scene::OnComponentAdded<AudioSourceComponent>(Entity entity, AudioSourceComponent& components);
template <> UHE_API void Scene::OnComponentAdded<RigidBody2DComponent>(Entity entity, RigidBody2DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<BoxColliderComponent>(Entity entity, BoxColliderComponent& components);
template <> UHE_API void Scene::OnComponentAdded<IDComponent>(Entity entity, IDComponent& components);
template <> UHE_API void Scene::OnComponentAdded<Model3DComponent>(Entity entity, Model3DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<DirectionalLightComponent>(Entity entity, DirectionalLightComponent& components);
template <> UHE_API void Scene::OnComponentAdded<PointLightComponent>(Entity entity, PointLightComponent& components);
template <> UHE_API void Scene::OnComponentAdded<SpotLightComponent>(Entity entity, SpotLightComponent& components);
template <> UHE_API void Scene::OnComponentAdded<FoliageComponent>(Entity entity, FoliageComponent& components);
template <> UHE_API void Scene::OnComponentAdded<WaterComponent>(Entity entity, WaterComponent& components);
template <> UHE_API void Scene::OnComponentAdded<AreaLightComponent>(Entity entity, AreaLightComponent& components);
template <> UHE_API void Scene::OnComponentAdded<WindComponent>(Entity entity, WindComponent& components);
template <> UHE_API void Scene::OnComponentAdded<AnimatorComponent>(Entity entity, AnimatorComponent& components);
template <> UHE_API void Scene::OnComponentAdded<ModelNodeComponent>(Entity entity, ModelNodeComponent& components);
template <> UHE_API void Scene::OnComponentAdded<RelationshipComponent>(Entity entity, RelationshipComponent& components);
template <> UHE_API void Scene::OnComponentAdded<RigidBody3DComponent>(Entity entity, RigidBody3DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<BoxCollider3DComponent>(Entity entity, BoxCollider3DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<SphereCollider3DComponent>(Entity entity, SphereCollider3DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<CapsuleCollider3DComponent>(Entity entity, CapsuleCollider3DComponent& components);
template <>
UHE_API void Scene::OnComponentAdded<CylinderCollider3DComponent>(Entity entity,
                                                                  CylinderCollider3DComponent& components);
template <>
UHE_API void Scene::OnComponentAdded<MeshCollider3DComponent>(Entity entity, MeshCollider3DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<TerrainComponent>(Entity entity, TerrainComponent& components);
template <> UHE_API void Scene::OnComponentAdded<SequencerComponent>(Entity entity, SequencerComponent& components);
template <> UHE_API void Scene::OnComponentAdded<Joint3DComponent>(Entity entity, Joint3DComponent& components);
template <> UHE_API void Scene::OnComponentAdded<UIRectComponent>(Entity entity, UIRectComponent& components);
template <> UHE_API void Scene::OnComponentAdded<UIImageComponent>(Entity entity, UIImageComponent& components);
template <> UHE_API void Scene::OnComponentAdded<UITextComponent>(Entity entity, UITextComponent& components);
template <> UHE_API void Scene::OnComponentAdded<UIButtonComponent>(Entity entity, UIButtonComponent& components);
template <>
UHE_API void Scene::OnComponentAdded<UIProgressBarComponent>(Entity entity, UIProgressBarComponent& components);

} // namespace UHE
