# Realm memory diagnostics (phase 1)

Pair this Playerbots branch with the Classic core feature/memory-stability-diagnostics branch.
The two branches start from the currently deployed revisions; they do not include the
experimental autonomous dungeon behavior.

## Runtime
- `.rndbot mem` prints core live object counts, Linux process memory, allocator
  counters and MMAP tile payload/residency stats. Existing cache counters are retained.
- `memory-health.csv` in LogsDir is sampled once per 60 seconds, starting when the
  random-bot manager first updates. A new process starts a new file (archive before
  restart if historical samples are needed). Existing memory.csv is unchanged except
  that core object counts are now populated with the paired Classic core.
- `unix_s` = epoch seconds; `uptime_ms` = process-relative milliseconds.
  RSS fields are KiB; allocator and tile payload fields are bytes.
- Negative values mean unavailable. Linux allocator statistics use mallinfo2 when
  glibc >= 2.33; older/non-glibc builds retain the /proc/self/status readings but
  don't report allocator statistics. Allocator stats are not a complete heap census.
- `mmap_no_terrain_tiles` counts resident navmesh tiles for which no GridMap currently
  exists for the same map and coordinates. This is **diagnostic**, not a proof of
  a leak or permission to evict. It also includes legitimately preloaded tiles.
  Tile bytes are the actual Detour payload sizes, not total navmesh/query/model
  allocation overhead or VMAP geometry.
- Tile and terrain updates are recorded on their existing successful load/unload
  paths. The diagnostic ledger has its own lock and never reads the live Detour
  containers during a sample. Counters are process lifetime object counts, not
  just entities visible to the player.

## Validation
From the core repo:
```sh
g++ -std=c++17 -pthread -I src/game tests/realm_memory_ledger_test.cpp -o /tmp/realm_memory_ledger_test
/tmp/realm_memory_ledger_test
g++ -std=c++17 -I src/game tests/mmap_payload_reader_test.cpp -o /tmp/mmap_payload_reader_test
/tmp/mmap_payload_reader_test
```
From the Playerbots repo:
```sh
g++ -std=c++17 -I . tests/linux_memory_sample_test.cpp -o /tmp/linux_memory_sample_test
/tmp/linux_memory_sample_test
```

After the paired server is built, confirm .rndbot mem returns nonzero generic
creature/gameobject/grid counts on a populated realm and that mmap_tiles matches
the existing engine mmapTiles count (allowing transient concurrent load/unload).
Run the same 500-bot overnight workload and compare slopes for anonymous memory,
allocator fields, tile bytes, no-terrain bytes and live objects. Do not enable
eviction or call .rndbot clean map as part of this experiment.

The core changes harden outer navigation file reads and free buffers on failed
loads; they are not a comprehensive validator of malformed Detour internals.
No bot behavior, cache eviction, DB schema, or server settings are changed.
