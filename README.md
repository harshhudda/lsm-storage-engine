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

### Compaction Lifecycle (`compact()`)

1. When more than one SSTable exists, `compact()` reads all SSTables from oldest (`sst_0.db`) to newest (`sst_<N-1>.db`) into an ordered `std::map` so newer writes overwrite older ones.
2. Any key whose latest state is `TOMBSTONE` is dropped.
3. Surviving key-value pairs are written atomically to `sst_compact.tmp`.
4. Old `sst_*.db` files are deleted, `sst_compact.tmp` is renamed to `sst_0.db`, and its `BloomFilter` and `sparse_index` are rebuilt in memory.
5. On startup, `recover()` removes any leftover `sst_compact.tmp`, reloads all sequential `sst_<id>.db` files, and replays `wal.log` into the MemTable.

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

Evaluated locally on SSD (`g++ -std=c++17 -O2`) with `10,000` unique keys (`20,000` total writes including `2x` overwrites), `5,000` random positive lookups, and `5,000` negative lookups (`MEMTABLE_LIMIT = 500`, `SPARSE_INTERVAL = 64`, `8192`-bit Bloom filter across 40 flushed SSTables):

| Workload | LSM-Tree Engine | Bitcask KV Engine | Takeaway |
| --- | --- | --- | --- |
| **20k Writes (10k + 10k overwrite)** | `1202.58 ms` | `182.03 ms` | Bitcask is ~6.6x faster via $O(1)$ hash updates and sequential appends vs. $O(\log M)$ `std::map` + 40 flushes. |
| **5k Positive Point Lookups** | `469.61 ms` | `318.21 ms` | Bitcask jumps directly via offset; LSM checks recent SSTables using Bloom filters + sparse index `seekg()`. |
| **5k Negative Lookups** | `68.88 ms` (`199,006` skips) | `2.19 ms` | Bloom filters skipped `199,006 / 200,000` SSTable file opens in RAM (~`0.50%` empirical FPR). |
| **Range Scan (501 sorted keys)** | `5.40 ms` | `N/A` | Sorted MemTable + SSTables enable native range queries without full-DB sorting. |
| **Major Compaction** | `89.56 ms` | `724.40 ms` | LSM is ~8.1x faster because merging sorted SSTables is sequential, whereas Bitcask compaction issues random seeks. |
| **Disk Footprint (Before → After)** | `837 KB → 418 KB` | `935 KB → 467 KB` | Both engines reclaim ~50% disk space from overwritten records after compaction. |

### Bloom Filter Sizing Impact

Sizing the Bloom filter to roughly ~16 bits per key (`8192` bits for `500` keys per SSTable) reduced `5,000` negative lookup latency from `12,694.64 ms` (`0` skips due to bit saturation at `128` bits) down to `68.88 ms` (`199,006` skips)—aligning with the theoretical false-positive rate $(1 - e^{-kn/m})^k \approx 0.47\%$ for $k = 3$ hash functions.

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
