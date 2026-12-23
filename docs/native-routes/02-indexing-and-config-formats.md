# Route 2 — Whole-Storage Index & Config Formats

## Current route

```text
MainActivity.onCreate()
  → NativeEngine.initAppPathsAsync()
  → ACTION_INIT_APP_PATHS=14
  → core::ensure_app_dirs(<filesDir>/wayer)
  → writes <root>/paths.json
  → core::set_app_paths(report.paths)

Transfer screen / index UI
  → NativeEngine.indexMetaAsync()
  → ACTION_INDEX_META=17
  → wayer::storage::index_meta()
      → if missing/stale: buildIndexAsync(root)
  → ACTION_BUILD_INDEX=15
  → wayer::storage::build_index(root)
      → walk_files(root)
      → write cache/index/files.json:
        {"root":"...","files":["/path/a","/path/b",...]}
  → ACTION_SEARCH_INDEX=18
  → search_index() scans files.json character by character,
    writes matches to a module result file
```

Files:
`native/storage/src/index.cpp`,
`native/storage/include/wayer/storage/index.hpp`,
`native/storage/src/walker.cpp`,
`native/storage/src/safety.cpp`,
`native/storage/src/storage_cache.cpp`,
`native/storage/src/analyse_storage_space.cpp`,
`app/src/main/java/com/example/wayer/storage/FileIndexer.java`,
`app/src/main/java/com/example/wayer/storage/TransferFragment.java`,
`bridge/NativeCache.java`, `bridge/PathRegistry.java`.

---

## Problems in the current index

### 2.1 Hardcoded root and missing permission declaration

- `FileIndexer.DEFAULT_ROOT = "/storage/emulated/0"` and
  `CleanerFragment.ROOT` assume one device layout. Use
  `AppDirs.externalRoot().getPath()`, which respects the platform path.
- `MainActivity` launches the “All files access” settings intent on Android
  11+, but `AndroidManifest.xml` does **not** declare:

```xml
<uses-permission android:name="android.permission.MANAGE_EXTERNAL_STORAGE" />
```

Without that declaration the special access cannot be granted reliably on
modern Android (targetSdk 34). Add it, and gate scans on:

```java
Environment.isExternalStorageManager()
```

Show a clear “grant all files access” state in UI instead of silently scanning
with permission denied and writing an empty index.

### 2.2 Silent empty index on bad root / permission errors

`walk_files()` returns `void`; if the root does not exist, is not a directory,
or throws permission errors, `build_index()` still writes a valid-looking JSON
with `count: 0`. Validate first and include completeness metadata:

```cpp
std::error_code ec;
if (root.empty() || !fs::is_directory(root, ec) || ec) {
    return R"({"status":"error","reason":"invalid_root"})";
}
```

Track `visited`, `skipped`, `complete` (or `errors`) and include them in the
index footer/meta. Search/UI can warn if the last scan was incomplete.

### 2.3 Non-atomic write

`build_index()` opens `files.json` with `std::ios::trunc` and streams into it.
An app kill or concurrent reader sees a partial file. Use temp + rename (see
README atomic helper). Also check the stream after each phase/close.

### 2.4 Hand-parsed JSON is brittle and search re-parses everything

`search_index()` scans text for `"files"` then parses string entries one char
at a time. It works only for the exact current shape; adding metadata or
nested objects easily breaks it. And every search reads the whole file.

### 2.5 No metadata

The index only stores paths. That prevents:
- sorting by size/mtime,
- duplicate prefiltering from the index,
- large-file/category queries,
- directory-vs-file awareness without another stat call.

---

## Format choice: JSON vs TOML vs CFG vs YAML

Choose by role, not fashion:

| Role | Recommendation | Why |
|------|----------------|-----|
| Small result contracts (`duplicates.json`, `stats.json`, `plan.json`) | **Keep JSON** | Already works across C++/Java `org.json`; easy to inspect in Internals. |
| App settings / small config | **CFG (key=value)** or **TOML** | Simple, human-editable, cheap to parse. TOML if sections/types matter. |
| Whole-storage index / search data | **SQLite** (already vendored), or compact binary/NDJSON | Transactions, indexes, streaming queries, incremental updates, bounded memory. JSON/TOML/YAML are all poor databases. |
| YAML | **Avoid for now** | Large complex parser, anchors/aliases, ambiguity, more attack surface and APK size; not needed. |

TOML example for future app settings:

