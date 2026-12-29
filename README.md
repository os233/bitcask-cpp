# bitcask-cpp

C++20、零第三方依赖的嵌入式 Bitcask KV 引擎（单进程、线程安全），带 POSIX / Win32 双 VFS、确定性故障注入测试、在线 Compaction、CLI 工具和 Clang libFuzzer 目标。

## 特性与边界

- `Put` / `Get` / `Delete` / `Sync` / `Compact` / `GetStats`；`std::shared_mutex` 读写锁保护内存索引。
- 数据段按 `max_segment_bytes` 自动轮转；Compaction 为不可变段生成 `.hint` 索引，支持损坏回退与严格校验；并发 Compact 返回 `kBusy`。
- 仅单进程独占目录（`LOCK` 文件排他锁）。非目标：事务、范围扫描/迭代器、压缩、网络协议、多进程写入。
- 所有文件系统访问均通过 `bitcask::Vfs`，测试可用内存 `FaultVfs` 精确注入崩溃、半写、位翻转与 I/O 错误。

## 磁盘布局（多字节整数均为小端）

- 数据段：`%06u.data`，提示文件：`%06u.hint`，临时文件：`%06u.data.tmp` / `%06u.hint.tmp`，锁文件：`LOCK`。
- Data 记录头 21 字节：`crc32c(4) | flags(1) | key_size(4) | value_size(4) | timestamp_ns(8)`，随后是 key 与 value。`flags=0x00` 为 Put，`0x01` 为 Tombstone（value_size 必须为 0）。CRC32C 覆盖 `[4, 21 + key_size + value_size)`。
- Hint 记录头 28 字节：`crc32c(4) | timestamp_ns(8) | record_offset(8) | record_size(4) | key_size(4)`，随后是 key。CRC32C 覆盖 `[4, 28 + key_size)`。
- 禁止 packed struct 强转；所有头字段通过显式位移编解码。总长度计算在任何切片/分配之前以 `uint64_t` 完成。

## 恢复与持久性模型

- **活跃段（最大 `file_id`）**：只允许截断“明确未完整的尾部”（尾部字节不足 21 字节，或有效头声明的记录长度越过 EOF 且之后不存在完整记录链）。完整记录 CRC 错误、头部非法、中间损坏一律返回 `kCorruption`；篡改中间记录 size 使其越过 EOF 会被识别为中间损坏并拒绝，原文件不被截断。
- **不可变段**：严格全量校验；任何截断/损坏立即返回 `kCorruption`，绝不静默丢数据。`.hint` 必须完整覆盖 `.data` 的每个字节、与源记录逐条比对 key/timestamp/record_size 并校验源记录 CRC；任何不满足（含裁掉末条、字段指错、data 被改）都会丢弃 hint 并回退严格扫描 `.data`。
- **Compaction**：独立互斥锁拒绝并发；写锁下拍快照后释放锁做磁盘合并；输出写临时文件并 `Sync`，`RenameAtomic` 后 `SyncDir` 原子持久发布，再按 `file_id` 升序逐段删除旧数据/提示并 `SyncDir`。删除失败会停止并返回 `kIoError`，保留剩余旧数据（恢复时仍正确）。墓碑仅在合并覆盖全部更旧段时丢弃。KeyDir 更新逐条比对源 `(file_id, record_offset, timestamp)`，不覆盖并发新写入。恢复按 `(timestamp_ns, file_id, offset)` 逻辑版本重放（含墓碑），复制出的旧记录不会覆盖新写。
- **Sync 承诺**：不开启 `sync_on_write` 时，`Put`/`Delete` 只把完整记录写入文件（进程内可见、可被 `Get` 读取），只有 `Sync()` 成功返回（POSIX `fsync` / Windows `FlushFileBuffers`）才保证掉电后保留。`sync_on_write=true` 在每次写后执行 `Sync`。写入失败会回滚截断并校验长度；若回滚失败则进入显式不可写状态（后续写返回 `kIoError`）。段创建、轮转、Compaction 发布/清理均按约定调用 `SyncDir`。
- **Windows 目录同步语义**：Win32 没有可移植的目录 `fsync`；`SyncDir` 在 Windows 上是 no-op，`RenameAtomic` 使用 `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`。文件内容由 `FlushFileBuffers` 保证；目录项持久性的强保证弱于 POSIX，属于真实平台限制。
- **Windows 句柄生命周期**：只读段句柄由 `std::shared_ptr` 持有并带 `FILE_SHARE_READ|WRITE|DELETE`；Compaction 先摘除并释放旧段引用再删除旧文件，读请求在共享锁内完成，不会因在途读阻塞重命名/删除。
- **文件锁**：POSIX 使用 `flock(LOCK_EX|LOCK_NB)`，Windows 使用 `LockFileEx(LOCKFILE_EXCLUSIVE_LOCK|LOCKFILE_FAIL_IMMEDIATELY)`；同一目录重复打开或并发 Open 返回 `kBusy`。

