#include "executors/merge_join_executor.h"

namespace huadb {

MergeJoinExecutor::MergeJoinExecutor(ExecutorContext &context, std::shared_ptr<const MergeJoinOperator> plan,
                                     std::shared_ptr<Executor> left, std::shared_ptr<Executor> right)
    : Executor(context, {std::move(left), std::move(right)}), plan_(std::move(plan)) {}

void MergeJoinExecutor::Init() {
  children_[0]->Init();
  children_[1]->Init();
  results_.clear();
  position_ = 0;
  initialized_ = false;
}

std::shared_ptr<Record> MergeJoinExecutor::Next() {
  // LAB 4 BEGIN
  if (!initialized_) {
    // 子节点由 Planner 插入了 OrderBy，此处直接消费两条有序输入流。
    std::vector<std::shared_ptr<Record>> left_records;
    std::vector<std::shared_ptr<Record>> right_records;
    while (auto record = children_[0]->Next()) {
      left_records.push_back(std::move(record));
    }
    while (auto record = children_[1]->Next()) {
      right_records.push_back(std::move(record));
    }

    size_t left = 0;
    size_t right = 0;
    while (left < left_records.size() && right < right_records.size()) {
      const Value left_key = plan_->left_key_->Evaluate(left_records[left]);
      const Value right_key = plan_->right_key_->Evaluate(right_records[right]);
      if (left_key.Less(right_key)) {
        left++;
        continue;
      }
      if (right_key.Less(left_key)) {
        right++;
        continue;
      }

      // 两侧键相等，必须收集各自完整的相等键区间，生成笛卡尔积。
      size_t left_end = left + 1;
      while (left_end < left_records.size() &&
             plan_->left_key_->Evaluate(left_records[left_end]).Equal(left_key)) {
        left_end++;
      }
      size_t right_end = right + 1;
      while (right_end < right_records.size() &&
             plan_->right_key_->Evaluate(right_records[right_end]).Equal(right_key)) {
        right_end++;
      }

      for (size_t i = left; i < left_end; i++) {
        for (size_t j = right; j < right_end; j++) {
          // 重复键跨多个页面时仍按全部组合输出，不能只连接区间首项。
          Record joined = *left_records[i];
          joined.Append(*right_records[j]);
          results_.push_back(std::make_shared<Record>(std::move(joined)));
        }
      }
      left = left_end;
      right = right_end;
    }
    initialized_ = true;
  }

  if (position_ >= results_.size()) {
    return nullptr;
  }
  return results_[position_++];
}

}  // namespace huadb
