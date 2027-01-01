# Heat limit (EOS R8 1.5.0), module `heatlim`

*Movie > Heat limit* lets the housing get warmer than Canon allows, so a recording can run longer. The same row
shows the sensor closest to its limit and where the camera switches off, for example `45.6/48.6°C`.

The info bar shows that sensor's temperature, `45.6°`: orange from 5 °C before the switch-off, red from 2 °C, each with one message. It needs
*Global Draw* and *ML Info Bars*.

| Preset | Housing limit | After a restart |
| --- | --- | --- |
| Canon | Canon's | kept |
| +3 C, +6 C | 3 or 6 °C higher | kept |
| +10 C | 10 °C higher | back to Canon |

With a raised preset the housing gets hotter than Canon considers comfortable to touch. Use a tripod. More heat also means more image noise and wears
the battery faster. The menu refuses a lower limit while the camera is too hot for it, because it would switch off
at once. A script can still set it.

## How Canon limits the temperature

TemperatureSvc (ROM `0xE02F7BA4`) reads six sensors every 5 s. The structure is at `*(0x61DC)`, all values in 1/16 °C. The smaller reserve counts
(`0xE02FE26C`), and at 0 the status goes to 3 and Canon's shutdown starts (`0xE02FDF72`).

| Limit | Sensors 0 to 5 | Changed by the module |
| --- | --- | --- |
| `deviceLimit`, electronics | 97, 97, 97, 84.5, 68.25, 79.25 °C | no |
| `coverLimit`, housing | sensors 2 and 4 only: outside temperature + allowed rise | yes, in RAM |

The outside temperature is estimated once after power-on. Allowed rise: 24.4 and 18.8 °C for 4K at 50/60p, 24.9 and 22 °C for other movie modes.
At 24 °C outside, Canon stops a 4K 50p recording when sensor 2 reaches 48.6 °C or sensor 4 reaches 42.9 °C. In the test below it was sensor 2.

Canon's code has a switch that ignores the housing limit (`+0x74`), probably for *Auto pwr off temp.: High* of other models. On the R8 it is always set
to 0 (`0xE02F79F4`). The module does not use it, because it would remove the housing limit completely.

## Safety

- Canon's measurement, electronics limits and shutdown keep running.
- No sensor may get hotter than Canon's electronics limit allows.
- A raised housing limit ends at 60 °C and 10 °C below the electronics limit of that sensor. Where Canon's own limit is higher, Canon's counts.
- The limits are always calculated from Canon's numbers. If a value is unexpected, nothing is written.
- Nothing is written to flash or to Canon's settings. Without the module, everything is Canon's after a restart.

## Tested

- `tools/host_tests/test_heat_limit.c`, and Canon's ROM code in an emulator with each preset, at 10, 24 and 40 °C outside.
- On the camera: every preset up and back to Canon, live view, restart. The reserve that Canon calculates changed by exactly 3, 6 and 10 °C.
- On the camera, 24 °C outside, 6016x3400 50p 12-bit CRM Medium, dark scene, three clips with pauses of 3 and 2 minutes:

| Clip | Length | Sensor 2, housing | Sensor 3, hottest | End |
| --- | --- | --- | --- | --- |
| 1 | 8.8 min | 32.0 to 39.0 °C | 44.2 to 64.6 °C | by the test script |
| 2 | 12.8 min | 39.1 to 45.6 °C | 53.8 to 73.5 °C | by an earlier version of the module with a lower electronics limit |
| 3, this version, +10 C | 17.3 min | 45.7 to 50.6 °C | 65.8 to 79.6 °C | by the test script, 5 °C before Canon's electronics limit |

Clip 3 passed Canon's housing limit after 9.5 minutes and went on for 7.8 minutes. The housing was then 8 °C below the raised limit and gained 0.25 °C
a minute, sensor 3 gained 0.3 °C a minute. So the electronics limit can come first with +10 C. No frame was skipped in any clip.

- On the camera, limit on Canon: from a cool start (housing 27.5 °C) 33.6 minutes of 6016x3400 50p CRM Medium, ended by the test script 0.1 °C before the limit.
- On the camera, limit on Canon: Canon's own heat shutdown during a CRM Low clip at 48.6 °C housing. Live view stopped within 0.5 s, the camera was off about 9 s later.
  The clip was saved: header complete, 1812 frames, none bad.
- On the camera: the row with buttons up and down (decrease stops at Canon), and the temperature in the info bar beside the battery module.
- Not tested: a shutdown at a raised limit, +3 C and +6 C over a long recording, other modes, bright scenes, touch in the menu,
  and with real heat the orange and red warnings, their popups and the refusal of a lower limit.