## 构建与测试

```bash
# Windows MinGW（本机已验证）
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j 4
ctest --test-dir build --output-on-failure

# Linux / macOS（ASan+UBSan）
cmake -B build-asan -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

# Linux / macOS（TSan）
cmake -B build-tsan -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_TSAN=ON
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure

# libFuzzer（仅 Clang）
cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug -DBITCASK_ENABLE_ASAN=ON -DBITCASK_BUILD_FUZZER=ON
cmake --build build-fuzz -j
./build-fuzz/fuzz_recovery -max_total_time=60

# Windows MSVC
cmake -B build-msvc -DCMAKE_BUILD_TYPE=Debug
cmake --build build-msvc --config Debug
ctest --test-dir build-msvc -C Debug --output-on-failure
```

测试使用独立临时目录（默认系统临时目录或 `FaultVfs` 内存目录），只清理自己创建的数据。

### 测试套件

- `test_codec`：CRC32C、数据/提示记录编解码、单比特翻转、截断、溢出、随机流。
- `test_vfs`：同一契约套件分别跑 `DefaultVfs` 与 `FaultVfs`（并发 PRead、Append/Sync/Truncate、Rename 覆盖、ListDir、排他锁）。
- `test_oracle`：`FaultVfs` 与 `DefaultVfs` 各 20,000 次随机差分操作，每 500 次 Sync+重开并与 `std::unordered_map` 全量比对，重复 Open 返回 `kBusy`。
- `test_crash`：逐字节半写回滚、中间/尾部损坏拒绝且不截断、1,000 轮随机崩溃一致性 oracle（Drop/Prefix/Garbled，命名空间持久性独立建模）、I/O 错误与短写原子性、显式不可写状态。
- `test_compact`：100k 覆写空间回收、真实 VFS 多段 Compact、hint 恢复/损坏/恶意字段回退、墓碑防复活、Compaction 每个 OpenAppend/Append/Sync/RenameAtomic/SyncDir/RemoveFile 失败点注入 + 在每次 Rename/SyncDir/Remove 前崩溃、快照后并发写/删/Sync 确定性屏障（含崩溃与第二个 Compact kBusy）、4 读 1 写 + 周期 Compact 压测。

`FaultVfs` 的关键设计：每个文件维护 `content`（含未刷盘追加）与 `synced`（最近一次成功 Sync）以及自上次 Sync 以来的 Append 块边界；崩溃模拟按文件计算持久内容，并使用独立的持久命名空间快照（仅 `SyncDir` 提交新建/重命名/删除），因此未 `SyncDir` 的新文件或重命名在崩溃后会回退。支持 `InjectIoError`、`InjectShortAppend`、`TruncateRawFile`、`FlipBitRawFile` 与确定性并发门控 `SetGate`。

## CLI 用法

```text
bitcask_cli put <dir> <key> <value>
bitcask_cli get <dir> <key>          # 未找到打印 not found 并返回非零
bitcask_cli del <dir> <key>
bitcask_cli compact <dir>
bitcask_cli stats <dir>              # live_keys / live_bytes / total_disk_bytes / segment_count
bitcask_cli inspect <data-or-hint-file>
```

`inspect` 逐条打印偏移、flags、timestamp、key_size、value_size（hint 打印 record_offset/record_size）及 CRC 结果，遇到截断/损坏会标出字节偏移并以非零退出。`live_bytes` 为存活记录的总记录字节数（含 21 字节头），`total_disk_bytes` 统计 `.data` 与 `.hint` 文件大小（不含 `LOCK` 与临时文件）。

## 验证记录

各阶段实际执行的命令、测试数、退出码与未实测项见 [docs/verification.md](docs/verification.md)。Linux Clang ASan/UBSan/TSan、libFuzzer 与 MSVC 由 `.github/workflows/ci.yml` 覆盖。

## License

MIT, Copyright (c) 2026 os233. 见 [LICENSE](LICENSE)。
