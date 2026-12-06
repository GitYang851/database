#include "storage/lru_buffer_strategy.h"

#include <algorithm>
#include <stdexcept>

namespace huadb {

void LRUBufferStrategy::Access(size_t frame_no) {
  // 缓存页面访问
  // LAB 1 BEGIN
  // 重复访问时先将旧位置移除，再追加到队尾，等价于把该帧提升为最近使用。
  auto entry = std::find(lru_list_.begin(), lru_list_.end(), frame_no);
  if (entry != lru_list_.end()) {
    lru_list_.erase(entry);
  }
  lru_list_.push_back(frame_no);
};

size_t LRUBufferStrategy::Evict() {
  // 缓存页面淘汰，返回淘汰的页面在 buffer pool 中的下标
  // LAB 1 BEGIN
  if (lru_list_.empty()) {
    throw std::runtime_error("Cannot evict from an empty LRU list");
  }
  // 队首帧在当前缓存中已经最久没有被访问。
  const size_t victim = lru_list_.front();
  lru_list_.erase(lru_list_.begin());
  return victim;
}

}  // namespace huadb
