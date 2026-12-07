#include "log/log_manager.h"

#include <algorithm>
#include <functional>
#include <vector>

#include "common/exceptions.h"
#include "log/log_records/log_records.h"

namespace huadb {

LogManager::LogManager(Disk &disk, TransactionManager &transaction_manager, lsn_t next_lsn)
    : disk_(disk), transaction_manager_(transaction_manager), next_lsn_(next_lsn), flushed_lsn_(next_lsn - 1) {}

void LogManager::SetBufferPool(std::shared_ptr<BufferPool> buffer_pool) { buffer_pool_ = std::move(buffer_pool); }

void LogManager::SetCatalog(std::shared_ptr<Catalog> catalog) { catalog_ = std::move(catalog); }

lsn_t LogManager::GetNextLSN() const { return next_lsn_; }

void LogManager::Clear() {
  std::unique_lock lock(log_buffer_mutex_);
  log_buffer_.clear();
}

void LogManager::Flush() { Flush(NULL_LSN); }

void LogManager::SetDirty(oid_t oid, pageid_t page_id, lsn_t lsn) {
  if (dpt_.find({oid, page_id}) == dpt_.end()) {
    dpt_[{oid, page_id}] = lsn;
  }
}

lsn_t LogManager::AppendInsertLog(xid_t xid, oid_t oid, pageid_t page_id, slotid_t slot_id, db_size_t offset,
                                  db_size_t size, char *new_record) {
  if (att_.find(xid) == att_.end()) {
    throw DbException(std::to_string(xid) + " does not exist in att (in AppendInsertLog)");
  }
  auto log = std::make_shared<InsertLog>(NULL_LSN, xid, att_.at(xid), oid, page_id, slot_id, offset, size, new_record);
  lsn_t lsn = next_lsn_.fetch_add(log->GetSize(), std::memory_order_relaxed);
  log->SetLSN(lsn);
  att_[xid] = lsn;
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(log));
  }
  if (dpt_.find({oid, page_id}) == dpt_.end()) {
    dpt_[{oid, page_id}] = lsn;
  }
  return lsn;
}

lsn_t LogManager::AppendDeleteLog(xid_t xid, oid_t oid, pageid_t page_id, slotid_t slot_id) {
  if (att_.find(xid) == att_.end()) {
    throw DbException(std::to_string(xid) + " does not exist in att (in AppendDeleteLog)");
  }
  auto log = std::make_shared<DeleteLog>(NULL_LSN, xid, att_.at(xid), oid, page_id, slot_id);
  lsn_t lsn = next_lsn_.fetch_add(log->GetSize(), std::memory_order_relaxed);
  log->SetLSN(lsn);
  att_[xid] = lsn;
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(log));
  }
  if (dpt_.find({oid, page_id}) == dpt_.end()) {
    dpt_[{oid, page_id}] = lsn;
  }
  return lsn;
}

lsn_t LogManager::AppendNewPageLog(xid_t xid, oid_t oid, pageid_t prev_page_id, pageid_t page_id) {
  if (xid != DDL_XID && att_.find(xid) == att_.end()) {
    throw DbException(std::to_string(xid) + " does not exist in att (in AppendNewPageLog)");
  }
  xid_t log_xid;
  if (xid == DDL_XID) {
    log_xid = NULL_XID;
  } else {
    log_xid = att_.at(xid);
  }
  auto log = std::make_shared<NewPageLog>(NULL_LSN, xid, log_xid, oid, prev_page_id, page_id);
  lsn_t lsn = next_lsn_.fetch_add(log->GetSize(), std::memory_order_relaxed);
  log->SetLSN(lsn);

  if (xid != DDL_XID) {
    att_[xid] = lsn;
  }
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(log));
  }
  if (dpt_.find({oid, page_id}) == dpt_.end()) {
    dpt_[{oid, page_id}] = lsn;
  }
  if (prev_page_id != NULL_PAGE_ID && dpt_.find({oid, prev_page_id}) == dpt_.end()) {
    dpt_[{oid, prev_page_id}] = lsn;
  }
  return lsn;
}

lsn_t LogManager::AppendBeginLog(xid_t xid) {
  if (att_.find(xid) != att_.end()) {
    throw DbException(std::to_string(xid) + " already exists in att");
  }
  auto log = std::make_shared<BeginLog>(NULL_LSN, xid, NULL_LSN);
  lsn_t lsn = next_lsn_.fetch_add(log->GetSize(), std::memory_order_relaxed);
  log->SetLSN(lsn);
  att_[xid] = lsn;
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(log));
  }
  return lsn;
}

