// wayer_storage_cleaner — name-based related-file grouping (hash stage paused).
// v2 JSON: {"version":2,"duplicate_groups":[],"related_groups":[{key,files:[{path,size,mtime}...]}]}
// Contract: find_duplicates returns JSON; find_duplicates_to_file writes it and
// returns {"status":"ok","path":...}.
#include <wayer/storage/cleaner.hpp>

#include <wayer/core/json_util.hpp>
#include <wayer/storage/walker.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace wayer::storage {
namespace {

struct FileRef {
    std::string path;
    uint64_t size = 0;
    int64_t mtime = 0; // unix seconds, 0 = unknown
};

struct NameGroup {
    std::string key;                 // normalized filename
    std::vector<FileRef> files;      // all paths that share this key
};

int64_t file_mtime_unix(const fs::path& p) {
    std::error_code ec;
    auto ftime = fs::last_write_time(p, ec);
    if (ec) return 0;

    // NDK-safe conversion: libc++ on Android lacks clock_cast/file_clock::to_sys.
    const auto age = ftime - fs::file_time_type::clock::now();
    const auto sys_tp = std::chrono::system_clock::now() +
        std::chrono::duration_cast<std::chrono::system_clock::duration>(age);
    return std::chrono::floor<std::chrono::seconds>(sys_tp).time_since_epoch().count();
}

// Walk every regular file under root and keep lightweight metadata for the UI.
void collect_paths(const std::string& root, std::vector<FileRef>& out) {
    out.clear();
    walk_files(root, [&](const fs::directory_entry& entry) {
        std::error_code ec;
        uint64_t size = entry.file_size(ec);
        if (ec) {
            size = 0;
            ec.clear();
        }

        FileRef ref;
        ref.path = entry.path().string();
        ref.size = size;
        ref.mtime = file_mtime_unix(entry.path());
        out.push_back(std::move(ref));
    });
}

// Group collected files by normalize_name_key(filename); keep groups of 2+.
void build_name_groups(const std::vector<FileRef>& paths,
                       std::vector<NameGroup>& groups) {
    groups.clear();

    // key -> temporary list of files
    std::unordered_map<std::string, std::vector<FileRef>> temp;

    for (const FileRef& f : paths) {
        // filename only, handles both / and \ correctly
        const std::string name = fs::path(f.path).filename().string();
        if (name.empty()) continue;

        const std::string key = normalize_name_key(name);
        if (key.size() < 3) continue; // too short -> ignore

        temp[key].push_back(f);
    }

    for (auto& [key, files] : temp) {
        if (files.size() < 2) continue;

        std::sort(files.begin(), files.end(),
                  [](const FileRef& a, const FileRef& b) { return a.path < b.path; });

        NameGroup g;
        g.key = key;
        g.files = std::move(files);
        groups.push_back(std::move(g));
    }

    // Deterministic order for the UI.
    std::sort(groups.begin(), groups.end(),
              [](const NameGroup& a, const NameGroup& b) { return a.key < b.key; });
}

std::string build_related_json(const std::vector<NameGroup>& groups) {
    // Hashes are paused: nothing is byte-verified yet, so these groups are
    // emitted as display-only related_groups, never as delete-safe duplicates.
    std::string json = R"({"version":2,"duplicate_groups":[],"related_groups":[)";

    for (size_t g = 0; g < groups.size(); ++g) {
        if (g > 0) json += ',';
        json += std::format(R"({{"key":"{}","files":[)",
                            core::json::escape(groups[g].key));
        for (size_t i = 0; i < groups[g].files.size(); ++i) {
            if (i > 0) json += ',';
            const FileRef& f = groups[g].files[i];
            json += std::format(R"({{"path":"{}","size":{},"mtime":{}}})",
                                core::json::escape(f.path), f.size, f.mtime);
        }
        json += "]}";
    }

    json += "]}";
    return json;
}

bool write_text_file_atomic(const std::string& out_path, const std::string& content) {
    if (out_path.empty()) return false;

    std::error_code ec;
    const fs::path target(out_path);
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
    }
    ec.clear();

    const std::string tmp_path = out_path + ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;

        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp_path, ec);
            return false;
        }
    }

    fs::rename(tmp_path, target, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
        return false;
    }
    return true;
}

} // namespace

std::string normalize_name_key(const std::string& filename) {
    std::string s = filename;

    // Lowercase ASCII letters.
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }

    // Remove extension.
    const size_t dot = s.rfind('.');
    if (dot != std::string::npos && dot > 0) s.resize(dot);

    // Trim trailing noise.
    while (!s.empty()) {
        const char c = s.back();
        if (c != ' ' && c != '-' && c != '_' && c != '.') break;
        s.pop_back();
    }

    return s;
}

std::string find_duplicates(const std::string& root_path) {
    std::vector<FileRef> paths;
    collect_paths(root_path, paths);

    std::vector<NameGroup> groups;
    build_name_groups(paths, groups);

    return build_related_json(groups);
}

std::string find_duplicates_to_file(const std::string& root_path,  const std::string& out_path) {
    if (root_path.empty() || out_path.empty()) {
        return R"({"status":"error","reason":"bad_args"})";
    }

    const std::string json = find_duplicates(root_path);
    if (!write_text_file_atomic(out_path, json)) {
        return R"({"status":"error","reason":"write_failed"})";
    }

    return std::format(R"({{"status":"ok","path":"{}"}})",
                       core::json::escape(out_path));
}

} // namespace wayer::storage
