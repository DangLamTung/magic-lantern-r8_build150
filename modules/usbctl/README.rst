USB control (developer tool)
============================

For development and tests only, not in the default build.
Update modules, read logs and start tests from a PC, without taking the card out.

:License: GPL
:Summary: Developer tool: USB control from a PC (EOS R8 1.5.0)

Adds one vendor command (0x9C01) to Canon's USB (PTP) command list. Files from the PC can only be
written below ``ML/``, are checked with a CRC-32 and the previous file is kept as ``.BAK``.

Restart: job 6 asks Canon for its own restart, about 8 s, also after a crash as long as USB answers.
Job 10 copies a short CRM clip on the card to a name Canon lists, never over a file.
Memory can only be read, and only in the ranges listed in ``usbctl.c``.
