#include "executors/seqscan_executor.h"

#include "common/exceptions.h"

namespace huadb {

SeqScanExecutor::SeqScanExecutor(ExecutorContext &context, std::shared_ptr<const SeqScanOperator> plan)
    : Executor(context, {}), plan_(std::move(plan)) {}

void SeqScanExecutor::Init() {
  auto table = context_.GetCatalog().GetTable(plan_->GetTableOid());
  scan_ = std::make_unique<TableScan>(context_.GetBufferPool(), table, Rid{table->GetFirstPageId(), 0});
}

std::shared_ptr<Record> SeqScanExecutor::Next() {
  // 根据隔离级别，获取活跃事务的 xid（通过 context_ 获取需要的信息）
  // 通过 context_ 获取正确的锁，加锁失败时抛出异常
  // LAB 3 BEGIN
  const xid_t xid = context_.GetXid();
  const LockType table_lock = context_.IsModificationSql() ? LockType::IX : LockType::IS;
  // 扫描本身只需表级意向锁；修改执行器随后会申请相应行锁。
  if (!context_.GetLockManager().LockTable(xid, table_lock, plan_->GetTableOid())) {
    throw DbException("Cannot acquire table lock");
  }

  std::unordered_set<xid_t> active_xids;
  if (context_.GetIsolationLevel() == IsolationLevel::REPEATABLE_READ) {
    // 可重复读固定使用事务开始时的活跃事务集合，后续提交不改变该快照。
    active_xids = context_.GetTransactionManager().GetSnapshot(xid);
  } else {
    // 读已提交和串行化使用当前语句开始时仍活跃的事务集合。
    // 串行化的正确性由 SS2PL 锁保证，而不是固定 MVCC 快照。
    active_xids = context_.GetTransactionManager().GetActiveTransactions();
  }
  return scan_->GetNextRecord(context_.GetXid(), context_.GetIsolationLevel(), context_.GetCid(), active_xids);
}

}  // namespace huadb
