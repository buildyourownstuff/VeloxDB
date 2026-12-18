#pragma once

#include "veloxdb/config/config.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace veloxdb {

class StorageEngine {
public:
  using Clock = std::chrono::system_clock;
  using TimePoint = Clock::time_point;

  enum class SetCondition { Always, NX, XX };
  enum class WriteCode { Ok, NotSet, NoMemory, KeyTooLarge, ValueTooLarge, InvalidInteger, Overflow };

  struct WriteResult {
    WriteCode code{WriteCode::Ok};
    int64_t integer{0};
    // Keys removed by the eviction policy to make room, in eviction order. Set even when the
    // write itself then fails, because those keys are already gone.
    std::vector<std::string> evicted;
  };

  enum class TtlState { Missing, NoExpiry, HasExpiry };
  struct TtlResult {
    TtlState state{TtlState::Missing};
    int64_t milliseconds{0};
  };

  struct SnapshotEntry {
    std::string key;
    std::string value;
    std::optional<int64_t> expire_at_unix_ms;
  };

  explicit StorageEngine(StorageConfig config, ProtocolConfig limits = {});

  WriteResult set(std::string key, std::string value, std::optional<std::chrono::milliseconds> ttl,
                  SetCondition condition = SetCondition::Always);
  // Sets every pair or none: sizes and memory are checked for all keys before any key changes.
  // A key given twice takes its last value. Clears existing TTLs like SET.
  WriteResult mset(const std::vector<std::pair<std::string_view, std::string_view>>& pairs);
  std::optional<std::string> get(std::string_view key);
  size_t del(const std::vector<std::string_view>& keys);
  size_t del(std::string_view key);
  size_t exists(const std::vector<std::string_view>& keys);
  std::vector<std::optional<std::string>> mget(const std::vector<std::string_view>& keys);
  WriteResult incr_by(std::string_view key, int64_t delta);
  WriteResult append(std::string_view key, std::string_view suffix);
  size_t strlen(std::string_view key);

  bool expire(std::string_view key, std::chrono::milliseconds ttl);
  bool expire_at(std::string_view key, TimePoint expire_at);
  TtlResult ttl(std::string_view key);
  bool persist(std::string_view key);

  size_t dbsize();
  void flushdb();
  size_t active_expire(size_t sample_per_shard);

  [[nodiscard]] size_t shard_count() const;
  [[nodiscard]] size_t shard_for_key(std::string_view key) const;
  [[nodiscard]] size_t used_memory_estimate() const;
  [[nodiscard]] size_t expired_keys() const;
  [[nodiscard]] size_t evicted_keys() const;
  [[nodiscard]] EvictionPolicy eviction_policy() const;
  [[nodiscard]] size_t max_memory_bytes() const;
  [[nodiscard]] size_t expires_count();
  [[nodiscard]] std::vector<SnapshotEntry> snapshot();

private:
  struct Entry {
    std::string value;
    std::optional<TimePoint> expiry;
    uint64_t version{0};
    // Unix milliseconds of the last read or write. Atomic so reads can refresh it while holding
    // only the shard's shared lock.
    std::atomic<int64_t> last_access_ms{0};

    Entry() = default;
    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;
    Entry(Entry&& other) noexcept;
    Entry& operator=(Entry&& other) noexcept;
  };

  // Transparent hashing lets lookups take a std::string_view without allocating a key copy.
  struct KeyHash {
    using is_transparent = void;
    size_t operator()(std::string_view key) const noexcept {
      return std::hash<std::string_view>{}(key);
    }
  };
  using Map = std::unordered_map<std::string, Entry, KeyHash, std::equal_to<>>;

  struct Shard {
    mutable std::shared_mutex mu;
    Map map;
    size_t memory_bytes{0};
    size_t expire_cursor{0};
  };

  Shard& shard(std::string_view key);
  const Shard& shard(std::string_view key) const;

  [[nodiscard]] bool expired(const Entry& entry, TimePoint now) const;
  bool erase_if_expired_locked(Shard& shard, std::string_view key, TimePoint now);
  void erase_entry_locked(Shard& shard, Map::iterator it);
  [[nodiscard]] size_t entry_memory(std::string_view key, std::string_view value) const;

  // What a write lets eviction touch: shards it already holds exclusively (used without
  // locking; every other shard is only try-locked, so eviction never waits on a lock) and the
  // keys it is writing, which are never evicted.
  struct EvictionScope {
    std::span<Shard* const> held;
    std::span<const std::string_view> protected_keys;
  };
  bool reserve_memory(size_t bytes, const EvictionScope& scope, std::vector<std::string>& evicted);
  bool try_reserve_memory(size_t bytes);
  bool evict_one(const EvictionScope& scope, TimePoint now, std::vector<std::string>& evicted);
  Map::iterator pick_victim_locked(Shard& shard, const EvictionScope& scope, TimePoint now);
  void release_memory(size_t bytes);
  [[nodiscard]] bool key_valid(std::string_view key) const;
  [[nodiscard]] bool value_valid(std::string_view value) const;

  StorageConfig config_;
  ProtocolConfig limits_;
  std::vector<std::unique_ptr<Shard>> shards_;
  std::atomic<size_t> used_memory_{0};
  std::atomic<size_t> expired_keys_{0};
  std::atomic<size_t> evicted_keys_{0};
};

std::string storage_write_error(StorageEngine::WriteCode code);
int64_t unix_ms(StorageEngine::TimePoint tp);
StorageEngine::TimePoint timepoint_from_unix_ms(int64_t milliseconds);

} // namespace veloxdb
