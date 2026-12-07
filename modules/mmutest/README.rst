MMU pool test
=============

Phase-1 verification for the dynamic multi-page MMU pool: remaps three 64 kB
ROM pages in three different 1 MB sections through mmu_reserve_pages_for_patches()
and mmu_remap_rom_page(), with old == new so no Canon data changes, then restores
them with unpatch_memory(). Writes ML/LOGS/MMUTEST.LOG.

:Author: qemu-r8 project
:License: GPL
:Summary: Verify the runtime MMU page pool (3 pages, 3 sections)
