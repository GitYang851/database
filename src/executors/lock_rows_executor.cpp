#include "executors/lock_rows_executor.h"

#include "common/exceptions.h"

namespace huadb {

LockRowsExecutor::LockRowsExecutor(ExecutorContext &context, std::shared_ptr<const LockRowsOperator> plan,
                                   std::shared_ptr<Executor> child)
    : Executor(context, {std::move(child)}), plan_(std::move(plan)) {}

void LockRowsExecutor::Init() { children_[0]->Init(); }

std::shared_ptr<Record> LockRowsExecutor::Next() {
  auto record = children_[0]->Next();
  if (record == nullptr) {
    return nullptr;
  }
  // 根据 plan_ 的 lock type 获取正确的锁，加锁失败时抛出异常
  // LAB 3 BEGIN
  LockType table_lock = LockType::IS;
  LockType row_lock = LockType::S;
  if (plan_->GetLockType() == SelectLockType::UPDATE) {
    // FOR UPDATE 可能继续修改行，因此需要 IX + 行 X；
    // FOR SHARE 只需要 IS + 行 S。
    table_lock = LockType::IX;
    row_lock = LockType::X;
  }
  if (!context_.GetLockManager().LockTable(context_.GetXid(), table_lock, plan_->GetOid())) {
    throw DbException("Cannot acquire table lock for locking select");
  }
  if (!context_.GetLockManager().LockRow(context_.GetXid(), row_lock, plan_->GetOid(), record->GetRid())) {
    throw DbException("Cannot acquire row lock for locking select");
  }
  return record;
}

}  // namespace huadb
