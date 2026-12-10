# BwAudio - Unreal Engine plugin

Unreal **control client** for the bw_audio spatial audio engine. Unreal is a *thin* client: it sends
control (source positions, triggers, the listener pose) over the engine's C ABI. **No rendered audio
crosses the boundary.** The engine renders the CAVE's speaker array over ASIO/Dante and a binaural
monitor. Nothing goes through Unreal's audio mixer.

Two plugins:

- **`BwAudio/`**: the binding. The native engine as an external module, a runtime module (C++
  components with Blueprint exposure) and an editor module.
- **`BwAudioNDisplay/`**: the nDisplay integration. Enable it in every nDisplay project. `BwAudio`
  itself links no nDisplay, so it builds and runs in a project without it.

<!-- dev -->
In the repository, **`test/`** beside them holds the automation suite and the script that runs it.
<!-- /dev -->

Built and tested against **Unreal Engine 5.8** on **Windows x64**. No other engine version and no
other platform has been tried. The code calls the C ABI directly from the class that owns each
handle. There is no generated wrapper layer, and `bw_audio.h` stays the reference: C++ game code
can call any `bwa_*` function on `ABwaEngine::GetHandle()`, from the game thread.

## Replacing Unreal audio (mental model)

| Unreal audio | This plugin |
|---|---|
| the audio listener (the player camera) | `ABwaEngine`'s listener: an actor, a tagged actor, the nDisplay view origin, or the player camera |
| `UAudioComponent` | `UBwaEmitterComponent` (**BwAudio Emitter**) |
| `USoundWave` (imported asset) | a **raw file** under `Content/BwAudio`. The engine decodes `.wav`, `.flac` and `.mp3` itself and resamples at load |
| `Play` / `Stop` / `FadeOut` | `Play` / `Stop` / `FadeTo` / `FadeOut`. The engine runs the fade |
| `PlaySoundAtLocation` | `PlayOneShot` |
| `OnAudioFinished` | `OnFinished` and `OnLoop`, both events from the engine |
| sound classes and mixes | mix groups: the component's `Group`, and `SetGroupGain` / `SetGroupPaused` / `StopGroup` on the engine |
| attenuation spread | `Spread` (angular) or `SizeMeters` (a physical radius) |
| ambient beds | `UBwaAmbisonicBedComponent`: a world-locked AmbiX soundfield |
| procedural sound waves | `UBwaPushEmitterComponent`: a positional source you feed mono PCM |
| reverb volumes | the shared reverb bed: Steam Audio reflections, or the FDN reverb |
| occlusion | `bOcclusion`, ray-traced against the acoustic geometry, or `SetOcclusionManual` |
| a source that moves every frame | `bGlide`: the engine places it between your frames, about one frame late. Off by default |
| the output device | the engine's own. The plugin keeps Unreal's device closed in a game process |

## Install

Both plugins ship as source, and Unreal compiles them with the project. The project needs a C++
target and Visual Studio. The native engine is the one prebuilt file. A release carries it inside
`BwAudio`.

### From a release

