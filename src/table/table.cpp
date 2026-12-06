#include "table/table.h"

#include "table/table_page.h"

namespace huadb {

Table::Table(BufferPool &buffer_pool, LogManager &log_manager, oid_t oid, oid_t db_oid, ColumnList column_list,
             bool new_table, bool is_empty)
    : buffer_pool_(buffer_pool),
      log_manager_(log_manager),
      oid_(oid),
      db_oid_(db_oid),
      column_list_(std::move(column_list)) {
  if (new_table || is_empty) {
    first_page_id_ = NULL_PAGE_ID;
  } else {
    first_page_id_ = 0;
  }
}

Rid Table::InsertRecord(std::shared_ptr<Record> record, xid_t xid, cid_t cid, bool write_log) {
  if (record->GetSize() > MAX_RECORD_SIZE) {
    throw DbException("Record size too large: " + std::to_string(record->GetSize()));
  }
  // 先填充记录头，保证写日志时序列化出的记录已经带有版本信息。
  record->SetDeleted(false);
  record->SetXmin(xid);
  record->SetXmax(NULL_XID);
  record->SetCid(cid);

  // 当 write_log 参数为 true 时开启写日志功能
  // 在插入记录时增加写 InsertLog 过程
  // 在创建新的页面时增加写 NewPageLog 过程
  // 设置页面的 page lsn
  // LAB 2 BEGIN

  // 使用 buffer_pool_ 获取页面
  // 使用 TablePage 类操作记录页面
  // 遍历表的页面，判断页面是否有足够的空间插入记录，如果没有则通过 buffer_pool_ 创建新页面
  // 如果 first_page_id_ 为 NULL_PAGE_ID，说明表还没有页面，需要创建新页面
  // 创建新页面时需设置前一个页面的 next_page_id，并将新页面初始化
  // 找到空间足够的页面后，通过 TablePage 插入记录
  // 返回插入记录的 rid
  // LAB 1 BEGIN
  if (first_page_id_ == NULL_PAGE_ID) {
    constexpr pageid_t first_page_id = 0;
    if (write_log) {
      // WAL 顺序：先记录 NewPageLog，再初始化页面和修改表头指针。
      lsn_t new_page_lsn = log_manager_.AppendNewPageLog(xid, oid_, NULL_PAGE_ID, first_page_id);
      log_manager_.SetDirty(oid_, first_page_id, new_page_lsn);
      first_page_id_ = first_page_id;

      auto page = buffer_pool_.NewPage(db_oid_, oid_, first_page_id);
      TablePage table_page(page);
      table_page.Init();
      // PageLSN 用于恢复时判断该页是否已经包含某条日志的修改。
      table_page.SetPageLSN(new_page_lsn);

      std::unique_ptr<char[]> raw_record(new char[record->GetSize()]);
      record->SerializeTo(raw_record.get());
      // 日志持有插入位置和完整记录副本，Redo 可以按物理位置精确重放。
      const slotid_t slot_id = table_page.GetRecordCount();
      const db_size_t record_offset = table_page.GetUpper() - record->GetSize();
      lsn_t insert_lsn = log_manager_.AppendInsertLog(xid, oid_, first_page_id, slot_id, record_offset,
                                                     record->GetSize(), raw_record.get());
      table_page.SetPageLSN(insert_lsn);
      table_page.InsertRecord(record, xid, cid);
      return {first_page_id, slot_id};
    }

    auto page = buffer_pool_.NewPage(db_oid_, oid_, first_page_id);
    TablePage table_page(page);
    table_page.Init();
    first_page_id_ = first_page_id;
    return {first_page_id, table_page.InsertRecord(record, xid, cid)};
  }

  pageid_t page_id = first_page_id_;
  while (page_id != NULL_PAGE_ID) {
    auto page = buffer_pool_.GetPage(db_oid_, oid_, page_id);
    TablePage table_page(page);
    if (table_page.GetFreeSpaceSize() >= record->GetSize()) {
      if (write_log) {
        // 页面修改前必须先把 InsertLog 写入日志管理器。
        std::unique_ptr<char[]> raw_record(new char[record->GetSize()]);
        record->SerializeTo(raw_record.get());
        const slotid_t slot_id = table_page.GetRecordCount();
        const db_size_t record_offset = table_page.GetUpper() - record->GetSize();
        lsn_t insert_lsn = log_manager_.AppendInsertLog(xid, oid_, page_id, slot_id, record_offset,
                                                       record->GetSize(), raw_record.get());
        table_page.SetPageLSN(insert_lsn);
        table_page.InsertRecord(record, xid, cid);
        return {page_id, slot_id};
      }
      return {page_id, table_page.InsertRecord(record, xid, cid)};
    }

    const pageid_t next_page_id = table_page.GetNextPageId();
    if (next_page_id == NULL_PAGE_ID) {
      // 基础实现只追加页面，因此新页号在末尾连续递增。
      const pageid_t new_page_id = page_id + 1;
      lsn_t new_page_lsn = NULL_LSN;
      if (write_log) {
        new_page_lsn = log_manager_.AppendNewPageLog(xid, oid_, page_id, new_page_id);
        // 新建页面还会修改前一页的 next_page_id_，前一页也必须进入脏页表。
        log_manager_.SetDirty(oid_, page_id, new_page_lsn);
      }
      table_page.SetNextPageId(new_page_id);
      if (write_log) {
        table_page.SetPageLSN(new_page_lsn);
      }
      auto new_page = buffer_pool_.NewPage(db_oid_, oid_, new_page_id);
      TablePage new_table_page(new_page);
      new_table_page.Init();
      if (write_log) {
        new_table_page.SetPageLSN(new_page_lsn);

        std::unique_ptr<char[]> raw_record(new char[record->GetSize()]);
        record->SerializeTo(raw_record.get());
        const slotid_t slot_id = new_table_page.GetRecordCount();
        const db_size_t record_offset = new_table_page.GetUpper() - record->GetSize();
        lsn_t insert_lsn = log_manager_.AppendInsertLog(xid, oid_, new_page_id, slot_id, record_offset,
                                                       record->GetSize(), raw_record.get());
        new_table_page.SetPageLSN(insert_lsn);
        new_table_page.InsertRecord(record, xid, cid);
        return {new_page_id, slot_id};
      }
      return {new_page_id, new_table_page.InsertRecord(record, xid, cid)};
    }
    page_id = next_page_id;
  }

  throw DbException("Failed to find or create a table page");
}

void Table::DeleteRecord(const Rid &rid, xid_t xid, bool write_log) {
  // 增加写 DeleteLog 过程
  // 设置页面的 page lsn
  // LAB 2 BEGIN

  // 使用 TablePage 操作页面
  // LAB 1 BEGIN
  auto page = buffer_pool_.GetPage(db_oid_, oid_, rid.page_id_);
  TablePage table_page(page);
  if (write_log) {
    // 删除日志只需记录页面和槽号；撤销时只需清除该槽位的 xmax_。
    lsn_t delete_lsn = log_manager_.AppendDeleteLog(xid, oid_, rid.page_id_, rid.slot_id_);
    table_page.SetPageLSN(delete_lsn);
  }
  table_page.DeleteRecord(rid.slot_id_, xid);
}

Rid Table::UpdateRecord(const Rid &rid, xid_t xid, cid_t cid, std::shared_ptr<Record> record, bool write_log) {
  DeleteRecord(rid, xid, write_log);
  return InsertRecord(record, xid, cid, write_log);
}

void Table::UpdateRecordInPlace(const Record &record) {
  auto rid = record.GetRid();
  auto table_page = std::make_unique<TablePage>(buffer_pool_.GetPage(db_oid_, oid_, rid.page_id_));
  table_page->UpdateRecordInPlace(record, rid.slot_id_);
}

pageid_t Table::GetFirstPageId() const { return first_page_id_; }

// 首次插入后的页面可能尚未刷盘。恢复时 NewPageLog 通过此接口重建表的内存页链起点。
void Table::SetFirstPageId(pageid_t page_id) { first_page_id_ = page_id; }

oid_t Table::GetOid() const { return oid_; }

oid_t Table::GetDbOid() const { return db_oid_; }

const ColumnList &Table::GetColumnList() const { return column_list_; }

}  // namespace huadb
