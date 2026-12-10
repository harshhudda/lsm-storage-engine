#include "lsm_store.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main() {
    for (int i = 0; i < 5; ++i) {
        std::filesystem::remove("sst_" + std::to_string(i) + ".db");
    }
    std::filesystem::remove("wal.log");
    std::filesystem::remove("sst_compact.tmp");

    LSMStore db;

    // Batch 1 (4 writes -> flushes sst_0.db)
    db.put("user:1", "Harsh");
    db.put("user:2", "Aman");
    db.put("user:3", "Rohan");
    db.put("user:4", "Neha");

    // Batch 2 (4 writes -> flushes sst_1.db)
    db.put("user:2", "Aman Verma");
    db.remove("user:3");
    db.put("user:1", "Harsh Hudda");
    db.put("user:5", "Priya");

    // Active write in RAM + WAL
    db.put("user:6", "Kabir");

    std::cout << "--- Point Lookups (Bloom Filter + Sparse Index) ---\n";
    std::cout << "get(user:99) [missing]:   " << db.get("user:99").value_or("NOT_FOUND") << "\n";
    std::cout << "get(user:4)  [sst_0]:     " << db.get("user:4").value_or("NOT_FOUND") << "\n";
    std::cout << "get(user:5)  [sst_1]:     " << db.get("user:5").value_or("NOT_FOUND") << "\n";
    std::cout << "get(user:2)  [overwrite]: " << db.get("user:2").value_or("NOT_FOUND") << "\n";
    std::cout << "get(user:3)  [tombstone]: " << db.get("user:3").value_or("NOT_FOUND") << "\n";
    std::cout << "get(user:6)  [memtable]:  " << db.get("user:6").value_or("NOT_FOUND") << "\n";
    std::cout << "Bloom filter skips:       " << db.bloom_skips() << "\n";

    db.compact();

    std::cout << "\n--- After compact() ---\n";
    std::cout << "get(user:99) [missing]:   " << db.get("user:99").value_or("NOT_FOUND") << "\n";
    std::cout << "Bloom filter skips:       " << db.bloom_skips() << "\n";

    std::cout << "\nscan(user:1, user:6):\n";
    for (const auto& [k, v] : db.scan("user:1", "user:6")) {
        std::cout << "  " << k << " -> " << v << "\n";
    }

    return 0;
}
