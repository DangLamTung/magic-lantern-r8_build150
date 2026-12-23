# Autofocus in Open Gate

EOS R8 firmware 1.5.0 only. Two changes in `ogate` that affect autofocus (AF).
Both come from reading and running the ROM code. **Neither has been tested on
the camera yet.**

## 1. AF averages 3 frames, like stock 4K

Canon's AF averages up to N dual-pixel AF frames per measurement. N comes from
the table at `0xE1C0D2F0`, indexed by the AF capture mode:

| | AF capture mode | Frames | Row samples in a standard AF window |
|---|---|---|---|
| Stock 4K 24/25/30p | 5 | 3 | 432 |
| Stock 4K 50/60p | 4 | 3 | 288 |
| Open Gate before | 6 | 1 | 88 |
| Open Gate now | 6 | 3 | 264 |

Fewer samples mean more noise in the focus measurement: about 2.2 times stock
4K 25p before, about 1.3 times now (estimated from the sample counts). This is
the likely cause of focus hunting in Open Gate, but that is not proven.

`ogate` changes the mode 6 entry (`0xE1C0D308`) when it switches the sensor to
3:2 and puts it back when Open Gate is disabled. Canon also uses mode 6 without
Open Gate, so the entry is not changed at other times.

Setting: *Movie > Open Gate > Options > AF averaging*, 3 frames by default. Set
it before enabling Open Gate. Three frames at 25p cover 120 ms, so AF may lag on
fast subjects; 2 frames is the compromise. The old slot 6 variant under
*Experimental* keeps Canon's AF mode and is not affected.

If this patch fails, Open Gate still switches on and AF works as before.
`ML/LOGS/OGATE.LOG` has a line `afadd apply ... frames=3`.

## 2. The R6 face/AF canvas patch is removed

Canon converts face and eye positions from a 640x360 image to sensor rows
through a 640x426 canvas. `ogate` changed that to 640x459, a value from the R6
port. The right height is 360 x full rows / rows in the face image:

| | Rows in face image | Full rows | Right height |
|---|---|---|---|
| R6 Open Gate | 2886 | 3648 | 455 |
| R8 Open Gate | 3374 | 4000 | 427 |

So Canon's own 426 is right for the R8. Running Canon's converter
(`0xE066D770`) with both canvases gives an error of up to 3 sensor rows with
426, and up to about 128 rows with 459, growing toward the top and bottom of
the frame. This assumes that the face image comes from the 3374-row record that
`ogate` centres, as on the R6.

The centre of the frame is hardly affected, so this does not explain hunting
there.

## Testing

Open Gate 10-bit 25p, tripod, dim light, low-contrast static subject, one AF
point in the centre, Movie Servo AF, 20 s per clip:

1. AF averaging OFF. 2. 3 frames. 3. OFF. 4. Stock 4K 25p.

Disable Open Gate, change the setting and enable it again between clips. If 1
and 3 hunt and 2 is close to 4, averaging was the cause.

For the canvas, film a small face with eye detection in the centre, then near
the top of the frame, and compare with stock 4K.
