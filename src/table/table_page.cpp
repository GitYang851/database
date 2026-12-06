#include "table/table_page.h"

#include <cstring>
#include <sstream>

#include "common/exceptions.h"

namespace huadb {

TablePage::TablePage(std::shared_ptr<Page> page) : page_(page) {
  page_data_ = page->GetData();
  db_size_t offset = 0;
  page_lsn_ = reinterpret_cast<lsn_t *>(page_data_);
  offset += sizeof(lsn_t);
  next_page_id_ = reinterpret_cast<pageid_t *>(page_data_ + offset);
  offset += sizeof(pageid_t);
  lower_ = reinterpret_cast<db_size_t *>(page_data_ + offset);
  offset += sizeof(db_size_t);
  upper_ = reinterpret_cast<db_size_t *>(page_data_ + offset);
  offset += sizeof(db_size_t);
  assert(offset == PAGE_HEADER_SIZE);
  slots_ = reinterpret_cast<Slot *>(page_data_ + PAGE_HEADER_SIZE);
}

void TablePage::Init() {
  *page_lsn_ = 0;
  *next_page_id_ = NULL_PAGE_ID;
  *lower_ = PAGE_HEADER_SIZE;
  *upper_ = DB_PAGE_SIZE;
  page_->SetDirty();
}

slotid_t TablePage::InsertRecord(std::shared_ptr<Record> record, xid_t xid, cid_t cid) {
  // 在记录头添加事务信息（xid 和 cid）
  // LAB 3 BEGIN
  // 每个版本都记录创建事务、创建命令以及删除事务的初始值。
  record->SetDeleted(false);
  record->SetXmin(xid);
  record->SetXmax(NULL_XID);
  record->SetCid(cid);

  // 维护 lower 和 upper 指针
  // 设置 slots 数组
  // 将 record 写入 page data
  // 将 page 标记为 dirty
  // 返回插入的 slot id
  // LAB 1 BEGIN
  const db_size_t record_size = record->GetSize();
  if (record_size > GetFreeSpaceSize()) {
    throw DbException("Record does not fit in table page");
  }

  // Slot 数组从 lower_ 向后增长，记录从 upper_ 向前增长。
  // 新记录的逻辑槽号就是当前记录数，物理位置由 upper_ 反向分配。
  const slotid_t slot_id = GetRecordCount();
  const db_size_t record_offset = *upper_ - record_size;
  slots_[slot_id] = {record_offset, record_size};
  record->SerializeTo(page_data_ + record_offset);

  *lower_ += sizeof(Slot);
  *upper_ = record_offset;
  // 只有脏页才会被 BufferPool 写回磁盘。
  page_->SetDirty();
  return slot_id;
}

void TablePage::DeleteRecord(slotid_t slot_id, xid_t xid) {
  // 更改实验 1 的实现，改为通过 xid 标记删除
  // LAB 3 BEGIN
  if (slot_id >= GetRecordCount()) {
    throw DbException("Invalid slot id in TablePage::DeleteRecord");
  }

  Record record;
  record.DeserializeHeaderFrom(page_data_ + slots_[slot_id].offset_);
  // MVCC 删除只写入删除事务 ID，不移动记录，也不回收槽位。
  // deleted_ 保留给系统表和旧接口使用；用户表可见性以 xmax_ 为准。
  record.SetDeleted(true);
  record.SetXmax(xid);
  record.SerializeHeaderTo(page_data_ + slots_[slot_id].offset_);
  page_->SetDirty();
}

void TablePage::UpdateRecordInPlace(const Record &record, slotid_t slot_id) {
  record.SerializeTo(page_data_ + slots_[slot_id].offset_);
  page_->SetDirty();
}

std::shared_ptr<Record> TablePage::GetRecord(Rid rid, const ColumnList &column_list) {
  // 根据 slot_id 获取 record
  // 新建 record 并设置 rid
  // LAB 1 BEGIN
  if (rid.slot_id_ >= GetRecordCount()) {
    throw DbException("Invalid slot id in TablePage::GetRecord");
  }

  const Slot &slot = slots_[rid.slot_id_];
  // Slot 只保存物理偏移和长度，反序列化时依靠表 Schema 恢复各列。
  Record record;
  record.DeserializeFrom(page_data_ + slot.offset_, column_list);
  record.SetRid(rid);
  return std::make_shared<Record>(std::move(record));
}

void TablePage::UndoDeleteRecord(slotid_t slot_id) {
  // 修改 undo delete 的逻辑
  // LAB 3 BEGIN
  if (slot_id >= GetRecordCount()) {
    throw DbException("Invalid slot id in TablePage::UndoDeleteRecord");
  }

  Record record;
  record.DeserializeHeaderFrom(page_data_ + slots_[slot_id].offset_);
  // 回滚删除等价于清除删除事务标记，原版本重新变为可见。
  record.SetDeleted(false);
  record.SetXmax(NULL_XID);
  record.SerializeHeaderTo(page_data_ + slots_[slot_id].offset_);
  page_->SetDirty();
}

void TablePage::RedoInsertRecord(slotid_t slot_id, char *raw_record, db_size_t page_offset, db_size_t record_size) {
  // 将 raw_record 写入 page data
  // 注意维护 lower 和 upper 指针，以及 slots 数组
  // 将页面设为 dirty
  // LAB 2 BEGIN
  if (slot_id > GetRecordCount() || page_offset + record_size > DB_PAGE_SIZE) {
    throw DbException("Invalid record position in TablePage::RedoInsertRecord");
  }

  if (slot_id == GetRecordCount()) {
    // 顺序重放正常插入时，新记录使用下一个空槽；已有槽位则只覆盖原位置。
    *lower_ += sizeof(Slot);
  }
  slots_[slot_id] = {page_offset, record_size};
  memcpy(page_data_ + page_offset, raw_record, record_size);
  if (*upper_ > page_offset) {
    // 重放是从旧到新进行的，页面高水位取所有已重放记录的最小偏移。
    *upper_ = page_offset;
  }
  page_->SetDirty();
}

db_size_t TablePage::GetRecordCount() const { return (*lower_ - PAGE_HEADER_SIZE) / sizeof(Slot); }

lsn_t TablePage::GetPageLSN() const { return *page_lsn_; }

pageid_t TablePage::GetNextPageId() const { return *next_page_id_; }

db_size_t TablePage::GetLower() const { return *lower_; }

db_size_t TablePage::GetUpper() const { return *upper_; }

db_size_t TablePage::GetFreeSpaceSize() const {
  if (*upper_ < *lower_ + sizeof(Slot)) {
    return 0;
  } else {
    return *upper_ - *lower_ - sizeof(Slot);
  }
}

void TablePage::SetNextPageId(pageid_t page_id) {
  *next_page_id_ = page_id;
  page_->SetDirty();
}

void TablePage::SetPageLSN(lsn_t page_lsn) {
  *page_lsn_ = page_lsn;
  page_->SetDirty();
}

std::string TablePage::ToString() const {
  std::ostringstream oss;
  oss << "TablePage[" << std::endl;
  oss << "  page_lsn: " << *page_lsn_ << std::endl;
  oss << "  next_page_id: " << *next_page_id_ << std::endl;
  oss << "  lower: " << *lower_ << std::endl;
  oss << "  upper: " << *upper_ << std::endl;
  if (*lower_ > *upper_) {
    oss << "\n***Error: lower > upper***" << std::endl;
  }
  oss << "  slots: " << std::endl;
  for (size_t i = 0; i < GetRecordCount(); i++) {
    oss << "    " << i << ": offset " << slots_[i].offset_ << ", size " << slots_[i].size_ << " ";
    if (slots_[i].size_ <= RECORD_HEADER_SIZE) {
      oss << "***Error: record size smaller than header size***" << std::endl;
    } else if (slots_[i].offset_ + RECORD_HEADER_SIZE >= DB_PAGE_SIZE) {
      oss << "***Error: record offset out of page boundary***" << std::endl;
    } else {
      RecordHeader header;
      header.DeserializeFrom(page_data_ + slots_[i].offset_);
      oss << header.ToString() << std::endl;
    }
  }
  oss << "]\n";
  return oss.str();
}

}  // namespace huadb
