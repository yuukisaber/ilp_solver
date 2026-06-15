#include <highs/Highs.h>
#include <highs/lp_data/HConst.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

[[noreturn]] void Fail(const std::string& message) {
  throw std::runtime_error(message);
}

void Check(bool condition, const std::string& message) {
  if (!condition) {
    Fail(message);
  }
}

enum class IlpResourceType : int {
  kTensorCore = 0,
  kVectorCore = 1,
  kODMA0 = 2,
  kODMA1 = 3,
  kWsramIn = 6,
  kWsramOut = 7,
  kAsramIn = 8,
  kAsramOut = 9,
  kRsram = 10,
};

struct CommandSpec {
  int latency{0};
  std::vector<int> resources;
  std::string name;
};

struct FlowSpec {
  bool resident{false};
  int prod{-1};
  int cons{-1};
  int delta{0};
  int mem{0};
  int fixed_bank{-1};
  int fp{1};
  int initial_time{0};
  int w_off{0};
  int w_dur{0};
  int r_off{0};
  int r_dur{0};
  int write_resource{-1};
  int read_resource{-1};
};

struct Problem {
  int N{0};
  int Tmax{0};
  std::vector<int> R;
  std::unordered_map<int, int> cap;
  std::vector<CommandSpec> P;
  std::vector<std::pair<int, int>> dep_edges;
  std::unordered_map<long long, int> delta;
  std::vector<FlowSpec> flows;
  std::vector<std::string> versioned_buffer_names;
};

struct ModelVars {
  HighsInt col_T{-1};
  std::vector<HighsInt> col_t;
  std::vector<HighsInt> col_y;
  std::vector<HighsInt> col_m;
  std::vector<std::vector<HighsInt>> col_x;
  std::vector<std::vector<HighsInt>> col_a;
  std::vector<int> internal_flow_ids;
  std::vector<HighsInt> col_z;
};

struct SolveResult {
  bool ok{false};
  int II{0};
  int makespan{0};
  bool memory_capacity_enabled{true};
  bool vector_issue_gap_enabled{true};
  int bank_slot_period{0};
  std::vector<int> t;
  std::vector<int> m;
  std::vector<int> y;
  std::vector<int> internal_flow_ids;
  std::vector<int> z_bank;
};

struct SolutionVerifyResult {
  bool ok{true};
  bool node_time_ok{true};
  bool dependency_ok{true};
  bool resource_slot_ok{true};
  bool vector_issue_gap_ok{true};
  bool bank_slot_ok{true};
  bool bank_port_ok{true};
  std::vector<std::string> errors;
  std::map<int, std::map<int, int>> resource_slot_load;
  std::array<std::array<std::map<int, int>, 2>, 2> bank_slot_load;
  std::array<std::array<std::map<int, int>, 2>, 2> bank_port_load;
};

struct JsonValue {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

  Type type{Type::kNull};
  bool bool_value{false};
  long long number_value{0};
  std::string string_value;
  std::vector<JsonValue> array_value;
  std::map<std::string, JsonValue> object_value;
};

class JsonParser {
 public:
  explicit JsonParser(std::string input) : input_(std::move(input)) {}

  JsonValue Parse() {
    SkipWhitespace();
    JsonValue value = ParseValue();
    SkipWhitespace();
    Check(pos_ == input_.size(), "Trailing characters after JSON document");
    return value;
  }

 private:
  JsonValue ParseValue() {
    SkipWhitespace();
    Check(pos_ < input_.size(), "Unexpected end of JSON input");
    char c = input_[pos_];
    if (c == '{') return ParseObject();
    if (c == '[') return ParseArray();
    if (c == '"') return ParseString();
    if (c == 't' || c == 'f') return ParseBool();
    if (c == 'n') return ParseNull();
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return ParseNumber();
    Fail(std::string("Unexpected JSON character: ") + c);
  }

  JsonValue ParseObject() {
    Expect('{');
    JsonValue result;
    result.type = JsonValue::Type::kObject;
    SkipWhitespace();
    if (TryConsume('}')) return result;
    while (true) {
      JsonValue key = ParseString();
      SkipWhitespace();
      Expect(':');
      JsonValue value = ParseValue();
      result.object_value.emplace(key.string_value, std::move(value));
      SkipWhitespace();
      if (TryConsume('}')) break;
      Expect(',');
    }
    return result;
  }

  JsonValue ParseArray() {
    Expect('[');
    JsonValue result;
    result.type = JsonValue::Type::kArray;
    SkipWhitespace();
    if (TryConsume(']')) return result;
    while (true) {
      result.array_value.push_back(ParseValue());
      SkipWhitespace();
      if (TryConsume(']')) break;
      Expect(',');
    }
    return result;
  }

  JsonValue ParseString() {
    Expect('"');
    JsonValue result;
    result.type = JsonValue::Type::kString;
    while (pos_ < input_.size()) {
      char c = input_[pos_++];
      if (c == '"') return result;
      if (c == '\\') {
        Check(pos_ < input_.size(), "Invalid JSON escape");
        char esc = input_[pos_++];
        switch (esc) {
          case '"':
          case '\\':
          case '/':
            result.string_value.push_back(esc);
            break;
          case 'b':
            result.string_value.push_back('\b');
            break;
          case 'f':
            result.string_value.push_back('\f');
            break;
          case 'n':
            result.string_value.push_back('\n');
            break;
          case 'r':
            result.string_value.push_back('\r');
            break;
          case 't':
            result.string_value.push_back('\t');
            break;
          default:
            Fail("Unsupported JSON escape sequence");
        }
      } else {
        result.string_value.push_back(c);
      }
    }
    Fail("Unterminated JSON string");
  }

  JsonValue ParseBool() {
    JsonValue result;
    result.type = JsonValue::Type::kBool;
    if (Match("true")) {
      result.bool_value = true;
      return result;
    }
    if (Match("false")) {
      result.bool_value = false;
      return result;
    }
    Fail("Invalid JSON boolean");
  }

  JsonValue ParseNull() {
    Check(Match("null"), "Invalid JSON null");
    JsonValue result;
    result.type = JsonValue::Type::kNull;
    return result;
  }

