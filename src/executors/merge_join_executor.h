#pragma once

#include <vector>

#include "executors/executor.h"
#include "operators/merge_join_operator.h"

namespace huadb {

class MergeJoinExecutor : public Executor {
 public:
  MergeJoinExecutor(ExecutorContext &context, std::shared_ptr<const MergeJoinOperator> plan,
                    std::shared_ptr<Executor> left, std::shared_ptr<Executor> right);
  void Init() override;
  std::shared_ptr<Record> Next() override;

 private:
  std::shared_ptr<const MergeJoinOperator> plan_;
  // 两侧子节点已按连接键有序；首次执行生成全部匹配结果并缓存。
  std::vector<std::shared_ptr<Record>> results_;
  size_t position_ = 0;
  bool initialized_ = false;
};

}  // namespace huadb
