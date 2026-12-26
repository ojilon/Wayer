// wayer_storage_cleaner — file-backed duplicate + related-file finder (v3).
// This file is the ROUTE ENTRY POINT; helpers live in src/duplicates/:
//
//   duplicate_finder.cpp   (here) public API + ordered scan pipeline
//   duplicates/scan_pipeline.cpp   steps 1-3: walk, hashes, byte-verified groups
//   duplicates/result_writer.cpp   steps 4-5: related groups + JSONL streaming
//   duplicates/hash_util.cpp       streaming hash / byte compare / name key
//   duplicates/temp_db.cpp         disposable SQLite staging + schema
//
// Route (Android -> JNI -> C++):
//   CleanerFragment.scan()
//     -> NativeEngine.findDuplicatesAsync(root, <module>/duplicates.json)
//     -> Bridge action ACTION_FIND_DUPLICATES=10
//     -> jni/wayer_engine.cpp
//     -> wayer::storage::find_duplicates_to_file(root, out_path)
//     -> run_duplicate_scan() below
//     -> Java DuplicateStore.open(out_path) pages rows from disk
//
// Scan pipeline (everything staged on disk, bounded memory):
//   1. walk root        -> temp SQLite `files` table (no all-file vector)
//   2. size filter      -> partial 4 KiB hash -> full streaming hash
//   3. full-hash groups -> byte-for-byte compare -> duplicate_groups
//   4. remaining files  -> related_groups scoped to (folder, name key)
//   5. stream header + one JSON row per file atomically to out_path
//
// Why a temp SQLite DB instead of vectors/maps:
//   - every list of paths/sizes lives on disk; SQLite groups/sorts with
//     temp_store=FILE and a small bounded cache;
//   - hashing/byte comparison streams files in fixed chunks;
//   - the output itself is line-oriented so the Android UI can page it from
//     disk without keeping all rows in memory.
//
// Grouping rules:
//   - duplicate_groups are byte-identical files (same size, same full hash,
//     confirmed by byte compare), regardless of filename/folder. Two matching
//     .gitignore files from different projects therefore land together here.
//   - related_groups are files in the SAME folder with the same normalized
//     filename stem but different bytes (e.g. notes.txt + notes.md). Different
//     projects' .gitignore files are NOT lumped together just by name.
//   - zero-byte files are skipped as duplicate candidates (nothing to reclaim).
#include <wayer/storage/cleaner.hpp>

#include <wayer/core/json_util.hpp>
#include <wayer/core/logging.hpp>

#include "duplicates/duplicates_internal.hpp"

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>

namespace wayer::storage {

namespace fs = std::filesystem;

namespace {

// Full scan pipeline shared by the string and file public entry points.
// Read top-to-bottom to follow one scan; each step reads/writes the temp DB.
bool run_duplicate_scan(const std::string& root_path, const std::string& out_path) {
    if (root_path.empty() || out_path.empty()) return false;

    using namespace duplicates_internal;

    constexpr const char* kTag = "DuplicateScan";
    // Temp DB sits next to the result file; TempScanDb removes it on return
    // (success, failure, or exception), so no temp data is left behind.
    TempScanDb temp(out_path + ".scan.tmp.sqlite");
    if (!temp.ready || !temp.db) {
        core::log::error(kTag, "temp DB open failed: " + temp.path);
        return false;
    }
    sqlite3* db = temp.db;

    // Each step logs the stage name on failure so logcat shows where a scan
    // stopped (bad path, disk full, walk error, result write error, ...).
    auto fail = [&](const char* stage) {
        core::log::error(kTag, std::string("scan failed at ") + stage +
                                   " (root=" + root_path + ", out=" + out_path + ")");
        return false;
    };

    if (!create_scan_schema(db)) return fail("create_schema");

    uint64_t scanned_files = 0;
    if (!insert_walked_files(db, root_path, scanned_files)) return fail("step1_walk"); // step 1
    if (!compute_partial_hashes(db)) return fail("step2a_partial_hash");               // step 2a
    if (!compute_full_hashes(db)) return fail("step2b_full_hash");                    // step 2b
    if (!detect_duplicate_groups(db)) return fail("step3_byte_confirm");              // step 3
    if (!write_result_file(db, root_path, out_path, scanned_files)) {
        return fail("step4_write_result");                                            // step 4-5
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Public entry points (contracts kept; see cleaner.hpp)
// ---------------------------------------------------------------------------

// Legacy string API: empty input -> error envelope. Otherwise writes the v3
// JSONL file to system temp, reads it back for callers expecting a string,
// then deletes the temp file. Not used by the current Android route.
std::string find_duplicates(const std::string& root_path) {
    if (root_path.empty()) {
        return R"({"status":"error","reason":"bad_args"})";
    }

    std::error_code ec;
    fs::path dir = fs::temp_directory_path(ec);
    if (ec || dir.empty()) dir = fs::current_path(ec);
    static std::atomic<uint64_t> sequence{0};
    const std::string out =
        (dir / ("wayer_dups_" + std::to_string(++sequence) + ".jsonl")).string();

    if (!run_duplicate_scan(root_path, out)) {
        std::error_code rm_ec;
        fs::remove(out, rm_ec);
        return R"({"status":"error","reason":"scan_failed"})";
    }

    std::ifstream in(out, std::ios::binary);
    std::string content;
    if (in) {
        in.seekg(0, std::ios::end);
        const auto size = in.tellg();
        if (size > 0) {
            content.resize(static_cast<size_t>(size));
            in.seekg(0, std::ios::beg);
            in.read(content.data(), static_cast<std::streamsize>(size));
        }
    }
    fs::remove(out, ec);
    if (!in && content.empty()) {
        return R"({"status":"error","reason":"read_failed"})";
    }
    return content;
}

// Primary Android route: result is written ONLY to out_path; the reply stays
// tiny ({"status":"ok","path":...}) so the JNI string never carries the index.
std::string find_duplicates_to_file(const std::string& root_path,
                                    const std::string& out_path) {
    if (root_path.empty() || out_path.empty()) {
        return R"({"status":"error","reason":"bad_args"})";
    }
    if (!run_duplicate_scan(root_path, out_path)) {
        return R"({"status":"error","reason":"write_failed"})";
    }
    return std::format(R"({{"status":"ok","path":"{}"}})",
                       core::json::escape(out_path));
}

} // namespace wayer::storage