```toml
[paths]
root = "/storage/emulated/0"

[search]
max_results = 50
include_hidden = false

[cleaner]
large_file_min_bytes = 10485760
```

A flat `wayer.cfg` is even smaller if no sections are needed:

```ini
search.max_results=50
search.include_hidden=false
cleaner.large_file_min_bytes=10485760
```

For the index, JSON/TOML/YAML should not replace JSON with another text format
— they don't solve the scale problem. Use SQLite.

---

## Index evolution phases

### Phase 1 — make current JSON index safe

- Validate root.
- Add `version`, `root`, `built_unix`, `count`, `complete`.
- Write atomically.
- Keep search parser version-aware until Phase 2.
- Add root `AppDirs.externalRoot()` and permission gate in Java.
- Ensure `NativeCache.invalidateStatsSnapshot()` and index invalidation don't
  race a running reader (see Route 6 lease note).

Possible shape:

```json
{
  "version": 2,
  "root": "/storage/emulated/0",
  "built_unix": 1766380000,
  "complete": true,
  "skipped": 0,
  "files": ["/storage/emulated/0/Download/a.pdf"]
}
```

### Phase 2 — SQLite index

`wayer_storage` already links `wayer_sqlite3`. Store the index in private cache
(`cache/index/index.db`) with a schema like:

```sql
CREATE TABLE IF NOT EXISTS meta (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS files (
    id INTEGER PRIMARY KEY,
    path TEXT NOT NULL UNIQUE,
    name TEXT NOT NULL,
    name_lower TEXT NOT NULL,
    parent TEXT NOT NULL,
    size INTEGER NOT NULL,
    mtime INTEGER NOT NULL,
    kind INTEGER NOT NULL,        -- 0 = file, 1 = dir
    nlink INTEGER NOT NULL DEFAULT 1
);

CREATE INDEX IF NOT EXISTS idx_files_name_lower ON files(name_lower);
CREATE INDEX IF NOT EXISTS idx_files_parent ON files(parent);
CREATE INDEX IF NOT EXISTS idx_files_size ON files(size);
```

Implementation notes:
- One write transaction per rebuild (`BEGIN` / prepared `INSERT` / `COMMIT`);
  rollback on failure. WAL mode optional (`PRAGMA journal_mode=WAL`) for
  concurrent readers; keep it simple first.
- Use prepared statements with bound text/int values; never build SQL from
  paths.
- Search queries can select `name_lower LIKE ?` with `LIMIT ?`; count
  separately or fetch `max+1` to know truncated.
- For multi-word/ranked queries, see Route 3: either token table or in-memory
  postings / FTS5 (FTS5 adds compile flags/binary size — measure first).

### Phase 3 — freshness & incremental updates

- App mutations (delete/rename/organize/transfer download) invalidate or update
  affected rows.
- Keep `built_unix`, root mtime, and a manual “Refresh file index”.
- Consider periodic/library changes from other apps: full rebuild is fine if
  searches are indexed and rebuild is incremental by directory.
- Make UI honest: Transfer uses the snapshot index; Files search is live-scoped.
  Show index age/meta so users know when to refresh.

---

## Storage stats route (related cache)

`analyse_storage_space.cpp` computes stats and writes the snapshot used by
Home/Storage. Two issues related to this branch:

1. **Fallback capacity is a fabricated 64 GB floor** (`RETAIL_64GB`). If
   `StorageCapacity.queryDeviceBytes()` fails and returns 0, the UI gets a
   plausible-but-wrong total and fake `system` bytes. Better: return an error
   or omit system padding; don't invent device capacity.
2. Snapshot writes should also be atomic, and snapshot cache should be bounded
   in size/timing. `Stats.requestSnapshot` serves stale file when busy—good
   resilience—but a corrupt partial file from a kill should not look fresh.

```cpp
// Prefer explicit unknown over invented numbers:
// if known_device_bytes == 0, keep partition values and mark capacity known=false.
```

---

## Verification checklist

- Fresh install → path init creates `files/wayer/{cache,temp,logs}` and
  `paths.json`.
- Permission denied → UI shows permission required; no empty “ready” index.
- Build index on a scratch tree → count matches files, metadata present,
  `files.json.tmp` cleaned up on failure.
- Kill app mid-build (or simulate write error) → old index remains intact.
- Search works offline from index; refresh updates `built_unix`.
- Stats snapshot survives app kill without truncation.
