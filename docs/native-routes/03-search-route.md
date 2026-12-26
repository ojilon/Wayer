# Route 3 — Search Algorithm (Live + Index)

## Current routes

### A. Files live search

```text
FilesFragment.performSearch(query)
  → dir = PathRegistry.moduleDir("search")
  → out = dir + "/results.json"
  → PathCache.remember("search", out)
  → show previous result file while new scan runs
  → NativeEngine.searchFilesAsync(currentPath, query, out)
  → ACTION_SEARCH_FILES=8
  → payload "root|out|query…"
  → wayer::storage::search_files(root, query)
      → recursive_directory_iterator(root)
      → ascii_lower(filename)
      → exact name match (score 100)
      → substring name match (score 50)
      → build JSON string in memory
  → search_files_to_file(out, json) → {"status":"ok","path":...}
  → Java reads result file, parses exact_matches + related_matches,
    merges both into one list
```

### B. Transfer index search

```text
TransferFragment
  → NativeEngine.searchIndexAsync(query, 50, out)
  → ACTION_SEARCH_INDEX=18
  → payload "out|max|query…"
  → wayer::storage::search_index(query, max_results)
      → reads full cache/index/files.json
      → hand-parses string entries
      → ascii_lower(candidate) for each entry
      → substring match against full path
      → counts total, keeps first max_results
  → Java reads result file, displays matches
```

Files:
`native/storage/modules/search/src/file_search.cpp`,
`native/storage/src/index.cpp`,
`app/src/main/java/com/example/wayer/ui/FilesFragment.java`,
`app/src/main/java/com/example/wayer/ui/TransferFragment.java`.

---

## Current weaknesses

1. **Multi-word queries only match literal substring**
   `"project report"` does not match `project_final_report.pdf` because `_`
   splits it. Users expect terms to match anywhere in name/path.
2. **Allocation per candidate**
   `core::ascii_lower(candidate)` allocates a new string for every path on
   every query. On 100k files that is heavy GC/allocator churn.
3. **Full scan every query**
   Search reads the whole index file even after `max_results` matches because
   it also needs `total`. On a large index this is repeated for every search.
4. **No result cap in live search**
   `search_files()` appends every match to one JSON string; a broad query
   like `"a"` can produce a huge string/file in memory.
5. **No ranking beyond exact vs substring**
   Results are not sorted by name length, basename match, recency, or path
   depth.
6. **No filters**
   No extension/type, size, date, folder scope, or hidden filter.
7. **ASCII-only folding**
   Non-ASCII filenames won't case-fold correctly.
8. **Repeated typing queues searches on one executor**
   The bridge is single-threaded; each Enter queues a full walk. No debounce
   or generation-based cancellation.
9. **Dead Java search class**
   `FileSearcher.java` has an unused naive directory search; remove or turn
   into tests/documentation.
10. **Hand parser fragility**
    Index search parses JSON manually; any index schema change breaks it.

---

## Target query language

Start small, but design the parser so it can grow:

| Query | Meaning |
|-------|---------|
| `project report` | terms `project` AND `report` (match basename or path) |
| `"annual report"` | exact phrase |
| `project OR backup` | either term / group |
| `ext:pdf report` | extension filter + term |
| `-tmp` | exclude matches containing `tmp` |
| `folder:Download budget` | scope to path containing `Download` (later) |
| `size:>10M` | metadata filter (later, needs index metadata) |

Keep the query parser and matcher in `wayer_storage_search` so live and index
search use the same algorithm.

---

## Suggested matcher design

### 1. Tokenize query once

```cpp
struct QueryTerm {
    std::string text;      // lowercased
    bool required = true;
};

struct Query {
    std::vector<QueryTerm> terms;
    std::vector<std::string> extensions; // without dot, lowercased
    // phrase / OR groups later
};
```

Split query on whitespace, handle quotes, strip `ext:` into `extensions`.
If all terms are empty and no filters, return empty result immediately.

### 2. Normalize separators for matching

Treat `_ - . / \` and whitespace as token separators when indexing/matching
names, so `project_final_report.pdf` yields tokens `project`, `final`,
`report`, `pdf`. Matching a term against the name should check:

- exact basename equality (highest),
- basename starts with term,
- token equality in basename,
- substring in basename,
- substring in full path (lower score),
- all required terms must match somewhere (AND), otherwise score = -1.

For no-allocation ASCII folding:

```cpp
bool ascii_equal_fold(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
    return a == b;
}

