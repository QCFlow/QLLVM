/*******************************************************************************
 * LQCloud calibration JSON (qubit_metrics / coupler_metrics).
 ******************************************************************************/
#include "LqcloudCalib.hpp"

#include <llvm/Support/JSON.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace qllvm {

namespace {

const llvm::json::Object* asObject(const llvm::json::Value& v) {
  return v.getAsObject();
}

const llvm::json::Array* asArray(const llvm::json::Value& v) {
  return v.getAsArray();
}

double getDouble(const llvm::json::Object& o, llvm::StringRef key,
                 double fallback) {
  auto it = o.find(key);
  if (it == o.end()) return fallback;
  if (auto n = it->second.getAsNumber()) return *n;
  return fallback;
}

std::optional<int> parseLogicalKey(llvm::StringRef key) {
  if (key.empty()) return std::nullopt;
  if (key[0] == 'q' && key.size() > 1) {
    int v = 0;
    llvm::StringRef rest = key.drop_front();
    for (char c : rest) {
      if (c < '0' || c > '9') return std::nullopt;
      v = v * 10 + (c - '0');
    }
    return v;
  }
  int v = 0;
  for (char c : key) {
    if (c < '0' || c > '9') return std::nullopt;
    v = v * 10 + (c - '0');
  }
  return v;
}

}  // namespace

bool LqcloudCalib::loadFromFile(const std::string& path) {
  byLogical_.clear();
  czByCouplerKey_.clear();
  couplingEdges_.clear();
  loaded_ = false;
  path_ = path;

  std::ifstream ifs(path);
  if (!ifs) return false;
  std::stringstream buffer;
  buffer << ifs.rdbuf();
  auto parsed = llvm::json::parse(buffer.str());
  if (!parsed) return false;
  const llvm::json::Object* root = asObject(*parsed);
  if (!root) return false;

  const llvm::json::Array* qArr = nullptr;
  if (auto it = root->find("qubit_metrics"); it != root->end())
    qArr = asArray(it->second);
  if (!qArr) {
    if (auto it = root->find("qubits"); it != root->end()) qArr = asArray(it->second);
  }

  if (qArr) {
    int idx = 0;
    for (const llvm::json::Value& qv : *qArr) {
      const llvm::json::Object* qo = asObject(qv);
      if (!qo) continue;
      int logical = getDouble(*qo, "id", static_cast<double>(idx));
      std::string name = std::to_string(static_cast<int>(logical));
      if (auto nit = qo->find("name"); nit != qo->end())
        if (auto s = nit->second.getAsString()) name = s->str();
      ingestQubitEntry(logical, name, qo);
      ++idx;
    }
  } else if (auto it = root->find("qubit_metrics"); it != root->end()) {
    const llvm::json::Object* qmap = asObject(it->second);
    if (qmap) {
      for (auto& kv : *qmap) {
        const llvm::json::Object* qo = asObject(kv.second);
        if (!qo) continue;
        int logical = getDouble(*qo, "id", -1);
        std::string key = kv.first.str();
        if (logical < 0) {
          if (auto opt = parseLogicalKey(key)) logical = *opt;
        }
        if (logical < 0) continue;
        ingestQubitEntry(logical, key, qo);
      }
    }
  }

  const llvm::json::Array* cArr = nullptr;
  if (auto it = root->find("coupler_metrics"); it != root->end())
    cArr = asArray(it->second);
  if (cArr) {
    for (const llvm::json::Value& cv : *cArr) {
      const llvm::json::Object* co = asObject(cv);
      if (co) ingestCouplerEntry(co);
    }
  } else if (auto it = root->find("coupler_metrics"); it != root->end()) {
    const llvm::json::Object* cmap = asObject(it->second);
    if (cmap) {
      for (auto& kv : *cmap) {
        const llvm::json::Object* co = asObject(kv.second);
        if (co) ingestCouplerEntry(co);
      }
    }
  }

  loaded_ = !byLogical_.empty();
  return loaded_;
}

