/*
 * This code is part of QLLVM.
 *
 * (C) Copyright QCFlow 2026.
 *
 * This code is licensed under the Apache License, Version 2.0. You may
 * obtain a copy of this license in the LICENSE file in the root directory
 * of this source tree or at https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Any modifications or derivative works of this code must retain this
 * copyright notice, and modified files need to carry a notice indicating
 * that they have been altered from the originals.
 */
/*******************************************************************************
 * SABRE pass options - coupling map, heuristic, trial counts
 *******************************************************************************/
#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace qllvm {
namespace sabre {

struct SabreOptions {
  std::vector<std::pair<int, int>> couplingEdges;
  std::optional<std::vector<int>> initialLayout;
  std::string kernelName;
  /// Modified 2026-11-20: declaration required by the existing CLI.
  std::string reportPath;
  std::string heuristic = "basic";
  int maxIterations = 3;
  int layoutTrials = 1;
  int swapTrials = 1;
  std::optional<unsigned> seed;
  /// After SABRE, rewrite QIR loads so gates use physical qubit indices.
  bool applyPhysicalLayoutToQir = true;
  /// Assignment fidelity (measure_f0 + measure_f1) / 2, indexed by physical
  /// qubit. Empty disables readout-subgraph selection. Negative means the
  /// qubit has no readout calibration and cannot be chosen.
  std::vector<double> readoutFidelity;
  /// n*n two-qubit proxy errors (row-major). Negative means unknown.
  std::vector<double> twoQubitError;
  int noiseWidth = 0;
  /// Physical qubits SABRE may place used program qubits on. Empty means the
  /// whole coupling map. Size may be smaller than the declared qreg.
  std::vector<int> allowedPhysical;
  /// Execute every currently adjacent front-layer gate, not only the program-order
  /// prefix. The MLIR rewriter emits `schedule` in that order. The LLVM-IR path
  /// keeps the prefix rule so SWAP insertion stays in front of the blocked gate.
  bool flexibleFrontLayer = false;
  /// Lookahead and decay score each layer by its mean distance. The unnormalized
  /// sum lets a 20-gate extended set outweigh the front layer.
  bool normalizeLayerCost = true;
  /// Route with both the summed and the averaged layer cost, and keep the
  /// schedule with fewer SWAPs. Averaging helps dense circuits and adds SWAPs
  /// on some others; the summed score is the one that used to win there.
  bool selectBothLayerCosts = true;
  /// Route in MLIR before the optimization passes (the `-sabre-cpp` flow).
  /// Noise-aware compilation also takes this path when calibration errors or
  /// readout fidelities are supplied.
  bool mapBeforeOptimization = false;

  bool enabled() const { return !couplingEdges.empty(); }
};

}  // namespace sabre
}  // namespace qllvm
