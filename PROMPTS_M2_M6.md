# DeepSeek V4.1 Flash 分阶段开发 Prompt（M2 - M6）

使用方式：**每阶段新建一个干净会话**，把该阶段列出的「输入文件」连同 Prompt 一起发给 DS4.1 Flash；代码落盘后直接跑对应的「自检命令」，报错就把原始编译或 CTest 日志套进文末的「报错自动修补闭环 Prompt」发回去修，**跑绿提交一个 Git Commit 再进下一阶段**。

---

## M2：跨平台 VFS 与基础内存 `FaultVfs`

````text
你正在参与开发 `bitcask-cpp`（C++20 零依赖嵌入式 KV 存储引擎）。
请严格遵守随附 `SPEC.md` 中的所有规范和硬性禁令。

## 本阶段目标（M2）
实现 POSIX 与 Windows 两套真实文件系统后端，以及测试用的基础内存版 `FaultVfs`，并让三套实现通过同一份 VFS 契约测试套件。

## 本次随附输入文件
- `SPEC.md`
- `CMakeLists.txt`
- `include/bitcask/status.hpp`
- `include/bitcask/vfs.hpp`
- `tests/test_harness.hpp`

## 允许新增 / 修改的文件
- 新增 `src/vfs_posix.cpp`
- 新增 `src/vfs_win32.cpp`
- 新增 `tests/fault_vfs.hpp`（header-only，方便后续 M3/M4 扩展）
- 新增 `tests/test_vfs.cpp`
- 修改 `CMakeLists.txt`（按平台编译 `vfs_win32.cpp` 或 `vfs_posix.cpp`，新增 `test_vfs`）
- 严禁修改 `include/bitcask/*.hpp` 中已冻结的接口签名。

## 关键实现约束（务必避坑）
1. **POSIX 实现（`vfs_posix.cpp`）**：
   - `PRead` 必须循环处理 `EINTR` 和短读，不得改变文件偏移量，保证多线程并发读安全。
   - `SyncDir` 必须 `open(dir, O_RDONLY)` 后调用 `fsync(fd)` 并关闭。
   - `LockFile` 必须使用 `flock(fd, LOCK_EX | LOCK_NB)` 而非 `fcntl`（`fcntl` 锁是进程级，同一测试进程内二次加锁不会报错）。
   - `RenameAtomic` 使用 `::rename`，失败返回 `Status::IoError`。
2. **Windows 实现（`vfs_win32.cpp`）**：
   - 头文件顶部必须定义 `WIN32_LEAN_AND_MEAN` 和 `NOMINMAX`，防止与标准库宏冲突。
   - `PRead` 使用 `ReadFile` 配合局部 `OVERLAPPED` 结构体指定 64 位偏移，保证多线程安全。
   - 文件打开共享模式包含 `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`，避免在途读取阻塞重命名或删除。
   - `RenameAtomic` 使用 `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`。
   - `LockFile` 使用 `LockFileEx(..., LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, ...)`，二次加锁必须返回 `StatusCode::kBusy`。
3. **基础内存 `FaultVfs`（`tests/fault_vfs.hpp`）**：
   - 线程安全（内部加互斥锁）。
   - 每个文件维护 `buffered_`（`Append` 写入这里）与 `persisted_`（仅 `Sync()` 时同步到这里）两份字节缓冲区，为 M4 崩溃注入留好结构。
   - 完整支持目录创建、列表（仅返回文件名，不含 `.` 和 `..`）、`PRead`、`Append`、`Truncate`、`RenameAtomic`、`RemoveFile`、排他 `LockFile`。
4. **契约测试（`tests/test_vfs.cpp`）**：
   - 写一套模板/函数式契约测试，同时对 `DefaultVfs()`（使用独立临时目录，测试结束清理）和 `FaultVfs` 各跑一遍：
     - 多线程并发 `PRead` 不同偏移读结果一致；
     - `Append` + `Sync` + `Truncate` 后 `Size()` 与内容一致；
     - `RenameAtomic` 覆盖已有目标文件；
     - `ListDir` 列出新建文件且不含已删除文件；
     - 同路径二次 `LockFile` 返回 `kBusy`，释放锁对象后再次加锁成功。
