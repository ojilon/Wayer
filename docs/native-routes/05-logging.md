# Route 5 — Runtime Logging for Debugging

## Current state

`native/core/src/logging.cpp` only forwards `info()` / `error()` to
`__android_log_print` on Android or `stderr` on host. The header comment says
“optional file under `app_paths().logs`”, but no file is ever written.

Meanwhile:
- `core::ensure_app_dirs()` creates `files/wayer/logs`,
- `InternalFragment` can browse the private app home, so logs are visible but
  the folder stays empty,
- Java uses scattered `android.util.Log` calls with tags like `WayerStorage`,
  `WayerNative`, `StorageController`,
- no timestamps, levels, job correlation, durations, or rotation,
- failures appear as small JSON reasons (`write_failed`, `invalid_root`) with
  no surrounding context.

On a 1.5 GB-free phone, logging must be bounded and rotated; unbounded logs
would themselves become a storage bug.

---

## Target design

### C++ logger

Provide levels and a small free-function API in `core`:

```cpp
namespace wayer::core::log {
enum class Level { Debug, Info, Warn, Error };
void write(Level level, std::string_view tag, std::string_view msg);
// convenience wrappers:
void debug(std::string_view tag, std::string_view msg);
void info(std::string_view tag, std::string_view msg);
void warn(std::string_view tag, std::string_view msg);
void error(std::string_view tag, std::string_view msg);
}
```

Line format:

```text
2026-12-23 10:15:02.184 I/duplicates job=42 files=128 groups=3 ms=845
```

Keep format simple and machine-readable enough to scan visually.

### Sinks

Always emit to:
- `__android_log_print` on Android (so `adb logcat -s Wayer*` still works),
- `stderr` on host builds.

Additionally, when `app_paths_initialized()`:
- append to `${app_paths().logs}/wayer.log`,
- guard writes with a `std::mutex`,
- rotate when file exceeds e.g. `512 KiB`:
  - keep at most `wayer.log.1` (or 2 old files),
  - rename old file before reopening,
- never throw from logger; if file open/write fails, fall back silently to
  logcat/stderr.

Rotation sketch:

```cpp
constexpr uint64_t kMaxLogBytes = 512 * 1024;

void write_file_line(const std::string& line) {
    if (!core::app_paths_initialized()) return;
    const fs::path log_path = fs::path(core::app_paths().logs) / "wayer.log";

    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::error_code ec;
    if (fs::exists(log_path, ec) && fs::file_size(log_path, ec) > kMaxLogBytes) {
        fs::rename(log_path, log_path.string() + ".1", ec);
        // if rename fails, remove or truncate best-effort
    }
    std::ofstream out(log_path, std::ios::binary | std::ios::app);
    if (out) out << line << '\n';
}
```

Note: with open-per-write, `fs::file_size` per line is one extra syscall; log
volume is low (job events/errors), so acceptable. If logging becomes hot,
keep a counter/size cache and rotate under the same mutex.

### Levels and runtime control

- Compile default level `Info` (or `Debug` in debug builds).
- Optional runtime `setLevel()` from a future config file (CFG/TOML) or JNI
  action.
- `debug`: detailed paths, cache hits, per-stage counts.
- `info`: action start/finish, build/scan summary, init paths, permission state.
- `warn`: busy lease, missing/corrupt cache, incomplete scan, fallback copy.
- `error`: I/O failures, invalid root, native exceptions, JSON errors.

### Logging at the JNI router

In `route_action` (or a wrapper around it), log once per action:
- action id/name, payload bytes (not full contents if paths may be sensitive),
- elapsed milliseconds,
- result status (`ok` / `error` / `unknown_action`),
- never log entire result JSON.

Example:

```cpp
const auto t0 = std::chrono::steady_clock::now();
std::string result = dispatch(action_id, payload);
const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - t0).count();
core::log::info("WayerEngine",
                std::format("action={} bytes={} ms={}", action_id,
                            payload.size(), ms));
```

For domain-specific jobs, log counts too:
- duplicates: files walked, candidate buckets, groups, reclaimable bytes,
- index: files indexed, skipped, bytes written, duration,
- search: query terms, matches kept/total, source (index/live).

### Java logging

Create one static wrapper, e.g. `core/WayerLog.java`:

```java
public final class WayerLog {
    public static void i(String tag, String msg) {
        android.util.Log.i(tag, msg);
        // optional: forward important events to native ACTION_LOG later
    }
    // d/w/e similarly
    private WayerLog() {}
}
```

Do not send every UI event over JNI. Either keep Java logs in logcat and C++
logs in both logcat + private file, or add a single low-volume `ACTION_LOG`
action for important Java events (permission state, job start failure). Avoid
OOP; static functions are enough.

### Debugging workflow on phone

1. Reproduce issue.
2. Open **Internals** → `logs/wayer.log`.
3. `DocumentActivity` shows the log (now safe/capped; see Route 4).
4. Copy/share log if needed.
5. `adb logcat -s Wayer*` still works when connected to PC.

Keep logs free of secrets/tokens; file paths are local but avoid dumping
entire file contents.

---

## What to log for each route

| Route | Useful log lines |
|-------|------------------|
| Init paths | root/cache/temp/logs ready flags, manifest path |
| Duplicates | walk count, group count, bytes reclaimable, stage durations |
| Index | root, file count, skipped/errors, complete flag, bytes |
| Search | query term count, source, kept/truncated, elapsed ms |
| Preview | format detected, shown/size, encoding conversion, parse valid |
| Mutations | source/destination (debug), reason on failure, free-space check |
| Bridge | lease denied/busy, action error reason |

---

## Verification checklist

- Log file exists after first native call and rotates at threshold, never
  grows unbounded.
- Logging before `initAppPaths` does not crash and still reaches logcat.
- Concurrent native callers don’t interleave partial lines (mutex).
- Error paths (`invalid_root`, `write_failed`, busy lease) are explainable from
  log file alone.
- `Internals` can open and read `wayer.log` without parse crash.
