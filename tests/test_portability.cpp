// Compile-time portability invariants and public-header static self-check.
#include <kv_prefix_store/admit.hpp>
#include <kv_prefix_store/async_writer.hpp>
#include <kv_prefix_store/block_store.hpp>
#include <kv_prefix_store/default_policy.hpp>
#include <kv_prefix_store/hash.hpp>
#include <kv_prefix_store/ledger.hpp>
#include <kv_prefix_store/platform.hpp>
#include <kv_prefix_store/types.hpp>

#include <bit>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <type_traits>

namespace pvs = kv_prefix_store;

static_assert(CHAR_BIT == 8);
static_assert(sizeof(std::int32_t) == 4 && sizeof(std::uint64_t) == 8);
static_assert(sizeof(std::int64_t) == 8);
static_assert(pvs::HashPolicy::trailer_bytes == 16);
static_assert(pvs::HashPolicy::verify_seed == 0x85ebca6b7f4a7c15ULL);
static_assert(pvs::HashPolicy::seed1 == 0x9e3779b97f4a7c15ULL);
static_assert(pvs::HashPolicy::seed2 == 0xbf58476d1ce4e5b9ULL);
static_assert(sizeof(pvs::HashPolicy::Digest) == 16);
static_assert(std::string_view(pvs::kSegMagic, 8) == std::string_view("HY4SEG1\0", 8));
static_assert(std::string_view(pvs::kAuxMagic, 8) == std::string_view("HY4AUX1\0", 8));
static_assert(std::string_view(pvs::kCkptMagic, 8) == "HY4CKPT1");
static_assert(pvs::Token<std::int32_t> && pvs::Token<std::uint64_t>);
static_assert(!pvs::Token<std::string>);
static_assert(pvs::Annex<std::pair<std::int64_t, std::uint64_t>>);
static_assert(pvs::StorePolicy<pvs::DefaultPolicy>);
#if defined(_WIN32)
static_assert(PVS_OS_WINDOWS == 1 && PVS_OS_LINUX == 0);
#elif defined(__linux__)
static_assert(PVS_OS_LINUX == 1 && PVS_OS_WINDOWS == 0);
#endif

// Explicit little-endian helpers remove any dependence on native endianness.
static void test_endian() {
    std::vector<std::uint8_t> b;
    pvs::put_u32(b, 0x01020304U);
    pvs::put_u64(b, 0x0807060504030201ULL);
    const std::uint8_t want[] = {4, 3, 2, 1, 1, 2, 3, 4, 5, 6, 7, 8};
    assert(b.size() == sizeof(want) && std::equal(b.begin(), b.end(), want));
    const std::uint8_t* p = b.data();
    std::uint32_t u32 = 0; std::uint64_t u64 = 0;
    assert(pvs::get_u32(p, b.data() + b.size(), u32) && u32 == 0x01020304U);
    assert(pvs::get_u64(p, b.data() + b.size(), u64) && u64 == 0x0807060504030201ULL);
    std::uint8_t be[8];
    pvs::store_be64(be, 0x0102030405060708ULL);
    assert(be[0] == 1 && be[7] == 8);
    assert(pvs::load_be64(be) == 0x0102030405060708ULL);
    const std::vector<std::int32_t> t{0x01020304, -2, 0};
    const auto tb = pvs::token_bytes<std::int32_t>(t);
    assert(tb.size() == 12 && tb[0] == 4 && tb[3] == 1);
    assert(pvs::tokens_from_bytes<std::int32_t>(tb.data(), tb.size()) == t);
}

int main() {
    test_endian();
#ifdef PVS_SOURCE_DIR
    // Static self-check: public headers must be free of OS headers, volatile
    // and model-specific concepts.
    const std::filesystem::path inc = std::filesystem::path(PVS_SOURCE_DIR) / "include";
    const std::string forbidden[] = {
        "<unistd.h>", "<sys/file.h>", "<dirent.h>", "<pthread.h>",
        "<sys/stat.h>", "<fcntl.h>", "<windows.h>", "<sqlite3.h>",
        "volatile", "Hy4Expect", "LayerViews", "tokenizer", "swatail"
    };
    std::size_t files = 0;
    for (const auto& de : std::filesystem::recursive_directory_iterator(inc)) {
        if (!de.is_regular_file() || de.path().extension() != ".hpp") continue;
        ++files;
        std::ifstream f(de.path(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
        for (const auto& token : forbidden) {
            if (text.find(token) != std::string::npos) {
                std::fprintf(stderr, "forbidden token '%s' in %s\n", token.c_str(),
                             de.path().string().c_str());
                return 1;
            }
        }
    }
    assert(files >= 8);
#endif
    std::printf("test_portability: PASS\n");
    return 0;
}
