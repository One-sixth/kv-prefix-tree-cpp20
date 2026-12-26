// Fixed constant vectors derived from the legacy store format (not run outputs).
#pragma once

#include <kv_prefix_store/types.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace pvs_golden {

inline constexpr const char* kIdentity = "pvs-golden-identity";
inline constexpr std::uint32_t kFormatVersion = 1;

// Legacy geometry blob mixed into segment ids (8 x u32 LE + 4 x u64 LE).
inline constexpr std::array<std::uint8_t, 64> kLayoutTag = {
    4, 0, 0, 0,       // n_layer
    64, 0, 0, 0,      // kv_lora
    16, 0, 0, 0,      // rope
    32, 0, 0, 0,      // ix_dim
    2, 0, 0, 0,       // ix_kpool
    2, 0, 0, 0,       // n_swa
    0, 32, 0, 0,      // max_ctx = 8192
    1, 0, 0, 0,       // kv_fmt
    128, 0, 0, 0, 0, 0, 0, 0,  // kv_rb
    2, 0, 0, 0, 0, 0, 0, 0,    // pool_b
    4, 0, 0, 0, 0, 0, 0, 0,    // ring
    32, 0, 0, 0, 0, 0, 0, 0    // hring_bytes
};

inline const std::vector<std::uint8_t> payload() {
    std::vector<std::uint8_t> p;
    for (int i = 0; i < 32; ++i) p.push_back(static_cast<std::uint8_t>(i * 7 + 3));
    return p;
}

inline constexpr const char* kLatId = "3a9f5e61d4c1bd10eee5ee3c9fa0422a";
inline constexpr const char* kPoolId = "8ef06ce00760bd8c44e6e1a88cb0e053";
inline constexpr const char* kSegSealed =
    "4859345345473100030a11181f262d343b424950575e656c737a81888f969da4abb2"
    "b9c0c7ced5dccd32a046245ba0603ffd7aa6cd27ee9a";

inline std::vector<std::int32_t> tokens() {
    std::vector<std::int32_t> t;
    for (int i = 0; i < 16; ++i) t.push_back(100 + i);
    return t;
}
inline std::vector<std::pair<std::int64_t, std::uint64_t>> annex() {
    return {{2, 0x1122334455667788ULL}};
}
inline std::vector<kv_prefix_store::SegEntry> segs() {
    return {{0, 0, 16, "0123456789abcdef0123456789abcdef", 64}};
}
inline std::vector<kv_prefix_store::AuxEntry> aux() {
    return {{4, "fedcba9876543210fedcba9876543210", 24}};
}

inline constexpr const char* kCkptId = "5b4d31f69505108c3878ab22925eb64c";
inline constexpr std::uint64_t kCkptReserve = 255;
inline constexpr const char* kCkptBody =
    "485934434b50543101000000100000000100000001000000010000001300000000000000"
    "7076732d676f6c64656e2d6964656e7469747964000000650000006600000067000000"
    "68000000690000006a0000006b0000006c0000006d0000006e0000006f00000070000000"
    "710000007200000073000000020000000000000088776655443322110000000000000000"
    "100000003031323334353637383961626364656630313233343536373839616263646566"
    "4000000000000000040000006665646362613938373635343332313066656463626139"
    "3837363534333231301800000000000000";
inline constexpr const char* kCkptSealed =
    "485934434b50543101000000100000000100000001000000010000001300000000000000"
    "7076732d676f6c64656e2d6964656e7469747964000000650000006600000067000000"
    "68000000690000006a0000006b0000006c0000006d0000006e0000006f00000070000000"
    "710000007200000073000000020000000000000088776655443322110000000000000000"
    "100000003031323334353637383961626364656630313233343536373839616263646566"
    "4000000000000000040000006665646362613938373635343332313066656463626139"
    "3837363534333231301800000000000000f0df49834831e9d15ca65c85d265e549";

inline std::string hex(const std::vector<std::uint8_t>& b) {
    static constexpr char d[] = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (const std::uint8_t x : b) { s += d[x >> 4]; s += d[x & 0x0f]; }
    return s;
}

}  // namespace pvs_golden
