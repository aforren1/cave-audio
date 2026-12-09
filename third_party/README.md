# third_party

Vendored dependencies. These are **not committed** to this repo (see `.gitignore`);
fetch them locally. CMake auto-detects each and enables the matching backend.

## ASIO SDK (required for the production `cave`/`both` device path)

The Steinberg ASIO SDK is dual-licensed **GPLv3 / proprietary** (see `docs/build.md`).
This project uses it under the GPLv3 option, consistent with the repo `LICENSE`.

Because it is fetched here rather than committed, the SDK source is not in the repo tree —
but it is statically linked into `bw_audio.dll`, so it is part of that DLL's GPLv3
corresponding source. CI redistributes it under the GPLv3 option as `asio-sdk-src.zip`
beside every binary artifact (and as a release asset), which is what keeps the fetch-only
setup GPLv3-complete for downstream binary recipients.

**Fetch:**

```sh
# from the repo root
curl -fsSL -o asiosdk.zip https://www.steinberg.net/asiosdk
unzip asiosdk.zip                 # extracts an ASIOSDK/ folder
mv ASIOSDK third_party/asiosdk    # CMake looks for third_party/asiosdk/common/asio.h
```

Expected layout after vendoring:

```
third_party/asiosdk/
  common/   asio.h, asio.cpp, asiosys.h, iasiodrv.h, ...
  host/     asiodrivers.{h,cpp}, ginclude.h
  host/pc/  asiolist.{h,cpp}
```

**Build wiring:** with the SDK present, `cmake` prints
`bw_audio: ASIO backend ENABLED` and compiles `src/sink/asio_sink.cpp` plus the SDK host
sources (`common/asio.cpp`, `host/asiodrivers.cpp`, `host/pc/asiolist.cpp`) with
`BWA_HAVE_ASIO`. Without it, only the offline null sink is built (`bw_audio: ASIO
backend disabled`) and the library still builds and links.

**Sink selection** (`bwa_desc.sink`; see `src/sink/sink.c`, and `docs/backends.md` for the full rules):
- `BWA_SINK_AUTO` (default) — pick by channel count. A 2-channel request (the headphone
  profiles, the `cave_both` monitor) tries WASAPI then ASIO; a wider one (the array) tries ASIO
  only. Either falls back to the null (offline) sink when no device opens;
- `BWA_SINK_NULL` — force the offline sink (CI, desk debugging, no hardware);
- `BWA_SINK_ASIO` or `BWA_SINK_WASAPI` — require that backend; if it does not open, the start
  **fails** (no silent null fallback), so a missing device surfaces instead of playing silence.

The `cave`/`both` array path needs a driver exposing **≥26 output channels** (the RME Digiface
Dante in production); `binaural` needs only 2, and gets them from an ordinary Windows endpoint
with no ASIO driver installed. The ASIO auto-pick tries the registered drivers and uses the first
that opens with enough outputs; pin one with `bwa_desc.device` (the old spelling `asio_driver`
still works), and `bwa_get_audio_backend()` reports which one opened.

WASAPI needs nothing vendored: its headers ship with the Windows SDK, so `src/sink/wasapi_sink.cpp`
builds by default on Windows (`BWA_WITH_WASAPI`, linking `ole32` + `avrt`) and adds no license
obligation.

## NatNet SDK (OptiTrack pose, M6) — reference only, NOT linked

NaturalPoint's NatNet SDK is **proprietary** and would conflict with GPLv3 under
distribution, so the engine parses the documented FrameOfData wire protocol itself in
`src/tracking/natnet.c` and **does not link the SDK**. A local copy (gitignored, not redistributed)
is useful only as a wire-format reference — the sample
`Samples/PacketClient/PacketClient.cpp` `Unpack*` functions are the authoritative layout,
and `include/NatNetTypes.h` has the message IDs / default ports / multicast group.
`third_party/NatNet-4.5/NatNetSDK/` is the current reference (it certifies the 4.1–4.5
frame-suffix hop `natnet.c` uses for the server-clock pose stamps — `stamps_supported` is
pinned to what this copy documents, so bump both together — and the 4.5 IMU/GPIO sections);
an older copy may sit at `third_party/NatNetSDK/`. Nothing in either is required to build;
M6 needs no vendored dependency.