void LqcloudCalib::ingestQubitEntry(int logicalId, const std::string& nameKey,
                                    const void* entryObj) {
  const auto* qo = static_cast<const llvm::json::Object*>(entryObj);
  LqcloudQubitTiming t;
  t.logicalId = logicalId;
  t.name = nameKey;
  if (auto pit = qo->find("pi"); pit != qo->end()) {
    if (const auto* pi = asObject(pit->second))
      t.piLengthNs = getDouble(*pi, "length", t.piLengthNs);
  }
  if (auto pit = qo->find("pih"); pit != qo->end()) {
    if (const auto* pih = asObject(pit->second))
      t.pihLengthNs = getDouble(*pih, "length", t.pihLengthNs);
  } else {
    t.pihLengthNs = t.piLengthNs;
  }
  if (auto pit = qo->find("pi21"); pit != qo->end()) {
    if (const auto* pi21 = asObject(pit->second))
      t.pi21LengthNs = getDouble(*pi21, "length", t.pi21LengthNs);
  } else if (auto pit = qo->find("PiGate21"); pit != qo->end()) {
    if (const auto* pi21 = asObject(pit->second))
      t.pi21LengthNs = getDouble(*pi21, "length", t.pi21LengthNs);
  }
  if (auto rit = qo->find("read"); rit != qo->end()) {
    if (const auto* read = asObject(rit->second)) {
      double ramp = getDouble(*read, "rlength", 200.0);
      double flat = getDouble(*read, "length", 1000.0);
      double decay = getDouble(*read, "photon_decay_time", 100.0);
      t.readWindowNs = ramp + flat + 4.0 + decay + 5000.0;
    }
  }
  if (auto dit = qo->find("discriminator"); dit != qo->end()) {
    if (const auto* disc = asObject(dit->second)) {
      auto inUnit = [](double v) {
        return (v >= 0.0 && v <= 1.0) ? v : -1.0;
      };
      t.readoutF0 = inUnit(getDouble(*disc, "measure_f0", -1.0));
      t.readoutF1 = inUnit(getDouble(*disc, "measure_f1", -1.0));
    }
  }
  byLogical_[logicalId] = t;
}

void LqcloudCalib::ingestCouplerEntry(const void* entryObj) {
  const auto* co = static_cast<const llvm::json::Object*>(entryObj);
  const llvm::json::Array* qubits = nullptr;
  if (auto it = co->find("qubits"); it != co->end()) qubits = asArray(it->second);
  if (!qubits || qubits->size() < 2) return;
  auto n0 = (*qubits)[0].getAsNumber();
  auto n1 = (*qubits)[1].getAsNumber();
  if (!n0 || !n1) return;
  int q0 = static_cast<int>(*n0);
  int q1 = static_cast<int>(*n1);

  double length = defaultCzNs_;
  if (auto it = co->find("CZ"); it != co->end())
    if (const auto* cz = asObject(it->second))
      length = getDouble(*cz, "total_length", length);

  int lo = std::min(q0, q1);
  int hi = std::max(q0, q1);
  std::string k = std::to_string(lo) + "_" + std::to_string(hi);
  if (!czByCouplerKey_.count(k)) couplingEdges_.push_back({lo, hi});
  czByCouplerKey_[k] = length;
}

const LqcloudQubitTiming* LqcloudCalib::qubit(int logicalId) const {
  auto it = byLogical_.find(logicalId);
  return it != byLogical_.end() ? &it->second : nullptr;
}

std::optional<double> LqcloudCalib::czLengthNs(int q0, int q1) const {
  std::string k =
      std::to_string(std::min(q0, q1)) + "_" + std::to_string(std::max(q0, q1));
  auto it = czByCouplerKey_.find(k);
  if (it != czByCouplerKey_.end()) return it->second;
  return defaultCzNs_;
}

}  // namespace qllvm