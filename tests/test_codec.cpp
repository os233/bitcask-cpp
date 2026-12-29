#include <cstdint>
#include <random>
#include <span>
#include <string>
#include <vector>

// Also verify frozen public headers compile cleanly under strict warnings.
#include "bitcask/db.hpp"
#include "bitcask/options.hpp"
#include "bitcask/status.hpp"
#include "bitcask/vfs.hpp"

#include "codec.hpp"
#include "crc32c.hpp"
#include "test_harness.hpp"

using namespace bitcask;

TEST(Crc32cRfc3720VectorAndIncremental) {
    ASSERT_EQ(crc32c::Value(std::string_view{}), 0u);
    ASSERT_EQ(crc32c::Value(std::string_view{"123456789"}), 0xE3069283u);

    // Verify slicing-by-8 loop + tail loop match across every split point.
    std::vector<uint8_t> payload(67);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }
    const uint32_t expected = crc32c::Value(payload);
    for (size_t split = 0; split <= payload.size(); ++split) {
        uint32_t c = crc32c::Extend(0, std::span<const uint8_t>(payload).subspan(0, split));
        c = crc32c::Extend(c, std::span<const uint8_t>(payload).subspan(split));
        ASSERT_EQ(c, expected);
    }
}

TEST(DataRecordRoundTripPutAndTombstone) {
    CodecLimits limits;
    std::vector<uint8_t> buf;

    const std::string binary_key("k\0ey", 4);
    const std::string binary_val("val\0\xff\x01", 6);

    ASSERT_TRUE(EncodeDataRecord(
        DataRecordInput{binary_key, binary_val, 123456789ULL, false}, limits, buf).ok());
    ASSERT_TRUE(EncodeDataRecord(
        DataRecordInput{"empty_val", "", 200ULL, false}, limits, buf).ok());
    ASSERT_TRUE(EncodeDataRecord(
        DataRecordInput{"deleted_key", "", 300ULL, true}, limits, buf).ok());

    std::span<const uint8_t> view(buf);

    auto r1 = DecodeDataRecord(view, limits);
    ASSERT_TRUE(r1.ok());
    ASSERT_EQ(r1.value().key, binary_key);
    ASSERT_EQ(r1.value().value, binary_val);
    ASSERT_EQ(r1.value().timestamp_ns, 123456789ULL);
    ASSERT_TRUE(!r1.value().is_tombstone);
    view = view.subspan(r1.value().record_size);

    auto r2 = DecodeDataRecord(view, limits);
    ASSERT_TRUE(r2.ok());
    ASSERT_EQ(r2.value().key, std::string_view("empty_val"));
    ASSERT_EQ(r2.value().value, std::string_view(""));
    ASSERT_TRUE(!r2.value().is_tombstone);
    view = view.subspan(r2.value().record_size);

    auto r3 = DecodeDataRecord(view, limits);
    ASSERT_TRUE(r3.ok());
    ASSERT_EQ(r3.value().key, std::string_view("deleted_key"));
    ASSERT_EQ(r3.value().value, std::string_view(""));
    ASSERT_EQ(r3.value().timestamp_ns, 300ULL);
    ASSERT_TRUE(r3.value().is_tombstone);
    view = view.subspan(r3.value().record_size);

    ASSERT_EQ(view.size(), size_t{0});
}

TEST(DataRecordRejectsInvalidInputs) {
    CodecLimits limits;
    limits.max_key_bytes = 8;
    limits.max_value_bytes = 16;

    std::vector<uint8_t> buf;
    ASSERT_EQ(EncodeDataRecord({"", "v", 1, false}, limits, buf).code(), StatusCode::kInvalidArgument);
    ASSERT_EQ(EncodeDataRecord({"123456789", "v", 1, false}, limits, buf).code(), StatusCode::kInvalidArgument);
    ASSERT_EQ(EncodeDataRecord({"k", "0123456789abcdef0", 1, false}, limits, buf).code(), StatusCode::kInvalidArgument);
    ASSERT_EQ(EncodeDataRecord({"k", "non_empty", 1, true}, limits, buf).code(), StatusCode::kInvalidArgument);
    ASSERT_EQ(buf.size(), size_t{0}); // Output untouched on failure
}

