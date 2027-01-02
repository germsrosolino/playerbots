# Realm memory diagnostics (phases 1–3)

Pair this Playerbots branch with the Classic core feature/memory-stability-diagnostics branch.
The two branches start from the currently deployed revisions; they do not include the
experimental autonomous dungeon behavior.

## Runtime
- `.rndbot mem` prints core live object counts, current Linux process memory,
  cached allocator counters with age and source, and MMAP tile payload/residency
  stats. Existing cache counters are retained. It does not request another walk
  of glibc allocator arenas.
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
- `heap_sample_us`: wall-clock duration of the latest completed mallinfo2
  call, in microseconds. In phase 3 that value refers to the cached allocator
  sample, **not** the duration of the current CSV row or world update.

On glibc Linux, `memory-allocator.log` contains a timestamped `malloc_info(0)`
XML fragment per sample, with per-arena bin ranges/counts/sizes, system bytes,
and address-space/heap totals, plus a footer containing return code and capture
duration in microseconds. Each fragment is a distinct XML document, framed by
comments for `unix_s`, `uptime_ms`, `result` and `duration_us`.
Archive this file before restarting, as for memory-health.csv.

## Asynchronous allocator sampling (phase 3)

The first allocator job is offered with the first health sample, then at
approximately ten-minute intervals. The one-minute RSS/core census and
`.rndbot mem` no longer invoke either glibc arena walker directly. A single
joinable worker collects allocator counters and writes XML snapshots. It holds
no game/world/session references and never calls a server API. If busy, a due
periodic job is retried at the next one-minute dispatch; manual trim requests
are rejected rather than queued behind another operation.

Optional settings are read through the core `sConfig` (add them to
`mangosd.conf`, **not** `aiplayerbot.conf`):

- `Playerbots.AllocatorSampleIntervalSec = 600` controls the mallinfo2 counter
  cadence; 0 (or negative) disables it. This defaults to ten minutes.
- `Playerbots.AllocatorSnapshotIntervalSec = 600` controls the XML cadence;
  0 (or negative) disables it. This existing option is unchanged.
- Both positive cadences have a 60-second minimum and are checked at the
  one-minute health sampling cadence. Updating them takes effect when the
  scheduler next runs after the settings are loaded. Already-running work is
  allowed to finish.
- `Playerbots.AllocatorTrimEnabled = 1` permits only the explicit GM command
  below. Set 0 to prohibit new manual trim requests. It does not schedule any
  trimming. These are defaults; no configuration change is required.

The first 28 CSV columns retain their previous positions. The following four
are appended:

- `heap_sample_unix_s`: wall-clock timestamp at the latest completed
  mallinfo2 read, or -1 when unavailable.
- `heap_sample_age_ms`: age of that read at the time the row is logged, based
  on the monotonic clock. -1 means no reading is available.
- `heap_sample_status`: `cached` for a usable cached reading; `stale` when the
  reading is more than the configured cadence plus 120 seconds old;
  `waiting` before any sample; `disabled` or `unsupported` when applicable.
- `heap_sample_source`: `periodic`, `trim` (the completed post-trim allocator
  reading), or `none`.

The CSV row on startup may precede the first worker result and contain -1 in
all allocator columns. Successive rows repeat the last published allocator
reading until another completes; do not subtract those values from fresh RSS
without checking the sample age. Compare distinct `heap_sample_unix_s` and
`heap_sample_source` values for heap trends. `.rndbot mem` also shows the last
XML write's status and timestamp.

Allocator walkers and trim acquire glibc arena locks. Running them off the
world path removes the direct synchronous call but does **not** eliminate
contention with world allocations. Samples are not atomic across arenas or
with process RSS, do not account for all thread-local caches or page
residency, and cannot prove how much memory is reclaimable. Keep an eye on
gameplay while allocator work runs. Archive `memory-health.csv` and
`memory-allocator.log` before restarting; both restart on the first write
of a new process.

## Explicit memory-reclamation experiment (phase 3)

**No periodic trim, malloc tunables, background reclamation, or cache
eviction is introduced.** On glibc Linux >= 2.33 with the option above
enabled, a GM may try a single `malloc_trim(0)` using:

- `.rndbot mem trim` — queue a single explicit experiment. It is refused
  if either allocator walker or another trim is pending/running. A refused
  request is NOT queued behind it. The command returns immediately, not
  when trimming completes. Use a quiet, out-of-combat moment: allocator
  locks can still stall other game threads.
- `.rndbot mem trim status` — show busy/idle and the latest completed or
  aborted experiment, including before/after RSS/anon, heap arena/used/free
  bytes, trim return code, and elapsed microseconds. The status may show the
  previous result alongside an active job; wait for idle before interpreting
  the latest result.
- Both exact commands independently require authenticated GM or higher
  access, even if command-table permissions are overridden in the database.
  Console users can omit the leading dot. There is no whisper/.bot trim
  command.

`memory-trim.log` (in LogsDir) is appended across restarts. The worker records
the timestamp, uptime, requesting account ID (0 for local console), complete
before/after RSS and allocator counters, libc result, the time spent in the
trim call (`trim_us`), and the experiment time through the post-trim reads
(`total_us`). It flushes the measured baseline before invoking trim and
aborts if the baseline cannot be read or persisted. In-game status retains
the latest outcome even if the final audit write fails.

`malloc_trim` returns 1 if libc released any memory, 0 otherwise. It does not
tell us how much physical memory was reclaimed. The observed RSS change can
be positive or negative or unavailable; other threads keep running and may
allocate during the experiment. A lower RSS does not imply that the same
amount of reusable free heap disappeared. Verify both immediate and
subsequent RSS, memory pressure and gameplay latency before deciding whether
any future automatic reclamation is useful.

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
g++ -std=c++17 -pthread -I . tests/linux_allocator_worker_test.cpp -o /tmp/linux_allocator_worker_test
test_dir=$(mktemp -d)
(/tmp/linux_allocator_worker_test "$test_dir"); rm -rf "$test_dir"
```

After the paired server is built, confirm .rndbot mem returns nonzero generic
creature/gameobject/grid counts on a populated realm and that mmap_tiles matches
the existing engine mmapTiles count (allowing transient concurrent load/unload).
Run the same 500-bot workload and compare slopes for anonymous memory,
allocator fields (use distinct sample timestamps), tile bytes, no-terrain
bytes and live objects. Verify `.rndbot mem` shows a cached allocator reading
and increasing sample age between the ten-minute worker captures. Do not
enable eviction or call `.rndbot clean map` as part of this experiment.

The core changes harden outer navigation file reads and free buffers on failed
loads; they are not a comprehensive validator of malformed Detour internals.
No bot behavior, cache eviction, DB schema or allocator policy is changed.
