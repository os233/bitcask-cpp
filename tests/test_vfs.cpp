#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "bitcask/vfs.hpp"
#include "fault_vfs.hpp"
#include "test_harness.hpp"
#include "test_tempdir.hpp"

using namespace bitcask;
using bitcask::test::FaultVfs;
using bitcask::test::TempDir;

namespace {

struct VfsFixture {
    std::shared_ptr<Vfs> vfs;
    std::string root;
};

void RunContractSuite(const std::function<VfsFixture()>& make_fixture) {
    // 1. CreateDirIfMissing idempotent and ListDir starts empty.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        auto listing = fx.vfs->ListDir(fx.root);
        ASSERT_TRUE(listing.ok());
        ASSERT_EQ(listing.value().size(), size_t{0});
    }

    // 2. Append + Sync + Size + PRead at multiple offsets/short reads.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        const std::string path = fx.root + "/000001.data";
        std::vector<uint8_t> payload(4096);
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
        }
        {
            auto w = fx.vfs->OpenAppend(path);
            ASSERT_TRUE(w.ok());
            ASSERT_TRUE(w.value()->Append(payload).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            ASSERT_TRUE(w.value()->Close().ok());
        }
        auto r = fx.vfs->OpenReadable(path);
        ASSERT_TRUE(r.ok());
        const uint64_t payload_size = r.value()->Size().value();
        ASSERT_EQ(payload_size, uint64_t{payload.size()});

        for (size_t off = 0; off < payload.size(); off += 137) {
            const size_t want = std::min<size_t>(333, payload.size() - off);
            std::vector<uint8_t> buf(want + 10, 0xAA);
            size_t got = 0;
            ASSERT_TRUE(r.value()->PRead(off, std::span<uint8_t>(buf).subspan(0, want), &got).ok());
            ASSERT_EQ(got, want);
            ASSERT_TRUE(std::memcmp(buf.data(), payload.data() + off, want) == 0);
        }
        // Read past EOF yields zero bytes.
        uint8_t one = 0;
        size_t got = 123;
        ASSERT_TRUE(r.value()->PRead(payload.size() + 100, std::span<uint8_t>(&one, 1), &got).ok());
        ASSERT_EQ(got, size_t{0});
        // Empty read at EOF.
        got = 123;
        ASSERT_TRUE(r.value()->PRead(payload.size(), std::span<uint8_t>(), &got).ok());
        ASSERT_EQ(got, size_t{0});
    }

    // 3. Concurrent PRead from many threads at different offsets.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        const std::string path = fx.root + "/concurrent.data";
        std::vector<uint8_t> payload(64 * 1024);
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xFFu);
        }
        {
            auto w = fx.vfs->OpenAppend(path);
            ASSERT_TRUE(w.ok());
            ASSERT_TRUE(w.value()->Append(payload).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            ASSERT_TRUE(w.value()->Close().ok());
        }
        auto r = fx.vfs->OpenReadable(path);
        ASSERT_TRUE(r.ok());
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t]() {
                std::vector<uint8_t> buf(1024);
                for (int iter = 0; iter < 200; ++iter) {
                    const size_t off = (static_cast<size_t>(t) * 997u + static_cast<size_t>(iter) * 613u) % (payload.size() - 1024u);
                    size_t got = 0;
                    if (!r.value()->PRead(off, buf, &got).ok() || got != buf.size() ||
                        std::memcmp(buf.data(), payload.data() + off, buf.size()) != 0) {
                        failures.fetch_add(1);
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        ASSERT_EQ(failures.load(), 0);
    }

    // 4. Truncate shrinks visible size and content; subsequent append lands at new EOF.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        const std::string path = fx.root + "/trunc.data";
        std::vector<uint8_t> first(1000, 0x5A);
        {
            auto w = fx.vfs->OpenAppend(path);
            ASSERT_TRUE(w.ok());
            ASSERT_TRUE(w.value()->Append(first).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            ASSERT_TRUE(w.value()->Truncate(400).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            const uint8_t tail[3] = {1, 2, 3};
            ASSERT_TRUE(w.value()->Append(std::span<const uint8_t>(tail, 3)).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            ASSERT_TRUE(w.value()->Close().ok());
        }
        auto r = fx.vfs->OpenReadable(path);
        ASSERT_TRUE(r.ok());
        const uint64_t trunc_size = r.value()->Size().value();
        ASSERT_EQ(trunc_size, uint64_t{403});
        std::vector<uint8_t> got(403, 0);
        size_t n = 0;
        ASSERT_TRUE(r.value()->PRead(0, got, &n).ok());
        ASSERT_EQ(n, size_t{403});
        for (size_t i = 0; i < 400; ++i) ASSERT_EQ(got[i], uint8_t{0x5A});
        ASSERT_EQ(got[400], uint8_t{1});
        ASSERT_EQ(got[401], uint8_t{2});
        ASSERT_EQ(got[402], uint8_t{3});
    }

    // 5. RenameAtomic replaces an existing target file.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        const std::string src = fx.root + "/src.tmp";
        const std::string dst = fx.root + "/dst.data";
        {
            auto w = fx.vfs->OpenAppend(src);
            ASSERT_TRUE(w.ok());
            const std::string s = "new-content";
            ASSERT_TRUE(w.value()->Append(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(s.data()), s.size())).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            ASSERT_TRUE(w.value()->Close().ok());
        }
        {
            auto w = fx.vfs->OpenAppend(dst);
            ASSERT_TRUE(w.ok());
            const std::string s = "old-content";
            ASSERT_TRUE(w.value()->Append(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(s.data()), s.size())).ok());
            ASSERT_TRUE(w.value()->Sync().ok());
            ASSERT_TRUE(w.value()->Close().ok());
        }
        ASSERT_TRUE(fx.vfs->RenameAtomic(src, dst).ok());
        ASSERT_TRUE(fx.vfs->SyncDir(fx.root).ok());
        std::vector<uint8_t> bytes;
        auto r = fx.vfs->OpenReadable(dst);
        ASSERT_TRUE(r.ok());
        const uint64_t dst_size = r.value()->Size().value();
        ASSERT_EQ(dst_size, uint64_t{11});
        std::vector<uint8_t> buf(11, 0);
        size_t got = 0;
        ASSERT_TRUE(r.value()->PRead(0, buf, &got).ok());
        ASSERT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), got), std::string("new-content"));
        auto old_r = fx.vfs->OpenReadable(src);
        ASSERT_TRUE(!old_r.ok());
    }

    // 6. ListDir lists created files and excludes removed ones; RemoveFile idempotent.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        for (const char* name : {"a.data", "b.data", "c.data"}) {
            auto w = fx.vfs->OpenAppend(fx.root + "/" + name);
            ASSERT_TRUE(w.ok());
            ASSERT_TRUE(w.value()->Close().ok());
        }
        ASSERT_TRUE(fx.vfs->RemoveFile(fx.root + "/b.data").ok());
        ASSERT_TRUE(fx.vfs->RemoveFile(fx.root + "/b.data").ok());
        auto listing = fx.vfs->ListDir(fx.root);
        ASSERT_TRUE(listing.ok());
        std::vector<std::string> names = listing.value();
        std::sort(names.begin(), names.end());
        ASSERT_EQ(names.size(), size_t{2});
        ASSERT_EQ(names[0], std::string("a.data"));
        ASSERT_EQ(names[1], std::string("c.data"));
    }

    // 7. Exclusive LockFile: second lock is kBusy, release allows re-lock.
    {
        VfsFixture fx = make_fixture();
        ASSERT_TRUE(fx.vfs->CreateDirIfMissing(fx.root).ok());
        const std::string lock_path = fx.root + "/LOCK";
        auto l1 = fx.vfs->LockFile(lock_path);
        ASSERT_TRUE(l1.ok());
        auto l2 = fx.vfs->LockFile(lock_path);
        ASSERT_TRUE(!l2.ok());
        ASSERT_EQ(l2.status().code(), StatusCode::kBusy);
        l1.value().reset();
        auto l3 = fx.vfs->LockFile(lock_path);
        ASSERT_TRUE(l3.ok());
        auto l4 = fx.vfs->LockFile(lock_path);
        ASSERT_TRUE(!l4.ok());
        ASSERT_EQ(l4.status().code(), StatusCode::kBusy);
    }
}

} // namespace

TEST(DefaultVfsContract) {
    TempDir tmp("vfs_default");
    // The temp dir itself serves as the VFS root (already exists).
    VfsFixture fx;
    fx.vfs = DefaultVfs();
    fx.root = tmp.path();
    // Direct variant of RunContractSuite using a pre-created root is exercised by
    // reusing the suite via a shared root factory.
    (void)fx;
    RunContractSuite([&]() {
        static int counter = 0;
        ++counter;
        const std::string sub = tmp.path() + "/sub_" + std::to_string(counter);
        // Create the root directory via the VFS under test so both implementations
        // follow the same code path.
        VfsFixture f;
        f.vfs = DefaultVfs();
        f.root = sub;
        return f;
    });
}

TEST(FaultVfsContract) {
    int counter = 0;
    RunContractSuite([&]() {
        ++counter;
        VfsFixture f;
        auto mem = std::make_shared<FaultVfs>();
        f.vfs = mem;
        f.root = "memroot_" + std::to_string(counter);
        return f;
    });
}

int main() {
    return bitcask::test::RunAll();
}