lsn_t LogManager::AppendCommitLog(xid_t xid) {
  if (att_.find(xid) == att_.end()) {
    throw DbException(std::to_string(xid) + " does not exist in att (in AppendCommitLog)");
  }
  auto log = std::make_shared<CommitLog>(NULL_LSN, xid, att_.at(xid));
  lsn_t lsn = next_lsn_.fetch_add(log->GetSize(), std::memory_order_relaxed);
  log->SetLSN(lsn);
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(log));
  }
  Flush(lsn);
  att_.erase(xid);
  return lsn;
}

lsn_t LogManager::AppendRollbackLog(xid_t xid) {
  if (att_.find(xid) == att_.end()) {
    throw DbException(std::to_string(xid) + " does not exist in att (in AppendRollbackLog)");
  }
  auto log = std::make_shared<RollbackLog>(NULL_LSN, xid, att_.at(xid));
  lsn_t lsn = next_lsn_.fetch_add(log->GetSize(), std::memory_order_relaxed);
  log->SetLSN(lsn);
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(log));
  }
  Flush(lsn);
  att_.erase(xid);
  return lsn;
}

lsn_t LogManager::Checkpoint(bool async) {
  auto begin_checkpoint_log = std::make_shared<BeginCheckpointLog>(NULL_LSN, NULL_XID, NULL_LSN);
  lsn_t begin_lsn = next_lsn_.fetch_add(begin_checkpoint_log->GetSize(), std::memory_order_relaxed);
  begin_checkpoint_log->SetLSN(begin_lsn);
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(begin_checkpoint_log));
  }

  auto end_checkpoint_log = std::make_shared<EndCheckpointLog>(NULL_LSN, NULL_XID, NULL_LSN, att_, dpt_);
  lsn_t end_lsn = next_lsn_.fetch_add(end_checkpoint_log->GetSize(), std::memory_order_relaxed);
  end_checkpoint_log->SetLSN(end_lsn);
  {
    std::unique_lock lock(log_buffer_mutex_);
    log_buffer_.push_back(std::move(end_checkpoint_log));
  }
  Flush(end_lsn);
  std::ofstream out(MASTER_RECORD_NAME);
  out << begin_lsn;
  return end_lsn;
}

void LogManager::FlushPage(oid_t table_oid, pageid_t page_id, lsn_t page_lsn) {
  Flush(page_lsn);
  dpt_.erase({table_oid, page_id});
}

void LogManager::Rollback(xid_t xid) {
  // 在 att_ 中查找事务 xid 的最后一条日志的 lsn
  // 依次获取 lsn 的 prev_lsn_，直到 NULL_LSN
  // 根据 lsn 和 flushed_lsn_ 的大小关系，判断日志在 buffer 中还是在磁盘中
  // 若日志在 buffer 中，通过 log_buffer_ 获取日志
  // 若日志在磁盘中，通过 disk_ 读取日志，count 参数可设置为 MAX_LOG_SIZE
  // 通过 LogRecord::DeserializeFrom 函数解析日志
  // 调用日志的 Undo 函数
  // LAB 2 BEGIN
  auto active = att_.find(xid);
  if (active == att_.end()) {
    throw DbException(std::to_string(xid) + " does not exist in att (in Rollback)");
  }

  lsn_t lsn = active->second;
  while (lsn != NULL_LSN) {
    // 从最后一条日志开始沿 prev_lsn 反向执行 Undo，最终恢复事务前状态。
    auto log_record = ReadLog(lsn);
    log_record->Undo(*buffer_pool_, *catalog_, *this, log_record->GetLSN());
    lsn = log_record->GetPrevLSN();
  }
}

void LogManager::Recover() {
  Analyze();
  Redo();
  Undo();
}

void LogManager::IncrementRedoCount() { redo_count_++; }

uint32_t LogManager::GetRedoCount() const { return redo_count_; }

