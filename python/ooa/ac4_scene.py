# SPDX-License-Identifier: Apache-2.0
"""OOA loudspeaker rendering of bound AC-4 room points on a serial worker."""
from __future__ import annotations

from array import array
from dataclasses import dataclass
from itertools import chain, groupby
from typing import Iterable, Iterator

from .ac4 import Ac4Block
from .render import RenderedBlock, Renderer
from .scene import AdmDirectSpeaker, Element, Endpoint, GainRamp, SceneFrame, Update


def _point_targets(panner: Renderer, block: Ac4Block, origin: int) -> tuple[tuple[float, ...], ...]:
    # Render one unit sample per target on a separate clock. Each output
    # column is the full speaker-gain vector for that update, in bus order.
    motions = []
    for u in block.object_updates:
        if block.lfe_first and u.signal_index == 0:
            continue
        # TS 103 190-2 §6.3.9.8.4: left to right, front to back, signed height.
        point = Endpoint((2 * u.x - 1, 1 - 2 * u.y, u.z), u.gain if u.active else 0.0)
        t = origin + len(motions)
        motions.append(Update(1, "adm_cartesian", "update" if motions else "initial", t, t, point, point, t, t))
    count = len(motions)
    if not count:
        return ()
    scene = SceneFrame(block.epoch, block.sample_rate, origin, count, (0, count), (1,),
                       (array("f", [1]) * count,), (Element(1, "object", (1,), ()),), tuple(motions))
    return tuple(zip(*panner.process(scene).planes))


@dataclass(frozen=True)
class _Ramp:
    begin: int
    end: int
    start: tuple[float, ...]
    target: tuple[float, ...]

    def previous(self, at: int) -> tuple[float, ...]:
        """Speaker gains reached just before the next activation."""
        if at > self.end:
            return self.target
        phase = (at - 1 - self.begin) / (self.end - self.begin)
        return tuple((1 - phase) * a + phase * b for a, b in zip(self.start, self.target))


def _scene(block: Ac4Block, speakers, ramps: dict[int, _Ramp], begin: int, end: int) -> SceneFrame:
    at = block.start_sample + begin
    ids, planes, elements = [], [], []
    n = block.channels
    for index, ramp in ramps.items():
        signal = index + 1
        ids.append(signal)
        planes.append(block.pcm[begin*n + index:end*n:n])
        # Use the native DirectSpeakers gain interpolator for every route.
        for ch, speaker in enumerate(speakers):
            last = ramp.target[ch]
            first = ramp.start[ch] if at < ramp.end else last
            if not first and not last:
                continue
            envelope = (GainRamp(ramp.begin, ramp.end, ramp.begin, ramp.end, first)
                        if first != last else None)
            # LFE1 routes by label. ADM still requires a nominal position.
            lfe = speaker.name == "lfe"
            position = (0, -30, 1) if lfe else speaker.position
            route = AdmDirectSpeaker(signal, *position, last, (None, None), (None, None),
                                     (None, None), None, None, None, ("LFE1",) if lfe else (), gain_ramp=envelope)
            elements.append(Element(signal + ch*n, "adm_direct_speaker", (signal,), (), route))
    return SceneFrame(block.epoch, block.sample_rate, at, end - begin, (0, end - begin),
                      tuple(ids), tuple(planes), tuple(elements))


def render_objects(library, blocks: Iterable[Ac4Block], *, layout: str) -> Iterator[RenderedBlock]:
    """Render consecutive AC-4 AUs with bound OAMD.

    Use ac4_reader(direct_objects=True, bind_oamd=True) or select an A-JOC
    object mode with ajoc="objects", "wet", "adaptive" or "adaptive_core".
    A dedicated LFE feeds
    only the LFE speaker and is omitted on stereo.
    Start a new iterator after a seek. To retain history, pass preroll AUs through
    this iterator and discard their rendered output. Each yielded block owns its
    planes in the selected loudspeaker layout's order.
    """
    if layout == "binaural":
        raise ValueError("AC-4 point rendering requires a loudspeaker layout")
    stream = iter(blocks)
    first = next(stream, None)
    if first is None:
        return
    ramps: dict[int, _Ramp] = {}
    expected = first.start_sample
    origin = 0
    with library.renderer(layout, sample_rate=first.sample_rate, epoch=first.epoch,
                          adm_cartesian="allocentric") as panner, \
            library.renderer(layout, sample_rate=first.sample_rate, epoch=first.epoch) as renderer:
        for block in chain((first,), stream):
            if not block.oamd_bound or not block.object_count:
                raise ValueError("AC-4 rendering requires object signals with bound OAMD")
            if (block.start_sample != expected or block.epoch != first.epoch or
                    block.sample_rate != first.sample_rate or block.channels != first.channels or
                    block.channel_mode != first.channel_mode):
                raise ValueError("expected contiguous AC-4 blocks of one epoch, rate and object layout")
            if block.sequence_counter == 0:
                ramps.clear()
            planes = tuple(array("f") for _ in renderer.speakers)
            targets = _point_targets(panner, block, origin)
            origin += len(targets)
            points = iter(targets)

            def append(begin, end):
                part = renderer.process(_scene(block, renderer.speakers, ramps, begin, end))
                for dest, src in zip(planes, part.planes):
                    dest.extend(src)

            begin = 0
            for at, group in groupby(block.object_updates, key=lambda update: update.sample_offset):
                if at > begin:
                    append(begin, at)
                t = block.start_sample + at
                for u in group:
                    if block.lfe_first and u.signal_index == 0:
                        target = tuple(u.gain if u.active and s.name == "lfe" else 0.0 for s in renderer.speakers)
                    else:
                        target = next(points)
                    old = ramps.get(u.signal_index)
                    start = old.previous(t) if old else (0.0,) * len(target)
                    # OOA's D+1 convention puts the old gain one sample before activation.
                    ramps[u.signal_index] = _Ramp(t - 1, t + u.ramp_samples, start, target)
                begin = at
            append(begin, block.frames)
            expected += block.frames
            yield RenderedBlock(block.start_sample, (0, block.frames), planes)
        renderer.drain()
