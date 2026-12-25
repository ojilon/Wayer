// wayer_storage_cleaner — duplicate detection (size → partial hash → full hash).
// v2 JSON: {"version":2,"duplicate_groups":[[{path,size,mtime}...]],"related_groups":[{key,files:[...]}]}
// Contract kept: find_duplicates_to_file writes file, returns {"status":"ok","path":...} only.
#include <wayer/storage/cleaner.hpp>

#include <wayer/core/json_util.hpp>
#include <wayer/core/text.hpp>
#include <wayer/storage/walker.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>


namespace wayer::storage {

namespace {

// ------------------------------------------------------------------
// Plain data only. No methods. Easy to extend later (size, mtime, etc.).
// ------------------------------------------------------------------

// One file we currently know about. Right now only the path.
// Later we can add size / mtime without changing the grouping logic.
struct FileRef {
    std::string path;
};

// One group of files that share the same normalized name key.
struct NameGroup {
    std::string key;                 // normalized filename
    std::vector<FileRef> files;      // all paths that share this key
};

// (future private helpers will go here)
// ------------------------------------------------------------------
std::string normalize_name_key(const std::string& filename) {
    std::string s = filename;

    // Lowercase ASCII letters.
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    }

    // Remove extension.
    const size_t dot = s.rfind('.');
    if (dot != std::string::npos && dot > 0)
        s.resize(dot);

    // Trim trailing noise.
    while (!s.empty()) {
        const char c = s.back();

        if (c != ' ' && c != '-' && c != '_' && c != '.')
            break;

        s.pop_back();
    }

    return s;
}
} // namespace (anonymous / private)

// ------------------------------------------------------------------
// Public entry point that the rest of the system calls.
// For now it does nothing useful; we will fill it step by step.
// ------------------------------------------------------------------
std::string find_duplicates_to_file(const std::string& root,
                                    const std::string& out_path) {
    // TODO: implement the simple name-grouping version
    return R"({"status":"error","reason":"not_implemented_yet"})";
}

} // namespace wayer::storage