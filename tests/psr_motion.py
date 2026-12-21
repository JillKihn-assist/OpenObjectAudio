# SPDX-License-Identifier: Apache-2.0
"""Check large PSR motion across block boundaries and random entry points."""
from argparse import ArgumentParser
from array import array
from pathlib import Path
import sys
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import benchmark_psr as psr


def capture(lib, layout, case, size, start, duration, cycles=1):
    config = SimpleNamespace(frames=size, blocks=duration // size, cycles=cycles)
    planes = [array("f") for _ in range(psr.CHANNELS[layout])]
    panner = "psr-5.1" if layout == "5.1" else "psr-auto"
    with lib.renderer(layout, sample_rate=psr.RATE, point_panner=panner) as renderer:
        for index, frame in enumerate(psr.frames(lib, case, config)):
            with frame:
                if index * size < start:
                    continue
                block = renderer.process(frame)
                if (block.start_sample != index * size or block.sample_count != size or block.delay_samples
                        or len(block.planes) != len(planes) or any(block.planes[3])):
                    raise ValueError((layout, case, size, index, "clock, layout or LFE"))
                for plane, pcm in zip(planes, block.planes):
                    plane.extend(pcm)
    return planes


def verify(lib):
    checks = samples = 0

    def compare(layout, case, duration, block, ranges):
        nonlocal checks, samples
        reference = capture(lib, layout, case, block, 0, duration)
        for size, start in ranges:
            # A fresh renderer at a non-zero sample has no cached direction.
            actual = capture(lib, layout, case, size, start, duration)
            for index, (plane, expected) in enumerate(zip(actual, reference)):
                if plane.tobytes() != expected[start:].tobytes():
                    raise ValueError((layout, case, size, start, index))
                samples += len(plane)
            checks += 1

    for layout in psr.CHANNELS:
        for case in ("wide-rectangle", "horizontal", "wide-arc-cap", "alternating", "paired", "paired-high", "polar-cap"):
            compare(layout, case, 2048, 256, ((64, 0), (32, 992), (128, 1664)))
    # One-sample frames force scalar integration. Odd blocks change which
    # consecutive centres can share a face lookup, including after a seek.
    for layout in ("5.1.4", "7.1.4"):
        for case in ("wide-rectangle", "wide-arc-cap", "horizontal", "paired-high", "meridian"):
            compare(layout, case, 255, 255, ((1, 0), (15, 45)))
    # Running for longer must not slow down the path or reset its clock.
    for case in ("wide-rectangle", "horizontal", "wide-arc-cap", "alternating", "paired", "paired-high"):
        once = capture(lib, "7.1.4", case, 32, 0, 96)
        repeated = capture(lib, "7.1.4", case, 32, 0, 96, cycles=3)
        for index, (plane, expected) in enumerate(zip(repeated, once)):
            if plane.tobytes() != expected.tobytes() * 3:
                raise ValueError((case, "cycle", index))
            samples += len(plane)
        checks += 1
    print(f"{checks} PSR motion comparisons, {samples} identical channel samples")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--python-dir", type=Path, default=Path(__file__).resolve().parents[1] / "python")
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, str(args.python_dir))
    from ooa import Library

    verify(Library(args.library.resolve()))
