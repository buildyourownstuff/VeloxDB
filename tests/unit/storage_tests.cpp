#include "../test_harness.h"

#include "veloxdb/storage/storage_engine.h"

#include <atomic>
#include <thread>

namespace {

veloxdb::StorageEngine make_storage(size_t shards = 8, size_t max_memory = 0) {
  veloxdb::StorageConfig storage;
  storage.shards = shards;
  storage.max_memory_bytes = max_memory;
  veloxdb::ProtocolConfig limits;
  limits.max_key_size = 1024;
  limits.max_value_size = 1024 * 1024;
  return veloxdb::StorageEngine(storage, limits);
}

// One shard and many samples make the approximate eviction choose deterministically in tests.
veloxdb::StorageEngine make_evicting_storage(veloxdb::EvictionPolicy policy, size_t max_memory,
                                             size_t shards = 1) {
  veloxdb::StorageConfig storage;
  storage.shards = shards;
  storage.max_memory_bytes = max_memory;
  storage.eviction_policy = policy;
  storage.eviction_samples = 64;
  veloxdb::ProtocolConfig limits;
  limits.max_key_size = 1024;
  limits.max_value_size = 1024 * 1024;
  return veloxdb::StorageEngine(storage, limits);
}

// Distinct millisecond access times for LRU ordering.
void tick() { std::this_thread::sleep_for(std::chrono::milliseconds(3)); }

// Each one-byte key with a one-byte value accounts for 98 bytes.
constexpr size_t kThreeSmallKeys = 3 * 98;

} // namespace

