# Sound in MLV on the EOS R8 (1.5.0)

**Status: experimental, no clip with sound yet.** Off by default (`raw.audio = 0`).

- First try on the camera (2026-12-24, five clips): every clip was recorded without sound, with the message
  "Canon audio stream busy". The module read the state of Canon's audio stream at the wrong place: the state object is
  at +8 of the context at `0xFC80` (`0xE02C9634`), +4 holds the task. Fixed, not tried on the camera again.
- The rest of the code is based on the disassembly of the ROM and on logs of Canon's own H.264 recording. QEMU does not
  emulate the audio hardware.

Menu: *Movie > RAW setting > Sound in MLV*. Records 48 kHz, 16-bit, stereo PCM.

## How it works

Canon records movie sound into a ring buffer in RAM (1,922,048 bytes, 10 s) and calls back
every half second with the address of the new part. mlv_lite uses the same functions, in the
order of Canon's factory recording test, which also records PCM (`0xE0167F38`, `0xE0168054`):

| Step | Function | Address |
|---|---|---|
| take the device | `SoundDev_SetAudioInit(1, hdmi, sync, format)` | `0xE080D1F6` |
| format, callbacks | `SoundDev_SetRecParam(param)` | `0xE080D952` |
| start the DMA | `SoundDev_SetMovieStart(2)` | `0xE080D316` |
| deliver from the next frame on | `SoundDev_SetInStart()` | `0xE080D432` |
| stop, rest comes in a callback | `SoundDev_SetMovieStop(3)` | `0xE080D356` |
| give the device back | `SoundDev_SetAudioEnd(4)` | `0xE080D396` |

Nothing patches ROM and no Canon variable is written. The callback only notes the address;
the writer task copies the sound and writes it between two groups of frames.

Canon asserts if these functions are called in the wrong state, so `r8_audio_check()` looks
first. If it finds a problem, the video is recorded without sound, and the reason is shown on
the screen and in the clip log. Sound needs:

- the audio device in state 4 (movie standby with the level meter), so **Sound recording must be on in the Canon menu**;
- the audio stream in state 0. It starts recording only from there (state table `0xE13C1B64`, event 5);
- no H.264 recording or proxy, no USB camera or streaming mode;
- Pre-record, Rec trigger and Card Spanning off.

## In the file

- `MLVI.audioClass = 1`, `audioFrameCount` per chunk; `WAVI` in the first chunk.
- `AUDF` blocks of 96256 bytes with 96000 bytes of samples (0.5 s). The size never changes, because `mlv_dump` computes
  the place in the WAV file as *block number x size*. The last block is filled up with silence, and sound lost while the
  card stalls (9 s or longer) becomes silence too.
- The first `AUDF` has the time of its first sample, from the position of the DMA. `VIDF` time is the vsync at which the
  frame is taken, so **expect a constant offset, to be measured with a clap.**

## Not known

- Whether Canon delivers sound while LiveView runs in ML's raw mode.
- Byte order: Canon's factory test and USB camera use the setting we use (0). The clip log says what the samples look like.
- What happens when PLAY or the power switch is used during a clip. Canon asserts when playback takes the audio device
  while it records. **Stop the clip first.**

## Test on the camera

1. 5 s clip, speak. Then a normal Canon MP4 of 5 s: its sound must still work.
2. 20 s with a clap in the picture at the start and at the end.
3. 3 min with a clap at the start and at the end (drift).

If the camera hangs, remove the battery and stop testing. Needed for the analysis: the clips, `ML/LOGS/<clip>.LOG` and any
`ASSERT*.LOG` / `CRASH*.LOG`. Good: measured rate 47,990 to 48,010 Hz; late, queue full, bad and jumps 0; peak above 0 on both channels.
