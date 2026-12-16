# SU-1 Volume

System volume control for the SMSL SU-1 DAC on macOS.

The SU-1 has no volume control of its own, so macOS disables the volume keys and
always sends it a full-level signal. This driver adds an output called **SU-1**
with a normal macOS volume slider and mute, and plays it on the DAC.

- No window, no menu bar icon. The output appears and disappears with the DAC.
- About 2 ms of added latency, reported to macOS so that video stays in sync.
- Runs on the DAC's own clock: no resampling. At 100% the samples are unchanged.
- All SU-1 sample rates, 44.1 to 768 kHz.
- Starts at half volume and remembers the last setting.

Requires an Apple silicon Mac with macOS 14 or later.

> **Careful:** "SMSL USB AUDIO" stays in the list of outputs. It bypasses the
> volume control and plays at full level.

## How it works

```
apps -> Core Audio -> SU1Volume.driver -> shared memory -> su1-helper -> SU-1
                      (one memcpy)        (ring buffer)    (gain)
```

Core Audio plug-ins may not talk to other audio devices, so a small launchd
daemon, `su1-helper`, plays the audio. Both run as `_coreaudiod`.

The ring buffer is addressed by the DAC's own frame numbers: frame N written by
the plug-in is frame N played by the DAC. There is no queue that could drift.
The plug-in must be ahead of the DAC by its safety offset:

    2 x DAC buffer (32) + DAC safety offset (13) + margin (16) = 93 frames = 2.1 ms at 44.1 kHz

If the helper stops, the output stays and goes silent. It must not vanish:
macOS could then fall back to the raw DAC at full level.

## Build

Only the Xcode command line tools are needed.

| Command | |
|---|---|
| `make` | build `build/SU1Volume.driver` |
| `make test` | all tests, no hardware needed |
| `make sanitize` | the same under ASan, UBSan and TSan |
| `make coverage` | coverage report |
| `make test-hw` | timing on a real SU-1, plays digital silence |
| `make bench` | gain kernels: C, NEON and assembly |
| `make pkg` | installer package and the matching Homebrew cask |
