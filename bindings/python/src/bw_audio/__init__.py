"""Python binding for the bw_audio spatial audio engine.

Two layers, and you can mix them freely:

* ``bw_audio._bwa`` is the raw layer. One function per C entry point, named by its C name minus
  the ``bwa_`` prefix, with the header's own argument names and units. Nothing is renamed or
  re-unitted. Read ``include/bw_audio.h`` or ``docs/api.md`` and you are reading this layer.
* ``bw_audio`` is this module: an ``Engine`` context manager and small handle objects over it.
  It adds ergonomics, one safety guard, and one convenience with semantics: it commits for you.
  See ``Engine.autocommit`` and ``Engine.frame``.

The threading contract is the engine's, not Python's: every call must come from ONE control
thread. ``Engine`` records the thread that created it and raises from any other, unless you pass
``thread_guard=False``. The raw layer has no guard, and no auto-commit either: it is the C
semantics and nothing else.

``bwa_set_output_capture`` is deliberately not bound. Its callback runs on the audio thread, where
an interpreter must never run. Use the manual sink and ``Engine.render_block()`` instead.
"""

from __future__ import annotations

import contextlib
import enum
import os
import sys
import threading
import time
from typing import TYPE_CHECKING, Optional, Tuple

if sys.platform == "win32":
    # Windows does not search a .pyd's own directory for its dependent DLLs, so the engine library
    # sitting beside the extension would not be found. This has to happen before the import below.
    _here = os.path.dirname(os.path.abspath(__file__))
    if hasattr(os, "add_dll_directory") and os.path.isdir(_here):
        try:
            _dll_dir = os.add_dll_directory(_here)
        except OSError:  # pragma: no cover - a read-only or unusual install
            _dll_dir = None

from . import _bwa  # noqa: E402

# ABI guard, at import, and deliberately the same one +bwa/setup.m runs for the MEX gateway:
# ``_bwa.VERSION`` is the BWA_VERSION the extension was COMPILED against and ``get_version()`` is
# what the engine library it just loaded REPORTS. A wheel built from one tree cannot disagree with
# itself, so this only ever fires when the two came from different builds - which is possible now
# that a package can be built against a prebuilt engine SDK (docs/build.md). One C call, at import.
_lib_version = _bwa.get_version()
if _lib_version != _bwa.VERSION:
    # Both sides of the message are decoded from the two numbers the CONDITION compared, not read
    # back out of VERSION_MAJOR/MINOR/PATCH. A message sourced from other attributes can print two
    # identical triples for a real mismatch, which reads as a broken check rather than a finding.
    _fmt = "{0}.{1}.{2}".format
    raise ImportError(
        "bw_audio ABI mismatch: the extension was compiled against "
        + _fmt((_bwa.VERSION >> 16) & 0xFF, (_bwa.VERSION >> 8) & 0xFF, _bwa.VERSION & 0xFF)
        + " but the engine library it loaded reports "
        + _fmt((_lib_version >> 16) & 0xFF, (_lib_version >> 8) & 0xFF, _lib_version & 0xFF)
        + ". They are from different builds. Rebuild both from one tree, or point the build at "
        "the matching engine SDK."
    )
del _lib_version

if TYPE_CHECKING:  # pragma: no cover
    import numpy as np

__all__ = [
    "BwaError",
    "Engine",
    "Sound",
    "Source",
    "PushSource",
    "Bed",
    "Listener",
    "ClockBridge",
    "Profile",
    "SinkType",
    "Result",
    "Panner",
    "SpreadMode",
    "BedRenderer",
    "BedDecoder",
    "Setup",
    "SourceKind",
    "TestKind",
    "Directivity",
    "MaterialType",
    "TrackerState",
    "LoadFlags",
    "SinkFlags",
    "CHANNEL_AUTO",
    "GROUPS",
    "EXTRA_LIS",
    "MAX_CHANNELS",
    "DEFAULT_GRID",
    "SINK_FLAG_EXCLUSIVE",
    "ROOM_AHEAD",
    "ROOM_UP",
    "ROOM_RIGHT",
    "list_devices",
    "host_time_ns",
    "abi_version",
    "header_abi_version",
    "check_abi",
    "panner_gains",
    "bed_gains",
    "bed_gains_layout",
    "bed_decode_matrix",
    "spcap_focus_default",
    "source_preset",
    "tuning_preset",
    "box_mesh",
    "_bwa",
]

# ---------------------------------------------------------------------------- re-exports

Profile = _bwa.profile
SinkType = _bwa.sink_type
Result = _bwa.result
Panner = _bwa.panner
SpreadMode = _bwa.spread_mode
BedRenderer = _bwa.bed_renderer
BedDecoder = _bwa.bed_decoder
Setup = _bwa.setup
SourceKind = _bwa.source_kind
TestKind = _bwa.test_kind
Directivity = _bwa.directivity
MaterialType = _bwa.material_type
TrackerState = _bwa.tracker_state
LoadFlags = _bwa.load_flags

class SinkFlags(enum.IntFlag):
    """``Engine(sink_flags=...)`` bits, for the PRIMARY device only.

    All four are opt-in and all four trade something a shared, resampling, comfortably buffered
    device gives you for free. None of them reaches the ``CAVE_BOTH`` monitor, which opens the
    platform default shared and unflagged. ``docs/api.md`` maps them onto PsychPortAudio's latency
    classes if you are porting a psychophysics rig.

    * ``EXCLUSIVE`` takes the endpoint away from every other application on the machine. Lowest
      latency and a fixed callback size, and on WASAPI the only way past 2 channels.
    * ``EXACT_RATE`` refuses a device that cannot run at the rate you asked for, rather than
      accepting the OS resampler. Use it when a measured rate is part of the experiment.
    * ``TIGHT_BUFFER`` asks for the smallest device buffer the backend can take. Expect underruns
      on a loaded machine: it is for a quiet rig, not a default.
    * ``DEEP_BUFFER`` asks for a deeper output buffer. Only the browser sink uses it, so it does
      nothing on a desktop backend. It is here so the flags mirror the ABI.

    CoreAudio (macOS) reads none of them. It shares the device, its buffer already is the engine
    block, and it has no resampler to refuse: the open sets the device's sample rate to the
    engine's, or fails naming both rates.
    """

    NONE = 0
    EXCLUSIVE = _bwa.SINK_FLAG_EXCLUSIVE
    EXACT_RATE = getattr(_bwa, "SINK_FLAG_EXACT_RATE", 0x2)
    TIGHT_BUFFER = getattr(_bwa, "SINK_FLAG_TIGHT_BUFFER", 0x4)
    DEEP_BUFFER = getattr(_bwa, "SINK_FLAG_DEEP_BUFFER", 0x8)


CHANNEL_AUTO = _bwa.CHANNEL_AUTO
GROUPS = _bwa.GROUPS
EXTRA_LIS = _bwa.EXTRA_LIS
MAX_CHANNELS = _bwa.MAX_CHANNELS   # array capacity (64); size a static buffer with it
DEFAULT_GRID = _bwa.DEFAULT_GRID   # the built-in grid's speaker count (26), used with no layout_path
SINK_FLAG_EXCLUSIVE = _bwa.SINK_FLAG_EXCLUSIVE
ROOM_AHEAD = _bwa.ROOM_AHEAD
ROOM_UP = _bwa.ROOM_UP
ROOM_RIGHT = _bwa.ROOM_RIGHT

