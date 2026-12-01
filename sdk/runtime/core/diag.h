#pragma once
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <filesystem>

// diagnostics switched on by environment variables, read once
namespace diag {

// XBE_PERF set: perf log lines once a second and the read-backs named
inline bool Perf() {
    static const bool on = std::getenv("XBE_PERF") != nullptr;
    return on;
}

// XBE_CAPTURE_DIR: where F3 saves a frame, empty: F3 does not capture
inline const std::filesystem::path& CaptureDir() {
    static const std::filesystem::path dir = [] {
        const wchar_t* v = _wgetenv(L"XBE_CAPTURE_DIR");
        return v ? std::filesystem::path(v) : std::filesystem::path();
    }();
    return dir;
}

// XBE_SKIP_BLEND=src,dst (hex D3DBLEND values, e.g. 0,301): draws blending so are skipped, to see a frame without
// one kind of pass; unset or malformed skips nothing
inline bool SkipBlend(uint32_t src, uint32_t dst) {
    static const std::pair<long, long> pair = [] {
        const char* v = std::getenv("XBE_SKIP_BLEND");
        char* end = nullptr;
        if (!v) return std::pair<long, long>{-1, -1};
        long s = std::strtol(v, &end, 16);
        if (!end || *end != ',') return std::pair<long, long>{-1, -1};
        long d = std::strtol(end + 1, nullptr, 16);
        return std::pair<long, long>{s, d};
    }();
    return pair.first == long(src) && pair.second == long(dst);
}

}  // namespace diag
