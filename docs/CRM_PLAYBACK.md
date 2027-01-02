# CRM playback, module `crmplay`

**Playback > RAW clips** in Magic Lantern's menu shows thumbnails of all CRM and MLV clips in the current folder, newest first. The
module leaves live view for it and comes back afterwards, because Magic Lantern's menu does not open in the playback screen.

* Clips: arrows or dial choose, SET plays, MENU goes back to live view. After 3 minutes without a button it closes by itself.
* While a clip plays: SET pauses, left/right change the clip, MENU goes back to the clips, PLAY or half shutter to live view.
* Clips play in real time. Frames are left out when drawing is too slow: about 33 fps for 1920x1080, 16 fps for 5120x2880 and 12 fps
  for 6016x3400. While a clip plays, odd and even lines are drawn in turn; a pause shows the whole picture.
* No sound. The colours use the white balance stored in the first frame. Clips recorded before Magic Lantern stored the
  camera's white balance, and MLV clips, get a guess (grey world).
* Clips longer than one file are separate files and play one by one.
* CRX MLV clips are listed and read, but lossless frames need Canon's photo decoder, which resets the camera when it is
  used here. The module refuses them.
* 14-bit or 10-bit CRM, several tiles and the widths 1624, 3936, 6188 and 6192 are refused.

After a clip the top line shows the frame rate and the time per frame for reading, decoding and drawing.

## How it works

Canon's own player cannot open these clips: the develop step (`LVRAWPB`, 0xE0959BE4 and following) is empty in firmware 1.5.0.
The module calls Canon's hardware CRX decoder (0xE0A2D4CC) instead and draws the Bayer picture into Magic Lantern's screen layer.
Video power (0xE05B7608 and 0xE05B77B0) has to be on around it, without it the camera resets. Every frame header is checked first,
because Canon's code stops the camera at a wrong one. After a decoder timeout the buffers are kept and playback is off until a restart.

## Lossless clips, not solved

Lossless frames go to the photo decoder (registers 0xD2720000 and 0xD2722000). Two tries on the camera, live view off, both ended in a
silent reset at the first frame, without a crash file:

* As Canon's photo code calls it: 0xE0A2D4CC, with the clip width in the table at manager + 0x64, so decoder id 4 is chosen.
* The same between 0xE05B7608(1, 1, 0) and 0xE05B77B0(0), so with the memory shared with the video encoder and decoder switched on.

Ruled out as the cause: the bus gate 0x621C was already 1 and the decoder mode at manager + 0x30 was already 0x1001. In the emulator the
register values fit the clips and no assert is reached.
