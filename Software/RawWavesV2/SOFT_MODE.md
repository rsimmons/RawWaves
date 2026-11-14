# Soft tuner mode (experimental)

Inspired by Radio Music mk2's `tunerMode=1`. Instead of snapping to one station at a time,
the STATION knob + CV fade continuously between adjacent stations. Between two stations,
both play at once.

## Settings (SETTINGS.TXT)

```
tunerMode=1     # 0 = sharp (classic, default), 1 = soft
deadBand=0      # 0-90: % of the distance between stations where one station plays alone
fadeMode=0      # 0 = constant power (default), 1 = linear
pitchMode=0     # soft mode is ignored (falls back to sharp) when pitchMode=1
```

- **deadBand** splits evenly either side of each station. With `deadBand=40` a station plays
  alone within ±0.2 stations of its centre, and the fade happens over the middle 60%.
  `deadBand=0` means a station is only pure exactly on its centre.
- **fadeMode**: constant power keeps loudness even when fading between unrelated material.
  Linear suits correlated material (e.g. versions of the same loop), where constant power gives a ~3dB bump in the middle.
  Two loud files mixed at the midpoint can clip in either mode.

## Behaviour

- Every station loops and keeps "playing" in the background on its own clock, so tuning
  back to a station finds it where it would have been, like a radio. `crossfade`,
  `crossfadeTime`, `looping`, `loopMode` and `chanPotImmediate`/`chanCVImmediate` are ignored:
  the STATION position is always followed immediately.
- **RESET** (button or trigger) restarts every station's clock from the START position. The
  playing stations dip out and back in over a few ms. `startPotImmediate`/`startCVImmediate`
  make START changes do the same thing immediately.
- Bank changes work as normal and reload both voices.
- STATION pot and CV are summed, as in sharp mode. The position is averaged and low-pass
  filtered (15 ms time constant, `SOFT_SMOOTH_SECONDS` in Interface.h).

## How it works

Signal path per voice: `SDPlayPCM → AudioEffectFade → AudioGainRamp → mixer`. Sharp mode
leaves the ramps at unity, so it works as before.

`SoftTuner.h` (pure logic, unit tested in `test/soft_tuner_test.cpp`) turns the position into
a pair of stations and their gains. `AudioEngine::softUpdate` assigns the two players to those
stations. A player only changes file once its gain has ramped to zero. When the knob moves
smoothly that's always true already: the player is reassigned only after the knob has passed
its station, so the file change can't be heard. After a big jump (stepped CV), the player
fades out over one audio block (~3 ms) first. Changing pair needs the knob to move 0.02 stations
past the pair (`SOFT_PAIR_HYSTERESIS`), so a knob resting on a station doesn't make files reload over and over.

## Known risks / to test on hardware

- **SD latency on fast sweeps.** `SDPlayPCM::changeFileTo` opens the file with interrupts
  disabled (inherited code). If an open takes longer than an audio block, the station that's
  still playing may glitch. Worst case: sweeping fast across many stations, or big files on a
  slow or fragmented card. If it's a problem, the fix is to keep a bank's files open.
- **ADC noise** at 10 bits. Listen for wobble in the balance when the knob is still between
  stations. If needed, raise `SOFT_SMOOTH_SECONDS` or move to the 12-bit ADC.
- File formats: 44.1k/16-bit mono is the safest, since two streams play at all times.
