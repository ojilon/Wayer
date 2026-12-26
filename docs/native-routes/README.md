# Native Routes: Duplicates, Indexing & Related Core Work

**Working branch:** `refactor/duplicates-indexing-core`
**Baseline inspected:** `main` @ `d380a4a` (before this branch's CI commit)
**Audience:** the owner learning DSA / systems by improving this app, plus any
other contributor or agent working on this branch.

This folder is the working map for the next native-core sweep. It replaces
"hand-wavy ideas" with concrete routes from UI → Java bridge → JNI → C++ core,
with proposed interfaces and snippets. **These are plans, not already-applied
changes** — code changes land one route at a time and are verified on device.

---

## Why these routes

The phone currently has about **1.5 GB free of 53 GB** (~98% full). That makes
three things matter more than usual:

1. **Do not build locally on the phone.** Gradle + NDK caches can exceed the
   free space; build through GitHub Actions.
2. **Bound memory and output.** Avoid loading whole result files into Java
   strings/JSON trees when they can stream or page.
3. **Bound disk use.** Atomic temp files, rotating logs, capped caches, and
   no copy-into-private-trash fallback that quietly consumes another file's
   worth of free space.

CI now builds every pushed branch and publishes an installable debug APK:

```text
https://github.com/ojilon/Wayer/releases/download/ci-latest/wayer-debug.apk
```

---

## Route map

| # | Route | Main files | Doc |
|---|-------|------------|-----|
| 1 | Duplicates: scan, grouping, keeper choice, safe delete/trash UX | `native/storage/modules/cleaner/src/duplicate_finder.cpp`, `CleanerFragment.java`, `CleanerCardAdapter.java`, `FileMutator.java`, `file_leases`/`Bridge` | [01-duplicates-route.md](01-duplicates-route.md) |
| 2 | Whole-storage index + config/index formats (JSON vs SQLite/TOML/CFG/YAML) | `native/storage/src/index.cpp`, `src/walker.cpp`, `src/storage_cache.cpp`, `src/analyse_storage_space.cpp`, `bridge/*`, `AndroidManifest.xml` | [02-indexing-and-config-formats.md](02-indexing-and-config-formats.md) |
| 3 | Search: live scoped search, index search, multi-word/ranked queries | `native/storage/modules/search/src/file_search.cpp`, `native/storage/src/index.cpp`, `FilesFragment.java`, `TransferFragment.java` | [03-search-route.md](03-search-route.md) |
| 4 | Text/JSON/config preview and crash-safe rendering | `native/preview/src/preview.cpp`, `DocumentActivity.java`, `activity_document.xml`, `FileOpenHelper.java`, `InternalFragment.java` | [04-preview-and-json-rendering.md](04-preview-and-json-rendering.md) |
| 5 | Runtime logging for debugging | `native/core/src/logging.cpp`, `native/core/include/wayer/core/logging.hpp`, `native/jni/wayer_engine.cpp` | [05-logging.md](05-logging.md) |
| 6 | JNI structure, payloads, UTF-8, leases, bridge | `native/jni/wayer_engine.cpp`, `bridge/NativeEngine.java`, `bridge/Bridge.java`, `bridge/FileLeases.java`, `PathCache.java` | [06-jni-and-bridge.md](06-jni-and-bridge.md) |
| 7 | Thin Java/XML front end, OOP limits, safety checks, dead code | `CleanerFragment.java`, `FilesFragment.java`, `StorageFragment.java`, `HomeFragment.java`, `TransferFragment.java`, XML layouts | [07-frontend-xml-and-safety.md](07-frontend-xml-and-safety.md) |

---

## Shared rules

1. **UI is thin.** Fragments/Activities/Adapters bind views and dispatch
   actions. They do not choose keepers, rank search results, parse path logic,
   or decide what is safe to delete.
2. **Pure logic lives in C++** (`wayer_core` / domain modules) as free
   functions + plain structs, except pure UI formatting (e.g. "2.4 MB") which
   is fine as a static Java helper.
3. **Files over JNI strings.** Large results stay in files under the private
   app home (`files/wayer/...`); JNI returns `{status, path}` plus small
   metadata. Small capped reads (preview) may stay inline.
4. **Bounded everything.** Cap bytes, lines, matches, log size, result counts;
   never read an arbitrary result file into a Java `String` without a cap.
5. **Atomic writes.** Temp file → flush/close → rename. Applies to index,
   duplicates, stats, organize reports.
6. **No exceptions across JNI.** Catch at the boundary and return JSON error.
7. **Safety before deletion.** Re-verify target, never touch symlinks/hardlinks
   blindly, never delete the last copy, check free space before cross-volume
   copy, keep the private trash policy explicit.
8. **No big-bang rewrite.** Each phase keeps the current action IDs/contracts
   working until the replacement is verified.

---

## What you can learn while building these routes

This branch is intentionally a DSA / systems practice ground:

| Concept | Where it shows up |
|---------|-------------------|
| Hash table (`std::unordered_map`) | Duplicate size groups, partial/full hash groups, related-name groups |
| Multi-stage filtering (like a cheap Bloom filter before exact check) | size → partial hash → full hash → byte compare |
| Streaming vs in-memory | FNV-1a chunked hashing; stream JSON output; stream index search |
| Collisions & verification | FNV-1a is non-cryptographic; byte compare is the source of truth |
| Hard links / inode identity | `fs::equivalent`, `st_nlink`, reclaimable bytes |
| Trees & iterative walks | `recursive_directory_iterator`, pruning excluded directories |
| UTF-8 / UTF-16 bit encoding | `append_utf8()` shifts/masks; JNI surrogate-pair conversion |
| Bit masks and flags | POSIX `open` flags, file permissions, hash mixing constants |
| Query parsing & scoring | Multi-word terms, phrases, `ext:`, negation, ranking |
| Inverted index / set intersection | Future token search over SQLite/files |
| B-trees & transactions | SQLite index instead of a giant JSON file |
| LRU / TTL caches | stats snapshot freshness, cache invalidation, log rotation |
| Atomic state transitions | temp file + `rename`, single-writer leases |

### Shared cross-cutting fix: atomic writes

Add one helper in `wayer_core` and use it from `write_text_file()` and every
result writer:

```cpp
bool write_text_file_atomic(const std::string& path, const std::string& content) {
    if (path.empty()) return false;

    std::error_code ec;
    const fs::path target(path);
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);

    const fs::path tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            fs::remove(tmp, ec);
            return false;
        }
    }

    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}
```

Lesson: on POSIX/Android, `rename()` within the same filesystem replaces the
destination pointer atomically. Readers see either the old complete file or
the new complete file, never a half-written one. A reader should still be
prepared for a missing file by rebuilding/retrying cleanly.

---

## Suggested order of work

1. **Safety baseline** — atomic writes, `MANAGE_EXTERNAL_STORAGE` declaration,
   root validation, UTF-8-safe JNI, exception barrier.
2. **Runtime logging** — levels + rotating private file + timing logs.
3. **Duplicates v3** — lazy size buckets, fewer reads, streamed output,
   C++ keeper/summary/reclaimable bytes, grouped UI, safe delete/trash.
4. **Index phase 1 → SQLite** — metadata, atomic writes, root/permission
   checks, then SQLite table + prepared queries.
5. **Search** — shared tokenized multi-word matcher, scoring, caps, debounce.
6. **Preview / JSON renderer** — format detection, encoding normalization,
   nlohmann pretty-print for JSON, `RecyclerView` line viewer.
7. **Front-end thinning** — Fix `FilesFragment` metadata/`isDir`, shared
   formatting helper, remove dead classes, fix nested scrolling, move strings
   to XML.

After each step:

```bash
./gradlew :app:testDebugUnitTest
./gradlew :app:assembleDebug   # ideally in CI, not on the 1.5 GB-free phone
```

Then install the CI debug APK and verify the affected route on device.

---

## Related updated docs

- [docs/BRIDGE_PLAN.md](../BRIDGE_PLAN.md) — bridge status + lease caveat
- [docs/STORAGE_AND_TRANSFER.md](../STORAGE_AND_TRANSFER.md) — action status
- [docs/CLEANER_IDEAS.md](../CLEANER_IDEAS.md) — cleaner backlog links
- [docs/HOME_AND_FILES.md](../HOME_AND_FILES.md) — stale notes corrected
- [docs/MEDIA_AND_DOCUMENTS.md](../MEDIA_AND_DOCUMENTS.md) — preview limitations
- [docs/TESTING.md](../TESTING.md) — CI/APK workflow
- [native/storage/flags.md](../../native/storage/flags.md) — open native flags
