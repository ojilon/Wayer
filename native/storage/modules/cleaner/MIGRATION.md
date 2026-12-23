# storage/modules/cleaner

**Target:** `wayer_storage_cleaner` (STATIC)

## Migrate — done

| Legacy | Destination |
|--------|-------------|
| `duplicate_finder.cpp/.hpp` | `src/` + `include/wayer/storage/cleaner.hpp` |
| `large_files.cpp/.hpp` | same module |

CMake is STATIC; those files are not in the parent `wayer_storage` sources.

## Improvements

> **Active branch `refactor/duplicates-indexing-core`:** duplicate scan v3
> (lazy size buckets, fewer reads, streamed atomic output, keeper/summary in
> C++, reclaimable bytes, hardlink flag), grouped UI + multi-select, and safe
> delete/holding-folder policy. Full route + snippets:
> [`docs/native-routes/01-duplicates-route.md`](../../../../docs/native-routes/01-duplicates-route.md).

- [ ] Safer delete plans (dry-run JSON file under cache)
- [ ] Grouped duplicate resolution payloads (C++ keeper/summary; JSON via lib)
- [ ] Hard-link / reclaimable-bytes awareness
- [ ] Atomic streamed result writes
