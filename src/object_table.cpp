#include "kvstore/object_table.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace kvstore {

ObjectTable::ObjectTable(size_t shard_count) {
    size_t count = 1;
    while (count < shard_count) {
        count <<= 1;
    }
    shards_.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        shards_.push_back(std::make_unique<Shard>());
    }
}

void ObjectTable::AddToShard(Shard& shard,
                             const std::shared_ptr<ObjectMeta>& meta) {
    shard.objects[meta->key] = meta;
    shard.lru.push_back(meta);
    meta->lru_position = std::prev(shard.lru.end());
    object_count_.fetch_add(1, std::memory_order_relaxed);
    logical_bytes_.fetch_add(meta->size, std::memory_order_relaxed);
}

bool ObjectTable::EraseColdLocked(Shard& shard, std::string_view key) {
    const auto it = shard.cold.find(key);
    if (it == shard.cold.end()) {
        return false;
    }
    shard.cold.erase(it);
    cold_count_.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

void ObjectTable::RemoveFromShard(Shard& shard,
                                  const std::shared_ptr<ObjectMeta>& meta) {
    shard.lru.erase(meta->lru_position);
    shard.objects.erase(meta->key);
    object_count_.fetch_sub(1, std::memory_order_relaxed);
    logical_bytes_.fetch_sub(meta->size, std::memory_order_relaxed);
}

ObjectLookup ObjectTable::LookupInternal(Shard& shard, std::string_view key,
                                         int64_t now_ns, int64_t lease_ttl_ns,
                                         bool touch) const {
    auto it = shard.objects.find(key);
    if (it == shard.objects.end()) {
        return ObjectLookup{};
    }
    const std::shared_ptr<ObjectMeta>& meta = it->second;
    if (touch) {
        shard.lru.splice(shard.lru.end(), shard.lru, meta->lru_position);
        meta->lru_position = std::prev(shard.lru.end());
        meta->last_access_ns.store(now_ns, std::memory_order_relaxed);
        meta->lease.Grant(lease_ttl_ns);
    }
    ObjectLookup lookup;
    lookup.meta = meta;
    lookup.replicas = meta->replicas;
    return lookup;
}

ObjectLookup ObjectTable::Lookup(std::string_view key, int64_t now_ns,
                                 int64_t lease_ttl_ns) {
    Shard& shard = *shards_[ShardFor(key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    return LookupInternal(shard, key, now_ns, lease_ttl_ns, true);
}

std::shared_ptr<ObjectMeta> ObjectTable::Peek(std::string_view key) const {
    Shard& shard = *shards_[ShardFor(key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    return LookupInternal(shard, key, 0, 0, false).meta;
}

bool ObjectTable::SetHardPin(std::string_view key, bool pinned) {
    Shard& shard = *shards_[ShardFor(key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    auto it = shard.objects.find(key);
    if (it == shard.objects.end()) {
        return false;
    }
    it->second->hard_pinned.store(pinned, std::memory_order_relaxed);
    return true;
}

std::shared_ptr<ObjectMeta> ObjectTable::Insert(
    std::shared_ptr<ObjectMeta> meta) {
    Shard& shard = *shards_[ShardFor(meta->key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    std::shared_ptr<ObjectMeta> displaced;
    auto [it, inserted] = shard.objects.try_emplace(meta->key, meta);
    if (!inserted) {
        displaced = it->second;
        shard.lru.erase(displaced->lru_position);
        object_count_.fetch_sub(1, std::memory_order_relaxed);
        logical_bytes_.fetch_sub(displaced->size, std::memory_order_relaxed);
    }
    AddToShard(shard, meta);
    // The new value is on its way to disk; until then the key has no disk
    // copy that matches what it holds.
    EraseColdLocked(shard, meta->key);
    return displaced;
}

bool ObjectTable::Erase(std::string_view key) {
    Shard& shard = *shards_[ShardFor(key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    const auto it = shard.objects.find(key);
    if (it != shard.objects.end() && it->second->hard_pinned) {
        return false;
    }
    bool removed = EraseColdLocked(shard, key);
    if (it != shard.objects.end()) {
        it->second->removed = true;
        RemoveFromShard(shard, it->second);
        removed = true;
    }
    return removed;
}

EraseResult ObjectTable::EraseByPrefix(std::string_view prefix) {
    EraseResult result;
    for (auto& shard_ptr : shards_) {
        Shard& shard = *shard_ptr;
        std::lock_guard<SpinLock> lock(shard.mutex);
        for (auto it = shard.objects.begin(); it != shard.objects.end();) {
            if (!it->first.starts_with(prefix) || it->second->hard_pinned) {
                ++it;
                continue;
            }
            auto current = it++;
            current->second->removed = true;
            result.memory.push_back(current->second);
            EraseColdLocked(shard, current->first);
            RemoveFromShard(shard, current->second);
        }
        for (auto it = shard.cold.begin(); it != shard.cold.end();) {
            if (it->first.starts_with(prefix)) {
                it = shard.cold.erase(it);
                result.cold += 1;
                cold_count_.fetch_sub(1, std::memory_order_relaxed);
            } else {
                ++it;
            }
        }
    }
    return result;
}

std::vector<ObjectInfo> ObjectTable::List(std::string_view prefix,
                                          size_t limit) const {
    std::vector<ObjectInfo> infos;
    const auto full = [&infos, limit] { return infos.size() >= limit; };
    for (auto& shard_ptr : shards_) {
        Shard& shard = *shard_ptr;
        std::lock_guard<SpinLock> lock(shard.mutex);
        for (const auto& [key, meta] : shard.objects) {
            if (!key.starts_with(prefix)) {
                continue;
            }
            ObjectInfo info;
            info.key = key;
            info.size = meta->size;
            info.replica_count = meta->replicas.size();
            info.created_ns = meta->created_ns;
            info.last_access_ns =
                meta->last_access_ns.load(std::memory_order_relaxed);
            info.lease_deadline_ns = meta->lease.deadline_ns();
            info.hard_pinned = meta->hard_pinned;
            info.on_disk = shard.cold.contains(key);
            infos.push_back(std::move(info));
            if (full()) {
                break;
            }
        }
        if (full()) {
            break;
        }
        // A key that is in memory is listed once, from its object.
        for (const auto& [key, entry] : shard.cold) {
            if (!key.starts_with(prefix) || shard.objects.contains(key)) {
                continue;
            }
            ObjectInfo info;
            info.key = key;
            info.size = entry.size;
            info.created_ns = entry.stored_ns;
            info.last_access_ns = entry.stored_ns;
            info.in_memory = false;
            info.on_disk = true;
            infos.push_back(std::move(info));
            if (full()) {
                break;
            }
        }
        if (full()) {
            break;
        }
    }
    std::sort(
        infos.begin(), infos.end(),
        [](const ObjectInfo& a, const ObjectInfo& b) { return a.key < b.key; });
    return infos;
}

EraseResult ObjectTable::EraseAll() {
    return EraseByPrefix("");
}

std::optional<DiskEntry> ObjectTable::FindCold(std::string_view key) {
    Shard& shard = *shards_[ShardFor(key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    const auto it = shard.cold.find(key);
    if (it == shard.cold.end()) {
        return std::nullopt;
    }
    if (it->second.bucket->evicted.load(std::memory_order_acquire)) {
        EraseColdLocked(shard, key);
        return std::nullopt;
    }
    return it->second;
}

bool ObjectTable::PublishCold(const std::shared_ptr<ObjectMeta>& meta,
                              DiskEntry entry) {
    Shard& shard = *shards_[ShardFor(meta->key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    const auto it = shard.objects.find(meta->key);
    const bool current = it != shard.objects.end() && it->second == meta;
    // An object evicted from memory while its record was being written still
    // gets its disk copy. One that was removed or overwritten meanwhile must
    // not come back.
    if (!current && (it != shard.objects.end() || meta->removed)) {
        return false;
    }
    const auto [slot, inserted] =
        shard.cold.try_emplace(meta->key, std::move(entry));
    if (!inserted) {
        slot->second = std::move(entry);
    }
    if (inserted) {
        cold_count_.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

void ObjectTable::RestoreCold(std::string key, DiskEntry entry) {
    Shard& shard = *shards_[ShardFor(key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    if (shard.cold.insert_or_assign(std::move(key), std::move(entry)).second) {
        cold_count_.fetch_add(1, std::memory_order_relaxed);
    }
}

std::vector<DiskEntry> ObjectTable::ColdEntries(std::string_view prefix) const {
    std::vector<DiskEntry> entries;
    for (auto& shard_ptr : shards_) {
        Shard& shard = *shard_ptr;
        std::lock_guard<SpinLock> lock(shard.mutex);
        for (const auto& [key, entry] : shard.cold) {
            const auto object = shard.objects.find(key);
            if (!key.starts_with(prefix) ||
                entry.bucket->evicted.load(std::memory_order_acquire) ||
                (object != shard.objects.end() &&
                 object->second->hard_pinned)) {
                continue;
            }
            entries.push_back(entry);
        }
    }
    return entries;
}

bool ObjectTable::Promote(const std::shared_ptr<ObjectMeta>& meta,
                          const DiskEntry& entry) {
    Shard& shard = *shards_[ShardFor(meta->key)];
    std::lock_guard<SpinLock> lock(shard.mutex);
    const auto cold = shard.cold.find(meta->key);
    if (shard.objects.contains(meta->key) || cold == shard.cold.end() ||
        !(cold->second == entry)) {
        return false;
    }
    AddToShard(shard, meta);
    return true;
}

size_t ObjectTable::SweepCold() {
    size_t swept = 0;
    for (auto& shard_ptr : shards_) {
        Shard& shard = *shard_ptr;
        std::lock_guard<SpinLock> lock(shard.mutex);
        for (auto it = shard.cold.begin(); it != shard.cold.end();) {
            if (it->second.bucket->evicted.load(std::memory_order_acquire)) {
                it = shard.cold.erase(it);
                cold_count_.fetch_sub(1, std::memory_order_relaxed);
                ++swept;
            } else {
                ++it;
            }
        }
    }
    return swept;
}

ObjectStats ObjectTable::stats() const {
    return ObjectStats{object_count_.load(std::memory_order_relaxed),
                       logical_bytes_.load(std::memory_order_relaxed),
                       cold_count_.load(std::memory_order_relaxed)};
}

}  // namespace kvstore
