// EffectConfig.cpp
// Small recursive-descent JSON parser used by the effect configuration.
// Deliberately self-contained: the service has no third-party JSON library.

#include "EffectConfig.h"

#include <cctype>
#include <cstdlib>
#include <sstream>

#include "PluginRegistry.h"

namespace streamsight::effect {

namespace {

struct JsonValue {
  enum class Type { Null, Bool, Number, String, Array, Object };

  Type type = Type::Null;
  bool boolean = false;
  double number = 0.0;
  std::string string_value;
  std::vector<JsonValue> array;
  std::vector<std::pair<std::string, JsonValue>> object;

  const JsonValue* Find(const std::string& key) const {
    for (const auto& kv : object) {
      if (kv.first == key) return &kv.second;
    }
    return nullptr;
  }

  std::string Dump() const {
    std::ostringstream ss;
    switch (type) {
      case Type::Null:
        ss << "null";
        break;
      case Type::Bool:
        ss << (boolean ? "true" : "false");
        break;
      case Type::Number:
        ss << number;
        break;
      case Type::String:
        ss << '"' << Escape(string_value) << '"';
        break;
      case Type::Array:
        ss << '[';
        for (size_t i = 0; i < array.size(); ++i) {
          if (i) ss << ',';
          ss << array[i].Dump();
        }
        ss << ']';
        break;
      case Type::Object:
        ss << '{';
        for (size_t i = 0; i < object.size(); ++i) {
          if (i) ss << ',';
          ss << '"' << Escape(object[i].first) << "\":"
             << object[i].second.Dump();
        }
        ss << '}';
        break;
    }
    return ss.str();
  }

  static std::string Escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
      switch (c) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          out += c;
          break;
      }
    }
    return out;
  }
};

class JsonParser {
 public:
  explicit JsonParser(const std::string& text) : text_(text) {}

  bool Parse(JsonValue* out, std::string* error) {
    SkipWs();
    if (!ParseValue(out, 0)) {
      if (error) *error = error_ + " at offset " + std::to_string(pos_);
      return false;
    }
    SkipWs();
    if (pos_ != text_.size()) {
      if (error) *error = "trailing characters at offset " + std::to_string(pos_);
      return false;
    }
    return true;
  }

 private:
  void SkipWs() {
    while (pos_ < text_.size() &&
           std::isspace(static_cast<unsigned char>(text_[pos_]))) {
      ++pos_;
    }
  }

