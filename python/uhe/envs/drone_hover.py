"""Hover a quadrotor at a target point: the Drone Lab project as a Gymnasium environment.

The scene is projects/SimulationDrone (run its Tools/generate_drone_scene.py
once). The built-in autopilot script is switched off and the policy commands
the four motors directly; the physics engine does the flying.
"""

from pathlib import Path

import gymnasium as gym
import numpy as np
from gymnasium import spaces

from ..session import Session

_PROJECT = Path(__file__).resolve().parents[3] / "projects" / "SimulationDrone"

# The airframe of Scripts/Autopilot.lua: keep the two in step.
MASS = 1.0  # kg
GRAVITY = 9.81  # m/s^2
MOTOR_MAX = 6.0  # N per motor
MOTOR_LAG = 0.04  # s, spin-up time constant
YAW_PER_NEWTON = 0.02  # propeller reaction torque, N m per N of thrust
ARM = 0.32  # m, motor offset along x and z
# Body frame, forward is -z: (x, z, spin direction) of motors 1 to 4.
MOTORS = np.array([(ARM, -ARM, 1.0), (-ARM, ARM, 1.0), (-ARM, -ARM, -1.0), (ARM, ARM, -1.0)], dtype=np.float64)
# The command that holds the drone still: each motor carries a quarter of its weight.
HOVER_COMMAND = MASS * GRAVITY / 4 / MOTOR_MAX


def rotation_matrix(q):
    """3x3 rotation from a quaternion (x, y, z, w); its columns are the body's right, up and back axes."""
    x, y, z, w = (float(v) for v in q)
    return np.array([
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
        [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
        [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)],
    ])


class DroneHoverEnv(gym.Env):
    """Fly from the launch pad to a random point and hold it there.

    Action: the four motor commands, 0 (off) to 1 (full thrust). HOVER_COMMAND
    on all four holds the drone level against gravity.

    Observation (19 floats): target minus position (3, world), the body's up
    and forward axes (6, world), linear velocity (3, world), angular velocity
    (3, body frame), and the motors' current thrust as a fraction of full (4),
    which lags the command.

    The target is drawn at reset: up to 1.5 m to either side of the pad, 1.5
    to 3.5 m high. reset(options={"target": (dx, height, dz)}) picks it
    instead, the same way: offsets from the pad and a height over the ground.
    reset(options={"start_height": h}) starts the drone above the pad instead
    of on it, h metres over the ground like a target's height, level, still
    and with its motors at hover thrust.

    Reward per step: exp(-(d + 0.05 w)) for a distance d to the target in
    metres and a spin w in rad/s, so 1 holding still on the target. It is
    never negative, so ending an episode early never pays, and nearly all of
    it is earned near the target rather than for merely staying up. Tilting
    past 75 degrees or straying 8 m from the target ends the episode with -10.
    """

    metadata = {"render_modes": []}

    def __init__(self, project=_PROJECT, action_repeat=4, max_episode_steps=600):
        self.action_space = spaces.Box(0.0, 1.0, shape=(4,), dtype=np.float32)
        self.observation_space = spaces.Box(-np.inf, np.inf, shape=(19,), dtype=np.float32)
        project = Path(project)
        if not (project / "Assets" / "Scenes" / "GateRun.unhuman").is_file():
            raise FileNotFoundError(f"{project} has no generated scene; run "
                                    f"{project / 'Tools' / 'generate_drone_scene.py'} first")
        self._session = Session(project)
        self._drone = self._session.find("Drone")
        self._action_repeat = action_repeat
        self._max_steps = max_episode_steps
        self._follow = 1.0 - np.exp(-self._session.fixed_step / MOTOR_LAG)
        self._thrust = np.zeros(4)
        self._target = np.zeros(3)
        self._steps = 0

    def reset(self, *, seed=None, options=None):
        super().reset(seed=seed)
        # The engine's own randomness (scripts, anything seeded by the scene) follows the episode seed too.
        self._session.reset(int(self.np_random.integers(2**63)))
        self._session.set_script_enabled(self._drone, False)
        self._thrust[:] = 0.0
        self._steps = 0
        state = self._session.body_state(self._drone)
        start = state.position.astype(np.float64)
        if options and "start_height" in options:
            start[1] = options["start_height"]
            self._session.set_pose(self._drone, start, state.rotation)
            self._thrust[:] = MASS * GRAVITY / 4
        if options and "target" in options:
            offset = np.asarray(options["target"], dtype=np.float64)
        else:
            offset = self.np_random.uniform((-1.5, 1.5, -1.5), (1.5, 3.5, 1.5))
        self._target = np.array([start[0] + offset[0], offset[1], start[2] + offset[2]])
        return self._observe(self._session.body_state(self._drone)), {}

    def step(self, action):
        command = np.clip(np.asarray(action, dtype=np.float64), 0.0, 1.0) * MOTOR_MAX
        for _ in range(self._action_repeat):
            rotation = rotation_matrix(self._session.body_state(self._drone).rotation)
            self._thrust += (command - self._thrust) * self._follow
            # Each motor pushes along the body's up axis at (x, 0, z) and twists the body against its spin.
            torque = np.array([
                np.dot(-MOTORS[:, 1], self._thrust),
                YAW_PER_NEWTON * np.dot(MOTORS[:, 2], self._thrust),
                np.dot(MOTORS[:, 0], self._thrust),
            ])
            self._session.apply_force(self._drone, rotation[:, 1] * self._thrust.sum())
            self._session.apply_torque(self._drone, rotation @ torque)
            self._session.step(1)
        self._steps += 1

        state = self._session.body_state(self._drone)
        distance = float(np.linalg.norm(self._target - state.position))
        up = rotation_matrix(state.rotation)[:, 1]
        crashed = up[1] < np.cos(np.radians(75.0)) or distance > 8.0
        reward = -10.0 if crashed else float(np.exp(-distance - 0.05 * np.linalg.norm(state.angular_velocity)))
        truncated = not crashed and self._steps >= self._max_steps
        return self._observe(state), reward, crashed, truncated, {"distance": distance}

    def close(self):
        self._session.close()

    def _observe(self, state):
        rotation = rotation_matrix(state.rotation)
        return np.concatenate([
            self._target - state.position,
            rotation[:, 1],
            -rotation[:, 2],
            state.linear_velocity,
            rotation.T @ state.angular_velocity,
            self._thrust / MOTOR_MAX,
        ]).astype(np.float32)
