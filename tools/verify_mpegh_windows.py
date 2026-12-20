#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare shared and separate MPEG-H windows and TNS with direct IMDCT and FFmpeg USAC."""
from verify_mpegh_history import main, verify_sequence
from fixtures.mpegh_windows import FRAMES, UNITS, reference


def verify(args, directory):
    from fixtures import mpegh_separate, mpegh_tns

    boundaries = [unit[1] for unit in UNITS]
    report = verify_sequence(args, directory, 'windows', FRAMES, boundaries, reference())
    for name, fixture in (('kbd_tns', mpegh_tns), ('separate', mpegh_separate)):
        report[name] = verify_sequence(args, directory, name, fixture.FRAMES,
                                       fixture.BOUNDARIES, fixture.reference())
    return report


if __name__ == '__main__':
    main(__doc__, verify)
