"""Independent ctypes consumer. Uses the original function table and structure prefixes."""
import ctypes as C
import os
from pathlib import Path
import platform
import subprocess
import sys


def preload_sanitizer(library):
    if os.environ.get("OOA_FFI_ASAN_LOADED"):
        return
    if platform.system() == "Darwin":
        deps = subprocess.check_output(["otool", "-L", library], text=True)
        if "libclang_rt.asan_" not in deps:
            return
        filename = next(Path(line.split()[0]).name for line in deps.splitlines() if "libclang_rt.asan_" in line)
        resource = subprocess.check_output(["clang", "-print-resource-dir"], text=True).strip()
        runtime = Path(resource, "lib", "darwin", filename)
        key = "DYLD_INSERT_LIBRARIES"
    elif platform.system() == "Linux":
        deps = subprocess.check_output(["ldd", library], text=True)
        matches = [line for line in deps.splitlines() if "libasan." in line or "libclang_rt.asan" in line]
        if not matches:
            return
        runtime = Path(matches[0].split("=>")[-1].split()[0])
        key = "LD_PRELOAD"
    else:
        return
    env = os.environ.copy()
    env[key] = str(runtime) + (":" + env[key] if key in env else "")
    # The host interpreter owns process-lifetime allocations. ASan and UBSan
    # instrument libooa's allocation and access boundaries throughout this run.
    env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    env["OOA_FFI_ASAN_LOADED"] = "1"
    os.execve(sys.executable, [sys.executable, *sys.argv], env)


preload_sanitizer(sys.argv[1])
lib = C.CDLL(sys.argv[1])
U = C.c_uint32
L = C.c_uint64
I = C.c_int64
P = C.c_void_p
F = C.c_float
FP = C.POINTER(F)
out_header = [("size", U), ("written", U), ("required", U)]
names = """
query_capability decoder_create decoder_destroy decoder_push decoder_receive decoder_finish
decoder_reset decoder_pending_config decoder_accept_config decoder_diagnostic frame_create frame_retain
frame_release frame_info frame_signal frame_element frame_update frame_blob renderer_create renderer_destroy
renderer_process renderer_drain renderer_reset renderer_diagnostic""".split()


class Table(C.Structure):
    _fields_ = out_header + [("major", U), ("minor", U), ("reserved", U)] + [(n, P) for n in names]


class Array(C.Structure):
    _fields_ = [("data", P), ("count", U), ("stride", U)]


def array(item):
    return Array(C.addressof(item), 1, C.sizeof(item))


class Range(C.Structure):
    _fields_ = [(n, U) for n in ("begin_known", "end_known", "begin", "end")]


class Plane(C.Structure):
    _fields_ = [("size", U), ("id", L), ("samples", FP), ("stride", U)]


class Speaker(C.Structure):
    _fields_ = [("size", U), ("role", U)]


class Element(C.Structure):
    _fields_ = [("size", U), ("kind", U), ("id", L), ("ids", C.POINTER(L)), ("count", U),
                ("speakers", Array), ("motions", Array), ("side_pair", U)]


class FrameDesc(C.Structure):
    _fields_ = [("size", U), ("flags", U), ("epoch", L), ("rate", U), ("count", U),
                ("start", I), ("valid", Range), ("planes", Array), ("elements", Array)]


class FrameInfo(C.Structure):
    _fields_ = out_header + [("epoch", L), ("rate", U), ("count", U), ("start", I)]


class Signal(C.Structure):
    _fields_ = out_header + [("id", L), ("samples", FP), ("count", U), ("stride", U)]


class Target(C.Structure):
    _fields_ = [("size", U), ("flags", U), ("profile", U), ("rate", U), ("epoch", L), ("layout", U)]


class TargetV10(C.Structure):
    _fields_ = Target._fields_ + [("speakers", Array), ("screen_known", U), ("bottom_left", C.c_double * 3),
                                  ("width", C.c_double), ("height", C.c_double), ("cold_start", U)]


class TargetV11(C.Structure):
    _fields_ = TargetV10._fields_ + [("reserved", U), ("native_known", U), ("native_id", U)]


class Buffer(C.Structure):
    _fields_ = [("size", U), ("channels", U), ("capacity", U), ("data", C.POINTER(FP)),
                ("strides", C.POINTER(U))]


class Result(C.Structure):
    _fields_ = out_header + [("needed", U), ("committed", U), ("count", U)]


class ResultV10(C.Structure):
    _fields_ = Result._fields_ + [("start", I), ("epoch", L), ("valid", Range), ("delay", U), ("tail", U)]


class ResultV11(C.Structure):
    _fields_ = ResultV10._fields_ + [("native_known", U), ("native_id", U)]


class PlaybackInfo(C.Structure):
    _fields_ = [(n, U) for n in ("active", "presentation", "known", "drc", "status", "curve", "smoothing")] + [
        (n, C.c_double) for n in ("measured", "normalization", "drc_min", "drc_max")]


class ResultV138(C.Structure):
    _fields_ = ResultV11._fields_ + [("playback", PlaybackInfo)]


