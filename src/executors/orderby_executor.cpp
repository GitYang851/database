#include "executors/orderby_executor.h"

#include <algorithm>

namespace huadb {

OrderByExecutor::OrderByExecutor(ExecutorContext &context, std::shared_ptr<const OrderByOperator> plan,
                                 std::shared_ptr<Executor> child)
    : Executor(context, {std::move(child)}), plan_(std::move(plan)) {}

void OrderByExecutor::Init() {
  children_[0]->Init();
  records_.clear();
  position_ = 0;
  initialized_ = false;
}

std::shared_ptr<Record> OrderByExecutor::Next() {
  // 可以使用 STL 的 sort 函数
  // 通过 OperatorExpression 的 Evaluate 函数获取 Value 的值
  // 通过 Value 的 Less, Equal, Greater 函数比较 Value 的值
  // LAB 4 BEGIN
  if (!initialized_) {
    // ORDER BY 是阻塞算子：必须收齐输入后才能确定全局顺序。
    while (auto record = children_[0]->Next()) {
      records_.push_back(std::move(record));
    }
    // 使用 stable_sort：所有排序键相等时保持插入顺序，符合测例对稳定性的要求。
    std::stable_sort(records_.begin(), records_.end(), [this](const auto &left, const auto &right) {
      for (const auto &[type, expr] : plan_->order_bys_) {
        const Value left_value = expr->Evaluate(left);
        const Value right_value = expr->Evaluate(right);
        if (left_value.Equal(right_value)) {
          // 多列排序时，前一列相等才继续比较下一列。
          continue;
        }
        if (type == OrderByType::DESC) {
          return left_value.Greater(right_value);
        }
        return left_value.Less(right_value);
      }
      return false;
    });
    initialized_ = true;
  }

  if (position_ >= records_.size()) {
    return nullptr;
  }
  return records_[position_++];
}

}  // namespace huadb