  bool ParseValue(JsonValue* out, int depth) {
    if (depth > 64) {
      error_ = "JSON nesting too deep";
      return false;
    }
    SkipWs();
    if (pos_ >= text_.size()) {
      error_ = "unexpected end of input";
      return false;
    }
    const char c = text_[pos_];
    if (c == '{') return ParseObject(out, depth);
    if (c == '[') return ParseArray(out, depth);
    if (c == '"') {
      out->type = JsonValue::Type::String;
      return ParseString(&out->string_value);
    }
    if (c == 't') return ParseLiteral("true", out, true);
    if (c == 'f') return ParseLiteral("false", out, false);
    if (c == 'n') return ParseNull(out);
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
      return ParseNumber(out);
    }
    error_ = "unexpected character";
    return false;
  }

  bool ParseObject(JsonValue* out, int depth) {
    out->type = JsonValue::Type::Object;
    ++pos_;  // '{'
    SkipWs();
    if (pos_ < text_.size() && text_[pos_] == '}') {
      ++pos_;
      return true;
    }
    while (true) {
      SkipWs();
      if (pos_ >= text_.size() || text_[pos_] != '"') {
        error_ = "expected object key";
        return false;
      }
      std::string key;
      if (!ParseString(&key)) return false;
      SkipWs();
      if (pos_ >= text_.size() || text_[pos_] != ':') {
        error_ = "expected ':'";
        return false;
      }
      ++pos_;
      JsonValue value;
      if (!ParseValue(&value, depth + 1)) return false;
      out->object.emplace_back(std::move(key), std::move(value));
      SkipWs();
      if (pos_ >= text_.size()) {
        error_ = "unterminated object";
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        return true;
      }
      error_ = "expected ',' or '}'";
      return false;
    }
  }

  bool ParseArray(JsonValue* out, int depth) {
    out->type = JsonValue::Type::Array;
    ++pos_;  // '['
    SkipWs();
    if (pos_ < text_.size() && text_[pos_] == ']') {
      ++pos_;
      return true;
    }
    while (true) {
      JsonValue value;
      if (!ParseValue(&value, depth + 1)) return false;
      out->array.push_back(std::move(value));
      SkipWs();
      if (pos_ >= text_.size()) {
        error_ = "unterminated array";
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == ']') {
        ++pos_;
        return true;
      }
      error_ = "expected ',' or ']'";
      return false;
    }
  }

  bool ParseString(std::string* out) {
    ++pos_;  // opening quote
    out->clear();
    while (pos_ < text_.size()) {
      char c = text_[pos_++];
      if (c == '"') return true;
      if (c != '\\') {
        *out += c;
        continue;
      }
      if (pos_ >= text_.size()) break;
      char esc = text_[pos_++];
      switch (esc) {
        case '"':
          *out += '"';
          break;
        case '\\':
          *out += '\\';
          break;
        case '/':
          *out += '/';
          break;
        case 'b':
          *out += '\b';
          break;
        case 'f':
          *out += '\f';
          break;
        case 'n':
          *out += '\n';
          break;
        case 'r':
          *out += '\r';
          break;
        case 't':
          *out += '\t';
          break;
        case 'u': {
          if (pos_ + 4 > text_.size()) {
            error_ = "truncated unicode escape";
            return false;
          }
          unsigned code = 0;
          for (int i = 0; i < 4; ++i) {
            char h = text_[pos_++];
            code <<= 4;
            if (h >= '0' && h <= '9') {
              code |= static_cast<unsigned>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
              code |= static_cast<unsigned>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
              code |= static_cast<unsigned>(h - 'A' + 10);
            } else {
              error_ = "bad unicode escape";
              return false;
            }
          }
          // Encode as UTF-8 (surrogate pairs are not needed for config).
          if (code < 0x80) {
            *out += static_cast<char>(code);
          } else if (code < 0x800) {
            *out += static_cast<char>(0xC0 | (code >> 6));
            *out += static_cast<char>(0x80 | (code & 0x3F));
          } else {
            *out += static_cast<char>(0xE0 | (code >> 12));
            *out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            *out += static_cast<char>(0x80 | (code & 0x3F));
          }
          break;
        }
        default:
          error_ = "bad escape";
          return false;
      }
    }
    error_ = "unterminated string";
    return false;
  }

  bool ParseNumber(JsonValue* out) {
    size_t start = pos_;
    if (text_[pos_] == '-') ++pos_;
    while (pos_ < text_.size() &&
           std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
      ++pos_;
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
      ++pos_;
      while (pos_ < text_.size() &&
             std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
        ++pos_;
      }
    }
    if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      while (pos_ < text_.size() &&
             std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
        ++pos_;
      }
    }
    out->type = JsonValue::Type::Number;
    out->number = std::strtod(text_.c_str() + start, nullptr);
    return true;
  }

  bool ParseLiteral(const char* literal, JsonValue* out, bool value) {
    const size_t n = std::char_traits<char>::length(literal);
    if (text_.compare(pos_, n, literal) != 0) {
      error_ = "bad literal";
      return false;
    }
    pos_ += n;
    out->type = JsonValue::Type::Bool;
    out->boolean = value;
    return true;
  }

  bool ParseNull(JsonValue* out) {
    if (text_.compare(pos_, 4, "null") != 0) {
      error_ = "bad literal";
      return false;
    }
    pos_ += 4;
    out->type = JsonValue::Type::Null;
    return true;
  }

  const std::string& text_;
  size_t pos_ = 0;
  std::string error_;
};

const JsonValue* Find(const JsonValue& obj, const std::string& key) {
  return obj.Find(key);
}

std::string GetString(const JsonValue* v, const std::string& def = "") {
  if (!v || v->type != JsonValue::Type::String) return def;
  return v->string_value;
}

int GetInt(const JsonValue* v, int def) {
  if (!v || v->type != JsonValue::Type::Number) return def;
  return static_cast<int>(v->number);
}

bool GetBool(const JsonValue* v, bool def) {
  if (!v || v->type != JsonValue::Type::Bool) return def;
  return v->boolean;
}

std::vector<std::string> GetStringArray(const JsonValue* v) {
  std::vector<std::string> out;
  if (!v || v->type != JsonValue::Type::Array) return out;
  for (const auto& item : v->array) {
    if (item.type == JsonValue::Type::String) out.push_back(item.string_value);
  }
  return out;
}