bool contains_folded(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (!ascii_equal_fold(hay[i + j], needle[j])) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}
```

For Unicode, keep matching in UTF-8 bytes initially (ASCII folding only); add
proper Unicode case folding later if needed, with tests.

### 3. Score and sort

```cpp
struct SearchHit {
    int score = -1;
    std::string name;
    std::string path;
    bool is_dir = false;
};

int score_name(std::string_view name, std::string_view path,
               const Query& query) {
    // simple example for one term; extend to all required terms:
    // 1000 exact name, 800 prefix, 600 token match, 400 substring,
    // 200 path-only, -1 no match.
    (void)path;
    (void)query;
    return -1;
}
```

Sort by:
1. higher score,
2. exact/shorter basename (more relevant),
3. shallower path or path lexicographic (deterministic).

Cap results at `max_results` (default 50, hard max 200). Return
`truncated: total > kept` without scanning unnecessary JSON for live results if
capped early (for live search, cap while walking; total can be approximate or
omitted).

### 4. Multi-word example

`project report`:
- `project_final_report.pdf`: basename lower contains both `project` and
  `report` → matches, high score (token matches).
- `my_project/report.txt`: path contains both → matches, lower score.
- `project_final.pdf`: missing `report` → no match for AND.
- `report_project` should match both tokens regardless of order.

### 5. Better structures later

- **Inverted index**: `unordered_map<string, vector<file_id>>`. For query terms,
  fetch postings lists and intersect sorted vectors. Complexity near
  `sum(len(postings))` instead of scanning all files. Great DSA exercise.
- **Trigram index**: tokenize name into 3-char grams for substring/fuzzy
  search. Memory heavier; only if needed.
- **SQLite token table**:
  ```sql
  CREATE TABLE tokens (
      token TEXT NOT NULL,
      file_id INTEGER NOT NULL,
      PRIMARY KEY (token, file_id)
  );
  CREATE INDEX idx_tokens_file ON tokens(file_id);
  ```
  Query terms via `SELECT file_id FROM tokens WHERE token IN (...) GROUP BY
  file_id HAVING COUNT(DISTINCT token) = ?`; then fetch files ordered by score.
- **FTS5**: simplest production full-text but adds SQLite compile flags and
  binary size; evaluate against phone storage/build time.

---

## Live search vs index search

| Property | Files live search | Transfer index search |
|----------|-------------------|-----------------------|
| Scope | current folder subtree | whole indexed root |
| Freshness | live (sees just-created files) | snapshot (stale until rebuild) |
| Cost | walks filesystem | reads/SQLite queries index |
| UI | previous result file while scanning | index meta shows age |

Keep both, but share:
- query parser,
- matcher/scoring function,
- result JSON shape:
  ```json
  {
    "query": "...",
    "count": 12,
    "truncated": false,
    "matches": [
      {"name": "project_final_report.pdf", "path": "...", "is_dir": false, "score": 850}
    ]
  }
  ```
  This also fixes Files search merging `exact_matches` and `related_matches`
  into one flat list with hardcoded labels.

Live search improvements:
- cap results while walking,
- debounce on text change (300ms) if as-you-type is added,
- generation token: each query increments a counter; discard callback if stale,
- avoid running blocked walks on every Enter by showing “Searching…” with
  cancel/retry.

Index search improvements:
- use SQLite prepared query or at least precomputed `name_lower` and stop
  after limit; count via `COUNT(*)` query if needed,
- read in chunks; never load whole index for one query,
- return deterministic sorted results.

---

## Learning notes: search algorithms

- **Linear scan**: simplest, O(N × L) over paths. Fine for small trees, bad
  repeated on large ones.
- **Tokenized AND**: improves quality at same asymptotic cost; good first win.
- **Inverted index**: trades memory/update cost for fast query intersection.
  Build postings sorted by `file_id`; intersect with two-pointer merge.
- **Trigram**: substring index; useful for partial words and typos.
- **Ranking**: a tiny scoring function is enough; don't over-engineer BM25
  unless full-text scores are needed.
- **Caching/query results**: optional; always invalidate on file mutations.

## Verification checklist

- `project report` matches `project_final_report.pdf` and `my_project/report.txt`.
- Query with quotes, `ext:pdf`, `-tmp` behaves as specified.
- Results ranked, deterministic, capped; `truncated` correct.
- Live search no longer builds unbounded JSON for broad queries.
- Repeated rapid queries don’t pile up stale results in UI.
- Files search sees a just-created file; index search reflects last index build.
- Unicode names don’t crash or corrupt JNI/JSON (see Route 6).
