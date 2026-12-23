# Route 1 — Duplicates: UI → C++ → Safe Delete

## Current route

```text
CleanerFragment.scan()
  → PathRegistry.moduleDir("cleaner")/duplicates.json
  → NativeEngine.findDuplicatesAsync(ROOT, out)
  → Bridge.run(ACTION_FIND_DUPLICATES=10, payload="root|out",
               lease=out, owner="duplicates")
  → native/jni/wayer_engine.cpp: ACTION_FIND_DUPLICATES
  → wayer::storage::find_duplicates_to_file(root, out)
  → duplicate_finder.cpp: find_duplicates()
      1. walk_files(root): group every file by size
      2. per size group: partial FNV-1a hash of first 4 KiB mixed with size
      3. per partial group: full FNV-1a hash
      4. per full-hash group: byte-for-byte compare
      5. also build display-only related_groups by normalized filename
      6. write {"version":2,"duplicate_groups":[[...]],"related_groups":[...]}
  → Java PathCache.readFile(out) → whole JSON string
  → CleanerFragment org.json parses whole document
  → flatten groups + related groups into one List<FileItem>
  → pickKeeper() in Java marks "KEEP?" by newest/oldest/shortest
  → long-press row → confirm dialog → FileMutator.moveToTrash(item.path, root+"/trash")
  → NativeCache.invalidateStatsSnapshot() + full rescan
```

Related files:
`native/storage/modules/cleaner/src/duplicate_finder.cpp`,
`native/storage/modules/cleaner/include/wayer/storage/cleaner.hpp`,
`app/src/main/java/com/example/wayer/ui/CleanerFragment.java`,
`app/src/main/java/com/example/wayer/ui/CleanerCardAdapter.java`,
`app/src/main/java/com/example/wayer/storage/FileMutator.java`,
`app/src/main/res/layout/fragment_cleaner.xml`.

---

## What is already good

- **Multi-stage candidate reduction** avoids full hashing most files:
  size → partial hash → full hash → byte compare.
- **Streaming hash** in 8 KiB chunks; multi-GB files never load fully.
- **Final byte verification** means hash collisions cannot cause a false
  duplicate group. This is the correct safety order.
- **Related groups** (same normalized name, different content) are marked
  display-only and never auto-deleted.
- **File-backed result** keeps huge groups off the JNI string.

---

## Problems and improvements

### 1.1 Too many full-file reads for true duplicates

For an identical pair, the current path reads:

1. first 4 KiB for partial hash,
2. whole file for full hash,
3. whole file again for byte comparison.

That is roughly `2 × file size` for every confirmed duplicate. On phone flash
this is slow for videos/photos.

Ideas:
- Use a larger streaming buffer (64 KiB instead of 8 KiB) for better IO.
- For files `<= 64 KiB`, the partial read already covered the whole file; skip
  re-reading for the full hash and go straight to verification/compare.
- Later consider a faster 64-bit/128-bit non-cryptographic hash (`xxHash3`,
  `BLAKE3`) as a candidate filter while keeping byte comparison as final truth.
- A chunked hash can also be reused to compare in one pass where useful.

The existing hash core is a nice bit-level lesson:

```cpp
// FNV-1a style in duplicate_finder.cpp
h ^= static_cast<unsigned char>(ch); // XOR mixes byte bits into state
h *= 1099511628211ULL;               // FNV prime spreads changes upward
```

And size mixing:

```cpp
out = h ^ (size * 0x9E3779B97F4A7C15ULL);
```

`0x9E3779B97F4A7C15` is a 64-bit golden-ratio mixing constant. FNV is fast,
not collision-resistant; collisions are expected in theory, which is exactly
why `files_byte_equal()` exists. Good lesson: **hash = fast filter, equality =
proof**.

### 1.2 `by_size` keeps every file on the phone in memory

```cpp
std::unordered_map<uint64_t, std::vector<fs::path>> by_size;
```

Every file gets a `fs::path` and a `vector<fs::path>` entry even if its size is
unique and it can never be a duplicate.

Use lazy promotion:

```cpp
struct SizeBucket {
    std::string first;
    std::vector<std::string> more; // allocated only on the second file
};
std::unordered_map<uint64_t, SizeBucket> by_size;
```

- first file of a size: store one string;
- second file: allocate vector, move both in;
- unique sizes never allocate a vector.

Note: the existing `related_groups` scan reuses `by_size` to see all files.
Either compute related groups in a separate step/map or keep a lightweight
related-key map; don't compromise the duplicate bucket memory win.

Also reserve/estimate map sizes if you can, and remember `unordered_map`
iteration order is unspecified — current code sorts output groups, which is
correct for deterministic files/UI.

### 1.3 Hard links: deleting one path frees zero bytes

A hard link is another directory entry for the same inode. If two paths are
hard links, they are byte-identical but removing one does not free storage.

C++ detection:

```cpp
std::error_code ec;
if (fs::equivalent(pathA, pathB, ec) && !ec) {
    // same underlying file (same device + inode)
}
```

Even better for bulk checks: read `st_nlink` / `(dev, ino)` via `stat()` and
sort/group candidates by inode before hashing; files with `st_nlink > 1` can be
marked `"hardlink": true`. At minimum, exclude them from “reclaimable bytes”
and warn the user. Current `safety.hpp` explicitly notes this is not handled.

### 1.4 Builds one giant JSON string in memory

`find_duplicates()` appends everything to `std::string json` and then writes
it. On a large storage tree the result can be many MB.

Stream directly to a temp file instead:

```cpp
std::ofstream out(out_path + ".tmp", std::ios::binary | std::ios::trunc);
if (!out) return R"({"status":"error","reason":"write_failed"})";

out << R"({"version":3,"summary":{...},"duplicate_groups":[)";
// write each group/file object directly to `out`
out << R"(],"related_groups":[)";
// ...
out << "]}";
out.close();
if (!out) return R"({"status":"error","reason":"write_failed"})";

std::error_code ec;
fs::rename(out_path + ".tmp", out_path, ec);
if (ec) return R"({"status":"error","reason":"write_failed"})";
```

This is also the opportunity to centralize atomic writes in `wayer_core`
(see `README.md`).

### 1.5 Move decision logic to C++ (keeper, groups, reclaimable bytes)

Today Java parses all groups, flattens them, and runs `pickKeeper()` with
`newest/oldest/shortest`. That is pure logic and easy to move into the
duplicates module. Proposed v3 output:

```json
{
  "version": 3,
  "summary": {
    "duplicate_groups": 12,
    "duplicate_files": 31,
    "reclaimable_bytes": 482344960
  },
  "groups": [
    {
      "id": 0,
      "keep_index": 0,
      "reclaimable_bytes": 24117248,
      "files": [
        {
          "path": "/storage/emulated/0/DCIM/a.jpg",
          "size": 12234567,
          "mtime": 1710000000,
          "hardlink": false
        }
      ]
    }
  ],
  "related_groups": [
    {
      "key": "notes",
      "files": [{"path": "...", "size": 0, "mtime": 0}]
    }
  ]
}
```

Java then becomes a renderer:
- group header: “3 copies · 12.4 MB each · 24.8 MB reclaimable”,
- keeper row visibly locked/marked “Keep”,
- select-all-non-keepers button,
- total reclaimable in Cleaner card,
- related groups in a separate “Review only” section (never part of delete
  selection).

`keep_index` should still be only a suggestion until the user confirms; the
delete request must never include the keeper.

### 1.6 Flattened UI hides group structure and defeats safe selection

`CleanerFragment.renderDuplicatesContent()` currently:
- adds all duplicate files and all related files to one `flat` list,
- marks `"KEEP? "` as text on a row, but rows look the same,
- only supports long-press single delete,
- uses a `ScrollView` + non-recyclable `RecyclerView`:
  `fragment_cleaner.xml` has `android:nestedScrollingEnabled="false"` around
  the list.

Improvements:
- Use a `RecyclerView` as the scroll container, or `ConcatAdapter` with group
  header/view-type rows. Do not wrap a long list in `ScrollView`.