5. 零警告要求：必须通过 `-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion` 及 MSVC `/W4 /WX`。

## 输出要求
给出每个新增或修改文件的完整代码，不省略、不写 TODO 占位符。

## 自检验收命令
```bash
# Linux / macOS
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# Windows (MSVC)
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```
````

---

## M3：单段 `DB` 核心与 `std::unordered_map` 差分测试

````text
你正在参与开发 `bitcask-cpp`。M1（Codec/CRC32C）与 M2（VFS/FaultVfs）已全部通过测试。
请严格遵守随附 `SPEC.md` 中的磁盘格式与硬性禁令。

## 本阶段目标（M3）
实现单活跃段 Bitcask `DB` 核心（`Open` / `Put` / `Get` / `Delete` / `Sync` / `GetStats` + 启动全量恢复），并通过 20,000 次随机操作对标 `std::unordered_map` 的差分测试。

## 本次随附输入文件
- `SPEC.md`
- `CMakeLists.txt`
- `include/bitcask/status.hpp`
- `include/bitcask/options.hpp`
- `include/bitcask/vfs.hpp`
- `include/bitcask/db.hpp`
- `src/codec.hpp`
- `tests/test_harness.hpp`
- `tests/fault_vfs.hpp`

## 允许新增 / 修改的文件
- 新增 `src/segment.hpp`、`src/segment.cpp`
- 新增 `src/db.cpp`
- 新增 `tests/test_oracle.cpp`
- 修改 `CMakeLists.txt`（将 `segment.cpp`、`db.cpp` 加入 `bitcask_core`，新增 `test_oracle`）
- 严禁修改 `include/bitcask/*.hpp`。

## 关键实现约束
1. **目录锁与段命名**：
   - `DB::Open` 首先检查/创建目录（按 `opts.create_if_missing`），并对 `<dir>/LOCK` 加排他锁；重复打开同一目录必须返回 `StatusCode::kBusy`。
   - 数据段按 `%06u.data` 命名，空库初始创建 `000001.data` 并调用 `SyncDir`。
2. **线程安全与时间戳**：
   - 使用 `std::shared_mutex`：`Get` / `GetStats` 持共享锁，`Put` / `Delete` / `Sync` 持独占锁。
   - `timestamp_ns` 保证严格单调递增（取系统纳秒时间与 `last_ts + 1` 的最大值，恢复时将 `last_ts` 初始化为已恢复最大时间戳）。
3. **读写与校验**：
   - `Put` / `Delete` 调用 `EncodeDataRecord` 编码后追加到活跃段；若 `opts.sync_on_write` 为真则调用 `Sync()`；写入成功后再更新内存 `KeyDir`（`Delete` 从 `KeyDir` 移除该 key）。
   - `Get` 查 `KeyDir` 命中后，根据 `record_offset` 和 `record_size` 一次 `PRead` 读出完整记录；开启 `opts.verify_checksums_on_read` 时用 `DecodeDataRecord` 校验 CRC32C 与 key 匹配后再返回 `value`。
4. **启动恢复（严格遵守 SPEC 第 3.2 条）**：
   - 顺序扫描活跃段：合法 `Put` 更新 `KeyDir`，合法 `Tombstone` 从 `KeyDir` 删除。
   - 若遇到 `kTruncated`，或 `kCorruption` 且该残损记录位于文件尾部（后续已无剩余完整记录空间），截断活跃段至 `last_valid_offset` 并 `Sync()`，正常启动。
   - 若在非尾部（段中间，后面还有其他记录）发生 `kCorruption`，立即返回 `StatusCode::kCorruption` 拒绝静默丢数据。
5. **M3 阶段边界**：
   - 本阶段暂不做段轮转和合并，`DB::Compact()` 暂时返回 `Status::NotSupported("compaction implemented in M5")`。
