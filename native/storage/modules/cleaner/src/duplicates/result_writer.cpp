// Duplicate scan steps 4-5: related-name groups + streaming JSONL result (v3).
//
// Result file format (read by app/.../ui/DuplicateStore.java):
//   line 1  compact header JSON  {"version":3,"kind":"duplicates-index",...}
//   line 2+ one JSON object per display row, grouped together:
//           duplicate rows first (byte-identical groups), then related rows
//           (same parent folder + same normalized name key, not duplicates).
//
// Rows are streamed straight from SQL cursors with no in-memory row list;
// the file is written to out_path + ".tmp" and renamed atomically at the end.

#include "duplicates_internal.hpp"

#include <wayer/core/json_util.hpp>

#include <algorithm>
#include <fstream>
#include <system_error>

namespace wayer::storage::duplicates_internal {

namespace {

int64_t scalar_i64(sqlite3* db, const char* sql) {
    Stmt s;
    if (!s.prepare(db, sql) || !s.step_row()) return 0;
    return s.col_i64(0);
}

// Display folder relative to scan root. Grouping itself uses absolute parent
// paths in SQL; this only shortens labels for the UI.
std::string relative_folder(const std::string& root, const std::string& parent) {
    fs::path root_p = fs::path(root).lexically_normal();
    fs::path parent_p = fs::path(parent).lexically_normal();
    std::string root_s = root_p.string();
    while (root_s.size() > 1 && (root_s.back() == '/' || root_s.back() == '\\')) {
        root_s.pop_back();
    }
    const std::string parent_s = parent_p.string();
    if (parent_s == root_s) return {};
    // Android paths use '/', desktop tests may use '\\'; accept either prompt.
    const std::string unix_prefix = root_s + "/";
    if (parent_s.rfind(unix_prefix, 0) == 0) {
        return parent_s.substr(unix_prefix.size());
    }
    const std::string win_prefix = root_s + "\\";
    if (parent_s.rfind(win_prefix, 0) == 0) {
        return parent_s.substr(win_prefix.size());
    }
    return parent_s;
}

// Related-group SQL rule (used by both counts and rows below):
//   - only files outside exact duplicate groups (dup_group_id IS NULL)
//   - name key at least 3 chars (suppresses single letters / "1")
//   - grouped by (parent folder, name_key), not by name across folders
//     (two projects' .gitignore files are NOT lumped together)

} // namespace

bool write_result_file(sqlite3* db, const std::string& root,
                       const std::string& out_path, uint64_t scanned_files) {
    const int64_t duplicate_groups =
        scalar_i64(db, "SELECT COUNT(*) FROM dup_groups;");
    const int64_t duplicate_files =
        scalar_i64(db, "SELECT COALESCE(SUM(file_count), 0) FROM dup_groups;");
    const int64_t reclaimable_bytes =
        scalar_i64(db, "SELECT COALESCE(SUM(reclaimable_bytes), 0) FROM dup_groups;");
    const int64_t related_groups = scalar_i64(db,
        "SELECT COUNT(*) FROM ("
        "  SELECT 1 FROM files "
        "  WHERE dup_group_id IS NULL AND length(name_key) >= 3 "
        "  GROUP BY parent, name_key HAVING COUNT(*) >= 2"
        ");");
    const int64_t related_files = scalar_i64(db,
        "SELECT COALESCE(SUM(c), 0) FROM ("
        "  SELECT COUNT(*) AS c FROM files "
        "  WHERE dup_group_id IS NULL AND length(name_key) >= 3 "
        "  GROUP BY parent, name_key HAVING COUNT(*) >= 2"
        ");");
    const int64_t total_rows = duplicate_files + related_files;

    const std::string tmp_path = out_path + ".tmp";
    {
        const fs::path target(out_path);
        std::error_code ec;
        if (target.has_parent_path()) {
            fs::create_directories(target.parent_path(), ec);
        }
        ec.clear();
        fs::remove(tmp_path, ec);
    }

    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;

    // Line 1 — compact summary header. Java reads only this line up front.
    out << R"({"version":3,"kind":"duplicates-index","root":")"
        << core::json::escape(root)
        << R"(","generated_unix":)" << now_unix()
        << R"(,"scanned_files":)" << scanned_files
        << R"(,"duplicate_groups":)" << duplicate_groups
        << R"(,"duplicate_files":)" << duplicate_files
        << R"(,"related_groups":)" << related_groups
        << R"(,"related_files":)" << related_files
        << R"(,"total_rows":)" << total_rows
        << R"(,"reclaimable_bytes":)" << reclaimable_bytes
        << "}\n";

    int64_t row_index = 0;

    // ---- Step 4a: exact duplicate rows, ordered by group id then path ----
    Stmt dup_rows;
    if (!dup_rows.prepare(db,
            "SELECT f.dup_group_id, f.id, f.path, f.size, f.mtime, f.parent, "
            "       g.keep_id, g.file_count "
            "FROM files f JOIN dup_groups g ON g.id = f.dup_group_id "
            "ORDER BY f.dup_group_id, f.path;")) {
        out.close();
        std::error_code ec;
        fs::remove(tmp_path, ec);
        return false;
    }

    int64_t last_dup_group = -1;
    while (dup_rows.step_row()) {
        const int64_t db_group = dup_rows.col_i64(0);
        const int64_t file_id = dup_rows.col_i64(1);
        const std::string path = dup_rows.col_text(2);
        const int64_t size = dup_rows.col_i64(3);
        const int64_t mtime = dup_rows.col_i64(4);
        const std::string parent = dup_rows.col_text(5);
        const int64_t keep_id = dup_rows.col_i64(6);
        const int64_t group_size = dup_rows.col_i64(7);

        const bool new_group = db_group != last_dup_group;
        const bool divider_before = new_group && row_index > 0;
        out << R"({"type":"duplicate","group":)" << (db_group - 1)
            << R"(,"group_size":)" << group_size
            << R"(,"keep":)" << (file_id == keep_id ? "true" : "false")
            << R"(,"path":")" << core::json::escape(path)
            << R"(","folder":")" << core::json::escape(relative_folder(root, parent))
            << R"(","size":)" << size
            << R"(,"mtime":)" << mtime
            << R"(,"key":"","divider_before":)" << (divider_before ? "true" : "false")
            << "}\n";
        last_dup_group = db_group;
        ++row_index;
    }

    // ---- Step 4b + 5: related-name rows (same folder + same stem) ----
    // Group size arrives from SQL to avoid buffering rows in memory.
    Stmt related_rows;
    if (!related_rows.prepare(db,
            "SELECT f.path, f.size, f.mtime, f.parent, f.name_key, c.cnt "
            "FROM files f "
            "JOIN ("
            "  SELECT parent, name_key, COUNT(*) AS cnt FROM files "
            "  WHERE dup_group_id IS NULL AND length(name_key) >= 3 "
            "  GROUP BY parent, name_key HAVING COUNT(*) >= 2"
            ") c ON c.parent = f.parent AND c.name_key = f.name_key "
            "WHERE f.dup_group_id IS NULL "
            "ORDER BY f.parent, f.name_key, f.path;")) {
        out.close();
        std::error_code ec;
        fs::remove(tmp_path, ec);
        return false;
    }

    int64_t next_related_group = duplicate_groups;
    std::string last_parent;
    std::string last_key;
    int64_t current_related_group = -1;
    while (related_rows.step_row()) {
        const std::string path = related_rows.col_text(0);
        const int64_t size = related_rows.col_i64(1);
        const int64_t mtime = related_rows.col_i64(2);
        const std::string parent = related_rows.col_text(3);
        const std::string key = related_rows.col_text(4);
        const int64_t group_size = related_rows.col_i64(5);

        const bool new_group =
            current_related_group < 0 || parent != last_parent || key != last_key;
        if (new_group) {
            current_related_group = next_related_group++;
        }
        const bool divider_before = new_group && row_index > 0;

        out << R"({"type":"related","group":)" << current_related_group
            << R"(,"group_size":)" << group_size
            << R"(,"keep":false,"path":")" << core::json::escape(path)
            << R"(","folder":")" << core::json::escape(relative_folder(root, parent))
            << R"(","size":)" << size
            << R"(,"mtime":)" << mtime
            << R"(,"key":")" << core::json::escape(key)
            << R"(","divider_before":)" << (divider_before ? "true" : "false")
            << "}\n";
        last_parent = parent;
        last_key = key;
        ++row_index;
    }

    out.flush();
    const bool write_ok = out.good();
    out.close();
    if (!write_ok) {
        std::error_code ec;
        fs::remove(tmp_path, ec);
        return false;
    }

    std::error_code ec;
    fs::rename(tmp_path, out_path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
        return false;
    }
    return true;
}

} // namespace wayer::storage::duplicates_internal
