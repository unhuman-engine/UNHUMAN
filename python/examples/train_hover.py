"""Teach uhe/DroneHover-v0 to fly to its target with numpy alone.

The policy is linear and flies relative to hovering:

    action = clip(HOVER_COMMAND + MIXER @ W @ ((observation - HOVER) / SCALE), 0, 1)

W maps the observation's deviation from a level, still hover on the target to
four accelerations: vertical, in m/s^2, and about the body's x, y and z axes,
in rad/s^2. MIXER turns those into motor commands the way the airframe's own
autopilot does. W = 0 is the constant-hover baseline, which never leaves the
pad.

W is trained with Augmented Random Search (Mania, Guy and Recht, 2018):
perturb W in random directions, fly each perturbation both ways on the same
target, and step along the directions whose two returns differ the most. No
gradients and no network library; a linear map of the full state is enough to
stabilise a quadrotor near hover.

    python examples/train_hover.py --save hover.npz   # about five minutes
    python examples/train_hover.py --play hover.npz

Episodes run in a pool of worker processes, one environment each. The result
depends only on --seed: every episode is a function of its weights and its
seed, whichever worker flies it.
"""

import argparse
import multiprocessing
import os
import time
from concurrent.futures import ProcessPoolExecutor

import gymnasium as gym
import numpy as np

import uhe.envs  # registers uhe/DroneHover-v0
from uhe.envs.drone_hover import ARM, HOVER_COMMAND, MASS, MOTOR_MAX, MOTORS, YAW_PER_NEWTON

INERTIA = (0.0173, 0.0323, 0.0173)  # kg m^2 about the body's x, y and z: Scripts/Autopilot.lua
MIXER = np.column_stack([
    np.full(4, MASS / 4),
    INERTIA[0] * -MOTORS[:, 1] / (4 * ARM**2),
    INERTIA[1] * MOTORS[:, 2] / (4 * YAW_PER_NEWTON),
    INERTIA[2] * MOTORS[:, 0] / (4 * ARM**2),
]) / MOTOR_MAX
# The observation of a drone hovering level on the target, and the size of a typical deviation from it
# (metres, axis components, m/s, rad/s, thrust fractions), so that every weight starts out on one scale.
HOVER = np.concatenate([np.zeros(3), (0, 1, 0), (0, 0, -1), np.zeros(6), np.full(4, HOVER_COMMAND)])
SCALE = np.concatenate([np.full(3, 1.0), np.full(6, 0.1), np.full(6, 1.0), np.full(4, 0.05)])

# Training starts in the air: on the pad, contact hides what the attitude weights do, and staying put
# is the one thing a random perturbation reliably gets right.
TRAINING_START = {"start_height": 2.5}
# Seeds the training never draws (it draws below 2**31), so the scores are on unseen targets.
EVALUATION_SEEDS = range(2**31, 2**31 + 10)

_env = None


def _start_worker():
    global _env
    _env = gym.make("uhe/DroneHover-v0")


def _fly(job):
    """(return, final distance to the target) of one episode."""
    weights, seed, options = job
    observation, _ = _env.reset(seed=int(seed), options=options)
    total = 0.0
    while True:
        action = np.clip(HOVER_COMMAND + MIXER @ (weights @ ((observation - HOVER) / SCALE)), 0.0, 1.0)
        observation, reward, terminated, truncated, info = _env.step(action)
        total += reward
        if terminated or truncated:
            return total, info["distance"]


def evaluate(pool, weights):
    """Mean return and final distance from the pad, as the environment starts by default."""
    results = np.array(list(pool.map(_fly, [(weights, seed, None) for seed in EVALUATION_SEEDS])))
    return results.mean(axis=0)


def train(pool, iterations, directions, seed, step_size=0.3, noise=0.3):
    rng = np.random.default_rng(seed)
    weights = np.zeros((4, 19))
    elite = directions // 2
    for iteration in range(1, iterations + 1):
        deltas = rng.standard_normal((directions, *weights.shape))
        # Both signs of a direction fly the same target, so their difference measures the direction, not the target.
        seeds = rng.integers(2**31, size=directions)
        jobs = [(weights + sign * noise * delta, s, TRAINING_START)
                for delta, s in zip(deltas, seeds) for sign in (1.0, -1.0)]
        returns = np.array(list(pool.map(_fly, jobs)))[:, 0].reshape(directions, 2)
        best = np.argsort(returns.max(axis=1))[-elite:]
        spread = returns[best].std()
        gains = returns[best, 0] - returns[best, 1]
        weights += step_size / (elite * spread) * np.tensordot(gains, deltas[best], axes=1)
        print(f"iteration {iteration:3d}: mean return {returns.mean():6.1f}, best {returns.max():6.1f}", flush=True)
    return weights


def report(label, pool, weights):
    mean_return, mean_distance = evaluate(pool, weights)
    print(f"{label}: mean return {mean_return:.1f}, mean final distance {mean_distance:.3f} m "
          f"over {len(EVALUATION_SEEDS)} seeds")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--iterations", type=int, default=50)
    parser.add_argument("--population", type=int, default=32, help="directions per iteration, each flown twice")
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--workers", type=int, default=min(6, os.cpu_count()))
    parser.add_argument("--save", metavar="POLICY.npz", help="write the trained weights here")
    parser.add_argument("--play", metavar="POLICY.npz", help="evaluate saved weights instead of training")
    args = parser.parse_args()

    # Spawned, not forked: numpy's threads are already running in this process.
    context = multiprocessing.get_context("spawn")
    with ProcessPoolExecutor(args.workers, mp_context=context, initializer=_start_worker) as pool:
        if args.play:
            report("policy", pool, np.load(args.play)["weights"])
            return
        report("constant hover", pool, np.zeros((4, 19)))
        start = time.perf_counter()
        weights = train(pool, args.iterations, args.population, args.seed)
        print(f"trained in {time.perf_counter() - start:.0f} s")
        report("trained", pool, weights)
    if args.save:
        np.savez(args.save, weights=weights)


if __name__ == "__main__":
    main()