6. **差分测试（`tests/test_oracle.cpp`）**：
   - 在 `FaultVfs` 和 `DefaultVfs()` 上分别执行：
     - 固定随机种子跑 20,000 次随机操作（含二进制含 `\0` 的 key/value、空 value、高频覆写、删除不存在的 key）；
     - 每 500 次操作 `Sync()` 并关闭重开 `DB`，重开后全量核对所有出现过的 key 与 `std::unordered_map<std::string, std::string>` 100% 字节一致，且 `GetStats().live_keys` 与 map 大小一致；
     - 验证同一目录重复 `Open` 返回 `kBusy`。

## 输出要求
给出每个新增或修改文件的完整代码，确保无编译警告、无内存泄漏、无 TODO 占位符。

## 自检验收命令
```bash
# Linux / macOS
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# Windows (MSVC)
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```
````

---

## M4：故障注入 `FaultVfs` 增强与崩溃恢复验收

````text
你正在参与开发 `bitcask-cpp`。M1-M3 已全部通过。
请严格遵守随附 `SPEC.md`，重点落实第 3.2 条和第 4 节 M4 验收门禁。

## 本阶段目标（M4）
为 `tests/fault_vfs.hpp` 补齐确定性故障注入能力（断电丢未 Sync 缓冲、逐字节半写截断、位翻转、I/O 报错注入），并编写 `tests/test_crash.cpp` 将存储引擎的崩溃一致性测透。如测试暴露出 `src/db.cpp` 或 `src/segment.cpp` 的恢复缺陷，一并修复。

## 本次随附输入文件
- `SPEC.md`
- `CMakeLists.txt`
- `include/bitcask/status.hpp`
- `include/bitcask/options.hpp`
- `include/bitcask/vfs.hpp`
- `include/bitcask/db.hpp`
- `src/codec.hpp`
- `src/segment.hpp`
- `src/db.cpp`
- `tests/test_harness.hpp`
- `tests/fault_vfs.hpp`

## 允许新增 / 修改的文件
- 修改 `tests/fault_vfs.hpp`
- 新增 `tests/test_crash.cpp`
- 修改 `CMakeLists.txt`（新增 `test_crash`）
- 仅在测试发现恢复 Bug 时修改 `src/db.cpp` / `src/segment.cpp`。

## 关键实现约束
1. **`FaultVfs` 故障注入 API**：
   - `SimulateCrash(CrashConfig cfg)`：强制清空活跃文件锁与句柄引用；对所有文件按模式回退：
     - `kDropUnsynced`：丢弃 `buffered_` 中超出 `persisted_` 的全部未刷盘字节（包括未 `SyncDir` 的新建/重命名目录项可作为可选开关）。
     - `kTornWritePrefix`：保留 `persisted_` 加上未刷盘尾部的随机长度前缀（`1 .. unsynced_len - 1`）。
     - `kTornWriteGarbledTail`：保留部分未刷盘尾部并对最后 1-4 个字节异或随机破坏，模拟掉电写坏扇区。
   - `TruncateRawFile(path, new_size)` 与 `FlipBitRawFile(path, offset, bit)`：允许测试直接对底层持久化文件做精确截断和单比特破坏。
   - `InjectIoError(OpType op, size_t fail_after_n_calls)`：在指定的 `Append` / `PRead` / `Sync` / `RenameAtomic` 调用处返回 `Status::IoError`。
