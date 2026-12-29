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
 * Circuit-dependent placement cost (tket NoiseAwarePlacement / Qiskit
 * VF2PostLayout style): readout on measured qubits + two-qubit errors on the
 * interaction graph + a spectator (degree) penalty.
 *******************************************************************************/
#pragma once

#include "qllvm/passes/CircuitExtractor.hpp"
#include "qllvm/passes/CouplingMap.hpp"
#include "qllvm/passes/DeviceNoise.hpp"

#include <utility>
#include <vector>

namespace qllvm {
namespace sabre {

struct CircuitProfile {
  int numQubits = 0;
  int usedCount = 0;
  std::vector<char> used;
  std::vector<char> measured;
  std::vector<std::pair<int, int>> pairs;
  std::vector<int> pairCount;
};

CircuitProfile profileCircuit(const Circuit& circ);

/// Lower is better. Infinite (~1e12) if the layout misses a coupling path.
double layoutCost(const CircuitProfile& profile, const std::vector<int>& layout,
                  const CouplingMap& coupling, const DeviceNoise& noise,
                  int extraSwaps = 0);

int countUsedQubits(const Circuit& circ);

}  // namespace sabre
}  // namespace qllvm
