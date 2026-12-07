#include "log/log_records/new_page_log.h"

#include "table/table.h"
#include "table/table_page.h"

namespace huadb {

NewPageLog::NewPageLog(lsn_t lsn, xid_t xid, lsn_t prev_lsn, oid_t oid, pageid_t prev_page_id, pageid_t page_id)
    : LogRecord(LogType::NEW_PAGE, lsn, xid, prev_lsn), oid_(oid), prev_page_id_(prev_page_id), page_id_(page_id) {
  size_ += sizeof(oid_) + sizeof(page_id_) + sizeof(prev_page_id_);
}

size_t NewPageLog::SerializeTo(char *data) const {
  size_t offset = LogRecord::SerializeTo(data);
  memcpy(data + offset, &oid_, sizeof(oid_));
  offset += sizeof(oid_);
  memcpy(data + offset, &prev_page_id_, sizeof(prev_page_id_));
  offset += sizeof(prev_page_id_);
  memcpy(data + offset, &page_id_, sizeof(page_id_));
  offset += sizeof(page_id_);
  assert(offset == size_);
  return offset;
}

std::shared_ptr<NewPageLog> NewPageLog::DeserializeFrom(lsn_t lsn, const char *data) {
  xid_t xid;
  lsn_t prev_lsn;
  oid_t oid;
  pageid_t page_id, prev_page_id;
  size_t offset = 0;
  memcpy(&xid, data + offset, sizeof(xid));
  offset += sizeof(xid);
  memcpy(&prev_lsn, data + offset, sizeof(prev_lsn));
  offset += sizeof(prev_lsn);
  memcpy(&oid, data + offset, sizeof(oid));
  offset += sizeof(oid);
  memcpy(&prev_page_id, data + offset, sizeof(prev_page_id));
  offset += sizeof(prev_page_id);
  memcpy(&page_id, data + offset, sizeof(page_id));
  offset += sizeof(page_id);
  return std::make_shared<NewPageLog>(lsn, xid, prev_lsn, oid, prev_page_id, page_id);
}

void NewPageLog::Undo(BufferPool &buffer_pool, Catalog &catalog, LogManager &log_manager, lsn_t undo_next_lsn) {
  // LAB 2 BEGIN
  if (!catalog.TableExists(oid_)) {
    return;
  }
  const oid_t db_oid = catalog.GetDatabaseOid(oid_);
  auto table = catalog.GetTable(oid_);
  if (prev_page_id_ == NULL_PAGE_ID) {
    // 回滚首个页面时断开首页指针；页内记录由后续 InsertLog 逆序撤销。
    table->SetFirstPageId(NULL_PAGE_ID);
    return;
  }

  auto page = buffer_pool.GetPage(db_oid, oid_, prev_page_id_);
  TablePage table_page(page);
  // 新页位于页链末尾，撤销时把前一页恢复为链尾。
  table_page.SetNextPageId(NULL_PAGE_ID);
  table_page.SetPageLSN(undo_next_lsn);
}

void NewPageLog::Redo(BufferPool &buffer_pool, Catalog &catalog, LogManager &log_manager) {
  // 如果 oid_ 不存在，表示该表已经被删除，无需 redo
  if (!catalog.TableExists(oid_)) {
    return;
  }
  // 根据日志信息进行重做
  // LAB 2 BEGIN
  const oid_t db_oid = catalog.GetDatabaseOid(oid_);
  auto table = catalog.GetTable(oid_);
  if (prev_page_id_ == NULL_PAGE_ID) {
    // 首次插入产生的页可能尚未刷盘，必须同时恢复 Table 的内存首页指针。
    table->SetFirstPageId(page_id_);
  } else {
    auto prev_page = buffer_pool.GetPage(db_oid, oid_, prev_page_id_);
    TablePage prev_table_page(prev_page);
    // 前驱页可能已经落盘并包含更高 LSN 的修改，不能回退 PageLSN。
    if (prev_table_page.GetPageLSN() < lsn_) {
      prev_table_page.SetNextPageId(page_id_);
      prev_table_page.SetPageLSN(lsn_);
    }
  }

  std::shared_ptr<Page> page;
  bool needs_init = true;
  try {
    // 页面可能已经在崩溃前刷盘；优先读取并检查 PageLSN。
    page = buffer_pool.GetPage(db_oid, oid_, page_id_);
    TablePage existing_page(page);
    needs_init = existing_page.GetPageLSN() < lsn_;
  } catch (const DbException &) {
    // 文件尚未包含该页时，GetPage 读取失败，需要新建内存页面。
    page = buffer_pool.NewPage(db_oid, oid_, page_id_);
  }

  if (!needs_init) {
    return;
  }

  TablePage table_page(page);
  // 新页初始化后继续按 LSN 顺序重放其后的 InsertLog。
  table_page.Init();
  table_page.SetPageLSN(lsn_);
}

oid_t NewPageLog::GetOid() const { return oid_; }

pageid_t NewPageLog::GetPageId() const { return page_id_; }

pageid_t NewPageLog::GetPrevPageId() const { return prev_page_id_; }

std::string NewPageLog::ToString() const {
  return fmt::format("NewPageLog\t\t[{}\toid: {}\tprev_page_id: {}\tpage_id: {}]", LogRecord::ToString(), oid_,
                     prev_page_id_, page_id_);
}

}  // namespace huadb
