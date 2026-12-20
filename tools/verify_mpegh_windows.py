#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare MPEG-H window transitions with direct IMDCT and a shared USAC projection."""
from verify_mpegh_history import main, verify_sequence
from fixtures.mpegh_windows import FRAMES, UNITS, reference


def verify(args, directory):
    boundaries = [unit[1] for unit in UNITS]
    return verify_sequence(args, directory, 'windows', FRAMES, boundaries, reference())


if __name__ == '__main__':
    main(__doc__, verify)
