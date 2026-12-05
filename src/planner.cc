#include <algorithm>
#include <set>
#include <sstream>
#include <stdexcept>

#include "lh/plan.h"

namespace lh {

static PlanPtr Node(NodeKind kind) {
  auto n = std::make_shared<PlanNode>();
  n->kind = kind;
  return n;
}

std::string PlanNode::Explain(int indent) const {
  std::ostringstream os;
  os << std::string(indent * 2, ' ');
  switch (kind) {
    case NodeKind::Scan: {
      os << "Scan " << table;
      if (version) os << " @v" << *version;
      os << " [";
      for (size_t i = 0; i < columns.size(); ++i) os << (i ? ", " : "") << columns[i];
      os << "]";
      for (const auto& p : pushed) os << " filter " << p->ToString();
      break;
    }
    case NodeKind::Filter: os << "Filter " << predicate->ToString(); break;
    case NodeKind::Project:
      os << "Project";
      for (const auto& it : items) os << " " << it.alias;
      break;
    case NodeKind::HashJoin: os << "HashJoin " << left_key << " = " << right_key; break;
    case NodeKind::Aggregate:
      os << "Aggregate by [";
      for (size_t i = 0; i < group_by.size(); ++i) os << (i ? ", " : "") << group_by[i];
      os << "]";
      for (const auto& it : items)
        if (it.expr->HasAggregate()) os << " " << it.expr->ToString();
      break;
    case NodeKind::Sort:
      os << "Sort";
      for (const auto& o : order_by) os << " " << o.column << (o.desc ? " desc" : "");
      break;
    case NodeKind::Limit: os << "Limit " << limit; break;
  }
  os << "\n";
  for (const auto& c : children) os << c->Explain(indent + 1);
  return os.str();
}

Schema OutputSchema(const PlanNode& n, const SchemaLookup& schemas) {
  switch (n.kind) {
    case NodeKind::Scan: {
      Schema full = schemas(n.table, n.version);
      if (n.columns.empty()) return full;
      Schema out;
      for (const auto& c : n.columns) {
        int i = FieldIndex(full, c);
        if (i < 0) throw std::runtime_error("table " + n.table + " has no column " + c);
        out.push_back(full[i]);
      }
      return out;
    }
    case NodeKind::HashJoin: {
      Schema l = OutputSchema(*n.children[0], schemas), r = OutputSchema(*n.children[1], schemas);
      l.insert(l.end(), r.begin(), r.end());
      return l;
    }
    case NodeKind::Project: {
      Schema in = OutputSchema(*n.children[0], schemas), out;
      for (const auto& it : n.items) out.push_back({it.alias, ResultType(*it.expr, in)});
      return out;
    }
    case NodeKind::Aggregate: {
      Schema in = OutputSchema(*n.children[0], schemas), out;
      for (const auto& g : n.group_by) out.push_back(in[FieldIndex(in, g)]);
      for (const auto& it : n.items)
        if (it.expr->HasAggregate()) out.push_back({it.alias, ResultType(*it.expr, in)});
      return out;
    }
    default:
      return OutputSchema(*n.children[0], schemas);
  }
}

PlanPtr BuildPlan(const SelectStmt& st, const SchemaLookup& schemas) {
  auto scan = Node(NodeKind::Scan);
  scan->table = st.from;
  scan->version = st.as_of_version;
  PlanPtr root = scan;

  for (const auto& j : st.joins) {
    auto right = Node(NodeKind::Scan);
    right->table = j.table;
    auto join = Node(NodeKind::HashJoin);
    join->children = {root, right};
    // Accept keys in either order: the left key must come from the left subtree.
    Schema left_schema = OutputSchema(*root, schemas);
    bool in_order = FieldIndex(left_schema, j.left_key) >= 0;
    join->left_key = in_order ? j.left_key : j.right_key;
    join->right_key = in_order ? j.right_key : j.left_key;
    root = join;
  }

  if (st.where) {
    auto f = Node(NodeKind::Filter);
    f->predicate = st.where;
    f->children = {root};
    root = f;
  }

  bool has_agg = !st.group_by.empty() ||
                 std::any_of(st.items.begin(), st.items.end(),
                             [](const SelectItem& it) { return it.expr->HasAggregate(); });
  if (has_agg) {
    auto agg = Node(NodeKind::Aggregate);
    agg->group_by = st.group_by;
    agg->items = st.items;
    agg->children = {root};
    root = agg;
    // Re-order and rename to match the SELECT list.
    auto proj = Node(NodeKind::Project);
    for (const auto& it : st.items) {
      // Group columns keep their own name; aggregates are exposed under their alias.
      std::string src = it.expr->kind == ExprKind::Column ? it.expr->name : it.alias;
      proj->items.push_back({ColRef(src), it.alias});
    }
    proj->children = {root};
    root = proj;
  } else if (!st.star) {
    auto proj = Node(NodeKind::Project);
    proj->items = st.items;
    proj->children = {root};
    root = proj;
  }

  if (!st.order_by.empty()) {
    auto sort = Node(NodeKind::Sort);
    sort->order_by = st.order_by;
    sort->children = {root};
    root = sort;
  }
  if (st.limit >= 0) {
    auto lim = Node(NodeKind::Limit);
    lim->limit = st.limit;
    lim->children = {root};
    root = lim;
  }
  return root;
}

// ---------- predicate pushdown ----------

static std::set<std::string> NamesOf(const Schema& s) {
  std::set<std::string> out;
  for (const auto& f : s) out.insert(f.name);
  return out;
}

static bool Covers(const std::set<std::string>& have, const std::set<std::string>& need) {
  return std::includes(have.begin(), have.end(), need.begin(), need.end());
}

// Pushes `terms` as far down as they can go. Terms that cannot move stay in a Filter
// placed directly above `node`.
static PlanPtr Push(PlanPtr node, std::vector<ExprPtr> terms, const SchemaLookup& schemas) {
  switch (node->kind) {
    case NodeKind::Filter: {
      SplitConjuncts(node->predicate, terms);
      return Push(node->children[0], std::move(terms), schemas);
    }
    case NodeKind::Scan: {
      for (auto& t : terms) node->pushed.push_back(t);
      return node;
    }
    case NodeKind::HashJoin: {
      auto left_cols = NamesOf(OutputSchema(*node->children[0], schemas));
      auto right_cols = NamesOf(OutputSchema(*node->children[1], schemas));
      std::vector<ExprPtr> to_left, to_right, stay;
      for (auto& t : terms) {
        std::set<std::string> used;
        t->CollectColumns(used);
        if (Covers(left_cols, used)) to_left.push_back(t);
        else if (Covers(right_cols, used)) to_right.push_back(t);
        else stay.push_back(t);
      }
      node->children[0] = Push(node->children[0], to_left, schemas);
      node->children[1] = Push(node->children[1], to_right, schemas);
      if (stay.empty()) return node;
      auto f = Node(NodeKind::Filter);
      f->predicate = JoinConjuncts(stay);
      f->children = {node};
      return f;
    }
    default: {
      // Aggregates, projections, sorts and limits change what rows exist or what
      // columns are called, so only push through the child and keep terms here.
      node->children[0] = Push(node->children[0], {}, schemas);
      if (terms.empty()) return node;
      auto f = Node(NodeKind::Filter);
      f->predicate = JoinConjuncts(terms);
      f->children = {node};
      return f;
    }
  }
}

// ---------- column pruning ----------

static void Prune(const PlanPtr& node, std::set<std::string> needed, const SchemaLookup& schemas) {
  switch (node->kind) {
    case NodeKind::Scan: {
      for (const auto& p : node->pushed) p->CollectColumns(needed);
      Schema full = schemas(node->table, node->version);
      node->columns.clear();
      for (const auto& f : full)
        if (needed.count(f.name)) node->columns.push_back(f.name);
      if (node->columns.empty() && !full.empty()) node->columns.push_back(full[0].name);
      return;
    }
    case NodeKind::Filter:
      node->predicate->CollectColumns(needed);
      break;
    case NodeKind::Project:
    case NodeKind::Aggregate:
      needed.clear();
      for (const auto& it : node->items) it.expr->CollectColumns(needed);
      for (const auto& g : node->group_by) needed.insert(g);
      break;
    case NodeKind::Sort:
      for (const auto& o : node->order_by) needed.insert(o.column);
      break;
    case NodeKind::HashJoin:
      needed.insert(node->left_key);
      needed.insert(node->right_key);
      break;
    case NodeKind::Limit:
      break;
  }
  for (const auto& c : node->children) Prune(c, needed, schemas);
}

PlanPtr Optimize(PlanPtr plan, const SchemaLookup& schemas) {
  plan = Push(plan, {}, schemas);
  std::set<std::string> all;
  for (const auto& f : OutputSchema(*plan, schemas)) all.insert(f.name);
  Prune(plan, all, schemas);
  return plan;
}

}  // namespace lh
