#include "table/table_scan.h"

#include "table/table_page.h"

namespace huadb {

namespace {

bool IsVisible(const Record &record, xid_t xid, IsolationLevel isolation_level, cid_t cid,
               const std::unordered_set<xid_t> &active_xids) {
  // 系统表扫描不携带用户事务信息，只需过滤标记删除的记录。
  if (xid == NULL_XID) {
    return !record.IsDeleted();
  }

  const xid_t xmin = record.GetXmin();
  if (xmin != xid) {
    // 创建者在快照开始时仍活跃，说明该版本在事务快照之后才可能提交。
    if (active_xids.find(xmin) != active_xids.end()) {
      return false;
    }
    // 可重复读固定使用事务开始时的快照；晚于当前事务开始的版本不可见。
    if (isolation_level == IsolationLevel::REPEATABLE_READ && xmin > xid) {
      return false;
    }
  } else if (record.GetCid() == cid) {
    // 当前 SQL 语句插入的新版本对自身不可见，避免 UPDATE 不断读到新插入版本。
    return false;
  }

  const xid_t xmax = record.GetXmax();
  if (xmax == NULL_XID) {
    return true;
  }
  if (xmax == xid) {
    // 当前事务已经删除该版本，本事务后续读取也不应再看到它。
    return false;
  }
  // 删除者在当前语句或事务快照中仍活跃，说明删除尚未对读者生效。
  if (active_xids.find(xmax) != active_xids.end()) {
    return true;
  }
  // 删除者晚于可重复读快照开始，不改变该快照中的旧版本。
  if (isolation_level == IsolationLevel::REPEATABLE_READ && xmax > xid) {
    return true;
  }
  return false;
}

}  // namespace

TableScan::TableScan(BufferPool &buffer_pool, std::shared_ptr<Table> table, Rid rid)
    : buffer_pool_(buffer_pool), table_(std::move(table)), rid_(rid) {}

std::shared_ptr<Record> TableScan::GetNextRecord(xid_t xid, IsolationLevel isolation_level, cid_t cid,
                                                 const std::unordered_set<xid_t> &active_xids) {
  // 根据事务隔离级别及活跃事务集合，判断记录是否可见
  // LAB 3 BEGIN

  // 每次调用读取一条记录
  // 读取时更新 rid_ 变量，避免重复读取
  // 扫描结束时，返回空指针
  // 注意处理扫描空表的情况（rid_.page_id_ 为 NULL_PAGE_ID）
  // LAB 1 BEGIN
  while (rid_.page_id_ != NULL_PAGE_ID) {
    // Rid 是跨页游标；某个槽位被过滤后继续推进，保证每次调用只返回一条记录。
    auto page = buffer_pool_.GetPage(table_->GetDbOid(), table_->GetOid(), rid_.page_id_);
    TablePage table_page(page);
    if (rid_.slot_id_ >= table_page.GetRecordCount()) {
      rid_ = {table_page.GetNextPageId(), 0};
      continue;
    }

    const Rid current_rid = rid_;
    rid_.slot_id_++;
    auto record = table_page.GetRecord(current_rid, table_->GetColumnList());
    if (IsVisible(*record, xid, isolation_level, cid, active_xids)) {
      return record;
    }
  }
  return nullptr;
}

}  // namespace huadb