void register_storage_tests(TestSuite& suite) {
  using Code = veloxdb::StorageEngine::WriteCode;
  using Policy = veloxdb::EvictionPolicy;

  suite.add("eviction noeviction fails the write", [] {
    auto storage = make_evicting_storage(Policy::NoEviction, kThreeSmallKeys);
    for (const char* key : {"a", "b", "c"}) {
      require(storage.set(key, "1", std::nullopt).code == Code::Ok, "fill");
    }
    const auto result = storage.set("d", "1", std::nullopt);
    require(result.code == Code::NoMemory, "write over limit fails");
    require(result.evicted.empty(), "nothing evicted");
    require_eq(storage.dbsize(), size_t{3}, "keys kept");
  });

  suite.add("eviction allkeys-lru evicts the least recently used key", [] {
    auto storage = make_evicting_storage(Policy::AllKeysLru, kThreeSmallKeys);
    for (const char* key : {"a", "b", "c"}) {
      require(storage.set(key, "1", std::nullopt).code == Code::Ok, "fill");
      tick();
    }
    require(storage.get("a").has_value(), "touch a");
    tick();
    const auto result = storage.set("d", "1", std::nullopt);
    require(result.code == Code::Ok, "write succeeds by evicting");
    require_eq(result.evicted.size(), size_t{1}, "one key evicted");
    require_eq(result.evicted[0], std::string("b"), "oldest access evicted");
    require(!storage.get("b").has_value(), "b gone");
    require(storage.get("a").has_value() && storage.get("d").has_value(), "a and d kept");
    require_eq(storage.evicted_keys(), size_t{1}, "evicted counter");
    require(storage.used_memory_estimate() <= kThreeSmallKeys, "within limit");
  });

  suite.add("eviction never evicts the key being written", [] {
    auto storage = make_evicting_storage(Policy::AllKeysLru, 200);
    require(storage.set("k", "1", std::nullopt).code == Code::Ok, "seed");
    const auto result = storage.set("k", std::string(150, 'x'), std::nullopt);
    require(result.code == Code::NoMemory, "cannot grow past limit by evicting itself");
    require_eq(*storage.get("k"), std::string("1"), "old value kept");
  });

  suite.add("eviction volatile-lru only evicts keys with a TTL", [] {
    auto storage = make_evicting_storage(Policy::VolatileLru, kThreeSmallKeys);
    require(storage.set("p", "1", std::nullopt).code == Code::Ok, "persistent");
    tick();
    require(storage.set("t", "1", std::chrono::minutes(5)).code == Code::Ok, "with ttl");
    require(storage.set("q", "1", std::nullopt).code == Code::Ok, "persistent 2");
    const auto first = storage.set("d", "1", std::nullopt);
    require(first.code == Code::Ok, "evicts the TTL key");
    require_eq(first.evicted, std::vector<std::string>{"t"}, "TTL key evicted");
    require(storage.set("e", "1", std::nullopt).code == Code::NoMemory,
            "no TTL keys left, so the write fails");
    require(storage.get("p").has_value(), "persistent key kept");
  });

  suite.add("eviction volatile-ttl evicts the soonest expiry", [] {
    // late + soon + mid = 101 + 101 + 100 bytes.
    auto storage = make_evicting_storage(Policy::VolatileTtl, 302);
    require(storage.set("late", "1", std::chrono::minutes(10)).code == Code::Ok, "late");
    require(storage.set("soon", "1", std::chrono::minutes(1)).code == Code::Ok, "soon");
    require(storage.set("mid", "1", std::chrono::minutes(5)).code == Code::Ok, "mid");
    const auto result = storage.set("d", "1", std::nullopt);
    require(result.code == Code::Ok, "write succeeds");
    require_eq(result.evicted, std::vector<std::string>{"soon"}, "soonest expiry evicted");
  });

  suite.add("eviction volatile-ttl is exact on small shards with default sampling", [] {
    for (int round = 0; round < 20; ++round) {
      veloxdb::StorageConfig config;
      config.shards = 1;
      config.max_memory_bytes = 2048;
      config.eviction_policy = Policy::VolatileTtl; // default eviction_samples (5)
      veloxdb::StorageEngine storage(config);
      for (int i = 0; i < 8; ++i) {
        (void)storage.set("keep:" + std::to_string(i), "v", std::nullopt);
      }
      (void)storage.set("ttl:soon", "v", std::chrono::seconds(100));
      (void)storage.set("ttl:late", "v", std::chrono::seconds(1000));
      std::vector<std::string> evicted;
      for (int i = 0; evicted.empty() && i < 40; ++i) {
        evicted = storage.set("keep:x" + std::to_string(i), "v", std::nullopt).evicted;
      }
      require_eq(evicted, std::vector<std::string>{"ttl:soon"}, "soonest expiry evicted first");
    }
  });

  suite.add("eviction allkeys-random frees enough for a large value", [] {
    auto storage = make_evicting_storage(Policy::AllKeysRandom, 10 * 98, 4);
    for (int i = 0; i < 10; ++i) {
      require(storage.set(std::to_string(i), "1", std::nullopt).code == Code::Ok, "fill");
    }
    const auto result = storage.set("big", std::string(400, 'x'), std::nullopt);
    require(result.code == Code::Ok, "large write succeeds");
    require(result.evicted.size() >= 5, "several keys evicted");
    require(storage.used_memory_estimate() <= 10 * 98, "within limit");
    require_eq(storage.dbsize(), 10 - result.evicted.size() + 1, "dbsize matches evictions");
  });

  suite.add("eviction MSET keeps its own keys", [] {
    auto storage = make_evicting_storage(Policy::AllKeysLru, kThreeSmallKeys);
    for (const char* key : {"a", "b", "c"}) {
      require(storage.set(key, "1", std::nullopt).code == Code::Ok, "fill");
      tick();
    }
    const std::vector<std::pair<std::string_view, std::string_view>> pairs{{"c", "2"}, {"x", "1"}};
    const auto result = storage.mset(pairs);
    require(result.code == Code::Ok, "MSET evicts to fit");
    require_eq(result.evicted, std::vector<std::string>{"a"}, "LRU non-MSET key evicted");
    require_eq(*storage.get("c"), std::string("2"), "c updated");
    require(storage.get("x").has_value(), "x written");
  });

  suite.add("eviction under concurrent writers stays within limit", [] {
    constexpr size_t kLimit = 64 * 98;
    auto storage = make_evicting_storage(Policy::AllKeysLru, kLimit, 8);
    std::vector<std::thread> threads;
    std::atomic<size_t> failures{0};
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&storage, &failures, t] {
        for (int i = 0; i < 2000; ++i) {
          const std::string key = std::to_string(t) + "-" + std::to_string(i % 500);
          if (storage.set(key, "v", std::nullopt).code != Code::Ok) {
            failures.fetch_add(1);
          }
          (void)storage.get(std::to_string((t + 1) % 4) + "-" + std::to_string(i % 500));
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    require(storage.used_memory_estimate() <= kLimit, "within limit");
    require(storage.evicted_keys() > 0, "evictions happened");
    require(failures.load() < 8000, "most writes succeed");
  });

  suite.add("storage SET GET overwrite DEL", [] {
    auto storage = make_storage();
    require(storage.set("name", "dev", std::nullopt).code == veloxdb::StorageEngine::WriteCode::Ok,
            "set failed");
    require_eq(*storage.get("name"), std::string("dev"), "get failed");
    require(storage.set("name", "prod", std::nullopt).code == veloxdb::StorageEngine::WriteCode::Ok,
            "overwrite failed");
    require_eq(*storage.get("name"), std::string("prod"), "overwrite value");
    require_eq(storage.del("name"), size_t{1}, "delete count");
    require(!storage.get("name").has_value(), "deleted key should be missing");
  });

  suite.add("storage EXISTS and MGET", [] {
    auto storage = make_storage();
    (void)storage.set("a", "1", std::nullopt);
    (void)storage.set("b", "2", std::nullopt);
    std::vector<std::string_view> keys{"a", "missing", "b"};
    require_eq(storage.exists(keys), size_t{2}, "exists count");
    auto values = storage.mget(keys);
    require_eq(*values[0], std::string("1"), "mget a");
    require(!values[1].has_value(), "mget missing");
    require_eq(*values[2], std::string("2"), "mget b");
  });

  suite.add("storage INCR DECR and invalid integer", [] {
    auto storage = make_storage();
    require_eq(storage.incr_by("counter", 1).integer, int64_t{1}, "incr missing");
    require_eq(storage.incr_by("counter", -1).integer, int64_t{0}, "decr");
    (void)storage.set("bad", "abc", std::nullopt);
    require(storage.incr_by("bad", 1).code == veloxdb::StorageEngine::WriteCode::InvalidInteger,
            "invalid integer");
  });

  suite.add("storage TTL expiration and PERSIST", [] {
    auto storage = make_storage();
    (void)storage.set("ttl", "value", std::chrono::milliseconds(100));
    auto ttl = storage.ttl("ttl");
    require(ttl.state == veloxdb::StorageEngine::TtlState::HasExpiry, "ttl state");
    require(storage.persist("ttl"), "persist should remove expiry");
    require(storage.ttl("ttl").state == veloxdb::StorageEngine::TtlState::NoExpiry, "persisted ttl");
    require(storage.expire("ttl", std::chrono::milliseconds(10)), "expire should set");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    require(!storage.get("ttl").has_value(), "expired key should be gone");
  });

  suite.add("storage concurrent reads and writes", [] {
    auto storage = make_storage(16);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&storage, t] {
        for (int i = 0; i < 1000; ++i) {
          const std::string key = "k" + std::to_string((t * 1000) + i);
          (void)storage.set(key, std::to_string(i), std::nullopt);
          (void)storage.get(key);
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    require_eq(storage.dbsize(), size_t{4000}, "concurrent dbsize");
  });

  suite.add("storage GET of expired key releases memory", [] {
    auto storage = make_storage(8, 1024 * 1024);
    (void)storage.set("short", "value", std::chrono::milliseconds(5));
    require(storage.used_memory_estimate() > 0, "memory accounted");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    require(!storage.get("short").has_value(), "expired key should be missing");
    require_eq(storage.used_memory_estimate(), size_t{0}, "expired key memory released");
    require_eq(storage.expired_keys(), size_t{1}, "expired counter");
  });

  suite.add("storage concurrent GETs on one hot key", [] {
    auto storage = make_storage(1);
    (void)storage.set("hot", "0", std::nullopt);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&storage] {
        for (int i = 0; i < 2000; ++i) {
          require(storage.get("hot").has_value(), "hot key readable");
        }
      });
    }
    threads.emplace_back([&storage] {
      for (int i = 0; i < 2000; ++i) {
        (void)storage.set("hot", std::to_string(i), std::nullopt);
      }
    });
    for (auto& thread : threads) {
      thread.join();
    }
    require_eq(*storage.get("hot"), std::string("1999"), "last write wins");
  });

  suite.add("storage MSET applies all keys or none", [] {
    // "keep" uses 103 bytes; three more one-byte keys (98 each) would need 397.
    auto storage = make_storage(8, 350);
    require(storage.set("keep", "old", std::nullopt).code == Code::Ok, "seed key");
    const std::vector<std::pair<std::string_view, std::string_view>> too_many{
        {"keep", "new"}, {"a", "1"}, {"b", "2"}, {"c", "3"}};
    require(storage.mset(too_many).code == Code::NoMemory, "MSET over limit must fail");
    require_eq(*storage.get("keep"), std::string("old"), "existing key unchanged");
    require(!storage.get("a").has_value(), "a not written");
    require(!storage.get("b").has_value(), "b not written");
    require_eq(storage.dbsize(), size_t{1}, "no partial keys");

    const std::vector<std::pair<std::string_view, std::string_view>> fits{
        {"keep", "new"}, {"a", "1"}, {"a", "2"}};
    require(storage.mset(fits).code == Code::Ok, "MSET within limit");
    require_eq(*storage.get("keep"), std::string("new"), "overwrite applied");
    require_eq(*storage.get("a"), std::string("2"), "last duplicate wins");
    require_eq(storage.dbsize(), size_t{2}, "two keys");
  });

  suite.add("storage concurrent overlapping MSETs do not deadlock", [] {
    auto storage = make_storage(8);
    std::vector<std::string> keys;
    for (int i = 0; i < 16; ++i) {
      keys.push_back("m" + std::to_string(i));
    }
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&storage, &keys, t] {
        for (int round = 0; round < 500; ++round) {
          std::vector<std::pair<std::string_view, std::string_view>> pairs;
          for (size_t i = 0; i < keys.size(); ++i) {
            // Each thread walks the keys in a different order.
            const size_t index = (t % 2 == 0) ? i : keys.size() - 1 - i;
            pairs.emplace_back(keys[index], keys[(index + static_cast<size_t>(t)) % keys.size()]);
          }
          (void)storage.mset(pairs);
          (void)storage.set(keys[static_cast<size_t>(round) % keys.size()], "single", std::nullopt);
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    require_eq(storage.dbsize(), size_t{16}, "all MSET keys present");
  });

  suite.add("storage MSET rejects oversized value before writing", [] {
    auto storage = make_storage();
    const std::string big(1024 * 1024 + 1, 'x');
    const std::vector<std::pair<std::string_view, std::string_view>> pairs{{"a", "1"}, {"b", big}};
    require(storage.mset(pairs).code == veloxdb::StorageEngine::WriteCode::ValueTooLarge,
            "oversized value");
    require(!storage.get("a").has_value(), "first key not written");
  });

  suite.add("storage MSET clears TTL and keeps accounting", [] {
    auto storage = make_storage(8, 1024 * 1024);
    (void)storage.set("ttl", "v", std::chrono::milliseconds(60000));
    const size_t before = storage.used_memory_estimate();
    const std::vector<std::pair<std::string_view, std::string_view>> pairs{{"ttl", "w"}};
    require(storage.mset(pairs).code == veloxdb::StorageEngine::WriteCode::Ok, "MSET");
    require(storage.ttl("ttl").state == veloxdb::StorageEngine::TtlState::NoExpiry, "TTL cleared");
    require_eq(storage.used_memory_estimate(), before, "same-size overwrite keeps memory");
    (void)storage.del("ttl");
    require_eq(storage.used_memory_estimate(), size_t{0}, "memory released");
  });

  suite.add("storage shard routing is stable", [] {
    auto storage = make_storage(32);
    const size_t shard = storage.shard_for_key("stable-key");
    require(shard < storage.shard_count(), "shard range");
    require_eq(shard, storage.shard_for_key("stable-key"), "stable shard");
  });
}
