#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <sys/types.h>
#include <vector>

namespace penmods::update {
namespace fs = std::filesystem;

class Sha256 {
    std::array<uint32_t, 8>
        h{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<unsigned char, 64> buffer{};
    uint64_t                      length = 0;
    size_t                        used   = 0;
    void                          block(const unsigned char* p);

public:
    void        add(const unsigned char* p, size_t n);
    std::string finish();
};

std::string sha256(const std::vector<unsigned char>& bytes);
std::string sha256File(const fs::path& path);
bool        safeRelativePath(const std::string& path);

// Parse and validate the complete ZIP before creating any payload file. ZIP64,
// links, encryption, duplicate names and ambiguous local headers are rejected.
// Metadata is parsed via pread() without loading the archive into memory.
class Archive {
public:
    struct Entry {
        std::string name;
        uint32_t    crc;
        uint32_t    compressedSize;
        uint32_t    size;
        uint32_t    dataOffset;
        uint16_t    method;
        bool        directory;
    };
    explicit Archive(const fs::path& path);
    const std::vector<Entry>&  entries() const { return mEntries; }
    std::vector<unsigned char> read(const Entry& entry) const;
    void                       extractTo(
                              const Entry&                entry,
                              const fs::path&             destination,
                              mode_t                      mode,
                              std::string&                outSha256,
                              std::vector<unsigned char>& outHeader64
                          ) const;
    const Entry& entry(const std::string& name) const;

private:
    fs::path           mPath;
    std::vector<Entry> mEntries;
};
} // namespace penmods::update
