"""Unhuman Engine's headless simulation from Python.

    from uhe import Session
    with Session("projects/SimulationDrone", seed=1) as sim:
        drone = sim.find("Drone")
        sim.step(240)
        print(sim.body_state(drone).position)

`uhe.envs` holds Gymnasium environments built on it.
"""

from .session import BodyState, Session, UheError

__all__ = ["BodyState", "Session", "UheError"]