source_preset = _bwa.source_preset
tuning_preset = _bwa.tuning_preset
spcap_focus_default = _bwa.spcap_focus_default
box_mesh = _bwa.box_mesh


def _np():
    import numpy

    return numpy


# ---------------------------------------------------------------------------- errors


class BwaError(RuntimeError):
    """A call the engine refused.

    ``result`` is the ``bwa_result`` code when the call reports one, and None when the call
    reports only through ``bwa_last_error``.
    """

    def __init__(self, message: str, result: Optional[int] = None):
        super().__init__(message)
        self.result = result


def _check(engine, result, what: str) -> None:
    if result == Result.OK:
        return
    reason = _bwa.last_error(engine) or "no reason reported"
    raise BwaError("{0} failed ({1!s}): {2}".format(what, result, reason), result)


# ---------------------------------------------------------------------------- version


def abi_version() -> Tuple[int, int, int]:
    """The ABI version the loaded engine library reports (``bwa_get_version``)."""
    v = _bwa.get_version()
    return ((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF)


def header_abi_version() -> Tuple[int, int, int]:
    """The ABI version the extension was compiled against."""
    return (_bwa.VERSION_MAJOR, _bwa.VERSION_MINOR, _bwa.VERSION_PATCH)


def check_abi() -> None:
    """Raise when the loaded library's major.minor differs from the extension's.

    Struct layouts and enum values are only guaranteed inside one major.minor, so a mismatch is a
    wrong library on the path rather than a warning to log.
    """
    lib, hdr = abi_version(), header_abi_version()
    if lib[:2] != hdr[:2]:
        raise BwaError(
            "bw_audio ABI mismatch: the extension was built against {0}.{1}.{2} and the library "
            "reports {3}.{4}.{5}".format(*(hdr + lib))
        )


# ---------------------------------------------------------------------------- device query


def list_devices(backend) -> list:
    """Every device a concrete backend can open, as ``(name, id)`` pairs in index order.

    Needs no engine, so call it before ``Engine(...)`` to fill a device picker. Either string is
    what ``Engine(device=...)`` accepts, matched exactly. AUTO, NULL, MANUAL and a backend this
    build does not carry all report an empty list. Index 0 is the platform default where the
    backend has one.
    """
    out = []
    for i in range(_bwa.get_device_count(backend)):
        out.append((_bwa.get_device_name(backend, i), _bwa.get_device_id(backend, i)))
    return out


# ---------------------------------------------------------------------------- host clock


def host_time_ns() -> int:
    """The engine's host clock right now, in nanoseconds (``bwa_host_time_ns``).

    The same clock and the same epoch ``Engine.clock``'s ``host_time_ns`` is stamped with: QPC on
    Windows, ``mach_absolute_time`` on macOS, ``CLOCK_MONOTONIC`` on Linux. Monotonic, and only
    differences mean anything. Needs no engine, so you can measure your clock against it before
    ``Engine(...)``. ``Engine.bridge()`` wraps it into the offset measurement you actually want.
    """
    return _bwa.host_time_ns()


# ---------------------------------------------------------------------------- pure solves


def panner_gains(panner, positions, listener, sources, focus: float = 0.0, density: float = 0.0):
    """The per-speaker gains a panner produces, as an ``(nsrc, nspeakers)`` array.

    Pure and reentrant: no engine, no engine state, safe from any thread and alongside a running
    engine. ``focus`` and ``density`` are SPCAP's knobs and are inert under DBAP and VBAP; pass 0
    for the values this array's geometry implies.
    """
    np = _np()
    pos = np.ascontiguousarray(positions, dtype=np.float32).reshape(-1, 3)
    src = np.ascontiguousarray(sources, dtype=np.float32).reshape(-1, 3)
    lis = tuple(float(v) for v in listener)
    return _bwa.panner_gains_batch(panner, pos, lis, src, float(focus), float(density))


def bed_gains(decoder, max_re: bool, positions, directions):
    """The per-speaker gains the diffuse-bed decode produces, as an ``(ndir, nspeakers)`` array.

    Pure and reentrant, like ``panner_gains``. Gains may be negative: those are SH sidelobes.
    """
    np = _np()
    pos = np.ascontiguousarray(positions, dtype=np.float32).reshape(-1, 3)
    dirs = np.ascontiguousarray(directions, dtype=np.float32).reshape(-1, 3)
    return _bwa.bed_gains_batch(decoder, bool(max_re), pos, dirs)


def bed_gains_layout(layout_path, decoder, directions, channels=None, max_re: bool = False, band: int = 0):
    """The per-speaker gains a LAYOUT FILE's bed decode produces, as an ``(ndir, nspeakers)`` array.

    Unlike ``bed_gains`` it reads the file, so it sees the imported ``bed_decode``
    (``BedDecoder.LAYOUT``), the file's listening point and its speaker count. ``channels`` names the bed:
    None for a 3rd-order full bed, "full1"/"full2"/"full3" for a full bed of that order, or a
    mixed-order set ("3H1V", ...); ``band`` 1 reads the LF matrix of a
    two-band imported decoder. ``max_re`` never touches an imported matrix. Raises RuntimeError
    with the reason on a bad file or argument.
    """
    np = _np()
    dirs = np.ascontiguousarray(directions, dtype=np.float32).reshape(-1, 3)
    return _bwa.bed_gains_layout(str(layout_path), decoder, dirs, channels, bool(max_re), int(band))


def bed_decode_matrix(layout_path, decoder, channels=None, max_re: bool = False, band: int = 0):
    """The SH-to-speaker matrix ``bed_gains_layout`` evaluates, as an ``(nspeakers, 16)`` array.

    Columns are ACN channels with SN3D scaling, in the AmbiX frame (x = room ahead, y = room left,
    z = room up). Columns outside ``channels`` are 0 and the max-rE taper is folded in, so
    ``M @ Y_sn3d(dir)`` equals ``bed_gains_layout`` for that direction. Use it to compare against a
    decoder designed elsewhere. Same arguments and errors as ``bed_gains_layout``, minus the directions.
    """
    return _bwa.bed_decode_matrix(str(layout_path), decoder, channels, bool(max_re), int(band))


# ---------------------------------------------------------------------------- handles


class _Handle:
    """Common base: a handle value plus the engine that owns it."""

    __slots__ = ("_e", "_h")

    def __init__(self, engine: "Engine", handle: int):
        self._e = engine
        self._h = handle

    @property
    def handle(self) -> int:
        """The raw ``bwa_*`` handle, for calls you make through ``bw_audio._bwa`` yourself."""
        return self._h

    def __int__(self) -> int:
        return self._h

    def __repr__(self) -> str:
        return "<{0} handle=0x{1:08x}>".format(type(self).__name__, self._h)


class Sound(_Handle):
    """A loaded asset.

    ``unload()`` matches ``Engine.load_sound``; ``release()`` matches ``Engine.acquire``. Mixing
    them is refused by the engine, deliberately: freeing an acquired asset would pull it out from
    under the other holders.
    """

    __slots__ = ("_shared",)

    def __init__(self, engine: "Engine", handle: int, shared: bool = False):
        super().__init__(engine, handle)
        self._shared = shared

    @property
    def frames(self) -> int:
        """Length in engine-rate frames. 0 for an invalid handle or a stream of unknown length."""
        self._e._check_thread()
        return _bwa.sound_get_frames(self._e._raw, self._h)

    @property
    def seconds(self) -> float:
        """Length in seconds, derived from the engine's resolved sample rate."""
        return self.frames / float(self._e.sample_rate)

    @property
    def channels(self) -> int:
        """1 for a mono point-source asset, 4/9/16 for an ambisonic bed, 0 for an invalid handle."""
        self._e._check_thread()
        return _bwa.sound_get_channels(self._e._raw, self._h)

    @property
    def ready(self) -> bool:
        """Has an async acquire landed? True for anything acquired synchronously."""
        self._e._check_thread()
        return _bwa.sound_is_ready(self._e._raw, self._h)

    def unload(self) -> None:
        """Unload an asset you LOADED. Safe while it plays (the retire handshake is internal)."""
        self._e._check_thread()
        _bwa.unload_sound(self._e._raw, self._h)

    def release(self) -> None:
        """Drop one reference to an asset you ACQUIRED."""
        self._e._check_thread()
        _bwa.sound_release(self._e._raw, self._h)


class Source(_Handle):
    """One point source. It drives at most one voice: play on a playing source restarts it."""

    # ---- transport
    def play(self, sound, loop: bool = False) -> None:
        """Start this sound. Flushes a pending position first, so "move it, play it" renders there."""
        self._e._check_thread()
        self._e._flush()
        _bwa.source_play(self._e._raw, self._h, int(sound), loop)

    def play_at(self, sound, start_frame: int, loop: bool = False) -> None:
        """Begin output exactly when the dsp clock reaches ``start_frame``.

        Get "now" from ``Engine.dsp_time_frames`` and add a delay. A start already in the past
        plays immediately; 0 means play now. Flushes a pending position first, like ``play``.
        """
        self._e._check_thread()
        self._e._flush()
        _bwa.source_play_at(self._e._raw, self._h, int(sound), loop, int(start_frame))

    def play_loop(self, sound, loop_beg: int = 0, loop_end: int = 0) -> None:
        """Play from the start but wrap from ``loop_end`` back to ``loop_beg`` (intro then body).

        Frames are engine-rate. ``loop_end`` 0 means the clip end. Flushes a pending position first.
        """
        self._e._check_thread()
        self._e._flush()
        _bwa.source_play_loop(self._e._raw, self._h, int(sound), int(loop_beg), int(loop_end))

    def queue(self, sound, loop: bool = False) -> None:
        """Chain a sound to start the instant the current one ends. Queue AFTER the play.

        Flushes a pending position first, like the play calls: it schedules audio.
        """
        self._e._check_thread()
        self._e._flush()
        _bwa.source_queue(self._e._raw, self._h, int(sound), loop)

    def clear_queue(self) -> None:
        self._e._check_thread()
        _bwa.source_clear_queue(self._e._raw, self._h)

    def stop(self) -> None:
        """Click-free stop: the voice fades to silence over one block, then ends."""
        self._e._check_thread()
        _bwa.source_stop(self._e._raw, self._h)

    def stop_at(self, stop_frame: int) -> None:
        self._e._check_thread()
        _bwa.source_stop_at(self._e._raw, self._h, int(stop_frame))

    def seek_frames(self, frame: int) -> None:
        """Jump the CONTENT position, in engine-rate frames. In-memory and bed sounds only."""
        self._e._check_thread()
        _bwa.source_seek(self._e._raw, self._h, int(frame))

    def seek_seconds(self, seconds: float) -> None:
        self.seek_frames(int(round(seconds * self._e.sample_rate)))

    def set_region_frames(self, start_frame: int, end_frame: int = 0) -> None:
        """Bound the voice's content to ``[start_frame, end_frame)``. 0 end means the asset end."""
        self._e._check_thread()
        _bwa.source_set_region(self._e._raw, self._h, int(start_frame), int(end_frame))

    def set_region_seconds(self, start_s: float, end_s: float = 0.0) -> None:
        sr = self._e.sample_rate
        self.set_region_frames(int(round(start_s * sr)), int(round(end_s * sr)))

    def fade_to(self, gain: float, seconds: float) -> None:
        self._e._check_thread()
        _bwa.source_fade_to(self._e._raw, self._h, float(gain), float(seconds))

    def fade_out(self, seconds: float) -> None:
        """Fade to silence and then stop: the click-free stop plus cleanup, in one call."""
        self._e._check_thread()
        _bwa.source_fade_out(self._e._raw, self._h, float(seconds))

    def destroy(self) -> None:
        self._e._check_thread()
        _bwa.source_destroy(self._e._raw, self._h)

    # ---- per-frame state
    def set_pos(self, x: float, y: float, z: float) -> None:
        """Room space, meters. Commit-gated: it lands at the next commit.

        Auto-committed (see ``Engine.autocommit``); inside ``Engine.frame()`` it lands at block
        exit.
        """
        self._e._check_thread()
        _bwa.source_set_pos(self._e._raw, self._h, float(x), float(y), float(z))
        self._e._touch()

    def set_orientation(self, qx: float, qy: float, qz: float, qw: float) -> None:
        self._e._check_thread()
        _bwa.source_set_orientation(self._e._raw, self._h, float(qx), float(qy), float(qz), float(qw))

    def set_gain(self, linear: float) -> None:
        self._e._check_thread()
        _bwa.source_set_gain(self._e._raw, self._h, float(linear))

    def set_pitch(self, rate: float) -> None:
        """Playback rate; 1 is native, clamped to [0.25, 4]. In-memory sounds only."""
        self._e._check_thread()
        _bwa.source_set_pitch(self._e._raw, self._h, float(rate))

    def set_paused(self, paused: bool) -> None:
        self._e._check_thread()
        _bwa.source_set_paused(self._e._raw, self._h, bool(paused))

    def set_priority(self, priority: int) -> None:
        """Voice-steal priority, 0 expendable to 255 protected. Default 128."""
        self._e._check_thread()
        _bwa.source_set_priority(self._e._raw, self._h, int(priority))

    def set_group(self, group: int) -> None:
        self._e._check_thread()
        _bwa.source_set_group(self._e._raw, self._h, int(group))

    def set_spread(self, amount: float) -> None:
        """Angular width, 0 a point to 1 wide."""
        self._e._check_thread()
        _bwa.source_set_spread(self._e._raw, self._h, float(amount))

    def set_extent(self, width: float, height: float) -> None:
        self._e._check_thread()
        _bwa.source_set_extent(self._e._raw, self._h, float(width), float(height))

    def set_size(self, radius_m: float) -> None:
        """Physical radius in meters: the rendered width follows the angle it subtends."""
        self._e._check_thread()
        _bwa.source_set_size(self._e._raw, self._h, float(radius_m))

    def set_channel(self, channel: int) -> None:
        """Route this source out of ONE output channel, dry. ``CHANNEL_AUTO`` restores panning."""
        self._e._check_thread()
        _bwa.source_set_channel(self._e._raw, self._h, int(channel))

    def set_onset_ramp(self, on: bool) -> None:
        """Turn the 5 ms onset envelope on (the default) or off for verbatim playback.

        On, every play fades in over a fixed 5 ms raised cosine from its start sample, the same at
        any block size or start offset. Off, a play outputs the asset's samples exactly from the
        start sample, so an asset that does not begin at zero clicks. Onset only; stop, pause,
        seek and fades still ramp. Sticky across plays. The first block uses the position
        committed before the play. With ``autocommit`` on, ``play`` and ``play_at`` commit a
        pending position first; with it off, commit before the play yourself. Or route the
        source dry with ``set_channel``, which ignores position."""
        self._e._check_thread()
        _bwa.source_set_onset_ramp(self._e._raw, self._h, bool(on))

    @property
    def glide(self) -> bool:
        """Place the source along its commits, not on them. Off by default.

        Off, a committed position is where the source is: it lands on the next block and the
        source stands still until the next commit. On, the engine places the source every block
        on the path through its commits, one playout delay behind the newest (24 ms at 60 Hz on
        256-frame blocks). Turn it on for a source you move on every frame. A commit that moves
        it faster than 100 m/s still lands at once. To jump on purpose, set it off and on again
        in the frame of the move.
        """
        d = self.get_desc()
        return bool(d.glide) if d is not None else False

    @glide.setter
    def glide(self, on: bool) -> None:
        self._e._check_thread()
        _bwa.source_set_glide(self._e._raw, self._h, bool(on))

    def apply(self, desc) -> bool:
        """Push every field of a ``source_desc`` at once. Start from ``source_preset(kind)``."""
        self._e._check_thread()
        return _bwa.source_apply(self._e._raw, self._h, desc)

    def get_desc(self):
        """What this source is CONFIGURED at, or None for a stale handle."""
        self._e._check_thread()
        return _bwa.source_get_desc(self._e._raw, self._h)

    # ---- readbacks
    @property
    def is_playing(self) -> bool:
        """Best-effort poll. Prefer ``Engine.poll_ended()`` for completion."""
        self._e._check_thread()
        return _bwa.source_is_playing(self._e._raw, self._h)

    @property
    def playhead_frames(self) -> int:
        """The CONTENT playhead as of the last rendered block, in engine-rate frames."""
        self._e._check_thread()
        return _bwa.source_get_playhead_frames(self._e._raw, self._h)

    @property
    def playhead_seconds(self) -> float:
        return self.playhead_frames / float(self._e.sample_rate)

    @property
    def occlusion(self) -> float:
        """The sim's live occlusion factor, 1 clear to 0 blocked. A stale handle reads 1."""
        self._e._check_thread()
        return _bwa.source_get_occlusion(self._e._raw, self._h)

    @property
    def directivity(self) -> float:
        """The live directivity gain, 1 on-axis or omni to 0 in a full null."""
        self._e._check_thread()
        return _bwa.source_get_directivity(self._e._raw, self._h)


class PushSource(Source):
    """A source whose voice plays mono float PCM you push, at the engine rate.

    A normal source otherwise: position, gain, spread, groups and fades all apply, while the
    engine rejects play, seek and pitch. Underrun renders silence without losing your place.
    """

    def push(self, frames) -> int:
        """Push mono float32 samples. Returns the count accepted; fewer means the ring is full.

        Not a flush point, unlike the play calls. A push is the per-frame FEED of a voice, and a
        frame loop that pushes every source would commit on the first push and render the rest of
        the frame's positions late. Inside ``Engine.frame()`` a position set beside a push lands at
        block exit, which is still before the next ``Engine.render_block()``.
        """
        self._e._check_thread()
        np = _np()
        buf = np.ascontiguousarray(frames, dtype=np.float32).reshape(-1)
        return _bwa.source_push(self._e._raw, self._h, buf)

    @property
    def space(self) -> int:
        """Frames the ring can take right now. Pace your pushes with it."""
        self._e._check_thread()
        return _bwa.source_push_space(self._e._raw, self._h)

    def push_end(self) -> None:
        """End the voice once the ring drains. One-way: the source is not restartable."""
        self._e._check_thread()
        _bwa.source_push_end(self._e._raw, self._h)


class Bed(_Handle):
    """An ambisonic bed: a world-locked soundfield decoded straight to the speakers.

    It carries no position, and occlusion and directivity do not apply to it.
    """

    def play(self, sound, loop: bool = False) -> None:
        """Start this soundfield. Flushes a pending listener pose first, like ``Source.play``."""
        self._e._check_thread()
        self._e._flush()
        _bwa.bed_play(self._e._raw, self._h, int(sound), loop)

    def play_at(self, sound, start_frame: int, loop: bool = False) -> None:
        self._e._check_thread()
        self._e._flush()
        _bwa.bed_play_at(self._e._raw, self._h, int(sound), loop, int(start_frame))

    def play_loop(self, sound, loop_beg: int = 0, loop_end: int = 0) -> None:
        self._e._check_thread()
        self._e._flush()
        _bwa.bed_play_loop(self._e._raw, self._h, int(sound), int(loop_beg), int(loop_end))

    def stop(self) -> None:
        self._e._check_thread()
        _bwa.bed_stop(self._e._raw, self._h)

    def stop_at(self, stop_frame: int) -> None:
        self._e._check_thread()
        _bwa.bed_stop_at(self._e._raw, self._h, int(stop_frame))

    def fade_to(self, gain: float, seconds: float) -> None:
        self._e._check_thread()
        _bwa.bed_fade_to(self._e._raw, self._h, float(gain), float(seconds))

    def fade_out(self, seconds: float) -> None:
        self._e._check_thread()
        _bwa.bed_fade_out(self._e._raw, self._h, float(seconds))

    def set_gain(self, linear: float) -> None:
        self._e._check_thread()
        _bwa.bed_set_gain(self._e._raw, self._h, float(linear))

    def set_orientation(self, yaw_rad: float, pitch_rad: float = 0.0, roll_rad: float = 0.0) -> None:
        """Turn the whole soundfield. Applied roll, then pitch, then yaw.

        Not commit-gated: it lands on the next audio block by itself, so it needs no commit and
        gets no auto-commit. Only position and pose are gated.
        """
        self._e._check_thread()
        _bwa.bed_set_orientation(self._e._raw, self._h, float(yaw_rad), float(pitch_rad), float(roll_rad))

    def set_paused(self, paused: bool) -> None:
        self._e._check_thread()
        _bwa.bed_set_paused(self._e._raw, self._h, bool(paused))

    def set_onset_ramp(self, on: bool) -> None:
        """Turn the 5 ms onset envelope on (the default) or off for verbatim playback.

        ``Source.set_onset_ramp``'s rules: on, every play fades the whole field in over a fixed
        5 ms raised cosine; off, the bed's channels play exactly from the start sample. Sticky
        across plays."""
        self._e._check_thread()
        _bwa.bed_set_onset_ramp(self._e._raw, self._h, bool(on))

    def seek_frames(self, frame: int) -> None:
        self._e._check_thread()
        _bwa.bed_seek(self._e._raw, self._h, int(frame))

    def seek_seconds(self, seconds: float) -> None:
        self.seek_frames(int(round(seconds * self._e.sample_rate)))

    def set_region_frames(self, start_frame: int, end_frame: int = 0) -> None:
        self._e._check_thread()
        _bwa.bed_set_region(self._e._raw, self._h, int(start_frame), int(end_frame))

    def set_region_seconds(self, start_s: float, end_s: float = 0.0) -> None:
        sr = self._e.sample_rate
        self.set_region_frames(int(round(start_s * sr)), int(round(end_s * sr)))

    def set_priority(self, priority: int) -> None:
        self._e._check_thread()
        _bwa.bed_set_priority(self._e._raw, self._h, int(priority))

    def set_group(self, group: int) -> None:
        self._e._check_thread()
        _bwa.bed_set_group(self._e._raw, self._h, int(group))

    def destroy(self) -> None:
        self._e._check_thread()
        _bwa.bed_destroy(self._e._raw, self._h)

    @property
    def is_playing(self) -> bool:
        self._e._check_thread()
        return _bwa.bed_is_playing(self._e._raw, self._h)

    @property
    def playhead_frames(self) -> int:
        self._e._check_thread()
        return _bwa.bed_get_playhead_frames(self._e._raw, self._h)


class Listener:
    """The listener pose. Skip it entirely when a tracker is connected: the tracker overrides it."""

    __slots__ = ("_e",)

    def __init__(self, engine: "Engine"):
        self._e = engine

    def set_pose(
        self,
        px: float,
        py: float,
        pz: float,
        qx: float = 0.0,
        qy: float = 0.0,
        qz: float = 0.0,
        qw: float = 1.0,
    ) -> None:
        """Room space, meters, plus a head-orientation quaternion. Commit-gated.

        The array render ignores orientation (real speakers, real ears); only the headphone
        renders read it. Identity faces ``ROOM_AHEAD``.

        Auto-committed (see ``Engine.autocommit``); inside ``Engine.frame()`` it lands at block
        exit.
        """
        self._e._check_thread()
        _bwa.set_listener_pose(
            self._e._raw, float(px), float(py), float(pz), float(qx), float(qy), float(qz), float(qw)
        )
        self._e._touch()

    def get_pose(self):
        """The pose the engine is rendering with, as ``((x, y, z), (qx, qy, qz, qw))``."""
        self._e._check_thread()
        return _bwa.get_listener_pose(self._e._raw)

    def set_extra(self, xyz=None) -> None:
        """The OTHER occupants' positions, for compromise panning. None restores one listener.

        Commit-gated like the pose. Auto-committed (see ``Engine.autocommit``); inside
        ``Engine.frame()`` it lands at block exit.
        """
        self._e._check_thread()
        if xyz is None:
            _bwa.set_extra_listeners(self._e._raw, None)
        else:
            np = _np()
            arr = np.ascontiguousarray(xyz, dtype=np.float32).reshape(-1, 3)
            _bwa.set_extra_listeners(self._e._raw, arr)
        self._e._touch()

    def set_pose_prediction(self, lead_s: float) -> None:
        """Extrapolate the TRACKED position by ``lead_s`` seconds. 0 is off. Needs a tracker."""
        self._e._check_thread()
        _bwa.set_pose_prediction(self._e._raw, float(lead_s))


# ---------------------------------------------------------------------------- clock bridge


class ClockBridge:
    """Maps YOUR clock to the engine's dsp-sample clock, both directions.

    Build one with ``Engine.bridge()``. It measures the constant epoch offset between the engine's
    host clock and your clock by sandwiching ``host_time_ns()`` between two reads of yours::

        a = clock(); h = host_time_ns(); b = clock()
        offset_ns = h - (a + b) / 2 * 1e9

    The error is bounded by ``(b - a) / 2``, reported as ``error_ns``, and there is no convergence
    period: one sandwich is a measurement, not an estimate. Call ``refresh()`` whenever you want a
    fresh anchor, which for a long session means occasionally, because two crystals drift apart.
    ``drift_ppm`` says how fast the device clock runs against the host clock.

    Which clock is yours matters only for how fast the offset goes stale. ``time.perf_counter`` IS
    the engine's clock on every platform (QPC on Windows, mach_absolute_time on macOS,
    CLOCK_MONOTONIC on Linux), so its offset is stable to the measurement bound. ``time.monotonic``
    is NOT the same clock on Windows: it is GetTickCount64, about 15.6 ms of granularity, so the
    sandwich measures that granularity rather than anything useful. Psychtoolbox ``GetSecs`` matches
    on Windows and macOS but is CLOCK_REALTIME on Linux, which NTP steps. Any clock still works.
    The bridge does not police yours.
    """

    __slots__ = ("_e", "_clock", "_offset_ns", "_error_ns")

    def __init__(self, engine: "Engine", clock=None, rounds: int = 5):
        self._e = engine
        self._clock = clock if clock is not None else time.perf_counter
        self._offset_ns = 0.0
        self._error_ns = 0.0
        self.refresh(rounds)

    def refresh(self, rounds: int = 5) -> float:
        """Re-measure the offset. Returns the error bound in nanoseconds (also ``error_ns``).

        Takes ``rounds`` sandwiches and keeps the tightest, because a Python round trip is
        occasionally preempted and the best of a few costs microseconds.
        """
        best_err = None
        best_off = 0.0
        for _ in range(max(1, int(rounds))):
            a = self._clock()
            h = _bwa.host_time_ns()
            b = self._clock()
            err = (b - a) * 0.5e9
            if best_err is None or err < best_err:
                best_err = err
                best_off = float(h) - (a + b) * 0.5e9
        self._offset_ns = best_off
        self._error_ns = float(best_err)
        return self._error_ns

    @property
    def offset_ns(self) -> float:
        """Engine host nanoseconds minus your clock in nanoseconds, as of the last measurement."""
        return self._offset_ns

    @property
    def error_ns(self) -> float:
        """Half the round-trip span of the tightest sandwich: the bound on ``offset_ns``."""
        return self._error_ns

    @property
    def drift_ppm(self):
        """Device clock against host clock in parts per million, or None until the fit has stamps."""
        m = self._e.clock_model
        return None if m is None else m.ppm

    def _rate_hz(self) -> float:
        """The fitted device rate where the model has one, else the nominal rate.

        The fit is what keeps a MINUTES-long extrapolation true; over one frame the nominal rate is
        indistinguishable.
        """
        m = self._e.clock_model
        if m is not None and m.rate_hz > 0.0:
            return float(m.rate_hz)
        return float(self._e.sample_rate)

    def host_ns(self, t_seconds: float) -> float:
        """A reading of your clock, as engine host nanoseconds."""
        return float(t_seconds) * 1e9 + self._offset_ns

    def dsp_at(self, t_seconds: float) -> int:
        """The dsp sample that corresponds to a reading of YOUR clock. Never negative.

        Uses the driver-stamped pair, which is exact. Before the first stamped block it falls back
        to pairing ``Engine.dsp_time_frames`` with a fresh clock read, which is block-granular
        (about 5 ms at 256 frames and 48 kHz).
        """
        rate = self._rate_hz()
        pair = self._e.clock
        if pair is None:
            d = self._e.dsp_time_frames + (float(t_seconds) - self._clock()) * rate
        else:
            cs, ct = pair
            d = cs + (self.host_ns(t_seconds) - float(ct)) * rate * 1e-9
        return int(d) if d > 0.0 else 0

    def time_at(self, dsp_sample: int) -> float:
        """The inverse: a dsp sample, as a reading of YOUR clock in seconds."""
        rate = self._rate_hz()
        pair = self._e.clock
        if pair is None:
            return self._clock() + (float(dsp_sample) - self._e.dsp_time_frames) / rate
        cs, ct = pair
        host = float(ct) + (float(dsp_sample) - float(cs)) * 1e9 / rate
        return (host - self._offset_ns) * 1e-9

    def play_at(self, source, sound, t_seconds: float, loop: bool = False) -> int:
        """Play ``sound`` on ``source`` so it reaches the DAC at ``t_seconds`` on your clock.

        The argument order is ``Source.play_at``'s with the source in front, so the sound comes
        before the time in both, and the MATLAB bridge spells it the same way.

        Subtracts the device's render-to-DAC latency and schedules with ``Source.play_at``. Returns
        the dsp sample it scheduled. That latency is the ENGINE's output chain only: your display
        delay and any headphone or amplifier delay past the DAC are yours to measure and to fold
        into ``t_seconds``.
        """
        heard = self.dsp_at(t_seconds)
        latency = self._e.output_latency_frames
        start = heard - latency if heard > latency else 0
        source.play_at(sound, start, loop)
        return start

    def __repr__(self) -> str:
        return "<ClockBridge offset_ns={0:.0f} error_ns={1:.0f}>".format(self._offset_ns, self._error_ns)


# ---------------------------------------------------------------------------- engine


class Engine:
    """The engine. Use it as a context manager: enter starts it, exit stops and destroys it.

    ::

        with bw_audio.Engine(profile=Profile.CAVE, sink=SinkType.MANUAL) as e:
            snd = e.load_sound("click.wav")
            src = e.create_source()
            src.set_pos(1.0, 1.5, 0.0)      # committed for you
            src.play(snd)
            block = e.render_block()

    Position and pose are commit-gated in the ABI, and this layer commits them for you. Read
    ``autocommit`` and ``frame`` for the three modes and for when you want the frame block instead.

    Every field of ``bwa_desc`` is a keyword argument with the ABI's own zero default. Pass
    ``desc=`` a raw ``_bwa.desc`` instead to set them as a struct.
    """

    def __init__(
        self,
        profile=Profile.CAVE,
        layout_path: Optional[str] = None,
        hrtf_path: Optional[str] = None,
        sample_rate: int = 0,
        block_size: int = 0,
        sink=SinkType.AUTO,
        device: Optional[str] = None,
        embree: bool = False,
        enable_pathing: bool = False,
        bed_decoder=BedDecoder.DEFAULT,
        sink_flags: int = 0,
        desc=None,
        thread_guard: bool = True,
        autocommit: bool = True,
    ):
        if desc is None:
            desc = _bwa.desc()
            desc.profile = profile
            desc.layout_path = layout_path
            desc.hrtf_path = hrtf_path
            desc.sample_rate = int(sample_rate)
            desc.block_size = int(block_size)
            desc.sink = sink
            desc.device = device
            desc.embree = bool(embree)
            desc.enable_pathing = bool(enable_pathing)
            desc.bed_decoder = bed_decoder
            desc.sink_flags = int(sink_flags)

        self._owner_thread = threading.get_ident() if thread_guard else None
        self._started = False
        self._autocommit = bool(autocommit)
        self._frame_depth = 0
        self._frame_time = None     # the outermost frame block's time, if it gave one
        self._dirty = False
        raw = _bwa.create(desc)
        if raw is None:
            raise BwaError("bwa_create failed: {0}".format(_bwa.last_error(None) or "no reason reported"))
        self._raw = raw
        self.listener = Listener(self)

    # ---- the one control thread
    def _check_thread(self) -> None:
        if self._owner_thread is not None and threading.get_ident() != self._owner_thread:
            raise BwaError(
                "bw_audio: all bwa_* calls must come from ONE control thread. This engine was "
                "created on thread {0} and this is thread {1}. The command ring is "
                "single-producer, so a second producer breaks it. Pass thread_guard=False to "
                "opt out once you funnel your own calls through one thread.".format(
                    self._owner_thread, threading.get_ident()
                )
            )

    # ---- the commit model
    @property
    def autocommit(self) -> bool:
        """Commit a commit-gated write for you. True by default.

        The ABI gates position and pose behind ``bwa_commit``, and a client that forgets it plays
        sounds that never move. Python has no frame loop to hang one commit on, so this layer
        commits after every such write instead, unless you are inside ``frame()``.

        Set it False to get the C semantics back: nothing commits but ``commit()``, including a
        ``frame()`` block's exit. Do that when you drive your own frame loop and want one commit
        per iteration with no chance of a second.
        """
        return self._autocommit

    @autocommit.setter
    def autocommit(self, on: bool) -> None:
        self._autocommit = bool(on)

    @property
    def pending(self) -> bool:
        """Is a commit-gated write waiting for a commit? For a test or an assertion, not a loop."""
        return self._dirty

    def _touch(self) -> None:
        """A commit-gated field was written. Land it now, or at the frame block's exit."""
        self._dirty = True
        if self._autocommit and self._frame_depth == 0:
            self.commit()

    def _flush(self) -> None:
        """Land a pending write before something that starts or schedules audio.

        This runs INSIDE a frame block too, because "set the position, play it" must never render
        the first block at the old position. A block with no pending write commits nothing.
        """
        if self._dirty and self._autocommit:
            self.commit()               # inside a timed frame block this carries the block's time

    @contextlib.contextmanager
    def frame(self, time: Optional[float] = None):
        """Group this frame's writes into ONE commit, taken at the block's exit.

        This is the coherence path. Inside the block a position or pose write only marks state
        pending, so no block renders half of your update: two sources that move together are
        rendered as having moved together.

        ::

            while running:
                with engine.frame():
                    for src, p in scene:
                        src.set_pos(*p)
                    engine.listener.set_pose(*head)

        One block per iteration of a game-style loop, or around any multi-source update whose
        intermediate state must not be rendered. Nesting is allowed and commits once, at the
        outermost exit.

        An exception leaving the block STILL commits. A half-pending scene outlives the exception
        and would render at mixed positions from then on, which is a worse failure than the
        exception itself and much harder to read. The exception propagates unchanged.

        A play call inside the block flushes first (see ``Source.play``), and an explicit
        ``commit()`` inside it lands at once and leaves nothing for the exit.

        ``time`` is the time of the frame these writes belong to, for the Doppler target: see
        ``commit``. Every commit made inside the block carries it (the exit's, a play's flush, a
        bare ``commit()``). With nested blocks the outermost one's time is used. Nothing is stamped
        for you: pass your own frame time, which in PsychoPy is the flip time the frame is drawn
        for.
        """
        self._check_thread()
        if self._frame_depth == 0:
            self._frame_time = None if time is None else float(time)
        self._frame_depth += 1
        try:
            yield self
        finally:
            self._frame_depth -= 1
            if self._frame_depth == 0:
                try:
                    if self._dirty and self._autocommit:
                        self.commit()
                finally:
                    self._frame_time = None

    # ---- lifecycle
    def start(self) -> None:
        """Open the device(s) and start the audio thread. Blocks; releases the GIL."""
        self._check_thread()
        _check(self._raw, _bwa.start(self._raw), "bwa_start")
        self._started = True

    def stop(self) -> None:
        """Stop the audio thread and close the device(s)."""
        self._check_thread()
        if self._started:
            _check(self._raw, _bwa.stop(self._raw), "bwa_stop")
            self._started = False

    def destroy(self) -> None:
        """Destroy the engine. Idempotent; every later call raises."""
        self._check_thread()
        self._started = False
        _bwa.destroy(self._raw)

    def close(self) -> None:
        """``stop()`` then ``destroy()``."""
        try:
            self.stop()
        finally:
            self.destroy()

    def __enter__(self) -> "Engine":
        self.start()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    # ---- resolved config and status
    @property
    def raw(self):
        """The ``_bwa.engine`` handle, for raw-layer calls you make yourself."""
        return self._raw

    @property
    def sample_rate(self) -> int:
        """The RESOLVED rate in Hz. Derive seconds from this, not from what you asked for."""
        return _bwa.get_sample_rate(self._raw)

    @property
    def block_size(self) -> int:
        """The render quantum in frames. The device may buffer differently."""
        return _bwa.get_block_size(self._raw)

    @property
    def channel_count(self) -> int:
        """The layout's ACTIVE speaker count, 4 to MAX_CHANNELS. Size your meter arrays with it."""
        return _bwa.get_channel_count(self._raw)

    @property
    def backend(self) -> str:
        """``'<backend>:<device>'`` for logs and HUDs. Never parse it; use ``sink_type``."""
        return _bwa.get_audio_backend(self._raw)

    @property
    def sink_type(self):
        """The backend actually running. Only a SUCCESSFUL start resolves it."""
        return _bwa.get_sink_type(self._raw)

    @property
    def last_error(self) -> Optional[str]:
        """The most recent failure or degradation, or None when clean."""
        return _bwa.last_error(self._raw)

    @property
    def layout_error(self) -> Optional[str]:
        """Why ``start()`` will refuse with ``Result.ERR_LAYOUT``, or None when it will not.

        Set at construction and never changed: a layout file that did not load, or
        ``BedDecoder.LAYOUT`` on a file with no ``bed_decode`` block. Unlike ``last_error``, no later
        call overwrites it.
        """
        return _bwa.get_layout_error(self._raw)

    @property
    def health(self):
        """The health struct (``bwa_health`` plus ``measured``).

        ``measured`` False is not a clean bill of health: the device counters cannot mean anything
        on this configuration (the manual sink, or before start), so a zero ``xruns`` there means
        "never measured". The render-side fields (``room_eq_bypassed``, ``room_eq_bypasses``,
        ``eq_room_measured``) are filled either way.
        """
        return _bwa.get_health(self._raw)

    @property
    def xruns(self) -> int:
        return _bwa.get_xruns(self._raw)

    @property
    def active_voices(self) -> int:
        return _bwa.get_active_voices(self._raw)

    @property
    def speakers(self):
        """The effective layout as an ``(n, 3)`` float32 array, in channel order."""
        return _bwa.get_speakers(self._raw)

    @property
    def bus_levels(self):
        """Last block's per-channel peak, measured after the limiter. Reads 0 until audio runs."""
        return _bwa.get_bus_levels(self._raw)

    # ---- clock
    @property
    def dsp_time_frames(self) -> int:
        """The most recently rendered block's first sample. Monotonic; 0 before the first block."""
        return _bwa.get_dsp_time_frames(self._raw)

    @property
    def dsp_time_seconds(self) -> float:
        return self.dsp_time_frames / float(self.sample_rate)

    @property
    def clock(self):
        """The ``(dsp_sample, host_time_ns)`` pair stamped inside the last block callback.

        None until a host-stamped block renders. This pair is exact, where pairing
        ``dsp_time_frames`` with your own clock read carries up to a block of slack.
        """
        return _bwa.get_clock(self._raw)

    @property
    def clock_model(self):
        """The device-vs-host clock fit (ppm and its error), or None until it has ~1 s of stamps."""
        return _bwa.get_clock_model(self._raw)

    @property
    def output_latency_frames(self) -> int:
        """The device's render-to-DAC delay in frames. Audio scheduled for T is heard at T + this."""
        return _bwa.get_output_latency_frames(self._raw)

    @property
    def output_latency_seconds(self) -> float:
        return self.output_latency_frames / float(self.sample_rate)

    def bridge(self, clock=None, rounds: int = 5) -> ClockBridge:
        """A ``ClockBridge`` from YOUR clock to the dsp-sample clock, measured on the spot.

        ``clock`` is any callable returning monotonic seconds and defaults to
        ``time.perf_counter``, which is the engine's own clock on every platform. The offset is
        measured at construction, so the bridge is usable immediately, even before ``start()``.
        """
        return ClockBridge(self, clock, rounds)

    # ---- assets
    def load_sound(self, path: str, streaming: bool = False) -> Sound:
        """Load a mono point-source asset, in RAM or streamed from disk. You unload it."""
        self._check_thread()
        h = _bwa.load_sound_streaming(self._raw, path) if streaming else _bwa.load_sound(self._raw, path)
        if not h:
            raise BwaError("load_sound({0!r}) failed: {1}".format(path, self.last_error or "no reason reported"))
        return Sound(self, h)

    def load_ambix(self, path: str, fuma: bool = False) -> Sound:
        """Load a 4/9/16-channel soundfield for ``Bed.play``. ``fuma`` reads legacy B-format."""
        self._check_thread()
        h = _bwa.load_fuma(self._raw, path) if fuma else _bwa.load_ambix(self._raw, path)
        if not h:
            raise BwaError("load_ambix({0!r}) failed: {1}".format(path, self.last_error or "no reason reported"))
        return Sound(self, h)

    def acquire(self, path: str, flags: int = 0, asynchronous: bool = False) -> Sound:
        """Shared-ownership load from the by-``(path, flags)`` cache. You release it.

        The same key returns the same handle with the refcount bumped. With ``asynchronous``, the
        handle comes back at once and the decode runs on the engine's loader thread; a play issued
        meanwhile is held control-side until the data lands.
        """
        self._check_thread()
        h = (
            _bwa.sound_acquire_async(self._raw, path, flags)
            if asynchronous
            else _bwa.sound_acquire(self._raw, path, flags)
        )
        if not h:
            raise BwaError("acquire({0!r}) failed: {1}".format(path, self.last_error or "no reason reported"))
        return Sound(self, h, shared=True)

    def find(self, path: str, flags: int = 0) -> Optional[Sound]:
        """The cached handle for ``(path, flags)`` if it is already resident, else None.

        A pure lookup: it never loads, never touches the disk and never takes a reference, so do
        not release against it.
        """
        self._check_thread()
        h = _bwa.sound_find(self._raw, path, flags)
        return Sound(self, h, shared=True) if h else None

    # ---- sources, beds
    def create_source(self, desc=None) -> Source:
        """A point source. Pass a ``source_desc`` to configure it before the voice is allocated."""
        self._check_thread()
        h = _bwa.source_create_desc(self._raw, desc) if desc is not None else _bwa.source_create(self._raw)
        if not h:
            raise BwaError("create_source failed: {0}".format(self.last_error or "no reason reported"))
        return Source(self, h)

    def create_push_source(self) -> PushSource:
        """A source you feed with ``PushSource.push``. No file, no play call."""
        self._check_thread()
        h = _bwa.source_create_push(self._raw)
        if not h:
            raise BwaError("create_push_source failed: {0}".format(self.last_error or "no reason reported"))
        return PushSource(self, h)

    def create_bed(self) -> Bed:
        self._check_thread()
        h = _bwa.bed_create(self._raw)
        if not h:
            raise BwaError("create_bed failed: {0}".format(self.last_error or "no reason reported"))
        return Bed(self, h)

    def play_oneshot(self, sound, x: float, y: float, z: float, gain: float = 1.0) -> bool:
        """Fire and forget at a position. No handle; it never steals a voice, so it may be dropped.

        Flushes a pending listener pose first, like the other play calls.
        """
        self._check_thread()
        self._flush()
        return _bwa.play_oneshot(self._raw, int(sound), float(x), float(y), float(z), float(gain))

    # ---- events and frame boundary
    def commit(self, time: Optional[float] = None) -> None:
        """Promote this frame's positions and pose as one snapshot, and drain the event ring.

        ``bwa_commit`` itself, and always available. You rarely need it: ``autocommit`` calls it
        for you after a commit-gated write, and ``frame()`` calls it once at a block's exit. Call
        it yourself when you turned ``autocommit`` off, or to land a block's writes early.

        It also runs the pass that FILLS the event rings, so ``poll_ended()`` and ``poll_looped()``
        read a frame-old picture without a commit ahead of them.

        ``time`` makes it ``bwa_commit_stamped``: the same commit, taking effect now, plus the time
        of the frame these positions belong to. It schedules nothing (``play_at`` schedules). Only
        the Doppler target reads it, to follow your motion and not the moment each commit happened
        to be made. Seconds on any clock of yours, from any zero, as long as it is real, unscaled
        time and you pass it on EVERY commit: a commit with a time and one without are two clocks
        to the engine, and each switch restarts the Doppler target. It matters most on the manual
        sink, where a commit has no clock at all and takes the block that renders it. With no
        ``time`` given, a commit inside a timed ``frame(time)`` block takes the block's time.
        """
        self._check_thread()
        if time is None:
            time = self._frame_time
        if time is None:
            _bwa.commit(self._raw)
        else:
            _bwa.commit_stamped(self._raw, float(time))
        self._dirty = False

    def poll_ended(self, cap: int = 64):
        """Handles whose voices ENDED since the last call, and the running dropped total.

        A voice ends when it runs out or when an explicit stop lands (``stop``, ``stop_at``,
        ``fade_out``, a group stop, ``stop_all``), once per play. Completion as an event, not a
        poll: it cannot miss a sound shorter than your frame interval, which edge-detecting
        ``is_playing`` does. Poll it after ``commit()``.
        """
        self._check_thread()
        return _bwa.poll_ended(self._raw, cap)

    def poll_looped(self, cap: int = 64):
        """Handles whose voices WRAPPED at a loop point, and the running dropped total.

        One entry per wrap, not per block: a short loop that wraps several times inside one audio
        block reports every wrap.
        """
        self._check_thread()
        return _bwa.poll_looped(self._raw, cap)

    # ---- mix
    def set_master_gain(self, linear: float) -> None:
        self._check_thread()
        _bwa.set_master_gain(self._raw, float(linear))

    def set_paused(self, paused: bool) -> None:
        self._check_thread()
        _bwa.set_paused(self._raw, bool(paused))

    def stop_all(self) -> None:
        """Stop every voice, click-free, and drop every pending chain. The scene transition."""
        self._check_thread()
        _bwa.stop_all(self._raw)

    def group_set_gain(self, group: int, linear: float) -> None:
        self._check_thread()
        _bwa.group_set_gain(self._raw, int(group), float(linear))

    def group_set_paused(self, group: int, paused: bool) -> None:
        self._check_thread()
        _bwa.group_set_paused(self._raw, int(group), bool(paused))

    def group_stop(self, group: int) -> None:
        self._check_thread()
        _bwa.group_stop(self._raw, int(group))

    # ---- tuning
    def apply_tuning(self, tuning) -> bool:
        """Push a whole ``tuning`` struct. Start from ``tuning_preset(setup)``."""
        self._check_thread()
        return _bwa.apply_tuning(self._raw, tuning)

    def get_tuning(self):
        """Read back what the setters and ``apply_tuning`` have left the engine at."""
        return _bwa.get_tuning(self._raw)

    def set_panner(self, panner) -> None:
        self._check_thread()
        _bwa.set_panner(self._raw, panner)

    def set_dbap_direction_exponent(self, p: float) -> None:
        """Sharpen DBAP's weight toward the source's bearing to ``((1 + cos) / 2) ** p``.

        1 is the default cardioid and renders exactly as before; 4 takes most of the energy off
        the speakers behind the listener. Inert under SPCAP and VBAP. ``p <= 0`` reverts to 1.
        Live: every DBAP source re-solves on the next block."""
        self._check_thread()
        _bwa.set_dbap_direction_exponent(self._raw, float(p))

    def set_limiter(self, on: bool) -> None:
        self._check_thread()
        _bwa.set_limiter(self._raw, bool(on))

    def set_test_signal(self, channel: int, kind, gain: float) -> None:
        """Drive one OUTPUT channel with a built-in tone, injected AFTER the align stage.

        A wiring check, deliberately deaf to the calibration. To hear the trims, route a real
        source with ``Source.set_channel``.
        """
        self._check_thread()
        _bwa.set_test_signal(self._raw, int(channel), kind, float(gain))

    # ---- offline render
    def render_block(self, copy: bool = False):
        """Render exactly one block on THIS thread and return it as ``(channels, nframes)``.

        Manual sink only (``sink=SinkType.MANUAL``). The array is a READ-ONLY view of the
        engine's own planar buffer, valid only until the next ``render_block()`` or ``stop()``,
        so pass ``copy=True`` (or call ``.copy()`` yourself) to keep it. Returns None when the
        engine is not started or the sink is not MANUAL.

        The timestamp is a pure sample counter with no wall clock, so a fixed input and a fixed
        call sequence render bit-identically every run. The async Steam Audio sims are wall-clock
        timed and are NOT reproducible: keep golden renders on the synchronous DSP.
        """
        self._check_thread()
        block = _bwa.render_block(self._raw)
        if block is None:
            return None
        return block.copy() if copy else block

    # ---- tracking
    def tracker_connect(self, **kwargs) -> None:
        """Connect to a NatNet (Motive) stream; the engine then samples the head pose itself.

        Keywords mirror ``bwa_tracker_desc``: ``multicast``, ``server``, ``local_iface``,
        ``data_port``, ``command_port``, ``rigid_body_id``, ``rigid_body_name``,
        ``version_major``, ``version_minor``.
        """
        self._check_thread()
        d = _bwa.tracker_desc()
        for k, v in kwargs.items():
            if not hasattr(d, k):
                raise TypeError("tracker_connect: unknown field {0!r}".format(k))
            setattr(d, k, v)
        _check(self._raw, _bwa.tracker_connect(self._raw, d), "bwa_tracker_connect")

    def tracker_disconnect(self) -> None:
        self._check_thread()
        _bwa.tracker_disconnect(self._raw)

    @property
    def tracker_status(self):
        """What the wire is doing right now. A successful connect only means the socket opened."""
        return _bwa.tracker_status(self._raw)

    # ---- headphone EQ
    def load_headphone_eq(self, path: Optional[str]) -> None:
        """Parse an AutoEq ``ParametricEQ.txt`` into the correction cascade. None clears it."""
        self._check_thread()
        _check(self._raw, _bwa.load_headphone_eq(self._raw, path), "bwa_load_headphone_eq")

    def set_headphone_eq(self, on: bool) -> None:
        self._check_thread()
        _bwa.set_headphone_eq(self._raw, bool(on))

    def __repr__(self) -> str:
        if not self._raw.valid:
            return "<bw_audio.Engine destroyed>"
        return "<bw_audio.Engine {0} {1} Hz / {2} frames / {3} ch>".format(
            self.backend, self.sample_rate, self.block_size, self.channel_count
        )
