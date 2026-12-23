CLog3 curve test
================

TEST: shows where the recorded Canon Log 3 curve is made

:Author: ML_build_R8
:License: GPL
:Summary: Edits Canon's CLog3 gamma table to prove it shapes the recorded clip (EOS R8 1.5.0)

Menu ``Debug > CLog3 curve test``. Movie mode with Canon Log on. OFF puts
Canon's curve back; a restart does too.

* ``Clamp 1024`` and ``Clamp 768`` put a hard ceiling on the picture.
* ``CLog2 shape`` is an estimate of Canon Log 2 (black detail not verified).

What the camera uses at each moment is written to ``ML/LOGS/CLOGTRC.LOG``.
