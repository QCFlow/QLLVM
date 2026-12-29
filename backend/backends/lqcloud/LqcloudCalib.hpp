/*******************************************************************************
 * Load LQCloud qubit_config / QpuParams.to_dict() calibration for pulse timing.
 ******************************************************************************/
#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qllvm {

/// Per-logical-qubit pulse timing hints (nested pi / pih / read from cloud config).
struct LqcloudQubitTiming {
  int logicalId = 0;
  std::string name;
  double piLengthNs = 35.0;
  double pihLengthNs = 35.0;
  double pi21LengthNs = 400.0;
  double readWindowNs = 6000.0;
  /// Assignment probabilities P(0|0) and P(1|1). Negative means absent.
  double readoutF0 = -1.0;
  double readoutF1 = -1.0;

  /// Qiskit readout fidelity (meas0 + meas1) / 2. Negative if neither is set.
  double assignmentFidelity() const {
    if (readoutF0 < 0.0 && readoutF1 < 0.0) return -1.0;
    if (readoutF0 < 0.0) return readoutF1;
    if (readoutF1 < 0.0) return readoutF0;
    return 0.5 * (readoutF0 + readoutF1);
  }
};

class LqcloudCalib {
public:
  bool loadFromFile(const std::string& path);

  const LqcloudQubitTiming* qubit(int logicalId) const;
  std::optional<double> czLengthNs(int q0, int q1) const;

  double defaultPiNs() const { return defaultPiNs_; }
  double defaultCzNs() const { return defaultCzNs_; }

  int qubitCount() const { return static_cast<int>(byLogical_.size()); }

  /// Undirected coupling edges from coupler_metrics[].qubits. Each pair is
  /// stored once, with the smaller id first.
  const std::vector<std::pair<int, int>>& couplingEdges() const {
    return couplingEdges_;
  }

  const std::string& path() const { return path_; }
  bool loaded() const { return loaded_; }

private:
  bool loaded_ = false;
  std::string path_;
  double defaultPiNs_ = 35.0;
  double defaultCzNs_ = 80.0;
  std::unordered_map<int, LqcloudQubitTiming> byLogical_;
  std::unordered_map<std::string, double> czByCouplerKey_;
  std::vector<std::pair<int, int>> couplingEdges_;

  void ingestQubitEntry(int logicalId, const std::string& nameKey,
                        const void* entryObj);
  void ingestCouplerEntry(const void* entryObj);
};

}  // namespace qllvm