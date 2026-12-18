"""A scene playing headless, driven from Python."""

import atexit
import ctypes
import weakref
from dataclasses import dataclass
from pathlib import Path

import numpy as np

from . import _native

_JOINT_MODES = {"off": 0, "velocity": 1, "position": 2}
_open_sessions = weakref.WeakSet()


class UheError(RuntimeError):
    """A call into the engine failed; the message is the engine's."""


@dataclass(frozen=True)
class BodyState:
    """World space, the engine's Y-up axes, after the last tick."""

    position: np.ndarray  # (3,) m
    rotation: np.ndarray  # (4,) quaternion x, y, z, w
    linear_velocity: np.ndarray  # (3,) m/s
    angular_velocity: np.ndarray  # (3,) rad/s


def _check(result):
    if result < 0:
        raise UheError(_native.library().uhe_last_error().decode())
    return result


class Session:
    """A project's scene with no window and no GPU, stepped tick by tick.

    Entities are addressed by the ids `find` returns; they stay valid across
    `reset`. Forces and torques act on the next tick only, so a controller
    applies them before every `step(1)`.
    """

    def __init__(self, project, scene=None, seed=0):
        self._handle = None
        lib = _native.library()
        self._lib = lib
        handle = lib.uhe_open(str(Path(project)).encode(), scene.encode() if scene else None, seed)
        if not handle:
            raise UheError(lib.uhe_last_error().decode())
        self._handle = handle
        self._floats = (ctypes.c_float * 13)()
        _open_sessions.add(self)

    def close(self):
        if self._handle:
            self._lib.uhe_close(self._handle)
            self._handle = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        self.close()

    def step(self, ticks=1):
        _check(self._lib.uhe_step(self._handle, ticks))

    def reset(self, seed=0):
        _check(self._lib.uhe_reset(self._handle, seed))

    @property
    def tick(self):
        return self._lib.uhe_tick(self._handle)

    @property
    def fixed_step(self):
        """Seconds per tick."""
        return self._lib.uhe_fixed_step(self._handle)

    @property
    def state_hash(self):
        return self._lib.uhe_state_hash(self._handle)

    def find(self, name):
        entity = ctypes.c_uint64()
        _check(self._lib.uhe_find(self._handle, name.encode(), ctypes.byref(entity)))
        return entity.value

    def body_state(self, entity):
        _check(self._lib.uhe_body_state(self._handle, entity, self._floats))
        values = np.frombuffer(self._floats, dtype=np.float32).copy()
        return BodyState(values[0:3], values[3:7], values[7:10], values[10:13])

    def apply_force(self, entity, force):
        _check(self._lib.uhe_apply_force(self._handle, entity, *map(float, force)))

    def apply_torque(self, entity, torque):
        _check(self._lib.uhe_apply_torque(self._handle, entity, *map(float, torque)))

    def set_pose(self, entity, position, rotation=(0.0, 0.0, 0.0, 1.0)):
        """Teleports a body: world position and quaternion (x, y, z, w). It keeps its velocity."""
        self._floats[0:7] = [*map(float, position), *map(float, rotation)]
        _check(self._lib.uhe_set_body_pose(self._handle, entity, self._floats))

    def set_velocity(self, entity, linear=(0.0, 0.0, 0.0), angular=(0.0, 0.0, 0.0)):
        """World-space linear (m/s) and angular (rad/s) velocity."""
        self._floats[0:6] = [*map(float, linear), *map(float, angular)]
        _check(self._lib.uhe_set_body_velocity(self._handle, entity, self._floats))

    # Domain randomization: each lasts until the next reset.

    def set_mass(self, entity, mass):
        """A dynamic body's mass in kg; its inertia scales with it."""
        _check(self._lib.uhe_set_body_mass(self._handle, entity, mass))

    def set_friction(self, entity, friction):
        _check(self._lib.uhe_set_body_friction(self._handle, entity, friction))

    def set_restitution(self, entity, restitution):
        _check(self._lib.uhe_set_body_restitution(self._handle, entity, restitution))

    def set_gravity(self, gravity):
        """World gravity in m/s^2; the IMUs read against it."""
        _check(self._lib.uhe_set_gravity(self._handle, *map(float, gravity)))

    def imu(self, entity):
        """(specific force, angular velocity), both (3,) in the body's frame."""
        _check(self._lib.uhe_imu(self._handle, entity, self._floats))
        values = np.frombuffer(self._floats, dtype=np.float32, count=6).copy()
        return values[0:3], values[3:6]

    def raycast(self, entity, direction, max_distance):
        """(distance, entity hit) along a direction in the entity's frame, or None for a miss."""
        distance = (ctypes.c_float * 1)()
        hit = ctypes.c_uint64()
        found = _check(self._lib.uhe_raycast(self._handle, entity, *map(float, direction), float(max_distance),
                                             distance, ctypes.byref(hit)))
        return (distance[0], hit.value) if found else None

    def lidar(self, entity, beams=360, fov=2 * np.pi, channels=1, min_elevation=0.0, max_elevation=0.0,
              max_range=30.0):
        """A scan from the entity, past its own body, as (channels, beams) ranges in metres.

        The entity's frame: forward -Z, up +Y. Beams sweep fov radians
        counter-clockwise seen from above, centred on forward (a full turn
        starts behind); channels go from min_elevation up to max_elevation.
        A beam that hits nothing reads max_range.
        """
        ranges = np.empty((channels, beams), dtype=np.float32)
        _check(self._lib.uhe_lidar(self._handle, entity, beams, fov, channels, min_elevation, max_elevation,
                                   max_range, ranges.ctypes.data_as(ctypes.POINTER(ctypes.c_float))))
        return ranges

    def set_joint_motor(self, entity, mode, target=0.0, max_force=100.0):
        """mode: 'off', 'velocity' (rad/s or m/s) or 'position' (rad or m)."""
        _check(self._lib.uhe_set_joint_motor(self._handle, entity, _JOINT_MODES[mode], target, max_force))

    def joint_state(self, entity):
        """(position, velocity) of the joint's encoder after the last tick."""
        _check(self._lib.uhe_joint_state(self._handle, entity, self._floats))
        return self._floats[0], self._floats[1]

    def set_script_enabled(self, entity, enabled):
        _check(self._lib.uhe_set_script_enabled(self._handle, entity, int(bool(enabled))))


@atexit.register
def _shutdown():
    # Sessions still open at exit hold scenes the engine must not outlive.
    for session in list(_open_sessions):
        session.close()
    if _native._lib is not None:
        _native._lib.uhe_shutdown()
