"""Loads libUHE and declares the C API in UHE/src/UHE/Sim/SimApi.h.

The library is found through UHE_LIBRARY when it is set, or else among the
build outputs of the source tree this package sits in (bin/<config>/). A
sanitizer build cannot be loaded into an uninstrumented Python, so those
output folders are skipped.
"""

import ctypes
import os
import sys
from pathlib import Path

API_VERSION = 1
_REPO = Path(__file__).resolve().parents[2]
_SANITIZER_TAGS = ("-address", "-thread", "-undefined", "-leak", "-memory")


def _library_names():
    if sys.platform == "win32":
        return ("UHE.dll", "UHEd.dll")
    if sys.platform == "darwin":
        return ("libUHE.dylib", "libUHEd.dylib")
    return ("libUHE.so", "libUHEd.so")


def find_library():
    explicit = os.environ.get("UHE_LIBRARY")
    if explicit:
        return Path(explicit)
    candidates = []
    for folder in (_REPO / "bin").glob("*"):
        if not folder.is_dir() or any(tag in folder.name for tag in _SANITIZER_TAGS):
            continue
        candidates += [folder / name for name in _library_names() if (folder / name).is_file()]
    if not candidates:
        raise OSError(f"libUHE not found under {_REPO / 'bin'}; build the UHE target or set UHE_LIBRARY")
    # The newest build is the one the developer just made.
    return max(candidates, key=lambda path: path.stat().st_mtime)


def _declare(lib):
    c = ctypes
    session = c.c_void_p
    floats = c.POINTER(c.c_float)
    u64 = c.c_uint64
    signatures = {
        "uhe_api_version": (c.c_int, []),
        "uhe_init": (c.c_int, [c.c_char_p]),
        "uhe_shutdown": (None, []),
        "uhe_last_error": (c.c_char_p, []),
        "uhe_open": (session, [c.c_char_p, c.c_char_p, u64]),
        "uhe_close": (None, [session]),
        "uhe_step": (c.c_int, [session, c.c_uint32]),
        "uhe_reset": (c.c_int, [session, u64]),
        "uhe_tick": (u64, [session]),
        "uhe_fixed_step": (c.c_double, [session]),
        "uhe_state_hash": (u64, [session]),
        "uhe_find": (c.c_int, [session, c.c_char_p, c.POINTER(u64)]),
        "uhe_body_state": (c.c_int, [session, u64, floats]),
        "uhe_apply_force": (c.c_int, [session, u64, c.c_float, c.c_float, c.c_float]),
        "uhe_apply_torque": (c.c_int, [session, u64, c.c_float, c.c_float, c.c_float]),
        "uhe_set_body_pose": (c.c_int, [session, u64, floats]),
        "uhe_set_body_velocity": (c.c_int, [session, u64, floats]),
        "uhe_set_body_mass": (c.c_int, [session, u64, c.c_float]),
        "uhe_set_body_friction": (c.c_int, [session, u64, c.c_float]),
        "uhe_set_body_restitution": (c.c_int, [session, u64, c.c_float]),
        "uhe_set_gravity": (c.c_int, [session, c.c_float, c.c_float, c.c_float]),
        "uhe_imu": (c.c_int, [session, u64, floats]),
        "uhe_raycast": (c.c_int, [session, u64, c.c_float, c.c_float, c.c_float, c.c_float, floats, c.POINTER(u64)]),
        "uhe_lidar": (c.c_int, [session, u64, c.c_uint32, c.c_float, c.c_uint32, c.c_float, c.c_float, c.c_float,
                                floats]),
        "uhe_set_joint_motor": (c.c_int, [session, u64, c.c_int, c.c_float, c.c_float]),
        "uhe_joint_state": (c.c_int, [session, u64, floats]),
        "uhe_set_script_enabled": (c.c_int, [session, u64, c.c_int]),
    }
    for name, (result, arguments) in signatures.items():
        function = getattr(lib, name)
        function.restype = result
        function.argtypes = arguments


_lib = None


def library():
    """The loaded library, initialized on first use."""
    global _lib
    if _lib is None:
        path = find_library()
        lib = ctypes.CDLL(str(path))
        _declare(lib)
        if lib.uhe_api_version() != API_VERSION:
            raise OSError(f"{path} speaks API version {lib.uhe_api_version()}, this package {API_VERSION}")
        if lib.uhe_init(str(path).encode()) != 0:
            raise OSError(f"the engine did not start: {lib.uhe_last_error().decode()}")
        _lib = lib
    return _lib
