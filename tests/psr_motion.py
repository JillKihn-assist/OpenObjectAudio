# SPDX-License-Identifier: Apache-2.0
"""Check large PSR motion across block boundaries and random entry points."""
from argparse import ArgumentParser
from array import array
from pathlib import Path
import sys
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import benchmark_psr as psr


def capture(lib, layout, case, size, start):
    config = SimpleNamespace(frames=size, blocks=2048 // size)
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
    cases = ("wide-rectangle", "horizontal", "wide-arc-cap", "alternating", "paired", "polar-cap")
    for layout in psr.CHANNELS:
        for case in cases:
            reference = capture(lib, layout, case, 256, 0)
            for size, start in ((64, 0), (32, 992), (128, 1664)):
                # A fresh renderer at a non-zero sample has no cached direction.
                actual = capture(lib, layout, case, size, start)
                for index, (plane, expected) in enumerate(zip(actual, reference)):
                    if plane.tobytes() != expected[start:].tobytes():
                        raise ValueError((layout, case, size, start, index))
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
