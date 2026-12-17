import gymnasium as gym

from .drone_hover import DroneHoverEnv

gym.register(id="uhe/DroneHover-v0", entry_point="uhe.envs.drone_hover:DroneHoverEnv")

__all__ = ["DroneHoverEnv"]
