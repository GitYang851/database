#include "optimizer/optimizer.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "operators/expressions/expressions.h"
#include "operators/filter_operator.h"
#include "operators/nested_loop_join_operator.h"
#include "operators/orderby_operator.h"
#include "operators/projection_operator.h"
#include "operators/seqscan_operator.h"

namespace huadb {

namespace {

using ExpressionPtr = std::shared_ptr<OperatorExpression>;

ComparisonType InvertComparison(ComparisonType type) {
  // NOT 作用于比较谓词时，用相反比较符消除 NOT。
  switch (type) {
    case ComparisonType::EQUAL:
      return ComparisonType::NOT_EQUAL;
    case ComparisonType::NOT_EQUAL:
      return ComparisonType::EQUAL;
    case ComparisonType::LESS:
      return ComparisonType::GREATER_EQUAL;
    case ComparisonType::LESS_EQUAL:
      return ComparisonType::GREATER;
    case ComparisonType::GREATER:
      return ComparisonType::LESS_EQUAL;
    case ComparisonType::GREATER_EQUAL:
      return ComparisonType::LESS;
    default:
      return type;
  }
}

ComparisonType ReverseComparison(ComparisonType type) {
  // 交换比较符两侧时，< 与 >、<= 与 >= 必须对调，= 和 != 保持不变。
  switch (type) {
    case ComparisonType::LESS:
      return ComparisonType::GREATER;
    case ComparisonType::LESS_EQUAL:
      return ComparisonType::GREATER_EQUAL;
    case ComparisonType::GREATER:
      return ComparisonType::LESS;
    case ComparisonType::GREATER_EQUAL:
      return ComparisonType::LESS_EQUAL;
    default:
      return type;
  }
}

ExpressionPtr NegateNormalized(const ExpressionPtr &expr);

ExpressionPtr NormalizeExpression(const ExpressionPtr &expr) {
  if (!expr) {
    return nullptr;
  }
  switch (expr->GetExprType()) {
    case OperatorExpressionType::COMPARISON: {
      auto comparison = std::dynamic_pointer_cast<Comparison>(expr);
      auto left = NormalizeExpression(comparison->children_[0]);
      auto right = NormalizeExpression(comparison->children_[1]);
      auto type = comparison->GetComparisonType();
      if (left->GetExprType() == OperatorExpressionType::CONST &&
          right->GetExprType() == OperatorExpressionType::COLUMN_VALUE) {
        // 统一成“列在左、常量在右”，后续下推只需匹配一种形态。
        return std::make_shared<Comparison>(ReverseComparison(type), right, left);
      }
      return std::make_shared<Comparison>(type, left, right);
    }
    case OperatorExpressionType::LOGIC: {
      auto logic = std::dynamic_pointer_cast<Logic>(expr);
      if (logic->GetLogicType() == LogicType::NOT) {
        return NegateNormalized(NormalizeExpression(logic->children_[0]));
      }
      return std::make_shared<Logic>(logic->GetLogicType(), NormalizeExpression(logic->children_[0]),
                                     NormalizeExpression(logic->children_[1]));
    }
    default:
      return expr;
  }
}

ExpressionPtr NegateNormalized(const ExpressionPtr &expr) {
  if (expr->GetExprType() == OperatorExpressionType::COMPARISON) {
    auto comparison = std::dynamic_pointer_cast<Comparison>(expr);
    return std::make_shared<Comparison>(InvertComparison(comparison->GetComparisonType()),
                                        comparison->children_[0], comparison->children_[1]);
  }
  if (expr->GetExprType() == OperatorExpressionType::LOGIC) {
    auto logic = std::dynamic_pointer_cast<Logic>(expr);
    if (logic->GetLogicType() == LogicType::NOT) {
      return logic->children_[0];
    }
    // 德摩根律：NOT(A AND B) = NOT A OR NOT B，OR 的情况对称。
    auto opposite = logic->GetLogicType() == LogicType::AND ? LogicType::OR : LogicType::AND;
    return std::make_shared<Logic>(opposite, NegateNormalized(logic->children_[0]),
                                   NegateNormalized(logic->children_[1]));
  }
  return std::make_shared<Logic>(LogicType::NOT, expr);
}

void FlattenAnd(const ExpressionPtr &expr, std::vector<ExpressionPtr> &predicates) {
  if (expr && expr->GetExprType() == OperatorExpressionType::LOGIC) {
    auto logic = std::dynamic_pointer_cast<Logic>(expr);
    if (logic->GetLogicType() == LogicType::AND) {
      FlattenAnd(logic->children_[0], predicates);
      FlattenAnd(logic->children_[1], predicates);
      return;
    }
  }
  predicates.push_back(expr);
}

void CollectColumns(const ExpressionPtr &expr, std::vector<std::shared_ptr<ColumnValue>> &columns) {
  if (!expr) {
    return;
  }
  if (expr->GetExprType() == OperatorExpressionType::COLUMN_VALUE) {
    columns.push_back(std::dynamic_pointer_cast<ColumnValue>(expr));
    return;
  }
  for (const auto &child : expr->children_) {
    CollectColumns(child, columns);
  }
}

std::unordered_set<std::string> ReferencedTables(const ExpressionPtr &expr) {
  std::vector<std::shared_ptr<ColumnValue>> columns;
  CollectColumns(expr, columns);
  std::unordered_set<std::string> tables;
  for (const auto &column : columns) {
    auto dot = column->name_.find('.');
    if (dot != std::string::npos) {
      tables.insert(column->name_.substr(0, dot));
    }
  }
  return tables;
}

void CollectTables(const std::shared_ptr<Operator> &plan, std::unordered_set<std::string> &tables) {
  if (plan->GetType() == OperatorType::SEQSCAN) {
    auto scan = std::dynamic_pointer_cast<SeqScanOperator>(plan);
    tables.insert(scan->GetTableNameOrAlias());
    return;
  }
  for (const auto &child : plan->children_) {
    CollectTables(child, tables);
  }
}

ExpressionPtr RewriteForRecord(const ExpressionPtr &expr, const ColumnList &columns) {
  switch (expr->GetExprType()) {
    case OperatorExpressionType::COLUMN_VALUE: {
      auto column = std::dynamic_pointer_cast<ColumnValue>(expr);
      auto index = columns.TryGetColumnIndex(column->name_);
      if (!index.has_value()) {
        throw DbException("Cannot find column " + column->name_ + " in pushed-down filter");
      }
      // Filter 每次只看到一个算子的记录，因此使用该算子输出列中的局部下标。
      return std::make_shared<ColumnValue>(index.value(), expr->GetValueType(), expr->name_, expr->GetSize(), true);
    }
    case OperatorExpressionType::CONST:
      return std::make_shared<Const>(std::dynamic_pointer_cast<Const>(expr)->value_);
    case OperatorExpressionType::COMPARISON: {
      auto comparison = std::dynamic_pointer_cast<Comparison>(expr);
      return std::make_shared<Comparison>(comparison->GetComparisonType(),
                                          RewriteForRecord(comparison->children_[0], columns),
                                          RewriteForRecord(comparison->children_[1], columns));
    }
    case OperatorExpressionType::LOGIC: {
      auto logic = std::dynamic_pointer_cast<Logic>(expr);
      if (logic->GetLogicType() == LogicType::NOT) {
        return std::make_shared<Logic>(LogicType::NOT, RewriteForRecord(logic->children_[0], columns));
      }
      return std::make_shared<Logic>(logic->GetLogicType(), RewriteForRecord(logic->children_[0], columns),
                                     RewriteForRecord(logic->children_[1], columns));
    }
    case OperatorExpressionType::ARITHMETIC: {
      auto arithmetic = std::dynamic_pointer_cast<Arithmetic>(expr);
      return std::make_shared<Arithmetic>(arithmetic->GetArithmeticType(),
                                          RewriteForRecord(arithmetic->children_[0], columns),
                                          RewriteForRecord(arithmetic->children_[1], columns));
    }
    case OperatorExpressionType::TYPE_CAST: {
      auto cast = std::dynamic_pointer_cast<TypeCast>(expr);
      return std::make_shared<TypeCast>(cast->cast_type_, RewriteForRecord(cast->arg_, columns));
    }
    case OperatorExpressionType::NULL_TEST: {
      auto null_test = std::dynamic_pointer_cast<NullTest>(expr);
      return std::make_shared<NullTest>(null_test->is_null_, RewriteForRecord(null_test->arg_, columns));
    }
    case OperatorExpressionType::FUNC_CALL: {
      auto call = std::dynamic_pointer_cast<FuncCall>(expr);
      std::vector<ExpressionPtr> args;
      for (const auto &arg : call->args_) {
        args.push_back(RewriteForRecord(arg, columns));
      }
      return std::make_shared<FuncCall>(call->function_name_, std::move(args));
    }
    case OperatorExpressionType::LIST: {
      auto list = std::dynamic_pointer_cast<List>(expr);
      std::vector<ExpressionPtr> values;
      for (const auto &value : list->exprs_) {
        values.push_back(RewriteForRecord(value, columns));
      }
      return std::make_shared<List>(std::move(values));
    }
    default:
      return expr;
  }
}

ExpressionPtr RewriteForJoin(const ExpressionPtr &expr, const ColumnList &left_columns,
                             const ColumnList &right_columns) {
  switch (expr->GetExprType()) {
    case OperatorExpressionType::COLUMN_VALUE: {
      auto column = std::dynamic_pointer_cast<ColumnValue>(expr);
      auto left_index = left_columns.TryGetColumnIndex(column->name_);
      if (left_index.has_value()) {
        // EvaluateJoin 用 is_left 决定从拼接前的左记录还是右记录取值。
        return std::make_shared<ColumnValue>(left_index.value(), expr->GetValueType(), expr->name_, expr->GetSize(),
                                             true);
      }
      auto right_index = right_columns.TryGetColumnIndex(column->name_);
      if (right_index.has_value()) {
        return std::make_shared<ColumnValue>(right_index.value(), expr->GetValueType(), expr->name_, expr->GetSize(),
                                             false);
      }
      throw DbException("Cannot find column " + column->name_ + " in join condition");
    }
    case OperatorExpressionType::CONST:
      return std::make_shared<Const>(std::dynamic_pointer_cast<Const>(expr)->value_);
    case OperatorExpressionType::COMPARISON: {
      auto comparison = std::dynamic_pointer_cast<Comparison>(expr);
      return std::make_shared<Comparison>(comparison->GetComparisonType(),
                                          RewriteForJoin(comparison->children_[0], left_columns, right_columns),
                                          RewriteForJoin(comparison->children_[1], left_columns, right_columns));
    }
    case OperatorExpressionType::LOGIC: {
      auto logic = std::dynamic_pointer_cast<Logic>(expr);
      if (logic->GetLogicType() == LogicType::NOT) {
        return std::make_shared<Logic>(LogicType::NOT,
                                       RewriteForJoin(logic->children_[0], left_columns, right_columns));
      }
      return std::make_shared<Logic>(logic->GetLogicType(),
                                     RewriteForJoin(logic->children_[0], left_columns, right_columns),
                                     RewriteForJoin(logic->children_[1], left_columns, right_columns));
    }
    default:
      return expr;
  }
}

ExpressionPtr AndConditions(const ExpressionPtr &left, const ExpressionPtr &right) {
  if (!left) {
    return right;
  }
  if (!right) {
    return left;
  }
  auto is_true_const = [](const ExpressionPtr &expr) {
    if (expr->GetExprType() != OperatorExpressionType::CONST) {
      return false;
    }
    auto value = std::dynamic_pointer_cast<Const>(expr)->value_;
    return value.GetType() == Type::BOOL && value.GetValue<bool>();
  };
  // Const(true) AND p 直接化简为 p，避免计划树出现冗余 true 节点。
  if (is_true_const(left)) {
    return right;
  }
  if (is_true_const(right)) {
    return left;
  }
  return std::make_shared<Logic>(LogicType::AND, left, right);
}

std::shared_ptr<ColumnList> CopyColumns(const ColumnList &columns) {
  return std::make_shared<ColumnList>(columns.GetColumns());
}

std::shared_ptr<ColumnList> JoinColumns(const ColumnList &left, const ColumnList &right) {
  auto columns = std::make_shared<ColumnList>();
  for (const auto &column : left.GetColumns()) {
    columns->AddColumn(column);
  }
  for (const auto &column : right.GetColumns()) {
    columns->AddColumn(column);
  }
  return columns;
}

std::shared_ptr<Operator> ApplyFilters(std::shared_ptr<Operator> plan,
                                       const std::vector<ExpressionPtr> &predicates) {
  for (const auto &predicate : predicates) {
    auto columns = CopyColumns(plan->OutputColumns());
    plan = std::make_shared<FilterOperator>(columns, plan, RewriteForRecord(predicate, *columns));
  }
  return plan;
}

}  // namespace

Optimizer::Optimizer(Catalog &catalog, JoinOrderAlgorithm join_order_algorithm, bool enable_projection_pushdown)
    : catalog_(catalog),
      join_order_algorithm_(join_order_algorithm),
      enable_projection_pushdown_(enable_projection_pushdown) {}

std::shared_ptr<Operator> Optimizer::Optimize(std::shared_ptr<Operator> plan) {
  plan = SplitPredicates(plan);
  plan = PushDown(plan);
  plan = ReorderJoin(plan);
  return plan;
}

std::shared_ptr<Operator> Optimizer::SplitPredicates(std::shared_ptr<Operator> plan) {
  // 分解复合的选择谓词
  // 遍历查询计划树，判断每个节点是否为 Filter 节点
  // 判断 Filter 节点的谓词是否为逻辑表达式 (GetExprType() 是否为 OperatorExpressionType::LOGIC)
  // 以及逻辑表达式是否为 AND 类型 (GetLogicType() 是否为 LogicType::AND)
  // 如果是，将谓词的左右子表达式作为新的 Filter 节点添加到查询计划树中
  // LAB 5 BEGIN
  // 先递归处理子树，再规范化当前 Filter，保证整个计划树都不含原始 NOT 形态。
  for (auto &child : plan->children_) {
    child = SplitPredicates(std::move(child));
  }
  if (plan->GetType() != OperatorType::FILTER) {
    return plan;
  }

  auto filter = std::dynamic_pointer_cast<FilterOperator>(plan);
  std::vector<ExpressionPtr> predicates;
  // 只拆顶层 AND；OR 是后续无法继续拆分的最小逻辑单位。
  FlattenAnd(NormalizeExpression(filter->predicate_), predicates);
  auto result = filter->children_[0];
  for (const auto &predicate : predicates) {
    auto columns = CopyColumns(result->OutputColumns());
    result = std::make_shared<FilterOperator>(columns, result, predicate);
  }
  return result;
}

std::shared_ptr<Operator> Optimizer::PushDown(std::shared_ptr<Operator> plan) {
  return PushDownWithPredicates(std::move(plan), {});
}

std::shared_ptr<Operator> Optimizer::PushDownFilter(std::shared_ptr<Operator> plan) {
  // 将 plan 转为 FilterOperator 类型
  // 判断谓词（FilterOperator 的 predicate_ 字段）是否为 Comparison 类型，如果是，判断是否为 ColumnValue 和 ColumnValue
  // 的比较 若是，则该谓词为连接谓词；若不是，则该谓词为普通谓词
  // 可以将连接谓词和普通谓词存储到成员变量中，在遍历下层节点（SeqScan 和 NestedLoopJoin）时使用
  // 遍历结束后，根据谓词是否被成功下推（可以在 PushDownSeqScan 中记录），来决定 Filter
  // 节点是否还需在查询计划树种的原位置保留 若成功下推，则无需保留，通过 return plan->children_[0] 来删除节点
  // 否则，直接 return plan，保留节点
  // LAB 5 BEGIN
  return PushDownWithPredicates(std::move(plan), {});
}

std::shared_ptr<Operator> Optimizer::PushDownProjection(std::shared_ptr<Operator> plan) {
  // LAB 5 ADVANCED BEGIN
  return PushDownWithPredicates(std::move(plan), {});
}

std::shared_ptr<Operator> Optimizer::PushDownJoin(std::shared_ptr<Operator> plan) {
  // ColumnValue 的 name_ 字段为 "table_name.column_name" 的形式
  // 判断当前查询计划树的连接谓词是否使用当前 NestedLoopJoin 节点涉及到的列
  // 如果是，将连接谓词添加到当前的 NestedLoopJoin 节点的 join_condition_ 中
  // LAB 5 BEGIN
  return PushDownWithPredicates(std::move(plan), {});
}

std::shared_ptr<Operator> Optimizer::PushDownSeqScan(std::shared_ptr<Operator> plan) {
  // ColumnValue 的 name_ 字段为 "table_name.column_name" 的形式
  // 根据 table_name 与 SeqScanOperator 的 GetTableNameOrAlias 判断谓词是否匹配当前 SeqScan 节点的表
  // 如果匹配，在此扫描节点上方添加 Filter 节点，并将其作为返回值
  // LAB 5 BEGIN
  return PushDownWithPredicates(std::move(plan), {});
}

std::shared_ptr<Operator> Optimizer::PushDownWithPredicates(
    std::shared_ptr<Operator> plan, std::vector<ExpressionPtr> predicates) {
  if (plan->GetType() == OperatorType::FILTER) {
    // Filter 不改变列集合，把谓词加入待下推集合后直接移除该节点。
    auto filter = std::dynamic_pointer_cast<FilterOperator>(plan);
    predicates.push_back(filter->predicate_);
    return PushDownWithPredicates(filter->children_[0], std::move(predicates));
  }

  if (plan->GetType() == OperatorType::SEQSCAN) {
    // 到达数据源后，将仍属于该扫描的谓词重新逐层挂到 SeqScan 上方。
    return ApplyFilters(std::move(plan), predicates);
  }

  if (plan->GetType() == OperatorType::NESTEDLOOP) {
    auto join = std::dynamic_pointer_cast<NestedLoopJoinOperator>(plan);
    std::unordered_set<std::string> left_tables;
    std::unordered_set<std::string> right_tables;
    CollectTables(join->children_[0], left_tables);
    CollectTables(join->children_[1], right_tables);

    std::vector<ExpressionPtr> left_predicates;
    std::vector<ExpressionPtr> right_predicates;
    std::vector<ExpressionPtr> join_predicates;
    for (const auto &predicate : predicates) {
      const auto tables = ReferencedTables(predicate);
      // 谓词引用的表全部属于左/右子树就继续下推，否则由本连接计算。
      bool all_left = !tables.empty();
      bool all_right = !tables.empty();
      for (const auto &table : tables) {
        all_left = all_left && left_tables.count(table) > 0;
        all_right = all_right && right_tables.count(table) > 0;
      }
      if (all_left) {
        left_predicates.push_back(predicate);
      } else if (all_right) {
        right_predicates.push_back(predicate);
      } else {
        join_predicates.push_back(predicate);
      }
    }

    join->children_[0] = PushDownWithPredicates(join->children_[0], std::move(left_predicates));
    join->children_[1] = PushDownWithPredicates(join->children_[1], std::move(right_predicates));
    // 子树重写完成后再确定连接条件，保证 ColumnValue 使用最终的局部下标。
    ExpressionPtr condition =
        RewriteForJoin(join->join_condition_, join->children_[0]->OutputColumns(), join->children_[1]->OutputColumns());
    for (const auto &predicate : join_predicates) {
      condition = AndConditions(
          condition, RewriteForJoin(predicate, join->children_[0]->OutputColumns(), join->children_[1]->OutputColumns()));
    }
    join->join_condition_ = condition;
    join->column_list_ = JoinColumns(join->children_[0]->OutputColumns(), join->children_[1]->OutputColumns());
    return join;
  }

  if (plan->children_.size() == 1) {
    // Projection/OrderBy/Limit 等单子树算子不拥有谓词，继续向下透传。
    plan->children_[0] = PushDownWithPredicates(plan->children_[0], std::move(predicates));
    return plan;
  }

  for (auto &child : plan->children_) {
    child = PushDownWithPredicates(std::move(child), {});
  }
  return ApplyFilters(std::move(plan), predicates);
}

namespace {

struct ReorderPredicate {
  ExpressionPtr expression;
  std::unordered_set<std::string> tables;
};

struct ReorderTable {
  std::string alias;
  std::string table_name;
  std::shared_ptr<Operator> leaf;
  uint32_t cardinality = 1;
};

void CollectJoinTree(const std::shared_ptr<Operator> &plan, std::vector<std::shared_ptr<Operator>> &leaves,
                     std::vector<ExpressionPtr> &predicates) {
  if (plan->GetType() == OperatorType::NESTEDLOOP) {
    auto join = std::dynamic_pointer_cast<NestedLoopJoinOperator>(plan);
    for (const auto &child : join->children_) {
      CollectJoinTree(child, leaves, predicates);
    }
    FlattenAnd(join->join_condition_, predicates);
    return;
  }
  leaves.push_back(plan);
}

std::optional<std::string> SingleTableName(const std::shared_ptr<Operator> &plan) {
  std::unordered_set<std::string> tables;
  CollectTables(plan, tables);
  if (tables.size() != 1) {
    return std::nullopt;
  }
  return *tables.begin();
}

std::optional<std::string> SingleBaseTableName(const std::shared_ptr<Operator> &plan) {
  if (plan->GetType() == OperatorType::SEQSCAN) {
    return std::dynamic_pointer_cast<SeqScanOperator>(plan)->GetTableName();
  }
  if (plan->children_.size() == 1) {
    return SingleBaseTableName(plan->children_[0]);
  }
  return std::nullopt;
}

std::string BareColumnName(const std::string &name) {
  auto dot = name.find('.');
  return dot == std::string::npos ? name : name.substr(dot + 1);
}

std::string ColumnTableName(const std::string &name) {
  auto dot = name.find('.');
  return dot == std::string::npos ? std::string() : name.substr(0, dot);
}

uint32_t DistinctFor(Catalog &catalog, const std::unordered_map<std::string, ReorderTable> &tables,
                     const std::string &alias, const std::string &column_name) {
  auto table = tables.find(alias);
  if (table == tables.end()) {
    return 1;
  }
  auto distinct = catalog.GetDistinct(table->second.table_name, BareColumnName(column_name));
  return distinct == INVALID_DISTINCT ? 1 : std::max<uint32_t>(1, distinct);
}

std::shared_ptr<Operator> BuildGreedyJoin(const std::vector<std::shared_ptr<Operator>> &leaves,
                                         const std::vector<ExpressionPtr> &conditions, Catalog &catalog) {
  if (leaves.size() < 2) {
    return nullptr;
  }

  std::vector<std::string> table_order;
  std::unordered_map<std::string, ReorderTable> tables;
  for (const auto &leaf : leaves) {
    auto alias = SingleTableName(leaf);
    auto table_name = SingleBaseTableName(leaf);
    if (!alias.has_value() || !table_name.has_value()) {
      return nullptr;
    }
    auto cardinality = catalog.GetCardinality(table_name.value());
    if (cardinality == INVALID_CARDINALITY) {
      cardinality = 1;
    }
    table_order.push_back(alias.value());
    tables[alias.value()] = {alias.value(), table_name.value(), leaf, std::max<uint32_t>(1, cardinality)};
  }

  std::vector<ReorderPredicate> predicates;
  for (const auto &condition : conditions) {
    auto referenced = ReferencedTables(condition);
    if (referenced.size() >= 2) {
      predicates.push_back({condition, std::move(referenced)});
    }
  }
  if (predicates.empty()) {
    return nullptr;
  }

  // 贪心起点选择连接图中的高连接度表，减少后续出现无连接候选的情况。
  std::unordered_map<std::string, size_t> degree;
  for (const auto &predicate : predicates) {
    for (const auto &table : predicate.tables) {
      degree[table]++;
    }
  }

  std::string first_table;
  size_t max_degree = 0;
  for (const auto &table : table_order) {
    if (degree[table] > max_degree) {
      max_degree = degree[table];
      first_table = table;
    }
  }
  if (first_table.empty()) {
    return nullptr;
  }

  std::unordered_set<std::string> selected{first_table};
  auto current = tables[first_table].leaf;
  double current_size = tables[first_table].cardinality;

  while (selected.size() < table_order.size()) {
    std::string best_table;
    double best_size = std::numeric_limits<double>::infinity();
    std::vector<ExpressionPtr> best_connections;

    for (const auto &candidate_name : table_order) {
      if (selected.count(candidate_name) > 0) {
        continue;
      }
      std::vector<ExpressionPtr> connections;
      for (const auto &predicate : predicates) {
        if (predicate.tables.count(candidate_name) == 0) {
          continue;
        }
        bool connects = false;
        bool valid = true;
        for (const auto &table : predicate.tables) {
          if (table == candidate_name) {
            continue;
          }
          if (selected.count(table) > 0) {
            connects = true;
          } else {
            valid = false;
          }
        }
        if (connects && valid) {
          connections.push_back(predicate.expression);
        }
      }

      // 在独立性假设下，等值连接结果大小约为 |R|*|S|/max(V(R,k),V(S,k))。
      // 每一条跨当前集合与候选表的谓词继续缩小估计值。
      double size = current_size * tables[candidate_name].cardinality;
      for (const auto &connection : connections) {
        std::vector<std::shared_ptr<ColumnValue>> columns;
        CollectColumns(connection, columns);
        std::shared_ptr<ColumnValue> candidate_column;
        std::shared_ptr<ColumnValue> selected_column;
        for (const auto &column : columns) {
          if (ColumnTableName(column->name_) == candidate_name) {
            candidate_column = column;
          } else if (selected.count(ColumnTableName(column->name_)) > 0) {
            selected_column = column;
          }
        }
        if (candidate_column && selected_column) {
          const auto candidate_distinct =
              DistinctFor(catalog, tables, candidate_name, candidate_column->name_);
          const auto selected_distinct = DistinctFor(catalog, tables, ColumnTableName(selected_column->name_),
                                                     selected_column->name_);
          size /= std::max(candidate_distinct, selected_distinct);
        }
      }
      if (!connections.empty() && size < best_size) {
        best_size = size;
        best_table = candidate_name;
        best_connections = std::move(connections);
      }
    }

    if (best_table.empty()) {
      for (const auto &candidate_name : table_order) {
        if (selected.count(candidate_name) == 0) {
          best_table = candidate_name;
          best_size = current_size * tables[candidate_name].cardinality;
          break;
        }
      }
    }

    auto right = tables[best_table].leaf;
    // 新表总是作为右子树接入当前连接结果，形成确定性的左深计划树。
    ExpressionPtr condition = std::make_shared<Const>(Value(true));
    for (const auto &connection : best_connections) {
      condition = AndConditions(
          condition, RewriteForJoin(connection, current->OutputColumns(), right->OutputColumns()));
    }
    auto columns = JoinColumns(current->OutputColumns(), right->OutputColumns());
    current = std::make_shared<NestedLoopJoinOperator>(std::move(columns), current, right, condition);
    current_size = best_size;
    selected.insert(best_table);
  }
  return current;
}

}  // namespace

std::shared_ptr<Operator> Optimizer::ReorderJoin(std::shared_ptr<Operator> plan) {
  // 通过 catalog_.GetCardinality 和 catalog_.GetDistinct 从系统表中读取表和列的元信息
  // 可根据 join_order_algorithm_ 变量的值选择不同的连接顺序选择算法，默认为 None，表示不进行连接顺序优化
  // LAB 5 BEGIN
  if (join_order_algorithm_ == JoinOrderAlgorithm::NONE) {
    return plan;
  }
  if (plan->GetType() == OperatorType::NESTEDLOOP) {
    // 收集整棵连接子树的所有基表叶子和连接谓词，再统一重建连接顺序。
    std::vector<std::shared_ptr<Operator>> leaves;
    std::vector<ExpressionPtr> conditions;
    CollectJoinTree(plan, leaves, conditions);
    auto reordered = BuildGreedyJoin(leaves, conditions, catalog_);
    if (reordered != nullptr) {
      return reordered;
    }
  }

  if (plan->GetType() == OperatorType::PROJECTION) {
    auto projection = std::dynamic_pointer_cast<ProjectionOperator>(plan);
    projection->children_[0] = ReorderJoin(projection->children_[0]);
    // 连接重排改变宽记录列顺序，必须按列名重新计算 Projection 的局部下标。
    for (auto &expr : projection->exprs_) {
      expr = RewriteForRecord(expr, projection->children_[0]->OutputColumns());
    }
    return projection;
  }

  if (plan->GetType() == OperatorType::FILTER) {
    auto filter = std::dynamic_pointer_cast<FilterOperator>(plan);
    filter->children_[0] = ReorderJoin(filter->children_[0]);
    filter->predicate_ = RewriteForRecord(filter->predicate_, filter->children_[0]->OutputColumns());
    filter->column_list_ = CopyColumns(filter->children_[0]->OutputColumns());
    return filter;
  }

  if (plan->GetType() == OperatorType::ORDERBY) {
    auto order_by = std::dynamic_pointer_cast<OrderByOperator>(plan);
    order_by->children_[0] = ReorderJoin(order_by->children_[0]);
    for (auto &[type, expr] : order_by->order_bys_) {
      (void)type;
      expr = RewriteForRecord(expr, order_by->children_[0]->OutputColumns());
    }
    order_by->column_list_ = CopyColumns(order_by->children_[0]->OutputColumns());
    return order_by;
  }

  if (plan->GetType() == OperatorType::LIMIT || plan->GetType() == OperatorType::LOCK_ROWS) {
    plan->children_[0] = ReorderJoin(plan->children_[0]);
    plan->column_list_ = CopyColumns(plan->children_[0]->OutputColumns());
    return plan;
  }

  for (auto &child : plan->children_) {
    child = ReorderJoin(child);
  }
  return plan;
}

}  // namespace huadb
