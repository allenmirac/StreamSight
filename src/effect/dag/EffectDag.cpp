// EffectDag.cpp
// DAG construction, validation and topology planning.

#include "EffectDag.h"

#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>

#include "TimeExpr.h"

namespace streamsight::effect {

const char* BuildErrorCodeName(BuildError::Code code) {
  switch (code) {
    case BuildError::Code::None:
      return "none";
    case BuildError::Code::DuplicateNodeId:
      return "duplicate_node_id";
    case BuildError::Code::DuplicateProducer:
      return "duplicate_producer";
    case BuildError::Code::MissingProducer:
      return "missing_producer";
    case BuildError::Code::UnknownNode:
      return "unknown_node";
    case BuildError::Code::InvalidEdge:
      return "invalid_edge";
    case BuildError::Code::StrictEdgeNotInline:
      return "strict_edge_not_inline";
    case BuildError::Code::FrameEdgeNotInline:
      return "frame_edge_not_inline";
    case BuildError::Code::AsyncWriteNode:
      return "async_write_node";
    case BuildError::Code::MissingResultKey:
      return "missing_result_key";
    case BuildError::Code::Cycle:
      return "cycle";
    case BuildError::Code::EmptyGraph:
      return "empty_graph";
    case BuildError::Code::InvalidNode:
      return "invalid_node";
    case BuildError::Code::InvalidTimeExpr:
      return "invalid_time_expr";
    case BuildError::Code::UnsupportedFormat:
      return "unsupported_format";
  }
  return "unknown";
}

const char* EdgeKindName(EdgeKind kind) {
  switch (kind) {
    case EdgeKind::StrictResult:
      return "strict";
    case EdgeKind::LatestResult:
      return "latest";
    case EdgeKind::Frame:
      return "frame";
  }
  return "latest";
}

bool ParseEdgeKind(const std::string& name, EdgeKind* out) {
  if (name == "strict" || name == "strict_result") {
    *out = EdgeKind::StrictResult;
    return true;
  }
  if (name == "latest" || name == "latest_result" || name.empty()) {
    *out = EdgeKind::LatestResult;
    return true;
  }
  if (name == "frame") {
    *out = EdgeKind::Frame;
    return true;
  }
  return false;
}

bool ParseNodeExecution(const std::string& name, NodeExecution* out) {
  if (name == "inline") {
    *out = NodeExecution::Inline;
    return true;
  }
  if (name == "async") {
    *out = NodeExecution::Async;
    return true;
  }
  if (name == "dedicated") {
    *out = NodeExecution::Dedicated;
    return true;
  }
  return false;
}

const char* NodeExecutionName(NodeExecution execution) {
  switch (execution) {
    case NodeExecution::Inline:
      return "inline";
    case NodeExecution::Async:
      return "async";
    case NodeExecution::Dedicated:
      return "dedicated";
  }
  return "inline";
}

const char* InputPolicyName(InputPolicy policy) {
  switch (policy) {
    case InputPolicy::Wait:
      return "wait";
    case InputPolicy::DropLate:
      return "drop_late";
    case InputPolicy::FreezeLast:
      return "freeze_last";
    case InputPolicy::BestEffort:
      return "best_effort";
    case InputPolicy::Latest:
      return "latest";
  }
  return "latest";
}

bool ParseInputPolicy(const std::string& name, InputPolicy* out) {
  if (name == "wait") {
    *out = InputPolicy::Wait;
    return true;
  }
  if (name == "drop_late" || name == "droplate") {
    *out = InputPolicy::DropLate;
    return true;
  }
  if (name == "freeze_last" || name == "freezelast") {
    *out = InputPolicy::FreezeLast;
    return true;
  }
  if (name == "best_effort" || name == "besteffort") {
    *out = InputPolicy::BestEffort;
    return true;
  }
  if (name == "latest" || name.empty()) {
    *out = InputPolicy::Latest;
    return true;
  }
  return false;
}

EffectDagBuilder& EffectDagBuilder::AddNode(DagNode node) {
  nodes_.push_back(std::move(node));
  return *this;
}

EffectDagBuilder& EffectDagBuilder::AddEdge(DagEdge edge) {
  edges_.push_back(std::move(edge));
  return *this;
}

EffectDagBuilder& EffectDagBuilder::AddExternalInput(const std::string& key) {
  external_inputs_.insert(key);
  return *this;
}

EffectDagBuilder& EffectDagBuilder::SetBudget(const EffectBudget& budget) {
  budget_ = budget;
  return *this;
}

namespace {

BuildError MakeError(BuildError::Code code, std::string message,
                    std::string node_id = "") {
  BuildError err;
  err.code = code;
  err.message = std::move(message);
  err.node_id = std::move(node_id);
  return err;
}

}  // namespace

bool EffectDagBuilder::Build(uint64_t generation,
                             std::shared_ptr<EffectDag>* out,
                             BuildError* err) const {
  // ── 1. Filter disabled nodes. Disabled plugins stay in the registry /
  //       config directory but are not part of the execution graph.
  std::vector<DagNode> nodes;
  for (const auto& n : nodes_) {
    if (n.enabled) nodes.push_back(n);
  }
  if (nodes.empty()) {
    if (err) *err = MakeError(BuildError::Code::EmptyGraph,
                              "effect DAG has no enabled nodes");
    return false;
  }

  // ── 2. Unique node ids and non-null plugins.
  std::unordered_map<std::string, size_t> id_to_index;
  for (size_t i = 0; i < nodes.size(); ++i) {
    const DagNode& n = nodes[i];
    if (n.id.empty()) {
      if (err) *err = MakeError(BuildError::Code::InvalidNode,
                                "node id is empty");
      return false;
    }
    if (!id_to_index.emplace(n.id, i).second) {
      if (err) {
        *err = MakeError(BuildError::Code::DuplicateNodeId,
                         "duplicate node id: " + n.id, n.id);
      }
      return false;
    }
    if (!n.plugin) {
      if (err) {
        *err = MakeError(BuildError::Code::InvalidNode,
                         "node has no plugin instance: " + n.id, n.id);
      }
      return false;
    }
    // Async frame writers are only allowed when the plugin can apply a
    // cached result inline (analysis -> overlay pattern).
    if (n.execution != NodeExecution::Inline && n.desc.modifies_frame &&
        !n.desc.supports_apply_result) {
      if (err) {
        *err = MakeError(
            BuildError::Code::AsyncWriteNode,
            "frame-writing node must be inline unless it supports "
            "ApplyResult: " +
                n.id,
            n.id);
      }
      return false;
    }
  }

  // ── 2b. Time expressions are validated at build time, never at runtime.
  for (const auto& n : nodes) {
    TimeExpr expr;
    std::string texpr_error;
    if (!TimeExpr::Parse(n.enable_expr, &expr, &texpr_error)) {
      if (err) {
        *err = MakeError(BuildError::Code::InvalidTimeExpr, texpr_error, n.id);
      }
      return false;
    }
  }

  // ── 3. Global unique producers + consume resolution.
  std::unordered_map<std::string, std::string> producers;  // key -> node id
  for (const auto& n : nodes) {
    for (const auto& key : n.produces) {
      if (key.empty()) {
        if (err) {
          *err = MakeError(BuildError::Code::MissingResultKey,
                           "node produces an empty result key: " + n.id, n.id);
        }
        return false;
      }
      auto inserted = producers.emplace(key, n.id);
      if (!inserted.second) {
        if (err) {
          *err = MakeError(BuildError::Code::DuplicateProducer,
                           "result key '" + key + "' produced by both '" +
                               inserted.first->second + "' and '" + n.id + "'",
                           n.id);
        }
        return false;
      }
    }
  }
  for (const auto& n : nodes) {
    for (const auto& key : n.consumes) {
      if (producers.find(key) == producers.end() &&
          external_inputs_.find(key) == external_inputs_.end()) {
        if (err) {
          *err = MakeError(BuildError::Code::MissingProducer,
                           "result key '" + key + "' consumed by '" + n.id +
                               "' has no producer",
                           n.id);
        }
        return false;
      }
    }
  }

  // ── 4. Validate explicit edges and add implicit edges for consumed keys.
  std::vector<DagEdge> edges;
  edges.reserve(edges_.size() + nodes.size());
  auto has_edge = [&](const std::string& from, const std::string& to,
                      EdgeKind kind, const std::string& key) {
    for (const auto& e : edges) {
      if (e.from == from && e.to == to && e.kind == kind &&
          e.result_key == key) {
        return true;
      }
    }
    return false;
  };
  for (auto e : edges_) {
    auto from_it = id_to_index.find(e.from);
    auto to_it = id_to_index.find(e.to);
    if (from_it == id_to_index.end() || to_it == id_to_index.end()) {
      if (err) {
        *err = MakeError(BuildError::Code::UnknownNode,
                         "edge references unknown node: " + e.from + " -> " +
                             e.to,
                         from_it == id_to_index.end() ? e.from : e.to);
      }
      return false;
    }
    if (e.from == e.to) {
      if (err) {
        *err = MakeError(BuildError::Code::Cycle,
                         "self edge on node: " + e.from, e.from);
      }
      return false;
    }
    const DagNode& from = nodes[from_it->second];
    const DagNode& to = nodes[to_it->second];

    if (e.kind == EdgeKind::StrictResult) {
      if (from.execution != NodeExecution::Inline ||
          to.execution != NodeExecution::Inline) {
        if (err) {
          *err = MakeError(BuildError::Code::StrictEdgeNotInline,
                           "strict edge requires inline endpoints: " + e.from +
                               " -> " + e.to,
                           e.to);
        }
        return false;
      }
      if (e.result_key.empty()) {
        if (from.produces.size() == 1) {
          e.result_key = from.produces[0];
        } else {
          if (err) {
            *err = MakeError(BuildError::Code::MissingResultKey,
                             "strict edge needs result_key when producer has "
                             "multiple outputs: " +
                                 e.from,
                             e.from);
          }
          return false;
        }
      }
      if (std::find(from.produces.begin(), from.produces.end(),
                    e.result_key) == from.produces.end()) {
        if (err) {
          *err = MakeError(BuildError::Code::InvalidEdge,
                           "strict edge result_key '" + e.result_key +
                               "' is not produced by '" + e.from + "'",
                           e.from);
        }
        return false;
      }
    } else if (e.kind == EdgeKind::Frame) {
      if (!from.desc.modifies_frame ||
          from.execution != NodeExecution::Inline) {
        if (err) {
          *err = MakeError(
              BuildError::Code::FrameEdgeNotInline,
              "frame edge source must be an inline frame writer: " + e.from,
              e.from);
        }
        return false;
      }
      if (to.desc.modifies_frame && to.execution != NodeExecution::Inline) {
        if (err) {
          *err = MakeError(
              BuildError::Code::FrameEdgeNotInline,
              "frame edge target must not be an async frame writer: " + e.to,
              e.to);
        }
        return false;
      }
    }
    edges.push_back(std::move(e));
  }

  // Implicit latest edges for consumed keys that have no explicit edge.
  for (const auto& n : nodes) {
    for (const auto& key : n.consumes) {
      auto p = producers.find(key);
      if (p == producers.end()) continue;  // external input
      if (p->second == n.id) continue;     // self-consume is a cycle; Kahn
                                           // will catch it if edges exist
      if (!has_edge(p->second, n.id, EdgeKind::LatestResult, key) &&
          !has_edge(p->second, n.id, EdgeKind::StrictResult, key) &&
          !has_edge(p->second, n.id, EdgeKind::Frame, key)) {
        DagEdge e;
        e.from = p->second;
        e.to = n.id;
        e.kind = EdgeKind::LatestResult;
        e.result_key = key;
        edges.push_back(std::move(e));
      }
    }
  }

  // ── 5. Kahn topological sort with (priority, id) tie-break.
  std::unordered_map<std::string, int> indegree;
  std::unordered_map<std::string, std::vector<size_t>> outgoing;
  for (const auto& n : nodes) indegree[n.id] = 0;
  for (size_t i = 0; i < edges.size(); ++i) {
    indegree[edges[i].to]++;
    outgoing[edges[i].from].push_back(i);
  }

  auto cmp = [&](const std::string& a, const std::string& b) {
    const DagNode& na = nodes[id_to_index.at(a)];
    const DagNode& nb = nodes[id_to_index.at(b)];
    if (na.priority != nb.priority) return na.priority > nb.priority;
    return na.id > nb.id;
  };
  std::priority_queue<std::string, std::vector<std::string>, decltype(cmp)>
      ready(cmp);
  for (const auto& kv : indegree) {
    if (kv.second == 0) ready.push(kv.first);
  }

  std::vector<size_t> topo_indices;
  topo_indices.reserve(nodes.size());
  while (!ready.empty()) {
    std::string id = ready.top();
    ready.pop();
    topo_indices.push_back(id_to_index.at(id));
    for (size_t edge_idx : outgoing[id]) {
      const std::string& to = edges[edge_idx].to;
      if (--indegree[to] == 0) ready.push(to);
    }
  }
  if (topo_indices.size() != nodes.size()) {
    // Report the first node that could not be ordered.
    std::string stuck;
    for (const auto& n : nodes) {
      if (indegree[n.id] > 0) {
        stuck = n.id;
        break;
      }
    }
    if (err) {
      *err = MakeError(BuildError::Code::Cycle,
                       "effect DAG contains a cycle" +
                           (stuck.empty() ? std::string() : " at " + stuck),
                       stuck);
    }
    return false;
  }

  // ── 6. Assemble the plan in topological order.
  auto dag = std::make_shared<EffectDag>();
  dag->generation = generation;
  dag->budget = budget_;
  dag->nodes.reserve(nodes.size());
  std::unordered_map<std::string, size_t> new_index;
  for (size_t i = 0; i < topo_indices.size(); ++i) {
    new_index[nodes[topo_indices[i]].id] = i;
    dag->nodes.push_back(nodes[topo_indices[i]]);
  }

  // ── 7. Execution subsets.
  for (size_t i = 0; i < dag->nodes.size(); ++i) {
    const DagNode& n = dag->nodes[i];
    if (n.execution == NodeExecution::Inline) {
      dag->inline_order.push_back(i);
    } else {
      dag->async_order.push_back(i);
    }
  }

  // ── 8. Runtime links, source injection points and sink pull points.
  // Every Frame edge becomes a frame link. Result edges become result
  // links. Nodes without an incoming Frame link are fed by an external
  // source link; nodes without an outgoing Frame link are terminal pull
  // points.
  std::vector<bool> has_frame_in(dag->nodes.size(), false);
  std::vector<bool> has_frame_out(dag->nodes.size(), false);
  int link_seq = 0;
  for (const auto& e : edges) {
    const size_t from = new_index.at(e.from);
    const size_t to = new_index.at(e.to);
    DagLink link;
    link.id = "l" + std::to_string(link_seq++);
    link.from_node = from;
    link.to_node = to;
    link.kind = e.kind;
    link.result_key = e.result_key;
    link.policy = e.policy;
    link.max_queue = e.max_queue > 0 ? e.max_queue : 2;
    link.high_watermark = e.high_watermark;
    link.low_watermark = e.low_watermark;
    if (e.kind == EdgeKind::Frame) {
      // Frame dependencies are same-PTS by default.
      if (link.policy == InputPolicy::Latest) link.policy = InputPolicy::Wait;
      has_frame_out[from] = true;
      has_frame_in[to] = true;
    }
    dag->links.push_back(std::move(link));
  }
  for (size_t i = 0; i < dag->nodes.size(); ++i) {
    if (!has_frame_in[i]) {
      DagLink link;
      link.id = "src" + std::to_string(i);
      link.from_node = kExternalNode;
      link.to_node = i;
      link.kind = EdgeKind::Frame;
      link.policy = InputPolicy::Wait;
      link.max_queue = 2;
      link.high_watermark = 1;
      link.low_watermark = 0;
      dag->source_nodes.push_back(i);
      dag->links.push_back(std::move(link));
    }
    if (!has_frame_out[i]) {
      dag->sink_nodes.push_back(i);
    }
  }
  // ── 8b. Reachability: unused branches must not be pulled.
  // A branch is useful when it can reach a media sink (a terminal frame
  // writer). Analysis-only graphs fall back to "every terminal node".
  std::vector<size_t> reach_sinks;
  for (size_t i = 0; i < dag->nodes.size(); ++i) {
    if (dag->nodes[i].desc.modifies_frame && !has_frame_out[i]) {
      reach_sinks.push_back(i);
    }
  }
  if (reach_sinks.empty()) reach_sinks = dag->sink_nodes;

  std::vector<std::vector<size_t>> reverse_edges(dag->nodes.size());
  for (const auto& e : edges) {
    reverse_edges[new_index.at(e.to)].push_back(new_index.at(e.from));
  }
  std::vector<char> reaches_sink(dag->nodes.size(), 0);
  std::vector<size_t> stack;
  for (size_t s : reach_sinks) {
    if (!reaches_sink[s]) {
      reaches_sink[s] = 1;
      stack.push_back(s);
    }
  }
  while (!stack.empty()) {
    const size_t u = stack.back();
    stack.pop_back();
    for (size_t v : reverse_edges[u]) {
      if (!reaches_sink[v]) {
        reaches_sink[v] = 1;
        stack.push_back(v);
      }
    }
  }
  for (size_t i : dag->source_nodes) {
    if (reaches_sink[i]) dag->active_source_nodes.push_back(i);
  }
  for (size_t i : dag->sink_nodes) {
    if (reaches_sink[i]) dag->active_sink_nodes.push_back(i);
  }

  // ── 9. Critical path estimate using per-node budget_ms.
  std::vector<int> dist(dag->nodes.size(), 0);
  int max_dist = 0;
  for (size_t i = 0; i < dag->nodes.size(); ++i) {
    int base = dag->nodes[i].budget_ms;
    int best_pred = 0;
    for (const auto& e : edges) {
      if (e.to == dag->nodes[i].id) {
        auto it = new_index.find(e.from);
        if (it != new_index.end() && it->second < i) {
          best_pred = std::max(best_pred, dist[it->second]);
        }
      }
    }
    dist[i] = base + best_pred;
    max_dist = std::max(max_dist, dist[i]);
  }
  dag->estimated_critical_path_ms = max_dist;

  *out = std::move(dag);
  if (err) *err = BuildError{};
  return true;
}

bool ApplyPatch(const EffectDag& base, const DagPatch& patch,
                uint64_t generation, std::shared_ptr<EffectDag>* out,
                BuildError* err) {
  std::unordered_set<std::string> removed(patch.remove_nodes.begin(),
                                          patch.remove_nodes.end());

  auto same_edge = [](const DagEdge& a, const DagEdge& b) {
    return a.from == b.from && a.to == b.to && a.kind == b.kind &&
           a.result_key == b.result_key;
  };

  EffectDagBuilder builder;
  builder.SetBudget(base.budget);

  for (const auto& node : base.nodes) {
    if (removed.count(node.id)) continue;
    builder.AddNode(node);
  }
  // The published graph stores runtime links only. Reconstruct the declared
  // edges from link endpoints (node index -> node id); Build regenerates the
  // synthetic source links, so they are skipped here.
  for (const auto& link : base.links) {
    if (link.from_node == kExternalNode) continue;
    const std::string& from_id = base.nodes[link.from_node].id;
    const std::string& to_id = base.nodes[link.to_node].id;
    if (removed.count(from_id) || removed.count(to_id)) continue;

    DagEdge edge;
    edge.from = from_id;
    edge.to = to_id;
    edge.kind = link.kind;
    edge.result_key = link.result_key;
    edge.policy = link.policy;
    edge.max_queue = link.max_queue;
    edge.high_watermark = link.high_watermark;
    edge.low_watermark = link.low_watermark;

    bool drop = false;
    for (const auto& re : patch.remove_edges) {
      if (same_edge(edge, re)) {
        drop = true;
        break;
      }
    }
    if (!drop) builder.AddEdge(std::move(edge));
  }
  for (const auto& node : patch.add_nodes) {
    builder.AddNode(node);
  }
  for (const auto& edge : patch.add_edges) {
    builder.AddEdge(edge);
  }

  return builder.Build(generation, out, err);
}

}  // namespace streamsight::effect
