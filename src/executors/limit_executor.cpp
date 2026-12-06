#include "executors/limit_executor.h"

namespace huadb {

LimitExecutor::LimitExecutor(ExecutorContext &context, std::shared_ptr<const LimitOperator> plan,
                             std::shared_ptr<Executor> child)
    : Executor(context, {std::move(child)}), plan_(std::move(plan)) {}

void LimitExecutor::Init() {
  children_[0]->Init();
  offset_ = plan_->limit_offset_.value_or(0);
  limit_count_ = plan_->limit_count_;
  returned_ = 0;
}

std::shared_ptr<Record> LimitExecutor::Next() {
  // 通过 plan_ 获取 limit 语句中的 offset 和 limit 值
  // LAB 4 BEGIN
  // Offset 语义是丢弃前 N 行；即使之后达到 LIMIT，也只需首次 Init 时重置状态。
  while (offset_ > 0) {
    if (children_[0]->Next() == nullptr) {
      return nullptr;
    }
    offset_--;
  }
  if (limit_count_.has_value() && returned_ >= limit_count_.value()) {
    // LIMIT 0 也会在这里直接结束，不再拉取子算子。
    return nullptr;
  }

  auto record = children_[0]->Next();
  if (record != nullptr) {
    returned_++;
  }
  return record;
}

}  // namespace huadb
