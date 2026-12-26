# Route 6 — JNI Boundary and Java ↔ Native Bridge

## Current structure

```text
native/jni/wayer_engine.cpp
  - ACTION_* integer constants (duplicated in NativeEngine.java)
  - split_payload / split_trailing_number helpers
  - init_app_paths helper (writes paths.json)
  - route_action(action_id, payload) switch
  - JNIEXPORT:
      Java_com_example_wayer_bridge_NativeEngine_initEngine
      Java_com_example_wayer_bridge_NativeEngine_processAction
```

Java side:
- `bridge/NativeEngine.java` — static action constants + wrappers.
- `bridge/Bridge.java` — single-thread executor, callback back on main
  thread, lease wrapper around a call.
- `bridge/FileLeases.java` — in-memory path→owner lease with timeout.
- `bridge/PathRegistry.java`, `PathCache.java`, `NativeCache.java`, `Stats.java`.

This is already a good direction: one JNI doorway, thin router, file-backed
large results. The improvements below harden the boundary and make it easier
to test and extend.

---

## Problems

### 6.1 Action IDs duplicated across languages

`NativeEngine.java` and `wayer_engine.cpp` each define `ACTION_*`. Drift is
real:
- Java still has `ACTION_GET_STORAGE_STATS = 7`, retired in C++.
- `FilesFragment` defines private `ACTION_LIST_FILES = 3`; `StorageController`
  hardcodes `3` and `5`.
- Mismatch would route to the wrong action or `unknown_action`.

Options:
1. Keep constants but make `NativeEngine` the only Java source and remove dead
   IDs; add a CI check/test or generate both from one source.
2. Best long-term: a tiny `native/jni/actions.hpp` (or JSON) as source of truth
   and a Gradle task generates Java constants, or a unit test compares a
   generated resource. Avoid adding complexity before the routes settle; at
   minimum delete retired IDs and hardcoded numbers.

### 6.2 Pipe-delimited payloads are fragile

Current payload examples:
- `root|out`
- `root|min_bytes|max_results|out`
- `out|max|query…`
- `path|max_bytes`

Paths are allowed to contain `|` on Linux/Android. Current code handles query
last for search, but root/out paths containing `|` break. It also forces
parsing helpers and positional arguments that get unreadable as options grow.

Prefer small JSON payloads (nlohmann/json is already vendored):

```java
JSONObject p = new JSONObject()
    .put("root", root)
    .put("out", out);
Bridge.run(NativeEngine.ACTION_FIND_DUPLICATES, p.toString(), out, "duplicates", cb);
```

```cpp
auto args = nlohmann::json::parse(payload, nullptr, false);
if (args.is_discarded() || !args.is_object()) {
    return R"({"status":"error","reason":"bad_payload"})";
}
const std::string root = args.value("root", "");
const std::string out = args.value("out", "");
```

This safely supports quotes, newlines, non-ASCII, and future typed options.
Payload construction/parsing overhead is negligible compared with file I/O.
Keep the response contract `{status, path}` / `{status:"error", reason}`.

### 6.3 UTF-8 boundary is unsafe

`GetStringUTFChars()` / `NewStringUTF()` use **modified UTF-8**, not standard
UTF-8. Our C++ modules work with standard UTF-8 (filesystem bytes, JSON
output, `std::format`). Issues:
- supplementary characters (emoji, non-BMP) are encoded as surrogate pairs in
  modified UTF-8 (6 bytes) vs 4 bytes standard UTF-8, causing mismatch in
  JSON/parsers,
- invalid UTF-8 bytes in file contents/paths can break `NewStringUTF`,
- embedded NUL cannot pass through modified UTF-8 safely.

Solution: convert at the JNI edge using UTF-16 (`jchar`):

```cpp
// Sketch: Java String -> standard UTF-8
std::string jstring_to_utf8(JNIEnv* env, jstring s) {
    if (!s) return {};
    const jsize n = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    if (!chars) return {};

    std::string out;
    for (jsize i = 0; i < n; ++i) {
        uint32_t cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n) {
            uint32_t lo = chars[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        // append UTF-8 bytes for cp (shift/mask encoding)
    }
    env->ReleaseStringChars(s, chars);
    return out;
}
```

And reverse: decode standard UTF-8 to UTF-16 `jchar` vector (replacing invalid
bytes with U+FFFD), then `env->NewString(data, len)`. Keep both helpers in a
small `jni/jni_utf8.*` file; nothing outside `jni/` includes `<jni.h>`.

This is a great bit-level exercise:
- UTF-16 surrogate pair: `0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00)`;
- UTF-8 encoding masks: `0xE0 | (cp >> 12)`, `0x80 | ((cp >> 6) & 0x3F)`,
  `0x80 | (cp & 0x3F)` (already visible in `index.cpp` `append_utf8`).

### 6.4 No exception barrier / null check