2. **`tests/test_crash.cpp` 必须覆盖的 4 组硬测试**：
   - **逐字节半写回滚测试**：写入并 `Sync` 10 条基准记录，再追加第 11 条（约 80-120 字节）并 `Sync`。循环测试将文件从第 11 条的偏移 `1` 截断到 `record_size - 1` 的每一种长度：每次 `DB::Open` 必须成功，前 10 条完好无损，第 11 条不存在，且重开后继续 `Put` 新数据能正常持久化。
   - **段中静默损坏拒绝测试**：写入并 `Sync` 20 条记录，用 `FlipBitRawFile` 翻转第 5 条记录的 payload/header 比特，断言 `DB::Open` 必须返回 `StatusCode::kCorruption`（严禁截断丢弃第 6-20 条）。
   - **1,000 轮随机崩溃一致性测试（Durability Oracle）**：
     - 维护两份状态：`synced_state`（每次 `DB::Sync()` 成功后更新）和 `unsynced_candidates`（记录自上次 `Sync()` 以来每个 key 可能处于的历史值集合）。
     - 每轮随机执行 10-30 次 `Put`/`Delete`（穿插随机 `Sync()`），随后调用 `SimulateCrash`（轮换 `kDropUnsynced`、`kTornWritePrefix`、`kTornWriteGarbledTail`）并重开 `DB`。
     - 断言：所有在 `synced_state` 中且之后未修改的 key 必须 100% 匹配；所有有未刷盘变更的 key 的恢复值（含不存在）必须严格属于 `{上次 synced 值} ∪ unsynced_candidates[k]`，绝不允许出现乱码、半截值或跨越旧版本回退。
   - **I/O 错误原子性测试**：在 `Put` 触发 `Append` 或 `Sync` 返回 `kIoError` 时，断言调用方收到 `kIoError`，且内存 `KeyDir` 不会污染为写入失败的值。

## 输出要求
给出所有新增与修改文件的完整代码，不写占位符。

## 自检验收命令
```bash
# Linux / macOS
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# Windows (MSVC)
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```
````

---

## M5：段轮转、Hint 加速恢复、在线 Compaction 与并发压测

````text
你正在参与开发 `bitcask-cpp`。M1-M4 已全部通过。
请严格遵守随附 `SPEC.md`，重点落实第 2.3 节（Hint 格式）和第 3.2、3.3、3.4 条（不可变段损坏、墓碑复活、并发写保护与 Windows 句柄安全）。

## 本阶段目标（M5）
实现段大小超限自动轮转、`.hint` 索引生成与损坏回退、在线 `DB::Compact()` 空间回收，并通过 10 万次覆写回收测试、Compaction 中途崩溃测试以及多线程并发 TSan 压测。

## 本次随附输入文件
- `SPEC.md`
- `CMakeLists.txt`
- `include/bitcask/status.hpp`
- `include/bitcask/options.hpp`
- `include/bitcask/vfs.hpp`
- `include/bitcask/db.hpp`
- `src/codec.hpp`
- `src/segment.hpp`
- `src/segment.cpp`
- `src/db.cpp`
- `tests/test_harness.hpp`
- `tests/fault_vfs.hpp`

## 允许新增 / 修改的文件
- 新增 `src/compactor.hpp`（如需）与 `src/compactor.cpp`
- 修改 `src/segment.hpp`、`src/segment.cpp`、`src/db.cpp`
- 新增 `tests/test_compact.cpp`
- 修改 `CMakeLists.txt`（加入 `compactor.cpp`，新增 `test_compact`）
- 严禁修改 `include/bitcask/*.hpp`。

## 关键实现约束（务必逐条核对）
1. **段轮转（Segment Rotation）**：
   - `Put`/`Delete` 前检查当前活跃段长度加上本条记录长度是否超过 `opts.max_segment_bytes`（若当前活跃段非空则轮转）。
   - 轮转时：将旧活跃段 `Flush`/`Sync` 后转为只读不可变段，分配 `next_file_id = active_file_id + 1` 创建新活跃段，并调用 `SyncDir`。
2. **多段恢复与 `.hint` 回退**：
   - `DB::Open` 按 `file_id` 升序扫描所有 `%06u.data`（忽略启动时遗留的 `.tmp` 文件并清理它们）。
   - 对非活跃不可变段（`file_id < active_file_id`）：若存在同名 `.hint` 文件，优先用 `DecodeHintRecord` 恢复 `KeyDir`；若 `.hint` 任何位置出现截断或 CRC 损坏，丢弃该 `.hint` 的部分结果并自动回退全量扫描对应 `.data` 文件。
   - **红线**：扫描不可变 `.data` 段时，任何 `kTruncated` 或 `kCorruption` 必须立刻返回 `StatusCode::kCorruption`，绝不允许截断跳过。
