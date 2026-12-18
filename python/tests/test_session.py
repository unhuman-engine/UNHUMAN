import numpy as np
import pytest

from uhe import Session, UheError, _native


def test_find_names_entities_and_refuses_unknown_ones(drone_project):
    with Session(drone_project) as sim:
        assert sim.find("Drone") != 0
        with pytest.raises(UheError, match="no entity is called 'Nobody'"):
            sim.find("Nobody")


def test_a_resting_drone_reads_its_pad(drone_project):
    with Session(drone_project) as sim:
        drone = sim.find("Drone")
        sim.set_script_enabled(drone, False)
        sim.step(120)
        state = sim.body_state(drone)
        assert state.position[1] == pytest.approx(0.26, abs=0.02)
        assert np.allclose(state.rotation, [0, 0, 0, 1], atol=1e-3)
        accelerometer, gyro = sim.imu(drone)
        assert accelerometer[1] == pytest.approx(9.81, abs=0.05)
        assert np.linalg.norm(gyro) < 1e-3
        distance, hit = sim.raycast(drone, (0, -1, 0), 5.0)
        assert hit == sim.find("Launch Pad")
        assert distance == pytest.approx(0.06, abs=0.02)
        assert sim.raycast(drone, (0, 1, 0), 5.0) is None
        scan = sim.lidar(drone, beams=8, channels=2, min_elevation=-np.pi / 2, max_range=50.0)
        assert scan.shape == (2, 8)
        assert np.allclose(scan[0], distance, atol=1e-3), "the lowest channel looks straight down at the pad"
        with pytest.raises(UheError, match="at least one beam"):
            sim.lidar(drone, beams=0)


def test_a_force_acts_for_one_tick(drone_project):
    with Session(drone_project) as sim:
        drone = sim.find("Drone")
        sim.set_script_enabled(drone, False)
        # Twice the weight for a second: the net force is one g upwards.
        for _ in range(round(1.0 / sim.fixed_step)):
            sim.apply_force(drone, (0, 2 * 9.81, 0))
            sim.step(1)
        climbing = sim.body_state(drone).linear_velocity[1]
        # The scene gives the drone a linear damping of 0.15/s, so it reaches
        # g (1 - e^-0.15) / 0.15 rather than g after a second.
        assert climbing == pytest.approx(9.81 * (1 - np.exp(-0.15)) / 0.15, rel=0.02)
        sim.step(1)
        # Without the force it decelerates at g again.
        assert sim.body_state(drone).linear_velocity[1] < climbing


def test_teleport_and_randomization_last_until_reset(drone_project):
    with Session(drone_project) as sim:
        drone = sim.find("Drone")
        sim.set_script_enabled(drone, False)
        pad = sim.body_state(drone).position
        sim.set_gravity((0, 0, 0))
        sim.set_pose(drone, pad + np.array([0.0, 5.0, 0.0]))
        sim.set_velocity(drone, angular=(0, 1.0, 0))
        sim.step(60)
        state = sim.body_state(drone)
        assert state.position[1] == pytest.approx(pad[1] + 5.0, abs=1e-3), "nothing pulls it down"
        assert state.angular_velocity[1] == pytest.approx(np.exp(-0.4 * 60 * sim.fixed_step), rel=0.02)
        sim.set_mass(drone, 2.0)
        with pytest.raises(UheError, match="no running dynamic 3D body"):
            sim.set_mass(sim.find("Launch Pad"), 2.0)
        with pytest.raises(UheError, match="positive"):
            sim.set_mass(drone, -1.0)

        sim.reset(0)
        sim.set_script_enabled(drone, False)
        assert np.array_equal(sim.body_state(drone).position, pad)
        sim.step(1)
        assert sim.imu(drone)[0][1] == pytest.approx(9.81, abs=0.05), "the reset brought gravity back"


def test_reset_replays_the_same_run(drone_project):
    with Session(drone_project) as sim:
        sim.step(600)
        first = sim.state_hash
        position = sim.body_state(sim.find("Drone")).position
        sim.reset(0)
        assert sim.tick == 0
        sim.step(600)
        assert sim.state_hash == first
        assert np.array_equal(sim.body_state(sim.find("Drone")).position, position)


def test_two_sessions_step_independently(drone_project):
    with Session(drone_project) as alone:
        alone.step(600)
        expected = alone.state_hash
    with Session(drone_project) as first, Session(drone_project) as second:
        # Interleaved, as a vector of environments in one process steps them.
        for _ in range(600):
            first.step(1)
            second.step(1)
        assert first.state_hash == expected
        assert second.state_hash == expected


def test_a_session_keeps_its_own_project_scripts(drone_project, wheel_project):
    with Session(drone_project) as drone_sim, Session(wheel_project):
        # Opened second, the wheel project is the one mounted now; the drone's
        # autopilot must still be found when its session restarts.
        drone_sim.reset(0)
        drone_sim.step(round(3.0 / drone_sim.fixed_step))
        assert drone_sim.body_state(drone_sim.find("Drone")).position[1] > 1.0


def test_joint_motors_and_encoders(wheel_project):
    with Session(wheel_project) as sim:
        wheel = sim.find("Wheel")
        sim.set_joint_motor(wheel, "velocity", 2.0, max_force=30.0)
        sim.step(240)
        position, velocity = sim.joint_state(wheel)
        assert velocity == pytest.approx(2.0, abs=0.05)
        # A joint fixed to the world holds the wheel where it was.
        assert sim.body_state(wheel).position[1] == pytest.approx(3.0, abs=1e-3)
        with pytest.raises(UheError, match="has no running joint"):
            sim.joint_state(sim.find("Floor"))
        with pytest.raises(KeyError):
            sim.set_joint_motor(wheel, "sideways")


def test_the_engine_starts_again_after_a_shutdown(drone_project):
    lib = _native.library()
    lib.uhe_shutdown()
    assert lib.uhe_init(str(_native.find_library()).encode()) == 0, lib.uhe_last_error().decode()
    with Session(drone_project) as sim:
        sim.step(10)
        assert sim.tick == 10


def test_errors_name_the_problem(tmp_path):
    with pytest.raises(UheError, match="no project at"):
        Session(tmp_path / "missing")
