// Sole translation unit including <xxhash.h>; XXH_INLINE_ALL stays private.
#include <kv_prefix_store/hash.hpp>
#include <kv_prefix_store/types.hpp>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <cstdio>

namespace kv_prefix_store {

struct IncrementalHash::Impl {
    XXH3_state_t* state = nullptr;
    explicit Impl(std::uint64_t seed) {
        state = XXH3_createState();
        if (state) XXH3_64bits_reset_withSeed(state, static_cast<XXH64_hash_t>(seed));
    }
    ~Impl() { if (state) XXH3_freeState(state); }
};

IncrementalHash::IncrementalHash(std::uint64_t seed) : impl_(std::make_unique<Impl>(seed)) {}
IncrementalHash::~IncrementalHash() = default;
void IncrementalHash::reset(std::uint64_t seed) {
    if (impl_->state) XXH3_64bits_reset_withSeed(impl_->state, static_cast<XXH64_hash_t>(seed));
}
void IncrementalHash::update(const void* data, std::size_t len) {
    if (impl_->state && data && len)
        XXH3_64bits_update(impl_->state, data, len);
}
std::uint64_t IncrementalHash::digest() const {
    return impl_->state ? static_cast<std::uint64_t>(XXH3_64bits_digest(impl_->state)) : 0;
}

HashPolicy::Digest HashPolicy::digest(std::span<const std::uint8_t> body) {
    const XXH128_hash_t d = XXH3_128bits_withSeed(body.data(), body.size(),
                                                  static_cast<XXH64_hash_t>(verify_seed));
    Digest out{};
    store_be64(out.data(), static_cast<std::uint64_t>(d.low64));
    store_be64(out.data() + 8, static_cast<std::uint64_t>(d.high64));
    return out;
}

HashPolicy::Digest HashPolicy::content_id(std::span<const std::vector<std::uint8_t>> parts) {
    IncrementalHash h1(seed1), h2(seed2);
    for (const auto& part : parts) {
        h1.update(part.data(), part.size());
        h2.update(part.data(), part.size());
    }
    Digest out{};
    store_be64(out.data(), h1.digest());
    store_be64(out.data() + 8, h2.digest());
    return out;
}

HashPolicy::Digest HashPolicy::content_id(std::span<const std::uint8_t> part) {
    IncrementalHash h1(seed1), h2(seed2);
    h1.update(part.data(), part.size());
    h2.update(part.data(), part.size());
    Digest out{};
    store_be64(out.data(), h1.digest());
    store_be64(out.data() + 8, h2.digest());
    return out;
}

std::string HashPolicy::hex(const Digest& d) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(32, '0');
    for (std::size_t i = 0; i < 16; ++i) {
        out[2 * i] = digits[d[i] >> 4];
        out[2 * i + 1] = digits[d[i] & 0x0f];
    }
    return out;
}

void HashPolicy::seal(std::vector<std::uint8_t>& body) {
    const Digest d = digest(body);
    body.insert(body.end(), d.begin(), d.end());
}

bool HashPolicy::unseal(std::span<const std::uint8_t> file,
                        std::vector<std::uint8_t>& body, std::string& err) {
    if (file.size() < trailer_bytes) { err = "sealed file too short"; return false; }
    const std::size_t n = file.size() - trailer_bytes;
    const Digest want = digest(file.first(n));
    const std::uint8_t* t = file.data() + n;
    for (std::size_t i = 0; i < trailer_bytes; ++i) {
        if (t[i] != want[i]) { err = "XXH3 trailer mismatch"; return false; }
    }
    body.assign(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(n));
    return true;
}

bool HashPolicy::verify_file(std::span<const std::uint8_t> file, const char magic[8],
                             std::vector<std::uint8_t>& body, std::string& err) {
    if (file.size() < 8 + trailer_bytes) { err = "sealed file too short"; return false; }
    for (int i = 0; i < 8; ++i) {
        if (static_cast<char>(file[i]) != magic[i]) { err = "file magic mismatch"; return false; }
    }
    return unseal(file, body, err);
}

}  // namespace kv_prefix_store
