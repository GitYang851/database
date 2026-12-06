#include "transaction/lock_manager.h"

namespace huadb {

bool LockManager::LockTable(xid_t xid, LockType lock_type, oid_t oid) {
  // 对数据表加锁，成功加锁返回 true，如果数据表已被其他事务加锁，且锁的类型不相容，返回 false
  // 如果本事务已经持有该数据表的锁，根据需要升级锁的类型
  // LAB 3 BEGIN
  auto &holders = table_locks_[oid];
  LockType desired = lock_type;
  auto self = holders.find(xid);
  if (self != holders.end()) {
    // 同事务重复加锁时只升级强度，不重复保存多把锁。
    desired = Upgrade(self->second, lock_type);
  }

  // 新锁只需与“其他事务”持有的锁兼容；本事务旧锁由 Upgrade 合并。
  for (const auto &[holder_xid, held_type] : holders) {
    if (holder_xid != xid && !Compatible(desired, held_type)) {
      return false;
    }
  }
  holders[xid] = desired;
  return true;
}

bool LockManager::LockRow(xid_t xid, LockType lock_type, oid_t oid, Rid rid) {
  // 对数据行加锁，成功加锁返回 true，如果数据行已被其他事务加锁，且锁的类型不相容，返回 false
  // 如果本事务已经持有该数据行的锁，根据需要升级锁的类型
  // LAB 3 BEGIN
  auto &holders = row_locks_[{oid, rid.page_id_, rid.slot_id_}];
  LockType desired = lock_type;
  auto self = holders.find(xid);
  if (self != holders.end()) {
    // 例如先 SELECT FOR SHARE 再加行 X 锁，会升级为行级 X 锁。
    desired = Upgrade(self->second, lock_type);
  }

  for (const auto &[holder_xid, held_type] : holders) {
    if (holder_xid != xid && !Compatible(desired, held_type)) {
      return false;
    }
  }
  holders[xid] = desired;
  return true;
}

void LockManager::ReleaseLocks(xid_t xid) {
  // 释放事务 xid 持有的所有锁
  // LAB 3 BEGIN
  // 强两阶段锁只在 COMMIT/ROLLBACK 时调用本函数，因此释放后不再允许该事务加锁。
  for (auto table = table_locks_.begin(); table != table_locks_.end();) {
    table->second.erase(xid);
    if (table->second.empty()) {
      table = table_locks_.erase(table);
    } else {
      table++;
    }
  }

  for (auto row = row_locks_.begin(); row != row_locks_.end();) {
    row->second.erase(xid);
    if (row->second.empty()) {
      row = row_locks_.erase(row);
    } else {
      row++;
    }
  }
}

void LockManager::SetDeadLockType(DeadlockType deadlock_type) { deadlock_type_ = deadlock_type; }

bool LockManager::Compatible(LockType type_a, LockType type_b) const {
  // 判断锁是否相容
  // LAB 3 BEGIN
  // 多粒度锁矩阵：IS 可与除 X 外的所有意向/共享锁共存；
  // IX 只能与 IS/IX 共存；SIX 只与 IS 共存；X 与任何锁都不兼容。
  switch (type_a) {
    case LockType::IS:
      return type_b != LockType::X;
    case LockType::IX:
      return type_b == LockType::IS || type_b == LockType::IX;
    case LockType::S:
      return type_b == LockType::IS || type_b == LockType::S;
    case LockType::SIX:
      return type_b == LockType::IS;
    case LockType::X:
      return false;
  }
  return false;
}

LockType LockManager::Upgrade(LockType self, LockType other) const {
  // 升级锁类型
  // LAB 3 BEGIN
  if (self == other) {
    return self;
  }
  if (self == LockType::X || other == LockType::X) {
    return LockType::X;
  }
  if (self == LockType::SIX || other == LockType::SIX) {
    return LockType::SIX;
  }
  if ((self == LockType::S && other == LockType::IX) || (self == LockType::IX && other == LockType::S)) {
    // 既有整表读又有行级写，需要 SIX：允许其他 IS，但阻止其他表写者。
    return LockType::SIX;
  }
  if (self == LockType::IS) {
    return other;
  }
  if (other == LockType::IS) {
    return self;
  }
  return LockType::X;
}

}  // namespace huadb
