#pragma once

#include <vector>

#include "executors/executor.h"
#include "operators/nested_loop_join_operator.h"

namespace huadb {

class NestedLoopJoinExecutor : public Executor {
 public:
  NestedLoopJoinExecutor(ExecutorContext &context, std::shared_ptr<const NestedLoopJoinOperator> plan,
                         std::shared_ptr<Executor> left, std::shared_ptr<Executor> right);
  void Init() override;
  std::shared_ptr<Record> Next() override;

 private:
  std::shared_ptr<const NestedLoopJoinOperator> plan_;
  // 基础版本在内存中物化左右输入，right_position_ 表示当前左行的右表扫描位置。
  std::vector<std::shared_ptr<Record>> left_records_;
  std::vector<std::shared_ptr<Record>> right_records_;
  size_t left_position_ = 0;
  size_t right_position_ = 0;
  bool initialized_ = false;
};

}  // namespace huadb