## dr_libs — dr_wav / dr_flac / dr_mp3 (sound loading + streaming, M3)

**Not vendored here.** CMake fetches the whole header-only repo as one pinned tarball
(`c629ca6f5ad6e013980b7db31043d5b4d1b63787` — **dr_wav 0.14.6 / dr_flac 0.13.4 / dr_mp3 0.7.4**),
so the commit lives in exactly one place; see the `dr_libs` block in `CMakeLists.txt`. dr_libs is
public domain / MIT-0 and header-only; pinning to a commit keeps builds reproducible even though
upstream `master` moves often. To bump, change the SHA.

The pin is a **master snapshot, not a release commit** — upstream tags a version only when it cuts
one, and the fixes we want (malformed `fmt`/`fact`/`bext`/`smpl` chunk handling, ADPCM + W64
underflows, FLAC picture-metadata and MP3 Xing/Info overflows) all landed after the 0.14.5 tag with
the version lines still reading "TBD". Prefer a tagged commit whenever one is available.

For an offline build, point CMake at a local copy (the variable is named after the
`FetchContent_Declare` name, `dr_libs` — not the header):

```sh
cmake -S . -B build -DFETCHCONTENT_SOURCE_DIR_DR_LIBS=/path/to/dir-containing-dr_wav.h ...
```

## cJSON (layout parsing, M4)

**Not vendored here.** CMake fetches `cJSON.c` + `cJSON.h` via `FetchContent`, pinned to the
**v1.7.19** release commit (`c859b25da02955fef659d658b8f324b5cde87be3`); cJSON is MIT and two
files, compiled straight into `bwa_core`. `layout.c` uses it to parse `cave_layout.json`. Bump
by changing the SHA; offline builds can override `FETCHCONTENT_SOURCE_DIR_CJSON_SRC` /
`..._CJSON_HDR`.

## Steam Audio (binaural decode + occlusion/reflections/pathing)

**Apache-2.0**, which is one-way compatible with GPLv3 — so, unlike the ASIO and NatNet SDKs,
Steam Audio is a *clean, redistributable* dependency: it can be linked and shipped under the repo
`LICENSE` with no special handling.

**Vendored as a source submodule** at `third_party/steam-audio-source`, pinned to
[`ValveSoftware/steam-audio`](https://github.com/ValveSoftware/steam-audio) **v4.8.1+10
(`480dd64`)** — chosen over a prebuilt release because those extra commits include an ambisonics
conversion fix the v4.8.1 binaries lack. Two reasons the source is the right vendor here:

1. **Convention reference.** `steam_decode.c` hand-encodes 3rd-order ambisonics to feed phonon's
   `iplAmbisonicsDecodeEffect`, which exposes no normalization parameter — so the encode must match
   phonon's *internal* SH convention exactly. The source (`core/src/core/sh.*`,
   `ambisonics_encode_effect.cpp`) is the authoritative answer (used like `PacketClient.cpp` was for
   NatNet). See [../docs/spatialization.md](../docs/spatialization.md) / [../docs/materials.md](../docs/materials.md).
2. **Gets the fix.** Building from the pinned commit yields a `phonon` lib that includes it.

There are **local patches** in `third_party/patches/`, and they land on two different trees.

