#include "log/log_records/delete_log.h"

#include "table/table_page.h"

namespace huadb {

DeleteLog::DeleteLog(lsn_t lsn, xid_t xid, lsn_t prev_lsn, oid_t oid, pageid_t page_id, slotid_t slot_id)
    : LogRecord(LogType::DELETE, lsn, xid, prev_lsn), oid_(oid), page_id_(page_id), slot_id_(slot_id) {
  size_ += sizeof(oid_) + sizeof(page_id_) + sizeof(slot_id_);
}

size_t DeleteLog::SerializeTo(char *data) const {
  size_t offset = LogRecord::SerializeTo(data);
  memcpy(data + offset, &oid_, sizeof(oid_));
  offset += sizeof(oid_);
  memcpy(data + offset, &page_id_, sizeof(page_id_));
  offset += sizeof(page_id_);
  memcpy(data + offset, &slot_id_, sizeof(slot_id_));
  offset += sizeof(slot_id_);
  assert(offset == size_);
  return offset;
}

std::shared_ptr<DeleteLog> DeleteLog::DeserializeFrom(lsn_t lsn, const char *data) {
  xid_t xid;
  lsn_t prev_lsn;
  oid_t oid;
  pageid_t page_id;
  slotid_t slot_id;
  size_t offset = 0;
  memcpy(&xid, data + offset, sizeof(xid));
  offset += sizeof(xid);
  memcpy(&prev_lsn, data + offset, sizeof(prev_lsn));
  offset += sizeof(prev_lsn);
  memcpy(&oid, data + offset, sizeof(oid));
  offset += sizeof(oid);
  memcpy(&page_id, data + offset, sizeof(page_id));
  offset += sizeof(page_id);
  memcpy(&slot_id, data + offset, sizeof(slot_id));
  offset += sizeof(slot_id);
  return std::make_shared<DeleteLog>(lsn, xid, prev_lsn, oid, page_id, slot_id);
}

void DeleteLog::Undo(BufferPool &buffer_pool, Catalog &catalog, LogManager &log_manager, lsn_t undo_next_lsn) {
  // 恢复删除的记录
  // 通过 catalog_ 获取 db_oid
  // LAB 2 BEGIN
  if (!catalog.TableExists(oid_)) {
    return;
  }
  const oid_t db_oid = catalog.GetDatabaseOid(oid_);
  auto page = buffer_pool.GetPage(db_oid, oid_, page_id_);
  TablePage table_page(page);
  // 删除只修改记录头的 xmax_/deleted_，撤销时清除删除标记即可恢复旧版本。
  table_page.UndoDeleteRecord(slot_id_);
  table_page.SetPageLSN(undo_next_lsn);
}

void DeleteLog::Redo(BufferPool &buffer_pool, Catalog &catalog, LogManager &log_manager) {
  // 如果 oid_ 不存在，表示该表已经被删除，无需 redo
  if (!catalog.TableExists(oid_)) {
    return;
  }
  // 根据日志信息进行重做
  // LAB 2 BEGIN
  const oid_t db_oid = catalog.GetDatabaseOid(oid_);
  auto page = buffer_pool.GetPage(db_oid, oid_, page_id_);
  TablePage table_page(page);
  if (table_page.GetPageLSN() >= lsn_) {
    return;
  }
  // Redo Delete 重放删除标记；页面已包含该日志时不会再次修改。
  table_page.DeleteRecord(slot_id_, xid_);
  table_page.SetPageLSN(lsn_);
}

oid_t DeleteLog::GetOid() const { return oid_; }

pageid_t DeleteLog::GetPageId() const { return page_id_; }

std::string DeleteLog::ToString() const {
  return fmt::format("DeleteLog\t\t[{} oid: {}\tpage_id: {}\tslot_id: {}]", LogRecord::ToString(), oid_, page_id_,
                     slot_id_);
}

}  // namespace huadb
