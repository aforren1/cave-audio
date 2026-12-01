# bw_audio - Unreal Engine plugins (distribution branch)

This branch is machine-published by CI on every release tag. It holds the two Unreal plugins
WITH the native engine inside, which is deliberately not committed to `main`, so that a
project can take them from git:

```
git submodule add -b unreal https://github.com/aforren1/cave-audio.git Plugins/cave-audio
git -C Plugins/cave-audio checkout unreal/v<version>
```

- `BwAudio/`: the binding, a control client for the bw_audio spatial audio engine (a speaker
  array over ASIO, binaural headphones). Its `README.md` is the manual.
- `BwAudioNDisplay/`: makes it cluster-aware under nDisplay. Off until you enable it.

Both are source plugins for Windows x64, built and tested against Unreal Engine 5.8. The project
needs a C++ target. Source, issues and releases: https://github.com/aforren1/cave-audio (branch
`main`).
