# LSM-Tree Storage Engine (`lsm-storage-engine`)

A lightweight, portable, header-only C++17 implementation of a Log-Structured Merge-Tree (LSM-Tree) key-value storage engine featuring a Write-Ahead Log (WAL), sorted in-memory MemTable, immutable disk SSTables, per-SSTable Bloom filters, sparse primary indexes, range scans, and major compaction.

---

## Architecture Overview

### Write Path & Read Path

```text
WRITE PATH: put(k, v) / remove(k)
  │
  ├──► [1] Append & flush to wal.log (crash durability)
  │
  └──► [2] Insert into MemTable (std::map<string, string>)
             │  (deletes write TOMBSTONE = "__TOMBSTONE__")
             ▼
         MemTable size >= MEMTABLE_LIMIT ?
             ├── No  ──► Done
             └── Yes ──► Flush sorted entries to sst_<N>.db
                         Build BloomFilter (8192-bit / 1 KB per SSTable) + Sparse Index
                         Truncate wal.log & clear MemTable

READ PATH: get(k)
  │
  ├──► [1] Check active MemTable
  │          ├── Found TOMBSTONE ──► return std::nullopt
  │          └── Found value     ──► return value
  │
  └──► [2] Scan SSTables newest → oldest (sst_<N-1>.db ... sst_0.db)
             │
             ├── BloomFilter.possibly_contains(k) == false
             │     └── Skip disk I/O (++bloom_skips_)
             │
             └── BloomFilter == true
                   └── Binary search sparse_index (upper_bound)
                       ──► file.seekg(start_offset)
                       ──► Sequential bounded scan until key >= k
```

---

## Binary Record Framing & Compaction Lifecycle

### Binary Record Framing

Both `wal.log` and `sst_<N>.db` files use length-prefixed binary framing so arbitrary byte payloads (including spaces and newlines in values) are stored unambiguously:

```text
<key_len> <val_len>\n<key_bytes><val_bytes>
```

- `<key_len>` and `<val_len>` are ASCII decimal byte lengths separated by a single space and terminated by `\n` (`0x0A`).
- `<key_bytes>` and `<val_bytes>` follow immediately as raw binary bytes.
- Deletions are encoded identically with `val = "__TOMBSTONE__"`.

3. On `get(k)` and `scan(start, end)`, each `SSTableMeta` reuses a cached binary `std::ifstream` file handle (`clear()` + `seekg(...)`) rather than opening a fresh file descriptor per lookup, avoiding per-lookup OS syscall overhead.

### Configuration (`LSMStore` Constructor)

```cpp
LSMStore(std::size_t memtable_limit = 4,
         std::size_t sparse_interval = 2,
         std::filesystem::path data_dir = ".");
```

- `memtable_limit`: Maximum entries in the MemTable before flushing to an SSTable.
- `sparse_interval`: Sampling stride for the per-SSTable sparse primary index.
- `data_dir`: Directory where `wal.log`, `sst_<N>.db`, and `sst_compact.tmp` are stored (created automatically if absent; defaults to `"."`).

### Compaction Lifecycle (`compact()`)

1. If the active MemTable is non-empty, `compact()` flushes it to an SSTable first so recent overwrites and tombstones (`< MEMTABLE_LIMIT`) are included in the merge.
2. When more than one SSTable exists, `compact()` reads all SSTables from oldest (`sst_0.db`) to newest (`sst_<N-1>.db`) using their cached file handles into an ordered `std::map` so newer writes overwrite older ones.
3. Any key whose latest state is `TOMBSTONE` is dropped.
4. Surviving key-value pairs are written atomically to `sst_compact.tmp`.
5. Cached SSTable file handles are explicitly closed/reset before deleting old `sst_*.db` files (ensuring Windows file-lock safety), `sst_compact.tmp` is renamed to `sst_0.db`, and its `BloomFilter`, `sparse_index`, and cached read handle are rebuilt in memory.
6. On startup, `recover()` removes any leftover `sst_compact.tmp`, reloads all sequential `sst_<id>.db` files, and replays `wal.log` into the MemTable.

---

## Time & Space Complexity

Let $M$ be `MEMTABLE_LIMIT`, $N$ be total keys across $K$ SSTables, $S$ be `SPARSE_INTERVAL`, and $B$ be the Bloom filter bit width (8192 bits / 1 KB per SSTable).

| Operation | Time Complexity | Space / Disk Notes |
| --- | --- | --- |
| `put(k, v)` / `remove(k)` | $O(\log M)$ amortized (flush is $O(M)$) | Sequential append to `wal.log`; $O(M)$ RAM |
| `get(k)` | $O(\log M + K \cdot (\log(N / (K \cdot S)) + S))$ | Bloom filter avoids disk reads on negative lookups |
| `scan(start, end)` | $O(\sum_{i=0}^{K-1} \text{SSTable}_i + M \log M)$ | Merges SSTables + MemTable in sorted order |
| `compact()` | $O(N \log N)$ | Reclaims space from overwrites and tombstones |
| In-Memory Metadata | — | $O(M + N / S + K \cdot B)$ |

---

## Engineering Trade-offs: LSM-Tree vs. Bitcask