void LogManager::Flush(lsn_t lsn) {
  size_t max_log_size = 0;
  lsn_t max_lsn = NULL_LSN;
  {
    std::unique_lock lock(log_buffer_mutex_);
    for (auto iterator = log_buffer_.cbegin(); iterator != log_buffer_.cend();) {
      const auto &log_record = *iterator;
      // 如果 lsn 为 NULL_LSN，表示 log_buffer_ 中所有日志都需要刷盘
      if (lsn != NULL_LSN && log_record->GetLSN() > lsn) {
        iterator++;
        continue;
      }
      auto log_size = log_record->GetSize();
      auto log = std::make_unique<char[]>(log_size);
      log_record->SerializeTo(log.get());
      disk_.WriteLog(log_record->GetLSN(), log_size, log.get());
      if (max_lsn == NULL_LSN || log_record->GetLSN() > max_lsn) {
        max_lsn = log_record->GetLSN();
        max_log_size = log_size;
      }
      iterator = log_buffer_.erase(iterator);
    }
  }
  // 如果 max_lsn 为 NULL_LSN，表示没有日志刷盘
  // 如果 flushed_lsn_ 为 NULL_LSN，表示还没有日志刷过盘
  if (max_lsn != NULL_LSN && (flushed_lsn_ == NULL_LSN || max_lsn > flushed_lsn_)) {
    flushed_lsn_ = max_lsn;
    lsn_t next_lsn = FIRST_LSN;
    if (disk_.FileExists(NEXT_LSN_NAME)) {
      std::ifstream in(NEXT_LSN_NAME);
      in >> next_lsn;
    }
    if (flushed_lsn_ + max_log_size > next_lsn) {
      std::ofstream out(NEXT_LSN_NAME);
      out << (flushed_lsn_ + max_log_size);
    }
  }
}

void LogManager::Analyze() {
  // 恢复 Master Record 等元信息
  // 恢复故障时正在使用的数据库
  if (disk_.FileExists(NEXT_LSN_NAME)) {
    std::ifstream in(NEXT_LSN_NAME);
    lsn_t next_lsn;
    in >> next_lsn;
    next_lsn_ = next_lsn;
  } else {
    next_lsn_ = FIRST_LSN;
  }
  flushed_lsn_ = next_lsn_ - 1;
  lsn_t checkpoint_lsn = 0;

  if (disk_.FileExists(MASTER_RECORD_NAME)) {
    std::ifstream in(MASTER_RECORD_NAME);
    in >> checkpoint_lsn;
  }
  // 根据 Checkpoint 日志恢复脏页表、活跃事务表等元信息
  // 必要时调用 transaction_manager_.SetNextXid 来恢复事务 id
  // LAB 2 BEGIN
  att_.clear();
  dpt_.clear();

  // 阻塞检查点的 EndCheckpointLog 保存了当时的 ATT 和 DPT。
  // 先找到 master record 指向的检查点终点，恢复这两张表作为分析起点。
  lsn_t scan_lsn = FIRST_LSN;
  if (disk_.FileExists(MASTER_RECORD_NAME)) {
    lsn_t lsn = checkpoint_lsn;
    while (lsn < next_lsn_) {
      auto log_record = ReadLog(lsn);
      if (log_record->GetType() == LogType::END_CHECKPOINT) {
        auto checkpoint = std::dynamic_pointer_cast<EndCheckpointLog>(log_record);
        att_ = checkpoint->GetATT();
        dpt_ = checkpoint->GetDPT();
        scan_lsn = lsn + log_record->GetSize();
        break;
      }
      lsn += log_record->GetSize();
    }
  }

  // control 文件可能滞后；同时考虑启动时读到的事务号和检查点中的活跃事务。
  xid_t max_xid = transaction_manager_.GetNextXid() > 0 ? transaction_manager_.GetNextXid() - 1 : 0;
  for (const auto &[active_xid, last_lsn] : att_) {
    (void)last_lsn;
    if (active_xid != NULL_XID && active_xid != DDL_XID && active_xid > max_xid) {
      max_xid = active_xid;
    }
  }
  lsn_t lsn = scan_lsn;
  while (lsn < next_lsn_) {
    // 检查点之后继续正序扫描：BEGIN 加入 ATT，提交/回滚移除 ATT，
    // 页面日志更新事务最后 LSN，并在页面首次变脏时记录 recLSN。
    auto log_record = ReadLog(lsn);
    const xid_t xid = log_record->GetXid();
    if (xid != NULL_XID && xid > max_xid) {
      max_xid = xid;
    }

    switch (log_record->GetType()) {
      case LogType::BEGIN:
        att_[xid] = lsn;
        break;
      case LogType::COMMIT:
      case LogType::ROLLBACK:
        att_.erase(xid);
        break;
      case LogType::INSERT: {
        att_[xid] = lsn;
        auto insert_log = std::dynamic_pointer_cast<InsertLog>(log_record);
        const TablePageid page{insert_log->GetOid(), insert_log->GetPageId()};
        if (dpt_.find(page) == dpt_.end()) {
          dpt_[page] = lsn;
        }
        break;
      }
      case LogType::DELETE: {
        att_[xid] = lsn;
        auto delete_log = std::dynamic_pointer_cast<DeleteLog>(log_record);
        const TablePageid page{delete_log->GetOid(), delete_log->GetPageId()};
        if (dpt_.find(page) == dpt_.end()) {
          dpt_[page] = lsn;
        }
        break;
      }
      case LogType::NEW_PAGE: {
        // DDL 建页不进入活动事务表；DDL_XID 不应在恢复阶段被 Undo。
        if (xid != NULL_XID && xid != DDL_XID) {
          att_[xid] = lsn;
        }
        auto new_page_log = std::dynamic_pointer_cast<NewPageLog>(log_record);
        const TablePageid page{new_page_log->GetOid(), new_page_log->GetPageId()};
        if (dpt_.find(page) == dpt_.end()) {
          dpt_[page] = lsn;
        }
        if (new_page_log->GetPrevPageId() != NULL_PAGE_ID) {
          const TablePageid prev_page{new_page_log->GetOid(), new_page_log->GetPrevPageId()};
          if (dpt_.find(prev_page) == dpt_.end()) {
            dpt_[prev_page] = lsn;
          }
        }
        break;
      }
      default:
        break;
    }
    lsn += log_record->GetSize();
  }

  if (max_xid != 0) {
    // 崩溃时 control 文件可能未更新，用日志中观察到的最大 xid 防止事务号复用。
    transaction_manager_.SetNextXid(max_xid + 1);
  }
}

