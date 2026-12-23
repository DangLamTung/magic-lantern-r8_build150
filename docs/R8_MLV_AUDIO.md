# Sound in MLV on the EOS R8 (1.5.0)

**Status: experimental, never run on a camera.** Off by default (`raw.audio = 0`). The code is
based on the disassembly of the 1.5.0 ROM and on logs of Canon's own H.264 recording. QEMU
does not emulate the audio hardware.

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

`SoundDev_SetRecParam` takes 0x90 bytes: movie sync at +8, mute at +0x14, then two streams of
0x34 bytes at +0x28 (enable, rate, bits, channels, endian, -, kind, codec offset, context,
start / data / stop / buffer-full callback). Kind 1 is PCM, 0 AAC, 4 not used. Data and stop
callbacks get a block with the total at +4 and two pieces at +0xD4 (address, size, address,
size), the second one if the ring wraps.

### When there is no sound

Canon asserts if these functions are called in the wrong state, so `r8_audio_check()` looks
first. If it finds a problem, the video is recorded without sound, and the reason is shown on
the screen and in the clip log. Sound needs:

- the Canon device in state 4 ("recording device on"). That is the case in movie standby while
  the level meter runs, so **Sound recording must be on in the Canon menu**;
- no H.264 recording or proxy, no USB camera or streaming mode;
- Pre-record, Rec trigger and Card Spanning off.

## In the file

- `MLVI.audioClass = 1`, `audioFrameCount` per chunk; `WAVI` in the first chunk.
- `AUDF` blocks of 96256 bytes: header, 232 bytes of `frameSpace`, 96000 bytes of samples
  (0.5 s). The size is a multiple of 512, so the video writes stay aligned. It never changes,
  because `mlv_dump` computes the place in the WAV file as *block number x size*. The last
  block is filled up with silence.
- Lost sound (card stalled for about 9 s or longer) is replaced by the same amount of silence.
- 192 KB/s in addition to the video.

### Sync

MLV App uses the time of the first `AUDF` and the first `VIDF` block and then plays both
without looking at the time again. The first `AUDF` gets the time of its first sample, computed
from the position of the DMA. If that disagrees with the callback, the callback time is used
(a few ms less exact); the log says which.

- `VIDF` time is the vsync at which mlv_lite takes the frame, not the middle of its exposure, and
  the delay of microphone and converter is not known. **Expect a constant offset, to be measured
  with a clap.**
- Frames lost in CRX clips shift everything after them in programs that ignore frame numbers.

## Not known

1. Whether Canon delivers sound while LiveView runs in ML's raw mode.
2. Byte order. Canon's factory test and USB camera both use the setting we use (0). The log says
   what the samples look like.
3. The constant offset between sound and picture.
4. What happens when PLAY or the power switch is used during a clip. Canon asserts when playback
   takes the audio device while it records. **Stop the clip first.**
5. Whether the extra writes cost recording time in modes near the limit of the card.

## Test on the camera

Copy `autoexec.bin`, `R8_150.sym` and `mlv_lite.mo` from the same build. Canon menu: Sound
recording = Manual, level near the middle. Start with 1920x1080 at 25p. Remove the battery if the
camera hangs, then send `ASSERT*.LOG` / `CRASH*.LOG` and stop testing.

1. **Standby.** Turn *Sound in MLV* on. There must be no "No sound now" line under it.
2. **Short clip**, 5 s, speak. Then a normal Canon MP4 of 5 s: its sound must still work.
3. **Clap**, 20 s: clap hands in the picture at the start and at the end.
4. **Long clip**, 3 min in a light mode, with a clap at the start and at the end (drift).
5. **Channels:** external stereo microphone or a finger on one side, left then right.
6. **Refusal:** Canon Sound recording = Disable. The clip must record without sound, with a message.
7. **Off:** *Sound in MLV* OFF, one clip: same as before.

Send the MLV of tests 2 and 3, `ML/LOGS/<clip>.LOG` of all of them, `ML/LOGS/RAWREC.LOG` and any
`ASSERT` / `CRASH` log.

```
mlv_dump --dng -o clip_ M23-1200.MLV     # also writes the WAV file
ffprobe clip.wav                         # 48000 Hz, stereo, s16
```

Good: measured rate 47,990 ... 48,010 Hz; late, queue full, bad, jumps = 0; peak > 0 on both
channels; byte order little-endian; both claps off by the same time.

For the offset, count the frame in which the hands meet, compare with the peak in the WAV file:

    offset = (AUDF time of block 0 + peak in the WAV) - VIDF time of that frame

## Host tests

`tools/host_tests/test_r8_audio.c` (ring, lost sound, blocks, timing; can write a small MLV) and
`test_r8_audio_calls.c` (order of the calls against a model of Canon's state table).
