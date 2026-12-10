#include "lsm_store.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

static void cleanup_db_files() {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(".", ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        const bool is_sst = name.rfind("sst_", 0) == 0 &&
                            name.size() > 7 &&
                            name.compare(name.size() - 3, 3, ".db") == 0;
        if (is_sst || name == "wal.log" || name == "sst_compact.tmp") {
            fs::remove(entry.path(), ec);
        }
    }
}

struct ScopedCleanup {
    ScopedCleanup() { cleanup_db_files(); }
    ~ScopedCleanup() { cleanup_db_files(); }
};

void test_basic_crud_and_overwrites() {
    ScopedCleanup guard;
    {
        LSMStore db;
        assert(!db.get("missing").has_value());

        db.put("k1", "v1");
        db.put("k2", "v2");
        assert(db.get("k1") == "v1");
        assert(db.get("k2") == "v2");

        // Overwrite existing key in MemTable
        db.put("k1", "v1_updated");
        assert(db.get("k1") == "v1_updated");
        assert(!db.get("k3").has_value());
    }
    std::cout << "[PASS] 1. Basic CRUD & Overwrites\n";
}

void test_memtable_flush_and_sstable_precedence() {
    ScopedCleanup guard;
    {
        LSMStore db(4, 2);

        // Batch 1 -> flushes sst_0.db
        db.put("a", "1");
        db.put("b", "2");
        db.put("c", "3");
        db.put("d", "4");
        assert(fs::exists("sst_0.db"));
        assert(!fs::exists("sst_1.db"));

        // Batch 2 -> flushes sst_1.db (overwrites "b" and "d")
        db.put("b", "2_v2");
        db.put("d", "4_v2");
        db.put("e", "5");
        db.put("f", "6");
        assert(fs::exists("sst_1.db"));

        // Active MemTable overwrite of "a"
        db.put("a", "1_mem");

        // Newest-to-oldest precedence: MemTable -> sst_1.db -> sst_0.db
        assert(db.get("a") == "1_mem");
        assert(db.get("b") == "2_v2");
        assert(db.get("c") == "3");
        assert(db.get("d") == "4_v2");
        assert(db.get("e") == "5");
        assert(db.get("f") == "6");
    }
    std::cout << "[PASS] 2. MemTable Flush & SSTable Precedence\n";
}

void test_tombstone_deletion_masking() {
    ScopedCleanup guard;
    {
        LSMStore db(4, 2);

        // Flush sst_0.db
        db.put("k1", "v1");
        db.put("k2", "v2");
        db.put("k3", "v3");
        db.put("k4", "v4");

        // Delete k2 while tombstone is still in MemTable
        db.remove("k2");
        assert(!db.get("k2").has_value());

        // Flush sst_1.db containing k2's tombstone and another delete k4
        db.put("k5", "v5");
        db.put("k6", "v6");
        db.remove("k4");
        assert(fs::exists("sst_1.db"));

        assert(!db.get("k2").has_value());
        assert(!db.get("k4").has_value());
        assert(db.get("k1") == "v1");
        assert(db.get("k3") == "v3");

        auto rows = db.scan("k1", "k6");
        assert(rows.size() == 4);
        assert((rows[0] == std::pair<std::string, std::string>{"k1", "v1"}));
        assert((rows[1] == std::pair<std::string, std::string>{"k3", "v3"}));
        assert((rows[2] == std::pair<std::string, std::string>{"k5", "v5"}));
        assert((rows[3] == std::pair<std::string, std::string>{"k6", "v6"}));
    }
    std::cout << "[PASS] 3. Tombstone Deletion Masking\n";
}

void test_multi_source_range_scan() {
    ScopedCleanup guard;
    {
        LSMStore db(4, 2);

        // sst_0.db
        db.put("user:01", "Alice");
        db.put("user:03", "Charlie");
        db.put("user:05", "Eve");
        db.put("user:07", "Grace");

        // sst_1.db
        db.put("user:02", "Bob");
        db.put("user:03", "Charlie_v2");
        db.remove("user:05");
        db.put("user:08", "Heidi");

        // Active MemTable
        db.put("user:04", "Dave");
        db.remove("user:07");
        db.put("user:06", "Frank");

        auto rows = db.scan("user:02", "user:07");
        assert(rows.size() == 4);
        assert((rows[0] == std::pair<std::string, std::string>{"user:02", "Bob"}));
        assert((rows[1] == std::pair<std::string, std::string>{"user:03", "Charlie_v2"}));
        assert((rows[2] == std::pair<std::string, std::string>{"user:04", "Dave"}));
        assert((rows[3] == std::pair<std::string, std::string>{"user:06", "Frank"}));
    }
    std::cout << "[PASS] 4. Multi-Source Range scan()\n";
}

