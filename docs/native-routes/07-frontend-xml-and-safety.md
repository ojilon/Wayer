# Route 7 — Thin Java/XML Front End, Safety & Cleanup

The project rule: **UI controls views; pure logic goes to C++ (or pure static
helpers when it is strictly UI formatting).** OOP is normal for Android
`Fragment`, `Activity`, `Adapter`, `ViewHolder`; avoid extra service classes
with mutable state for logic that can be plain functions/structs.

---

## Current Java/XML findings

| File | Issue | Direction |
|------|-------|-----------|
| `CleanerFragment.java` | 458 lines: reads `duplicates.json`, parses groups, flattens related + exact groups, `pickKeeper()`, formats sizes/dates, handles trash, auto-scans twice on open | Move grouping/keeper/summary/reclaimable bytes to C++ output v3; Java renders group headers, selects non-keepers, dispatches confirmed delete |
| `FilesFragment.java` | Parses list JSON; computes `boolean isDir = !name.contains(".")` — **bug**: folder `v1.2`, `backup.old`, `.hidden` misclassified; no sizes/mtimes | Fix `list_files` to return metadata objects `{name,is_dir,size,mtime}`; sort dirs first; render in thin adapter |
| `FilesFragment.java` | Search result parsing and previous/cached logic in fragment; action ID local constant | Share response DTO/helper; use `NativeEngine.ACTION_*`; move ranker to C++ |
| `CleanerFragment.java`, `HomeFragment.java`, `StorageFragment.java`, `InternalFragment.java` | `formatSize()` duplicated 4×; `formatDate` in Cleaner | One static `util/Format.java` (pure UI formatting, no OOP needed) |
| `FileMutator.java` | Recursive delete in Java; `File.isDirectory()` follows symlinks; cross-volume copy no free-space check; `FileWriter` default charset in callers | Guard canonical path + symlink; iterative delete; free-space check; eventually route mutations through native safety layer |
| `OrganizeHelper.java` | Writes plan JSON in Java with platform default charset (`FileWriter`) | Use UTF-8; move plan construction/validation to C++ later |
| `TransferFragment.java` | ~998 lines mixing UI, queue, network, index search, save-folder logic | Split pure state/formatting helpers out of fragment; keep network in Java by project rule |
| `fragment_cleaner.xml` | `RecyclerView` inside `ScrollView` with `nestedScrollingEnabled="false"` → all rows inflated, poor recycling | Make `RecyclerView` the scroll container or use `ConcatAdapter` for headers |
| `activity_document.xml` | Single `TextView` + `ScrollingMovementMethod` for all docs | Line `RecyclerView` for medium/large text; keep single TextView only for tiny docs |
| `strings.xml` | Hardcoded UI strings remain in Java (toasts, scan states, labels); `Â·` mojibake in `session_stats` | Move user-visible strings to XML; use `\u00B7` or UTF-8 `·` correctly |
| `FileAdapter.java` | `notifyDataSetChanged()` everywhere; selection mode exists but cleaner doesn't use it | Use `DiffUtil`/`ListAdapter` or targeted notify; reuse selection mode for duplicates |
| `MainActivity.java` / manifest | Missing `MANAGE_EXTERNAL_STORAGE` declaration; permission check not gating scan UI | Add manifest permission; gate scans on `Environment.isExternalStorageManager()`; show clear state |
| `StorageController.java`, `FileSearcher.java`, `FileNavigator.java`, `FolderSkipController.java` | Appear unused by current callers (verify before removing) | Delete dead code or mark as deprecated learning examples; keep repo focused |
| `app/src/main/cpp/wayer_native.cpp` | Legacy unused JNI entry point | Remove after confirming Gradle path uses `native/CMakeLists.txt` only |

---

## Fix `FilesFragment` directory detection (high-value quick win)

Current:

```java
String fullPath = ...;
boolean isDir = !name.contains(".");
```

That assumes any filename with a dot is a file. Folders can legally contain
dots; files can have no extension. Current native `list_files` returns only
names:

```json
{"files": ["DCIM", "notes.txt"]}
```

Change contract to:

```json
{
  "files": [
    {"name": "DCIM", "is_dir": true, "size": 0, "mtime": 1710000000},
    {"name": "notes.txt", "is_dir": false, "size": 1234, "mtime": 1710000000}
  ],
  "truncated": false
}
```

`list_files.cpp` already iterates `fs::directory_entry`; add
`entry.is_directory(ec)`, `entry.file_size(ec)`, mtime conversion. Sort
folders first, then case-insensitive name. Java parses fields directly; no
path heuristic.

---

## XML performance and UX notes

### Cleaner list

Avoid:

```xml
<ScrollView>
  <LinearLayout>
    <RecyclerView android:nestedScrollingEnabled="false"/>
  </LinearLayout>
</ScrollView>
```

Use a single `RecyclerView` with an adapter that supports:
- group header view type,
- file row view type,
- related-section header/rows (disabled selection).

