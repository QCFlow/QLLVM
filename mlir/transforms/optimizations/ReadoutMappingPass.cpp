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

#include "optimizations/ReadoutMappingPass.hpp"
#include "optimizations/ReadoutSubgraph.hpp"

#include "Quantum/QuantumOps.h"
#include "mlir/Dialect/StandardOps/IR/Ops.h"
#include "mlir/IR/BuiltinOps.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <unordered_map>

namespace qllvm {

void ReadoutMappingPass::runOnOperation() {
  if (!physicalQubits_) return;
  physicalQubits_->clear();
  if (edges_.empty() || fidelity_.empty()) return;

  int deviceQubits = 0;
  for (const auto& edge : edges_)
    deviceQubits = std::max(deviceQubits, std::max(edge.first, edge.second) + 1);
  if (deviceQubits <= 0) return;

  // Width is qubits that appear in gates or measurements, not qreg size and
  // not every extract. MQTBench often stores a 6-qubit GHZ in qreg[12].
  auto extractIndex = [](mlir::Value v) -> int {
    auto cst = v.getDefiningOp<mlir::ConstantOp>();
    if (!cst) return -1;
    auto attr = cst.getValue().dyn_cast<mlir::IntegerAttr>();
    return attr ? static_cast<int>(attr.getInt()) : -1;
  };
  int logicalQubits = 0;
  getOperation().walk([&](mlir::FuncOp func) {
    std::unordered_map<void*, int> wireOf;
    func.walk([&](mlir::quantum::ExtractQubitOp ex) {
      int idx = extractIndex(ex.getOperand(1));
      if (idx >= 0) wireOf[ex.qbit().getAsOpaquePointer()] = idx;
    });
    std::vector<char> used;
    auto mark = [&](int idx) {
      if (idx < 0) return;
      if (idx >= (int)used.size()) used.resize(idx + 1, 0);
      used[idx] = 1;
    };
    func.walk([&](mlir::quantum::ValueSemanticsInstOp op) {
      if (op.name() == "barrier") return;
      for (mlir::Value input : op.qubits()) {
        auto it = wireOf.find(input.getAsOpaquePointer());
        if (it != wireOf.end()) mark(it->second);
      }
      auto inputs = op.qubits();
      for (size_t i = 0; i < inputs.size() && i < op.getNumResults(); ++i) {
        auto it = wireOf.find(inputs[i].getAsOpaquePointer());
        if (it != wireOf.end())
          wireOf[op.getResult(i).getAsOpaquePointer()] = it->second;
      }
    });
    func.walk([&](mlir::quantum::InstOp op) {
      if (op.name() != "mz" && op.name() != "measure") return;
      for (mlir::Value q : op.qubits()) {
        auto it = wireOf.find(q.getAsOpaquePointer());
        if (it != wireOf.end()) mark(it->second);
      }
    });
    int width = 0;
    for (char u : used)
      if (u) ++width;
    if (width == 0) {
      func.walk([&](mlir::quantum::QallocOp alloc) {
        width += static_cast<int>(alloc.size().getLimitedValue());
      });
    }
    logicalQubits = std::max(logicalQubits, width);
  });
  if (logicalQubits <= 0) return;
  if (logicalQubits >= deviceQubits) {
    llvm::errs() << "[readout-mapping] circuit already uses every device qubit\n";
    return;
  }

  std::vector<int> patch = sabre::selectReadoutSubgraph(
      edges_, fidelity_, logicalQubits, twoQubitError_);
  if (patch.empty()) {
    llvm::errs() << "[readout-mapping] no connected " << logicalQubits
                 << "-qubit patch; SABRE uses the full coupling map\n";
    return;
  }

  double sum = 0;
  int known = 0;
  for (int q : patch) {
    if (q >= 0 && q < static_cast<int>(fidelity_.size()) && fidelity_[q] >= 0.0) {
      sum += fidelity_[q];
      ++known;
    }
  }
  std::ostringstream msg;
  msg << "[readout-mapping] logical_qubits=" << logicalQubits << " physical";
  for (int q : patch) msg << ' ' << q;
  if (known > 0) {
    msg << std::fixed << std::setprecision(6)
        << " mean_assignment_fidelity=" << (sum / known);
  }
  msg << '\n';
  llvm::errs() << msg.str();
  *physicalQubits_ = std::move(patch);
}

}  // namespace qllvm
