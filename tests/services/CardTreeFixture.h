#pragma once
// Shared by the SDD-104 tests: a temporary folder that is removed afterwards,
// and the bytes of a file whose every offset is different, so a range read
// from the wrong place shows.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

namespace cardtree_test {

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                ("hms_cardtree_" + std::to_string(rd()) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// `size` bytes whose value changes with every offset (and with `seed`).
inline std::string patternBytes(std::size_t size, unsigned seed = 0) {
    std::string s(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
        s[i] = static_cast<char>((i * 31 + seed * 7 + (i >> 8) * 13) & 0xff);
    return s;
}

inline void writeFile(const std::filesystem::path& p, const std::string& bytes) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

inline std::string readFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// A card-shaped tree under `root`: the files a card would have, and the ones
/// hms-cpap keeps for itself (hidden from the listing, 404 on download).
///   DATALOG/20261216/20261216_010203_BRP.edf  patternBytes(3000, 1)
///   DATALOG/20261215/a.edf                    patternBytes(10, 2)
///   STR.edf                                   patternBytes(2048, 3)
///   SETTINGS/AGL.tgt
inline void buildCard(const std::filesystem::path& root) {
    writeFile(root / "DATALOG" / "20261216" / "20261216_010203_BRP.edf", patternBytes(3000, 1));
    writeFile(root / "DATALOG" / "20261215" / "a.edf", patternBytes(10, 2));
    writeFile(root / "STR.edf", patternBytes(2048, 3));
    writeFile(root / "SETTINGS" / "AGL.tgt", "#SRN 22243570851\n");
    writeFile(root / "batches" / "b1.cys", "x");
    writeFile(root / "cards" / "c1.bin", "x");
    writeFile(root / "stream" / "2026-12-16" / "s.cds1s", "x");
    writeFile(root / "cursor.json", "{}");
    writeFile(root / "gaps.jsonl", "");
    writeFile(root / "tree.json", "{}");
    writeFile(root / "top.cys", "x");
    writeFile(root / "bmc" / "x.bin", "x");
    writeFile(root / "ds2" / "x.bin", "x");
}

}  // namespace cardtree_test
