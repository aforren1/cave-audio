"""Writes test/hrtf/synth.sofa, the synthetic HRTF set test/steam_decode_test.c loads through phonon's
SOFA path. Regenerate with:

    uv run --with numpy --with h5py python test/hrtf/gen_fixture.py

The committed file was written with h5py 3.16.0 on HDF5 2.0.0 (numpy 2.5.5), and those versions
regenerate it byte for byte (the timestamps are fixed and track_times is off). Another h5py or HDF5
can write different bytes for the same content; the test reads the content, so that is harmless,
but check the bytes before you commit a regenerated file you did not mean to change.

Every HRIR is a 4-sample Hann pulse at the delay a rigid sphere gives that ear (Woodworth: radius
8.75 cm, 343 m/s), shifted so the earliest arrival in the set starts at sample 0, at 48 kHz, 64 samples
long. The far ear is quieter. Grid: 24 azimuths 15 degrees apart on 9 rings from -60 to +60 degrees,
plus the two poles: 218 directions, mirror-symmetric left to right.

What the set is for:
  - The near ear of a lateral direction starts at sample 0, which is where a minimum-phase set starts.
    It also starts INSIDE the reach of phonon-hrtf-interpolation.patch's delay search, which stops at
    sample 0: at 60 and 75 degrees the near ear's onsets are 1.64 and 0.42 samples, and the delays
    read are -0.23 and 0.00. Neighbors about a sample out of line sum with a comb, so the horizon's
    midpoints at +/-67.5 and +/-112.5 degrees show a 1.75 dB third-octave step a set with lead-in
    would not have. That step is this fixture meeting that estimator, not a property of a sphere: an
    onset fraction of 0.9 or a 20 kHz delay band removes it here (and costs elsewhere, see the patch).
  - Neighbors 15 degrees apart differ by up to 3.2 samples of delay, so their spectra turn apart by
    half a cycle from 7.5 kHz: an interpolation that does not take the delays out shows it.
  - Azimuths straddle 0 symmetrically, so a query just left of straight ahead must render as the
    mirror image of one just right of it.
  - On the +15 degree ring the measurement ahead is stored at 359.9999 degrees, not 0, so the
    SOFA lookup's nearest measurement sits just short of 360 and the query 0.5 degrees LEFT of ahead
    is the one that crosses the seam (phonon-sofa-azimuth-seam.patch's second branch). The ring is
    mirror-symmetric to 1e-4 degrees.

Written with h5py in the layout netCDF-4 gives a SOFA file, because that is the one libmysofa reads:
HDF5 1.8 objects that track creation order, dimension scales M R N E C I, NULLTERM text attributes,
and deflate behind the shuffle filter, one chunk per variable. Leave out any one and the load fails
(a 2114-direction set in h5py's own chunks failed too).
SimpleFreeFieldHRIR 1.0, positions in SOFA's frame: x ahead, y left, z up, azimuth counterclockwise
from ahead.
"""
import os, sys
import numpy as np
import h5py

SR = 48000
N = 64
RADIUS = 0.0875
C = 343.0
WIDTH = 4  # samples


SEAM_RING = 15          # the ring whose measurement ahead is stored just short of 360 degrees
SEAM_AZ = 359.9999


def grid():
    dirs = [((SEAM_AZ if (el == SEAM_RING and az == 0) else az), el) for el in range(-60, 61, 15) for az in range(0, 360, 15)]
    return dirs + [(0, -90), (0, 90)]


def unit(az, el):
    a, e = np.radians(az), np.radians(el)
    return np.array([np.cos(a) * np.cos(e), np.sin(a) * np.cos(e), np.sin(e)])


def woodworth(u, ear_axis):
    # seconds, relative to the head's center: early on the ear's side, around the sphere behind it
    alpha = np.arccos(np.clip(np.dot(u, ear_axis), -1.0, 1.0))
    return -RADIUS / C * np.cos(alpha) if alpha <= np.pi / 2 else RADIUS / C * (alpha - np.pi / 2)


