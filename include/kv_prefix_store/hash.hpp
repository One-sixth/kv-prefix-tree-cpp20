// Integrity trailer and content-addressed 128-bit identity.
// The only translation unit that includes <xxhash.h> is src/hash_xxh3.cpp.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace kv_prefix_store {

inline constexpr char kSegMagic[8] = {'H', 'Y', '4', 'S', 'E', 'G', '1', '\0'};
inline constexpr char kAuxMagic[8] = {'H', 'Y', '4', 'A', 'U', 'X', '1', '\0'};
inline constexpr char kCkptMagic[8] = {'H', 'Y', '4', 'C', 'K', 'P', 'T', '1'};

// Streaming XXH3-64 with PIMPL state so no hash library header leaks to callers.
class IncrementalHash {
public:
    explicit IncrementalHash(std::uint64_t seed = 0);
    ~IncrementalHash();
    IncrementalHash(const IncrementalHash&) = delete;
    IncrementalHash& operator=(const IncrementalHash&) = delete;

    void reset(std::uint64_t seed = 0);
    void update(const void* data, std::size_t len);
    std::uint64_t digest() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct HashPolicy {
    using Digest = std::array<std::uint8_t, 16>;
    static constexpr std::size_t trailer_bytes = 16;
    static constexpr std::uint64_t verify_seed = 0x85ebca6b7f4a7c15ULL;
    static constexpr std::uint64_t seed1 = 0x9e3779b97f4a7c15ULL;
    static constexpr std::uint64_t seed2 = 0xbf58476d1ce4e5b9ULL;

    // XXH3-128 with verify_seed, low64 big-endian then high64 big-endian.
    static Digest digest(std::span<const std::uint8_t> body);

    // Two independently seeded XXH3-64 streams; returns be64(h1) ++ be64(h2),
    // i.e. the same 128 bits as hex(h1) ++ hex(h2).
    static Digest content_id(std::span<const std::vector<std::uint8_t>> parts);
    static Digest content_id(std::span<const std::uint8_t> part);

    static std::string hex(const Digest& d);

    static void seal(std::vector<std::uint8_t>& body);
    static bool unseal(std::span<const std::uint8_t> file,
                       std::vector<std::uint8_t>& body, std::string& err);

    // Magic check + unseal, returning the payload after the 8-byte magic.
    static bool verify_file(std::span<const std::uint8_t> file, const char magic[8],
                            std::vector<std::uint8_t>& body, std::string& err);
};

}  // namespace kv_prefix_store
