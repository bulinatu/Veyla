"""Deterministic model of the 200 ms congestion-report EWMA.

This is not a network emulator and not a substitute for the console's own
control loop. It only documents how the value Veyla reports reacts to isolated
and sustained loss, so the 0.7/0.3 alpha can be reviewed instead of guessed.
"""

ALPHA = 0.2
MAX = 0.05
INTERVAL_MS = 200


def run(instants):
    value = 0.0
    out = []
    for instant in instants:
        value = value * (1.0 - ALPHA) + instant * ALPHA
        value = min(value, MAX)
        out.append(value)
    return out


def ms_intervals(values, limit):
    return sum(1 for v in values if v > limit) * INTERVAL_MS


def main():
    burst = run([0.10] + [0.0] * 20)
    print("isolated 10% burst, reported:", [f"{v*100:.1f}%" for v in burst[:6]])
    print("  first interval:", f"{burst[0]*100:.1f}%", "(below the 5% clamp)")
    print("  back under 0.5% after:", ms_intervals(burst, 0.005), "ms")

    burst20 = run([0.20] + [0.0] * 20)
    print("isolated 20% burst, first interval:", f"{burst20[0]*100:.1f}%")

    sustained_20 = run([0.20] * 30)
    reached = next((i for i, v in enumerate(sustained_20) if v >= MAX), None)
    print("sustained 20% loss reaches 5% after:",
          (reached + 1) * INTERVAL_MS if reached is not None else "never", "ms")

    sustained_2 = run([0.02] * 30)
    print("sustained 2% loss settles at:", f"{sustained_2[-1]*100:.2f}%")

    recovery = run([0.20] * 10 + [0.0] * 30)
    print("after 2 s of 20% loss, back under 0.5% after:",
          ms_intervals(recovery[10:], 0.005), "ms")


if __name__ == "__main__":
    main()