void LogManager::Redo() {
  // 正序读取日志，调用日志记录的 Redo 函数
  // LAB 2 BEGIN
  if (dpt_.empty()) {
    return;
  }

  // 只需从所有脏页中最小的 recLSN 开始重做，检查点之前的干净历史无需重放。
  lsn_t redo_lsn = NULL_LSN;
  for (const auto &[page, rec_lsn] : dpt_) {
    if (redo_lsn == NULL_LSN || rec_lsn < redo_lsn) {
      redo_lsn = rec_lsn;
    }
  }

  lsn_t lsn = redo_lsn;
  while (lsn < next_lsn_) {
    // 页面级 Redo 还会比较 PageLSN，避免重复应用已经落盘的修改。
    auto log_record = ReadLog(lsn);
    log_record->Redo(*buffer_pool_, *catalog_, *this);
    lsn += log_record->GetSize();
  }
}

void LogManager::Undo() {
  // 根据活跃事务表，将所有活跃事务回滚
  // LAB 2 BEGIN
  std::vector<std::pair<lsn_t, xid_t>> active_transactions;
  for (const auto &[xid, last_lsn] : att_) {
    active_transactions.emplace_back(last_lsn, xid);
  }
  // 多个未提交事务按最后一条日志从新到旧回滚，符合整体逆日志顺序。
  std::sort(active_transactions.begin(), active_transactions.end(), std::greater<>());

  for (const auto &[last_lsn, xid] : active_transactions) {
    (void)last_lsn;
    Rollback(xid);
  }
  att_.clear();
  dpt_.clear();
}

std::shared_ptr<LogRecord> LogManager::ReadLog(lsn_t lsn) {
  if (lsn == NULL_LSN) {
    throw DbException("Invalid LSN in LogManager::ReadLog");
  }
  if (lsn > flushed_lsn_) {
    // 尚未刷盘的日志仍以对象形式保存在内存中，不需要再序列化和反序列化。
    std::shared_lock lock(log_buffer_mutex_);
    for (const auto &log_record : log_buffer_) {
      if (log_record->GetLSN() == lsn) {
        return log_record;
      }
    }
    throw DbException("Log record with LSN " + std::to_string(lsn) + " not found in log buffer");
  }

  // 已刷盘日志按记录类型反序列化；MAX_LOG_SIZE 保证一条记录一定落在读取范围内。
  std::unique_ptr<char[]> data(new char[MAX_LOG_SIZE]);
  disk_.ReadLog(lsn, MAX_LOG_SIZE, data.get());
  return LogRecord::DeserializeFrom(lsn, data.get());
}

}  // namespace huadb
