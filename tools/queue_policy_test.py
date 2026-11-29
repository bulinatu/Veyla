"""Deterministic encoded-queue occupancy check.

Models the old 2-frame queue and the new ~300 ms (18-frame at 60 fps) queue
while the decoder is unavailable for one or two source intervals. This is a
policy test, not a decoder benchmark.
"""

FPS = 60
INTERVAL_MS = 1000 / FPS


def simulate(capacity, stall_ms):
    arrivals = int(round(stall_ms / INTERVAL_MS))
    queued = 0
    dropped = 0
    for _ in range(arrivals):
        if queued >= capacity:
            queued -= 1  # oldest access unit is discarded
            dropped += 1
        queued += 1
    return arrivals, queued, dropped


def main():
    print(f"60 fps, source interval {INTERVAL_MS:.1f} ms")
    for stall in (50, 100, 250):
        print(f"decoder unavailable for {stall} ms")
        for label, cap in (("old 2-frame", 2), ("new 18-frame", 18)):
            arrivals, queued, dropped = simulate(cap, stall)
            print(f"  {label:12s} arrivals={arrivals} queued={queued} "
                  f"dropped={dropped} idr={'yes' if dropped else 'no'}")


if __name__ == "__main__":
    main()
