// Disposable temp SQLite staging for the duplicate scan (v3).
//
// Every list of paths/sizes/hashes lives on disk in this DB; SQLite groups and
// sorts with temp_store=FILE and a small 2 MiB page cache, so the scan does
// not grow a vector of all scanned files in RAM.

#include "duplicates_internal.hpp"

#include <filesystem>
#include <system_error>

namespace wayer::storage::duplicates_internal {

bool exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    return rc == SQLITE_OK;
}

namespace {
void remove_db_files(const std::string& path) {
    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(path + "-journal", ec);
    fs::remove(path + "-wal", ec);
    fs::remove(path + "-shm", ec);
}
} // namespace

TempScanDb::TempScanDb(const std::string& db_path)
    : path(db_path), tmp_dir(db_path + ".tmpdir") {
    std::error_code ec;
    const fs::path p(path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);

    // Clear leftovers from an interrupted scan; safe because these are our
    // private temp paths next to the result file.
    remove_db_files(path);
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    const int open_rc = sqlite3_open_v2(
        path.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
        nullptr);
    if (open_rc != SQLITE_OK) {
        if (db) sqlite3_close(db);
        db = nullptr;
        return;
    }

    // Keep sorting/grouping on disk and the cache small. journal_mode=OFF is
    // fine for disposable temp data; synchronous=OFF avoids fsync churn.
    // Point SQLite's temp files at our private dir: Android has no writable
    // /tmp, so large index builds otherwise fail with SQLITE_IOERR (disk I/O).
    ready =
        exec_sql(db, "PRAGMA journal_mode = OFF;") &&
        exec_sql(db, "PRAGMA synchronous = OFF;") &&
        exec_sql(db, "PRAGMA temp_store = FILE;") &&
        exec_sql(db, "PRAGMA cache_size = -2048;") &&
        exec_sql(db, "PRAGMA locking_mode = EXCLUSIVE;");

    if (ready) {
        char* pragma = sqlite3_mprintf("PRAGMA temp_store_directory = %Q;", tmp_dir.c_str());
        const bool temp_dir_ok = pragma != nullptr && exec_sql(db, pragma);
        sqlite3_free(pragma);
        ready = temp_dir_ok;
    }
}

TempScanDb::~TempScanDb() {
    if (db) sqlite3_close(db);
    remove_db_files(path);
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
}

bool create_scan_schema(sqlite3* db) {
    // files: one row per scanned file; hashes/group ids filled in later steps.
    // dup_groups: one row per byte-verified duplicate group (keep_id = keeper).
    return exec_sql(db,
        "CREATE TABLE files ("
        "  id INTEGER PRIMARY KEY,"
        "  path TEXT NOT NULL,"
        "  size INTEGER NOT NULL,"
        "  mtime INTEGER NOT NULL,"
        "  parent TEXT NOT NULL,"
        "  name_key TEXT NOT NULL,"
        "  partial_hash INTEGER,"
        "  full_hash INTEGER,"
        "  dup_group_id INTEGER"
        ");"
        "CREATE TABLE dup_groups ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  size INTEGER NOT NULL,"
        "  keep_id INTEGER NOT NULL,"
        "  file_count INTEGER NOT NULL,"
        "  reclaimable_bytes INTEGER NOT NULL"
        ");"
        // Step 3 writes memberships here while the files SELECT is active,
        // then copies them to files.dup_group_id after the cursor closes
        // (updating `files` while reading it can fail with SQLITE_LOCKED).
        "CREATE TABLE dup_members ("
        "  group_id INTEGER NOT NULL,"
        "  file_id INTEGER NOT NULL,"
        "  PRIMARY KEY (group_id, file_id)"
        ");");
}

} // namespace wayer::storage::duplicates_internal
