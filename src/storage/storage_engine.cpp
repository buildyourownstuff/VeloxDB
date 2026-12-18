#include "veloxdb/storage/storage_engine.h"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace veloxdb {
namespace {

constexpr size_t kEntryOverhead = 96;
// Full passes over the shards that find nothing to evict before a write gives up with OOM.
constexpr size_t kMaxEvictionMisses = 3;
// Entries scanned when random bucket probes find no eligible key (sparse table, or few keys
// with a TTL under a volatile-* policy). Keeps the worst case bounded.
constexpr size_t kMaxEvictionFallbackScan = 1024;
// Shards this small are scanned in full, so eviction picks exactly the best candidate instead of
// risking repeated samples of the same few keys.
constexpr size_t kExactEvictionScanKeys = 128;

uint64_t next_random() {
  thread_local uint64_t state = [] {
    std::random_device device;
    return (static_cast<uint64_t>(device()) << 32U) ^ device() ^ 0x9E3779B97F4A7C15ULL;
  }();
  // xorshift64*
  state ^= state >> 12U;
  state ^= state << 25U;
  state ^= state >> 27U;
  return state * 2685821657736338717ULL;
}

bool volatile_policy(EvictionPolicy policy) {
  return policy == EvictionPolicy::VolatileLru || policy == EvictionPolicy::VolatileRandom ||
         policy == EvictionPolicy::VolatileTtl;
}

std::optional<int64_t> parse_integer_value(std::string_view value) {
  if (value.empty()) {
    return std::nullopt;
  }
  int64_t parsed = 0;
  const auto* first = value.data();
  const auto* last = value.data() + value.size();
  const auto result = std::from_chars(first, last, parsed, 10);
  if (result.ec != std::errc() || result.ptr != last) {
    return std::nullopt;
  }
  return parsed;
}

void touch(std::atomic<int64_t>& last_access_ms, StorageEngine::TimePoint now) {
  last_access_ms.store(unix_ms(now), std::memory_order_relaxed);
}

} // namespace

StorageEngine::Entry::Entry(Entry&& other) noexcept
    : value(std::move(other.value)), expiry(other.expiry), version(other.version),
      last_access_ms(other.last_access_ms.load(std::memory_order_relaxed)) {}

