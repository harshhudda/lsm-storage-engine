#pragma once

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

class LSMStore {
    struct BloomFilter {
        static constexpr std::size_t SIZE = 8192; // 1 KB per SSTable (~16 bits/key at 500 keys -> <0.5% FPR)
        std::bitset<SIZE> bits;

        std::size_t hash1(const std::string& key) const {
            return std::hash<std::string>{}(key) % SIZE;
        }

        std::size_t hash2(const std::string& key) const {
            return std::hash<std::string>{}(key + "#salt1") % SIZE;
        }

        std::size_t hash3(const std::string& key) const {
            return std::hash<std::string>{}("salt2#" + key) % SIZE;
        }

        void add(const std::string& key) {
            bits.set(hash1(key));
            bits.set(hash2(key));
            bits.set(hash3(key));
        }

        bool possibly_contains(const std::string& key) const {
            return bits.test(hash1(key)) && bits.test(hash2(key)) && bits.test(hash3(key));
        }
    };

    struct SSTableMeta {
        std::string filename;
        std::vector<std::pair<std::string, std::streamoff>> sparse_index;
        BloomFilter bloom;
    };

    const std::size_t SPARSE_INTERVAL;
    std::vector<SSTableMeta> sstables;

    std::map<std::string, std::string> memtable;
    const std::string TOMBSTONE = "__TOMBSTONE__";
    const std::size_t MEMTABLE_LIMIT;
    std::ofstream wal_file;
    mutable std::size_t bloom_skips_ = 0;

    static bool read_record(std::ifstream& file, std::string& key, std::string& val) {
        std::string line;
        if (!std::getline(file, line)) return false;

        std::stringstream ss(line);
        std::size_t curkey_len = 0;
        std::size_t curval_len = 0;
        if (!(ss >> curkey_len >> curval_len)) return false;

        key.assign(curkey_len, '\0');
        file.read(key.data(), static_cast<std::streamsize>(curkey_len));
        if (file.gcount() != static_cast<std::streamsize>(curkey_len)) return false;

        val.assign(curval_len, '\0');
        file.read(val.data(), static_cast<std::streamsize>(curval_len));
        if (file.gcount() != static_cast<std::streamsize>(curval_len)) return false;

        return true;
    }

    SSTableMeta build_sstable_meta(const std::string& fname) const {
        std::vector<std::pair<std::string, std::streamoff>> index;
        BloomFilter bloom;
        std::ifstream file(fname, std::ios::binary);
        std::string line;
        std::size_t count = 0;

        while (true) {
            std::streamoff offset = file.tellg();
            if (!std::getline(file, line)) break;

            std::stringstream ss(line);
            std::size_t klen = 0;
            std::size_t vlen = 0;
            if (!(ss >> klen >> vlen)) break;

            std::string key(klen, '\0');
            file.read(key.data(), static_cast<std::streamsize>(klen));
            if (file.gcount() != static_cast<std::streamsize>(klen)) break;

            file.ignore(static_cast<std::streamsize>(vlen));
            if (file.gcount() != static_cast<std::streamsize>(vlen)) break;

            bloom.add(key);
            if (count % SPARSE_INTERVAL == 0) {
                index.push_back({key, offset});
            }
            ++count;
        }

        return {fname, std::move(index), bloom};
    }

    void flush() {
        std::string fname = "sst_" + std::to_string(sstables.size()) + ".db";

        std::ofstream out(fname, std::ios::binary);

        for (const auto& [key, val] : memtable) {
            out << key.size() << " " << val.size() << "\n";
            out.write(key.data(), static_cast<std::streamsize>(key.size()));
            out.write(val.data(), static_cast<std::streamsize>(val.size()));
        }

        out.flush();
        out.close();

        sstables.push_back(build_sstable_meta(fname));
        wal_file.close();
        wal_file.open("wal.log", std::ios::trunc | std::ios::binary);
        memtable.clear();
    }

    void recover() {
        std::filesystem::remove("sst_compact.tmp");

        for (int id = 0; ; ++id) {
            std::string fname = "sst_" + std::to_string(id) + ".db";
            if (!std::filesystem::exists(fname)) break;
            sstables.push_back(build_sstable_meta(fname));
        }

        std::ifstream file("wal.log", std::ios::binary);
        if (!file) return;

        std::string curkey;
        std::string curval;
        while (read_record(file, curkey, curval)) {
            memtable[curkey] = curval;
        }
    }

