# Route 4 — Text, JSON and Config Preview / Rendering

## Current route

```text
FileOpenHelper.open(context, path)
  → image extensions  → ImageActivity
  → video extensions  → VideoActivity
  → everything else   → DocumentActivity

DocumentActivity.loadPreview()
  → NativeEngine.readTextFileAsync(path, 64 KiB)
  → ACTION_READ_TEXT_FILE=19
  → payload "path|max_bytes"
  → wayer::preview::read_text_file(path, max_bytes)
      - refuse missing / not regular file
      - read min(size, max_bytes) into std::string
      - if any '\0' → binary metadata only
      - split on '\n', strip '\r'
      - return JSON {"path","size","truncated","line_count","lines":[...]}
  → Java org.json parses response
  → joins lines with '\n' into one StringBuilder
  → sets one TextView with monospace + ScrollingMovementMethod
```

Files:
`native/preview/src/preview.cpp`,
`app/src/main/java/com/example/wayer/ui/DocumentActivity.java`,
`app/src/main/res/layout/activity_document.xml`,
`app/src/main/java/com/example/wayer/ui/FileOpenHelper.java`,
`app/src/main/java/com/example/wayer/ui/InternalFragment.java`.

---

## Current problems

### 4.1 JSON is displayed raw, not pretty

A minified JSON file is shown as one long wrapped line in a `TextView` with
no indentation or syntax color. Opening app internals (`paths.json`,
`stats` snapshot, index, organize reports) is hard to read and looks broken.
`DocumentActivity` has no format detection at all.

### 4.2 Encoding / UTF-8 hazards can crash or corrupt

- `json::escape()` emits bytes ≥ 0x20 unchanged. A non-UTF-8 text file
  (Latin-1, GBK, UTF-16) produces invalid UTF-8 inside the JSON response.
- `NewStringUTF()` expects modified UTF-8, not standard UTF-8. Supplementary
  Unicode (emoji) and invalid bytes can be mangled or cause JNI issues.
- Binary detection only checks for NUL bytes:
  - UTF-16 text contains NULs → falsely refused as binary,
  - Latin-1/GBK has no NULs → treated as text and corrupts JSON.
- Cutting at 64 KiB can split a multi-byte UTF-8 sequence, leaving invalid
  tail bytes.

This is a real crash/corruption path through JNI, not just cosmetic.

### 4.3 Wrong / misleading metadata

- `truncated` message prints `size` (total file size) after “truncated after
  … bytes”, not the shown bytes.
- Line splitting adds an extra empty line when a file ends with `\n`.
- `line_count` can be large for 64 KiB of JSON; one huge `TextView` janks.
- `ScrollingMovementMethod` on a large monospace `TextView` is heavy.

### 4.4 Double JSON layer for text content

C++ returns JSON whose strings contain escaped file text; Java parses it,
joins lines, and renders. For 64 KiB it works, but for larger previews the
JSON overhead and Java string copies grow. A better contract separates
metadata from display-ready text and caps line count/length.

### 4.5 Viewer routing is too coarse

Every non-image/video extension goes to `DocumentActivity`, including PDF,
DOCX, ZIP, APK. Those show binary metadata or nonsense instead of a clear
“format not previewable yet” message. `FileOpenHelper` should at least group
known binary document types separately.

---

## Suggested preview contract

Keep preview read-only and capped. Return format + normalized content:

```json
{
  "path": "/storage/emulated/0/.../config.json",
  "format": "json",
  "size": 12043,
  "shown_bytes": 12043,
  "truncated": false,
  "valid": true,
  "error": "",
  "text": "{\n  \"name\": \"Wayer\"\n}"
}
```

For very large files use `lines` or pages instead of one huge `text` field;
keep the byte cap (64 KiB default, 256 KiB hard max).

### Format detection

1. Extension lowercased: `.json`, `.jsonl` / `.ndjson`, `.toml`, `.cfg` /
   `.ini` / `.conf`, `.yaml` / `.yml`, `.xml`, `.md`, `.txt`, `.csv`, `.log`.
2. Magic/content sniff fallback:
   - BOM checks for UTF-8 / UTF-16 LE / UTF-16 BE,
   - after trimming leading whitespace, `{` or `[` with `.json` hint → JSON,
   - NUL byte → binary (unless UTF-16 BOM detected).