TEST(DataRecordEverySingleBitFlipDetected) {
    CodecLimits limits;
    std::vector<uint8_t> encoded;
    ASSERT_TRUE(EncodeDataRecord({"alpha_key", "payload_1234567890", 9876543210ULL, false}, limits, encoded).ok());

    for (size_t byte_idx = 0; byte_idx < encoded.size(); ++byte_idx) {
        for (int bit = 0; bit < 8; ++bit) {
            std::vector<uint8_t> mutated = encoded;
            mutated[byte_idx] ^= static_cast<uint8_t>(1u << bit);
            auto res = DecodeDataRecord(mutated, limits);
            ASSERT_TRUE(!res.ok());
            // Flipping non-length fields must strictly be Corruption.
            if (byte_idx < 5 || byte_idx >= 13) {
                ASSERT_EQ(res.status().code(), StatusCode::kCorruption);
            }
        }
    }
}

TEST(DataRecordTruncatedAtEveryOffset) {
    CodecLimits limits;
    std::vector<uint8_t> encoded;
    ASSERT_TRUE(EncodeDataRecord({"key", "value_bytes", 42ULL, false}, limits, encoded).ok());

    for (size_t len = 0; len < encoded.size(); ++len) {
        auto res = DecodeDataRecord(std::span<const uint8_t>(encoded).subspan(0, len), limits);
        ASSERT_TRUE(!res.ok());
        ASSERT_EQ(res.status().code(), StatusCode::kTruncated);
    }
}

TEST(DataRecordMaliciousOverflowHeaderRejected) {
    CodecLimits limits;
    std::vector<uint8_t> bad(kDataHeaderSize, 0xFFu);
    bad[4] = kFlagPut; // Valid flag, but key_size = 0xFFFFFFFF, value_size = 0xFFFFFFFF
    auto res = DecodeDataRecord(bad, limits);
    ASSERT_TRUE(!res.ok());
    ASSERT_EQ(res.status().code(), StatusCode::kCorruption);
}

TEST(HintRecordRoundTripAndFaults) {
    CodecLimits limits;
    std::vector<uint8_t> buf;
    ASSERT_TRUE(EncodeHintRecord({777ULL, 4096ULL, 64u, "my_key"}, limits, buf).ok());

    auto res = DecodeHintRecord(buf, limits);
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().timestamp_ns, 777ULL);
    ASSERT_EQ(res.value().record_offset, 4096ULL);
    ASSERT_EQ(res.value().record_size, 64u);
    ASSERT_EQ(res.value().key, std::string_view("my_key"));
    ASSERT_EQ(res.value().hint_record_size, buf.size());

    // Truncation
    for (size_t len = 0; len < buf.size(); ++len) {
        auto tr = DecodeHintRecord(std::span<const uint8_t>(buf).subspan(0, len), limits);
        ASSERT_EQ(tr.status().code(), StatusCode::kTruncated);
    }

    // Bit flip in CRC and payload
    buf[0] ^= 0x01u;
    ASSERT_EQ(DecodeHintRecord(buf, limits).status().code(), StatusCode::kCorruption);
}

TEST(RandomizedDataRecordStream) {
    CodecLimits limits;
    std::mt19937_64 rng(20261229ULL);

    struct Entry {
        std::string key;
        std::string value;
        uint64_t ts;
        bool tombstone;
    };

    std::vector<Entry> expected;
    std::vector<uint8_t> stream;
    expected.reserve(1000);

    for (uint64_t i = 0; i < 1000; ++i) {
        const size_t klen = 1 + static_cast<size_t>(rng() % 64);
        const bool tomb = (rng() % 5 == 0);
        const size_t vlen = tomb ? 0 : static_cast<size_t>(rng() % 256);

        std::string k(klen, '\0');
        for (char& ch : k) ch = static_cast<char>(rng() & 0xFFu);
        std::string v(vlen, '\0');
        for (char& ch : v) ch = static_cast<char>(rng() & 0xFFu);

        ASSERT_TRUE(EncodeDataRecord({k, v, i + 1, tomb}, limits, stream).ok());
        expected.push_back(Entry{std::move(k), std::move(v), i + 1, tomb});
    }

    std::span<const uint8_t> view(stream);
    for (const auto& exp : expected) {
        auto res = DecodeDataRecord(view, limits);
        ASSERT_TRUE(res.ok());
        ASSERT_EQ(res.value().key, exp.key);
        ASSERT_EQ(res.value().value, exp.value);
        ASSERT_EQ(res.value().timestamp_ns, exp.ts);
        ASSERT_EQ(res.value().is_tombstone, exp.tombstone);
        view = view.subspan(res.value().record_size);
    }
    ASSERT_EQ(view.size(), size_t{0});
}

int main() {
    return bitcask::test::RunAll();
}
