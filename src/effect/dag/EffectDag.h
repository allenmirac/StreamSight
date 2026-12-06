// EffectDag.h
// Immutable effect graph: nodes, edges, topology and budget.
//
// The graph is built and validated off the media thread (HTTP / builder
// thread), then published atomically by DagScheduler::ApplyDag().
//
// Topological order is produced here for validation, resource allocation and
// critical-path estimation only. The runtime uses a ready queue and a
// pull/activate model (see DagRuntime.h).

#ifndef STREAMSIGHT_EFFECT_DAG_EFFECT_DAG_H
#define STREAMSIGHT_EFFECT_DAG_EFFECT_DAG_H

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../IEffectPlugin.h"
#include "DagTypes.h"

namespace streamsight::effect {

enum class NodeExecution { Inline, Async, Dedicated };

enum class OnError {
  Passthrough,  // forward the input frame without the plugin's output
  Skip,         // drop this node's output
  FailGraph,    // strict/test mode: surface the failure
};

enum class EdgeKind {
  StrictResult,  // consumer needs the producer's same-frame result
  LatestResult,  // consumer uses the latest completed result (may be old)
  Frame,         // producer mutates the frame; consumer sees it
};

// How a node aligns multiple Frame inputs.
enum class InputPolicy {
  Wait,        // all inputs must carry the same PTS
  DropLate,    // drop inputs that lag beyond max_pts_skew_ms
  FreezeLast,  // reuse the previous frame for missing/late inputs
  BestEffort,  // process with whatever is available
  Latest,      // result inputs: use the newest result at or before PTS
};

struct DagNode {
  std::string id;    // unique, e.g. "face", "wm"
  std::string type;  // registry key, e.g. "FaceRecognition"
  std::shared_ptr<IEffectPlugin> plugin;
  PluginDescriptor desc;
  NodeExecution execution = NodeExecution::Inline;
  int priority = 100;    // ready-queue priority / write order (ascending)
  int sample_fps = 0;    // 0 = every frame
  int timeout_ms = 50;
  int budget_ms = 15;
  bool critical = false;  // write nodes on the frame path
  bool enabled = true;

  std::vector<std::string> produces;  // result keys
  std::vector<std::string> consumes;  // result keys (incoming edges)
  std::string enable_expr = "always";
  OnError on_error = OnError::Passthrough;
  std::string config_json;  // per-node config

  bool IsAsync() const { return execution != NodeExecution::Inline; }
};

// Build-time edge declaration with string node ids. Consumed by
// EffectDagBuilder and DagPatch; never stored in a published EffectDag.
struct DagEdge {
  std::string from;
  std::string to;
  EdgeKind kind = EdgeKind::LatestResult;
  std::string result_key;  // for result edges
  InputPolicy policy = InputPolicy::Latest;
  size_t max_queue = 2;
  size_t high_watermark = 1;
  size_t low_watermark = 0;
};

// A concrete link in the runtime graph, resolved from a DagEdge.
struct DagLink {
  std::string id;
  size_t from_node = 0;  // kExternalNode for source injection links
  size_t to_node = 0;
  EdgeKind kind = EdgeKind::LatestResult;
  std::string result_key;
  InputPolicy policy = InputPolicy::Latest;
  size_t max_queue = 2;
  size_t high_watermark = 1;
  size_t low_watermark = 0;
};

static const size_t kExternalNode = static_cast<size_t>(-1);

struct EffectDag {
  uint64_t generation = 0;    // 热切换特效版本号
  std::vector<DagNode> nodes;  // topological order after Build()
  // The only edge relation in a published plan. Declarations (DagEdge) are
  // translated to links during Build and are not retained.
  std::vector<DagLink> links;  // runtime links (includes source links)
  std::vector<size_t> source_nodes;  // nodes fed by external frames
  std::vector<size_t> sink_nodes;    // terminal pull points
  // Sources/sinks that can reach a media sink (or, for analysis-only graphs,
  // a terminal node). Unused branches are excluded from pull requests.
  std::vector<size_t> active_source_nodes;
  std::vector<size_t> active_sink_nodes;
  std::vector<size_t> inline_order;  // inline nodes, topological order
  std::vector<size_t> async_order;   // Async + Dedicated nodes, topological order
  EffectBudget budget;
  int estimated_critical_path_ms = 0;
};

struct BuildError {
  enum class Code {
    None = 0,
    DuplicateNodeId,
    DuplicateProducer,
    MissingProducer,
    UnknownNode,
    InvalidEdge,
    StrictEdgeNotInline,
    FrameEdgeNotInline,
    AsyncWriteNode,
    MissingResultKey,
    Cycle,
    EmptyGraph,
    InvalidNode,
    InvalidTimeExpr,
    UnsupportedFormat,
  };

  Code code = Code::None;
  std::string message;
  std::string node_id;

  bool ok() const { return code == Code::None; }
};

const char* BuildErrorCodeName(BuildError::Code code);
const char* EdgeKindName(EdgeKind kind);
bool ParseEdgeKind(const std::string& name, EdgeKind* out);
bool ParseNodeExecution(const std::string& name, NodeExecution* out);
const char* NodeExecutionName(NodeExecution execution);
const char* InputPolicyName(InputPolicy policy);
bool ParseInputPolicy(const std::string& name, InputPolicy* out);

// Builder: add nodes (disabled nodes are dropped), add edges, then Build().
// Consumed result keys are resolved against produced keys; an implicit
// LatestResult edge is added when no explicit edge exists.
class EffectDagBuilder {
 public:
  EffectDagBuilder& AddNode(DagNode node);
  EffectDagBuilder& AddEdge(DagEdge edge);
  EffectDagBuilder& AddExternalInput(const std::string& key);
  EffectDagBuilder& SetBudget(const EffectBudget& budget);

  // Builds and validates. On failure |out| is untouched and |err| is set.
  bool Build(uint64_t generation, std::shared_ptr<EffectDag>* out,
             BuildError* err) const;

 private:
  std::vector<DagNode> nodes_;
  std::vector<DagEdge> edges_;
  std::set<std::string> external_inputs_;
  EffectBudget budget_;
};

// Local subgraph replacement. The first implementation rebuilds the whole
// graph from |base| plus the patch (whole-graph atomic swap at runtime).
struct DagPatch {
  std::vector<std::string> remove_nodes;
  std::vector<DagEdge> remove_edges;
  std::vector<DagNode> add_nodes;
  std::vector<DagEdge> add_edges;
};

bool ApplyPatch(const EffectDag& base, const DagPatch& patch,
                uint64_t generation, std::shared_ptr<EffectDag>* out,
                BuildError* err);

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_EFFECT_DAG_H
