# bitcask-cpp Engineering Specification (V1)

## 1. Scope & Architecture
- **Language & Build**: C++20, CMake >= 3.20, zero third-party runtime or test dependencies.
- **Model**: Single-process, thread-safe (shared_mutex) embedded Bitcask KV engine supporting `Put`, `Get`, `Delete`, `Sync`, `Compact`, and `GetStats`.
- **Non-Goals (V1)**: No transactions, no range scan/iterators, no compression, no network protocol.
- **Key Invariant**: All filesystem access MUST go through `bitcask::Vfs` so `FaultVfs` can deterministically simulate crash/torn-write/unflushed-buffer loss in unit tests.

## 2. On-Disk Format (All Multi-Byte Integers Little-Endian)

### 2.1 File Naming
- Data segment: `%06u.data` (e.g., `000001.data`), monotonically increasing `uint32_t file_id` starting at `1`.
- Hint file: `%06u.hint` (e.g., `000001.hint`), optional accelerated index for an immutable data segment.
- Temporary files during compaction: `%06u.data.tmp`, `%06u.hint.tmp`, finalized via `Sync()` + `RenameAtomic()` + `SyncDir()`.
- Exclusive directory lock file: `LOCK`.

### 2.2 Data Record Layout (21-Byte Fixed Header)
| Offset | Size | Field | Rule |
|---|---|---|---|
| 0 | 4 | `crc32c` | Castagnoli CRC32C covering bytes `[4 .. 21 + key_size + value_size)` |
| 4 | 1 | `flags` | `0x00` = Put, `0x01` = Tombstone (Delete). Any other value = `Corruption` |
| 5 | 4 | `key_size` | `1 <= key_size <= options.max_key_bytes` |
| 9 | 4 | `value_size` | `0 <= value_size <= options.max_value_bytes`; MUST be `0` if `flags == 0x01` |
| 13 | 8 | `timestamp_ns` | Monotonically increasing sequence / timestamp |
| 21 | `key_size` | `key` | Raw bytes |
| `21 + key_size` | `value_size` | `value` | Raw bytes |

### 2.3 Hint Record Layout (28-Byte Fixed Header)
| Offset | Size | Field | Rule |
|---|---|---|---|
| 0 | 4 | `crc32c` | Castagnoli CRC32C covering bytes `[4 .. 28 + key_size)` |
| 4 | 8 | `timestamp_ns` | Same timestamp as the corresponding data record |
| 12 | 8 | `record_offset` | Byte offset of the full data record (starting at its `crc32c`) in `.data` |
| 20 | 4 | `record_size` | Total byte length (`21 + key_size + value_size`) of the data record |
| 24 | 4 | `key_size` | `1 <= key_size <= options.max_key_bytes` |
| 28 | `key_size` | `key` | Raw bytes |

### 2.4 In-Memory Index (`KeyDir`)
`key -> { uint32_t file_id; uint64_t record_offset; uint32_t record_size; uint64_t timestamp_ns; }`
- Storing full record offset/size enables `Get()` to issue a single `PRead()` and verify CRC32C before returning `value`.

## 3. Hard Prohibitions (DO NOT Violate)
1. **No packed struct casting**: NEVER serialize/deserialize on-disk headers using `struct __attribute__((packed))` or `reinterpret_cast` on multi-byte structs. Always use explicit byte-shift Little-Endian encoders/decoders (`WriteLE32/64`, `ReadLE32/64`).
2. **No silent corruption in immutable segments**:
   - In **immutable segments** (`file_id < active_file_id`), any `kTruncated` or `kCorruption` MUST immediately fail `Open()` with `StatusCode::kCorruption`.
   - In the **active segment** (highest `file_id`), `kTruncated` at EOF (or a corrupted incomplete final record reaching EOF) MUST be recovered by `Truncate(last_valid_offset)` + `Sync()`. Mid-segment corruption followed by intact records MUST fail with `kCorruption`.
   - If a `.hint` file is truncated or corrupted, discard the hint and fall back to scanning its `.data` file.
3. **No tombstone resurrection or lost concurrent writes during `Compact()`**:
   - Tombstones MAY be dropped ONLY when compaction includes ALL segments older than the newest compacted segment.
   - When updating `KeyDir` after compaction, compare `(old_file_id, old_record_offset)` under write lock; skip updating if `KeyDir` already points to a newer write.
4. **Cross-platform durability & handle lifetime**:
   - POSIX: After creating a new segment or `RenameAtomic()`, ALWAYS call `Vfs::SyncDir(dir)`.
   - Windows: Manage each readable segment via `std::shared_ptr`; release engine references after `Compact()` so open handles close before/on unlinking (defer unlink if in-flight readers hold handles).
5. **Overflow safety**: Compute `uint64_t total_size = uint64_t{kHeaderSize} + key_size + value_size` BEFORE any buffer slicing or allocation.

## 4. Milestones & Acceptance Gates (M1 - M6)
- **M1 (Codec & CRC32C)**:
  - `crc32c::Value("123456789") == 0xE3069283u`; incremental `Extend` matches single-shot at all split offsets.
  - Data/Hint round-trip passes; every single-bit flip rejected; every byte truncation returns `kTruncated`; `0xFFFFFFFF` size fields never overflow or OOM.
  - Zero warnings under `-Wall -Wextra -Wpedantic -Werror -Wconversion` and ASan+UBSan clean.
- **M2 (Cross-Platform VFS & Base FaultVfs)**:
  - `vfs_posix.cpp`, `vfs_win32.cpp`, and in-memory `FaultVfs` pass identical contract tests (`PRead`, `Append`, `Truncate`, `RenameAtomic`, `ListDir`, exclusive `LockFile`).
- **M3 (Single-Segment DB & Differential Oracle)**:
  - 20,000 randomized `Put`/`Get`/`Delete` ops + reopen every 500 ops matches `std::unordered_map` 100% byte-for-byte.
- **M4 (Crash & Torn-Write Injection)**:
  - Byte-by-byte torn-write loop (`1 .. record_size - 1`) rolls back cleanly.
  - 1,000 randomized crash rounds (dropping un-synced `buffered_` writes, partial flushes, EIO) preserve 100% of synced writes and leave un-synced writes strictly in `{old_value, new_value}`.
- **M5 (Segment Rotation, Hint Files & Compaction)**:
  - 100k overwrites + `Compact()` shrinks disk usage; crash injection during compaction never resurrects deleted keys; 4 readers + 1 writer + concurrent `Compact()` passes TSan cleanly.
- **M6 (CLI, Fuzzing & CI)**:
  - `bitcask_cli` works; `libFuzzer` on recovery runs 60s with zero crashes/UB; GitHub Actions green on Ubuntu (Clang ASan/UBSan/TSan) + Windows (MSVC).
