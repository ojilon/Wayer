// Duplicate scan steps 1-3 (v3, file-backed).
//
//   1. insert_walked_files()     walk root -> temp SQLite `files` table
//   2. compute_partial_hashes()  size-shared files -> 4 KiB partial hash
//      compute_full_hashes()     partial-shared files -> 64 KiB streaming hash
//   3. detect_duplicate_groups() hash-shared files -> byte compare -> dup_groups
//
// Controlled by the caller (duplicate_finder.cpp), which owns the temp DB.
// Related-name grouping and output streaming live in result_writer.cpp.

#include "duplicates_internal.hpp"

#include <wayer/core/logging.hpp>
#include <wayer/storage/cleaner.hpp>
#include <wayer/storage/walker.hpp>

#include <algorithm>
#include <utility>
#include <vector>

namespace wayer::storage::duplicates_internal {

// ---------------------------------------------------------------------------
// Step 1 — walk the filesystem into the temp DB (one streaming pass)
// ---------------------------------------------------------------------------

bool insert_walked_files(sqlite3* db, const std::string& root, uint64_t& scanned_files) {
    if (!exec_sql(db, "BEGIN IMMEDIATE;")) return false;

    Stmt ins;
    if (!ins.prepare(db,
            "INSERT INTO files(path, size, mtime, parent, name_key) "
            "VALUES (?, ?, ?, ?, ?);")) {
        exec_sql(db, "ROLLBACK;");
        return false;
    }

    bool ok = true;
    scanned_files = 0;
    walk_files(root, [&](const fs::directory_entry& entry) {
        if (!ok) return;

        std::error_code ec;
        uint64_t size = entry.file_size(ec);
        if (ec) {
            ec.clear();
            size = 0;
        }

        const fs::path& p = entry.path();
        const std::string name = p.filename().string();
        if (name.empty()) return;

        ins.reset();
        ins.bind_text(1, p.string());
        ins.bind_i64(2, static_cast<int64_t>(size));
        ins.bind_i64(3, file_mtime_unix(p));
        ins.bind_text(4, p.parent_path().string());
        ins.bind_text(5, normalize_name_key(name));
        if (!ins.step_done()) {
            ok = false;
            return;
        }
        ++scanned_files;
    });

    if (!ok) {
        exec_sql(db, "ROLLBACK;");
        return false;
    }
    if (!exec_sql(db, "COMMIT;")) return false;

    // Needed for the shared-size lookup; created after bulk insert for speed.
    return exec_sql(db, "CREATE INDEX idx_files_size ON files(size);");
}

// ---------------------------------------------------------------------------
// Step 2 — size -> partial hash -> full hash, only on viable candidates
// ---------------------------------------------------------------------------

bool compute_partial_hashes(sqlite3* db) {
    if (!exec_sql(db, "BEGIN IMMEDIATE;")) return false;

    Stmt sizes;
    Stmt files;
    Stmt update;
    if (!sizes.prepare(db,
            "SELECT size FROM files WHERE size > 0 "
            "GROUP BY size HAVING COUNT(*) >= 2;") ||
        !files.prepare(db,
            "SELECT id, path FROM files WHERE size = ? ORDER BY path;") ||
        !update.prepare(db, "UPDATE files SET partial_hash = ? WHERE id = ?;")) {
        exec_sql(db, "ROLLBACK;");
        return false;
    }

    bool ok = true;
    while (ok && sizes.step_row()) {
        const int64_t size = sizes.col_i64(0);
        files.reset();
        files.bind_i64(1, size);

        // Hash one size group at a time; updates run after the cursor has
        // finished so we never mutate the table while it is being scanned.
        // This vector is bounded to one same-size group (16 bytes per file).
        std::vector<std::pair<int64_t, int64_t>> updates;
        while (files.step_row()) {
            const int64_t id = files.col_i64(0);
            const std::string path = files.col_text(1);
            uint64_t hash = 0;
            if (hash_partial(path, static_cast<uint64_t>(size), hash)) {
                updates.emplace_back(id, static_cast<int64_t>(hash));
            }
        }
        for (const auto& [id, hash] : updates) {
            update.reset();
            update.bind_i64(1, hash);
            update.bind_i64(2, id);
            if (!update.step_done()) {
                ok = false;
                break;
            }
        }
    }

    if (!ok || !exec_sql(db, "COMMIT;")) {
        exec_sql(db, "ROLLBACK;");
        return false;
    }
    return exec_sql(db,
        "CREATE INDEX idx_files_partial ON files(size, partial_hash);");
}

bool compute_full_hashes(sqlite3* db) {
    if (!exec_sql(db, "BEGIN IMMEDIATE;")) return false;

    Stmt select;
    Stmt update;
    if (!select.prepare(db,
            "SELECT f.id, f.path FROM files f "
            "JOIN ("
            "  SELECT size, partial_hash FROM files "
            "  WHERE partial_hash IS NOT NULL "
            "  GROUP BY size, partial_hash HAVING COUNT(*) >= 2"
            ") c ON c.size = f.size AND c.partial_hash = f.partial_hash "
            "WHERE f.id > ? ORDER BY f.id LIMIT 256;") ||
        !update.prepare(db, "UPDATE files SET full_hash = ? WHERE id = ?;")) {
        exec_sql(db, "ROLLBACK;");
        return false;
    }

    // Read candidate paths in 256-row batches (bounded batch memory) then
    // stream-hash each file.
    bool ok = true;
    int64_t last_id = -1;
    while (ok) {
        select.reset();
        select.bind_i64(1, last_id);

        std::vector<std::pair<int64_t, std::string>> batch;
        while (select.step_row()) {
            const int64_t id = select.col_i64(0);
            batch.emplace_back(id, select.col_text(1));
            last_id = id;
        }
        if (batch.empty()) break;

        for (const auto& [id, path] : batch) {
            uint64_t hash = 0;
            if (!hash_full(path, hash)) continue; // unreadable -> not a candidate
            update.reset();
            update.bind_i64(1, static_cast<int64_t>(hash));
            update.bind_i64(2, id);
            if (!update.step_done()) {
                ok = false;
                break;
            }
        }
    }

    if (!ok || !exec_sql(db, "COMMIT;")) {
        exec_sql(db, "ROLLBACK;");
        return false;
    }
    return exec_sql(db,
        "CREATE INDEX idx_files_full ON files(size, full_hash);");
}

// ---------------------------------------------------------------------------
// Step 3 — byte-confirmed exact duplicate groups
// ---------------------------------------------------------------------------

namespace {
struct DupCandidate {
    int64_t id = 0;
    std::string path;
    int64_t mtime = 0;
};
} // namespace

bool detect_duplicate_groups(sqlite3* db) {
    constexpr const char* kTag = "DuplicateScan";
    auto sql_fail = [&](const char* where) {
        core::log::error(kTag, std::string("detect_duplicate_groups failed at ") +
                                   where + ": " + sqlite3_errmsg(db));
    };

    if (!exec_sql(db, "BEGIN IMMEDIATE;")) {
        sql_fail("begin");
        return false;
    }

    bool ok = true;
    {
        Stmt select;
        Stmt insert_group;
        Stmt insert_member;
        if (!select.prepare(db,
                "SELECT f.size, f.full_hash, f.id, f.path, f.mtime "
                "FROM files f "
                "JOIN ("
                "  SELECT size, full_hash FROM files "
                "  WHERE full_hash IS NOT NULL AND size > 0 "
                "  GROUP BY size, full_hash HAVING COUNT(*) >= 2"
                ") g ON g.size = f.size AND g.full_hash = f.full_hash "
                "ORDER BY f.size, f.full_hash, f.path;") ||
            !insert_group.prepare(db,
                "INSERT INTO dup_groups(size, keep_id, file_count, reclaimable_bytes) "
                "VALUES (?, ?, ?, ?);") ||
            !insert_member.prepare(db,
                "INSERT INTO dup_members(group_id, file_id) VALUES (?, ?);")) {
            sql_fail("prepare");
            exec_sql(db, "ROLLBACK;");
            return false;
        }

        // Only one (size, full_hash) bucket is buffered at a time; a bucket is
        // normally just 2-5 files, so memory here stays tiny even on huge scans.
        std::vector<DupCandidate> group;
        int64_t current_size = -1;
        int64_t current_hash = 0;
        bool has_group = false;

        auto flush_group = [&]() -> bool {
            if (group.size() < 2) return true;

            // The hash nominated these files; prove equality by streaming byte
            // compare. Group into byte-identical clusters so a hypothetical hash
            // collision cannot merge different contents, and two colliding files
            // that really are identical to each other still form their own group.
            std::vector<std::vector<const DupCandidate*>> clusters;
            for (const DupCandidate& candidate : group) {
                bool placed = false;
                for (auto& cluster : clusters) {
                    if (files_byte_equal(cluster.front()->path, candidate.path)) {
                        cluster.push_back(&candidate);
                        placed = true;
                        break;
                    }
                }
                if (!placed) clusters.push_back({&candidate});
            }

            for (const auto& matched : clusters) {
                if (matched.size() < 2) continue;

                // Suggested keeper: newest mtime (ties keep the lexicographically
                // first path because rows arrive sorted by path).
                const DupCandidate* keeper = matched[0];
                for (const DupCandidate* candidate : matched) {
                    if (candidate->mtime > keeper->mtime) keeper = candidate;
                }

                const uint64_t reclaimable =
                    static_cast<uint64_t>(std::max<int64_t>(current_size, 0)) *
                    (matched.size() - 1);

                insert_group.reset();
                insert_group.bind_i64(1, current_size);
                insert_group.bind_i64(2, keeper->id);
                insert_group.bind_i64(3, static_cast<int64_t>(matched.size()));
                insert_group.bind_i64(4, static_cast<int64_t>(reclaimable));
                if (!insert_group.step_done()) {
                    sql_fail("insert dup_groups");
                    return false;
                }

                const int64_t group_id = sqlite3_last_insert_rowid(db);
                for (const DupCandidate* candidate : matched) {
                    insert_member.reset();
                    insert_member.bind_i64(1, group_id);
                    insert_member.bind_i64(2, candidate->id);
                    if (!insert_member.step_done()) {
                        sql_fail("insert dup_members");
                        return false;
                    }
                }
            }
            return true;
        };

        while (ok && select.step_row()) {
            const int64_t size = select.col_i64(0);
            const int64_t hash = select.col_i64(1);
            if (!has_group || size != current_size || hash != current_hash) {
                ok = flush_group();
                group.clear();
                current_size = size;
                current_hash = hash;
                has_group = true;
            }
            DupCandidate candidate;
            candidate.id = select.col_i64(2);
            candidate.path = select.col_text(3);
            candidate.mtime = select.col_i64(4);
            group.push_back(std::move(candidate));
        }
        if (ok) ok = flush_group();
    } // select/insert statements finalize here before we update `files`

    if (ok) {
        // Two-phase write: copy group memberships to files now that no cursor
        // holds `files` open. Single SQL statement, no row list in memory.
        ok = exec_sql(db,
            "UPDATE files SET dup_group_id = ("
            "  SELECT m.group_id FROM dup_members m WHERE m.file_id = files.id"
            ") WHERE id IN (SELECT file_id FROM dup_members);");
        if (!ok) sql_fail("update files.dup_group_id");
    }

    if (!ok || !exec_sql(db, "COMMIT;")) {
        sql_fail("commit");
        exec_sql(db, "ROLLBACK;");
        return false;
    }
    if (!exec_sql(db,
            "CREATE INDEX idx_files_related ON files(dup_group_id, parent, name_key);")) {
        sql_fail("create related index");
        return false;
    }
    return true;
}

} // namespace wayer::storage::duplicates_internal
