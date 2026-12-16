# DAC Volume

System volume control for USB DACs on macOS.

Many USB DACs have no volume control of their own. macOS then disables the
volume keys and always sends a full-level signal. This driver adds a second
output for each such DAC, named for example **SMSL USB AUDIO – Volume**, with
a normal macOS volume slider and mute.

- No window, no menu bar icon. Choose the output in the Sound menu as usual.
- The output appears and disappears with the DAC.
- About 2 ms of added latency, reported to macOS so that video stays in sync.
- No clicks when you pause: many DACs click whenever their stream starts or
  stops, so after the first sound the stream goes on with silence.
- Runs on the DAC's own clock: no resampling. At 100% the samples are unchanged.
- All sample rates of the DAC, up to 768 kHz.
- A new DAC starts at half volume. Each DAC remembers its own setting, whatever
  USB port it is plugged into.

Requires an Apple silicon Mac with macOS 14 or later.

> **Careful:** the original output of the DAC stays in the list. It bypasses the
> volume control and plays at full level.

## Install

```
brew install --cask alexbabintsev/tap/dac-volume
```

Then choose the output whose name ends in "– Volume". Turn your amplifier down
first. Installing asks for your password and restarts Core Audio, so sound stops
for a moment.

The package is not signed with an Apple Developer ID.

To remove it: `brew uninstall --cask dac-volume`

## Which DACs

USB devices with exactly one stereo output stream and no volume control that
macOS could use. DACs that already work with the volume keys are left alone, and
so are multichannel interfaces. Up to 8 DACs at a time; identical ones are
numbered.

Tested on real hardware with an SMSL SU-1. Other DACs are covered only by
simulated tests so far.

## How it works

```
apps -> Core Audio -> DACVolume.driver -> shared memory -> dac-volume-helper -> DAC
                      (one memcpy)        (ring buffer)    (gain)
```

Core Audio plug-ins may not talk to other audio devices, so a small launchd
daemon, `dac-volume-helper`, finds the DACs and plays the audio. Both run as
`_coreaudiod`. Every DAC has its own ring buffer.

The ring buffer is addressed by the DAC's own frame numbers: frame N written by
the plug-in is frame N played by the DAC. There is no queue that could drift.
The plug-in must be ahead of the DAC by its safety offset. For the SU-1:

    2 x DAC buffer (32) + DAC safety offset (13) + margin (16) = 93 frames = 2.1 ms at 44.1 kHz

While nothing plays, the DAC gets silence in larger blocks, about 40 wake-ups per
second, and the Mac may still go to sleep.

If the helper stops, the output stays and goes silent. It must not vanish:
macOS could then fall back to the raw DAC at full level.

## Build

Only the Xcode command line tools are needed.

| Command | |
|---|---|
| `make` | build `build/DACVolume.driver` |
| `make test` | all tests, no hardware needed |
| `make sanitize` | the same under ASan, UBSan and TSan |
| `make coverage` | coverage report |
| `make test-hw` | timing on the first suitable DAC, plays digital silence |
| `make bench` | gain kernels: C, NEON and assembly |
| `make pkg` | installer package and the matching Homebrew cask |

## License

[MIT](LICENSE)
