// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Bounded least-recently-used cache. Evicts one oldest entry at a time
// instead of wiping the whole map when a budget is crossed.

#include <cstddef>
#include <list>
#include <unordered_map>
#include <utility>

template <typename K, typename V>
class LruCache {
public:
    explicit LruCache(std::size_t max_entries = 0, std::size_t max_bytes = 0)
        : max_entries_(max_entries), max_bytes_(max_bytes) {}

    V *get(const K &key) {
        auto it = index_.find(key);
        if (it == index_.end())
            return nullptr;
        items_.splice(items_.begin(), items_, it->second);
        return &it->second->value;
    }

    const V *get(const K &key) const { return const_cast<LruCache *>(this)->get(key); }

    void put(K key, V value, std::size_t bytes = 1) {
        auto it = index_.find(key);
        if (it != index_.end()) {
            bytes_ -= it->second->bytes;
            items_.erase(it->second);
            index_.erase(it);
        }
        items_.push_front(Node{std::move(key), std::move(value), bytes});
        index_[items_.front().key] = items_.begin();
        bytes_ += bytes;
        evict();
    }

    void erase(const K &key) {
        auto it = index_.find(key);
        if (it == index_.end())
            return;
        bytes_ -= it->second->bytes;
        items_.erase(it->second);
        index_.erase(it);
    }

    void clear() {
        items_.clear();
        index_.clear();
        bytes_ = 0;
    }

    bool contains(const K &key) const { return index_.count(key) != 0; }
    std::size_t size() const { return items_.size(); }
    std::size_t bytes() const { return bytes_; }
    bool empty() const { return items_.empty(); }

private:
    struct Node {
        K key;
        V value;
        std::size_t bytes = 0;
    };
    void evict() {
        while (!items_.empty() && ((max_entries_ && items_.size() > max_entries_) ||
                                   (max_bytes_ && bytes_ > max_bytes_ && items_.size() > 1))) {
            bytes_ -= items_.back().bytes;
            index_.erase(items_.back().key);
            items_.pop_back();
        }
    }

    std::size_t max_entries_ = 0;
    std::size_t max_bytes_ = 0;
    std::size_t bytes_ = 0;
    std::list<Node> items_;
    std::unordered_map<K, typename std::list<Node>::iterator> index_;
};
