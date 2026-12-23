# Wayer — Storage Subsystem: Open Flags & Decisions

Running log of unresolved gaps, deliberate simplifications, and decisions
that were made for now but may need revisiting. Update this file whenever
a new corner is cut or a flag gets resolved.

---

## RESOLVED

### Device capacity hardcoding (64GB constant)
`analyse_storage_space.cpp` originally hardcoded `RETAIL_64GB` to pad
`statvfs`'s partition-visible total up to a "real" device capacity.
Replaced with a `known_device_bytes` parameter — Java should query the
real capacity via `StorageManager`/`StatFs` (native `statvfs` can't see
past the app-visible partition) and pass it in, rather than C++ guessing.
**Status**: signature updated, Java-side query not yet wired up.

### Storage cache invalidation was time-only
`storage_cache.cpp`'s `read_cache_if_fresh` only checked file age
(`max_age_seconds`), not whether the underlying filesystem actually
changed. A user deleting a large file and immediately checking the
Storage screen could see stale numbers for up to `STATS_MAX_AGE_SECONDS`
(currently 300s / 5 min in `StorageFragment.java`).
**Status**: resolved — `invalidate_cache` (native, action 16) plus Java
`NativeCache.invalidateStatsSnapshot`, called after delete confirmations
(Files/Storage/Duplicates) and `OrganizeHelper.apply(Context, ...)`.
Time-based freshness remains as a backstop.

### Device capacity now wired from Java
`StorageCapacity.queryDeviceBytes` (`StorageStatsManager.getTotalBytes`,
`StatFs` fallback, 0 on failure) feeds action 7 (`root|bytes`) and action 13
(`cache|root|max_age|bytes`). Native keeps the retail floor when Java passes 0.
**Status**: resolved.

---

## OPEN

### JSON parsing gap (native has no JSON parser)
Every native function so far only *produces* JSON via `std::format` —
none of them *parse* JSON. This was fine while all data flowed
Java → native (simple strings) and native → Java (JSON out). It breaks
down for `apply_organize`, which needs Java to send back a *plan*
(a list of from/to move pairs) for native to execute.

**Update (Step 6)**: resolved for organize — the pipe format is deleted.
`apply_organize_file` reads a plan file with nlohmann/json and writes a
report file. Remaining pipe payloads are flat scalars only.

**Revisit when**: a Java → native payload needs real nesting (not just
flat pairs) — e.g. if duplicate-group resolution needs to send back
"delete these 3 of these 5 paths, per group" in one call. At that point,
pull in a header-only JSON library (nlohmann/json is the standard pick)
rather than extending the pipe-delimited format further.
**Update**: the lib is vendored (`third_party/json`, Step 0) and first used
for stats documents (Step 5). Pipe formats retire per bridge step —
`apply_organize` is next (Step 6).

### Images excluded from `plan_organize`
`plan_organize` currently skips `category == "images"` entirely —
images are left wherever they are. Reason: camera-roll/DCIM conventions
mean other apps (gallery, camera, backup tools) expect photos in
predictable locations, and blindly relocating them by date could break
those assumptions in ways documents/audio/video don't have.

**Needs its own design pass later**: likely a separate, opt-in flow
rather than folding into the generic organizer.

### `apply_organize` collision handling untested against real data
Apply appends `_dup` to the filename stem when a destination already
exists, rather than overwriting. This logic hasn't been run against a
real directory tree yet — only reasoned through. Test with `plan_organize`
output eyeballed first before ever calling `apply_organize` on real
`/storage/emulated/0` data.

### `Android/data` pruning — untested at scale
`dir_walker.hpp`'s `walk_files` uses `disable_recursion_pending()` to
prune `Android/data`, `Android/obb`, `.thumbnails`, `.trashed`, and the
app's own cache dir before descending into them. This is the *design*
for avoiding permission-denied churn and irrelevant scanning, but hasn't
been profiled on a real device with a large `Android/data` tree yet.

### Storage cache invalidation is time-only (backstop)
`storage_cache.cpp`'s `read_cache_if_fresh` only checks file age
(`max_age_seconds`), not whether the underlying filesystem actually
changed. Explicit invalidation now happens after native mutations
(`FileMutator.delete`, `apply_organize` — see RESOLVED above); the timer
remains for external changes (other apps, MTP). If staleness from outside
the app becomes annoying, shorten `STATS_MAX_AGE_SECONDS` rather than
adding watchers.

### Duplicate finder: output format and safety (in progress)
`find_duplicates` builds nested JSON arrays (`groups of groups of paths`)
manually with `std::format` + string concatenation. Works, but it is the
kind of shape that gets fragile if the structure grows another level
(e.g. adding per-file metadata inside each group). The active
`refactor/duplicates-indexing-core` branch plans a streamed v3 output with
metadata, keeper decisions and reclaimable bytes, plus lazy size buckets,
hard-link detection and safe delete/holding-folder policy. See
[`docs/native-routes/01-duplicates-route.md`](../../../../docs/native-routes/01-duplicates-route.md).

### Whole-storage index: JSON now, SQLite for scale
`cache/index/files.json` is hand-parsed and fully re-read on every search;
`build_index` writes it non-atomically. JSON remains for small result
contracts, but the index should evolve to SQLite (already vendored) or a
compact streaming format. TOML/CFG are candidates for app settings only;
YAML is not recommended. See
[`docs/native-routes/02-indexing-and-config-formats.md`](../../../../docs/native-routes/02-indexing-and-config-formats.md).

---

## Native ↔ Java communication conventions (for reference)

- **Java → native, simple values**: raw string payload (see
  `ACTION_GET_STORAGE_STATS`, root path only).
- **Java → native, multiple values**: currently pipe-delimited
  (`root|min_bytes|max_results|out` for `ACTION_FIND_LARGE_FILES`;
  `root|out` for `ACTION_FIND_DUPLICATES`; `out|max|query` for
  `ACTION_SEARCH_INDEX`). Paths containing `|` can break this; the active
  route work plans small JSON payload objects instead (nlohmann/json is
  already vendored).
  Former `from|to|...` plan payload retired in Step 6 (plan files now).
- **Native → Java**: always JSON, built by hand with `std::format` +
  `json::escape()` (see `json_util.hpp`). Parsed on the Java side with
  `org.json.JSONObject`/`JSONArray`.
- **Async bridge**: `NativeEngine.processActionAsync(actionId, payload, callback)`
  — callback receives the raw JSON/response string, always dispatched
  back to the fragment on the UI thread before touching `binding`.