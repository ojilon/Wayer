# storage/modules/search

**Target:** `wayer_storage_search` (STATIC)

## Migrate — done

1. [x] `file_search.cpp` lives in `modules/search/src/file_search.cpp`
2. [x] API in `include/wayer/storage/search.hpp` (namespace `wayer::storage`)
3. [x] STATIC library listing the `.cpp`
4. [x] `file_search.cpp` removed from parent `storage/CMakeLists.txt`
5. [x] JNI includes / calls updated

## Improvements

- [x] Search over **index files** under cache (action 18; not full tree walk)
- [x] Return path to result file when hit lists are large
- [ ] Multi-word tokenized queries + ranking shared with index search
- [ ] Result caps for live `search_files` (avoid huge in-memory JSON)

> **Active branch `refactor/duplicates-indexing-core`:** query grammar,
> scoring, inverted-index/FTS options and unified result shape in
> [`docs/native-routes/03-search-route.md`](../../../../docs/native-routes/03-search-route.md).
