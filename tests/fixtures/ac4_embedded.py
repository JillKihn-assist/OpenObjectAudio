# SPDX-License-Identifier: Apache-2.0
"""Version-1 AC-4 frames with inline groups (TS 103 190-2 §§4.6, 6.2.1.2–7)."""
from struct import pack

from ac4_metadata_cli import metadata as inline_metadata
from ac4_mp4 import bits
from ac4_objects_cli import audio_data
from ac4_surround_cli import coded_audio
from fixtures.ac4_grouped_channels import _group, audio_metadata, presentation_data
from fixtures.ac4_hfr import RATES, _source
from fixtures.ac4_presentations import _identifier, _packet, _variable


def _multiply(index):
    return [(0, 1)] if index <= 4 or 7 <= index <= 9 else []


def _presentation(index, fraction, group, slot, pres_sync, compat, *, identifier=None, outer_id=2,
                  enabled=None, reserved=b'', length_delta=0):
    # The outer ac4_presentation_info carries the unary version and md_compat.
    # Its optional membership ID precedes the first clock and EMDF descriptor.
    outer = [(0, 1), (7, 3)] + _variable(0) + [(2, 2), (compat, 3)] + _identifier(outer_id)
    outer += _multiply(index) + [(0, 10), (0, 1)]  # emdf_info, b_hsf_ext

    # The inner ac4_presentation_v1_info has its own ID, clocks and EMDF.
    # Single group: the group descriptor itself occupies ac4_sgi_specifier.
    inner = [(1, 1)] + _identifier(identifier) + _multiply(index)
    if 5 <= index <= 12:
        inner += [(fraction > 1, 1)]
        if index >= 10 and fraction > 1:
            inner += [(fraction == 4, 1)]
    inner += [(0, 10), (enabled is not None, 1)]
    if enabled is not None:
        inner += [(enabled, 1)]
    inner += group + [(0, 3), (pres_sync, 1), (slot, 2)]

    # §6.2.1.5 counts whole bytes starting at the first bit of inner.
    # The following pair of flags belongs to the outer presentation.
    data = bits(inner) + reserved
    size = len(data) + length_delta
    outer += [(size % 32, 5), (size >= 32, 1)]
    if size >= 32:
        outer += _variable(size >> 5)
    return outer + [(int.from_bytes(data, 'big'), 8*len(data)), (0, 2)]


def _frame(seq, index, sync, presentations, parts):
    toc = [(1, 2), (seq, 10), (0, 1), (1, 1), (index, 4), (sync, 1)]
    toc += [(1, 1), (0, 1)] if len(presentations) == 1 else [(1, 2), (0, 4)]
    for p in presentations:
        toc += p
    return _packet(toc, parts)


def _channels(mode, independent, sus_ver, classifier=None):
    group = _group(mode, independent, 48000, False)
    group.insert(1, (sus_ver, 1))  # Explicit only for channel audio in version 1.
    if classifier is not None:
        group[-1:] = [(1, 1), (classifier, 3), (0, 1)]
    return group


def _slice(payload, phase, fraction):
    # Distribute the audio_size header itself across transmissions.
    return payload[phase:phase+1] if phase+1 < fraction else payload[phase:]


def channel(mode, seq=0, *, index=13, fraction=1, sus_ver=1, independent=True, pres_independent=None,
            dialnorm=96, config=0, compat=None, audio=None, metadata=None, presentation=None,
            classifier=None, **options):
    """One transmission of a single embedded channel presentation."""
    if compat is None:
        compat = 0 if mode < 2 else 1 if mode < 5 else 2
    if pres_independent is None:
        pres_independent = independent
    if audio is None:
        clock = RATES.get((index, fraction), index)
        audio = audio_data(mode+1, clock) if mode < 2 else coded_audio(mode, config, clock)
    if metadata is None:
        metadata = audio_metadata(mode) if sus_ver else inline_metadata()
    if presentation is None:
        presentation = presentation_data(mode, dialnorm)
    phase = seq % fraction
    if phase:
        independent = pres_independent = False
        presentation = b''
    group = _channels(mode, independent, sus_ver, classifier)
    program = _presentation(index, fraction, group, 0, pres_independent, compat, **options)
    payload = pack('>H', len(audio) << 1) + audio + metadata
    return _frame(seq, index, independent and pres_independent, [program],
                  [presentation, _slice(payload, phase, fraction)])


def wrap(unit, index=13, *, fraction=1, seq=0, **options):
    """Port a single version-2 direct or A-JOC fixture to an embedded group."""
    sync, compat, pres, oamd, descriptor, audio, payloads = _source(unit, RATES.get((index, fraction), index))
    external = len(payloads) == 3
    frames = []
    for phase in range(fraction):
        first = phase == 0
        group = [(0b1010, 4), (external, 1)]
        parts = [payloads[0] if first else b'']
        if external:
            group += [(first*oamd, 1), (1, 2)]
            schedule = payloads[1]
            parts.append(schedule[phase*len(schedule)//fraction:(phase+1)*len(schedule)//fraction])
        group += [descriptor, (first*audio, 1), (len(parts), 2), (0, 1)]
        parts.append(_slice(payloads[-1], phase, fraction))
        program = _presentation(index, fraction, group, 0, first*pres, compat, **options)
        frames.append(_frame(seq, index, first*sync, [program], parts))
        seq = seq % 1020 + 1
    return frames


def shared(seq, *, ids=(33, 1), order=(0, 1), independent=True, sus_ver=1, legacy=False,
           pres_independent=None, global_sync=None, classifier=None):
    """Two presentations share one mono audio substream at slot 1."""
    if pres_independent is None:
        pres_independent = independent
    if global_sync is None:
        global_sync = independent and pres_independent
    group = _channels(0, independent, sus_ver, classifier)
    first = _presentation(13, 1, group, 0, pres_independent, 0, identifier=ids[0])
    audio = audio_data(1, 13)
    payload = pack('>H', len(audio) << 1) + audio + (audio_metadata(0) if sus_ver else inline_metadata())
    parts = [presentation_data(0, 88), payload]
    if legacy:
        # Part 1 presentation, no presentation substream. Its inline
        # metadata is authoritative only when selecting this program.
        second = [(1, 1), (0, 1), (0, 3)] + _identifier(ids[1])
        second += [(0, 10), (0, 4), (independent, 1), (1, 2), (0, 2)]
    else:
        second = _presentation(13, 1, group, 2, independent, 0, identifier=ids[1])
        parts.append(presentation_data(0, 96))
    return _frame(seq, 13, global_sync, [(first, second)[i] for i in order], parts)
