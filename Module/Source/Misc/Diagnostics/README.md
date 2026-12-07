# Misc/Diagnostics

Galactic Conquest research and crash-diagnosis tools. Nothing in gameplay depends on them: each is either crash-report output or switched on by a `GC_*` env var and a no-op otherwise. Headers live in `Public/Misc/Diagnostics/`.

- `CrashDisasm.cpp` — Disassembles around the crash address for the Sentry crash log. `GC_DUMP_IMAGE=1` also dumps the image; called from `Core/Sentry.cpp` on every crash.
- `EntityCreateTrace.cpp` — Lock-free ring of the last 64 entity creates (type and asset name), printed in the crash log. `GC_ENTITY_CREATE_LOG=1` also logs each create; recorded from `Core/Console.cpp`'s entity-factory hook.
- `AntTreeTrace.cpp` — ANT tree id and registry lookup hooks for the EraLock crash research. Installs nothing unless `GC_ANT_TREE_LOG`, `GC_ANT_FALLBACK`, or `GC_ANT_SECOND_BANK` is `1`; its summary goes to the crash log.
- `AbilityWatch.cpp` — Watches ability assets and levels for star card research (`GC_ABILITY_WATCH`, `GC_ABILITY_LEVEL_PROBE`, `GC_ABILITY_WATCH_GATE`). Polled from `UnlockCatalog::DumpAbilities` (Lua `player:DumpAbilities()`).
- `TickStats.cpp` — Per-section server and client tick timings, per-hook totals for the GC hooks (`ProbeScope`), each frame gap of 300 ms or more, and every running thread sampled every 20 ms with the share that is inside Kyber.dll (frame-thread stacks separately while a frame is over 100 ms late). `GC_TICK_STATS=1` turns it on; the hooks in `Core/Client.cpp` and `Core/Server.cpp` cost one flag check otherwise.
- `LoadoutProbe.cpp` — Star card loadout research (`GC_LOADOUT_PROBE=1`): 20 s after boot it logs heap copies of the Assault slot key `c39CB4F82_as` and guard-page watches them; `GC_LOADOUT_DUMP=1` also writes the whole decrypted exe image (in-memory layout, RVA = file offset) to `Logs\exe-full.bin` for offline disassembly. Polled from `Core/Client.cpp`.