  JsonValue ParseNumber() {
    size_t start = pos_;
    if (input_[pos_] == '-') ++pos_;
    Check(pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(input_[pos_])),
          "Invalid JSON number");
    while (pos_ < input_.size() &&
           std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
      ++pos_;
    }
    Check(pos_ >= input_.size() || (input_[pos_] != '.' && input_[pos_] != 'e' &&
                                    input_[pos_] != 'E'),
          "Only integer JSON numbers are supported");
    JsonValue result;
    result.type = JsonValue::Type::kNumber;
    result.number_value = std::stoll(input_.substr(start, pos_ - start));
    return result;
  }

  void SkipWhitespace() {
    while (pos_ < input_.size() &&
           std::isspace(static_cast<unsigned char>(input_[pos_]))) {
      ++pos_;
    }
  }

  void Expect(char expected) {
    SkipWhitespace();
    Check(pos_ < input_.size() && input_[pos_] == expected,
          std::string("Expected JSON character: ") + expected);
    ++pos_;
  }

  bool TryConsume(char expected) {
    SkipWhitespace();
    if (pos_ < input_.size() && input_[pos_] == expected) {
      ++pos_;
      return true;
    }
    return false;
  }

  bool Match(const char* token) {
    size_t n = std::char_traits<char>::length(token);
    if (input_.substr(pos_, n) == token) {
      pos_ += n;
      return true;
    }
    return false;
  }

  std::string input_;
  size_t pos_{0};
};

const JsonValue& RequireField(const JsonValue& obj, const std::string& key) {
  Check(obj.type == JsonValue::Type::kObject, "JSON value is not an object");
  auto it = obj.object_value.find(key);
  Check(it != obj.object_value.end(), "Missing JSON field: " + key);
  return it->second;
}

int AsInt(const JsonValue& value, const std::string& ctx) {
  Check(value.type == JsonValue::Type::kNumber, ctx + " must be an integer");
  return static_cast<int>(value.number_value);
}

bool AsBool(const JsonValue& value, const std::string& ctx) {
  Check(value.type == JsonValue::Type::kBool, ctx + " must be a boolean");
  return value.bool_value;
}

std::string AsString(const JsonValue& value, const std::string& ctx) {
  Check(value.type == JsonValue::Type::kString, ctx + " must be a string");
  return value.string_value;
}

std::vector<int> AsIntArray(const JsonValue& value, const std::string& ctx) {
  Check(value.type == JsonValue::Type::kArray, ctx + " must be an array");
  std::vector<int> result;
  result.reserve(value.array_value.size());
  for (size_t i = 0; i < value.array_value.size(); ++i) {
    result.push_back(AsInt(value.array_value[i], ctx + "[" + std::to_string(i) + "]"));
  }
  return result;
}

