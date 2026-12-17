import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
DRONE_PROJECT = REPO / "projects" / "SimulationDrone"


@pytest.fixture(scope="session")
def drone_project():
    """The Drone Lab project, its untracked assets generated on first use."""
    if not (DRONE_PROJECT / "Assets" / "Scenes" / "GateRun.unhuman").is_file():
        subprocess.run([sys.executable, str(DRONE_PROJECT / "Tools" / "generate_drone_scene.py")], check=True)
    return DRONE_PROJECT


WHEEL_SCENE = """Scene: Wheel
SceneFormat: 2
Entities:
  - Entity: 101
    TagComponent:
      Tag: Floor
    TransformComponent:
      Translation: [0, -0.5, 0]
      Rotation: [0, 0, 0]
      Scale: [1, 1, 1]
    RigidBody3DComponent:
      BodyType: 0
    BoxCollider3DComponent:
      Offset: [0, 0, 0]
      HalfExtent: [5, 0.5, 5]
      Friction: 0.5
      Restitution: 0
  - Entity: 102
    TagComponent:
      Tag: Wheel
    TransformComponent:
      Translation: [0, 3, 0]
      Rotation: [0, 0, 0]
      Scale: [1, 1, 1]
    RigidBody3DComponent:
      BodyType: 2
      Mass: 1
      AngularDamping: 0
    SphereCollider3DComponent:
      Offset: [0, 0, 0]
      Radius: 0.25
      Friction: 0.5
      Restitution: 0
    Joint3DComponent:
      Type: Hinge
      ConnectedEntity: 0
      Anchor: [0, 0, 0]
      Axis: [0, 1, 0]
"""


@pytest.fixture
def wheel_project(tmp_path):
    """A wheel on a vertical hinge fixed to the world, three metres over a floor."""
    (tmp_path / "Assets" / "Scenes").mkdir(parents=True)
    (tmp_path / "Assets" / "Scenes" / "Wheel.unhuman").write_text(WHEEL_SCENE)
    (tmp_path / "Project.uheproject").write_text(
        'Project:\n  Name: Wheel\n  EngineVersion: "0.1"\n  StartScene: "Assets/Scenes/Wheel.unhuman"\n')
    return tmp_path