3. **在线 `Compact()` 工程细节**：
   - 使用独立互斥锁防止同时启动两个 `Compact()`；若并发调用直接返回 `StatusCode::kBusy`。
   - 先短暂加写锁：若没有不可变段且活跃段非空，可先触发一次轮转冻结旧活跃段，拍下要合并的不可变段 `file_id` 列表与 `KeyDir` 快照，随后**释放主读写锁**执行耗时的磁盘读取与合并，避免长时间阻塞业务读写。
   - 判断是否涵盖所有更老旧段：只有当本次合并包含磁盘上所有早于最大被合并段的旧段时，才可丢弃墓碑；否则保留必要墓碑防止旧值复活。
   - 合并输出写入 `%06u.data.tmp` 和 `%06u.hint.tmp`（按 `max_segment_bytes` 切分新段，使用递增的新 `file_id`），全部 `Sync()` 后通过 `RenameAtomic` 转正并 `SyncDir()`。
   - **并发写保护**：重新获取主写锁更新 `KeyDir` 时，逐条比对当前 `KeyDir[key]` 的 `(file_id, record_offset)` 是否仍等于合并源记录的位置；若已被期间的新 `Put`/`Delete` 改写，跳过该条绝不覆盖新值。
   - **Windows 句柄安全**：每个打开的只读段句柄由 `std::shared_ptr` 持有，`Get()` 读前拷贝 `shared_ptr` 副本；`Compact()` 切换索引并从段表摘除旧段后，在 `shared_ptr` 自定义删除器（或无引用时）关闭句柄再调用 `RemoveFile` 删除旧 `.data`/`.hint`，确保 Windows 下不会因读句柄未释放导致删除报错。
4. **验收测试（`tests/test_compact.cpp`）**：
   - **空间回收测试**：设 `max_segment_bytes = 64 * 1024`，对 500 个 key 执行 100,000 次随机覆写与部分删除，记录 `Compact()` 前后的 `total_disk_bytes`，断言磁盘体积大幅收缩且全部存活 key 值 100% 正确、已删 key 返回空。
   - **Hint 恢复与损坏回退测试**：`Compact()` 生成 `.hint` 后重开验证正常；再故意损坏/截断 `.hint` 文件后重开，验证自动回退 `.data` 成功恢复；再损坏不可变 `.data` 文件，验证重开返回 `StatusCode::kCorruption`。
   - **墓碑防复活与 Compaction 崩溃测试**：在多段存在旧值+删除墓碑的场景下，利用 `FaultVfs` 在 Compaction 写 `.tmp` 途中、转正前、删旧段前分别注入崩溃并重开，验证已删 key 绝不复活、存活 key 零丢失。
   - **并发读写 + Compaction 压测**：启动 4 个读线程 + 1 个写线程持续操作，同时主线程周期性执行 `Compact()`，断言全程无数据错乱且 TSan 零竞争告警。

## 输出要求
给出每个新增或修改文件的完整代码，不写占位符。

## 自检验收命令
```bash
# Linux / macOS - ASan + UBSan
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

# Linux / macOS - TSan（并发竞争检测）
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_TSAN=ON
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure

# Windows (MSVC)
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```
````

---

## M6：CLI 工具、libFuzzer 模糊测试、双平台 CI 与 README

````text
你正在参与开发 `bitcask-cpp`。M1-M5 核心引擎、故障注入与并发 Compaction 测试已全部通过。

## 本阶段目标（M6）
补齐可交付开源项目的最后一公里：命令行工具 `bitcask_cli`、恢复逻辑的 `libFuzzer` 模糊测试目标、GitHub Actions 双平台 CI 配置，以及简洁务实的 `README.md`。

