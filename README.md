git submodule update --init --recursive

cmake -B build -G "Visual Studio 17 2022" -A x64

cmake --build build --config Release
## Latency

Settings live in `%APPDATA%\VSTHost\config.json`. Defaults give the lowest latency;
the window title shows the estimated latency (plug-ins + device).

| Key | Default | Meaning |
|---|---|---|
| `pluginAsyncBlocks` | `0` | `0`: plug-ins run on the audio thread. `N > 0`: they run on a worker thread behind `N` host blocks of FIFO (more tolerant of bursty plug-ins, adds `N` blocks of latency). |
| `pluginMaxSampleRate` | `0` | `0`: plug-ins run at the host rate. e.g. `48000`: plug-ins are capped at that rate and the host resamples around them. |

When the device and the engine use the same sample rate and block size the audio
goes straight through the graph without resampler FIFOs.

## Voicemeeter callback mode

`Edit > Voicemeeter callback mode` runs the host as an *input insert* inside
Voicemeeter (Remote API audio callback, `VoicemeeterRemote64.dll`) instead of using
an audio device and a virtual cable. The host's plug-in chain processes the chosen
hardware input strip(s) in place, so the only added latency is the chain itself.

- The engine follows Voicemeeter's sample rate and frame size; the audio device is
  closed while the mode is on. Voicemeeter must be running and the mic must be set
  as a hardware input there (use a WDM/KS driver, not MME).
- `Voicemeeter input strip` picks the primary strip (its graph is the normal session,
  `last-session.json`). `Also process strips` adds more strips; each one has its own
  graph (plug-ins are stateful) saved in `session-strip<N>.json`. `Strip shown in
  editor` switches which graph the editor shows.
- The plug-in chain does not run on Voicemeeter's audio thread: the callback only
  copies audio and each strip is processed on its own thread, `voicemeeterBufferFrames`
  frames behind (default 3, i.e. 3 x frame time of extra latency). A slow chain
  therefore cannot make Voicemeeter itself stutter; if it is too slow only the
  processed strip glitches (shown as `GLITCH n` in the title bar, next to the
  DSP time per frame). To reduce glitches: raise `voicemeeterBufferFrames`, or lower
  Voicemeeter's sample rate (the chain costs about half at 48 kHz instead of 96 kHz).
  `0` processes inside Voicemeeter's thread (lowest latency, needs a light chain).

## Sessions and crash handling

- The session is autosaved every 15 s and before a plug-in editor opens; the previous
  file is kept in `session-backups/` (newest 15). Plug-in settings of a plug-in that
  failed to load are preserved. Nothing is written until the startup restore finished.
- A crash writes a symbolised stack trace to `%APPDATA%\VSTHost\crash.log`.
- `patches/juce-vst2-unwritable-host-string.patch` is applied to the JUCE submodule at
  configure time (some VST2 plug-ins pass an unwritable buffer, which crashed the host).

## Diagnostic tools (`tools/`)

`ClearProbe` (plug-in inspection / editor / timing), `EngineProbe` (runs the real
engine and graph from a wav), `VmProbe` (Voicemeeter bridge) and `StackDump` (stacks
of a hung process). Environment overrides: `VSTHOST_RECORD=1` records the device
input/output to wav, `VSTHOST_PLUGIN_ASYNC`, `VSTHOST_PLUGIN_RATE`, `VSTHOST_INPUT_MODE`.
