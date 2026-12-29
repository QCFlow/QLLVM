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
 * Readout-fidelity connected subgraph for SABRE.
 *
 * Score of a physical patch is the sum of readout errors, the same term
 * mapomatic and Qiskit VF2PostLayout use (readout_error = 1 - (P(0|0)+P(1|1))/2).
 * The patch is grown by the multi-start greedy used in noise-adaptive
 * layout (Murali et al., ASPLOS 2019; smart_pass_manager): from each seed,
 * add the adjacent calibrated qubit with the smallest readout error until
 * the patch has one physical qubit per logical qubit. Extra edges into the
 * patch break ties so SABRE receives a denser induced subgraph.
 *******************************************************************************/
#pragma once

#include <utility>
#include <vector>

namespace qllvm {
namespace sabre {

/// Physical qubits of the best connected patch, sorted. Empty if none exists.
std::vector<int> selectReadoutSubgraph(
    const std::vector<std::pair<int, int>>& edges,
    const std::vector<double>& assignmentFidelity, int logicalQubits,
    const std::vector<double>& twoQubitError = {});

}  // namespace sabre
}  // namespace qllvm