void test_wal_crash_and_restart_recovery() {
    ScopedCleanup guard;
    {
        LSMStore db(4, 2);

        // Flushed to sst_0.db
        db.put("k1", "v1");
        db.put("k2", "v2");
        db.put("k3", "v3");
        db.put("k4", "v4");
        assert(fs::exists("sst_0.db"));

        // Unflushed writes in RAM + wal.log
        db.put("k2", "v2_wal");
        db.remove("k3");
        db.put("k5", "v5_wal");
        assert(fs::exists("wal.log"));
    }

    // Fresh instance recovers sst_0.db + wal.log
    {
        LSMStore recovered(4, 2);
        assert(recovered.get("k1") == "v1");
        assert(recovered.get("k2") == "v2_wal");
        assert(!recovered.get("k3").has_value());
        assert(recovered.get("k4") == "v4");
        assert(recovered.get("k5") == "v5_wal");

        auto rows = recovered.scan("k1", "k5");
        assert(rows.size() == 4);
        assert((rows[0] == std::pair<std::string, std::string>{"k1", "v1"}));
        assert((rows[1] == std::pair<std::string, std::string>{"k2", "v2_wal"}));
        assert((rows[2] == std::pair<std::string, std::string>{"k4", "v4"}));
        assert((rows[3] == std::pair<std::string, std::string>{"k5", "v5_wal"}));
    }
    std::cout << "[PASS] 5. WAL Crash & Restart Recovery\n";
}

void test_major_compaction() {
    ScopedCleanup guard;
    {
        LSMStore db(4, 2);

        // sst_0.db
        db.put("a", "old_a");
        db.put("b", "b_val");
        db.put("c", "old_c");
        db.put("d", "d_val");

        // sst_1.db
        db.put("a", "new_a");
        db.remove("b");
        db.put("e", "e_val");
        db.remove("c");

        // sst_2.db
        db.put("f", "f_val");
        db.remove("d");
        db.put("g", "g_val");
        db.put("h", "h_val");

        // Active MemTable key
        db.put("i", "i_val");

        assert(fs::exists("sst_0.db"));
        assert(fs::exists("sst_1.db"));
        assert(fs::exists("sst_2.db"));

        db.compact();

        assert(fs::exists("sst_0.db"));
        assert(!fs::exists("sst_1.db"));
        assert(!fs::exists("sst_2.db"));
        assert(!fs::exists("sst_compact.tmp"));

        // Verify stale values and tombstones are physically purged from sst_0.db
        {
            std::ifstream in("sst_0.db", std::ios::binary);
            std::string contents((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
            assert(contents.find("__TOMBSTONE__") == std::string::npos);
            assert(contents.find("old_a") == std::string::npos);
            assert(contents.find("old_c") == std::string::npos);
            assert(contents.find("b_val") == std::string::npos);
            assert(contents.find("d_val") == std::string::npos);
        }

        assert(db.get("a") == "new_a");
        assert(!db.get("b").has_value());
        assert(!db.get("c").has_value());
        assert(!db.get("d").has_value());
        assert(db.get("e") == "e_val");
        assert(db.get("f") == "f_val");
        assert(db.get("g") == "g_val");
        assert(db.get("h") == "h_val");
        assert(db.get("i") == "i_val");

        auto rows = db.scan("a", "i");
        assert(rows.size() == 6);
        assert((rows[0] == std::pair<std::string, std::string>{"a", "new_a"}));
        assert((rows[1] == std::pair<std::string, std::string>{"e", "e_val"}));
        assert((rows[2] == std::pair<std::string, std::string>{"f", "f_val"}));
        assert((rows[3] == std::pair<std::string, std::string>{"g", "g_val"}));
        assert((rows[4] == std::pair<std::string, std::string>{"h", "h_val"}));
        assert((rows[5] == std::pair<std::string, std::string>{"i", "i_val"}));
    }
    std::cout << "[PASS] 6. Major Compaction (compact())\n";
}

void test_sparse_index_and_bloom_filter() {
    ScopedCleanup guard;
    {
        // memtable_limit = 6, sparse_interval = 2 -> sparse index stores entries 0, 2, 4
        LSMStore db(6, 2);

        db.put("key_00", "val_00"); // index 0 (in sparse_index)
        db.put("key_01", "val_01"); // index 1 (between sparse entries, requires seekg + scan)
        db.put("key_02", "val_02"); // index 2 (in sparse_index)
        db.put("key_03", "val_03"); // index 3 (between sparse entries)
        db.put("key_04", "val_04"); // index 4 (in sparse_index)
        db.put("key_05", "val_05"); // index 5 (past last sparse entry)
        assert(fs::exists("sst_0.db"));

        // Verify exact lookups at and between sparse index offsets
        assert(db.get("key_00") == "val_00");
        assert(db.get("key_01") == "val_01");
        assert(db.get("key_02") == "val_02");
        assert(db.get("key_03") == "val_03");
        assert(db.get("key_04") == "val_04");
        assert(db.get("key_05") == "val_05");

        const std::size_t skips_before = db.bloom_skips();
        for (int i = 0; i < 10; ++i) {
            assert(!db.get("nonexistent_key_" + std::to_string(i)).has_value());
        }
        assert(db.bloom_skips() > skips_before);
    }
    std::cout << "[PASS] 7. Sparse Index & Bloom Filter Verification\n";
}

int main() {
    test_basic_crud_and_overwrites();
    test_memtable_flush_and_sstable_precedence();
    test_tombstone_deletion_masking();
    test_multi_source_range_scan();
    test_wal_crash_and_restart_recovery();
    test_major_compaction();
    test_sparse_index_and_bloom_filter();

    std::cout << "\nAll 7 tests passed.\n";
    return 0;
}