Six are on the submodule and every platform applies them. The first: phonon 4.8.1's
complex `ArrayMath::multiplyAccumulate` reads its accumulator with an *aligned* SSE load on the path
it takes when the accumulator is *misaligned* — which it always is for the odd ambisonic channels
(the per-channel FFT stride is `8 mod 16` bytes), so any multichannel reflection effect access-violates
at channel 1. The one-line fix (`load`→`loadu`) is what lets the reflection bed render **directional**
early reflections instead of omni-only. This is the open upstream issue
[ValveSoftware/steam-audio#546](https://github.com/ValveSoftware/steam-audio/issues/546) (symptom only —
no root cause/fix there yet); drop the patch once a fixed release lands.

The second is `phonon-neon-round.patch`, and without it **no ARM or wasm build has an interaural
time difference**. `neon_float4.h`'s `float4::round` adds half and then *reinterprets* the sum
through `int32` and back, where it meant to *convert*, so it returns `a + 0.5` or `a - 0.5`. Its one
caller wraps the interpolated HRTF phase as `p - 2 pi round(p / 2 pi)`, which then comes out as plus
or minus pi for every bin: the bilinear-interpolated HRTF keeps its magnitude and loses its phase,
and both ears' impulse responses peak on the same sample. Measured on Apple silicon at a source 90
degrees to the left: 646 us with nearest-neighbor lookup, 0 us with bilinear, and about 550 us with
bilinear after the patch. Level differences survive, so every level-based laterality test passed
through it; `test_steam_decode` now measures the delay. x86 is not affected (the SSE header
converts). The patch is one line and is inert where the NEON header is not compiled. It is the same
change as upstream pull request
[ValveSoftware/steam-audio#591](https://github.com/ValveSoftware/steam-audio/pull/591) (issue #590),
which was open and unmerged on 2026-11-12. Drop the patch when the pin includes that merge.

The other four fix the per-voice HRTF (`IPL_HRTFINTERPOLATION_BILINEAR`, the direct binaural
render) for a source that MOVES. None of them is reported upstream yet. Each patch file has the
measurements.

- `phonon-hrtf-interpolation.patch`. phonon interpolated the unwrapped phase of neighboring HRTFs,
  and two neighbors unwrapped onto different turns averaged to half a turn off: in antiphase with
  both. The patch takes each HRIR's own delay out at load, interpolates the delay-free spectra and
  the delay apart, and puts the delay back. The ambisonic paths keep the old interpolation and stay
  bit-identical to stock.
- `phonon-binaural-crossfade.patch`. The binaural effect gave each frame one filter and blended
  frames over a quarter frame only, so a filter that moves every block stepped at the block rate.
  The patch crossfades the old and the new filter across the whole frame.
- `phonon-sofa-azimuth-seam.patch`. A SOFA lookup just right of straight ahead took the neighbor
  across the median plane and rendered mirrored.
- `phonon-hrtf-elevation-wrap.patch`. The built-in set has no data in an 84-degree wedge under the
  head, and phonon clamped a direction there to one end, flipping ends straight down. The patch
  blends the two ends by angle. It needs the interpolation patch: on its own it tears the phase
  mid-gap.

A level test cannot see what any of the four fix. `test_steam_decode` sections 6c to 6f measure
phase, the interaural time difference and sidebands, on the built-in set and on a synthetic SOFA
set (`test/hrtf/synth.sofa`, written by `test/hrtf/gen_fixture.py`). An archive built without the
four fails those sections, so rebuild your staged phonon after you pull them.

The other lands on a **downloaded dependency** rather than on phonon, and it is the only one that
does: `deps-flatbuffers-tablekeycomparator.patch`. flatbuffers 1.12 defines a private
`TableKeyComparator::operator=` whose body assigns to a reference member, which resolves to a
deleted `vector_downward::operator=`. Current clang diagnoses that body at instantiation and
rejects it (`overload resolution selected deleted operator '='`). Upstream's fix is to declare the
operator deleted, which is what the patch does, and nothing calls it either way. This is a
compiler-version problem, not a platform problem: the same pin still builds with MSVC, with gcc 13
and 14, and with the NDK's clang 18, and it first showed up compiling phonon for wasm in the
emscripten container. The patch travels on every platform for that reason, and is inert wherever
the compiler already accepts the code. Drop it when the pin moves past flatbuffers 1.12.

That patch has to be applied **after** `get_dependencies.py`, not before, because the tree it
lands on does not exist until then: the target is `core/deps/flatbuffers`, the copied include tree
phonon compiles against. `flatc` itself builds either way.

**Building phonon (minimal core, static, Windows x64).** This recipe produces the STATIC archives
that link into `bw_audio.dll`. Static is the only supported mode: nothing ships beside the engine
library on any platform, which is what deletes `phonon.dll` from the Godot manifest, the Unity
package and the release zips. Run from `third_party/steam-audio-source/core/build`:

```sh
git submodule update --init third_party/steam-audio-source   # fetch the pinned source

# 0. Apply our local fixes (see third_party/patches/). REQUIRED for directional reflections.
git -C third_party/steam-audio-source apply ../patches/phonon-multiplyaccumulate-align.patch
git -C third_party/steam-audio-source apply ../patches/phonon-neon-round.patch   # ITD on ARM and wasm
# The per-voice HRTF of a moving source. The wrap patch needs the interpolation patch.
git -C third_party/steam-audio-source apply ../patches/phonon-hrtf-interpolation.patch
git -C third_party/steam-audio-source apply ../patches/phonon-binaural-crossfade.patch
git -C third_party/steam-audio-source apply ../patches/phonon-sofa-azimuth-seam.patch
git -C third_party/steam-audio-source apply ../patches/phonon-hrtf-elevation-wrap.patch

# 0.5. CMake >= 4 only: the pinned deps (flatbuffers 1.12, zlib, ...) declare pre-3.5
#      cmake_minimum_required, which CMake 4 refuses. This env var is the escape hatch.
export CMAKE_POLICY_VERSION_MINIMUM=3.5

# 1. Fetch ONLY the required deps, with the SHARED CRT (/MD) — see the CRT note below.
#    flatbuffers is a build tool (flatc); zlib/pffft/mysofa are linked into phonon.
python get_dependencies.py --dependency flatbuffers -p windows -a x64 -t vs2022

# 1.5. Patch the flatbuffers include tree that step 1 just produced (see third_party/patches/).
#      Only current clang needs it; it is inert on the others. Run git FROM THE SUBMODULE ROOT
#      with --directory: inside a repository, git apply ignores patch paths outside its current
#      directory and exits 0 having changed nothing, so `git -C ../deps/flatbuffers apply` is a
#      silent no-op. Then check the file, not the exit code.
git -C ../.. apply --directory=core/deps/flatbuffers \
    ../patches/deps-flatbuffers-tablekeycomparator.patch   # git -C resolves this from ../..
grep -q "TableKeyComparator &operator=(const TableKeyComparator &other));" \
    ../deps/flatbuffers/include/flatbuffers/flatbuffers.h || echo "PATCH DID NOT LAND"

for d in zlib pffft mysofa; do
  python get_dependencies.py --dependency $d --sharedcrt -p windows -a x64 -t vs2022
done

# 2. Generate the phonon project (--minimal drops Embree / IPP / GPU / sample apps).
#    build.py creates its build tree in the CURRENT directory, so this lands in
#    core/build/windows-vs2022-x64 (the dir name comes from -t/-a, not the generator).
python build.py -p windows -a x64 -t vs2022 -c release --minimal -o generate

# 3. Build JUST the phonon target STATIC and with the DYNAMIC CRT, and skip phonon_test (a
#    CRT-fragile exe). Paths are relative to core/build — where you already are.
#    BUILD_SHARED_LIBS=OFF is the whole switch: core/src/core/CMakeLists.txt already branches on
#    it, so no upstream change is needed, and phonon.h serves both modes unchanged (IPLAPI is
#    __declspec(dllexport) only while STEAMAUDIO_BUILDING_CORE is defined, so a consumer never
#    sees a dllimport to fight).
cmake -DSTEAMAUDIO_STATIC_RUNTIME=OFF -DBUILD_SHARED_LIBS=OFF windows-vs2022-x64
cmake --build windows-vs2022-x64 --config Release --target phonon
```

> **CRT gotcha (the build's one trap).** phonon defaults to `STEAMAUDIO_STATIC_RUNTIME=ON` (`/MT`),
> but its deps' CMake (mysofa especially) ignore the runtime flag and build `/MD`. Mixing them gives
> `unresolved external __imp_fgetc / __stdio_common_vsscanf`. Make **everything `/MD`**: `--sharedcrt`
> on the deps **and** `-DSTEAMAUDIO_STATIC_RUNTIME=OFF` on phonon. `/MD` also matches our `bw_audio.dll`.
>
> Static linking makes that choice travel. An archive carries its CRT in every object, so a `/MDd`
> Debug consumer gets one `LNK2038` per member rather than a warning. The root `CMakeLists.txt`
> therefore pins the **release** dynamic CRT for every config of a with-SDK build. Your own
> application's CRT is its own business: it reaches this engine across a C ABI, never by sharing
> CRT objects.

**Stage it** where CMake auto-detects it. The layout is platform-neutral: one shared `include/`,
and one `lib/<platform>/` per platform, so a checkout can carry several at once and a cross-build
picks its own. `<platform>` is the name the root `CMakeLists.txt` looks for (`BWA_PHONON_PLATFORMS`):

```
third_party/steam-audio-artifacts/
  include/               phonon.h, phonon_version.h   # core/src/core/ + the generated build dir
  lib/windows-x64/       phonon.lib  mysofa.lib  zlibstatic.lib  pffft.lib
  lib/linux-x64/         libphonon.a libmysofa.a libz.a         libpffft.a
  lib/osx-universal/     libphonon.a libmysofa.a libz.a         libpffft.a
  lib/android-arm64/     libphonon.a libmysofa.a libz.a         libpffft.a
  lib/android-x64/       libphonon.a libmysofa.a libz.a         libpffft.a
  lib/wasm32/            libphonon.a libmysofa.a libz.a         libpffft.a
```

Four archives, not one: phonon's own archive carries only its `core` and `hrtf` objects, so its
three third-party dependencies link beside it. The set is the same on every platform, Android
included. `osx-arm64` and `osx-x64` are accepted too, and
`osx-universal` wins when more than one is staged. **All four must be present**: a `lib/<platform>/`
that exists but is incomplete fails the configure rather than falling back to a no-SDK build. The
commonest way to reach that is an artifacts directory left over from the old shared staging (a
`phonon.lib` beside a `phonon.dll`); rebuild with `BUILD_SHARED_LIBS=OFF` and restage.

The Windows archives come from `build/windows-vs2022-x64/src/core/Release/` (phonon) and
`core/deps/<dep>/lib/windows-x64/release/` (the three companions).

Apache-2.0 permits redistribution, so the built binaries are kept out of git (gitignored) for size
only.

The recipe above is also a script: `tools/phonon/build-phonon.sh`, driven by environment
variables (`BWA_PLATFORM`, `BWA_ARCH`, `BWA_TOOLCHAIN`, `BWA_STAGE_DIR`, `BWA_FFT`,
`BWA_CMAKE_FLAGS`, `BWA_ART`, `BWA_PYTHON`) that match the composite action's inputs one for one,
plus `ANDROID_NDK` on Android and `EMSDK` on wasm. It finds the
repository root from its own path, so it runs from anywhere. Two callers, and neither carries a
copy of the steps:

- the composite action `.github/actions/build-phonon/`, which the windows, android, linux and
  macos CI jobs call. It caches nothing; the caller owns the cache step (key = submodule sha plus
  patch hash);
- `tools/phonon/cibw-before-all-linux.sh`, which builds phonon inside the manylinux container that
  links the Python wheel. That path cannot use the action, because a composite action runs on the
  runner.

If you change the recipe here, change the script too.

**Other platforms.** The scripts support them and nothing downloads from Valve: every linked
dependency is cloned from GitHub at a pinned sha and built locally. Linux and macOS are built in
CI the same way Windows is, by the same composite action. Traps found so far.

- **`-t` is Windows only.** Both pinned scripts declare `--toolchain` with the five `vs20xx`
  spellings and nothing else, so `-t make` or `-t ndk` is an argparse *error*, not a no-op. Off
  Windows the flag buys nothing anyway: `build.py` picks Unix Makefiles for Linux and Android and
  Xcode for macOS from `-p` alone. The action passes `-t` only on the Windows branch.
- **Linux.** `build.py` names its tree `linux-x64-release`, not `linux-x64`, because a single-config
  generator appends the config, so locate the tree by its `CMakeCache.txt` rather than by name. And
  the default `STEAMAUDIO_ENABLE_AVX=ON` adds `-fabi-version=6`, which breaks `<future>` while
  compiling `hrtf.cpp`: `no matching function for call to std::__uniq_ptr_data<...>`. The bound is
  the **compiler**, not the distribution. Compiling the `hrtf` target on one machine gave gcc 11.5
  FAIL, gcc 13.3 FAIL, gcc 14.3 PASS, so libstdc++ 14 is the first that survives the flag. Runner
  images ship gcc 13, so CI passes `-DSTEAMAUDIO_ENABLE_AVX=OFF` (the action's `cmake-flags`
  input), at the cost of phonon's AVX paths. Drop the flag once the runner's default compiler is
  gcc 14 or newer.

  The Linux archives come from `core/build/linux-x64-release/src/core/` (phonon) and
  `core/deps/<dep>/lib/linux-x64/release/` (the three companions). Build one yourself with:

  ```sh
  export CMAKE_POLICY_VERSION_MINIMUM=3.5
  cd third_party/steam-audio-source/core/build
  python get_dependencies.py --dependency flatbuffers -p linux -a x64
  for d in zlib pffft mysofa; do python get_dependencies.py --dependency $d -p linux -a x64; done
  python build.py -p linux -a x64 -c release --minimal -o generate
  cmake -DSTEAMAUDIO_STATIC_RUNTIME=OFF -DBUILD_SHARED_LIBS=OFF \
        -DSTEAMAUDIO_ENABLE_AVX=OFF linux-x64-release
  cmake --build linux-x64-release --target phonon
  ```

  There is no CRT question here: `--sharedcrt` and `STEAMAUDIO_STATIC_RUNTIME` are MSVC ideas, and
  the flag does nothing off Windows. What does travel is the **C++ runtime**: a static phonon makes
  `libbw_audio.so` a C++ link (`LINKER_LANGUAGE CXX`), so it gains a `libstdc++.so.6` dependency it
  did not have. Build phonon with the same compiler family as the engine.
- **macOS.** `build.py -p osx` generates ONE tree named `osx` with the Xcode generator (no config
  suffix, because Xcode is multi-config). That generator needs Xcode.app. On a Mac that has only
  the Command Line Tools, `tools/phonon/build-phonon.sh` rewrites both pinned scripts to Unix
  Makefiles and sets `CMAKE_BUILD_TYPE=Release` in the environment, and the same archives come
  out (verified 2026-11-12, CMake 4.4, Apple silicon). `core/CMakeLists.txt` looks as if it makes every macOS
  build universal, but its `set(CMAKE_OSX_ARCHITECTURES "x86_64;arm64")` comes after `project()`,
  which CMake ignores for languages already enabled, so the core archive comes out host-arch only
  (arm64 on a current Mac) while `get_dependencies.py`, which passes the pair on the command line,
  builds the three companions universal. CI hit exactly that: an arm64-only `libphonon.a` beside
  universal companions, and the engine's x86_64 link failed. The composite action therefore passes
  `-DCMAKE_OSX_ARCHITECTURES=x86_64;arm64` on the phonon configure itself and checks every staged
  archive with `lipo -info` for both slices. Do the same when building by hand. That is why the
  stage dir is `osx-universal` rather than `osx-arm64`. The AVX flag is a
  Linux-only branch in `core/CMakeLists.txt`, so Apple clang never needs it. **Untested outside
  CI:** nobody here has a Mac, and the CI job is the first thing to run it.
- **Android.** One phonon per ABI, both built in CI. The scripts need `ANDROID_NDK` set and pick
  the toolchain file from `-a` (`toolchain_android_armv8.cmake` for `arm64`,
  `toolchain_android_x64.cmake` for `x64`). Those files use CMake's own Android support rather than
  the NDK's `android.toolchain.cmake`, so `CMAKE_ANDROID_NDK_TOOLCHAIN_HOST_TAG` is the variable
  that names the host, and `ANDROID_STL` plays no part. The build targets android-21, which every
  consumer of ours (android-26) links against without trouble.

  Two more patches apply here, both android-only, and the composite action applies every
  `patches/phonon-android-*.patch` when the platform is `android`. Each patch file states its own
  reasoning:

  - `phonon-android-deps-platform-alias.patch`, needed on **every** host. The scripts build the
    64-bit ARM target as `android-armv8` but `dependencies.json` keys its flag layers on
    `android-arm64`, and only the dependency *selection* knew the two names mean one target. Every
    flag layer for arm64 was dropped, so pffft built with no `-march` at all and FFTS, if you turn
    it on, does not compile.
  - `phonon-android-host-sysroot.patch`, needed on a **Linux or macOS** host. The scripts spell the
    NDK host tag `windows-x86_64` in six places: the libc++ include directory in
    `core/CMakeLists.txt` and five `make` paths across the two scripts. The patch derives the tag
    instead. Verified on a Windows host, where the derived tag is the literal it replaces; the
    Linux-host path it exists for runs in CI.

  **pffft, not FFTS.** Upstream can link FFTS on Android, and `get_dependencies.py` will build it,
  but `STEAMAUDIO_ENABLE_FFTS` defaults OFF and phonon falls through to pffft on Android the same
  as everywhere else. Leave it there: `dependencies.json` builds FFTS for arm64 with NEON **off**
  and its JIT disabled, while pffft gets `-march=armv8-a` and NEON on. Turning FFTS on also costs a
  third patch, because its dead cache-flush path calls `__clear_cache(long, long)` against an NDK
  header that declares `__clear_cache(void*, void*)`, which clang 18 (NDK r27) rejects.

  Android archives come from `core/build/android-<arch>-release/src/core/` (phonon) and
  `core/deps/<dep>/lib/android-<armv8|x64>/release/` (the three companions). Build one yourself,
  from a Windows host here, with:

  ```sh
  export ANDROID_NDK="$LOCALAPPDATA/Android/Sdk/ndk/27.3.13750724"
  export CMAKE_POLICY_VERSION_MINIMUM=3.5
  git -C third_party/steam-audio-source apply ../patches/phonon-android-deps-platform-alias.patch
  git -C third_party/steam-audio-source apply ../patches/phonon-android-host-sysroot.patch
  cd third_party/steam-audio-source/core/build
  # flatbuffers is a TOOL dependency: the script reads "tool": true and builds it for the HOST
  # whatever -p says, so it needs no separate host invocation. It still wants a valid -t, and
  # a target of android still requires the NDK path, which is why both travel here.
  python get_dependencies.py --dependency flatbuffers -p android -a arm64 -t vs2022
  for d in zlib pffft mysofa; do
    python get_dependencies.py --dependency $d -p android -a arm64 -t vs2022
  done
  python build.py -p android -a arm64 -t vs2022 -c release --minimal -o generate
  cmake -DSTEAMAUDIO_STATIC_RUNTIME=OFF -DBUILD_SHARED_LIBS=OFF android-arm64-release
  cmake --build android-arm64-release --target phonon
  ```

  Repeat with `-a x64` for the emulator ABI, staging into `lib/android-x64`. Measured on one
  16-core desktop: about 2 minutes 20 seconds for phonon per ABI, plus about 2 minutes for the
  one-time flatbuffers host build and 45 seconds for the three companions. `libphonon.a` is about
  30 MB per ABI, which is debug information more than code: it takes `libbw_audio.so` from 0.4 MB
  stripped to 7.0 MB.

  Two things the engine link needs on Android, both wired in the root `CMakeLists.txt`. phonon's
  logger calls `__android_log_print`, so the system `log` library goes on the end of the archive
  list. And phonon's Android build sets no `-fvisibility=hidden` of its own, so
  `-Wl,--exclude-libs,ALL` keeps its 3000-odd symbols out of the library's dynamic symbol table and
  leaves the 171 `bwa_*` exports alone.
- **WebAssembly.** Not in CI: there is no web job yet, so this leg is a developer recipe that
  [../docs/web.md](../docs/web.md) explains the point of. `build.py -p wasm` builds ONE tree,
  `wasm-release`, through Emscripten's own CMake toolchain file, which it finds from `EMSDK`. Set
  that variable or the script crashes inside theirs. There is no architecture in the tree name, so
  the script matches the tree on the platform alone here, and `BWA_ARCH` only picks the dependency
  directory (`core/deps/<dep>/lib/wasm/`). The stage dir is `wasm32`.

  Everything is built `-pthread`, on both halves, and that is not a preference. The engine's wasm
  build needs threads, a `-pthread` module is a shared-memory module, and wasm-ld refuses an object
  that carries neither the atomics nor the bulk-memory feature: `--shared-memory is disallowed by
  api_context.cpp.o because it was not compiled with 'atomics' or 'bulk-memory' features`. The
  script exports `CFLAGS` and `CXXFLAGS` for the three companions, which `get_dependencies.py`
  gives no flag argument of their own, and adds `-DCMAKE_C_FLAGS` and `-DCMAKE_CXX_FLAGS` to the
  phonon configure. A caller's `BWA_CMAKE_FLAGS` still wins, because CMake keeps the last of a
  repeated `-D`.

  Build one in the container the recipe is verified in, from the repo root:

  ```sh
  docker run --rm -v "$PWD:/ph" -w /ph \
      -e BWA_PLATFORM=wasm -e BWA_STAGE_DIR=wasm32 \
      emscripten/emsdk:latest tools/phonon/build-phonon.sh
  ```

  The image ships `python3` and no `python`, which is why the script resolves the interpreter
  itself rather than making you drop a shim on `PATH` (`BWA_PYTHON` overrides).

  Verified 2026-09-21 on `emscripten/emsdk:latest` (emcc 6.0.10), from a checkout with no `deps`
  and no build tree: all four archives staged in about 20 minutes on one 8-core desktop,
  `libphonon.a` 6.85 MB and the three companions 47 kB to 103 kB. An engine built against that
  stage runs `test_steam_decode` under node and it reports `steam_decode_test OK`. What is NOT
  green yet is the rest of the with-SDK suite, for a reason on the engine side rather than here:
  [../docs/web.md](../docs/web.md) says which.

  That September archive is stale. It predates `phonon-neon-round.patch`, so a module built against
  it renders the per-voice HRTF with an interaural time difference of 0, and it predates the four
  HRTF patches. If `lib/wasm32/` in your checkout is dated before 2026-11-12, rebuild it with this
  script before you trust a binaural result from a wasm build. A rebuild on 2026-12-09 (emsdk
  6.0.10, all six submodule patches) measured, for a source 85 degrees to the side, an interaural
  delay of 0.65 ms (left) and 0.68 ms (right) under node, the same as the x64 build.
