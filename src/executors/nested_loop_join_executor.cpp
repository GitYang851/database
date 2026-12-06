#include "executors/nested_loop_join_executor.h"

namespace huadb {

NestedLoopJoinExecutor::NestedLoopJoinExecutor(ExecutorContext &context,
                                               std::shared_ptr<const NestedLoopJoinOperator> plan,
                                               std::shared_ptr<Executor> left, std::shared_ptr<Executor> right)
    : Executor(context, {std::move(left), std::move(right)}), plan_(std::move(plan)) {}

void NestedLoopJoinExecutor::Init() {
  children_[0]->Init();
  children_[1]->Init();
  left_records_.clear();
  right_records_.clear();
  left_position_ = 0;
  right_position_ = 0;
  initialized_ = false;
}

std::shared_ptr<Record> NestedLoopJoinExecutor::Next() {
  // 从 NestedLoopJoinOperator 中获取连接条件
  // 使用 OperatorExpression 的 EvaluateJoin 函数判断是否满足 join 条件
  // 使用 Record 的 Append 函数进行记录的连接
  // LAB 4 BEGIN
  if (!initialized_) {
    // 物化两侧输入后，Next 只推进二维笛卡尔积游标，支持跨多次调用恢复位置。
    while (auto record = children_[0]->Next()) {
      left_records_.push_back(std::move(record));
    }
    while (auto record = children_[1]->Next()) {
      right_records_.push_back(std::move(record));
    }
    initialized_ = true;
  }

  while (left_position_ < left_records_.size()) {
    while (right_position_ < right_records_.size()) {
      auto right = right_records_[right_position_++];
      auto left = left_records_[left_position_];
      if (plan_->join_condition_ != nullptr && !plan_->join_condition_->EvaluateJoin(left, right).GetValue<bool>()) {
        continue;
      }
      // 左记录和右记录按列顺序拼接成连接后的宽记录。
      Record joined = *left;
      joined.Append(*right);
      return std::make_shared<Record>(std::move(joined));
    }
    // 当前左行已匹配完所有右行，回到下一左行时右表必须从头开始。
    right_position_ = 0;
    left_position_++;
  }
  return nullptr;
}

}  // namespace huadb