class DecoderConfig(C.Structure):
    _fields_ = [(n, U) for n in ("size", "flags", "mode", "intent", "source", "clip")] + [("epoch", L)]


class Input(C.Structure):
    _fields_ = [("size", U), ("flags", U), ("bytes", P), ("length", L), ("epoch", L)]


class Config(C.Structure):
    _fields_ = out_header + [("id", L), ("epoch", L)]


class Query(C.Structure):
    _fields_ = [("size", U), ("feature", U)]


class Capability(C.Structure):
    _fields_ = out_header + [("supported", U)]


table = Table()
lib.ooa_get_api.argtypes = [U, U, U, P]
lib.ooa_get_api.restype = C.c_int32
assert lib.ooa_get_api(1, 0, C.sizeof(table), C.byref(table)) == 0
assert table.written == C.sizeof(table) < table.required

# A capacity ending inside a function pointer must leave every unreported
# byte intact, including the unknown suffix of a future caller's table.
capacity = Table.decoder_create.offset + 1
canary = (C.c_ubyte * (capacity + 7))()
C.memset(canary, 0xA7, len(canary))
assert lib.ooa_get_api(1, 0, capacity, canary) == 0
written = U.from_buffer(canary, C.sizeof(U)).value
assert written == Table.decoder_create.offset
assert bytes(canary[written:]) == bytes([0xA7]) * (len(canary) - written)


def call(name, types, *args, result=C.c_int32):
    return C.CFUNCTYPE(result, *types)(getattr(table, name))(*args)


def feature(id):
    q, c = Query(C.sizeof(Query), id), Capability(C.sizeof(Capability))
    assert call("query_capability", [P, P], C.byref(q), C.byref(c)) == 0
    return bool(c.supported)


def release(f):
    call("frame_release", [P], f, result=None)


# Foreign-allocated arrays and legacy per-item speaker prefix. Drop all input
# data after creation and render from the frame's independently owned storage.
def frame():
    samples = (F * 2)(-0.5, 1.75)
    plane = Plane(C.sizeof(Plane), 101, samples, 1)
    id = L(101)
    speaker = Speaker(C.sizeof(Speaker), 0)
    bed = Element(C.sizeof(Element), 0, 71, C.pointer(id), 1, array(speaker))
    desc = FrameDesc(C.sizeof(FrameDesc), 0, 41, 48000, 2, -11, Range(), array(plane), array(bed))
    out = P()
    assert call("frame_create", [P, P], C.byref(desc), C.byref(out)) == 0 and out.value
    samples[0] = 100
    return out


f = frame()
info = FrameInfo(C.sizeof(FrameInfo))
for _ in range(2):
    assert call("frame_info", [P, P], f, C.byref(info)) == 0
    assert info.size == info.written == C.sizeof(info) < info.required
    assert (info.start, info.rate, info.count) == (-11, 48000, 2)

if feature(2):
    target = Target(C.sizeof(Target), 0, 0, 48000, 41, 1)
    renderer = P()
    assert call("renderer_create", [P, P], C.byref(target), C.byref(renderer)) == 0
    left, right = (F * 2)(7, 8), (F * 2)(9, 10)
    planes = (FP * 2)(left, right)
    buffer = Buffer(C.sizeof(Buffer), 2, 1, planes, None)
    result = Result(C.sizeof(Result))
    args = renderer, f, C.byref(buffer), C.byref(result)
    assert call("renderer_process", [P] * 4, *args) == -1
    assert (result.needed, result.committed, result.count) == (2, 0, 0)
    assert left[:] == [7, 8] and right[:] == [9, 10]
    buffer.capacity = 2
    assert call("renderer_process", [P] * 4, *args) == 0
    assert left[:] == [-0.5, 1.75] and right[:] == [0, 0]
    call("renderer_destroy", [P], renderer, result=None)
release(f)

if feature(0):
    d = P()
    cfg = DecoderConfig(C.sizeof(DecoderConfig), 0, 0, 1, 0, 0, 117)
    assert call("decoder_create", [P, P], C.byref(cfg), C.byref(d)) == 0
    fixture = Path(__file__).with_name("c_api_mono.ac3").read_bytes()
    storage = C.create_string_buffer(fixture)
    chunk = Input(C.sizeof(Input), 0, C.addressof(storage), len(fixture), 117)
    consumed, f = L(), P()
    assert call("decoder_push", [P, P, P], d, C.byref(chunk), C.byref(consumed)) == 0
    assert consumed.value == len(fixture)
    assert call("decoder_finish", [P], d) == 0
    assert call("decoder_receive", [P, P], d, C.byref(f)) == 4 and not f.value
    pending = Config(C.sizeof(Config))
    assert call("decoder_pending_config", [P, P], d, C.byref(pending)) == 0
    assert call("decoder_accept_config", [P, L, L], d, pending.id + 1, 117) == -2
    assert call("decoder_accept_config", [P, L, L], d, pending.id, 117) == 0
    assert call("decoder_receive", [P, P], d, C.byref(f)) == 0
    empty = P(1)
    assert call("decoder_receive", [P, P], d, C.byref(empty)) == 3 and not empty.value
    assert call("decoder_reset", [P, L], d, 118) == 0
    assert call("decoder_receive", [P, P], d, C.byref(empty)) == 1
    call("decoder_destroy", [P], d, result=None)
    view = Signal(C.sizeof(Signal))
    assert call("frame_signal", [P, U, P], f, 0, C.byref(view)) == 0 and view.count == 1536
    pcm = view.samples[:view.count]
    assert min(pcm) < 0 < max(pcm)
    release(f)


