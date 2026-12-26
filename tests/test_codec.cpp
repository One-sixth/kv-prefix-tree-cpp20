// HashPolicy / CheckpointCodec robustness tests.
#include "golden/golden_vectors.hpp"
#include <kv_prefix_store/default_policy.hpp>
#include <kv_prefix_store/hash.hpp>

#include <cassert>
#include <cstdio>
#include <vector>

namespace pvs = kv_prefix_store;

int main() {
    const auto p = pvs_golden::payload();
    std::vector<std::vector<std::uint8_t>> parts = {p};
    const auto d1 = pvs::HashPolicy::content_id(parts);
    assert(d1.size() == 16 && pvs::HashPolicy::hex(d1).size() == 32);
    pvs::IncrementalHash h1(pvs::HashPolicy::seed1), h2(pvs::HashPolicy::seed2);
    h1.update(p.data(), p.size());
    h2.update(p.data(), p.size());
    assert(pvs::HashPolicy::hex(d1) ==
           pvs::HashPolicy::hex([&] {
               pvs::HashPolicy::Digest d{};
               pvs::store_be64(d.data(), h1.digest());
               pvs::store_be64(d.data() + 8, h2.digest());
               return d;
           }()));

    std::vector<std::uint8_t> body(pvs::kSegMagic, pvs::kSegMagic + 8);
    body.insert(body.end(), p.begin(), p.end());
    pvs::HashPolicy::seal(body);
    std::vector<std::uint8_t> out;
    std::string err;
    assert(pvs::HashPolicy::verify_file(body, pvs::kSegMagic, out, err));
    assert(out.size() == 8 + p.size());
    assert(std::equal(out.begin() + 8, out.end(), p.begin()));
    body[9] ^= 0x01;
    assert(!pvs::HashPolicy::unseal(body, out, err));
    assert(!err.empty());
    body[9] ^= 0x01;
    body[3] ^= 0x01;
    assert(!pvs::HashPolicy::verify_file(body, pvs::kSegMagic, out, err));

    // Trailing garbage and invalid reserved header are rejected.
    using Codec = pvs::DefaultPolicy::codec_type;
    pvs::Identity ex;
    ex.engine_id = pvs_golden::kIdentity;
    const auto good = Codec::serialize(ex, pvs_golden::tokens(), pvs_golden::annex(),
                                       pvs_golden::segs(), pvs_golden::aux(), err);
    assert(err.empty());
    pvs::ParsedCheckpoint<std::int32_t, std::pair<std::int64_t, std::uint64_t>> parsed;
    assert(Codec::parse(good, parsed, err));
    auto extra = good;
    extra.push_back(0);
    assert(!Codec::parse(extra, parsed, err));
    auto bad_reserved = good;
    bad_reserved[27] = 1;
    assert(!Codec::parse(bad_reserved, parsed, err));
    auto bad_pad = good;
    // first seg entry starts after magic(8)+header(28)+id(19)+tokens(64)+annex(16)=135
    bad_pad[135 + 1] = 1;
    assert(!Codec::parse(bad_pad, parsed, err));
    const std::vector<pvs::SegEntry> bad_segs{{0, 0, 1, "short", 0}};
    assert(Codec::serialize(ex, {}, {}, bad_segs, {}, err).empty());
    assert(!err.empty());

    std::printf("test_codec: PASS\n");
    return 0;
}