bool ParsePlugin(const JsonValue& v, size_t index, EffectPluginConfig* out,
                 std::string* error) {
  if (v.type != JsonValue::Type::Object) {
    if (error) *error = "plugins[" + std::to_string(index) + "] is not object";
    return false;
  }
  out->type = GetString(Find(v, "type"));
  out->id = GetString(Find(v, "id"));
  if (out->id.empty()) out->id = out->type;
  if (out->type.empty()) {
    if (error) {
      *error = "plugins[" + std::to_string(index) + "] missing type";
    }
    return false;
  }
  if (out->id.empty()) {
    if (error) *error = "plugins[" + std::to_string(index) + "] missing id";
    return false;
  }
  out->enabled = GetBool(Find(v, "enabled"), true);
  out->execution = GetString(Find(v, "execution"));
  out->sample_fps = GetInt(Find(v, "sample_fps"), -1);
  out->priority = GetInt(Find(v, "priority"), -1);
  out->timeout_ms = GetInt(Find(v, "timeout_ms"), -1);
  out->budget_ms = GetInt(Find(v, "budget_ms"), -1);

  const JsonValue* produces = Find(v, "produces");
  if (produces) {
    out->has_produces = true;
    out->produces = GetStringArray(produces);
  }
  const JsonValue* consumes = Find(v, "consumes");
  if (consumes) {
    out->has_consumes = true;
    out->consumes = GetStringArray(consumes);
  }

  out->enable_expr = GetString(Find(v, "enable"), "always");
  const std::string on_error = GetString(Find(v, "on_error"), "passthrough");
  if (on_error == "skip") {
    out->on_error = OnError::Skip;
  } else if (on_error == "fail_graph") {
    out->on_error = OnError::FailGraph;
  } else {
    out->on_error = OnError::Passthrough;
  }

  const JsonValue* cfg = Find(v, "config");
  out->config_json = cfg ? cfg->Dump() : "{}";
  return true;
}

bool ParseBudget(const JsonValue& root, EffectBudget* out) {
  const JsonValue* b = Find(root, "budget");
  if (!b || b->type != JsonValue::Type::Object) return true;
  out->ai_frame_ms = GetInt(Find(*b, "ai_frame_ms"), out->ai_frame_ms);
  out->inline_ms = GetInt(Find(*b, "inline_ms"), out->inline_ms);
  out->task_ms = GetInt(Find(*b, "task_ms"), out->task_ms);
  out->result_ttl_ms =
      GetInt(Find(*b, "result_ttl_ms"), out->result_ttl_ms);
  out->max_pts_skew_ms =
      GetInt(Find(*b, "max_pts_skew_ms"), out->max_pts_skew_ms);
  if (out->ai_frame_ms < 0) out->ai_frame_ms = 0;
  if (out->inline_ms < 0) out->inline_ms = 0;
  if (out->task_ms < 1) out->task_ms = 1;
  if (out->result_ttl_ms < 0) out->result_ttl_ms = 0;
  if (out->max_pts_skew_ms < 0) out->max_pts_skew_ms = 0;
  return true;
}

}  // namespace

bool EffectConfig::Parse(const std::string& json, EffectConfig* out,
                         std::string* error) {
  EffectConfig cfg;

  // Empty body: default FaceRecognition, matching the legacy default path.
  if (json.empty()) {
    cfg.version = 1;
    cfg.from_legacy_v1 = true;
    EffectPluginConfig face;
    face.id = "face";
    face.type = "FaceRecognition";
    face.config_json = "{}";
    cfg.plugins.push_back(std::move(face));
    *out = std::move(cfg);
    return true;
  }

  JsonValue root;
  JsonParser parser(json);
  std::string parse_error;
  if (!parser.Parse(&root, &parse_error)) {
    if (error) *error = "invalid JSON: " + parse_error;
    return false;
  }
  if (root.type != JsonValue::Type::Object) {
    if (error) *error = "effects config must be a JSON object";
    return false;
  }

  const JsonValue* plugins = Find(root, "plugins");
  const bool is_v2 =
      plugins && plugins->type == JsonValue::Type::Array;
  cfg.from_legacy_v1 = !is_v2;

  if (!is_v2) {
    // ── v1 compatibility: wrap the whole object as one FaceRecognition node.
    cfg.version = 1;
    EffectPluginConfig face;
    face.id = "face";
    face.type = GetString(Find(root, "type"), "FaceRecognition");
    if (face.type.empty()) face.type = "FaceRecognition";
    face.enabled = GetBool(Find(root, "enabled"), true);
    face.execution = GetString(Find(root, "execution"));
    const JsonValue* fps = Find(root, "analyze_fps");
    if (fps && fps->type == JsonValue::Type::Number) {
      face.sample_fps = static_cast<int>(fps->number);
    }
    face.config_json = root.Dump();
    cfg.plugins.push_back(std::move(face));
    *out = std::move(cfg);
    return true;
  }

  // ── v2
  cfg.version = GetInt(Find(root, "version"), 2);
  ParseBudget(root, &cfg.budget);

  for (size_t i = 0; i < plugins->array.size(); ++i) {
    EffectPluginConfig plugin;
    std::string err;
    if (!ParsePlugin(plugins->array[i], i, &plugin, &err)) {
      if (error) *error = err;
      return false;
    }
    cfg.plugins.push_back(std::move(plugin));
  }

  const JsonValue* edges = Find(root, "edges");
  if (edges && edges->type == JsonValue::Type::Array) {
    for (const auto& e : edges->array) {
      if (e.type != JsonValue::Type::Object) continue;
      EffectEdgeConfig edge;
      edge.from = GetString(Find(e, "from"));
      edge.to = GetString(Find(e, "to"));
      edge.kind = GetString(Find(e, "kind"), "latest");
      edge.result_key = GetString(Find(e, "result_key"));
      const std::string policy = GetString(Find(e, "policy"), "latest");
      if (!ParseInputPolicy(policy, &edge.policy)) {
        if (error) {
          *error = "invalid edge policy: " + policy;
        }
        return false;
      }
      cfg.edges.push_back(std::move(edge));
    }
  }

  *out = std::move(cfg);
  return true;
}

