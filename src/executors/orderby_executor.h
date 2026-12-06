#pragma once

#include <vector>

#include "executors/executor.h"
#include "operators/orderby_operator.h"

namespace huadb {

class OrderByExecutor : public Executor {
 public:
  OrderByExecutor(ExecutorContext &context, std::shared_ptr<const OrderByOperator> plan,
                  std::shared_ptr<Executor> child);
  void Init() override;
  std::shared_ptr<Record> Next() override;

 private:
  std::shared_ptr<const OrderByOperator> plan_;
  // 首次 Next 时消费全部子记录并排序，后续调用按 position_ 顺序返回。
  std::vector<std::shared_ptr<Record>> records_;
  size_t position_ = 0;
  bool initialized_ = false;
};

}  // namespace huadb
