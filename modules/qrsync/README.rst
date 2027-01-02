QR time sync
============

Sets clock and time code from the GoPro Labs time QR code

:Author: xiaopeng12138
:License: GPL, quirc by Daniel Beer is ISC (see quirc/LICENSE)
:Summary: Sets the clock and the free run time code of the EOS R8 (1.5.0) from the running QR code of GoPro Labs

Open https://gopro.github.io/labs/control/precisiontime/ on a phone, choose ``Movie > QR time sync > Scan``
and point the camera at the code. The camera reads several codes, then sets its clock and switches Canon's
time code to ``Free run``.

- Works in live view at 24, 25 and 30p, not while recording and not with RAW video or Open Gate on.
  REC cancels a scan.
- Canon restarts the free run time code from its clock, which has whole seconds only, after a power cycle.
  Scan again after switching the camera on.
- Drop frame follows Canon's own menu. Without it, 23.98, 29.97 and 59.94p show clock time / 1.001, as on GoPro cameras.
- Results are in ``ML/LOGS/QRSYNC.LOG``. ``Trim`` corrects a constant difference to other cameras.