## 本次随附输入文件
- `SPEC.md`
- `CMakeLists.txt`
- `include/bitcask/status.hpp`
- `include/bitcask/options.hpp`
- `include/bitcask/vfs.hpp`
- `include/bitcask/db.hpp`
- `src/codec.hpp`
- `tests/fault_vfs.hpp`

## 允许新增 / 修改的文件
- 新增 `tools/bitcask_cli.cpp`
- 新增 `fuzz/fuzz_recovery.cpp`
- 新增 `.github/workflows/ci.yml`
- 新增 `README.md`
- 修改 `CMakeLists.txt`（新增 `bitcask_cli` 目标，新增默认关闭的 `BITCASK_BUILD_FUZZER` 选项用于构建 `fuzz_recovery`）

## 关键实现约束
1. **CLI 工具（`tools/bitcask_cli.cpp`）**：
   - 支持子命令：
     - `bitcask_cli put <dir> <key> <value>`
     - `bitcask_cli get <dir> <key>`（未找到返回非零退出码并提示 not found）
     - `bitcask_cli del <dir> <key>`
     - `bitcask_cli compact <dir>`
     - `bitcask_cli stats <dir>`（输出 `live_keys`、`live_bytes`、`total_disk_bytes`、`segment_count`）
     - `bitcask_cli inspect <path_to_data_or_hint_file>`（逐条打印偏移、flags、timestamp、key_size、value_size 及 CRC 校验结果，遇到截断/损坏清晰标出字节偏移，便于排查线上段文件）
2. **模糊测试目标（`fuzz/fuzz_recovery.cpp`）**：
   - 在 `CMakeLists.txt` 中由 `option(BITCASK_BUILD_FUZZER "Build libFuzzer targets (Clang only)" OFF)` 控制，避免影响默认 MSVC/GCC 构建。
   - 在 `LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)` 中，将输入字节拆分为 `000001.data`、`000001.hint` 和 `000002.data` 塞进内存 `FaultVfs`，调用 `DB::Open`（限制较小的 `max_key_bytes`/`max_value_bytes` 防单次分配过大），若打开成功则再尝试 `Get`、`Put`、`Compact`。要求全程零崩溃、零 UB、零内存泄漏。
3. **GitHub Actions CI（`.github/workflows/ci.yml`）**：
   - 覆盖三个 Job：
     - `ubuntu-clang-sanitizers`：Clang 分别构建并跑通 ASan+UBSan 与 TSan 全部 CTest，顺带编译 `fuzz_recovery` 并用 `-max_total_time=30` 跑一轮快速烟测。
     - `ubuntu-release`：Release 模式构建并跑通 CTest + 简单调用 `bitcask_cli` 烟测。
     - `windows-msvc`：MSVC Debug 与 Release 构建并跑通全部 CTest。
4. **`README.md`**：
   - 保持工程师风格，去掉营销废话：简述特性、磁盘二进制布局、故障注入验证思路、构建/测试命令、`bitcask_cli` 用法以及 M1-M6 已验证的边界保证。

## 输出要求
给出每个新增或修改文件的完整代码。

## 自检验收命令
```bash
# Linux (Clang) 编译运行测试 + 60 秒 Fuzz 烟测
cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON -DBITCASK_BUILD_FUZZER=ON
cmake --build build-fuzz -j
ctest --test-dir build-fuzz --output-on-failure
./build-fuzz/fuzz_recovery -max_total_time=60

# Windows (MSVC)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```
````

---

## 附：报错自动修补闭环 Prompt

````text
上述自检命令执行失败，原始报错日志如下：

```text
[把完整的编译器报错或 CTest / Sanitizer 输出粘贴在这里]
```

请先用一句话指出根因，再严格遵守 `SPEC.md` 约束修复对应文件，输出修改后的完整文件内容（不要省略代码，不要放宽编译器告警级别或删除测试断言）。
````