Or `ConcatAdapter` combining header adapters and a file adapter. This keeps
memory flat for long duplicate lists (important on low-RAM/low-storage phone).

### Document viewer

For JSON/text, render lines in a `RecyclerView` with:
- line number + line content in a monospace `TextView`,
- `Spannable` colors for JSON tokens (keys, strings, numbers, booleans),
- optional horizontal scroll container,
- cap line length / wrap policy so one minified line doesn't blow layout.

Parsing/pretty-printing stays in C++ preview module; Java only colors/renders.

### Strings

Move UI text from Java into `res/values/strings.xml`, including scan states,
error toasts, and dialogs. Keep `strings.xml` valid UTF-8; replace mojibake
`Â·` with proper `·` (or `\u00B7`).

### Card grid / tabs

The Cleaner card grid is fixed-size; nested RecyclerView there is okay. The
infinite/file lists are the ones that must recycle properly.

---

## File mutation safety (Java + future native)

`FileMutator` is currently the single place for create/rename/delete/moveToTrash.
Even before moving it to C++, harden it:

### 1. Symlink-safe recursive delete

`File.isDirectory()` follows symlinks, so `deleteRecursive` can descend into a
symlink target outside the chosen folder. Use `java.nio.file.Files`:

```java
Path path = Paths.get(fullPath);
if (Files.isSymbolicLink(path)) {
    Files.delete(path); // removes the link only
    return true;
}
```

Prefer iterative stack/queue (explicit `ArrayDeque`) over recursion to avoid
stack overflow on deep trees.

### 2. Never delete outside allowed root

Resolve canonical/real paths and verify the target is inside the expected root
(e.g. shared storage root when cleaning there, or private app root for internal
files). Refuse `/`, storage root, and trash root itself.

### 3. Rename/move correctness

`File.renameTo` is platform-dependent and returns boolean without reason. Use
`Files.move(src, dst, StandardCopyOption.ATOMIC_MOVE)` where same filesystem,
fallback to non-atomic move or copy with explicit cross-volume handling. Handle
`FileAlreadyExistsException` instead of check-then-rename race.

### 4. Free-space check before copy

Any copy fallback (like `copyFileBytes`) must check free space from `statvfs`
(or native equivalent) and abort if `free < fileSize + margin`. With 1.5 GB
free this is essential.

### 5. Charset and filename sanitization

- Always write text files with `StandardCharsets.UTF_8`.
- `TextSanitizer.replaceSpacesWithUnderscores` is applied to create/rename;
  decide whether silently rewriting user names is desired. For a file manager,
  users often expect the exact name they typed. Keep sanitization for transfer
  protocol basenames only, or make it explicit UX choice.

### 6. Validation

Reject names containing `/`, NUL, `.` / `..` as path components, empty names,
or reserved filenames where relevant. Check target parent is actually a
directory before creating.

---

## Java OOP boundaries (practical)

| Layer | OOP? | Logic? |
|-------|------|--------|
| `Activity` / `Fragment` | yes (Android requirement) | Dispatch/bind only; no grouping/ranking/safety decisions |
| `Adapter` / `ViewHolder` | yes | Rendering rows only; selection state can be a tiny data holder |
| Bridge classes (`NativeEngine`, `Bridge`, `PathRegistry`) | static/utility + minimal synchronized maps | unavoidable boundary/transport; keep thin |
| Pure helpers (`Format`, `JsonUi`, `FileNames`) | static methods | UI formatting/validation only |
| C++ modules (`core`, `storage`, `preview`, ...) | free functions + plain structs | algorithms, parsing, safety, filesystem operations |

If a Java method grows branches that decide *what is a duplicate*, *what rank
a search result gets*, *what is safe to delete*, or *how to parse file
formats*, it belongs in C++ (or at minimum a pure static tested Java function
when tightly UI-coupled).

---

## Suggested cleanup order

1. Add manifest permission + permission state gate; replace hardcoded roots
   with `AppDirs.externalRoot()`.
2. Fix `list_files` metadata contract + `FilesFragment` parsing/sorting.
3. Extract `Format.size()` / shared UI formatting; move hardcoded strings to XML.
4. Fix `fragment_cleaner.xml` list scrolling + group headers; reuse selection.
5. Harden `FileMutator` symlink/free-space/charset; then move mutation safety
   to native when safe-delete route is ready.
6. Remove dead classes/files after grep confirmation.
7. Split `TransferFragment` pure pieces gradually, keeping protocol tests green.

## Verification checklist

- Folder named `v1.2` shows as folder; file named `README` shows as file.
- Long duplicate list scrolls smoothly; no all-rows inflation.
- Deep folder delete with symlink does not touch symlink target.
- Create/rename preserves intended filename; plan JSON is valid UTF-8.
- All user-visible strings from touched screens live in `strings.xml`.
- Unit tests pass; no new Android-only logic hidden in pure helpers.
