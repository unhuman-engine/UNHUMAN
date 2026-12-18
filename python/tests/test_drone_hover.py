import numpy as np
import pytest
from gymnasium.utils.env_checker import check_env

from uhe.envs import DroneHoverEnv
from uhe.envs.drone_hover import HOVER_COMMAND


@pytest.fixture
def env(drone_project):
    environment = DroneHoverEnv(drone_project)
    yield environment
    environment.close()


def test_passes_the_gymnasium_checker(env):
    check_env(env, skip_render_check=True)


def test_same_seed_same_actions_same_episode(drone_project):
    def rollout(seed):
        environment = DroneHoverEnv(drone_project)
        observation, _ = environment.reset(seed=seed)
        actions = np.random.default_rng(seed).uniform(0.3, 0.6, size=(60, 4))
        trace = [observation]
        for action in actions:
            trace.append(environment.step(action)[0])
        environment.close()
        return np.array(trace)

    first = rollout(5)
    assert np.array_equal(first, rollout(5))
    assert not np.array_equal(first[0], rollout(6)[0]), "another seed picks another target"


def test_climbs_to_a_target_overhead_and_holds_it(env):
    observation, _ = env.reset(seed=0, options={"target": (0.0, 2.5, 0.0)})

    # Equal commands on all four motors push straight up; a PD loop on height is enough.
    for _ in range(240):
        height_error, climb = observation[1], observation[10]
        command = np.clip(HOVER_COMMAND * (1 + 0.6 * height_error - 0.5 * climb), 0, 1)
        observation, _, terminated, truncated, info = env.step(np.full(4, command))
        assert not terminated
    assert info["distance"] < 0.15
    assert observation[4] > 0.999, "it stayed level"


def test_an_airborne_start_hovers_on_the_hover_command(env):
    start, _ = env.reset(seed=0, options={"start_height": 2.5})
    observation = start
    for _ in range(120):
        observation, _, terminated, _, _ = env.step(np.full(4, HOVER_COMMAND))
        assert not terminated
    assert np.allclose(observation, start, atol=1e-3), "it neither sagged nor drifted"


def test_more_thrust_at_the_front_pitches_the_nose_up(env):
    observation, _ = env.reset(seed=0)
    for _ in range(30):  # off the pad first
        observation, *_ = env.step(np.full(4, 0.6))
    # Motors 1 and 3 are the front pair.
    for _ in range(6):
        observation, *_ = env.step(np.array([0.6, 0.45, 0.6, 0.45]))
    forward_y = observation[7]
    assert forward_y > 0.05


def test_flipping_over_ends_the_episode(env):
    env.reset(seed=0)
    for _ in range(300):
        _, reward, terminated, _, _ = env.step(np.array([1.0, 0.0, 0.0, 1.0]))
        if terminated:
            break
    assert terminated and reward == -10.0
