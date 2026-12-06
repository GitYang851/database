#pragma once

#include "executors/executor.h"
#include "operators/limit_operator.h"

namespace huadb {

class LimitExecutor : public Executor {
 public:
  LimitExecutor(ExecutorContext &context, std::shared_ptr<const LimitOperator> plan, std::shared_ptr<Executor> child);
  void Init() override;
  std::shared_ptr<Record> Next() override;

 private:
  std::shared_ptr<const LimitOperator> plan_;
  // 火山模型会多次调用 Next，因此 offset 和已返回行数必须跨调用保存。
  uint32_t offset_ = 0;
  std::optional<uint32_t> limit_count_;
  uint32_t returned_ = 0;
};

}  // namespace huadb
