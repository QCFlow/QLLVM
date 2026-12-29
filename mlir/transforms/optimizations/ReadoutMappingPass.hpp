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
 * MLIR mapping pass: choose the physical qubits for this circuit.
 *
 * Runs after gate optimization and before LLVM lowering, while q.qalloc still
 * records the logical register width. The selected qubits are the preferred
 * initial region. When the region has no idle qubit, SABRE routes on the full
 * coupling map and may leave it; a larger region stays closed.
 *******************************************************************************/
#pragma once

#include "mlir/Pass/Pass.h"

#include <utility>
#include <vector>

namespace qllvm {

struct ReadoutMappingPass
    : public mlir::PassWrapper<ReadoutMappingPass,
                               mlir::OperationPass<mlir::ModuleOp>> {
  ReadoutMappingPass(std::vector<std::pair<int, int>> edges,
                     std::vector<double> fidelity,
                     std::vector<int>* physicalQubits,
                     std::vector<double> twoQubitError = {})
      : edges_(std::move(edges)),
        fidelity_(std::move(fidelity)),
        twoQubitError_(std::move(twoQubitError)),
        physicalQubits_(physicalQubits) {}

  void runOnOperation() final;

 private:
  std::vector<std::pair<int, int>> edges_;
  std::vector<double> fidelity_;
  std::vector<double> twoQubitError_;
  std::vector<int>* physicalQubits_ = nullptr;
};

}  // namespace qllvm