| Dimension | This LSM-Tree Engine | Bitcask-Style Hash Engine |
| --- | --- | --- |
| **Point Lookup I/O** | Checks MemTable, then newest-to-oldest SSTables; Bloom filters skip non-matching files and sparse index `seekg()` bounds reads to $\le S$ records. | Single $O(1)$ disk seek per lookup via an in-memory hash table (`keydir`). |
| **Range Scans (`scan`)** | Native ordered scans via sorted MemTable and sorted SSTables. | Requires scanning the entire dataset and sorting keys (no key ordering on disk). |
| **RAM Footprint** | Low: stores only active MemTable ($M$), Bloom filters, and $1/S$ sparse index entries. | Higher: every live key and its file offset must fit in RAM. |
| **Write Amplification** | Higher over time: data is written to WAL, flushed to SSTable, and rewritten during compaction. | Lower on initial writes (single append); compaction/merge still rewrites live data. |

---

## Benchmark: LSM-Tree vs. Bitcask

Evaluated locally (`g++ -std=c++17 -O2`, 5-iteration median via `std::chrono::steady_clock`) against the Bitcask-style engine (`KVStore` with persistent `read_file_` handle) using `10,000` unique keys (`20,000` writes with `2x` overwrites), `5,000` positive point lookups, `5,000` negative point lookups, a `500`-key range scan, and `500` deletes before compaction (`MEMTABLE_LIMIT = 500`, `SPARSE_INTERVAL = 64`, `8192`-bit Bloom filter across 40+ SSTables).

### Mode A — Sequential Keys (`user:000000` .. `user:009999`)

Produces disjoint SSTable key ranges:

| Benchmark | Ops | LSM Time (ms) | LSM Ops/sec | Bitcask Time (ms) | Bitcask Ops/sec |
| --- | ---: | ---: | ---: | ---: | ---: |
| **Initial Inserts** | 10,000 | `556.40` | `17,973` | `92.85` | `107,695` |
| **Overwrites** | 10,000 | `535.10` | `18,688` | `73.48` | `136,087` |
| **Positive Point Lookups** | 5,000 | `105.24` | `47,511` | `16.14` | `309,768` |
| **Negative Point Lookups** | 5,000 | `10.17` | `491,512` | `0.31` | `16,228,497` |
| **Range Scan (500 keys)** | 500 | `3.35` | `149,325` | `N/A` | `N/A` |
| **Major Compaction** | 1 | `71.91` | `N/A` | `81.90` | `N/A` |

- **Disk Usage:** LSM-Tree `852.32 KB → 398.44 KB` (**53.25% reclaimed**), `199,006` Bloom filter skips on 5k negative lookups; Bitcask `944.61 KB → 444.82 KB` (**52.91% reclaimed**).

### Mode B — Shuffled Keys (`std::shuffle`, seed=`42`)

Produces overlapping SSTable key ranges across all flushed SSTables to stress multi-SSTable `get()`, `scan()`, and `compact()`:

| Benchmark | Ops | LSM Time (ms) | LSM Ops/sec | Bitcask Time (ms) | Bitcask Ops/sec |
| --- | ---: | ---: | ---: | ---: | ---: |
| **Initial Inserts** | 10,000 | `615.75` | `16,240` | `121.31` | `82,431` |
| **Overwrites** | 10,000 | `553.03` | `18,082` | `66.74` | `149,836` |
| **Positive Point Lookups** | 5,000 | `105.27` | `47,499` | `17.21` | `290,446` |
| **Negative Point Lookups** | 5,000 | `10.73` | `465,827` | `0.33` | `14,934,289` |
| **Range Scan (500 keys)** | 500 | `2.79` | `179,160` | `N/A` | `N/A` |
| **Major Compaction** | 1 | `72.65` | `N/A` | `85.27` | `N/A` |

- **Disk Usage:** LSM-Tree `852.32 KB → 397.91 KB` (**53.32% reclaimed**), `199,058` Bloom filter skips on 5k negative lookups; Bitcask `944.61 KB → 444.29 KB` (**52.97% reclaimed**).

### Key Performance Notes

- **Cached Read Handles:** Keeping an open `std::ifstream` inside `SSTableMeta` cut `5,000` positive lookups from `429.85 ms` down to `105.24 ms` (~4.1x faster) and negative lookups from `61.60 ms` to `10.17 ms` (~6.1x faster).
- **Bloom Filter Sizing Impact:** Sizing the Bloom filter to ~16 bits per key (`8192` bits for `500` keys per SSTable) avoids bit saturation (~`0.47%` theoretical FPR for $k = 3$ hashes), skipping ~`99.5%` of SSTable seeks on negative lookups (`199,006 / 200,000` checks).

---

## Build & Run

Requires a C++17 compiler (`g++` 8+ / Clang / MSVC).

### Run the Automated Test Suite

```bash
g++ -std=c++17 -O2 -Wall -Wextra tests.cpp -o tests
./tests
```

On Windows PowerShell / CMD:

```powershell
g++ -std=c++17 -O2 -Wall -Wextra tests.cpp -o tests.exe
.\tests.exe
```

### Run the Demo

```bash
g++ -std=c++17 -O2 -Wall -Wextra main.cpp -o main
./main
```

On Windows PowerShell / CMD:

```powershell
g++ -std=c++17 -O2 -Wall -Wextra main.cpp -o main.exe
.\main.exe
```
