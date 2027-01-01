# MIDI playback on Nintendo DS

The Windows editor imports MIDI into a sequence and maps the channels to your instrument bank. Export the project again with the updated editor and runtime to hear the new mix. This affects DS playback. The editor preview uses a separate mixer.

Projects saved before this change can still open. If a project lost the original MIDI controller data when it was saved, reimport the original MIDI to recover those events. Recheck channel mappings and any sequence edits before replacing an old sequence.

## What the exporter does

- The importer saves channel programs and modulation, volume, pan, expression and room controls. MIDI volume (CC7) uses 100 as unity and expression (CC11) uses 127. Pan (CC10) defaults to center. Controllers on separate tracks apply to the same MIDI channel.
- The [DS exporter](../src/platform/nds/nds_music.h) combines those controls with the existing velocity and per-sequence level. It eases loud notes and attacks within 22 ms of each other by up to 5 dB. Pitch bend events remain separate.
- GM and SF2 regions with a known program get a short attack and an instrument release when the sample has the default 250 ms setting. Set a different release to override it. The two string ensembles use a 42 ms attack and a moving RMS estimate to reduce swells. Their repeating region uses a fixed gain.
- Each region gets the average CC91 send of its notes. With no CC91, the send defaults to 32 out of 127. Set CC91 to zero across all notes on a region for dry playback. Reflections at 19, 32, 46, 68 and 92 ms are baked into the region at its base pitch. Their timing varies with playback pitch. This avoids using a capture unit or reserving a hardware channel.
- A loop can gain a short lead-in and extra complete periods for word alignment. If alignment alone would add over half a second, the original PCM is retained instead. Regions shared with SFX skip sample processing.

## What the runtime does

The [ARM9 sequencer](../nds_runtime/source/audio.c) schedules playback on the 16 ARM7 sound channels. Held notes can fade over six frames. Higher controller values take effect on the next attack, so a sustained voice cannot jump back up. Pan is sampled at note start. Authored decay stops at its sustain level, and quadratic release starts at the current volume. Short notes get shorter tails. If music needs a voice, the quietest releasing note gives way first. Music loop boundaries leave looping SFX alone.

## Regression test

Compile [the fixture](../tests/nds_music.cpp) as a standalone C++17 program with assertions enabled. It uses synthetic tones and requires no external music. Running it with no arguments checks shaping, pan, expression, attack balance, loop alignment, pitch bend and SFX isolation.

For a cartridge test, pass the executable a scratch directory containing an empty include folder. It generates include/mapdata.h there. Compile [the test entry point](../tests/nds_music_main.c) and nds_runtime/source/audio.c using the DS toolchain, with that scratch include directory before nds_runtime/include. Link against libnds and use the standard ARM7. Keep the test export separate from the runtime's project map.

Listen for a held 440 Hz tone biased left, a smooth drop near 1.5 seconds and a short chord at 3 seconds. A quieter 220 Hz looping effect should continue across the 4-second music restart and disappear at 4.5 seconds.
