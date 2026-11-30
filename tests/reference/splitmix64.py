"""Independent oracle for marketlab::Rng (SplitMix64 streams). Prints golden vectors."""
M = (1 << 64) - 1
GAMMA = 0x9E3779B97F4A7C15


def mix(z):
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M
    return z ^ (z >> 31)


def stream(seed, stream_id):
    state = mix(seed ^ mix((stream_id + 1) & M))
    while True:
        state = (state + GAMMA) & M
        yield mix(state)


if __name__ == "__main__":
    # Plain SplitMix64 from state 0 (published reference values start 0xe220a8397b1dcdaf).
    s = 0
    for _ in range(3):
        s = (s + GAMMA) & M
        print(hex(mix(s)))
    for seed, sid in [(42, 0), (42, 1), (7, 3)]:
        g = stream(seed, sid)
        print(seed, sid, [hex(next(g)) for _ in range(3)])
