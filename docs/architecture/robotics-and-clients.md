# Robotics training and the client/server split

How UHE is meant to train drones, cars, robots and NPCs without a heavy machine on
the desk: the simulation and the training run on a machine that has the muscle
(server, workstation, cloud), the editor and the viewer stay thin (client).

This document is a **design**, not a status report. Anything claimed as
implemented below names the file it lives in; everything else is planned.

## What the tree already gives us

| Piece | Where | Note |
|---|---|---|
| ECS scene with copy/reset semantics | `UHE/src/UHE/Scene/Scene.{h,cpp}` | `Scene::Copy` already used for play-mode; a multi-env server is N scenes |
| 3D physics (Jolt) with bodies, colliders, sensors flags | `UHE/src/UHE/Physics/PhysicsSystem3D.{h,cpp}` | `GetJoltPhysicsSystem()` / `GetBodyInterface()` are exposed, so raycasts are reachable |
| 2D physics (Box2D) | `Scene::OnUpdateRuntimeSimulation` | `b2World_Step` with substeps |
| Jobs + task graph | `UHE/src/UHE/Jobsystem/` | used by physics and by the render graph |
| Frame graph + offscreen rendering | `UHE/src/Platform/Vulkan/RenderGraph/`, editor viewport framebuffer | the scene already renders to a framebuffer, not straight to the swapchain |
| Projects and per-project assets | `UHE/src/UHE/AssetsManager/Project.{h,cpp}`, `docs/architecture/assets-and-audio.md` | a scene + its assets are one unit to ship to a server |
| Headless-capable tests, ASan CI | `tests/**`, `.github/workflows/sanitizers.yml` | the harness style (real TUs, no GPU) is how the sim layer should be tested |
| Game/app shell | `UHEGAME/`, `sandbox/` | "client full base": a real application on top of the engine |

## What is missing (and is the actual work)