if feature(1) and feature(3):
    # Authored 48 kHz 5.0(side) tones at 440/800/600/900/240 Hz, one
    # 96 kbit/s E-AC-3 frame with cfg0 JOC and a top-rear L/R OAMD bed.
    # Both rows fold to their surrounds at 1/sqrt(2). For 5.1 the stream
    # signals -6 dB surround and height trim, with the right slot exempt.
    # room_v1 caps the combined left attenuation at -6 dB.
    payload = Path(__file__).with_name("c_api_room.ec3").read_bytes()
    owner = C.create_string_buffer(payload)
    cfg = DecoderConfig(C.sizeof(DecoderConfig), 0, 0, 2, 0, 0, 21)
    d, f = P(), P()
    assert call("decoder_create", [P, P], C.byref(cfg), C.byref(d)) == 0
    chunk = Input(C.sizeof(Input), 0, C.addressof(owner), len(payload), 21)
    consumed = L()
    assert call("decoder_push", [P, P, P], d, C.byref(chunk), C.byref(consumed)) == 0
    assert consumed.value == len(payload)
    assert call("decoder_receive", [P, P], d, C.byref(f)) == 4
    pending = Config(C.sizeof(Config))
    assert call("decoder_pending_config", [P, P], d, C.byref(pending)) == 0
    assert call("decoder_accept_config", [P, L, L], d, pending.id, 21) == 0
    assert call("decoder_receive", [P, P], d, C.byref(f)) == 0
    call("decoder_destroy", [P], d, result=None)
    info = FrameInfo(C.sizeof(FrameInfo))
    assert call("frame_info", [P, P], f, C.byref(info)) == 0
    rows = []
    for i in range(2):
        signal = Signal(C.sizeof(Signal))
        assert call("frame_signal", [P, U, P], f, i, C.byref(signal)) == 0
        rows.append(signal.samples[:info.count])

    legacy = TargetV10(C.sizeof(TargetV10), 0, 1, 48000, 21, 2)
    padding = TargetV10.cold_start.offset + C.sizeof(U)
    C.memset(C.addressof(legacy) + padding, 0xA7, C.sizeof(legacy) - padding)
    room = TargetV11(C.sizeof(TargetV11), 0, 1, 48000, 21, 2)
    room.native_known, room.native_id = 1, 2
    for target, profile, left_trim in ((legacy, 1, 1.0), (room, 2, 10 ** (-6 / 20))):
        renderer = P()
        assert call("renderer_create", [P, P], C.byref(target), C.byref(renderer)) == 0
        pcm = [(F * info.count)() for _ in range(6)]
        channels = (FP * 6)(*pcm)
        buffer = Buffer(C.sizeof(Buffer), 6, info.count, channels, None)
        # A short capacity inside the 1.38 playback group leaves the whole group untouched.
        for capacity, written in ((C.sizeof(ResultV10), C.sizeof(ResultV10)),
                                  (ResultV11.native_id.offset + 2, ResultV11.native_id.offset),
                                  (C.sizeof(ResultV11), C.sizeof(ResultV11)),
                                  (C.sizeof(ResultV138) - 1, C.sizeof(ResultV11)),
                                  (C.sizeof(ResultV138), C.sizeof(ResultV138))):
            result = ResultV138()
            C.memset(C.byref(result), 0xA7, C.sizeof(result))
            result.size = capacity
            assert call("renderer_process", [P] * 4, renderer, f, C.byref(buffer), C.byref(result)) == 0
            assert result.start == info.start and result.count == info.count
            assert result.written == written and result.required == C.sizeof(result)
            if result.written >= ResultV11.native_known.offset + C.sizeof(U):
                assert result.native_known == 1
            if result.written >= C.sizeof(ResultV11):
                assert result.native_id == profile
            if result.written == C.sizeof(result):
                assert result.playback.active == 0
            else:
                assert bytes(result)[result.written:] == bytes([0xA7]) * (C.sizeof(result) - result.written)
            for ch in range(4):
                assert not any(pcm[ch])
            for ch in range(2):
                trim = left_trim if ch == 0 else 1.0
                expected = [x * trim * 2 ** -0.5 if info.start + k >= 0 else 0.0
                            for k, x in enumerate(rows[ch])]
                assert max(expected) > 0.01 and min(expected) < -0.01
                assert max(abs(actual - ref) for actual, ref in zip(pcm[4 + ch], expected)) < 1e-7
            assert call("renderer_reset", [P, L], renderer, 21) == 0
        call("renderer_destroy", [P], renderer, result=None)
    release(f)
