# uhe: the engine's headless simulation from Python

Drives a project's scene with no window and no GPU through the C API in
`UHE/src/UHE/Sim/SimApi.h`, and wraps it as Gymnasium environments for
reinforcement learning.

## Setup

Build the engine library first (`libUHE.so` / `UHE.dll`), then, from this
folder:

```bash
pip install -e .[test]
python3 ../projects/SimulationDrone/Tools/generate_drone_scene.py   # the drone project's scene
pytest
```

The package loads the newest `libUHE` under the repository's `bin/` (sanitizer
builds are skipped: they cannot be loaded into a normal Python). Point
`UHE_LIBRARY` at a library to choose another.

## Driving a scene

```python
from uhe import Session

with Session("projects/SimulationDrone", seed=1) as sim:
    drone = sim.find("Drone")
    sim.set_script_enabled(drone, False)      # take over from its autopilot
    for _ in range(240):                      # one second at the scene's 240 Hz
        sim.apply_force(drone, (0, 12.0, 0))  # forces last one tick
        sim.step(1)
    print(sim.body_state(drone).position, sim.imu(drone))
    sim.reset(seed=2)                         # the next episode, from the same start
```

A session also casts rays from an entity (`raycast`), scans like a lidar
(`lidar`, a `(channels, beams)` array of ranges), drives and reads joint
motors (`set_joint_motor`, `joint_state`), teleports bodies (`set_pose`,
`set_velocity`), randomizes mass, friction, restitution and gravity until the
next reset (`set_mass`, `set_friction`, `set_restitution`, `set_gravity`),
and hashes the whole scene state
(`state_hash`): the same scene, seed and inputs always give the same hash.

## Environments

`uhe/DroneHover-v0` (`uhe.envs.DroneHoverEnv`): the Drone Lab quadrotor, four
motor commands in, a 19-value state out, rewarded for reaching and holding a
random point near its pad. See the class docstring for the exact spaces.

```python
import gymnasium as gym
import uhe.envs

env = gym.make("uhe/DroneHover-v0")
observation, info = env.reset(seed=0)
observation, reward, terminated, truncated, info = env.step(env.action_space.sample())
```

Sessions in one process are independent, so `gymnasium.vector.SyncVectorEnv`
works; `AsyncVectorEnv` spreads the stepping over processes. Calls into one
process's engine must come from one thread.
