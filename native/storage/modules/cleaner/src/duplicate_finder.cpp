// wayer_storage_cleaner — duplicate detection (size → partial hash → full hash).
// v2 JSON: {"version":2,"duplicate_groups":[[{path,size,mtime}...]],"related_groups":[{key,files:[...]}]}
// Contract kept: find_duplicates_to_file writes file, returns {"status":"ok","path":...} only.
#include <filesystem>
#include <unordered_map>
#include <wayer/storage/cleaner.hpp>

#include <wayer/core/json_util.hpp>
#include <wayer/core/text.hpp>
#include <wayer/storage/walker.hpp>

#include <string>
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

    //--------------------------------------------------------------
    // Collect every regular file path under root
    // We only store the path string -no size, no content, no open.
    // ------------------------------------------------------------
    auto collect_paths(const std::string& root, std::vector<FileRef>& out) -> void{
        out.clear();
        std::error_code ec;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        if(ec) return;

        for(const auto& entry: it) {
            if(ec){
                ec.clear();
                continue;
            }

            // Skip directories and anything that is not a regula file
            if(!entry.is_regular_file(ec)) continue;
            if(ec){
                ec.clear();
                continue;
            }

            FileRef ref;
            ref.path = entry.path().string();
            out.push_back(std::move(ref));
        }
    }

    //--------------------------------------------------------------
    // Group the collected paths by the normalized name key.
    // only groups that end up with 2 or more files are kept.
    // --------------------------------------------------------------
    auto build_name_groups(const std::vector<FileRef>& paths, std::vector<NameGroup>& groups) -> void {
        //We are using the trimmed or cleaned files names as the keys
        // for exmaple the  "book_.pdf" => "book" which book becomes the 
        // key, the corresponding path to "books_.pdf" is stored against
        // the key.
        groups.clear();

        // key -> temporary list of files
        std::unordered_map<std::string, std::vector<FileRef>> temp;

        for(const FileRef& f : paths) {
            // filename only (after last / or \)
            size_t slash = f.path.find_last_not_of("\\");
            std::string name = (slash == std::string::npos) ? f.path : f.path.substr(slash + 1);

            std::string key = normalize_name_key(name);
            if(key.size() < 3) continue; //too short -> ignore

            temp[key].push_back(f);
        }

        // Keep only real groups
        for (auto& [key, files] : temp) {

            //if it's only one file name under a group, ingore it.
            if (files.size() < 2) continue;

            NameGroup g;
            g.key = key;
            g.files = std::move(files);

            groups.push_back(std::move(g));
        }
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