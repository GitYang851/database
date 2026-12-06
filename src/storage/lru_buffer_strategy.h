#pragma once

#include <vector>

#include "storage/buffer_strategy.h"

namespace huadb {

class LRUBufferStrategy : public BufferStrategy {
 public:
  void Access(size_t frame_no) override;
  size_t Evict() override;

 private:
  // 前端是最近最少使用的帧，后端是最近访问的帧。
  std::vector<size_t> lru_list_;
};

}  // namespace huadb
