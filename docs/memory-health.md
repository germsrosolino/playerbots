# Realm memory diagnostics (phases 1 and 2)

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

## Allocator detail (phase 2)

The existing CSV columns retain their order. Six columns are appended to
`memory-health.csv` and exposed in `.rndbot mem`:

- `heap_free_chunks`: allocator-reported ordinary free chunks (`ordblks`).
- `heap_fastbin_chunks` and `heap_fastbin_bytes`: fastbin count and bytes
  (`smblks` and `fsmblks`); these are part of allocator free space, not extra
  bytes to add to the total.
- `heap_main_top_bytes`: glibc `keepcost`, main-arena top-chunk estimate.
  It is not the amount that a trim would release across all arenas.
- `heap_mmap_regions`: number of separately mmapped allocator regions (`hblks`).
- `heap_sample_us`: wall-clock duration of the mallinfo2 call, in microseconds.

On glibc Linux, `memory-allocator.log` contains a timestamped `malloc_info(0)`
XML fragment per sample, with per-arena bin ranges/counts/sizes, system bytes,
and address-space/heap totals, plus a footer containing return code and capture
duration in microseconds. Each fragment is a distinct XML document, framed by
comments for `unix_s`, `uptime_ms`, `result` and `duration_us`.
Archive this file before restarting, as for memory-health.csv.

The first snapshot is taken with the first health sample, then at approximately
ten-minute intervals. Set `Playerbots.AllocatorSnapshotIntervalSec = 0` in
the server config (mangosd.conf) to disable this additional capture on restart;
positive custom intervals have a 60-second minimum and are checked at the
one-minute health sampling cadence. Allocator snapshots acquire allocator locks
and walk free lists; capture time is logged so we can evaluate the cost. They are
not atomic across arenas or with process RSS, do not account for all thread-local
caches or page residency, and cannot prove how much memory is reclaimable.
No allocator tunables, trim calls, background cleanup or eviction are introduced.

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
g++ -std=c++17 -pthread -I . tests/linux_memory_sample_test.cpp -o /tmp/linux_memory_sample_test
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
