#pragma once
// Internal contracts for the file-backed duplicate scan (v3).
//
// ROUTE MAP (follow these files in order):
//   duplicate_finder.cpp   public entry points + run_duplicate_scan() route
//   scan_pipeline.cpp      steps 1-3: walk -> partial/full hash -> byte-verified
//                          duplicate groups (all state lives in a temp SQLite DB)
//   result_writer.cpp      step 4-5: related-name groups (same folder) +
//                          streaming JSONL output (header line + one row/file)
//   hash_util.cpp          streaming hash / byte compare / name key helpers
//   temp_db.cpp            temporary SQLite wrapper (bounded cache, FILE temp)
//
// Every helper here is internal to wayer_storage_cleaner; only the public
// functions in <wayer/storage/cleaner.hpp> are called from JNI.

#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace wayer::storage::duplicates_internal {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Hashing / metadata (hash_util.cpp)
// ---------------------------------------------------------------------------

// Partial hash reads only the first 4 KiB; full/byte compare stream 64 KiB.
constexpr size_t kPartialHashBytes = 4096;
constexpr size_t kFullHashBufferBytes = 64 * 1024;

int64_t now_unix();
int64_t file_mtime_unix(const fs::path& p);
bool hash_partial(const std::string& path, uint64_t size_hint, uint64_t& out);
bool hash_full(const std::string& path, uint64_t& out);
// Final truth for a duplicate group: hashes only nominate, bytes decide.
bool files_byte_equal(const std::string& a, const std::string& b);

// ---------------------------------------------------------------------------
// Temp SQLite staging (temp_db.cpp)
// ---------------------------------------------------------------------------

bool exec_sql(sqlite3* db, const char* sql);

// Small RAII prepared-statement wrapper used by the scan steps.
struct Stmt {
    sqlite3_stmt* st = nullptr;

    Stmt() = default;
    ~Stmt() { finalize(); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    // Release the compiled statement early; needed before writing a table
    // that an active read cursor on the same connection is still holding.
    void finalize() {
        if (st) {
            sqlite3_finalize(st);
            st = nullptr;
        }
    }

    bool prepare(sqlite3* db, const char* sql) {
        return sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK;
    }
    void reset() {
        if (!st) return;
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
    }
    bool bind_text(int index, const std::string& value) {
        return sqlite3_bind_text(st, index, value.c_str(),
                                 static_cast<int>(value.size()),
                                 SQLITE_TRANSIENT) == SQLITE_OK;
    }
    bool bind_i64(int index, int64_t value) {
        return sqlite3_bind_int64(st, index, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
    }
    bool step_row() { return st && sqlite3_step(st) == SQLITE_ROW; }
    bool step_done() { return st && sqlite3_step(st) == SQLITE_DONE; }
    int64_t col_i64(int index) {
        return st ? static_cast<int64_t>(sqlite3_column_int64(st, index)) : 0;
    }
    std::string col_text(int index) {
        if (!st) return {};
        const auto* p = sqlite3_column_text(st, index);
        if (!p) return {};
        return std::string(reinterpret_cast<const char*>(p),
                           static_cast<size_t>(sqlite3_column_bytes(st, index)));
    }
};

// Owns the disposable temp DB and its SQLite temp-file directory next to the
// result file and removes both on destruction, including early-return errors.
struct TempScanDb {
    std::string path;
    // SQLite's default temp dirs (/tmp, ".") are not writable inside the
    // Android app sandbox, so large sorts/index builds need this private dir.
    std::string tmp_dir;
    sqlite3* db = nullptr;
    bool ready = false;

    explicit TempScanDb(const std::string& db_path);
    ~TempScanDb();
    TempScanDb(const TempScanDb&) = delete;
    TempScanDb& operator=(const TempScanDb&) = delete;
};

bool create_scan_schema(sqlite3* db);

// ---------------------------------------------------------------------------
// Scan steps (scan_pipeline.cpp / result_writer.cpp)
// ---------------------------------------------------------------------------

// Step 1: walk root into `files` (one streaming pass, no path vector in RAM).
bool insert_walked_files(sqlite3* db, const std::string& root, uint64_t& scanned_files);
// Step 2a: partial-hash only files sharing a size with another file.
bool compute_partial_hashes(sqlite3* db);
// Step 2b: full-hash only files that also share the partial hash.
bool compute_full_hashes(sqlite3* db);
// Step 3: byte-confirm hash candidates and write dup_groups + dup_group_id.
bool detect_duplicate_groups(sqlite3* db);
// Steps 4-5: derive same-folder related groups and stream JSONL atomically.
bool write_result_file(sqlite3* db, const std::string& root,
                       const std::string& out_path, uint64_t scanned_files);

} // namespace wayer::storage::duplicates_internal