| Gap | Why it blocks training | Cheapest honest fix |
|---|---|---|
| No headless mode | nothing could step a scene without a window and a GPU | **Done (P0):** `UHE_SERVER` over `SimSession`; GPU sensors will still need a device created without a swapchain |
| Variable timestep | results differ per machine | **Done:** fixed ticks (`SimulationClock`, issue #49); `Scene::AdvanceTicks` steps exactly N of them |
| No step/reset/observe API | nothing can drive an episode | **Done (P1):** the C API in `UHE/src/UHE/Sim/SimApi.h` over `SimSession` |
| No sensor API | no observations to learn from | wrap Jolt's `NarrowPhaseQuery::CastRay` (LiDAR/depth/contact) and read back the camera attachment (RGB/depth) |
| No transport | client and server cannot talk | one flat binary message format over a local socket first, TCP later; no third-party dependency |
| No training-side API | the trainer lives in Python | **Done (P1):** the `uhe` package in `python/` loads libUHE with ctypes; Gymnasium environments in `uhe.envs` |
| No parallel envs | one env per process is wasteful | N `Scene` instances per server, stepped in the job system, one observation buffer each |

## The split: what runs where

Three deployment shapes, same engine code:

```
1. standalone (today)      editor ── sim ── render ── ui           one process, one machine
2. thin client + server    viewer/editor ──(state, commands)── server: sim + sensors + training
3. headless trainer        trainer script ──(step/observe)── server: sim + sensors
```

Rules that keep it simple:

- **The server owns truth.** Physics, sensors, episode logic and reset live there.
  The client never simulates authoritatively.
- **The client renders.** State replication (transforms, entity spawn/despawn,
  sensor streams for display) is orders of magnitude cheaper than shipping pixels,
  and it is what the editor already knows how to draw.
- **Pixel streaming is a fallback, not the plan.** If a client cannot run the
  renderer at all (phone, browser, a machine without the needed Vulkan tier), the
  server can encode its offscreen frames and send them. That needs a video encoder
  and a decode path on the client; it is worth doing only after 2 and 3 work.
- **Features live where they are cheap.** Anything the client can compute locally
  (camera interpolation, gizmos, UI, previews) stays on the client; anything that
  needs the simulation (sensor ground truth, collision, contacts) stays on the
  server.

## Phases

Each phase is shippable on its own and has an acceptance check that can be run in
CI or by hand.

### P0 — headless simulation (foundation) — DONE

- `UHE_SERVER` (`UHE_SERVER/src/ServerMain.cpp`) plays a project
  (`-project <dir>`, optional `-scene`) with no GLFW window, no device, no
  audio and no ImGui. The behaviour is `UHE/src/UHE/Sim/SimSession.{h,cpp}`;
  `HeadlessEngine` brings up physics and the script VM without the rest.
- `-ticks N` or `-seconds S` runs that much simulated time as fast as the CPU
  allows and exits; without either it runs until SIGINT/SIGTERM. `-realtime`
  paces it to the wall clock. It reports the tick rate every `-report` seconds
  and ends with a state hash: same scene, same ticks, same hash.
- Scene loading checks `Renderer::HasDevice()`: models keep their CPU data,
  terrains build only their collider heights.
- Acceptance: `build-linux.yml` runs `UHE_SERVER -project projects/SimulationDrone
  -seconds 40` and requires the drone's autopilot to finish a lap with no
  error; `tests/scripting` plays a project through `SimSession` with no device.

### P1 — step / reset / observe — DONE

- The trainer runs the simulation in its own process: `SimApi.h` is a plain C
  API exported by libUHE (open a project, step, reset with a seed, read a body's
  state and IMU, cast a ray, apply forces and torques, drive joint motors,
  switch a script off), and `python/uhe` loads it with ctypes. No socket and no
  serialization sit between a policy and the physics; a server is P3's job.
- Entities are named by their UUID, so the ids a trainer keeps stay valid
  across `uhe_reset`. A force acts for one tick: a controller applies it
  before every step.
- `uhe/DroneHover-v0` flies the Drone Lab quadrotor from four motor
  commands, with the motor model of its autopilot script.
- Acceptance: `python/tests` (pytest) checks the body state, IMU and rays
  against a resting drone, a force against the velocity it produces, joint
  motors and encoders, that a reset replays the same run, that two sessions
  in one process do not disturb each other, and Gymnasium's own `check_env`.

### P2 — sensors

- Raycast wrapper over Jolt: done. Single rays and lidar scans
  (`Physics::ScanLidar`: beams by channels, in the sensor's frame) from Lua
  and the C API, and contact events in Lua.
- Camera observation: render the offscreen attachment and read it back as an
  array (RGB + depth), no window involved.
- IMU/odometry derived from rigid-body velocity/angular velocity: done
  (`Physics::ReadImu`, joint encoders).
- Acceptance: a test drives a known scene, asserts a ray hits the wall it is aimed
  at, and that a camera observation has the expected size and a non-uniform image.

### P3 — client/server split

- The editor becomes a client: it connects to a server, receives replicated state,
  draws it locally, and sends commands (spawn, reset, step, play/pause).
- Server side: replication of transform/entity diffs at a low rate; the sensor
  streams are optional (they are training data, not view data).
- Acceptance: the editor on the laptop shows a scene simulated on another machine
  and stays responsive; disconnecting leaves the server training.

### P4 — parallel training

- N envs per server (`Scene` per env, stepped through the job system), an episode
  scheduler with automatic reset on terminal state, and a batched observation
  buffer.
- Acceptance: one server runs 16 envs of the same project and reports throughput
  per env; ASan/TSan jobs stay clean.

### P5 — games on the same base

- The client/server pair is the multiplayer base: authoritative server, predicting
  client. `UHEGAME` becomes the first client.
- Acceptance: two clients join a server-run scene and see each other move.

## Robots from URDF

`Physics::ImportUrdf` (`UHE/src/UHE/Physics/UrdfImport.{h,cpp}`, File > Import
URDF... in the editor) builds a robot that simulates on the Jolt path, which
otherwise only the MuJoCo backend could load. The file is read by the engine's
own XML reader (`UHE/src/UHE/Core/Xml.h`, bounded in size and depth, fuzzed by
`tests/fuzz/fuzz_xml.cpp`).

- One entity per link under a root entity named after the robot, which the
  options place. The links with bodies are siblings, each holding its pose in
  the robot's frame, composed down the joint tree.
- Axes convert as MuJoCo's do (`Physics/ZUp.h`): URDF `(x, y, z)` is the
  engine's `(x, z, -y)`, forward stays +X and a URDF yaw is a turn about +Y.
- A link gets a rigid body with the first of its collisions the importer can
  build; a collider's `Rotation` carries the collision's rpy (a wheel's
  cylinder on its side). Colliders get friction 1, MuJoCo's default, since
  URDF has none.
  `<inertial>` gives the mass, the centre of mass and the diagonal of the
  tensor in the link frame (a warning when its products of inertia are not
  small).
- A link with neither mass nor a collision is a frame that rides on its
  parent's body; one with mass but no collision gets a tiny sensor sphere so
  it still carries its mass and joints. With a fixed base (or a root link
  named `world`), massless links welded to the base are static and a root
  link with mass is welded to the world.
- Joints sit on the child with the child's frame as the joint frame:
  revolute and continuous are hinges, prismatic a slider, planar a `Planar`
  joint (Jolt's six-DOF constraint: free in the plane across the axis, fixed
  out of it and in rotation, with no motor or encoder), fixed a weld,
  floating none. Limits are moved to hold the start pose, where the encoders
  read zero, and a hinge's to [-pi, pi], with a warning. `effort` is the
  motor's force limit and `<dynamics friction>` the joint friction.
- Meshes: binary and ASCII STL, Wavefront OBJ (any corner form, negative
  indices, polygons split into fans) and glTF/GLB. `package://<pkg>/<path>`
  finds a folder named `<pkg>` from the URDF's folder up (that folder itself
  or a child of one), then in `ROS_PACKAGE_PATH`; `file://` and paths
  relative to the URDF work too, and `scale` applies (0.001 for millimetre
  STLs). The STL and OBJ readers (`UHE/src/UHE/AssetsManager/MeshFile.h`) are
  bounded and fuzzed by `tests/fuzz/fuzz_mesh_file.cpp`; a malformed mesh
  refuses the robot with the URDF's line and the place in the mesh file.
  COLLADA is skipped with a warning naming the file.
- Visuals are glTF files written under the project's `Assets/Models/<robot>/`:
  box, sphere and cylinder as scaled unit shapes, STL and OBJ converted to
  engine axes and flat-shaded. A glTF visual is drawn from its own file,
  Y-up like the engine, scaled by its entity.
- A mesh collision is written there too, its origin and scale applied, as
  the own model of a `MeshCollider3DComponent` (`ModelPath`): Play reads its
  geometry on the CPU, with or without a device, and nothing draws it. It is
  a convex hull on a link that moves and triangles on a static one; a link's
  centre of mass is measured from the hull's, as Jolt computes it.
- Not imported, with a warning: COLLADA meshes, every collision after a
  link's first, and mesh collisions when no model folder is given.
- Acceptance: `tests/scene` imports a differential drive, checks its poses,
  axes, masses and joints, drives it forward along +X and turns it about +Y
  with its wheel motors, and moves a URDF arm's shoulder with a position
  motor; malformed files (missing links, cycles, two roots, non-numbers) are
  refused with their line. A robot of STL, OBJ and glTF meshes in a package
  rests on its mesh colliders at the height they imply, with and without a
  device; broken meshes are refused with where they break; a planar joint
  slides a puck in its plane and holds it there, unturned.

## Determinism, because training depends on it

- Fixed step everywhere in the sim path (P0); the render path may still run at
  frame rate.
- One physics island per env, stepped on a pinned thread count, so results do not
  depend on how many cores the machine has.
- Randomness goes through seeded streams, never through `rand()`/global state.
  A scene has a seed (`Scene::SetSeed`, runtime state, 0 unless set); every
  script's `math.random` is its own stream derived from it and the entity's
  UUID ([scripting](scripting.md#errors-sandboxing-determinism)).
  `SimSession::Open(..., seed)` and `UHE_SERVER -seed N` set it, and the
  server prints it with the final state hash.
- `SimSession::Reset(seed)` starts the next episode without reading the scene
  again: the session keeps the scene as loaded and plays a `Scene::Copy` of it,
  the first run included, so a reset with seed N is bit for bit a fresh `Open`
  with seed N.
- Entities created while a scene runs (a script's `Spawn`, anything through
  `Scene::CreateEntity` between `OnRuntimeStart` and `OnRuntimeStop`) take UUIDs
  derived from the seed and a count that restarts with every run, skipping one a
  loaded entity already has. `GetStateHash` mixes UUIDs in, so a scene that
  spawns hashes the same in every process and after every reset; entities the
  editor creates keep random UUIDs.
- Determinism is tested, not assumed: a golden run (same seed, same actions, same
  final pose) is part of the test suite from P1 on.

## Non-goals

- Photoreal rendering, or matching Unreal's feature list. "Simple and enough" is
  the point: enough scene fidelity and sensors to train, and enough renderer to
  make a game.
- Distributed training frameworks, RL algorithm implementations, dataset tooling —
  those live in Python outside the engine.
- A browser/phone client before P3 works on desktop.

## Open questions

1. Transport: raw TCP with a flat format (no dependency) vs gRPC (tooling, but a
   dependency and a build cost). Leaning: raw first, revisit at P3.
2. Observation transport for camera sensors: shared memory on the same machine vs
   sockets over the network — decide when P2 lands.
3. Whether the server keeps a fixed set of envs per process or spawns worker
   processes — decide at P4 with measurements, not up front.
