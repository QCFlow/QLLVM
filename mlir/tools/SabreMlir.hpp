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
 * SABRE on the quantum dialect, before LLVM lowering.
 *******************************************************************************/
#pragma once

namespace mlir {
class ModuleOp;
}  // defined in mlir/IR/Module.h; included by the .cpp

namespace qllvm {
namespace sabre {
struct SabreOptions;

/// Rewrite q.extract indices to the physical layout and insert qvs.swap.
/// Returns false when the module is not a straight-line single-register
/// circuit; the caller then keeps the LLVM-IR SABRE path.
bool applySabreInMlir(mlir::ModuleOp module, const SabreOptions& opts);

}  // namespace sabre
}  // namespace qllvm