3. Return `format` and `binary`/`valid` flags; Java chooses renderer.

### Encoding normalization in C++

- Decode UTF-8 bytes; replace invalid sequences with U+FFFD (never pass raw
  invalid bytes into JSON or JNI).
- Detect and convert UTF-16 LE/BE with BOM to UTF-8.
- Strip BOM from displayed text.
- Truncate at a valid UTF-8 codepoint boundary, not in the middle of a
  multi-byte sequence.
- Recompute `shown_bytes` after normalization. Report both `size` and
  `shown_bytes`; UI says “showing first X of Y bytes”.

### JSON pretty-printing with nlohmann/json

`nlohmann/json` is already vendored and linked where needed. For a capped
preview (say 64 KiB decoded UTF-8), parsing is safe enough, but still guard
exceptions and depth/size:

```cpp
std::string format_json_preview(const std::string& raw, bool& valid,
                                std::string& error) {
    valid = false;
    error.clear();
    try {
        auto parsed = nlohmann::json::parse(raw);
        valid = true;
        return parsed.dump(2);
    } catch (const nlohmann::json::parse_error& e) {
        error = e.what();
        return raw;
    } catch (const std::exception& e) {
        error = e.what();
        return raw;
    }
}
```

Notes:
- For `.jsonl` / `.ndjson`, parse line by line (pretty each JSON object) or
  just display raw with line numbers if a line is not valid JSON.
- For `.toml` / `.cfg` / `.yaml`: **do not parse structurally yet** unless
  there is a clear feature need. Display normalized text with syntax coloring
  in Java. Rationale in
  [02-indexing-and-config-formats.md](02-indexing-and-config-formats.md):
  YAML parsers are large/complex; TOML/CFG can wait until a real config
  feature consumes them.
- For invalid JSON, return `valid: false`, `error` with line/column, and raw
  text so the user still sees the file content instead of “Cannot preview”.

### JNI-safe text transport

Do **not** put arbitrary file contents into `NewStringUTF`. Either:
- normalize to valid UTF-8 and use the safe UTF-16 conversion helper from
  Route 6, or
- for large documents, have C++ write a preview file under temp/cache and
  return `{status, path}`; Java reads using UTF-8 decoder.

Since preview is capped at 64–256 KiB, inline response is acceptable once
conversion is safe.

### Java / XML rendering

Keep `DocumentActivity` thin:
- `RecyclerView` with a line adapter for medium/long text (line number +
  syntax-colored `TextView` via `Spannable`).
- Single `TextView` only for tiny documents.
- Wrap long lines; optionally horizontal scroll for JSON/code.
- Header shows format, bytes, truncated state, parse error.
- `DocumentActivity` layout `activity_document.xml` currently has one TextView;
  add a `RecyclerView` container or replace content view by mode.
- JSON colors: keys, strings, numbers, booleans/null, punctuation. Coloring
  logic should be simple token scanning in Java (UI concern) or C++ can return
  spans; start with a small Java `JsonColors` formatter, keep parsing in C++.
- For app JSON internals (`stats`, `duplicates` results) the preview cap can
  cut the file mid-JSON; if `format=json` and `truncated=true`, show a clear
  “large file — pretty preview limited to first X bytes” message and do not
  claim invalid JSON if parsing failed due to truncation.

### FileOpenHelper routing

Classify before launching:
- images / videos as today,
- text-like preview → `DocumentActivity`,
- known rich binary (`pdf`, `docx`, `epub`, `zip`, etc.) → `DocumentActivity`
  with an explicit “rich format not supported yet” placeholder (future
  third_party engine),
- unknown binary → metadata dialog instead of dumping bytes.

---

## Verification checklist

- Minified JSON renders indented and colored; invalid JSON shows raw text +
  parse error, no crash.
- File with emoji in path/content renders correctly and round-trips through
  JNI.
- UTF-16 LE/BE BOM text previews correctly; binary with NUL refused.
- Latin-1/invalid UTF-8 bytes are replaced with U+FFFD, JSON response remains
  valid.
- Truncated preview says exactly how many bytes are shown, and never splits a
  UTF-8 codepoint.
- 64 KiB JSON in a RecyclerView scrolls smoothly, no `TextView` jank/ANR.
- File ending with newline does not show an extra blank line.
- PDF/DOCX/ZIP show a clear unsupported/preview metadata state.
