# 验证记录（bitcask-cpp M1–M6）

环境：Windows 11，MinGW-w64 g++ 16.1.0（UCRT），CMake 4.4.1，生成器 `MinGW Makefiles`。
工作目录：`<checkout>`，基线 commit `7ac11f7`。
未执行任何 `git push` / 发布 / 联网上传；未执行 git commit（提交由监工负责）。

## 阶段总览

| 阶段 | 新增/修改文件 | 本地验证命令 | 结果 |
|---|---|---|---|
| M1（基线） | 已有 `src/crc32c.cpp`、`src/codec.cpp`、`tests/test_codec.cpp` | `ctest --test-dir build` | 1/1 CTest 通过；`test_codec` 8/8 用例，退出码 0 |
| M2 | `src/vfs_posix.cpp`、`src/vfs_win32.cpp`、`tests/fault_vfs.hpp`、`tests/test_vfs.cpp`、`tests/test_tempdir.hpp`、`CMakeLists.txt` | `cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j 4 && ctest --test-dir build --output-on-failure` | 2/2 CTest 通过，退出码 0（`test_codec`、`test_vfs`）；`test_vfs` 2/2 用例（DefaultVfs 与 FaultVfs 同一契约套件） |
| M3 | `src/segment.hpp`、`src/segment.cpp`、`src/db.cpp`、`tests/test_oracle.cpp`、`CMakeLists.txt` | 同上 | 3/3 CTest 通过，退出码 0；`test_oracle` 2/2（FaultVfs、DefaultVfs 各 20,000 ops + 每 500 次重开，重复 Open 返回 `kBusy`） |
| M4 | `tests/fault_vfs.hpp`（崩溃/命名空间持久性/IO 注入/门控增强）、`tests/test_crash.cpp`、`src/segment.cpp`（活跃段尾链检测）、`CMakeLists.txt` | 同上 | 4/4 CTest 通过，退出码 0；`test_crash` 8/8 |
| M5 | `src/db.cpp`（多段/轮转/hint/并发 Compaction）、`src/segment.hpp`、`src/segment.cpp`、`tests/test_compact.cpp`、`CMakeLists.txt` | 同上 | 5/5 CTest 通过，退出码 0；`test_compact` 8/8 |
| M6 | `tools/bitcask_cli.cpp`、`fuzz/fuzz_recovery.cpp`、`.github/workflows/ci.yml`、`README.md`、`LICENSE`、`.gitignore`、`docs/verification.md`、`CMakeLists.txt` | 见下 | 本地构建退出码 0；CTest 5/5；CLI smoke 全通过；fuzzer/Linux/MSVC 未能本地实测（见“未实测项”） |

## M4 覆盖点

- 逐字节 torn-write：对第 11 条记录（120 字节）从长度 1 到 119 全部截断，每次 `DB::Open` 成功恢复前 10 条、第 11 条不存在、恢复后可继续 `Put` + `Sync` + 重开。
- 中间损坏拒绝且不截断原文件：20 条已同步数据中，第 5 条 payload 位翻转、flags 位翻转、`value_size`/`key_size` 篡改至越过 EOF（后续仍有完整记录链）、以及最后一条完整记录 CRC 错误，全部返回 `kCorruption`，`FaultVfs` 内容与字节数保持不变。
- 1,000 轮随机崩溃一致性 oracle：Drop / TornPrefix / TornGarbledTail 轮换，独立建模目录项持久性，校验所有曾出现的 key（含已删除）；已验证 `FaultVfs::SyncDir` 未提交的新建/重命名/删除在崩溃后回退。
- I/O 错误原子性：短写后回滚截断并校验长度，KeyDir 不被污染；回滚 Truncate 也失败时进入显式不可写状态（后续 Put/Delete/Sync 返回 `kIoError`，崩溃重开后仅保留已同步数据）；`sync_on_write` 的 Sync 失败不更新 KeyDir 且不丢已同步数据。

## M5 覆盖点

- 100,000 次随机覆写/删除（500 key，64KiB 段）后 `Compact()`：`total_disk_bytes` 收缩到 1/4 以下，存活值全部正确，重开通过 hint 验证恢复。
- 真实 `DefaultVfs`（Windows Win32 VFS）多段轮转 + Compact + 重开 + 无 `.tmp` 残留 + 生成 `.hint`。
- Hint 校验：基线正常；裁掉末条完整 hint 项、截断 hint 头、位翻转、CRC 正确但 timestamp/key/offset 指错、offset 指向另一条合法记录，均自动回退 `.data` 扫描并恢复；hint 正确但 data payload 位翻转/截断返回 `kCorruption` 且不修复文件；无 hint 不可变段损坏返回 `kCorruption`。
- 墓碑防复活：多段旧值 + 多次删除/重删/覆盖后 Compact，删除键与旧值字节不再出现在剩余 `.data`；Compact 成功后再模拟崩溃并两次重开幂等。
- 失败点注入：在 `OpenAppend`、`Append`、`Sync`、`RenameAtomic`、`SyncDir`、`RemoveFile` 的每一次调用（fail-after-k，逐一枚举 dry-run 测得调用次数）注入 `kIoError`，每次校验即时 KeyDir/读取一致、崩溃后重开与二次重开一致。
- 崩溃边界：对每次 `RenameAtomic`、`SyncDir`、`RemoveFile` 调用之前，通过 `FaultVfs::SetGate` 暂停 Compaction、调用 `SimulateCrash` 后抛异常中止，验证即时状态、崩溃重开与二次重开一致。
- 确定性屏障：Compaction 拍快照后阻塞在首个临时段 `Append`，写线程执行 `Put(A,new)`、`Delete(B)`、`Sync()`，并验证第二个 `Compact()` 返回 `kBusy`；覆盖正常完成与 3 种崩溃模式，立即读取、重开、二次重开均保持 A 新值与 B 删除。
- 并发压测：4 读线程 + 1 写线程 + 主线程周期 `Compact()`，全程值格式校验无失败，结束后模型比对、重开、再 Compact 一致。

