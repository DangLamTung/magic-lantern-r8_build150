========
eislog
========

EIS timer logger for Canon EOS R8 1.5.0.

:Author: qemu-r8 project
:License: GPL
:Summary: Log Canon's EIS sync timers to the card

Hooks the real Canon ``EISSyncTimer0CBR`` (``0xE0A0E2F6``) and
``EISSyncTimer1CBR`` (``0xE0A0E4B8``) HPTimer callbacks with an MMU/trampoline
hook installed at module init.  On each callback it records:

* raw 20-bit DIGIC timer (extended, relative to log start),
* timer id (0/1), EIS phase (``0x502C+0x74`` = ``0x50A0``),
* slice value written by EIS to shmem ``0xD9005068``,
* a gyro snapshot (``0xD9005000 +0x44/48/4C``).

Menu
----

In the Debug menu:

* ``EIS log: start`` - clear RAM ring and start capturing callbacks.
* ``EIS log: stop & dump`` - write ``ML/LOGS/EISLOG.CSV`` and ``EISLOG.LOG``.

Notes
-----

No FIO runs in the hook/ISR; all data stays in RAM until the dump.  The hook
does not enable Digital IS: it only observes Canon's EIS timers; if Digital IS
is off, Canon may never call them (0 rows).

This is a capture/logger tool.  Phase->frame mapping and sidecar generation are
still being worked out; the raw rows are the input for that.