StorageEngine::Entry& StorageEngine::Entry::operator=(Entry&& other) noexcept {
  value = std::move(other.value);
  expiry = other.expiry;
  version = other.version;
  last_access_ms.store(other.last_access_ms.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
  return *this;
}

StorageEngine::StorageEngine(StorageConfig config, ProtocolConfig limits)
    : config_(config), limits_(limits) {
  if (config_.shards == 0) {
    config_.shards = 1;
  }
  shards_.reserve(config_.shards);
  for (size_t i = 0; i < config_.shards; ++i) {
    shards_.push_back(std::make_unique<Shard>());
  }
}

StorageEngine::WriteResult StorageEngine::set(std::string key, std::string value,
                                              std::optional<std::chrono::milliseconds> ttl,
                                              SetCondition condition) {
  if (!key_valid(key)) {
    return {WriteCode::KeyTooLarge, 0, {}};
  }
  if (!value_valid(value)) {
    return {WriteCode::ValueTooLarge, 0, {}};
  }

  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  erase_if_expired_locked(selected, key, now);

  auto it = selected.map.find(key);
  const bool exists = it != selected.map.end();
  if ((condition == SetCondition::NX && exists) || (condition == SetCondition::XX && !exists)) {
    return {WriteCode::NotSet, 0, {}};
  }

  const size_t old_memory = exists ? entry_memory(it->first, it->second.value) : 0;
  const size_t new_memory = entry_memory(key, value);
  std::vector<std::string> evicted;
  Shard* const held[] = {&selected};
  const std::string_view protected_keys[] = {key};
  if (new_memory > old_memory &&
      !reserve_memory(new_memory - old_memory, {held, protected_keys}, evicted)) {
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  try {
    Entry entry;
    entry.value = std::move(value);
    entry.expiry = ttl.has_value() ? std::optional<TimePoint>(now + *ttl) : std::nullopt;
    touch(entry.last_access_ms, now);
    entry.version = exists ? it->second.version + 1 : 1;

    if (exists) {
      it->second = std::move(entry);
      selected.memory_bytes = selected.memory_bytes - old_memory + new_memory;
    } else {
      selected.map.emplace(std::move(key), std::move(entry));
      selected.memory_bytes += new_memory;
    }
  } catch (...) {
    if (new_memory > old_memory) {
      release_memory(new_memory - old_memory);
    }
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  if (old_memory > new_memory) {
    release_memory(old_memory - new_memory);
  }
  return {WriteCode::Ok, 0, std::move(evicted)};
}

StorageEngine::WriteResult
StorageEngine::mset(const std::vector<std::pair<std::string_view, std::string_view>>& pairs) {
  for (const auto& [key, value] : pairs) {
    if (!key_valid(key)) {
      return {WriteCode::KeyTooLarge, 0, {}};
    }
    if (!value_valid(value)) {
      return {WriteCode::ValueTooLarge, 0, {}};
    }
  }

  struct Write {
    size_t shard_id;
    std::string_view key;
    std::string_view value;
    size_t order;
    Entry* existing;
    size_t old_memory;
  };
  std::vector<Write> writes;
  writes.reserve(pairs.size());
  for (size_t i = 0; i < pairs.size(); ++i) {
    const auto& [key, value] = pairs[i];
    writes.push_back({shard_for_key(key), key, value, i, nullptr, 0});
  }
  // Group by shard for ordered locking. A repeated key keeps only its last value, as in Redis.
  std::sort(writes.begin(), writes.end(), [](const Write& a, const Write& b) {
    if (a.shard_id != b.shard_id) {
      return a.shard_id < b.shard_id;
    }
    if (a.key != b.key) {
      return a.key < b.key;
    }
    return a.order < b.order;
  });
  size_t kept = 0;
  for (size_t i = 0; i < writes.size(); ++i) {
    if (i + 1 < writes.size() && writes[i + 1].key == writes[i].key) {
      continue;
    }
    writes[kept++] = writes[i];
  }
  writes.resize(kept);

  // Lock every involved shard in index order. Other operations hold at most one shard lock at a
  // time, so a fixed order is enough to avoid deadlock.
  std::vector<std::unique_lock<std::shared_mutex>> locks;
  for (size_t i = 0; i < writes.size(); ++i) {
    if (i == 0 || writes[i].shard_id != writes[i - 1].shard_id) {
      locks.emplace_back(shards_[writes[i].shard_id]->mu);
    }
  }

  // Entry pointers stay valid until the apply loop: eviction never erases these keys, and an
  // unordered_map rehash moves no elements.
  const TimePoint now = Clock::now();
  size_t old_total = 0;
  size_t new_total = 0;
  for (Write& write : writes) {
    Shard& selected = *shards_[write.shard_id];
    erase_if_expired_locked(selected, write.key, now);
    auto it = selected.map.find(write.key);
    if (it != selected.map.end()) {
      write.existing = &it->second;
      write.old_memory = entry_memory(it->first, it->second.value);
    }
    old_total += write.old_memory;
    new_total += entry_memory(write.key, write.value);
  }

  std::vector<std::string> evicted;
  if (new_total > old_total && !try_reserve_memory(new_total - old_total)) {
    std::vector<Shard*> held;
    std::vector<std::string_view> protected_keys;
    held.reserve(locks.size());
    protected_keys.reserve(writes.size());
    for (size_t i = 0; i < writes.size(); ++i) {
      if (i == 0 || writes[i].shard_id != writes[i - 1].shard_id) {
        held.push_back(shards_[writes[i].shard_id].get());
      }
      protected_keys.push_back(writes[i].key);
    }
    if (!reserve_memory(new_total - old_total, {held, protected_keys}, evicted)) {
      return {WriteCode::NoMemory, 0, std::move(evicted)};
    }
  }

  // Memory is reserved; from here only an allocation failure can stop part-way. If it does, the
  // keys already written stay written and the accounting is corrected to match them.
  int64_t applied_delta = 0;
  try {
    for (const Write& write : writes) {
      Shard& selected = *shards_[write.shard_id];
      const size_t new_memory = entry_memory(write.key, write.value);
      Entry entry;
      entry.value = std::string(write.value);
      touch(entry.last_access_ms, now);
      if (write.existing == nullptr) {
        entry.version = 1;
        selected.map.emplace(std::string(write.key), std::move(entry));
      } else {
        entry.version = write.existing->version + 1;
        *write.existing = std::move(entry);
      }
      selected.memory_bytes = selected.memory_bytes - write.old_memory + new_memory;
      applied_delta += static_cast<int64_t>(new_memory) - static_cast<int64_t>(write.old_memory);
    }
  } catch (...) {
    const int64_t reserved =
        new_total > old_total ? static_cast<int64_t>(new_total - old_total) : 0;
    if (applied_delta < reserved) {
      release_memory(static_cast<size_t>(reserved - applied_delta));
    } else if (applied_delta > reserved && config_.max_memory_bytes != 0) {
      used_memory_.fetch_add(static_cast<size_t>(applied_delta - reserved),
                             std::memory_order_relaxed);
    }
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  if (old_total > new_total) {
    release_memory(old_total - new_total);
  }
  return {WriteCode::Ok, 0, std::move(evicted)};
}

std::optional<std::string> StorageEngine::get(std::string_view key) {
  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  {
    std::shared_lock lock(selected.mu);
    auto it = selected.map.find(key);
    if (it == selected.map.end()) {
      return std::nullopt;
    }
    if (!expired(it->second, now)) {
      touch(it->second.last_access_ms, now);
      return it->second.value;
    }
  }
  // Expired: retake the lock exclusively to erase it. The re-check inside keeps a value written
  // in between, which is fine: this read is ordered before that write.
  std::unique_lock lock(selected.mu);
  erase_if_expired_locked(selected, key, now);
  return std::nullopt;
}

size_t StorageEngine::del(const std::vector<std::string_view>& keys) {
  size_t deleted = 0;
  for (std::string_view key : keys) {
    deleted += del(key);
  }
  return deleted;
}

size_t StorageEngine::del(std::string_view key) {
  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  auto it = selected.map.find(key);
  if (it == selected.map.end()) {
    return 0;
  }
  if (expired(it->second, now)) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  erase_entry_locked(selected, it);
  return 1;
}

size_t StorageEngine::exists(const std::vector<std::string_view>& keys) {
  size_t count = 0;
  for (std::string_view key : keys) {
    if (get(key).has_value()) {
      ++count;
    }
  }
  return count;
}

std::vector<std::optional<std::string>>
StorageEngine::mget(const std::vector<std::string_view>& keys) {
  std::vector<std::optional<std::string>> values;
  values.reserve(keys.size());
  for (std::string_view key : keys) {
    values.push_back(get(key));
  }
  return values;
}

StorageEngine::WriteResult StorageEngine::incr_by(std::string_view key, int64_t delta) {
  if (!key_valid(key)) {
    return {WriteCode::KeyTooLarge, 0, {}};
  }

  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  auto it = selected.map.find(key);
  if (it != selected.map.end() && expired(it->second, now)) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    it = selected.map.end();
  }

  int64_t current = 0;
  if (it != selected.map.end()) {
    const auto parsed = parse_integer_value(it->second.value);
    if (!parsed.has_value()) {
      return {WriteCode::InvalidInteger, 0, {}};
    }
    current = *parsed;
  }

  if ((delta > 0 && current > std::numeric_limits<int64_t>::max() - delta) ||
      (delta < 0 && current < std::numeric_limits<int64_t>::min() - delta)) {
    return {WriteCode::Overflow, 0, {}};
  }

  const int64_t next = current + delta;
  std::string next_value = std::to_string(next);
  if (!value_valid(next_value)) {
    return {WriteCode::ValueTooLarge, 0, {}};
  }

  const size_t old_memory = it == selected.map.end() ? 0 : entry_memory(it->first, it->second.value);
  const size_t new_memory = entry_memory(key, next_value);
  std::vector<std::string> evicted;
  Shard* const held[] = {&selected};
  const std::string_view protected_keys[] = {key};
  if (new_memory > old_memory &&
      !reserve_memory(new_memory - old_memory, {held, protected_keys}, evicted)) {
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  try {
    if (it == selected.map.end()) {
      Entry entry;
      entry.value = std::move(next_value);
      touch(entry.last_access_ms, now);
      entry.version = 1;
      selected.map.emplace(std::string(key), std::move(entry));
      selected.memory_bytes += new_memory;
    } else {
      it->second.value = std::move(next_value);
      it->second.expiry.reset();
      touch(it->second.last_access_ms, now);
      ++it->second.version;
      selected.memory_bytes = selected.memory_bytes - old_memory + new_memory;
    }
  } catch (...) {
    if (new_memory > old_memory) {
      release_memory(new_memory - old_memory);
    }
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  if (old_memory > new_memory) {
    release_memory(old_memory - new_memory);
  }
  return {WriteCode::Ok, next, std::move(evicted)};
}

StorageEngine::WriteResult StorageEngine::append(std::string_view key, std::string_view suffix) {
  if (!key_valid(key)) {
    return {WriteCode::KeyTooLarge, 0, {}};
  }

  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  auto it = selected.map.find(key);
  if (it != selected.map.end() && expired(it->second, now)) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    it = selected.map.end();
  }

  std::string next_value = it == selected.map.end() ? std::string() : it->second.value;
  next_value.append(suffix);
  if (!value_valid(next_value)) {
    return {WriteCode::ValueTooLarge, 0, {}};
  }
  const int64_t next_length = static_cast<int64_t>(next_value.size());

  const size_t old_memory = it == selected.map.end() ? 0 : entry_memory(it->first, it->second.value);
  const size_t new_memory = entry_memory(key, next_value);
  std::vector<std::string> evicted;
  Shard* const held[] = {&selected};
  const std::string_view protected_keys[] = {key};
  if (new_memory > old_memory &&
      !reserve_memory(new_memory - old_memory, {held, protected_keys}, evicted)) {
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  try {
    if (it == selected.map.end()) {
      Entry entry;
      entry.value = std::move(next_value);
      touch(entry.last_access_ms, now);
      entry.version = 1;
      selected.map.emplace(std::string(key), std::move(entry));
      selected.memory_bytes += new_memory;
    } else {
      it->second.value = std::move(next_value);
      it->second.expiry.reset();
      touch(it->second.last_access_ms, now);
      ++it->second.version;
      selected.memory_bytes = selected.memory_bytes - old_memory + new_memory;
    }
  } catch (...) {
    if (new_memory > old_memory) {
      release_memory(new_memory - old_memory);
    }
    return {WriteCode::NoMemory, 0, std::move(evicted)};
  }

  if (old_memory > new_memory) {
    release_memory(old_memory - new_memory);
  }
  return {WriteCode::Ok, next_length, std::move(evicted)};
}

size_t StorageEngine::strlen(std::string_view key) {
  const auto value = get(key);
  return value.has_value() ? value->size() : 0;
}

bool StorageEngine::expire(std::string_view key, std::chrono::milliseconds ttl) {
  if (ttl.count() <= 0) {
    return del(key) == 1;
  }
  return expire_at(key, Clock::now() + ttl);
}

bool StorageEngine::expire_at(std::string_view key, TimePoint expire_at_tp) {
  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  auto it = selected.map.find(key);
  if (it == selected.map.end()) {
    return false;
  }
  if (expired(it->second, now)) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (expire_at_tp <= now) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  it->second.expiry = expire_at_tp;
  ++it->second.version;
  return true;
}

StorageEngine::TtlResult StorageEngine::ttl(std::string_view key) {
  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  auto it = selected.map.find(key);
  if (it == selected.map.end()) {
    return {TtlState::Missing, 0};
  }
  if (expired(it->second, now)) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    return {TtlState::Missing, 0};
  }
  if (!it->second.expiry.has_value()) {
    return {TtlState::NoExpiry, 0};
  }
  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(*it->second.expiry - now).count();
  return {TtlState::HasExpiry, std::max<int64_t>(0, remaining)};
}

bool StorageEngine::persist(std::string_view key) {
  Shard& selected = shard(key);
  const TimePoint now = Clock::now();
  std::unique_lock lock(selected.mu);
  auto it = selected.map.find(key);
  if (it == selected.map.end()) {
    return false;
  }
  if (expired(it->second, now)) {
    erase_entry_locked(selected, it);
    expired_keys_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (!it->second.expiry.has_value()) {
    return false;
  }
  it->second.expiry.reset();
  ++it->second.version;
  return true;
}

size_t StorageEngine::dbsize() {
  size_t total = 0;
  const TimePoint now = Clock::now();
  for (auto& selected : shards_) {
    std::unique_lock lock(selected->mu);
    for (auto it = selected->map.begin(); it != selected->map.end();) {
      if (expired(it->second, now)) {
        const size_t memory = entry_memory(it->first, it->second.value);
        release_memory(memory);
        selected->memory_bytes -= memory;
        it = selected->map.erase(it);
        expired_keys_.fetch_add(1, std::memory_order_relaxed);
      } else {
        ++total;
        ++it;
      }
    }
  }
  return total;
}

void StorageEngine::flushdb() {
  size_t released = 0;
  for (auto& selected : shards_) {
    std::unique_lock lock(selected->mu);
    released += selected->memory_bytes;
    selected->memory_bytes = 0;
    selected->map.clear();
  }
  release_memory(released);
}

size_t StorageEngine::active_expire(size_t sample_per_shard) {
  size_t expired_count = 0;
  const TimePoint now = Clock::now();
  for (auto& selected : shards_) {
    size_t sampled = 0;
    std::unique_lock lock(selected->mu);
    if (selected->map.empty()) {
      selected->expire_cursor = 0;
      continue;
    }
    selected->expire_cursor %= selected->map.size();
    auto it = selected->map.begin();
    std::advance(
        it,
        static_cast<Map::difference_type>(selected->expire_cursor));

    const size_t target = std::min(sample_per_shard, selected->map.size());
    while (!selected->map.empty() && sampled < target) {
      ++sampled;
      if (expired(it->second, now)) {
        const size_t memory = entry_memory(it->first, it->second.value);
        release_memory(memory);
        selected->memory_bytes -= memory;
        it = selected->map.erase(it);
        ++expired_count;
      } else {
        ++it;
      }
      if (it == selected->map.end()) {
        it = selected->map.begin();
      }
    }
    selected->expire_cursor =
        selected->map.empty() ? 0 : (selected->expire_cursor + sampled) % selected->map.size();
  }
  if (expired_count != 0) {
    expired_keys_.fetch_add(expired_count, std::memory_order_relaxed);
  }
  return expired_count;
}

size_t StorageEngine::shard_count() const { return shards_.size(); }

size_t StorageEngine::shard_for_key(std::string_view key) const {
  return std::hash<std::string_view>{}(key) % shards_.size();
}

size_t StorageEngine::used_memory_estimate() const {
  return used_memory_.load(std::memory_order_relaxed);
}

size_t StorageEngine::expired_keys() const {
  return expired_keys_.load(std::memory_order_relaxed);
}

size_t StorageEngine::evicted_keys() const {
  return evicted_keys_.load(std::memory_order_relaxed);
}

EvictionPolicy StorageEngine::eviction_policy() const { return config_.eviction_policy; }

size_t StorageEngine::max_memory_bytes() const { return config_.max_memory_bytes; }

size_t StorageEngine::expires_count() {
  size_t total = 0;
  const TimePoint now = Clock::now();
  for (auto& selected : shards_) {
    std::unique_lock lock(selected->mu);
    for (auto it = selected->map.begin(); it != selected->map.end();) {
      if (expired(it->second, now)) {
        const size_t memory = entry_memory(it->first, it->second.value);
        release_memory(memory);
        selected->memory_bytes -= memory;
        it = selected->map.erase(it);
        expired_keys_.fetch_add(1, std::memory_order_relaxed);
      } else {
        if (it->second.expiry.has_value()) {
          ++total;
        }
        ++it;
      }
    }
  }
  return total;
}

std::vector<StorageEngine::SnapshotEntry> StorageEngine::snapshot() {
  std::vector<SnapshotEntry> entries;
  const TimePoint now = Clock::now();
  for (auto& selected : shards_) {
    std::unique_lock lock(selected->mu);
    for (auto it = selected->map.begin(); it != selected->map.end();) {
      if (expired(it->second, now)) {
        const size_t memory = entry_memory(it->first, it->second.value);
        release_memory(memory);
        selected->memory_bytes -= memory;
        it = selected->map.erase(it);
        expired_keys_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      SnapshotEntry entry;
      entry.key = it->first;
      entry.value = it->second.value;
      if (it->second.expiry.has_value()) {
        entry.expire_at_unix_ms = unix_ms(*it->second.expiry);
      }
      entries.push_back(std::move(entry));
      ++it;
    }
  }
  return entries;
}

StorageEngine::Shard& StorageEngine::shard(std::string_view key) {
  return *shards_[shard_for_key(key)];
}

const StorageEngine::Shard& StorageEngine::shard(std::string_view key) const {
  return *shards_[shard_for_key(key)];
}

bool StorageEngine::expired(const Entry& entry, TimePoint now) const {
  return entry.expiry.has_value() && *entry.expiry <= now;
}

bool StorageEngine::erase_if_expired_locked(Shard& selected, std::string_view key, TimePoint now) {
  auto it = selected.map.find(key);
  if (it == selected.map.end() || !expired(it->second, now)) {
    return false;
  }
  erase_entry_locked(selected, it);
  expired_keys_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void StorageEngine::erase_entry_locked(Shard& selected, Map::iterator it) {
  const size_t memory = entry_memory(it->first, it->second.value);
  release_memory(memory);
  selected.memory_bytes -= memory;
  selected.map.erase(it);
}

size_t StorageEngine::entry_memory(std::string_view key, std::string_view value) const {
  return kEntryOverhead + key.size() + value.size();
}

bool StorageEngine::reserve_memory(size_t bytes, const EvictionScope& scope,
                                   std::vector<std::string>& evicted) {
  if (try_reserve_memory(bytes)) {
    return true;
  }
  if (config_.eviction_policy == EvictionPolicy::NoEviction || bytes > config_.max_memory_bytes) {
    return false;
  }
  const TimePoint now = Clock::now();
  size_t misses = 0;
  while (misses < kMaxEvictionMisses) {
    if (evict_one(scope, now, evicted)) {
      misses = 0;
      if (try_reserve_memory(bytes)) {
        return true;
      }
    } else {
      ++misses;
      std::this_thread::yield();
    }
  }
  return false;
}

bool StorageEngine::evict_one(const EvictionScope& scope, TimePoint now,
                              std::vector<std::string>& evicted) {
  // Approximate eviction, like Redis: start at a random shard, take the first one that can be
  // locked right now and has an eligible key, and evict the best of a few sampled keys there.
  const size_t count = shards_.size();
  const size_t start = static_cast<size_t>(next_random() % count);
  for (size_t step = 0; step < count; ++step) {
    Shard* candidate = shards_[(start + step) % count].get();
    const bool held =
        std::find(scope.held.begin(), scope.held.end(), candidate) != scope.held.end();
    std::unique_lock<std::shared_mutex> lock;
    if (!held) {
      lock = std::unique_lock<std::shared_mutex>(candidate->mu, std::try_to_lock);
      if (!lock.owns_lock()) {
        continue;
      }
    }
    auto victim = pick_victim_locked(*candidate, scope, now);
    if (victim == candidate->map.end()) {
      continue;
    }
    if (expired(victim->second, now)) {
      // Already expired: reclaiming it is expiration, not eviction, and needs no AOF record.
      erase_entry_locked(*candidate, victim);
      expired_keys_.fetch_add(1, std::memory_order_relaxed);
    } else {
      evicted.push_back(victim->first);
      erase_entry_locked(*candidate, victim);
      evicted_keys_.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
  }
  return false;
}

StorageEngine::Map::iterator StorageEngine::pick_victim_locked(Shard& selected,
                                                                const EvictionScope& scope,
                                                                TimePoint now) {
  Map& map = selected.map;
  if (map.empty()) {
    return map.end();
  }
  const EvictionPolicy policy = config_.eviction_policy;
  const bool volatile_only = volatile_policy(policy);
  const bool random_pick =
      policy == EvictionPolicy::AllKeysRandom || policy == EvictionPolicy::VolatileRandom;
  const size_t wanted = std::max<size_t>(1, config_.eviction_samples);

  // Random policies keep sampling: a full scan would always pick the first key in map order.
  const bool exhaustive = !random_pick && map.size() <= kExactEvictionScanKeys;
  std::string_view best_key;
  int64_t best_score = 0;
  bool found = false;
  bool done = false;
  size_t sampled = 0;

  // Lower score is a better victim. An expired key always wins.
  auto consider = [&](const std::string& key, const Entry& entry) {
    if (volatile_only && !entry.expiry.has_value()) {
      return;
    }
    if (std::find(scope.protected_keys.begin(), scope.protected_keys.end(), key) !=
        scope.protected_keys.end()) {
      return;
    }
    ++sampled;
    int64_t score = 0;
    if (expired(entry, now)) {
      score = std::numeric_limits<int64_t>::min();
      done = true;
    } else if (policy == EvictionPolicy::VolatileTtl) {
      score = unix_ms(*entry.expiry);
    } else if (!random_pick) {
      score = entry.last_access_ms.load(std::memory_order_relaxed);
    }
    if (!found || score < best_score) {
      best_key = key;
      best_score = score;
      found = true;
    }
    if (random_pick || (!exhaustive && sampled >= wanted)) {
      done = true;
    }
  };

  if (exhaustive) {
    for (auto it = map.begin(); it != map.end() && !done; ++it) {
      consider(it->first, it->second);
    }
    return found ? map.find(best_key) : map.end();
  }

  // Sample whole buckets at random; with the default load factor most buckets hold a key.
  const size_t buckets = map.bucket_count();
  const size_t max_probes = (wanted * 4) + 16;
  for (size_t probe = 0; probe < max_probes && !done; ++probe) {
    const size_t bucket = static_cast<size_t>(next_random() % buckets);
    for (auto it = map.begin(bucket); it != map.end(bucket) && !done; ++it) {
      consider(it->first, it->second);
    }
  }
  if (!found) {
    size_t scanned = 0;
    for (auto it = map.begin(); it != map.end() && !done && scanned < kMaxEvictionFallbackScan;
         ++it, ++scanned) {
      consider(it->first, it->second);
    }
  }
  return found ? map.find(best_key) : map.end();
}

bool StorageEngine::try_reserve_memory(size_t bytes) {
  if (bytes == 0 || config_.max_memory_bytes == 0) {
    return true;
  }
  size_t current = used_memory_.load(std::memory_order_relaxed);
  for (;;) {
    if (current > config_.max_memory_bytes || bytes > config_.max_memory_bytes - current) {
      return false;
    }
    if (used_memory_.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed)) {
      return true;
    }
  }
}

void StorageEngine::release_memory(size_t bytes) {
  if (bytes == 0) {
    return;
  }
  size_t current = used_memory_.load(std::memory_order_relaxed);
  while (current != 0) {
    const size_t next = bytes > current ? 0 : current - bytes;
    if (used_memory_.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
      return;
    }
  }
}

bool StorageEngine::key_valid(std::string_view key) const {
  return key.size() <= limits_.max_key_size;
}

bool StorageEngine::value_valid(std::string_view value) const {
  return value.size() <= limits_.max_value_size;
}

std::string storage_write_error(StorageEngine::WriteCode code) {
  switch (code) {
  case StorageEngine::WriteCode::Ok:
    return "OK";
  case StorageEngine::WriteCode::NotSet:
    return "condition not met";
  case StorageEngine::WriteCode::NoMemory:
    return "OOM command not allowed when used_memory exceeds maxmemory";
  case StorageEngine::WriteCode::KeyTooLarge:
    return "key exceeds configured maximum size";
  case StorageEngine::WriteCode::ValueTooLarge:
    return "value exceeds configured maximum size";
  case StorageEngine::WriteCode::InvalidInteger:
    return "value is not an integer or out of range";
  case StorageEngine::WriteCode::Overflow:
    return "increment or decrement would overflow";
  }
  return "write failed";
}

int64_t unix_ms(StorageEngine::TimePoint tp) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

StorageEngine::TimePoint timepoint_from_unix_ms(int64_t milliseconds) {
  return StorageEngine::TimePoint(std::chrono::milliseconds(milliseconds));
}

} // namespace veloxdb