## M6 CLI smoke（实际执行）

命令（Windows MinGW，退出码均为实际 `$?`）：

```text
./build/bitcask_cli.exe put build/cli_smoke_db hello world    -> OK, rc=0
./build/bitcask_cli.exe get build/cli_smoke_db hello          -> world, rc=0
./build/bitcask_cli.exe put build/cli_smoke_db foo bar        -> OK
./build/bitcask_cli.exe stats build/cli_smoke_db              -> live_keys: 2, live_bytes: 58, total_disk_bytes: 58, segment_count: 1
./build/bitcask_cli.exe compact build/cli_smoke_db            -> OK, rc=0
./build/bitcask_cli.exe get build/cli_smoke_db hello          -> world, rc=0
./build/bitcask_cli.exe del build/cli_smoke_db hello          -> OK, rc=0
./build/bitcask_cli.exe get build/cli_smoke_db hello          -> not found: hello, rc=1
./build/bitcask_cli.exe stats build/cli_smoke_db              -> live_keys: 1 ... segment_count: 2
./build/bitcask_cli.exe inspect build/cli_smoke_db/000003.data -> 2 条 PUT 记录 crc=OK, rc=0
./build/bitcask_cli.exe inspect build/cli_smoke_db/000003.hint -> 2 条 hint 记录 crc=OK, rc=0
```

损坏文件 inspect 烟测：向 `.data` 副本追加 3 字节后输出
`offset=25 status=TRUNCATED remaining=3 (incomplete data header)`，退出码 1。

## 最终本地回归

```text
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug   # exit 0
cmake --build build -j 4                                            # exit 0
ctest --test-dir build --output-on-failure                          # exit 0
1/5 test_codec  Passed (8/8 用例)
2/5 test_vfs    Passed (2/2 契约套件)
3/5 test_oracle Passed (2/2)
4/5 test_crash  Passed (8/8)
5/5 test_compact Passed (8/8)
100% tests passed, 0 tests failed out of 5
```

## 未实测项（如实声明）

- **Linux/macOS POSIX 运行时**：当前环境为 Windows，无 Linux/macOS 主机，未实际编译/运行 `src/vfs_posix.cpp`；该文件仅按 POSIX/`flock` 规范静态编写，由 `.github/workflows/ci.yml` 的 Ubuntu Job 覆盖。
- **Clang ASan+UBSan / TSan**：本机无 `clang++`，未在本地执行 sanitizer 构建与 `ctest`；CI 配置了两套独立构建。
- **libFuzzer `fuzz_recovery`**：本机无 Clang/libFuzzer 运行库，`BITCASK_BUILD_FUZZER` 目标未在本地编译运行；CI Ubuntu Job 编译并以 `-max_total_time=30` 烟测。
- **MSVC Debug/Release**：本机无 `cl.exe`/Visual Studio 工具链，未在本地验证 `/W4 /WX` 构建；CI `windows-msvc` Job 覆盖。
- **GCC `-O2` Release**：本地仅 Debug MinGW 构建；CI Ubuntu Release（GCC）覆盖。
- 以上未实测项均未宣称通过；本地实际通过范围仅限 Windows MinGW Debug 下的 5 个 CTest 与 CLI 烟测。


## Independent integration verification (2026-12-29)

The earlier M1-M6 record above is historical. Three isolated review patches were integrated without file overlap: conservative active-segment recovery, compaction cleanup ordering/tombstone safety and hint validation, and POSIX/build/fuzzer portability. Windows MinGW Debug: 5/5 CTest groups, 37 cases (8 codec, 2 VFS, 2 oracle, 13 crash, 12 compaction). Independent Release black-box: 9/9 groups; independent Win32 VFS: five probes including sparse offsets above 4 GiB and 16,000 concurrent positional reads. CLI put/get/compact/delete/reopen smoke passed. All used synthetic data. Linux sanitizer and native POSIX runtime remain unverified locally; CI is required for those results.

MSVC 19.44 x64 Debug and Release: both 5/5 CTest groups passed (37 cases each). Android NDK r28 Clang 19 x86_64/API 27 cross-build: 26/26 compile/link steps passed, including POSIX VFS, test executables and instrumented libFuzzer target; no Android execution or native Linux sanitizer runtime is claimed.
