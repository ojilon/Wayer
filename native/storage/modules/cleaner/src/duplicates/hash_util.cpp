// Hash, byte-compare and filename-key helpers for the duplicate scan (v3).
//
// All reads use fixed-size buffers so multi-GB files are never loaded into
// memory. Hashes only nominate candidates; files_byte_equal() is the final
// safety proof before a group is called an exact duplicate group.

#include "duplicates_internal.hpp"

#include <wayer/storage/cleaner.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <fstream>

namespace wayer::storage {

// Public name key (kept in wayer::storage for JNI compatibility): lowercase,
// extension stripped, trailing separators removed. Leading-dot names such as
// ".gitignore" stay as-is because the dot is not after position 0.
std::string normalize_name_key(const std::string& filename) {
    std::string s = filename;

    // Lowercase ASCII letters.
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }

    // Remove extension (leading dot names like ".gitignore" keep their dot).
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

} // namespace wayer::storage

namespace wayer::storage::duplicates_internal {

namespace {
constexpr uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;
constexpr uint64_t kGoldenMix = 0x9E3779B97F4A7C15ULL;
} // namespace

int64_t now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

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

// Partial hash: first 4 KiB mixed with file size. Cheap candidate filter.
bool hash_partial(const std::string& path, uint64_t size_hint, uint64_t& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;

    std::array<char, kPartialHashBytes> buf{};
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const auto got = in.gcount();
    if (in.bad() || got < 0) return false;

    uint64_t h = kFnvOffset;
    for (std::streamsize i = 0; i < got; ++i) {
        h ^= static_cast<unsigned char>(buf[static_cast<size_t>(i)]);
        h *= kFnvPrime;
    }
    out = h ^ (size_hint * kGoldenMix);
    return true;
}

// Full streaming hash in 64 KiB chunks; never loads a whole file.
bool hash_full(const std::string& path, uint64_t& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;

    uint64_t h = kFnvOffset;
    std::array<char, kFullHashBufferBytes> buf{};
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = in.gcount();
        if (got < 0) return false;
        for (std::streamsize i = 0; i < got; ++i) {
            h ^= static_cast<unsigned char>(buf[static_cast<size_t>(i)]);
            h *= kFnvPrime;
        }
        if (in.bad()) return false;
        if (in.eof()) break;
    }
    out = h;
    return true;
}

// Final safety proof: hashes only nominate candidates; bytes decide equality.
bool files_byte_equal(const std::string& a, const std::string& b) {
    if (a == b) return true;
    std::ifstream in_a(a, std::ios::binary);
    std::ifstream in_b(b, std::ios::binary);
    if (!in_a || !in_b) return false;

    std::array<char, kFullHashBufferBytes> buf_a{};
    std::array<char, kFullHashBufferBytes> buf_b{};
    while (true) {
        in_a.read(buf_a.data(), static_cast<std::streamsize>(buf_a.size()));
        in_b.read(buf_b.data(), static_cast<std::streamsize>(buf_b.size()));
        const auto na = in_a.gcount();
        const auto nb = in_b.gcount();
        if (na != nb) return false;
        if (na > 0 && std::memcmp(buf_a.data(), buf_b.data(),
                                  static_cast<size_t>(na)) != 0) {
            return false;
        }
        if (na == 0) return !in_a.bad() && !in_b.bad();
        if (in_a.bad() || in_b.bad()) return false;
    }
}

} // namespace wayer::storage::duplicates_internal
