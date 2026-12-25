Film Shelf
==========

Film simulation, Colour Wheel and white balance shift

:Author: port for EOS R8; GUI layer from XPan-Digital-Canon-6D
:License: GPL
:Summary: Film looks through User Def 1, with an on-camera colour wheel (EOS R8 1.5.0)

Menu ``Film``. Film Sim shows the recipes in ``ML/FILM``; SET applies one to
User Def 1, so back that up first. In the Colour Wheel, INFO changes the panel
(wheel, tone, FX, slots), PLAY saves and MENU closes.

Grain + Halation needs the separate ``yuvhook`` module, which is not in this
repository. Without it the setting does nothing.

See ``docs/FILM_SIMULATION.md``.
