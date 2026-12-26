#pragma once
// wayer_storage_cleaner — duplicates + large-file helpers.
//
// Duplicate scan route (v3, file-backed):
//   find_duplicates_to_file(root, out_path)
//     1. walks every file into a temporary SQLite file next to out_path
//        (bounded SQLite cache, temp_store=FILE; no vector of every path);
//     2. discards unique sizes via SQL, computes partial + full hashes only
//        for same-size candidates, then byte-compares hash matches;
//     3. scopes related-name groups to (parent folder, normalized stem);
//     4. streams a line-oriented JSON result (one header line + one JSON
//        object per file row) atomically to out_path, so the UI can page it
//        from disk instead of parsing one huge JSON document.
//
// v3 result file (out_path):
//   line 1: {"version":3,"kind":"duplicates-index","root":...,"duplicate_groups":...,
//            "duplicate_files":...,"related_groups":...,"related_files":...,
//            "total_rows":...,"reclaimable_bytes":...,"scanned_files":...}
//   rows:   {"type":"duplicate"|"related","group":N,"group_size":N,
//            "keep":bool,"path":...,"folder":relative parent,"size":N,
//            "mtime":N,"key":normalized stem,"divider_before":bool}
//
// Contract kept: *_to_file writes out_path and returns {"status":"ok","path":...}
// only. find_duplicates() is the legacy string API; it writes the same v3
// file to system temp, reads it back and cleans the temp file up.
#include <cstdint>
#include <string>

namespace wayer::storage {
// Kept in wayer::storage for JNI compat; submodule owns the TUs.
std::string find_duplicates(const std::string& root_path);
std::string find_large_files(const std::string& root_path, uint64_t min_bytes, int max_results);
// Same results written to out_path; replies are {"status":"ok","path":...} only.
std::string find_duplicates_to_file(const std::string& root_path, const std::string& out_path);
std::string find_large_files_to_file(const std::string& root_path, uint64_t min_bytes,
                                     int max_results, const std::string& out_path);
std::string normalize_name_key(const std::string& filname);
} // namespace wayer::storage
