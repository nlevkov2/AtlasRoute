"""Independent oracle for marketlab::Rng: PCG32 (XSH-RR 64/32), the manifest's algorithm, version 1.

Written from the PCG paper's definition. Prints the golden vectors used by event_kernel_test.cpp.
"""
M64 = (1 << 64) - 1


def pcg32(seed, sequence):
    increment = (sequence << 1 | 1) & M64
    state = ((increment + seed) * 6364136223846793005 + increment) & M64
    while True:
        old, state = state, (state * 6364136223846793005 + increment) & M64
        word = ((old >> 18 ^ old) >> 27) & 0xFFFFFFFF
        turn = old >> 59
        yield (word >> turn | word << (32 - turn)) & 0xFFFFFFFF


def mix(z):  # SplitMix64 finalizer
    z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9 & M64
    z = (z ^ z >> 27) * 0x94D049BB133111EB & M64
    return z ^ z >> 31


def substream(seed, stream, sub):
    """sub 0 is the manifest stream itself; others are the simulator's own derivation."""
    return pcg32(seed, stream) if sub == 0 else pcg32(mix(seed ^ mix(sub)), sub << 8 | stream)


if __name__ == '__main__':
    demo = pcg32(42, 54)        # published PCG demo: 0xa15c02b7 0x7b47f409 0xba1d3330 ...
    print([hex(next(demo)) for _ in range(6)])
    for seed, stream, sub in [(101, 1, 0), (101, 1, 5), (106, 6, 1)]:
        g = substream(seed, stream, sub)
        print(seed, stream, sub, [hex(next(g)) for _ in range(3)])