std::string ReadTextFile(const std::string& path) {
  std::ifstream in(path);
  Check(in.is_open(), "Failed to open file: " + path);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

void WriteTextFile(const std::string& path, const std::string& content) {
  std::ofstream out(path);
  Check(out.is_open(), "Failed to open output file: " + path);
  out << content;
}

long long EdgeKey(int i, int j) {
  return (static_cast<long long>(i) << 32) | static_cast<unsigned int>(j);
}

int CeilDiv(int a, int b) {
  Check(b > 0, "CeilDiv requires positive divisor");
  return (a + b - 1) / b;
}

int PositiveMod(int value, int mod) {
  Check(mod > 0, "PositiveMod requires positive modulus");
  int result = value % mod;
  return result < 0 ? result + mod : result;
}

int GetEnvInt(const char* name, int default_value) {
  const char* raw = std::getenv(name);
  if (!raw || !*raw) return default_value;
  return std::atoi(raw);
}

bool GetEnvBool(const char* name, bool default_value = false) {
  const char* raw = std::getenv(name);
  if (!raw || !*raw) return default_value;
  std::string value(raw);
  for (char& c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value == "1" || value == "true" || value == "yes" || value == "on";
}

std::pair<int, int> GetBankCapacity() {
  return {GetEnvInt("WSRAM_CAPACITY", 1), GetEnvInt("ASRAM_CAPACITY", 1)};
}

bool EnableMemoryCapacityModeling() {
  return GetEnvBool("TL_SUNMMIO_ILP_ENABLE_MEMORY_CAPACITY", true);
}

bool CommandUsesResource(const CommandSpec& spec, int resource) {
  return std::find(spec.resources.begin(), spec.resources.end(), resource) !=
         spec.resources.end();
}

std::string JsonEscape(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (char c : value) {
    switch (c) {
      case '\\':
        escaped += "\\\\";
        break;
      case '"':
        escaped += "\\\"";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        escaped.push_back(c);
        break;
    }
  }
  return escaped;
}

void WriteJsonString(std::ostream& os, const std::string& value) {
  os << "\"" << JsonEscape(value) << "\"";
}

std::string BankName(int b) { return b == 0 ? "ping" : "pong"; }

std::string MemName(int mem) { return mem == 0 ? "wsram" : "asram"; }

std::string ResourceName(int r) {
  switch (r) {
    case static_cast<int>(IlpResourceType::kTensorCore):
      return "tensor_core";
    case static_cast<int>(IlpResourceType::kVectorCore):
      return "vector_core";
    case static_cast<int>(IlpResourceType::kODMA0):
      return "odma0";
    case static_cast<int>(IlpResourceType::kODMA1):
      return "odma1";
    case static_cast<int>(IlpResourceType::kWsramIn):
      return "wsram.in";
    case static_cast<int>(IlpResourceType::kWsramOut):
      return "wsram.out";
    case static_cast<int>(IlpResourceType::kAsramIn):
      return "asram.in";
    case static_cast<int>(IlpResourceType::kAsramOut):
      return "asram.out";
    case static_cast<int>(IlpResourceType::kRsram):
      return "rsram";
    default:
      return "resource_" + std::to_string(r);
  }
}

std::map<int, int> ComputeRealSlotLoad(int write_time, int release_time, int II) {
  std::map<int, int> slot_load;
  int hold = std::max(0, release_time - write_time);
  int base = PositiveMod(write_time, II);
  for (int s = 0; s < II; ++s) {
    int rel = PositiveMod(s - base, II);
    if (rel < hold) {
      slot_load[s] = CeilDiv(hold - rel, II);
    }
  }
  return slot_load;
}

std::map<int, int> ShiftSlotLoad(const std::map<int, int>& slot_load, int shift, int period) {
  std::map<int, int> shifted;
  for (const auto& kv : slot_load) {
    shifted[PositiveMod(kv.first + shift, period)] += kv.second;
  }
  return shifted;
}

int BankForSlot(int start_bank, int slot, int ii) {
  return (slot < ii) ? start_bank : (1 - start_bank);
}

int ComputeFoldedOccupancy(int start_time, int duration, int II, int slot) {
  if (duration <= 0 || II <= 0) return 0;
  int rel = PositiveMod(slot - PositiveMod(start_time, II), II);
  if (rel >= duration) return 0;
  return CeilDiv(duration - rel, II);
}

HighsStatus AddRow(Highs& highs, double lower, double upper,
                   const std::vector<HighsInt>& idx,
                   const std::vector<double>& val);

void AddEq(Highs& highs, const std::vector<HighsInt>& idx,
           const std::vector<double>& val, double rhs);

void AddIntervalCountConstraints(Highs& highs, int period, HighsInt start_col,
                                 int start_offset, HighsInt end_col,
                                 int end_offset, HighsInt alpha_col,
                                 HighsInt beta_col, HighsInt q_col, int slot) {
  AddRow(highs, static_cast<double>(start_offset - slot), kHighsInf,
         {alpha_col, start_col}, {static_cast<double>(period), -1.0});
  AddRow(highs, -kHighsInf,
         static_cast<double>(start_offset + period - 1 - slot),
         {alpha_col, start_col}, {static_cast<double>(period), -1.0});
  AddRow(highs, static_cast<double>(end_offset - slot), kHighsInf,
         {beta_col, end_col}, {static_cast<double>(period), -1.0});
  AddRow(highs, -kHighsInf,
         static_cast<double>(end_offset + period - 1 - slot),
         {beta_col, end_col}, {static_cast<double>(period), -1.0});
  AddEq(highs, {q_col, beta_col, alpha_col}, {1.0, -1.0, 1.0}, 0.0);
}

long long EstimateLegacyBankVarCount(int internal_count, int ii,
                                     bool enable_memory_capacity) {
  long long total = 2LL * internal_count;
  total += 4LL * internal_count * ii;
  if (enable_memory_capacity) {
    total += 3LL * internal_count * ii;
    total += 2LL * internal_count * ii;
  }
  return total;
}

long long EstimateNewBankVarCount(int internal_count, int ii,
                                  bool enable_memory_capacity) {
  long long total = 2LL * internal_count;
  return total;
}

enum class BankConflictType : int {
  kNone = 0,
  kNeedDifferent = 1,
  kNeedSame = 2,
  kImpossible = 3,
};

int WrapBit(int start_slot, int slot) { return slot < start_slot ? 0 : 1; }

std::vector<int> CoveredSlots(int start_slot, int duration, int ii) {
  std::vector<int> slots;
  slots.reserve(std::max(0, duration));
  for (int step = 0; step < duration; ++step) {
    slots.push_back((start_slot + step) % ii);
  }
  return slots;
}

BankConflictType AnalyzeWriteReadConflict(int write_start_slot, int write_dur,
                                          int write_parity_flip,
                                          int read_start_slot, int read_dur,
                                          int read_parity_flip,
                                          int ii) {
  std::map<int, int> write_rho;
  for (int step = 0; step < write_dur; ++step) {
    int slot = (write_start_slot + step) % ii;
    write_rho[slot] = WrapBit(write_start_slot, slot) ^ write_parity_flip;
  }

  bool saw_same = false;
  bool saw_diff = false;
  for (int step = 0; step < read_dur; ++step) {
    int slot = (read_start_slot + step) % ii;
    auto it = write_rho.find(slot);
    if (it == write_rho.end()) continue;
    int read_rho = WrapBit(read_start_slot, slot) ^ read_parity_flip;
    if (it->second == read_rho) {
      saw_same = true;
    } else {
      saw_diff = true;
    }
    if (saw_same && saw_diff) return BankConflictType::kImpossible;
  }

  if (!saw_same && !saw_diff) return BankConflictType::kNone;
  if (saw_same) return BankConflictType::kNeedDifferent;
  return BankConflictType::kNeedSame;
}

std::map<int, int> BuildSlotRhoMap(int start_slot, int duration, int ii) {
  std::map<int, int> slot_rho;
  for (int step = 0; step < duration; ++step) {
    int slot = (start_slot + step) % ii;
    slot_rho[slot] = WrapBit(start_slot, slot);
  }
  return slot_rho;
}

Problem ParseProblem(const JsonValue& root) {
  Problem prob;
  prob.N = AsInt(RequireField(root, "N"), "N");
  prob.Tmax = AsInt(RequireField(root, "Tmax"), "Tmax");
  prob.R = AsIntArray(RequireField(root, "R"), "R");

  const JsonValue& cap = RequireField(root, "cap");
  Check(cap.type == JsonValue::Type::kObject, "cap must be an object");
  for (const auto& kv : cap.object_value) {
    prob.cap[std::stoi(kv.first)] = AsInt(kv.second, "cap." + kv.first);
  }

  const JsonValue& p = RequireField(root, "P");
  Check(p.type == JsonValue::Type::kObject, "P must be an object");
  prob.P.resize(prob.N);
  for (int i = 0; i < prob.N; ++i) {
    std::string key = std::to_string(i);
    const JsonValue& cmd = RequireField(p, key);
    prob.P[i].latency = AsInt(RequireField(cmd, "latency"), "P." + key + ".latency");
    prob.P[i].resources =
        AsIntArray(RequireField(cmd, "resources"), "P." + key + ".resources");
    auto it = cmd.object_value.find("name");
    prob.P[i].name = (it == cmd.object_value.end()) ? key : AsString(it->second, "name");
  }

  const JsonValue& dep_edges = RequireField(root, "dep_edges");
  Check(dep_edges.type == JsonValue::Type::kArray, "dep_edges must be an array");
  for (size_t i = 0; i < dep_edges.array_value.size(); ++i) {
    const JsonValue& edge = dep_edges.array_value[i];
    Check(edge.type == JsonValue::Type::kArray && edge.array_value.size() == 2,
          "dep_edges entries must be [src, dst]");
    prob.dep_edges.emplace_back(
        AsInt(edge.array_value[0], "dep_edges[" + std::to_string(i) + "][0]"),
        AsInt(edge.array_value[1], "dep_edges[" + std::to_string(i) + "][1]"));
  }

  const JsonValue& delta = RequireField(root, "delta");
  Check(delta.type == JsonValue::Type::kObject, "delta must be an object");
  for (const auto& kv : delta.object_value) {
    size_t comma = kv.first.find(',');
    Check(comma != std::string::npos, "delta key must be 'src,dst'");
    int src = std::stoi(kv.first.substr(0, comma));
    int dst = std::stoi(kv.first.substr(comma + 1));
    prob.delta[EdgeKey(src, dst)] = AsInt(kv.second, "delta." + kv.first);
  }

  const JsonValue& flows = RequireField(root, "flows");
  Check(flows.type == JsonValue::Type::kArray, "flows must be an array");
  for (size_t i = 0; i < flows.array_value.size(); ++i) {
    const JsonValue& flow = flows.array_value[i];
    FlowSpec spec;
    auto kind_it = flow.object_value.find("kind");
    spec.resident = kind_it != flow.object_value.end() &&
                    AsString(kind_it->second, "flows.kind") == "resident";
    spec.prod = AsInt(RequireField(flow, "prod"), "flows.prod");
    spec.cons = AsInt(RequireField(flow, "cons"), "flows.cons");
    auto delta_it = flow.object_value.find("delta");
    if (delta_it != flow.object_value.end()) {
      spec.delta = AsInt(delta_it->second, "flows.delta");
    } else {
      Check(spec.prod >= 0 && spec.cons >= 0,
            "flows without explicit delta must define prod/cons");
      auto edge_it = prob.delta.find(EdgeKey(spec.prod, spec.cons));
      Check(edge_it != prob.delta.end(),
            "Missing delta for flow edge " + std::to_string(spec.prod) + "," +
                std::to_string(spec.cons));
      spec.delta = edge_it->second;
    }
    spec.mem = AsInt(RequireField(flow, "mem"), "flows.mem");
    spec.fixed_bank = AsInt(RequireField(flow, "fixed_bank"), "flows.fixed_bank");
    spec.fp = AsInt(RequireField(flow, "fp"), "flows.fp");
    spec.initial_time = AsInt(RequireField(flow, "initial_time"), "flows.initial_time");
    spec.w_off = AsInt(RequireField(flow, "w_off"), "flows.w_off");
    spec.w_dur = AsInt(RequireField(flow, "w_dur"), "flows.w_dur");
    spec.r_off = AsInt(RequireField(flow, "r_off"), "flows.r_off");
    spec.r_dur = AsInt(RequireField(flow, "r_dur"), "flows.r_dur");
    spec.write_resource =
        AsInt(RequireField(flow, "write_resource"), "flows.write_resource");
    spec.read_resource =
        AsInt(RequireField(flow, "read_resource"), "flows.read_resource");
    prob.flows.push_back(spec);
  }

  auto vb_it = root.object_value.find("versioned_buffers");
  if (vb_it != root.object_value.end()) {
    Check(vb_it->second.type == JsonValue::Type::kArray,
          "versioned_buffers must be an array");
    for (const JsonValue& item : vb_it->second.array_value) {
      prob.versioned_buffer_names.push_back(AsString(item, "versioned_buffers[]"));
    }
  }

  Check(static_cast<int>(prob.P.size()) == prob.N, "P size does not match N");
  return prob;
}

int ResourceLowerBound(const Problem& prob) {
  int lb = 1;
  for (int r : prob.R) {
    int cap = prob.cap.count(r) ? prob.cap.at(r) : 1;
    if (cap <= 0) continue;
    long long total = 0;
    for (int i = 0; i < prob.N; ++i) {
      if (CommandUsesResource(prob.P[i], r)) total += prob.P[i].latency;
    }
    lb = std::max(lb, std::max(1, static_cast<int>((total + cap - 1) / cap)));
  }
  return lb;
}

HighsInt AddCol(Highs& highs, double lower, double upper, double cost, bool is_integer) {
  HighsStatus st = highs.addCol(cost, lower, upper, 0, nullptr, nullptr);
  Check(st == HighsStatus::kOk, "HiGHS addCol failed");
  HighsInt col = highs.getNumCol() - 1;
  if (is_integer) highs.changeColIntegrality(col, HighsVarType::kInteger);
  return col;
}

HighsStatus AddRow(Highs& highs, double lower, double upper,
                   const std::vector<HighsInt>& idx,
                   const std::vector<double>& val) {
  const HighsInt* idx_ptr = idx.empty() ? nullptr : idx.data();
  const double* val_ptr = val.empty() ? nullptr : val.data();
  return highs.addRow(lower, upper, static_cast<HighsInt>(idx.size()), idx_ptr, val_ptr);
}

void MergeLinearTerms(const std::vector<HighsInt>& idx,
                      const std::vector<double>& val,
                      std::vector<HighsInt>& merged_idx,
                      std::vector<double>& merged_val) {
  std::map<HighsInt, double> acc;
  for (size_t k = 0; k < idx.size(); ++k) acc[idx[k]] += val[k];
  merged_idx.clear();
  merged_val.clear();
  for (const auto& kv : acc) {
    if (kv.second == 0.0) continue;
    merged_idx.push_back(kv.first);
    merged_val.push_back(kv.second);
  }
}

void AddLeq(Highs& highs, const std::vector<HighsInt>& idx,
            const std::vector<double>& val, double rhs) {
  std::vector<HighsInt> merged_idx;
  std::vector<double> merged_val;
  MergeLinearTerms(idx, val, merged_idx, merged_val);
  if (merged_idx.empty()) {
    if (0.0 > rhs) AddRow(highs, 1.0, 0.0, {}, {});
    return;
  }
  AddRow(highs, -kHighsInf, rhs, merged_idx, merged_val);
}

void AddEq(Highs& highs, const std::vector<HighsInt>& idx,
           const std::vector<double>& val, double rhs) {
  std::vector<HighsInt> merged_idx;
  std::vector<double> merged_val;
  MergeLinearTerms(idx, val, merged_idx, merged_val);
  AddRow(highs, rhs, rhs, merged_idx, merged_val);
}

void BuildVectorIssueGap(Highs& highs, const Problem& prob, int II,
                         const ModelVars& vars) {
  for (int i = 0; i < prob.N; ++i) {
    if (!CommandUsesResource(prob.P[i], static_cast<int>(IlpResourceType::kVectorCore))) {
      continue;
    }
    int dur = prob.P[i].latency;
    for (int s = 0; s < II; ++s) {
      std::vector<HighsInt> idx;
      std::vector<double> val;
      for (int k = 0; k < prob.N; ++k) {
        idx.push_back(vars.col_x[k][s]);
        val.push_back(1.0);
      }
      for (int st = 0; st < II; ++st) {
        bool blocked = false;
        for (int u = st + 1; u < st + dur; ++u) {
          if (u % II == s) {
            blocked = true;
            break;
          }
        }
        if (blocked) {
          idx.push_back(vars.col_x[i][st]);
          val.push_back(static_cast<double>(prob.N));
        }
      }
      AddLeq(highs, idx, val, static_cast<double>(prob.N));
    }
  }
}

ModelVars BuildModel(Highs& highs, const Problem& prob, int II, bool optimize_t,
                     int threads, bool enable_memory_capacity,
                     bool enable_vector_issue_gap) {
  highs.clear();
  highs.setOptionValue("output_flag", true);
  highs.setOptionValue("log_to_console", true);
  highs.setOptionValue("mip_report_level", 2);
  highs.setOptionValue("threads", threads);
  highs.setOptionValue("parallel", "on");
  highs.changeObjectiveSense(ObjSense::kMinimize);

  int max_delta = 0;
  int max_latency = 0;
  for (const auto& kv : prob.delta) max_delta = std::max(max_delta, kv.second);
  for (const auto& spec : prob.P) max_latency = std::max(max_latency, spec.latency);
  int time_ub = prob.Tmax + max_delta * II + max_latency;
  int slot_period = 2 * II;
  int q_ub = CeilDiv(time_ub + slot_period, slot_period);
  auto [wsram_cap, asram_cap] = GetBankCapacity();

  ModelVars vars;
  vars.col_t.resize(prob.N);
  vars.col_y.resize(prob.N);
  vars.col_m.resize(prob.N);
  vars.col_x.assign(prob.N, std::vector<HighsInt>(II, -1));
  vars.col_a.assign(prob.N, std::vector<HighsInt>(II, -1));

  for (int v = 0; v < static_cast<int>(prob.flows.size()); ++v) {
    Check(!prob.flows[v].resident,
          "resident flows are not supported by the standalone ILP tool");
    vars.internal_flow_ids.push_back(v);
  }

  for (int i = 0; i < prob.N; ++i) {
    vars.col_t[i] = AddCol(highs, 0, time_ub, 0, true);
    vars.col_y[i] = AddCol(highs, 0, time_ub, 0, true);
    vars.col_m[i] = AddCol(highs, 0, II - 1, 0, true);
  }
  for (int i = 0; i < prob.N; ++i) {
    for (int s = 0; s < II; ++s) vars.col_x[i][s] = AddCol(highs, 0, 1, 0, true);
  }
  for (int i = 0; i < prob.N; ++i) {
    int ub = CeilDiv(prob.P[i].latency, II);
    for (int s = 0; s < II; ++s) vars.col_a[i][s] = AddCol(highs, 0, ub, 0, true);
  }
  vars.col_T = AddCol(highs, 0, time_ub, optimize_t ? 1.0 : 0.0, true);

  for (int i = 0; i < prob.N; ++i) {
    std::vector<HighsInt> idx1;
    std::vector<double> val1;
    for (int s = 0; s < II; ++s) {
      idx1.push_back(vars.col_x[i][s]);
      val1.push_back(1.0);
    }
    AddEq(highs, idx1, val1, 1.0);

    std::vector<HighsInt> idx2{vars.col_m[i]};
    std::vector<double> val2{1.0};
    for (int s = 0; s < II; ++s) {
      idx2.push_back(vars.col_x[i][s]);
      val2.push_back(-static_cast<double>(s));
    }
    AddEq(highs, idx2, val2, 0.0);

    AddEq(highs, {vars.col_t[i], vars.col_y[i], vars.col_m[i]},
          {1.0, -static_cast<double>(II), -1.0}, 0.0);
  }

  for (int i = 0; i < prob.N; ++i) {
    int dur = prob.P[i].latency;
    for (int s = 0; s < II; ++s) {
      std::vector<HighsInt> idx{vars.col_a[i][s]};
      std::vector<double> val{1.0};
      for (int st = 0; st < II; ++st) {
        int rel = PositiveMod(s - st, II);
        int cnt = rel < dur ? CeilDiv(dur - rel, II) : 0;
        if (cnt != 0) {
          idx.push_back(vars.col_x[i][st]);
          val.push_back(-static_cast<double>(cnt));
        }
      }
      AddEq(highs, idx, val, 0.0);
    }
  }

  for (const auto& e : prob.dep_edges) {
    int i = e.first;
    int j = e.second;
    int d = prob.P[i].latency;
    int delta = prob.delta.at(EdgeKey(i, j));
    if (i == j) {
      if (d > delta * II) AddRow(highs, 1.0, 0.0, {}, {});
      continue;
    }
    AddLeq(highs, {vars.col_t[i], vars.col_t[j]}, {1.0, -1.0},
           static_cast<double>(delta * II - d));
  }

  for (int i = 0; i < prob.N; ++i) {
    AddLeq(highs, {vars.col_t[i], vars.col_T}, {1.0, -1.0},
           static_cast<double>(-prob.P[i].latency));
  }

  if (enable_vector_issue_gap) {
    BuildVectorIssueGap(highs, prob, II, vars);
  }

  for (int r : prob.R) {
    int cap = prob.cap.count(r) ? prob.cap.at(r) : 1;
    for (int s = 0; s < II; ++s) {
      std::vector<HighsInt> idx;
      std::vector<double> val;
      for (int i = 0; i < prob.N; ++i) {
        if (CommandUsesResource(prob.P[i], r)) {
          idx.push_back(vars.col_a[i][s]);
          val.push_back(1.0);
        }
      }
      AddLeq(highs, idx, val, static_cast<double>(cap));
    }
  }

  const int internal_count = static_cast<int>(vars.internal_flow_ids.size());
  std::cerr << "[ILP] bank_var_count legacy="
            << EstimateLegacyBankVarCount(internal_count, II, enable_memory_capacity)
            << " new="
            << EstimateNewBankVarCount(internal_count, II, enable_memory_capacity)
            << " delta="
            << (EstimateNewBankVarCount(internal_count, II, enable_memory_capacity) -
                EstimateLegacyBankVarCount(internal_count, II, enable_memory_capacity))
            << "\n";

  vars.col_z.resize(internal_count);
  for (int vv = 0; vv < internal_count; ++vv) {
    vars.col_z[vv] = AddCol(highs, 0, 1, 0, true);
  }

  auto bank_build_begin = std::chrono::steady_clock::now();
  for (int a = 0; a < internal_count; ++a) {
    const auto& write_flow = prob.flows[vars.internal_flow_ids[a]];
    if (write_flow.write_resource < 0) continue;
    for (int b = 0; b < internal_count; ++b) {
      if (a == b) continue;
      const auto& read_flow = prob.flows[vars.internal_flow_ids[b]];
      if (read_flow.read_resource < 0) continue;
      if (write_flow.mem != read_flow.mem) continue;

      for (int prod_slot = 0; prod_slot < II; ++prod_slot) {
        int write_start_slot = PositiveMod(prod_slot + write_flow.w_off, II);
        int write_parity_flip = ((prod_slot + write_flow.w_off) / II) & 1;
        std::map<int, int> write_slot_rho =
            BuildSlotRhoMap(write_start_slot, write_flow.w_dur, II);
        std::vector<int> diff_cons_slots;
        std::vector<int> same_cons_slots;
        std::vector<int> impossible_cons_slots;
        for (int cons_slot = 0; cons_slot < II; ++cons_slot) {
          int read_start_slot =
              PositiveMod(cons_slot + read_flow.delta * II + read_flow.r_off, II);
          int read_parity_flip = write_parity_flip;
          bool saw_same = false;
          bool saw_diff = false;
          for (int step = 0; step < read_flow.r_dur; ++step) {
            int slot = (read_start_slot + step) % II;
            auto it = write_slot_rho.find(slot);
            if (it == write_slot_rho.end()) continue;
            int read_rho = WrapBit(read_start_slot, slot) ^ read_parity_flip;
            if (it->second == read_rho) {
              saw_same = true;
            } else {
              saw_diff = true;
            }
            if (saw_same && saw_diff) break;
          }
          BankConflictType conflict = BankConflictType::kNone;
          if (saw_same && saw_diff) {
            conflict = BankConflictType::kImpossible;
          } else if (saw_same) {
            conflict = BankConflictType::kNeedDifferent;
          } else if (saw_diff) {
            conflict = BankConflictType::kNeedSame;
          }
          if (conflict == BankConflictType::kNone) continue;
          if (conflict == BankConflictType::kNeedDifferent) {
            diff_cons_slots.push_back(cons_slot);
          } else if (conflict == BankConflictType::kNeedSame) {
            same_cons_slots.push_back(cons_slot);
          } else if (conflict == BankConflictType::kImpossible) {
            impossible_cons_slots.push_back(cons_slot);
          }
        }

        HighsInt x_prod = vars.col_x[write_flow.prod][prod_slot];
        HighsInt z_write_ping = vars.col_z[a];
        HighsInt z_read_ping = vars.col_z[b];

        if (!diff_cons_slots.empty()) {
          std::vector<HighsInt> idx{x_prod, z_write_ping, z_read_ping};
          std::vector<double> val{1.0, -1.0, -1.0};
          for (int cons_slot : diff_cons_slots) {
            idx.push_back(vars.col_x[read_flow.cons][cons_slot]);
            val.push_back(1.0);
          }
          AddLeq(highs, idx, val, 1.0);

          idx = {x_prod, z_write_ping, z_read_ping};
          val = {1.0, 1.0, 1.0};
          for (int cons_slot : diff_cons_slots) {
            idx.push_back(vars.col_x[read_flow.cons][cons_slot]);
            val.push_back(1.0);
          }
          AddLeq(highs, idx, val, 3.0);
        }

        if (!same_cons_slots.empty()) {
          std::vector<HighsInt> idx{x_prod, z_write_ping, z_read_ping};
          std::vector<double> val{1.0, 1.0, -1.0};
          for (int cons_slot : same_cons_slots) {
            idx.push_back(vars.col_x[read_flow.cons][cons_slot]);
            val.push_back(1.0);
          }
          AddLeq(highs, idx, val, 2.0);

          idx = {x_prod, z_write_ping, z_read_ping};
          val = {1.0, -1.0, 1.0};
          for (int cons_slot : same_cons_slots) {
            idx.push_back(vars.col_x[read_flow.cons][cons_slot]);
            val.push_back(1.0);
          }
          AddLeq(highs, idx, val, 2.0);
        }

        if (!impossible_cons_slots.empty()) {
          std::vector<HighsInt> idx{x_prod};
          std::vector<double> val{1.0};
          for (int cons_slot : impossible_cons_slots) {
            idx.push_back(vars.col_x[read_flow.cons][cons_slot]);
            val.push_back(1.0);
          }
          AddLeq(highs, idx, val, 1.0);
        }
      }
    }
  }
  auto bank_build_end = std::chrono::steady_clock::now();
  double bank_build_elapsed =
      std::chrono::duration<double>(bank_build_end - bank_build_begin).count();
  std::cerr << "[ILP] bank_constraint_build_elapsed=" << bank_build_elapsed << "s\n";

  return vars;
}

SolveResult SolveFixedII(const Problem& prob, int II, bool optimize_t,
                         int threads, bool enable_memory_capacity,
                         bool enable_vector_issue_gap) {
  auto solve_begin = std::chrono::steady_clock::now();
  std::cerr << "[ILP] start solve II=" << II
            << " optimize_t=" << optimize_t
            << " memory_capacity=" << enable_memory_capacity
            << " vector_issue_gap=" << enable_vector_issue_gap
            << " N=" << prob.N
            << " edges=" << prob.dep_edges.size()
            << " flows=" << prob.flows.size() << "\n";

  Highs highs;
  ModelVars vars = BuildModel(highs, prob, II, optimize_t, threads,
                              enable_memory_capacity, enable_vector_issue_gap);
  highs.run();
  if (highs.getModelStatus() != HighsModelStatus::kOptimal) return {};

  const HighsSolution& sol = highs.getSolution();
  SolveResult res;
  res.ok = true;
  res.II = II;
  res.memory_capacity_enabled = enable_memory_capacity;
  res.vector_issue_gap_enabled = enable_vector_issue_gap;
  res.bank_slot_period = 2 * II;
  if (!optimize_t) return res;

  res.t.resize(prob.N);
  res.m.resize(prob.N);
  res.y.resize(prob.N);
  for (int i = 0; i < prob.N; ++i) {
    res.t[i] = static_cast<int>(std::llround(sol.col_value[vars.col_t[i]]));
    res.m[i] = static_cast<int>(std::llround(sol.col_value[vars.col_m[i]]));
    res.y[i] = static_cast<int>(std::llround(sol.col_value[vars.col_y[i]]));
  }
  res.makespan = static_cast<int>(std::llround(sol.col_value[vars.col_T]));
  res.internal_flow_ids = vars.internal_flow_ids;
  res.z_bank.resize(vars.internal_flow_ids.size(), 0);
  for (int vv = 0; vv < static_cast<int>(vars.internal_flow_ids.size()); ++vv) {
    res.z_bank[vv] = static_cast<int>(std::llround(sol.col_value[vars.col_z[vv]]));
  }

  auto solve_end = std::chrono::steady_clock::now();
  double elapsed = std::chrono::duration<double>(solve_end - solve_begin).count();
  std::cerr << "[II=" << II << "] solve_elapsed=" << elapsed << "s\n";
  return res;
}

SolveResult FindMinimalII(const Problem& prob, int threads, bool enable_memory_capacity,
                          bool enable_vector_issue_gap) {
  int lb = std::max(1, ResourceLowerBound(prob));
  int search_begin = std::max(1, lb);
  int search_end = std::max(search_begin, std::max(1, prob.Tmax));
  constexpr int kInitialWindowSpan = 10;
  int best_ii = -1;

  for (int window_l = search_begin; window_l <= search_end;
       window_l += kInitialWindowSpan + 1) {
    int window_r = std::min(search_end, window_l + kInitialWindowSpan);
    int l = window_l;
    int r = window_r;
    int window_best = -1;
    while (l <= r) {
      int mid = (l + r) / 2;
      SolveResult feas =
          SolveFixedII(prob, mid, false, threads, enable_memory_capacity,
                       enable_vector_issue_gap);
      if (feas.ok) {
        window_best = mid;
        r = mid - 1;
      } else {
        l = mid + 1;
      }
    }
    if (window_best >= 0) {
      best_ii = window_best;
      break;
    }
  }
  if (best_ii < 0) return {};
  return SolveFixedII(prob, best_ii, true, threads, enable_memory_capacity,
                      enable_vector_issue_gap);
}

SolutionVerifyResult VerifySolution(const Problem& prob, const SolveResult& sol,
                                    bool enable_vector_issue_gap) {
  SolutionVerifyResult result;
  if (!sol.ok) {
    result.ok = false;
    result.errors.push_back("solver returned non-ok solution");
    return result;
  }
  if (sol.II <= 0) {
    result.ok = false;
    result.node_time_ok = false;
    result.errors.push_back("II must be positive");
    return result;
  }

  std::unordered_map<int, int> internal_pos;
  for (int i = 0; i < static_cast<int>(sol.internal_flow_ids.size()); ++i) {
    internal_pos[sol.internal_flow_ids[i]] = i;
  }

  auto fail = [&](bool* flag, std::string msg) {
    if (flag) *flag = false;
    result.ok = false;
    result.errors.push_back(std::move(msg));
  };

  int bank_slot_period = sol.bank_slot_period > 0 ? sol.bank_slot_period : (2 * sol.II);

  for (int i = 0; i < prob.N; ++i) {
    if (sol.m[i] < 0 || sol.m[i] >= sol.II) {
      fail(&result.node_time_ok, "node " + std::to_string(i) + " has invalid slot");
    }
    if (sol.t[i] != sol.y[i] * sol.II + sol.m[i]) {
      fail(&result.node_time_ok, "node " + std::to_string(i) + " violates t=y*II+m");
    }
    if (PositiveMod(sol.t[i], sol.II) != sol.m[i]) {
      fail(&result.node_time_ok, "node " + std::to_string(i) + " folded slot mismatch");
    }
    if (sol.t[i] + prob.P[i].latency > sol.makespan) {
      fail(&result.node_time_ok, "node " + std::to_string(i) + " finishes after makespan");
    }
  }

  for (const auto& e : prob.dep_edges) {
    int src = e.first;
    int dst = e.second;
    int delta = prob.delta.at(EdgeKey(src, dst));
    int lhs = sol.t[dst] - sol.t[src];
    int rhs = prob.P[src].latency - delta * sol.II;
    if (lhs < rhs) {
      fail(&result.dependency_ok,
           "dependency violated " + std::to_string(src) + "->" + std::to_string(dst));
    }
  }

  for (int i = 0; i < prob.N; ++i) {
    for (int r : prob.P[i].resources) {
      for (int s = 0; s < sol.II; ++s) {
        result.resource_slot_load[r][s] +=
            ComputeFoldedOccupancy(sol.t[i], prob.P[i].latency, sol.II, s);
      }
    }
  }

  for (int r : prob.R) {
    int cap = prob.cap.count(r) ? prob.cap.at(r) : 1;
    for (int s = 0; s < sol.II; ++s) {
      int use = result.resource_slot_load[r].count(s) ? result.resource_slot_load[r][s] : 0;
      if (use > cap) {
        fail(&result.resource_slot_ok,
             "resource slot overflow " + ResourceName(r) + " slot=" + std::to_string(s));
      }
    }
  }

  if (enable_vector_issue_gap) {
    for (int i = 0; i < prob.N; ++i) {
      if (!CommandUsesResource(prob.P[i], static_cast<int>(IlpResourceType::kVectorCore))) {
        continue;
      }
      int start_slot = sol.m[i];
      int dur = prob.P[i].latency;
      for (int step = 1; step < dur; ++step) {
        int blocked_slot = (start_slot + step) % sol.II;
        for (int j = 0; j < prob.N; ++j) {
          if (sol.m[j] == blocked_slot) {
            fail(&result.vector_issue_gap_ok,
                 "vector issue gap violated by node " + std::to_string(i));
          }
        }
      }
    }
  }

  for (int a = 0; a < static_cast<int>(prob.flows.size()); ++a) {
    const auto& write_flow = prob.flows[a];
    if (write_flow.write_resource < 0) continue;
    auto it_a = internal_pos.find(a);
    if (it_a == internal_pos.end()) continue;
    int z_write = sol.z_bank[it_a->second];

    for (int b = 0; b < static_cast<int>(prob.flows.size()); ++b) {
      if (a == b) continue;
      const auto& read_flow = prob.flows[b];
      if (read_flow.read_resource < 0) continue;
      if (write_flow.mem != read_flow.mem) continue;
      auto it_b = internal_pos.find(b);
      if (it_b == internal_pos.end()) continue;
      int z_read = sol.z_bank[it_b->second];

      int write_start_slot = PositiveMod(sol.m[write_flow.prod] + write_flow.w_off, sol.II);
      int write_parity_flip = ((sol.m[write_flow.prod] + write_flow.w_off) / sol.II) & 1;
      int read_start_slot =
          PositiveMod(sol.m[read_flow.cons] + read_flow.delta * sol.II + read_flow.r_off, sol.II);
      BankConflictType conflict =
          AnalyzeWriteReadConflict(write_start_slot, write_flow.w_dur, write_parity_flip,
                                   read_start_slot, read_flow.r_dur, write_parity_flip,
                                   sol.II);
      if (conflict == BankConflictType::kNeedDifferent && z_write == z_read) {
        fail(&result.bank_port_ok,
             "bank port conflict requires different banks between flow " +
                 std::to_string(a) + " and flow " + std::to_string(b));
      }
      if (conflict == BankConflictType::kNeedSame && z_write != z_read) {
        fail(&result.bank_port_ok,
             "bank port conflict requires same banks between flow " +
                 std::to_string(a) + " and flow " + std::to_string(b));
      }
      if (conflict == BankConflictType::kImpossible) {
        fail(&result.bank_port_ok,
             "bank port conflict impossible between flow " + std::to_string(a) +
                 " and flow " + std::to_string(b));
      }
    }
  }

  return result;
}

std::string BuildSolutionJson(const Problem& prob, const SolveResult& sol,
                              const SolutionVerifyResult& verify) {
  std::ostringstream out;
  std::unordered_map<int, int> internal_pos;
  for (int i = 0; i < static_cast<int>(sol.internal_flow_ids.size()); ++i) {
    internal_pos[sol.internal_flow_ids[i]] = i;
  }
  int bank_slot_period = sol.bank_slot_period > 0 ? sol.bank_slot_period : (2 * sol.II);

  out << std::boolalpha;
  out << "{\n";
  out << "  \"ii\": " << sol.II << ",\n";
  out << "  \"makespan\": " << sol.makespan << ",\n";
  out << "  \"memory_capacity_enabled\": " << sol.memory_capacity_enabled << ",\n";
  out << "  \"vector_issue_gap_enabled\": " << sol.vector_issue_gap_enabled << ",\n";
  out << "  \"bank_slot_period\": " << bank_slot_period << ",\n";
  auto [wsram_cap, asram_cap] = GetBankCapacity();
  out << "  \"bank_capacity\": {\"wsram\": " << wsram_cap
      << ", \"asram\": " << asram_cap << "},\n";
  out << "  \"nodes\": {\n";
  for (int i = 0; i < prob.N; ++i) {
    out << "    ";
    WriteJsonString(out, std::to_string(i));
    out << ": {\"start\": " << sol.t[i]
        << ", \"slot\": " << sol.m[i]
        << ", \"iteration\": " << sol.y[i]
        << ", \"name\": ";
    WriteJsonString(out, prob.P[i].name);
    out << ", \"phases\": [";
    for (size_t p = 0; p < prob.P[i].resources.size(); ++p) {
      if (p != 0) out << ", ";
      out << "{";
      out << "\"phase_id\": " << p;
      out << ", \"resource_name\": ";
      WriteJsonString(out, ResourceName(prob.P[i].resources[p]));
      out << ", \"start\": " << sol.t[i];
      out << ", \"end\": " << (sol.t[i] + prob.P[i].latency);
      out << ", \"duration\": " << prob.P[i].latency;
      out << "}";
    }
    out << "]}";
    out << (i + 1 == prob.N ? "\n" : ",\n");
  }
  out << "  },\n";

  out << "  \"flows\": [";
  for (int v = 0; v < static_cast<int>(prob.flows.size()); ++v) {
    const auto& flow = prob.flows[v];
    int prod_start = sol.t[flow.prod] + flow.w_off;
    int prod_end = prod_start + flow.w_dur;
    int cons_start = sol.t[flow.cons] + flow.delta * sol.II + flow.r_off;
    int cons_end = cons_start + flow.r_dur;
    int release_time = cons_end;
    int start_bank = sol.z_bank[internal_pos.at(v)];
    if (v != 0) out << ", ";
    out << "{";
    out << "\"idx\": " << v;
    out << ", \"prod\": " << flow.prod;
    out << ", \"cons\": " << flow.cons;
    out << ", \"delta\": " << flow.delta;
    out << ", \"memory_name\": ";
    WriteJsonString(out, MemName(flow.mem));
    out << ", \"start_bank\": ";
    WriteJsonString(out, BankName(start_bank));
    out << ", \"bank\": ";
    WriteJsonString(out, BankName(start_bank));
    out << ", \"write_time\": " << prod_start;
    out << ", \"write_end\": " << prod_end;
    out << ", \"read_time\": " << cons_start;
    out << ", \"read_end\": " << cons_end;
    out << ", \"release_time\": " << release_time;
    out << ", \"write_resource\": " << flow.write_resource;
    out << ", \"read_resource\": " << flow.read_resource;
    out << "}";
  }
  out << "],\n";

  out << "  \"verify\": {";
  out << "\"ok\": " << verify.ok;
  out << ", \"node_time_ok\": " << verify.node_time_ok;
  out << ", \"dependency_ok\": " << verify.dependency_ok;
  out << ", \"resource_slot_ok\": " << verify.resource_slot_ok;
  out << ", \"vector_issue_gap_ok\": " << verify.vector_issue_gap_ok;
  out << ", \"bank_slot_ok\": " << verify.bank_slot_ok;
  out << ", \"bank_port_ok\": " << verify.bank_port_ok;
  out << ", \"errors\": [";
  for (size_t i = 0; i < verify.errors.size(); ++i) {
    if (i != 0) out << ", ";
    WriteJsonString(out, verify.errors[i]);
  }
  out << "]},\n";
  out << "  \"bank_load\": {}\n";
  out << "}\n";
  return out.str();
}

void PrintUsage(const char* argv0) {
  std::cerr
      << "Usage: " << argv0
      << " <problem.json> [solution.json] [--threads N] [--fixed-ii N]"
      << " [--disable-memory-capacity] [--disable-vector-issue-gap]\n";
}

}  // namespace

int main(int argc, char** argv) {
  auto total_begin = std::chrono::steady_clock::now();
  try {
    if (argc < 2) {
      PrintUsage(argv[0]);
      return 2;
    }

    std::string problem_path;
    std::string solution_path = "ilp_solution.json";
    int threads = GetEnvInt("HIGHS_THREADS", 20);
    int fixed_ii = -1;
    bool enable_memory_capacity = EnableMemoryCapacityModeling();
    bool enable_vector_issue_gap = true;

    for (int i = 1; i < argc; ++i) {
      std::string arg = argv[i];
      if (arg == "--threads") {
        Check(i + 1 < argc, "--threads requires a value");
        threads = std::stoi(argv[++i]);
      } else if (arg == "--fixed-ii") {
        Check(i + 1 < argc, "--fixed-ii requires a value");
        fixed_ii = std::stoi(argv[++i]);
      } else if (arg == "--disable-memory-capacity") {
        enable_memory_capacity = false;
      } else if (arg == "--disable-vector-issue-gap") {
        enable_vector_issue_gap = false;
      } else if (problem_path.empty()) {
        problem_path = arg;
      } else if (solution_path == "ilp_solution.json") {
        solution_path = arg;
      } else {
        Fail("Unexpected argument: " + arg);
      }
    }

    Check(!problem_path.empty(), "Missing problem.json path");
    JsonValue root = JsonParser(ReadTextFile(problem_path)).Parse();
    Problem prob = ParseProblem(root);

    SolveResult sol =
        fixed_ii > 0 ? SolveFixedII(prob, fixed_ii, true, threads,
                                    enable_memory_capacity, enable_vector_issue_gap)
                     : FindMinimalII(prob, threads, enable_memory_capacity,
                                     enable_vector_issue_gap);
    Check(sol.ok, "ILP solve failed");

    SolutionVerifyResult verify =
        VerifySolution(prob, sol, enable_vector_issue_gap);
    std::string solution_json = BuildSolutionJson(prob, sol, verify);
    WriteTextFile(solution_path, solution_json);
    auto total_end = std::chrono::steady_clock::now();
    double total_elapsed = std::chrono::duration<double>(total_end - total_begin).count();

    std::cerr << "Solved II=" << sol.II
              << " makespan=" << sol.makespan
              << " verify_ok=" << verify.ok
              << " output=" << solution_path
              << " total_elapsed=" << total_elapsed << "s\n";
    return verify.ok ? 0 : 1;
  } catch (const std::exception& e) {
    auto total_end = std::chrono::steady_clock::now();
    double total_elapsed = std::chrono::duration<double>(total_end - total_begin).count();
    std::cerr << "Error: " << e.what() << " total_elapsed=" << total_elapsed << "s\n";
    return 1;
  }
}