- Use `FileAdapter`'s existing selection mode (or a cleaner group adapter) for
  multi-select; disable selection of the keeper.
- After deletion, update the local groups/summary or re-run scan only when
  needed; a full storage rescan after every delete is expensive.
- Do not auto-scan in `onCreateView()` every time the tab opens if a fresh
  result file exists; show cached result plus explicit Rescan. Current code
  scans both duplicates and large files on every view creation.
- `ROOT` is hardcoded `/storage/emulated/0`; use
  `AppDirs.externalRoot().getPath()` consistently.

### 1.7 Deleting: confirmation safety + the holding-folder trap

Current flow:

```java
String trashRoot = PathRegistry.root(requireContext()) + "/trash";
FileMutator.Result r = FileMutator.moveToTrash(item.getPath(), trashRoot);
```

Critical observations:

1. The private trash is under app-private `files/wayer/trash`, while source
   files are on `/storage/emulated/0`. That crosses Android's emulated/FUSE
   storage view, so `renameTo()` may fail with `EXDEV`.
2. Fallback in `FileMutator.moveToTrash` copies the whole file byte-by-byte,
   then deletes the source. With 1.5 GB free, trying to “clean” a 2 GB video
   can fail halfway or fill storage.
3. While held in `files/wayer/trash`, the bytes still occupy the same `/data`
   partition. **Space is not actually freed** until the holding folder is
   purged.
4. There is no free-space precheck before the copy.
5. Long-press allows selecting the suggested keeper too.

Recommended policy:
- Decide explicitly what “delete” means in this app:
  - permanent delete for byte-verified duplicates with explicit confirmation,
  - or a holding folder on the **same volume** (if supported) / system trash
    flow (Android 11+), plus a visible “Holding: X MB · Empty holding” action,
  - show clearly: “moved to holding — space freed only after emptying”.
- Before destructive action, re-verify in C++:
  - target path is inside the scanned root,
  - path is not a symlink (`fs::symlink_status`),
  - size/mtime/inode still match the scan,
  - current bytes still equal a remaining keeper (re-hash or compare),
  - at least one keeper is not selected for deletion.
- Check `statvfs` free space before any copy fallback; abort if insufficient.
- Make delete implementation iterative, not recursive, and never follow
  symlinks (`FileMutator.deleteRecursive` in Java uses `File.isDirectory()`
  which follows symlinks — see Route 7).

### 1.8 File-based bridge lease timing caveat

`Bridge.run()` releases its lease right after the native action returns,
**before** the UI callback runs. A queued second job could overwrite the same
result file while Java is still reading it. For duplicates this is minor
because results are rewritten on demand, but the general bridge fix is in
Route 6 (unique output paths per job/version or a read-safe lease lifetime).

---

## Suggested implementation phases

1. **Documentation + safety baseline** (this doc, atomic writes, root via
   `AppDirs`).
2. **C++ duplicate output v3**
   - lazy size buckets,
   - fewer reads for small files,
   - streamed atomic write,
   - keeper summary + reclaimable bytes + hardlink flag,
   - optional `stat` inode grouping.
3. **Java/XML duplicates UI**
   - group headers + separate related section,
   - multi-select non-keepers + reclaimable total,
   - no auto-rescan every tab open,
   - no nested scrolling `ScrollView` around the list.
4. **Safe delete/trash**
   - re-verification before delete,
   - free-space check,
   - explicit holding-vs-permanent policy.

## Verification checklist

- Create two identical files + one related name (`notes.txt`, `notes (1).txt`)
  in a scratch folder → one duplicate group, related group separate.
- Hardlink the duplicate (`ln`) → marked frees 0 / excluded from reclaimable.
- Two files same size, different content → never grouped.
- Simulate busy lease → old results still readable; no torn/partial file.
- Delete a non-keeper → keeper remains and bytes are freed or clearly held.
- Rotate phone while scan runs → no crash, previous result or progress shown.
- On device with ~1.5 GB free, confirm no scan/delete tries to duplicate a
  file larger than available space.
