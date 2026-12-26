// Byte-for-byte golden vectors against the legacy disk format.
#include "golden/golden_vectors.hpp"
#include <kv_prefix_store/block_store.hpp>

#include <cassert>
#include <cstdio>

namespace pvs = kv_prefix_store;

int main() {
    const pvs::DefaultPolicy policy;
    pvs::Identity ex_seg;
    ex_seg.engine_id = pvs_golden::kIdentity;
    ex_seg.format_version = pvs_golden::kFormatVersion;
    ex_seg.layout_tag.assign(pvs_golden::kLayoutTag.begin(), pvs_golden::kLayoutTag.end());

    const auto p = pvs_golden::payload();
    assert(pvs::segment_content_id(ex_seg, policy, 0, 16, p) == pvs_golden::kLatId);
    assert(pvs::segment_content_id(ex_seg, policy, 1, 16, p) == pvs_golden::kPoolId);

    std::vector<std::uint8_t> sealed_body(pvs::kSegMagic, pvs::kSegMagic + 8);
    sealed_body.insert(sealed_body.end(), p.begin(), p.end());
    pvs::HashPolicy::seal(sealed_body);
    assert(pvs_golden::hex(sealed_body) == pvs_golden::kSegSealed);

    pvs::Identity ex_ckpt;
    ex_ckpt.engine_id = pvs_golden::kIdentity;
    ex_ckpt.format_version = pvs_golden::kFormatVersion;
    const auto t = pvs_golden::tokens();
    const auto a = pvs_golden::annex();
    const auto s = pvs_golden::segs();
    const auto x = pvs_golden::aux();
    using Codec = pvs::DefaultPolicy::codec_type;
    assert(Codec::checkpoint_id(ex_ckpt, t, a, s, x) == pvs_golden::kCkptId);
    assert(Codec::reserve_bytes(ex_ckpt, t, a, s, x) == pvs_golden::kCkptReserve);
    std::string err;
    const auto body = Codec::serialize(ex_ckpt, t, a, s, x, err);
    assert(err.empty());
    assert(pvs_golden::hex(body) == pvs_golden::kCkptBody);
    pvs::ParsedCheckpoint<std::int32_t, std::pair<std::int64_t, std::uint64_t>> parsed;
    assert(Codec::parse(body, parsed, err));
    assert(parsed.format_version == 1 && parsed.identity == pvs_golden::kIdentity);
    assert(parsed.tokens == t && parsed.annex == a);
    assert(parsed.segs.size() == 1 && parsed.segs[0].hash == s[0].hash);
    assert(parsed.aux.size() == 1 && parsed.aux[0].hash == x[0].hash);
    auto sealed = body;
    pvs::HashPolicy::seal(sealed);
    assert(pvs_golden::hex(sealed) == pvs_golden::kCkptSealed);

    std::printf("test_golden: PASS\n");
    return 0;
}
