# GcCore

Galactic Conquest logic that does not touch the game: it builds and tests on its own, and Kyber.dll links it. Everything that reads game memory or installs hooks stays in `Source/Misc`.

Test: `bazel --output_user_root="C:\bz" test --config=release //GcCore:GcCoreTest` (from `Module`).

- `Public/GcCore/Wire.h`, `Source/Wire.cpp` — Parsers for the `GCR1|`, `GCS1|`, and `GCU1|` admin-chat lines the gc-conquest plugin sends.
- `Public/GcCore/KitIds.h`, `Source/KitIds.cpp` — Kit path matching and settings-id normalization used to pair GCR1 kits with spawn cards.
- `Public/GcCore/IoiProgression.h`, `Source/IoiProgression.cpp` — The IOI bot weapon table, trooper kit classes, and the per-team weapon tier decision.
- `Tests/Check.h`, `Tests/TestMain.cpp` — A minimal test registry and runner (no test framework is vendored).
- `Tests/*Test.cpp` — One suite per header above.
