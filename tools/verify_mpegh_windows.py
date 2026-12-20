#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare MPEG-H sine/KBD transitions and TNS with direct IMDCT and FFmpeg USAC."""
from verify_mpegh_history import main, verify_sequence
from fixtures import mpegh_tns
from fixtures.mpegh_windows import FRAMES, UNITS, reference


def verify(args, directory):
    boundaries = [unit[1] for unit in UNITS]
    report = verify_sequence(args, directory, 'windows', FRAMES, boundaries, reference())
    report['kbd_tns'] = verify_sequence(args, directory, 'kbd_tns', mpegh_tns.FRAMES,
                                        mpegh_tns.BOUNDARIES, mpegh_tns.reference())
    return report


if __name__ == '__main__':
    main(__doc__, verify)
