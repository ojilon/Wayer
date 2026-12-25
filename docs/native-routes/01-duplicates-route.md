# Route 1 — Duplicates: file-backed scan + paged UI + safe holding move

## Current route (v3)

```text
CleanerFragment.scan()
  -> PathRegistry.moduleDir("cleaner")/duplicates.json
  -> NativeEngine.findDuplicatesAsync(ROOT, out)
  -> Bridge.run(ACTION_FIND_DUPLICATES=10, payload="root|out",
               lease=out, owner="duplicates")
  -> native/jni/wayer_engine.cpp: ACTION_FIND_DUPLICATES
  -> wayer::storage::find_duplicates_to_file(root, out)
  -> native/storage/modules/cleaner/src/duplicate_finder.cpp
       run_duplicate_scan(root, out) -- ordered pipeline:
       (1) duplicates/scan_pipeline.cpp
           walk root streaming into temp SQLite `files` table
       (2) duplicates/scan_pipeline.cpp
           shared-size files -> 4 KiB partial hash -> 64 KiB full hash
       (3) duplicates/scan_pipeline.cpp
           full-hash candidates -> streaming byte compare -> dup_groups
       (4) duplicates/result_writer.cpp
           remaining files -> related_groups by (parent folder, name key)
       (5) duplicates/result_writer.cpp
           stream JSONL: header line + one JSON row per file, atomic rename
       helpers: duplicates/hash_util.cpp, duplicates/temp_db.cpp
  -> reply is only {"status":"ok","path": out}
  -> Java DuplicateStore.open(out) on a worker thread
       reads header line + builds sparse byte-offset table for pages of 50 rows
  -> DuplicateAdapter (RecyclerView) asks DuplicateStore for one row per bind
       LRU keeps at most 4 parsed pages; full row list is never in RAM
  -> GroupDividerDecoration draws thin separators where row.divider_before
  -> select/long-press -> selection map holds only chosen rows
       selecting every row of a group is blocked ("keep at least one copy")
  -> confirm dialog -> FileMutator.moveToTrash(path, root+"/trash")
  -> NativeCache.invalidateStatsSnapshot() + rescan
```

### Files by responsibility

- **Native pipeline**
  - `native/storage/modules/cleaner/src/duplicate_finder.cpp` — public
    entry points and the ordered `run_duplicate_scan()` pipeline.
  - `native/storage/modules/cleaner/src/duplicates/duplicates_internal.hpp`
    — internal contracts and route map.
  - `native/storage/modules/cleaner/src/duplicates/scan_pipeline.cpp` —
    walk -> partial hash -> full hash -> byte-verified duplicate groups.
  - `native/storage/modules/cleaner/src/duplicates/result_writer.cpp` —
    same-folder related groups + streaming JSONL output.
  - `native/storage/modules/cleaner/src/duplicates/hash_util.cpp` —
    streaming FNV-1a hashes, byte compare, name key.
  - `native/storage/modules/cleaner/src/duplicates/temp_db.cpp` —
    disposable temp SQLite store (FILE temp, 2 MiB cache) + schema.
- **JNI / bridge**
  - `native/jni/wayer_engine.cpp`, `app/.../bridge/NativeEngine.java`,
    `app/.../bridge/Bridge.java` (unchanged route; reply stays tiny).
- **Java UI**
  - `app/.../ui/DuplicateStore.java` — disk-backed random-access row reader
    (header, page offsets, LRU of 4 pages).
  - `app/.../ui/DuplicateAdapter.java` — windowed RecyclerView adapter;
    selection map is the only per-row memory. Uses the flat
    `res/layout/item_duplicate_file.xml` row (no card/button container;
    ripple + right chevron keep individual rows visibly tappable; chevron
    hides in select mode for the checkbox).
  - `app/.../ui/GroupDividerDecoration.java` — 14dp group gap + thin 1dp
    divider line; with flat rows this is the clear group boundary.
  - `app/.../ui/FileFormats.java` — shared size/date formatting.
  - `app/.../ui/CleanerFragment.java` — scan trigger, selection, safe move.
  - `app/src/main/res/layout/fragment_cleaner.xml` — fixed-height list
    (no wrapping ScrollView) so rows bind lazily.

## Result file format (v3 JSONL)

Line 1 (header, read first by `DuplicateStore`):

```json
{"version":3,"kind":"duplicates-index","root":"...","generated_unix":0,
 "scanned_files":6,"duplicate_groups":1,"duplicate_files":3,
 "related_groups":1,"related_files":2,"total_rows":5,"reclaimable_bytes":22}
```

Line 2+ (one row per file, streamed in group order):

```json
{"type":"duplicate","group":0,"group_size":3,"keep":true,
 "path":"...","folder":"ProjA","size":11,"mtime":0,
 "key":"","divider_before":false}
{"type":"related","group":1,"group_size":2,"keep":false,
 "path":"...","folder":"SameDir","size":12,"mtime":0,
 "key":"notes","divider_before":true}
```

## Grouping rules

- **Exact duplicates**: same size, same full hash, then confirmed
  byte-for-byte (streamed in 64 KiB chunks). Hashes only nominate; bytes
  decide. Same content in different folders/names still groups together.
- **Related groups**: only files in the **same parent folder** sharing a
  normalized filename stem (lowercase, extension stripped, length >= 3)
  that are not already exact duplicates. Two projects' `.gitignore` files
  are not merged just because they share a name.
- Zero-byte files are skipped as duplicate candidates.
- Suggested keeper: newest mtime inside a duplicate group.

## Memory behaviour

- C++ never builds a vector of all scanned paths: walk rows go straight to
  the temp SQLite table; SQL does grouping/sorting with `temp_store=FILE`.
  SQLite's temp-file directory is set to a private sibling folder next to the
  DB because Android has no writable `/tmp`; without that, large index builds
  fail with SQLITE_IOERR (disk I/O error). Step 3 writes group memberships to
  `dup_members` while the `files` cursor is open, then updates `files` after
  the cursor closes (avoids SQLITE_LOCKED on self-update).
- Only one candidate bucket (same size / same full hash) is buffered.
- Result rows are streamed to disk atomically (`out_path + ".tmp"` then
  rename); temp SQLite files, temp dir, and sidecars are removed by RAII on
  all paths. Failed pipeline stages are logged under tag `DuplicateScan`.
- Java reads only the header + sparse page offsets (8 bytes per page), then
  parses at most 50 rows per page with a 4-page LRU. The RecyclerView knows
  the full row count and scrolls the whole list lazily.
- Only rows the user explicitly selects are kept in Java memory.

## Remaining ideas (not yet done)

- Faster hash (xxHash3/BLAKE3) while keeping byte compare as final truth.
- Skip the full-hash read for files <= 4 KiB (partial already read all).
- Hardlink/inode detection so reclaimable bytes do not count linked copies.
- Per-job unique result filenames or read-safe bridge lease lifetime (the
  bridge releases its lease before the UI callback finishes reading).
- Stream large-files result too (still a small top-50 JSON).

## Verification checklist

- Two identical files in different folders -> one duplicate group.
- Two same-name different-content files in different folders -> no group.
- Two related names in the same folder (`notes.txt`, `notes.md`) -> one
  related group with folder shown in each row.
- Huge same-name set (`.gitignore` across projects) -> not merged globally.
- Scroll a large (thousands of rows) list -> no ANR, bounded memory.
- Select all rows of a group -> blocked by keep-one-copy dialog.
- Move selected -> files appear in `files/wayer/trash/<date>/`, app
  rescans and updates summary, no `FATAL EXCEPTION` in logcat.