    void append_wal(const std::string& key, const std::string& val) {
        wal_file << key.size() << " " << val.size() << "\n";
        wal_file.write(key.data(), static_cast<std::streamsize>(key.size()));
        wal_file.write(val.data(), static_cast<std::streamsize>(val.size()));
        wal_file.flush();
    }

public:
    LSMStore(std::size_t memtable_limit = 4, std::size_t sparse_interval = 2)
        : SPARSE_INTERVAL(sparse_interval == 0 ? 1 : sparse_interval),
          MEMTABLE_LIMIT(memtable_limit == 0 ? 1 : memtable_limit) {
        recover();
        wal_file.open("wal.log", std::ios::app | std::ios::binary);
    }

    ~LSMStore() {
        if (wal_file.is_open()) {
            wal_file.close();
        }
    }

    LSMStore(const LSMStore&) = delete;
    LSMStore& operator=(const LSMStore&) = delete;

    std::size_t bloom_skips() const {
        return bloom_skips_;
    }

    void put(const std::string& key, const std::string& val) {
        append_wal(key, val);
        if (wal_file)
            memtable[key] = val;
        if (memtable.size() >= MEMTABLE_LIMIT) flush();
    }

    void remove(const std::string& key) {
        append_wal(key, TOMBSTONE);
        if (wal_file)
            memtable[key] = TOMBSTONE;
        if (memtable.size() >= MEMTABLE_LIMIT) flush();
    }

    std::optional<std::string> get(const std::string& key) const {
        auto it = memtable.find(key);

        if (it != memtable.end()) {
            if (it->second == TOMBSTONE) return std::nullopt;
            return it->second;
        }

        for (std::size_t i = sstables.size(); i-- > 0;) {
            if (!sstables[i].bloom.possibly_contains(key)) {
                ++bloom_skips_;
                continue;
            }

            std::ifstream file(sstables[i].filename, std::ios::binary);
            const auto& idx = sstables[i].sparse_index;
            std::streamoff start_offset = 0;

            auto it_idx = std::upper_bound(
                idx.begin(), idx.end(), key,
                [](const std::string& k, const std::pair<std::string, std::streamoff>& entry) {
                    return k < entry.first;
                }
            );

            if (it_idx != idx.begin()) {
                --it_idx;
                start_offset = it_idx->second;
            }

            file.seekg(start_offset);

            std::string curkey;
            std::string curval;
            while (read_record(file, curkey, curval)) {
                if (curkey == key) {
                    if (curval == TOMBSTONE) return std::nullopt;
                    return curval;
                }

                if (curkey > key) break;
            }
        }

        return std::nullopt;
    }

    std::vector<std::pair<std::string, std::string>> scan(const std::string& start_key, const std::string& end_key) const {
        std::vector<std::pair<std::string, std::string>> result;
        std::map<std::string, std::string> merged;

        for (std::size_t i = 0; i < sstables.size(); ++i) {
            std::ifstream file(sstables[i].filename, std::ios::binary);
            std::string curkey;
            std::string curval;

            while (read_record(file, curkey, curval)) {
                if (curkey >= start_key && curkey <= end_key) {
                    merged[curkey] = curval;
                }

                if (curkey > end_key) break;
            }
        }

        auto it = memtable.lower_bound(start_key);

        while (it != memtable.end() && it->first <= end_key) {
            merged[it->first] = it->second;
            ++it;
        }

        for (const auto& [key, val] : merged) {
            if (val != TOMBSTONE) result.push_back({key, val});
        }

        return result;
    }

    void compact() {
        if (sstables.size() <= 1) return;

        std::map<std::string, std::string> merged;

        for (std::size_t i = 0; i < sstables.size(); ++i) {
            std::ifstream file(sstables[i].filename, std::ios::binary);
            std::string curkey;
            std::string curval;

            while (read_record(file, curkey, curval)) {
                merged[curkey] = curval;
            }
        }

        std::ofstream out("sst_compact.tmp", std::ios::binary);

        for (const auto& [key, val] : merged) {
            if (val == TOMBSTONE) continue;

            out << key.size() << ' ' << val.size() << '\n';
            out.write(key.data(), static_cast<std::streamsize>(key.size()));
            out.write(val.data(), static_cast<std::streamsize>(val.size()));
        }

        out.flush();
        out.close();

        if (!out) return;

        for (const auto& [fname, index, bloom] : sstables) {
            std::filesystem::remove(fname);
        }
        sstables.clear();

        if (std::filesystem::file_size("sst_compact.tmp") > 0) {
            std::filesystem::rename("sst_compact.tmp", "sst_0.db");
            sstables.push_back(build_sstable_meta("sst_0.db"));
        } else {
            std::filesystem::remove("sst_compact.tmp");
        }
    }
};
