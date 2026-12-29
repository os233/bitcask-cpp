#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bitcask/db.hpp"
#include "fault_vfs.hpp"
#include "test_harness.hpp"
#include "test_tempdir.hpp"

using namespace bitcask;
using bitcask::test::FaultVfs;
using bitcask::test::TempDir;

namespace {

void VerifyAgainstModel(DB& db, const std::unordered_map<std::string, std::string>& model,
                        const std::vector<std::string>& seen_keys) {
    const Stats stats = db.GetStats();
    ASSERT_EQ(stats.live_keys, static_cast<uint64_t>(model.size()));
    for (const std::string& key : seen_keys) {
        auto res = db.Get(key);
        ASSERT_TRUE(res.ok());
        auto it = model.find(key);
        if (it == model.end()) {
            ASSERT_TRUE(!res.value().has_value());
        } else {
            ASSERT_TRUE(res.value().has_value());
            ASSERT_TRUE(*res.value() == it->second);
        }
    }
}

void RunOracle(const std::shared_ptr<Vfs>& vfs, const std::string& root) {
    Options opts;
    opts.create_if_missing = true;

    std::mt19937_64 rng(0xB17CA5C20261229ULL);
    // Key pool with embedded NULs, binary bytes, and varying lengths.
    std::vector<std::string> key_pool;
    for (int i = 0; i < 80; ++i) {
        std::string k;
        k.push_back(static_cast<char>((i * 7) & 0xFF));
        k.push_back('\0');
        k += "key_" + std::to_string(i);
        if (i % 3 == 0) k.push_back(static_cast<char>(i * 13 + 5));
        key_pool.push_back(std::move(k));
    }
    std::vector<std::string> value_pool;
    for (int i = 0; i < 64; ++i) {
        std::string v;
        const size_t len = (i == 0) ? 0 : static_cast<size_t>(i * 11 % 97);
        for (size_t j = 0; j < len; ++j) {
            v.push_back(static_cast<char>((i * 31 + static_cast<int>(j) * 17) & 0xFF));
        }
        value_pool.push_back(std::move(v));
    }

    std::unordered_map<std::string, std::string> model;
    std::vector<std::string> seen_keys;
    std::unordered_set<std::string> seen_set;

    auto record_seen = [&](const std::string& key) {
        if (seen_set.insert(key).second) seen_keys.push_back(key);
    };

    auto open_db = [&]() {
        auto res = DB::Open(root, opts, vfs);
        ASSERT_TRUE(res.ok());
        return std::unique_ptr<DB>(std::move(res.value()));
    };

    std::unique_ptr<DB> db = open_db();

    for (int step = 1; step <= 20000; ++step) {
        const std::string& key = key_pool[static_cast<size_t>(rng() % key_pool.size())];
        record_seen(key);
        const uint64_t action = rng() % 100;
        if (action < 55) {
            const std::string& value = value_pool[static_cast<size_t>(rng() % value_pool.size())];
            Status st = db->Put(key, value);
            ASSERT_TRUE(st.ok());
            model[key] = value;
        } else if (action < 75) {
            auto res = db->Get(key);
            ASSERT_TRUE(res.ok());
            auto it = model.find(key);
            if (it == model.end()) {
                ASSERT_TRUE(!res.value().has_value());
            } else {
                ASSERT_TRUE(res.value().has_value());
                ASSERT_TRUE(*res.value() == it->second);
            }
        } else {
            Status st = db->Delete(key);
            ASSERT_TRUE(st.ok());
            model.erase(key);
        }

        if (step % 500 == 0) {
            ASSERT_TRUE(db->Sync().ok());

            // A second open on the same directory must fail with kBusy.
            auto dup = DB::Open(root, opts, vfs);
            ASSERT_TRUE(!dup.ok());
            ASSERT_EQ(dup.status().code(), StatusCode::kBusy);

            db.reset();
            db = open_db();
            VerifyAgainstModel(*db, model, seen_keys);
        }
    }

    // Final reopen and full verification.
    ASSERT_TRUE(db->Sync().ok());
    db.reset();
    db = open_db();
    VerifyAgainstModel(*db, model, seen_keys);
}

} // namespace

TEST(OracleFaultVfs) {
    auto vfs = std::make_shared<FaultVfs>();
    RunOracle(vfs, "oracle_fault_db");
}

TEST(OracleDefaultVfs) {
    TempDir tmp("oracle_default");
    auto vfs = DefaultVfs();
    RunOracle(vfs, tmp.Child("db"));
}

int main() {
    return bitcask::test::RunAll();
}