1. Download `bw_audio-unreal-<version>.zip` from the
   [Releases](https://github.com/aforren1/cave-audio/releases) page.
2. Unzip it into the project's `Plugins` folder. You get `Plugins/BwAudio` and
   `Plugins/BwAudioNDisplay`.
3. Build the project.

### From git

The `unreal` branch holds the same two folders at its root, with the engine inside. Add it as a
submodule under `Plugins`, then pin it to a release:

```
git submodule add -b unreal https://github.com/aforren1/cave-audio.git Plugins/cave-audio
git -C Plugins/cave-audio checkout unreal/v<version>
```

Unreal finds a plugin in any subfolder of `Plugins`. The `v<version>` tags point at `main`, where
the engine is not committed, so a release of the plugins is `unreal/v<version>`.

### Which plugin is on

- `BwAudio` is on as soon as it is in the `Plugins` folder.
- `BwAudioNDisplay` is off until you enable it: tick **BwAudio for nDisplay** in **Edit >
  Plugins**, or add `{ "Name": "BwAudioNDisplay", "Enabled": true }` to the `Plugins` list of the
  `.uproject`. Enable it in an nDisplay project only, because it turns nDisplay on.
- The editor tells you when you forgot it. In a project that has nDisplay enabled and
  `BwAudioNDisplay` not enabled, the engine actor's **BwAudio Status** shows a warning, and
  **Tools > BwAudio > Check Project** reports it and offers to enable the plugin. That edits the
  `.uproject`. Restart the editor afterwards.

### A project in git

A stock Unreal `.gitignore` ignores `Binaries/`, and many ignore `*.dll` and `*.lib` too. Each
plugin folder of a release has its own `.gitignore`, which keeps the engine's files and ignores
the build output beside them. Commit the plugin folders as they are. A plugin that lost the engine
on the way fails the build with a message that names the missing file.

<!-- dev -->
### From a checkout of this repository

The engine is build output and is not in the repository. Stage it into `BwAudio`, then copy or
link the two plugin folders into a project's `Plugins` folder.

- From a build of this repository: build the `bw_audio` CMake target. Its post-build step copies
  the DLL, the import library and the header into the plugin.
- From a release download of the engine: `powershell -ExecutionPolicy Bypass -File
  tools\unreal\stage.ps1 -From <the unpacked release>`.

`powershell -File tools\unreal\pack.ps1` builds the release zip from a checkout. See
[Distribution](#distribution).
<!-- /dev -->

### The engine's three files

```
BwAudio/Binaries/ThirdParty/BwAudioLibrary/Win64/bw_audio.dll
BwAudio/Source/ThirdParty/BwAudioLibrary/Win64/bw_audio.lib
BwAudio/Source/ThirdParty/BwAudioLibrary/include/bw_audio.h
```

They must come from one build. At module load the plugin compares the DLL's version with the
header it was compiled against, and the sizes of two structs. On a mismatch it logs
`NO AUDIO ENGINE` with the reason and no engine starts. A patch difference passes: the ABI is
stable within a major.minor.

The build fails early, with a message that names these paths, when a file is missing.

> **License:** the engine and these plugins are **GPLv3**, and `bw_audio.dll` links the ASIO SDK
> under its GPLv3 option.
>
> - **Internal use is not affected.** Copyleft is a condition on distribution. A lab that runs
>   its own build on its own rig distributes nothing.
> - **Do not distribute an Unreal application that contains this DLL.** GPLv3 requires the
>   complete application to be offered under GPLv3. The Unreal Engine EULA does not let the
>   engine be combined with code whose license puts other terms on the engine, and it names the
>   GPL. The two conditions cannot both be met, so there is no compliant way to ship that
>   application to third parties.
> - **To ship**, the application needs an engine that is not under GPLv3: a build with the ASIO
>   SDK under Steinberg's proprietary license, and `bw_audio` and these plugins under other terms
>   from their copyright holder. See [`docs/build.md`](../../docs/build.md).
>
> This is a summary and not legal advice. Read the current
> [Unreal Engine EULA](https://www.unrealengine.com/eula/unreal) before you distribute anything.

## Files under Content/BwAudio

The engine opens files itself, so do not import audio as `USoundWave`. Everything it reads lives in
one folder: **`Content/BwAudio`** (Project Settings > Plugins > BwAudio changes the name). Every file
property on a component is a path **relative to that folder**. An **absolute** path is used as it
is, so a clip your code generates can be written anywhere and played by its full path.

```
Content/
  BwAudio/
    cave_layout.json        <- surveyed speaker geometry
    constraints.json        <- optional: the surveyed room
    sfx/footsteps.wav       <- your audio (.wav / .flac / .mp3)
```

**A packaged build must stage that folder as loose files.** The engine cannot open a file inside a
`.pak`. Add the folder to **Project Settings > Packaging > Additional Non-Asset Directories To
Copy**, or run **Tools > BwAudio > Check Project**, which adds it. In `DefaultGame.ini` that is:

```
[/Script/UnrealEd.ProjectPackagingSettings]
+DirectoriesToAlwaysStageAsNonUFS=(Path="BwAudio")
```

The editor may offer to import a `.wav` it sees appear under `Content`. Decline, or exclude the
folder in Editor Preferences > Loading and Saving > Auto Reimport. The plugin does not change that
setting for you.

`cave_layout.json` is the one to watch. If it is missing or does not parse, `bwa_create` does not
fail: it falls back to the built-in 26-speaker grid and records why, and `bwa_start` then refuses
with `BWA_ERR_LAYOUT`. So a bad layout stops the session instead of rendering over the wrong
geometry. `ABwaEngine` logs the reason with the file's absolute path, and the Details panel says
it before you press Play. To run the default grid on purpose, leave **Layout File** empty (it is
one of the [machine settings](#machine-settings)). The Binaural profile drives no speakers, so a
missing file there runs the default grid with one log line.

`bwa_start` refuses for one more layout reason: **Bed Decoder** is `Layout`, and the layout has
no `bed_decode` block. The same log line reports it, with the engine's reason, and tells you to
pick another Bed Decoder.

## Turn Unreal's own audio off

The plugin does this for you in every game process: the packaged game, a `-game` launch and each
nDisplay node. There is nothing to add to a command line.

Unreal has no project setting that keeps its audio device closed, only the `-nosound` switch,
and Unreal reads that switch before a plugin can load. So the plugin uses another lever: when it
loads, it points Unreal at an audio backend module that does not exist. Unreal's audio start-up
then fails, and Unreal continues with no audio device. The log has these lines, and the warning
among them is expected:

```
[bw_audio] Unreal's own audio is turned off in this process, ...
LogAudio: Display: Current AudioMixerModuleName hotfixed to be: TurnedOffByBwAudio
LogAudio: Warning: Audio Device Manager Initialization Failed!
```

- **To keep Unreal's audio for one launch**, add `-enablesound` to the command line.
- **To keep it always**, turn off **Project Settings > Plugins > BwAudio > Turn Off Unreal Audio
  In Game**. Unreal then opens its own output device, which wastes CPU and can contend for the
  monitor's headphones, and `ABwaEngine` logs a warning at start.
- **The editor is not changed**, PIE included. Its audio cannot be turned off, and the warning is
  not logged there.
- **`-nosound` still works** and is the stronger switch. Use it if something goes wrong: the
  plugin does nothing when the command line has it.

Two limits:

- A game started from the editor executable (`UnrealEditor.exe -game`, which is how nDisplay
  nodes are often launched) obeys **Editor Preferences > Audio > Platform Audio API** before the
  plugin's choice. If that preference is set on the machine, Unreal's audio stays on, and
  `ABwaEngine` logs the warning with the cause. Launch that machine with `-nosound`.
- It is not identical to `-nosound`. Unreal still reports that the application can render audio
  (`FApp::CanEverRenderAudio`), and only the device is absent. Code that asks that question, and
  not whether a device exists, can behave differently.

With Unreal's audio off, nothing that plays through Unreal is heard: a `USoundWave`, a Media
Framework soundtrack, Sequencer audio. Play it through the bw_audio engine, or keep Unreal's
audio with one of the two ways above.

## Use

Hear it first: place a **BwAudio Minimal Orbit** actor in an empty level and press Play. A click
orbits your head for six seconds, in the binaural profile, on the default output device, whatever
the project's machine settings are. It is the
same demo every binding of this engine ships (see [docs/integration.md](../../docs/integration.md),
"The minimal example"), so the bindings can be compared by ear. It needs no audio file.

Then set up a level: **Tools > BwAudio > Create CAVE Rig**. It creates:

- **`BwAudio`**, an `ABwaEngine`. It uses the project's [machine settings](#machine-settings).
  With `constraints.json` present it also gets a Room Constraints component.
- **`Room Origin`**, an `ABwaRoomOrigin`, assigned to the engine's Room Origin. Move it to the CAVE
  floor center. Its red arrow (+X) is the layout's front (+z).

The listener is not assigned. With nothing set, the engine follows the first local player's camera,
which exists only at run time. A level that already has a BwAudio Engine gets nothing new. The item
refuses while the game runs. One undo removes the rig.

The item can also change one project setting, the **Layout File**. It sets it to `trims.json` if
the top of `Content/BwAudio` has one, else to `cave_layout.json`, in two cases: the file that the
project names is not on disk, or the project names `cave_layout.json` and the folder has
`trims.json`. A layout that you chose by name, and that exists, is not changed. With neither file
in the folder the item logs a warning. The change is saved to `DefaultGame.ini`, and the undo
that removes the rig does not revert it.

The parts:

1. **`ABwaEngine`**, one per world. It has the settings of the level: Room Origin, the listener,
   the room box, the reverb and the rendering knobs. The profile, the layout, the sink and the
   device are [machine settings](#machine-settings): set them once, in **Project Settings >
   Plugins > BwAudio**. `UBwaStatics::GetDevices` lists the exact strings Device accepts. To let
   the engine read NatNet itself, turn **Feed Listener** off on the engine, and set the NatNet
   server and rigid body in the machine settings. See
   [NatNet on a machine with several network adapters](#natnet-on-a-machine-with-several-network-adapters).
2. **`UBwaEmitterComponent`** on each sound source. Its world transform drives the source position
   every frame. `ApplyPreset` fills every property from one of the engine's source presets. In
   the Details panel that is the **Preset** row: pick a preset and click **Apply**. It fills the
   properties of every selected source in one undo step. The presets are starting points, not
   measured values.
3. The engine runs the **centralized per-frame push**: every source, then the listener, then one
   commit. Components never push or commit by themselves. By default the commit carries no
   time (`bwa_commit`). Turn **Stamp Frame Time** on (`bStampFrameTime`, in the **Doppler**
   group) and it carries `UWorld::GetRealTimeSeconds` (`bwa_commit_stamped`), so a Doppler
   source's pitch does not follow how long the tick took. To use another clock, set the static
   `FBwaCluster::FrameTimeProvider`. Setting it is an opt-in by itself, whatever the switch
   says. Return NaN from it to commit with no time. Under a fixed time step no world clock is
   real time, so set a provider then or leave the frame time off. The clock rule, and when the
   frame time is worth it, are in
   [docs/integration.md](../../docs/integration.md#the-frame-time). This path has not been
   compiled against Unreal yet.

### NatNet on a machine with several network adapters

With **Feed Listener** off, the engine joins Motive's multicast stream itself. A rig machine can
have a Dante adapter, Wi-Fi and a VPN, and the stream arrives on one of them only. Four of the
[machine settings](#machine-settings), in the **Tracker** group, say where to listen. Leave each
one empty, or 0, to let the engine decide.

| Setting | Empty or 0 means |
|---|---|
| **NatNet Local Interface**: the IP address of this machine's adapter on Motive's network | the adapter that routes to **NatNet Server**. With no server, the default adapter of the operating system |
| **NatNet Multicast Group** | `239.255.42.99`. With a server set, the engine follows the group and the port that Motive reports |
| **NatNet Data Port** | 1511 |
| **NatNet Command Port** | 1510 |

Set **NatNet Server** first: it is usually sufficient. Set **NatNet Local Interface** when the
Details panel shows `tracker NO DATA` during play and Motive is streaming. An address that is
not a numeric IPv4 address fails the connect, and the log gives the reason.

### Why an actor and a world subsystem

- The settings of a level name actors in it (the Room Origin, the listener). So they live on a
  level-placed actor, show in the Details panel, and can be edited while playing. The settings of
  the machine are the same in every level, so they live in the project: see
  [Machine settings](#machine-settings).
- The actor owns the native engine from its bring-up to its `EndPlay`. PIE end, a level unload and
  editor exit all take that path: components are told the engine is gone, then `bwa_stop` and
  `bwa_destroy`. A component never uses a handle after that.
- `UBwaSubsystem` is the per-world locator, the room registration and the frame hook. It exists in
  game and PIE worlds only, so opening a level in the editor never opens an audio device.
- One native engine per process. A second PIE client's engine declines and logs why.

### When things run

- **Bring-up** runs when the world begins play, before any actor's `BeginPlay`. A component that
  is in the level from the start finds the engine running in its own `BeginPlay`, in whatever
  order Unreal begins the actors.
- An engine that arrives later (spawned, or in a streamed level) comes up in its own `BeginPlay`.
  A component that began play before it is told when it has decided, and auto-plays then.
- `Play`, `PlayAt`, `PlayLoop` and `Stop` made while an engine is claimed and about to start are
  held and run at the end of its bring-up. With **Auto Start** off nothing is held: call
  `StartNow` when you are ready.
- **The push** runs on `FWorldDelegates::OnWorldPostActorTick`: after every tick group and after
  the player camera manager's update. A paused world broadcasts no such event, so the same pump
  runs at the end of the world tick then. Either way there is one commit per frame.
- Create a component at run time the usual way: `NewObject`, set its properties, then
  `RegisterComponent`. The first play uses those values.

### Glide, for a source you move every frame

A position lands on the next audio block after the frame's commit, and the source stands there
until the next frame. For a component you animate, turn **Glide** on (`bGlide`, in the
**Propagation** category) or call `SetGlide(true)`. The engine then places the source between
your frames, about one frame late. Glide is off by default, and every source component has it.

- The component has to move on every frame, or the source stops and starts.
- A frame that moves the source faster than 100 m/s lands at once.
- To jump on purpose, call `SetGlide(false)` and `SetGlide(true)` in the frame of the move.
- Leave it off for a source attached to the listener or the camera (it trails them), and for
  a source you place or teleport.
- In the binaural profile it gains little on a point source: the per-voice HRTF sets the floor.
- At run time, call `SetGlide`. The property is read when the voice is created and on a
  Details edit.

The delay table and the rest of the rules are in
[docs/api.md](../../docs/api.md#glide-place-a-moving-source-between-commits).

### Events

`OnFinished` and `OnLoop` are events the engine reports, drained once per frame after the commit.
They cannot miss a sound shorter than a frame. `GetEndedEventsDropped` on the engine should
stay 0.

- `OnFinished` fires once for each play: when the sound runs out, or when an explicit stop
  (`Stop`, `StopAt`, `FadeOut`, `StopGroup`, `StopAll`) lands. A stop is reported when its fade
  ends, not when you call it.
- A looping sound fires `OnFinished` only when you stop it. `OnLoop` fires at each wrap.
- If you call `Play` again before the stop is reported, the stopped play is not reported. The
  source is playing, so "finished" would be false.
- A source that the engine takes for a new one (a full voice pool) also fires `OnFinished`.

Every frame-valued argument is an `int64` in Blueprint. A negative is refused with a warning: it
would reach the C ABI as an enormous unsigned number.

## Machine settings

Some settings describe the machine or the rig, and not a level: what the engine renders, the
device, the sample rate, the speaker layout, the desk fallback, the tracker and the measured
latencies. They are in one place for the whole project: **Project Settings > Plugins > BwAudio >
Machine**. The engine of every level uses them, so a project with many levels sets its rig once.

| Group | Settings |
|---|---|
| Output | Profile, Layout File, Sink, Device, Sink Flags, Sample Rate, Block Size |
| Desk Fallback | Fallback Profile, Fallback Sink, Fallback Device, Fallback Sink Flags, Fallback Only In Dev Builds |
| Tracker | NatNet Server, NatNet Rigid Body, NatNet Local Interface, NatNet Multicast Group, NatNet Data Port, NatNet Command Port, Pose Prediction Seconds |
| AV Sync | Display Latency Seconds |

- **Pose Prediction Seconds** is the measured motion-to-ears latency. The engine leads the
  tracked position by it. It applies only while the engine reads the tracker itself (**Feed
  Listener** off). 0 is off.
- **Display Latency Seconds** is the measured time from a buffer swap to light from the display.
  `PlayAtHostTime` adds it. 0 is unknown, and counts as none.

All other settings belong to a level and stay on its engine actor: Room Origin, the listener
(Feed Listener, Listener, Listener Tag), the room box, the reverb and the rendering knobs.

Unreal saves the project's settings in `Config/DefaultGame.ini`. A member that the line does not
name has its default value:

```
[/Script/BwAudio.BwaSettings]
Machine=(Profile=Cave,LayoutFile="trims.json",Sink=Asio,Device="ASIO Digiface USB",FallbackProfile=CaveSim)
```

The settings are read when an engine starts. A change during play has effect at the next start.
That includes the two latencies: to tune one, stop, change it and play again.

### One level with its own settings

Turn on **Override Project Settings** on the engine actor of that level. The actor then shows a
group **Machine (This Level Only)**, and the engine uses those values. The level replaces the
project's values as a whole: with the switch on, no value of the project is used in that level.
With the switch off, the actor's own values are hidden and are not used.

**BwAudio Status**, at the top of the engine's Details panel, shows the values in effect and
where each one comes from.

### One launch: the command line

A switch on the command line changes one setting for one launch, on one machine.

| Switch | Value |
|---|---|
| `-BwaProfile=` | `Cave`, `Binaural`, `CaveSim` or `CaveBoth` |
| `-BwaSink=` | `Auto`, `Asio`, `Null`, `Manual`, `Wasapi`, `CoreAudio`, `Alsa`, `AAudio` or `Jack` |
| `-BwaDevice=` | a device name or id, or `default` for the default device of the backend |
| `-BwaLayout=` | a file under `Content/BwAudio`, an absolute path, or `default` for the built-in grid |
| `-BwaDeskFallback` | no value. See [A cluster rehearsal at a desk](#a-cluster-rehearsal-at-a-desk) |

- **Precedence:** the command line, then the level's own values when its switch is on, then the
  project's values.
- **Quote a value that has a space:** `-BwaDevice="ASIO Digiface USB"`. The form
  `"-BwaDevice=ASIO Digiface USB"` has the same effect.
- The switch names, the profile and sink values and the word `default` ignore case. A device
  name and a file name are used as written.
- **A switch that the plugin cannot use is an error, and no engine starts.** That is a value that
  is not in the table, an empty value, a `-BwaLayout=` file that does not exist, the same switch
  twice with two values, and any other switch that starts with `-Bwa`. The log names the
  accepted values. So a misspelled switch on the rig does not run the default in silence. An
  empty value is refused because that is what a variable that is not set leaves in a launch
  script.
- Each node of a cluster logs these errors. The exception is the `-BwaLayout=` file: only the
  node that owns audio looks for it, because the file can be on that machine only.
- The switches also work on the command line of the editor. They then apply to each Play, until
  you close the editor.

### The settings line in the log

Each engine logs one line when it starts. The line states each setting in effect and its source:
`project`, `level` or `command line`. Each node of a cluster logs it, the nodes without audio
too.

```
[bw_audio] settings: profile=Cave [project], sink=Asio [project], device='ASIO Digiface USB' [command line], sink flags=0 [project], layout='trims.json' [project], fallback=CaveSim on sink Auto, device (default), sink flags 0, dev builds only [project], fallback on a cluster node=no [project], natnet server=(none), body=(first), interface=(engine decides), group=(default), ports=0/0 [project], rate=48000 Hz, block=256, pose prediction=0 s, display latency=0 s [project]
```

## Coordinates

The engine works in **room space**: right-handed, meters, +z ahead, +y up, origin on the floor.
The listener's right ear is at -x. Unreal is left-handed, centimeters, +X forward, +Y right, +Z up.
`FBwaRoomFrame` (`BwaRoom.h`) is the only place that converts:

| Unreal, in the Room Origin's frame | room |
|---|---|
| forward, +X, 100 cm | +z, 1 m |
| right, +Y, 100 cm | -x, 1 m |
| up, +Z, 100 cm | +y, 1 m |
| quaternion (X, Y, Z, W) | (Y, -Z, -X, W) |

An unrotated actor faces room +z. A yaw to the right in Unreal is a turn toward room -x. A static
mesh keeps its triangle order: Unreal's front-face rule in a left-handed frame is the engine's
counter-clockwise rule in a right-handed one. Only a mirrored transform swaps it.

**Room Origin** says where the room sits in the level. Put it at the room-frame origin with its
forward along the layout's +z. It must match the tracker's frame, because the layout was measured
there. If the layout's +z points at the CAVE's back wall, turn the origin 180 degrees about Z. Do
not move the camera. The engine reads the origin every frame. Its scale is ignored, and a tilt
past 1 degree is reported. With no origin the room frame is the Unreal world frame.

The engine logs one line at start that makes a wrong origin visible:
`registration: Room Origin '<name>' at world (x, y, z) cm, yaw N deg; listener '<name>' at room
(x, y, z).` The debug view draws the speaker array through the same registration, so an array
that lands in the wrong place means the origin is wrong.

`UBwaAmbisonicBedComponent` yaw is in scene terms: 0 puts the field's front along world +X, and
positive turns it right, like `FRotator::Yaw`. The bed is world-locked, so a moved origin turns it
with the scene.

## nDisplay

In Unreal a CAVE is an nDisplay cluster: several nodes run the same level, and exactly one may
open the audio device. Enable **`BwAudioNDisplay`** beside `BwAudio`: it is off until the project
enables it (see [Install](#which-plugin-is-on)). There is nothing else to wire.

- **The primary node owns audio.** It creates the native engine and opens the device. Every other
  node keeps the rig in the level and does nothing with it: no native engine, no device, no desk
  fallback, and every component is a silent no-op that logs nothing. The engine logs the decision
  on each node: `audio ownership: this process (nDisplay: node 'x' is PRIMARY, ...)`.
- **The role is known in time.** nDisplay assigns it while the engine initializes, before any
  world exists, and `ABwaEngine` asks at its bring-up.
- **Failover is not followed.** nDisplay can promote another node when the primary dies. Audio
  ownership was decided once and does not move: the new primary starts no engine. The plugin logs
  an error on every node when the primary changes. Restart the cluster.
- **In the editor, in PIE and in a standalone run** nDisplay is not a cluster, and the process
  owns audio. The desk fallback may run there. On a cluster node it does not run: a node is the
  rig, and a missing device there is a fault to see. The one exception is a rehearsal that you
  ask for by name. See [A cluster rehearsal at a desk](#a-cluster-rehearsal-at-a-desk).
- **The owner does not have to be the primary.** Set `FBwaCluster::OwnsAudioPredicate` from your
  game module's `StartupModule`. It wins over nDisplay. To follow the machine that has the audio
  interface, ask for the device: `UBwaStatics::IsDevicePresent(profile, sink, device)`. A
  Blueprint subclass of the engine can override **Should Own Audio** instead.
- No node needs `-nosound`: the plugin turns Unreal's own audio off on each one. See
  [Turn Unreal's own audio off](#turn-unreals-own-audio-off) for the one case in which a node
  still needs the switch.

Without the companion plugin a cluster node cannot know its role, and every node would open the
device. The editor tells you before that occurs: in a project that has nDisplay enabled and
`BwAudioNDisplay` not enabled, the engine's **BwAudio Status** shows a warning, and **Tools >
BwAudio > Check Project** reports it and offers to enable the plugin. On a node, `ABwaEngine`
logs an error (`-dc_cluster` on the command line and nothing to ask). A project that sets
`FBwaCluster::OwnsAudioPredicate`, or that registers its own cluster provider, gets neither.

**The frame.** The nDisplay root actor is the physical-space origin, and its view origin is the
tracked head.

- With **Room Origin** empty and **Use Cluster Frame** on, the root actor is the room origin: its
  location is room (0, 0, 0), its forward (+X) is room +z, its right is room right, its up is room
  up. So author the nDisplay configuration with its origin on the floor at the tracking origin,
  facing the layout's +z.
- Where that is not so, use a Room Origin attached to the root actor and turn it. **Create CAVE
  Rig** does this in a level that has an nDisplay root actor: the Room Origin is a child of the
  root with a zero relative transform, so it is the stage's frame until you turn it, and it
  travels with the stage when the stage moves through the level.
- With **Feed Listener** on and no listener assigned, a cluster node follows the root actor's
  common view point. In PIE and standalone it follows the player camera, because that is where
  the picture comes from there.
- The CAVE's normal profile reads the head inside the engine from NatNet (**Feed Listener** off).
  Then nDisplay's view origin is not used for audio at all. Both must describe the same head in
  the same frame: the Room Origin is what ties the engine's tracker frame to the stage.

**When the frame is known.** nDisplay names its root actor after every `BeginPlay` and before the
first frame. If the level holds no root actor for the configuration, nDisplay spawns one then,
at the first Player Start.

- The engine does not wait: it runs in `BeginPlay`, as on any machine.
- It holds the `registration:` log line and the listener binding until nDisplay has named the
  root actor. That is in the first frame, before the first commit, so no source and no listener
  pose is rendered through another frame. Each node logs one registration line.
- After 2 seconds with no root actor named, the engine logs a warning and continues with the
  root actor that the level holds.
- During `BeginPlay`, with **Room Origin** empty, the room frame is that of the first root actor
  in the level. With none in the level it is the world frame. A `PlayOneShot` made from
  `BeginPlay` is positioned there and does not move afterwards. To avoid that, put the root actor
  in the level, or assign a Room Origin.
- The FDN decay direction is set when the engine starts, so it has the same limit. The engine
  logs a warning when it applies.

Audio state exists on the owner only. `IsPlaying`, the playheads, the dsp clock and both events are
zero, false or silent on every other node. Never drive visuals or trial flow from them on a
cluster: read them on the owner and send them through an nDisplay cluster event.

What has been run: the automation suite with nDisplay enabled, and a two-node cluster on one
machine, headless, on the offline sink, as a normal launch and as a rehearsal with
`-BwaDeskFallback`. What has not: a real multi-machine cluster, failover, a cluster whose primary
holds an audio interface, and a rehearsal that plays to a real output device.

## Test a rig level at your desk

The [machine settings](#machine-settings) have an opt-in **desk fallback**: a second profile,
sink and device used when the primary device is not listed on the machine. Set **Fallback
Profile** to CaveSim or Binaural and keep the rig settings as they are. At a desk the engine logs
one `DESK FALLBACK` line and opens the default stereo output. On the rig nothing changes.

- It is decided before the engine is created, from the device lists (`bwa_device_present`). A
  listed device that fails to open is not a fallback: the start fails, or under Auto the engine
  runs silent and logs an error saying the fallback did not trigger.
- **Fallback Only In Dev Builds** (on by default) allows it in the editor, PIE included, and in
  non-Shipping builds. Outside the editor it is logged as an error, because a development build
  may be standing on the rig.
- It is never taken on a node that does not own audio. On a node of a running cluster it is
  taken only in a rehearsal: see below.
- With **Feed Listener** off, the fallback does not connect the tracker. It follows the listener
  as if Feed Listener were on.

The command line is the other way to get sound at a desk, for one launch and with no fallback:
`-BwaProfile=Binaural -BwaSink=Auto -BwaDevice=default`. It does not turn the tracker off. In a
level with **Feed Listener** off, the engine then tries to connect to Motive.

[docs/integration.md](../../docs/integration.md#test-a-rig-scene-at-your-desk) lists what the
device check can and cannot see.

### A cluster rehearsal at a desk

PIE is not a cluster. To exercise that only the primary node owns audio, and that the listener
follows nDisplay's view origin, you must launch a real cluster, and a one-node or two-node
cluster on a workstation is sufficient. That workstation does not have the rig's device, and on
a cluster node a missing device is an error and silence.

The rehearsal opt-in allows the desk fallback on the cluster node that owns audio:

- **For one launch:** add `-BwaDeskFallback` to the command line of the nodes.
- **For the project:** turn on **Project Settings > Plugins > BwAudio > Desk Fallback On A
  Cluster Node (Rehearsal)**. Use this only in a project that never runs on the rig. A level
  cannot turn it on.

All other rules of the fallback stay. A **Fallback Profile** must be set. The decision is made
before the engine is created, from the device lists. A node that does not own audio opens
nothing. A Shipping build never takes the fallback on a cluster node, also with **Fallback Only
In Dev Builds** off. The listener follows the cluster's view origin, also in a level with **Feed
Listener** off.

The owner logs one error line, so that nobody runs the rig like this without notice:

```
[bw_audio] DESK FALLBACK: the primary device is not on this machine (profile Cave, sink Asio, device 'ASIO Digiface USB'). Running profile CaveSim on sink Auto, device (default) instead. This is a CLUSTER REHEARSAL: the fallback runs on this nDisplay cluster node only because -BwaDeskFallback on the command line allows it. If this machine is the rig, remove that, and check Device and the driver.
```

## Test your project

Three procedures, from the fastest to the nearest to the rig. Each one gives the log lines that
show the result. All lines of the plugin start with `[bw_audio]`, in the log category
`LogBwAudio`: type `bw_audio` in the filter of the **Output Log** window, or search the log file
in `Saved/Logs`.

### At a desk, in the editor

1. Open the level and select its BwAudio Engine. Read **BwAudio Status** at the top of the
   Details panel. It shows the machine settings in effect and their sources, and the problems
   that it can find before you play: a layout file that is not there, a missing
   `BwAudioNDisplay`, a command-line switch that it cannot use. With a fallback set, it also
   says when the primary device is not listed and the fallback will run.
2. If the project's device is the rig's, set **Fallback Profile** (see
   [Test a rig level at your desk](#test-a-rig-level-at-your-desk)), or start the editor with
   `-BwaProfile=Binaural -BwaSink=Auto -BwaDevice=default`.
3. Press Play.
4. To see the meters, select the engine of the playing world. The Outliner shows that world
   while you play. The engine of the edited level is not running.

The log must have these lines, in this order:

```
[bw_audio] settings: profile=..., sink=..., device=..., layout=...
[bw_audio] audio ownership: this process (no cluster session)
[bw_audio] started, profile=Binaural, backend=wasapi:<your output device>, channels=<n>
[bw_audio] registration: Room Origin '<name>' at world (x, y, z) cm, yaw N deg; listener <name> at room (x, y, z).
```

- `backend=` names the device that opened. `backend=null` is the silent offline sink: no device
  opened, and you hear nothing.
- `channels=` is the speaker count of the layout, or 26 for the built-in grid.
- On the desk fallback the log also has one `DESK FALLBACK` warning before the `started` line,
  and `profile=` is the fallback's.
- A line that has `NO AUDIO`, `Refusing to start` or `bwa_start failed` gives the reason that no
  engine runs.

The limits of PIE:

- **Unreal's own audio stays on.** The plugin turns it off in a game process only, and the
  editor is not one. A sound that your level plays through Unreal is audible in PIE and is
  silent in the packaged game.
- **One engine in the editor process.** With two or more PIE clients, only the first has an
  engine. Each other client logs `another world in this process already runs the native
  engine`, and its components are silent.
- **PIE is not a cluster.** The process owns audio, and with no listener assigned the engine
  follows the player camera, not nDisplay's view origin.
- **The editor keeps the CPU copy of each mesh.** Acoustic geometry on a mesh without **Allow
  CPU Access** works in PIE and is missing in a packaged build.

### A local cluster rehearsal

This procedure exercises the two things that PIE cannot: only the primary node owns audio, and
the listener follows nDisplay's view origin.

1. Enable `BwAudioNDisplay` in the project (see [Install](#which-plugin-is-on)). Run **Tools >
   BwAudio > Check Project**. It must not report a missing companion.
2. Set a **Fallback Profile** in the machine settings: CaveSim, to hear the array through
   headphones.
3. Launch the nodes on the workstation the way you launch them on the rig (Switchboard, or a
   script), with this switch added to the command line of each node:

   ```
   -BwaDeskFallback
   ```

   Add `-BwaLayout=<file>` or `-BwaDevice=<name>` to change one setting for the rehearsal. Do
   not add `-nosound`: the plugin turns Unreal's audio off on each node.

The log of the primary node must have:

```
[bw_audio] Unreal's own audio is turned off in this process, ...
[bw_audio] settings: ..., fallback on a cluster node=allowed [command line], ...
[bw_audio] audio ownership: this process (nDisplay: node '<id>' is PRIMARY, the primary is '<id>', 2 node(s))
[bw_audio] DESK FALLBACK: the primary device is not on this machine (...). Running profile CaveSim ... This is a CLUSTER REHEARSAL: ...
[bw_audio] started, profile=CaveSim, backend=wasapi:<your output device>, channels=<speakers in the layout>
[bw_audio] registration: Room Origin 'DisplayClusterRootActor_0' at world (...) cm, yaw N deg; listener 'DisplayClusterRootActor_0' at room (x, y, z).
```

- The `DESK FALLBACK` line is an error on purpose. There must be exactly one.
- The listener in the `registration` line must be the nDisplay root actor, whose view origin the
  engine follows. Another actor's name there is the level's own Listener or Listener Tag, which
  take precedence. `the player camera` there means that **Use Cluster Frame** is off.
- In a level with **Feed Listener** off, the log also has `DESK FALLBACK: Feed Listener is off,
  but the tracker is not connected on the fallback`.

The log of each other node must have:

```
[bw_audio] audio ownership: another node (nDisplay: node '<id>' is secondary, the primary is '<id>', 2 node(s))
[bw_audio] this process does not own audio: no device opened, no native engine. Room Origin still applies.
[bw_audio] registration: Room Origin 'DisplayClusterRootActor_0' at world (...) cm, yaw N deg; no listener is fed on this node.
```

It must have no `DESK FALLBACK` line and no `started` line.

Without `-BwaDeskFallback` the primary node logs `bwa_start failed` and stays silent. That is
the behavior on the rig when the device is missing, and it is correct.

### A packaged build

1. Run **Tools > BwAudio > Check Project** with each level open that has acoustic geometry, and
   let it fix what it finds. It checks three things that only a packaged build shows:
   - **The loose content folder.** `Content/BwAudio` must be in **Additional Non-Asset Directories
     To Copy**. The engine cannot open a file inside a `.pak`.
   - **Allow CPU Access** on each static mesh that the acoustic geometry reads. A packaged build
     frees the CPU copy of a mesh that does not have it.
   - **Unreal's own audio.** The plugin turns it off in the packaged game, unless the project
     turned that setting off.
2. Package a Development build. A Shipping build writes no log file by default, and it never
   takes the desk fallback.
3. Look in the packaged folder for `<Project>/Content/BwAudio`, with the layout and the audio
   files as loose files.
4. Run the game at a desk. With the rig's device in the machine settings, add
   `-BwaProfile=Binaural -BwaSink=Auto -BwaDevice=default`, or set a **Fallback Profile**.

The log (`<Project>/Saved/Logs/<Project>.log` in the packaged folder) must have:

```
[bw_audio] Unreal's own audio is turned off in this process, ...
[bw_audio] engine library <version> loaded (header <version>)
LogAudio: Warning: Audio Device Manager Initialization Failed!
[bw_audio] settings: profile=..., sink=..., device=..., layout=...
[bw_audio] started, profile=..., backend=..., channels=<speakers in the layout>
```

- The `Audio Device Manager Initialization Failed!` warning is expected: it is Unreal's own
  audio staying off. `Unreal's own audio device is open too` is the opposite, and the line gives
  the cause.
- `channels=` must be the speaker count of your layout. `layout '<path>' cannot run this session`
  with a reason that the file is missing means that the content folder was not staged as loose
  files, or that the file is not in it.
- `load failed: <clip>` means that an audio file is not in the staged folder.
- `Acoustic Geometry on <actor> has no readable mesh` means that the mesh does not have **Allow
  CPU Access**.

## Acoustic geometry and materials

- **`UBwaMaterial`** (a data asset): an engine preset, or custom 3-band absorption and
  transmission plus scattering.
- **`UBwaAcousticGeometryComponent`**: marks the owner's static mesh as static occluding and
  reflecting geometry. The engine bakes every registered one into a single mesh at start, and
  rebuilds once per frame in which any of them appears or disappears.
- **`UBwaDynamicAcousticGeometryComponent`**: the movable counterpart. Its pose is pushed as it
  moves, which is a refit and not a rebuild.
- The engine's **Room Box** is a floor-based shoebox in room meters, for the image-source early
  reflections and as walls. The engine keeps the walls apart from the Acoustic Geometry, so the
  two work together and the box is not baked into the geometry mesh. `SceneSetGround` replaces
  the box with one ground plane. `SceneClearRoom` removes the box or the ground. The Acoustic
  Geometry stays in both cases.

Keep acoustic meshes simple. A component reads the mesh's last LOD by default. Occlusion, the
reflection bed and pathing need an engine build with Steam Audio. The FDN reverb, early
reflections and manual occlusion do not.

**In a packaged build the mesh needs Allow CPU Access.** Unreal otherwise frees the CPU copy of
the mesh's buffers, and the piece is left out of the acoustic scene with a warning in the log.
The editor keeps the buffers, so you cannot hear the mistake there. The editor tells you in
three places:

- The component's Details panel. **BwAudio Status** shows a warning, and the
  **Allow CPU Access on the mesh** button sets the flag on the mesh asset.
- The map check (**Build > Map Check**). Each component that reads such a mesh gets a warning
  with an **Allow CPU Access** action.
- **Tools > BwAudio > Check Project**. It lists the meshes of the open level and offers to set
  the flag on all of them. It does not look at levels that are not loaded.

Each fix is one undo step and leaves the mesh asset for you to save. The fix is not offered for
an engine asset such as `/Engine/BasicShapes/Cube`: the change would be made in the engine
install and not in the project. Copy the mesh into the project, or give the component a **Mesh
Override** that has the flag.

## Seeing the room

All of it is drawn with Unreal debug lines, in room meters through the registration. Debug lines
show in editor viewports, in PIE and in Development builds. **They do not exist in a Shipping
build**, so there is no in-headset view there.

- `ABwaEngine` draws the speaker array, the room box and the room axes in the editor. Stopped,
  the speakers come from the layout file. Playing, they come from the engine and light up with
  each channel's level. Tick **Draw In Game** to see them while playing.
- `UBwaRoomConstraintsComponent` draws `constraints.json`: the truss, the keep-out volumes and the
  obstacles. It is the same file `bwa_layout_tool` and `bwa_playground` read.
- `UBwaSpeakerViewComponent` draws one marker per speaker with a peak hold, while playing.

The engine's Details panel has **level meters**: one bar per channel of the speaker bus, shown
while the engine runs. A full bar is 0 dBFS. During play, select the engine in the playing world
(the Outliner shows that world while you play), because the engine of the edited level is not
running. In the Binaural profile the bus carries only the reverb, so a dry source does not show.

## Threading and lifecycle notes

- **Every `bwa_*` call comes from the game thread.** The engine's command ring has one producer.
  That includes `UBwaPushEmitterComponent::Push`: generate PCM on a worker if you must, and push
  it from the game thread.
- `bwa_set_output_capture` is not wrapped. Its callback runs on the engine's audio thread, where
  a `UObject`, an allocation or a lock is a dropout. To read rendered blocks, run the manual sink
  and call `ABwaEngine::RenderBlock`.
- The DLL stays loaded for the life of the process. The engine is created and destroyed per play
  session.

<!-- dev -->
## Tests

`test/BwaTestHost` is a throwaway host project. Its automation tests spawn the real components in
a game world and run them against the real `bw_audio.dll`, with no audio device. Run them with
the rest of the suite:

```
cmake -S . -B build -A x64 -DBWA_UNREAL_ROOT="C:/Program Files/Epic Games/UE_5.8"
cmake --build build --config RelWithDebInfo
ctest --test-dir build -C RelWithDebInfo -R unreal_automation
```

Without `BWA_UNREAL_ROOT` the tests are not registered. Two entries:

- **`unreal_automation`**: `BwAudio` enabled, with `BwAudioNDisplay` in the `Plugins` folder and
  not enabled, as a release unzips. This is the proof that `BwAudio` needs no nDisplay. The run
  fails if Unreal mounted the companion or nDisplay.
- **`unreal_automation_ndisplay`**: nDisplay and `BwAudioNDisplay` enabled, the nDisplay tests
  added, then a real two-node nDisplay cluster launched headless on this machine, two times.
  - **The first launch** checks ownership. The primary must own audio, and the secondary must be
    inert. Each node must log exactly one `registration:` line, with the nDisplay root actor as
    the Room Origin. The probe's level holds no root actor, so nDisplay spawns it after
    `BeginPlay`: the late case. The two nodes are launched without `-nosound`, and each log must
    show that the plugin turned Unreal's audio off and that Unreal's audio start-up then failed.
    `-DPROBE_EXTRA_ARGS=-DeterministicAudio` is the way to see that check fail: it makes Unreal
    take its offline renderer whatever the plugin set.
  - **The second launch** is a rehearsal. The nodes get `-BwaSink=Asio`, a device name that no
    machine has, and `-BwaDeskFallback`. The primary must run the desk fallback, with nDisplay's
    view origin as its listener and exactly one `CLUSTER REHEARSAL` line. The secondary must be
    inert, with no `DESK FALLBACK` line.

**The probe and the command line.** The probe's engine sets no machine settings. It uses those
of the host project (`test/BwaTestHost/Config/DefaultGame.ini`: the offline sink, and a layout
file that does not exist) and the `-Bwa` switches that the runner puts on each command line.
`-BwaLayout=` names the real layout, a file with a space in its name. So a probe that reports
`channels=4` has read the ini in a game process and has read an override that needed quotes.
The runner quotes it as `-BwaLayout="a b"` on one node and as `"-BwaLayout=a b"` on the other,
and requires `layout='probe layout.json' [command line]` in the settings line of both.
`-DPROBE_EXTRA_ARGS=-BwaLayout=other.json` is the way to see that fail: the plugin refuses the
contradiction and no engine starts. In PowerShell, put that whole argument in quotes:
PowerShell cuts an unquoted argument that starts with `-` at the period. The probe refuses to
start an engine whose settings in effect could open a real device.

`test/run_unreal_tests.cmake` stages the project, builds it, runs `UnrealEditor-Cmd` with
`-NullRHI -nosound`, and judges the run from the automation report with a floor on the test
count. The automation run is an editor process, where the plugin leaves Unreal's audio alone, so
the runner passes the switch. `-DPACKAGE=ON` also cooks and stages the game and runs the staged
executable without `-nosound`, to check that the DLL, a loose layout and a loose clip are found
there and that Unreal's audio stays off. `-DPLUGINS_FROM=<dir>` takes the two plugin folders from
another place than this repository: see [Distribution](#distribution).

A launch that runs into its timeout fails the run, and it is stopped together with the editor
behind it. CMake stops only the `cmd.exe` it started, so `test/stop_scratch_processes.ps1` stops
the rest: each `UnrealEditor-Cmd.exe` whose command line names the scratch project folder, with
its child processes. No other Unreal process can match, an editor open on your own project
included. The runner does the same at the start of a run, for a run that was ended from outside.
Do not point `-DPROJECT_DIR` at a project you work in. `-DAUTOMATION_TIMEOUT=<s>` (1500) and
`-DCLUSTER_TIMEOUT=<s>` (600) set the two timeouts.

The suite uses the **manual sink** and pumps blocks itself (`bwa_render_block`). Audio time moves
only when a test renders, and world time only when a test ticks, so "a clip shorter than a frame
fires `OnFinished` exactly once" is decided by construction, and a scheduled onset is checked on
the sample in the rendered output. Two tests run the **null sink** instead, for the real audio
thread, and wait in wall time. The occlusion test waits in wall time too: the acoustics sim is the
engine's own thread.

## Distribution

The release zip is the distribution. `tools/unreal/pack.ps1` builds it:

```
powershell -File tools\unreal\pack.ps1 -WindowsFrom build
```

`-WindowsFrom` is a folder that holds a built engine: a build tree, a Windows release zip, or the
CI pack input. Without it the script packs the three files already staged into the plugin, which
are the last configuration built and can be Debug. The script:

- stages both plugin folders into `build/unreal/plugins`, without build output;
- loads the DLL, reads its version, and stops when the header does not have the same one;
- stamps the version into both staged `.uplugin` files. The committed `VersionName` is a
  placeholder for a checkout;
- writes the `.gitignore` files a consumer's repository needs, the licenses and `DIST.txt`;
- removes the regions of this README that the `<!-- dev -->` markers enclose, and rewrites every
  reference to a repository doc into a permalink;
- writes `dist/unreal/bw_audio-unreal-<version>.zip` and checks the archive's contents.

To check that the zip is complete, run the suite against the staged tree and not the repository:

```
cmake -DUNREAL_ROOT=<UE install> -DREPO=<repo> -DPROJECT_DIR=<scratch> -DMIN_TESTS=82 -DPLUGINS_FROM=<repo>/build/unreal/plugins -P bindings/unreal/test/run_unreal_tests.cmake
```

CI packs the zip on every run and attaches it to the release on a tag. On a tag it also pushes the
staged tree to the `unreal` branch and tags that commit `unreal/v<version>`. **CI does not compile
the plugins**: a hosted runner has no Unreal Engine. The suite above, on a machine that has one, is
the only compile check, so run it before a release tag.
<!-- /dev -->

## API surface

- `UBwaSettings`: the project's settings, with the machine settings in `Machine`
  (`FBwaMachineSettings`). `FBwaEffectiveSettings::Resolve` is the precedence rule as a pure
  function, and `FBwaCommandLine::Parse` reads the `-Bwa` switches.
- `ABwaEngine`: lifecycle (`StartNow`, `IsReady`, `IsDecided`, `OwnsAudio`,
  `IsClusterFramePending`), the settings in effect (`GetSettings`,
  `GetMachineSettingsInEffect`, `GetActiveProfile`), the mix (`SetMasterGain`,
  `SetPaused`, groups, `StopAll`), assets (`Preload`, `GetClipFrames`), readback (`GetBusLevels`,
  `GetSpeakerPositionsWorld`, `GetHealth`, `GetTrackerStatus`), the clock (`GetDspTimeFrames`,
  `TryDspTimeFramesForHostTime`, `DspTimeFramesAtPlatformSeconds`), the scene (`SceneSetGround`,
  materials, dynamic meshes), and `ApplyLiveSettings` / `ApplySituation` for the rendering knobs.
- `UBwaSourceComponent`: everything common to a voice. `UBwaEmitterComponent` adds `Play`,
  `PlayAt`, `PlayAtHostTime`, `PlayLoop`, `StopAt`, `Queue`, seek, the play region and pitch.
  `UBwaPushEmitterComponent` adds `Push`, `GetPushSpace` and `PushEnd`.
- `UBwaAmbisonicBedComponent`: the bed's play forms, region, pause, gain and orientation.
- `UBwaStatics`: device lists, `IsDevicePresent`, the host clock, path resolution.
- `FBwaCluster` and `IBwaClusterProvider`: ownership and the cluster's frame.

The live rendering knobs (panner, spread mode, max-rE and the rest) are properties. Edit them in
the Details panel while playing, or set them from code and call `ApplyLiveSettings`. There is not
one setter per knob.