bool BuildDagFromConfig(const EffectConfig& config, uint64_t generation,
                        std::shared_ptr<EffectDag>* out, BuildError* err) {
  EffectDagBuilder builder;
  builder.SetBudget(config.budget);

  for (const auto& pc : config.plugins) {
    if (!pc.enabled) continue;  // disabled plugins are not opened / graphed
    if (pc.type.empty()) {
      if (err) {
        err->code = BuildError::Code::InvalidNode;
        err->message = "plugin type is empty";
      }
      return false;
    }

    auto plugin = PluginRegistry::Instance().Create(pc.type, pc.config_json);
    if (!plugin) {
      if (err) {
        err->code = BuildError::Code::InvalidNode;
        err->message = "unknown plugin type: " + pc.type;
        err->node_id = pc.id;
      }
      return false;
    }
    if (!plugin->Open("")) {
      if (err) {
        err->code = BuildError::Code::InvalidNode;
        err->message = "plugin Open() failed: " + pc.type;
        err->node_id = pc.id;
      }
      return false;
    }

    PluginDescriptor desc = plugin->Descriptor();
    DagNode node;
    node.id = pc.id.empty() ? pc.type : pc.id;
    node.type = pc.type;
    node.plugin = plugin;
    node.desc = desc;

    std::string execution = pc.execution;
    if (execution.empty()) {
      if (desc.supports_apply_result) {
        execution = "async";  // analysis off-thread, pixels applied inline
      } else if (desc.modifies_frame) {
        execution = "inline";
      } else if (desc.sampleable) {
        execution = "async";
      } else {
        execution = "inline";
      }
    }
    if (!ParseNodeExecution(execution, &node.execution)) {
      if (err) {
        err->code = BuildError::Code::InvalidNode;
        err->message = "invalid execution: " + execution;
        err->node_id = node.id;
      }
      return false;
    }

    node.sample_fps =
        pc.sample_fps >= 0 ? pc.sample_fps : desc.default_sample_fps;
    node.priority =
        pc.priority >= 0 ? pc.priority : desc.default_priority;
    node.timeout_ms =
        pc.timeout_ms >= 0 ? pc.timeout_ms : desc.default_timeout_ms;
    node.budget_ms =
        pc.budget_ms >= 0 ? pc.budget_ms : desc.default_budget_ms;
    node.produces = pc.has_produces ? pc.produces : desc.produces;
    node.consumes = pc.has_consumes ? pc.consumes : desc.consumes;
    node.enable_expr = pc.enable_expr;
    node.on_error = pc.on_error;
    node.critical = desc.modifies_frame;
    node.config_json = pc.config_json;

    builder.AddNode(std::move(node));
  }

  for (const auto& ec : config.edges) {
    DagEdge edge;
    edge.from = ec.from;
    edge.to = ec.to;
    if (!ParseEdgeKind(ec.kind, &edge.kind)) {
      if (err) {
        err->code = BuildError::Code::InvalidEdge;
        err->message = "invalid edge kind: " + ec.kind;
      }
      return false;
    }
    edge.result_key = ec.result_key;
    edge.policy = ec.policy;
    builder.AddEdge(std::move(edge));
  }

  return builder.Build(generation, out, err);
}

}  // namespace streamsight::effect
