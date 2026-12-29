/*
 * This code is part of QLLVM.
 *
 * (C) Copyright QCFlow 2026.
 *
 * This code is licensed under the Apache License, Version 2.0. You may
 * obtain a copy of the license in the LICENSE file in the root directory
 * of this source tree or at https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Any modifications or derivative works of this code must retain this
 * copyright notice, and modified files need to carry a notice indicating
 * that they have been altered from the originals.
 */
/*******************************************************************************
 * Apply SABRE while qubit extracts are still quantum-dialect operations.
 *******************************************************************************/

#include "SabreMlir.hpp"

#include "Quantum/QuantumOps.h"
#include "mlir/Dialect/StandardOps/IR/Ops.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "qllvm/passes/CouplingMap.hpp"
#include "qllvm/passes/SabreLayout.hpp"
#include "qllvm/passes/SabreOptions.hpp"
#include "qllvm/passes/SabreSwap.hpp"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/raw_ostream.h>

#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qllvm {
namespace sabre {
namespace {

int constIndex(mlir::Value value) {
  auto cst = value.getDefiningOp<mlir::ConstantOp>();
  if (!cst) return -1;
  auto attr = cst.getValue().dyn_cast<mlir::IntegerAttr>();
  if (!attr) return -1;
  return static_cast<int>(attr.getInt());
}

qllvm::sabre::GateKind kindOf(llvm::StringRef name, size_t qubits) {
  if (name == "barrier") return GateKind::Unknown;
  if (name == "cx" || name == "cnot") return GateKind::Cnot;
  if (name == "cz") return GateKind::Cz;
  if (name == "swap") return GateKind::Swap;
  if (name == "cp" || name == "cphase" || name == "cu1" || name == "crz")
    return GateKind::Cp;
  if (name == "measure" || name == "mz") return GateKind::Mz;
  if (name == "reset") return GateKind::Reset;
  if (name == "h") return GateKind::H;
  if (qubits >= 2) return GateKind::Cnot;
  return GateKind::H;
}

// SABRE addresses one flat register. Several QASM qregs become several
// q.qalloc arrays, and leaving them separate made this mapper refuse the
// function. The LLVM fallback then rewrote physical indices onto the first
// array only, so a later register could be measured twice or land on the
// wrong wire. Fold the arrays into the first one, with extract indices
// shifted by the preceding register sizes.
bool mergeQregs(mlir::FuncOp func) {
  if (func.getBody().getBlocks().size() != 1) return false;
  mlir::Block& block = func.getBody().front();
  std::vector<mlir::quantum::QallocOp> allocs;
  for (mlir::Operation& op : block) {
    if (auto alloc = llvm::dyn_cast<mlir::quantum::QallocOp>(&op))
      allocs.push_back(alloc);
  }
  if (allocs.size() <= 1) return true;

  std::unordered_map<void*, int> offsetOf;
  int total = 0;
  for (auto alloc : allocs) {
    int n = static_cast<int>(alloc.size().getLimitedValue());
    if (n <= 0) return false;
    offsetOf[alloc.qubits().getAsOpaquePointer()] = total;
    total += n;
  }

  mlir::quantum::QallocOp merged = allocs.front();
  mlir::OpBuilder builder(func.getContext());
  llvm::SmallVector<mlir::quantum::ExtractQubitOp, 8> extracts;
  for (mlir::Operation& op : block) {
    if (auto ex = llvm::dyn_cast<mlir::quantum::ExtractQubitOp>(&op))
      extracts.push_back(ex);
  }
  for (auto ex : extracts) {
    auto it = offsetOf.find(ex.qreg().getAsOpaquePointer());
    if (it == offsetOf.end()) return false;
    int local = constIndex(ex.idx());
    if (local < 0) return false;
    int flat = it->second + local;
    if (ex.qreg() != merged.qubits()) ex.setOperand(0, merged.qubits());
    if (constIndex(ex.idx()) != flat) {
      builder.setInsertionPoint(ex);
      auto attr = mlir::IntegerAttr::get(ex.idx().getType(), flat);
      auto cst = builder.create<mlir::ConstantOp>(ex.getLoc(), attr);
      ex.setOperand(1, cst.getResult());
    }
  }

  auto i64 = mlir::IntegerType::get(func.getContext(), 64);
  merged->setAttr("size", mlir::IntegerAttr::get(i64, total));

  llvm::SmallVector<mlir::Operation*, 4> dead;
  for (mlir::Operation& op : block) {
    auto dealloc = llvm::dyn_cast<mlir::quantum::DeallocOp>(&op);
    if (!dealloc) continue;
    void* key = dealloc.qubits().getAsOpaquePointer();
    if (dealloc.qubits() != merged.qubits() && offsetOf.count(key))
      dead.push_back(dealloc);
  }
  for (mlir::Operation* op : dead) op->erase();

  for (size_t i = 1; i < allocs.size(); ++i) {
    if (!allocs[i].qubits().use_empty()) return false;
    allocs[i].erase();
  }
  return true;
}

bool mapFunction(mlir::FuncOp func, const SabreOptions& opts) {
  if (!mergeQregs(func)) return false;
  mlir::quantum::QallocOp alloc;
  int nalloc = 0;
  func.walk([&](mlir::quantum::QallocOp op) {
    alloc = op;
    ++nalloc;
  });
  if (nalloc != 1) return false;
  if (func.getBody().getBlocks().size() != 1) return false;

  const int declared = static_cast<int>(alloc.size().getLimitedValue());
  if (declared <= 0) return false;

  std::vector<mlir::quantum::ExtractQubitOp> extracts;
  func.walk([&](mlir::quantum::ExtractQubitOp ex) {
    extracts.push_back(ex);
  });
  for (auto ex : extracts) {
    if (constIndex(ex.getOperand(1)) < 0) return false;
  }

  CouplingMap coupling(opts.couplingEdges);
  if (coupling.numQubits() <= 0 || declared > coupling.numQubits()) return false;

  Circuit circ;
  circ.numQubits = declared;
  std::vector<int> last(declared, -1);
  std::unordered_map<void*, int> wireOf;
  for (auto ex : extracts) {
    int logical = constIndex(ex.getOperand(1));
    if (logical < 0 || logical >= declared) return false;
    wireOf[ex.qbit().getAsOpaquePointer()] = logical;
  }

  std::vector<mlir::quantum::ValueSemanticsInstOp> ops;
  std::vector<std::vector<int>> opQubits;
  bool unresolved = false;
  func.walk([&](mlir::quantum::ValueSemanticsInstOp op) {
    if (unresolved) return;
    std::vector<int> qubits;
    auto inputs = op.qubits();
    qubits.reserve(inputs.size());
    for (mlir::Value input : inputs) {
      auto it = wireOf.find(input.getAsOpaquePointer());
      if (it == wireOf.end()) {
        unresolved = true;
        return;
      }
      qubits.push_back(it->second);
    }
    Gate g;
    g.kind = kindOf(op.name(), qubits.size());
    g.qubits = qubits;
    int gi = static_cast<int>(circ.gates.size());
    circ.successors.resize(gi + 1);
    for (int q : qubits) {
      if (q < 0 || q >= declared) {
        unresolved = true;
        return;
      }
      if (last[q] >= 0) circ.successors[last[q]].push_back(gi);
      last[q] = gi;
    }
    for (size_t i = 0; i < qubits.size() && i < op.getNumResults(); ++i)
      wireOf[op.getResult(i).getAsOpaquePointer()] = qubits[i];
    circ.gates.push_back(std::move(g));
    ops.push_back(op);
    opQubits.push_back(std::move(qubits));
  });
  if (unresolved || circ.gates.empty()) return false;

  // q.mz is not a value-semantics op, so it stays in place. Remember which
  // logical qubit each one measures; after routing it must use that qubit's
  // final wire, not the pre-SWAP value.
  std::vector<std::pair<mlir::quantum::InstOp, int>> measures;
  func.walk([&](mlir::quantum::InstOp op) {
    if (op.name() != "mz" && op.name() != "measure") return;
    if (op.qubits().empty()) return;
    auto it = wireOf.find(op.qubits()[0].getAsOpaquePointer());
    if (it == wireOf.end()) return;
    measures.emplace_back(op, it->second);
  });

  // Swap-free search is limited to allowedPhysical when set. Idle qubits in
  // that patch remain SWAP waypoints for routing.
  SabreOptions routeOpts = opts;
  routeOpts.flexibleFrontLayer = true;
  // Averaged lookahead and the older summed score win on different circuits.
  // Search each one separately. Mixing them inside one layout iteration made
  // both worse. Keep the schedule with fewer SWAPs. Large circuits stay on
  // the averaged score; a second search dominates their compile time.
  auto routeWith = [&](bool normalize, std::vector<int>& layout,
                       SabreSwapResult& routed) {
    SabreOptions once = routeOpts;
    once.selectBothLayerCosts = false;
    once.normalizeLayerCost = normalize;
    SabreLayout layoutPass(coupling, once);
    layout = layoutPass.run(circ);
    if ((int)layout.size() < declared) return false;
    SabreSwap swap(coupling, once);
    routed = swap.run(circ, layout);
    return true;
  };
  std::vector<int> layout;
  SabreSwapResult routed;
  if (!routeWith(true, layout, routed)) return false;
  if (routeOpts.selectBothLayerCosts && routeOpts.heuristic != "basic" &&
      circ.gates.size() < 500) {
    std::vector<int> sumLayout;
    SabreSwapResult sumRouted;
    if (routeWith(false, sumLayout, sumRouted) &&
        sumRouted.insertions.size() < routed.insertions.size()) {
      layout = std::move(sumLayout);
      routed = std::move(sumRouted);
    }
  }

  std::vector<char> seenGate(ops.size(), 0);
  int gateCount = 0;
  bool anySwap = false;
  for (const auto& step : routed.schedule) {
    if (step.isSwap()) {
      anySwap = true;
      continue;
    }
    if (step.gateIndex < 0 || step.gateIndex >= (int)ops.size() ||
        seenGate[step.gateIndex])
      return false;
    seenGate[step.gateIndex] = 1;
    ++gateCount;
  }
  if (gateCount != (int)ops.size()) return false;

  const std::vector<int>& placed =
      routed.routingLayout.size() >= (size_t)declared ? routed.routingLayout
                                                      : layout;
  std::vector<mlir::Value> current(placed.size());
  for (auto ex : extracts) {
    int logical = constIndex(ex.getOperand(1));
    if (logical < 0 || logical >= declared) return false;
    current[logical] = ex.qbit();
  }
  for (const auto& step : routed.schedule) {
    if (!step.isSwap()) continue;
    if (step.v0 < 0 || step.v1 < 0 || step.v0 >= (int)placed.size() ||
        step.v1 >= (int)placed.size())
      return false;
    if (step.v0 < declared && !current[step.v0]) return false;
    if (step.v1 < declared && !current[step.v1]) return false;
  }

  int width = declared;
  for (int q : placed) width = std::max(width, q + 1);
  width = std::max(width, coupling.numQubits());
  if (width > declared) {
    auto i64 = mlir::IntegerType::get(func.getContext(), 64);
    alloc->setAttr("size", mlir::IntegerAttr::get(i64, width));
  }

  mlir::OpBuilder builder(func.getContext());
  for (auto ex : extracts) {
    int logical = constIndex(ex.getOperand(1));
    if (logical < 0 || logical >= (int)placed.size()) return false;
    if (placed[logical] == constIndex(ex.getOperand(1))) continue;
    builder.setInsertionPoint(ex);
    auto attr = mlir::IntegerAttr::get(ex.getOperand(1).getType(),
                                       placed[logical]);
    auto neu = builder.create<mlir::ConstantOp>(ex.getLoc(), attr);
    ex.setOperand(1, neu);
  }

  if (!anySwap) {
    llvm::errs() << "[sabre] mlir swaps=0 logical_qubits=" << declared << "\n";
    return true;
  }

  // Front-layer routing executes independent gates before an earlier blocked
  // gate. Rebuild the quantum ops in that order so each SWAP sees the wires
  // the router simulated.
  mlir::Operation* anchor = ops.front();
  for (auto ex : extracts) {
    if (ex->getBlock() != anchor->getBlock()) return false;
    mlir::Operation* idxOp = ex.getOperand(1).getDefiningOp();
    if (!ex->isBeforeInBlock(anchor)) ex->moveBefore(anchor);
    if (idxOp && idxOp->getBlock() == anchor->getBlock() &&
        !idxOp->isBeforeInBlock(ex))
      idxOp->moveBefore(ex);
  }

  mlir::Value qreg = alloc.qubits();
  mlir::Type qubitTy = extracts.front().qbit().getType();
  mlir::Type idxTy = extracts.front().getOperand(1).getType();
  mlir::Operation* cursor = nullptr;
  auto place = [&]() {
    if (!cursor) builder.setInsertionPoint(anchor);
    else builder.setInsertionPointAfter(cursor);
  };
  auto ensure = [&](int logical) -> bool {
    if (logical < 0 || logical >= (int)current.size()) return false;
    if (current[logical]) return true;
    if (logical < 0 || logical >= (int)placed.size()) return false;
    place();
    auto attr = mlir::IntegerAttr::get(idxTy, placed[logical]);
    auto cst = builder.create<mlir::ConstantOp>(anchor->getLoc(), attr);
    cursor = cst;
    place();
    auto ex = builder.create<mlir::quantum::ExtractQubitOp>(
        anchor->getLoc(), qubitTy, qreg, cst.getResult());
    cursor = ex;
    current[logical] = ex.qbit();
    return true;
  };

  // Angles must dominate every gate before the schedule moves gates ahead of
  // the ConstantOp that originally sat next to them. Hoist those scalars once.
  // Doing it per gate calls isBeforeInBlock after each move, and each move
  // invalidates the block order, so a 100-qubit circuit rescans the block
  // hundreds of thousands of times.
  //
  // A constant already above the first gate must stay there. QFT builds each
  // angle with sitofp of an i64 that is also a qubit index, so moving that
  // constant down to the first gate would leave the extract above its index.
  std::unordered_set<mlir::Operation*> alreadyBeforeAnchor;
  for (mlir::Operation& op : *anchor->getBlock()) {
    if (&op == anchor) break;
    alreadyBeforeAnchor.insert(&op);
  }
  std::unordered_set<mlir::Operation*> hoisted;
  std::function<void(mlir::Value)> collectScalar = [&](mlir::Value value) {
    mlir::Operation* def = value.getDefiningOp();
    if (!def || def->getBlock() != anchor->getBlock()) return;
    if (llvm::isa<mlir::quantum::ValueSemanticsInstOp>(def) ||
        llvm::isa<mlir::quantum::ExtractQubitOp>(def) ||
        llvm::isa<mlir::quantum::InstOp>(def) ||
        llvm::isa<mlir::quantum::QallocOp>(def))
      return;
    if (!hoisted.insert(def).second) return;
    for (mlir::Value operand : def->getOperands()) collectScalar(operand);
    if (!alreadyBeforeAnchor.count(def)) def->moveBefore(anchor);
    alreadyBeforeAnchor.insert(def);
  };
  for (auto op : ops) {
    for (mlir::Value param : op.params()) collectScalar(param);
  }

  // Reuse the existing gate ops. Cloning them and then erasing the originals
  // doubled the IR and made replaceAllUsesWith walk every later use.
  for (const auto& step : routed.schedule) {
    if (step.isSwap()) {
      if (!ensure(step.v0) || !ensure(step.v1)) return false;
      place();
      auto ty0 = current[step.v0].getType();
      auto ty1 = current[step.v1].getType();
      auto sw = builder.create<mlir::quantum::ValueSemanticsInstOp>(
          anchor->getLoc(), llvm::ArrayRef<mlir::Type>{ty0, ty1}, "swap",
          llvm::ArrayRef<mlir::Value>{current[step.v0], current[step.v1]},
          llvm::None);
      cursor = sw;
      // Lowering pins result i to operand i, while the SWAP call exchanges the
      // states. The logical qubit therefore continues on the other result.
      current[step.v0] = sw.getResult(1);
      current[step.v1] = sw.getResult(0);
      continue;
    }
    auto op = ops[step.gateIndex];
    const auto& qubits = opQubits[step.gateIndex];
    for (int logical : qubits)
      if (!ensure(logical)) return false;
    if (op.qubits().size() != qubits.size()) return false;
    for (size_t i = 0; i < qubits.size(); ++i)
      op.getOperation()->setOperand(static_cast<unsigned>(i), current[qubits[i]]);
    if (!cursor) {
      if (op.getOperation() != anchor) op->moveBefore(anchor);
    } else if (op.getOperation() != cursor) {
      op->moveAfter(cursor);
    }
    cursor = op;
    for (size_t i = 0; i < qubits.size() && i < op.getNumResults(); ++i)
      current[qubits[i]] = op.getResult(i);
  }

  for (auto& measured : measures) {
    int logical = measured.second;
    if (logical < 0 || logical >= (int)current.size() || !current[logical])
      return false;
    measured.first.setOperand(0, current[logical]);
    mlir::Operation* def = current[logical].getDefiningOp();
    if (def && def->getBlock() == measured.first->getBlock() &&
        !def->isBeforeInBlock(measured.first))
      measured.first->moveAfter(def);
  }

  llvm::errs() << "[sabre] mlir swaps=" << routed.insertions.size()
               << " logical_qubits=" << declared << "\n";
  return true;
}

}  // namespace

bool applySabreInMlir(mlir::ModuleOp module, const SabreOptions& opts) {
  if (!opts.enabled()) return false;
  bool any = false;
  bool failed = false;
  module.walk([&](mlir::FuncOp func) {
    int nalloc = 0;
    func.walk([&](mlir::quantum::QallocOp) { ++nalloc; });
    if (nalloc == 0) return;
    if (!mapFunction(func, opts)) failed = true;
    else any = true;
  });
  return any && !failed;
}

}  // namespace sabre
}  // namespace qllvm