A C++ exception escaping through `JNIEXPORT` can terminate the process.
`std::format`, allocations, `std::filesystem`, nlohmann parse, etc. can throw
in theory. Also `GetStringUTFChars(payload, ...)` is called without null check.

Wrap dispatch:

```cpp
JNIEXPORT jstring JNICALL
Java_com_example_wayer_bridge_NativeEngine_processAction(
    JNIEnv* env, jclass, jint action_id, jstring payload) {
    const std::string input = jstring_to_utf8(env, payload);

    std::string response;
    try {
        response = route_action(static_cast<int>(action_id), input);
    } catch (const std::exception& e) {
        response = std::format(
            R"({{"status":"error","reason":"native_exception","detail":"{}"}})",
            wayer::core::json::escape(e.what()));
    } catch (...) {
        response = R"({"status":"error","reason":"native_exception"})";
    }
    return utf8_to_jstring(env, response);
}
```

If `NewString` fails due to OOM, it returns null and sets a Java exception;
check for that if alignment/GC pressure matters.

### 6.5 Split router from JNI glue for testability

Suggested layout:

```text
native/jni/
  actions.hpp        // single source of action IDs (C++ router; Java needs mirror/generated)
  action_router.hpp
  action_router.cpp  // route_action only; no <jni.h>, can be host-tested
  jni_utf8.hpp/.cpp  // safe String <-> UTF-8 conversion; only file using jchar helpers
  wayer_engine.cpp   // JNIEXPORT entry points only
```

`action_router` can be unit-tested on host with a fake app root; `wayer_engine.cpp`
stays tiny. Ensure no domain logic creeps into JNI; route only + logging.

### 6.6 Bridge lease lifetime issue

`Bridge.run(...)` releases the lease in a `finally` block right after
`NativeEngine.processAction(...)`, then posts the callback to the main thread:

```java
try {
    result = NativeEngine.processAction(actionId, payload);
} finally {
    if (leasePath != null) FileLeases.release(leasePath, owner);
}
String done = result;
mainHandler.post(() -> callback.onResult(done));
```

Because the single executor is now free, the next queued job can start and
write the same `leasePath` while the previous callback (or UI) is still
reading that result file. Use one of:
- **unique output paths per job** (e.g. include job id/version or timestamp),
  so old readers keep their old file,
- **keep the lease until Java finishes reading** (callback must release, with
  error/exception paths carefully handled),
- **read the result inside `Bridge.run`** before releasing, passing content or
  an immutable snapshot to callback (but big files should not load into Java
  memory).

Also note `FileLeases` map never prunes expired entries until paths are
touched; small leak, acceptable, but add periodic cleanup or on acquire.

### 6.7 Cache invalidation race

`NativeCache.invalidateStatsSnapshot(context)` directly deletes both the
stats snapshot and the index file in Java, then also sends async native
invalidation actions. If a native search/index build is running, direct Java
deletes can race with native readers/writers. Prefer:
- route invalidation only through native under leases,
- delete via the same single executor (or native action),
- don't check-then-delete in two layers.

### 6.8 Legacy/dead native artifacts

- `app/src/main/cpp/wayer_native.cpp` defines an older JNI symbol
  `Java_com_example_wayer_NativeBridge_getEngineVersion` not used by the
  current build. The active build points at `native/CMakeLists.txt`.
- `settings.gradle` includes `':native'`; verify whether that project is
  actually needed (no `native/build.gradle` is present). Clean up cautiously
  after checking Gradle configuration; don't break builds.

---

## Safety rules for adding C/C++ code

- Prefer C++ RAII and `std::filesystem` with `std::error_code`; use C only
  for third-party libs (like SQLite amalgamation) or tiny POSIX calls wrapped
  by RAII.
- No raw `new/delete` or manual `malloc/free` in app logic; use `std::vector`,
  `std::string`, `std::array`, `std::unique_ptr`.
- Avoid C-style parsing of JSON/TOML; use vendored `nlohmann/json` for real
  JSON, a tiny tested parser for simple CFG.
- Check every syscall/file operation; handle partial reads/writes and errors.
- Bound every read (size limit), every loop (depth/count limit), every output.
- Validate paths before mutation; resolve canonical paths; reject symlinks for
  recursive operations.
- For POSIX `open` flags, combine bitmask flags explicitly with `|` and check
  return values; e.g. `O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC`. Understand each
  bit before copying examples.
- Never throw across JNI; catch at boundary.

---

## Verification checklist

- Action ID mismatch impossible or covered by test; no dead ID calls.
- Paths containing spaces, quotes, unicode, and `|` work in payloads.
- Emoji/non-BMP filenames and file content round-trip correctly.
- Invalid UTF-8 in payload/result cannot crash JNI; replaced/handled cleanly.
- C++ exception in a route returns JSON error, app stays alive.
- Overlapping jobs writing result path never let UI read wrong/torn result
  (unique path or long-lived lease).
- `./gradlew :app:testDebugUnitTest` still passes and native builds in CI.
