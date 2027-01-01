OG probe
========

Developer probes for the EOS R8

:Author: qemu-r8 project
:License: GPL
:Summary: Sensor, encoder and property dumps for R8 1.5.0 development

Writes ``ML/LOGS/OGPROBE.LOG``. Most entries only read. Three do not:
``CRX algsmgr probe`` runs one encode, ``CRX MLV writer selftest`` writes a test
clip to ``ML/LOGS``, and ``Prop write test`` changes a Canon
setting and puts it back. Not needed for normal use.
