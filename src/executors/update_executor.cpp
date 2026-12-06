#include "executors/update_executor.h"

#include "common/exceptions.h"

namespace huadb {

UpdateExecutor::UpdateExecutor(ExecutorContext &context, std::shared_ptr<const UpdateOperator> plan,
                               std::shared_ptr<Executor> child)
    : Executor(context, {std::move(child)}), plan_(std::move(plan)) {}

void UpdateExecutor::Init() {
  children_[0]->Init();
  table_ = context_.GetCatalog().GetTable(plan_->GetTableOid());
  // UPDATE 实现为“删除旧版本 + 插入新版本”，因此先申请表级 IX 锁。
  if (!context_.GetLockManager().LockTable(context_.GetXid(), LockType::IX, plan_->GetTableOid())) {
    throw DbException("Cannot acquire table lock for update");
  }
}

std::shared_ptr<Record> UpdateExecutor::Next() {
  if (finished_) {
    return nullptr;
  }
  uint32_t count = 0;
  while (auto record = children_[0]->Next()) {
    std::vector<Value> values;
    for (const auto &expr : plan_->update_exprs_) {
      values.push_back(expr->Evaluate(record));
    }
    auto new_record = std::make_shared<Record>(std::move(values));
    // 通过 context_ 获取正确的锁，加锁失败时抛出异常
    // LAB 3 BEGIN
    // 先锁旧版本，防止其他事务同时修改同一行。
    if (!context_.GetLockManager().LockRow(context_.GetXid(), LockType::X, plan_->GetTableOid(),
                                           record->GetRid())) {
      throw DbException("Cannot acquire row lock for update");
    }
    auto rid = table_->UpdateRecord(record->GetRid(), context_.GetXid(), context_.GetCid(), new_record, true);
    // 新版本同样持有 X 锁，便于同一事务后续重复修改或 SELECT FOR UPDATE。
    if (!context_.GetLockManager().LockRow(context_.GetXid(), LockType::X, plan_->GetTableOid(), rid)) {
      throw DbException("Cannot acquire row lock for updated record");
    }
    count++;
  }
  finished_ = true;
  return std::make_shared<Record>(std::vector{Value(count)});
}

}  // namespace huadb