def pulse(delay):
    n = np.arange(N) - delay
    return np.where((n >= 0) & (n <= WIDTH), 0.5 * (1.0 - np.cos(2.0 * np.pi * n / WIDTH)), 0.0)


def put_text(obj, name, value):
    # fixed-length ASCII, NULLTERM, as netCDF-4 writes a text attribute
    t = h5py.h5t.C_S1.copy()
    t.set_size(len(value))
    t.set_strpad(h5py.h5t.STR_NULLTERM)
    a = h5py.h5a.create(obj.id, name.encode(), t, h5py.h5s.create(h5py.h5s.SCALAR))
    a.write(np.array(value.encode(), dtype="S%d" % len(value)), mtype=t)


def main(path):
    dirs = grid()
    ears = (np.array([0.0, 1.0, 0.0]), np.array([0.0, -1.0, 0.0]))  # receiver 0 is the left ear (+y)
    tau = np.array([[woodworth(unit(az, el), ear) for ear in ears] for az, el in dirs])
    tau = (tau - tau.min()) * SR
    ir = np.zeros((len(dirs), 2, N))
    for m, (az, el) in enumerate(dirs):
        u = unit(az, el)
        for e, ear in enumerate(ears):
            ir[m, e] = (0.6 + 0.4 * np.dot(u, ear)) * pulse(tau[m, e])

    with h5py.File(path, "w", libver=("v108", "v108"), track_order=True) as f:
        text = {
            "Conventions": "SOFA", "Version": "1.0", "SOFAConventions": "SimpleFreeFieldHRIR",
            "SOFAConventionsVersion": "1.0", "APIName": "cave-audio test/hrtf/gen_fixture.py", "APIVersion": "1.0",
            "AuthorContact": "-", "Organization": "-", "License": "No license",
            "DataType": "FIR", "RoomType": "free field", "Title": "Synthetic rigid-sphere pulses",
            "DateCreated": "2026-12-09 00:00:00", "DateModified": "2026-12-09 00:00:00",
        }
        for k, v in text.items():
            put_text(f, k, v)
        sizes = {"M": len(dirs), "R": 2, "N": N, "E": 1, "C": 3, "I": 1}
        for name, size in sizes.items():
            d = f.create_dataset(name, shape=(size,), dtype=">f4", track_times=False)
            d.make_scale("This is a netCDF dimension but not a netCDF variable. %9d" % size)

        def var(name, data, dims, **attrs):
            data = np.asarray(data, dtype=np.float64)
            d = f.create_dataset(name, data=data, chunks=data.shape, track_times=False,
                                 compression="gzip", compression_opts=9, shuffle=True)
            for k, v in attrs.items():
                put_text(d, k, v)
            for i, dim in enumerate(dims):
                d.dims[i].attach_scale(f[dim])

        var("ListenerPosition", [[0.0, 0.0, 0.0]], "IC", Type="cartesian", Units="metre")
        var("ListenerUp", [[0.0, 0.0, 1.0]], "IC")
        var("ListenerView", [[1.0, 0.0, 0.0]], "IC", Type="cartesian", Units="metre")
        var("ReceiverPosition", [[[0.0], [RADIUS], [0.0]], [[0.0], [-RADIUS], [0.0]]], "RCI", Type="cartesian", Units="metre")
        var("EmitterPosition", [[[0.0], [0.0], [0.0]]], "ECI", Type="cartesian", Units="metre")
        var("SourcePosition", [[az, el, 1.5] for az, el in dirs], "MC", Type="spherical", Units="degree, degree, metre")
        var("Data.IR", ir, "MRN")
        var("Data.SamplingRate", [float(SR)], "I", Units="hertz")
        var("Data.Delay", [[0.0, 0.0]], "IR")
    print("%s: %d directions, %d bytes" % (path, len(dirs), os.path.getsize(path)))


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "synth.sofa"))
