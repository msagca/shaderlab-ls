#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
namespace sls {
// A map that keeps only the entries used last: once it holds more than `capacity`, the least recently used quarter
// goes. For the caches that would otherwise keep something for every file a session ever looked at. Not thread
// safe: the caller holds its own lock.
template <class Value>
class RecentCache {
public:
  explicit RecentCache(size_t capacity)
    : capacity_(capacity) {}
  // The entry for `key`, now the most recently used, or null.
  Value *find(const std::string &key) {
    auto it = entries_.find(key);
    if (it == entries_.end())
      return nullptr;
    it->second.second = ++clock_;
    return &it->second.first;
  }
  Value &put(const std::string &key, Value value) {
    auto &entry = entries_[key];
    entry = {std::move(value), ++clock_};
    if (entries_.size() > capacity_)
      trim();
    // trim() keeps the newest entries, and this one is the newest.
    return entries_.at(key).first;
  }
  void erase(const std::string &key) {
    entries_.erase(key);
  }
  size_t size() const {
    return entries_.size();
  }
private:
  void trim() {
    std::vector<uint64_t> uses;
    uses.reserve(entries_.size());
    for (const auto &[key, entry] : entries_)
      uses.push_back(entry.second);
    size_t drop = entries_.size() - capacity_ * 3 / 4;
    std::nth_element(uses.begin(), uses.begin() + static_cast<std::ptrdiff_t>(drop - 1), uses.end());
    uint64_t oldest = uses[drop - 1];
    std::erase_if(entries_, [&](const auto &entry) { return entry.second.second <= oldest; });
  }
  size_t capacity_;
  uint64_t clock_ = 0;
  std::unordered_map<std::string, std::pair<Value, uint64_t>> entries_;
};
} // namespace sls
