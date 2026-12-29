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
 * SabreLayout - bidirectional layout selection
 *******************************************************************************/

#include "qllvm/passes/SabreLayout.hpp"
#include "qllvm/passes/PlacementCost.hpp"
#include "qllvm/passes/SabreSwap.hpp"

#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <random>

namespace qllvm {
namespace sabre {

SabreLayout::SabreLayout(const CouplingMap& coupling, const SabreOptions& opts)
    : coupling_(coupling), opts_(opts) {}

Circuit SabreLayout::reverseCircuit(const Circuit& circ) {
  Circuit rev;
  rev.numQubits = circ.numQubits;
  rev.gates.resize(circ.gates.size());
  std::reverse_copy(circ.gates.begin(), circ.gates.end(), rev.gates.begin());
  rev.successors.assign(rev.gates.size(), {});
  // Original edge p -> g means gate g runs after p. Reversed pass should apply
  // later original gates first (smaller rev index). So rev index (n-1-g) must
  // precede (n-1-p): add edge (n-1-g) -> (n-1-p). The previous construction
  // flipped this and routed "backwards" circuits in forward order, corrupting
  // bidirectional layout and the final forward routing in SabrePass.
  const int n = (int)rev.gates.size();
  for (int p = 0; p < n; p++) {
    const int i_p = n - 1 - p;
    for (int g : circ.successors[p]) {
      if (g < 0 || g >= n) continue;
      const int i_g = n - 1 - g;
      rev.successors[i_g].push_back(i_p);
    }
  }
  return rev;
}

std::vector<int> SabreLayout::run(const Circuit& circ) {
  if (circ.numQubits == 0 || circ.gates.empty()) {
    std::vector<int> trivial(circ.numQubits);
    for (int i = 0; i < circ.numQubits; i++) trivial[i] = i;
    return trivial;
  }

  if (opts_.initialLayout && opts_.initialLayout->size() >= (size_t)circ.numQubits)
    return std::vector<int>(opts_.initialLayout->begin(),
                            opts_.initialLayout->begin() + circ.numQubits);

  int numPhys = coupling_.numQubits();
  if (circ.numQubits > numPhys) {
    std::vector<int> trivial(circ.numQubits);
    for (int i = 0; i < circ.numQubits; i++) trivial[i] = i % numPhys;
    return trivial;
  }

  CircuitProfile profile = profileCircuit(circ);
  DeviceNoise noise = deviceNoiseFromOptions(opts_);
  const int usedN = std::max(1, profile.usedCount);

  if (auto embedded = findSwapFreeLayout(circ, coupling_, opts_))
    return *embedded;

  // The readout patch is a preferred initial region. When it has one physical
  // qubit per logical qubit, every site is occupied and SABRE cannot detour.
  // Search layouts on the full device in that case. Swap-free embedding, which
  // already ran, is unchanged.
  const std::vector<int> readoutPatch = opts_.allowedPhysical;
  const bool tightPatch =
      !readoutPatch.empty() && (int)readoutPatch.size() <= usedN;
  SabreOptions routeOpts = opts_;
  if (tightPatch) {
    llvm::errs() << "[sabre] readout patch has no routing ancilla ("
                 << readoutPatch.size() << " physical for " << usedN
                 << " logical); routing on the full coupling map\n";
    routeOpts.allowedPhysical.clear();
  }

  std::vector<int> physPool;
  if (!routeOpts.allowedPhysical.empty()) {
    for (int p : routeOpts.allowedPhysical) {
      if (p >= 0 && p < numPhys) physPool.push_back(p);
    }
  } else {
    physPool.resize(numPhys);
    for (int i = 0; i < numPhys; i++) physPool[i] = i;
  }
  if ((int)physPool.size() < usedN) {
    std::vector<int> trivial(circ.numQubits);
    for (int i = 0; i < circ.numQubits; i++) trivial[i] = i % numPhys;
    return trivial;
  }

  std::mt19937 rng(opts_.seed ? *opts_.seed : 42);
  std::vector<int> bestLayout;
  size_t bestSwaps = std::numeric_limits<size_t>::max();
  double bestCost = 1.0e300;

  Circuit revCirc = reverseCircuit(circ);
  // Layout scoring does not need five stochastic SWAP trials on every
  // forward and reverse pass. One deterministic route ranks the seed.
  // The final routing pass still uses the caller's swapTrials.
  // Circuits of several thousand gates also skip extra random restarts:
  // each restart is a full route, and the dense high-readout seed is enough.
  SabreOptions scoreOpts = routeOpts;
  scoreOpts.swapTrials = 1;
  const bool heavy = circ.gates.size() >= 500;
  int scoreIters = scoreOpts.maxIterations;
  int scoreTrials = opts_.layoutTrials;
  if (heavy) {
    scoreIters = std::min(scoreIters, 1);
    scoreTrials = std::min(scoreTrials, 1);
  }
  SabreSwap swap(coupling_, scoreOpts);

  auto trim = [&](std::vector<int> lay) {
    // Ancilla waypoints live past the program qubits. The program mapping is
    // the prefix; the next routing pass recreates ancilla on the free sites.
    if ((int)lay.size() > circ.numQubits) lay.resize(circ.numQubits);
    return lay;
  };

  auto fillUnused = [&](std::vector<int> layout) {
    std::vector<char> taken(numPhys, 0);
    for (int p : layout) {
      if (p >= 0 && p < numPhys) taken[p] = 1;
    }
    for (int i = 0; i < circ.numQubits; ++i) {
      if (layout[i] >= 0) continue;
      int pick = -1;
      for (int p = 0; p < numPhys; ++p) {
        if (!taken[p]) {
          pick = p;
          break;
        }
      }
      if (pick < 0) pick = i % numPhys;
      layout[i] = pick;
      if (pick >= 0 && pick < numPhys) taken[pick] = 1;
    }
    return layout;
  };

  auto consider = [&](std::vector<int> layout) {
    layout = fillUnused(std::move(layout));
    for (int iter = 0; iter < scoreIters; iter++) {
      auto fwdResult = swap.run(circ, layout);
      layout = trim(std::move(fwdResult.finalLayout));
      auto revResult = swap.run(revCirc, layout);
      layout = trim(std::move(revResult.finalLayout));
    }
    auto finalResult = swap.run(circ, layout);
    const int nswaps = (int)finalResult.insertions.size();
    double cost = (double)nswaps;
    if (noise.active())
      cost = layoutCost(profile, layout, coupling_, noise, nswaps);
    if (cost < bestCost - 1.0e-12 ||
        (std::abs(cost - bestCost) <= 1.0e-12 &&
         finalResult.insertions.size() < bestSwaps)) {
      bestCost = cost;
      bestSwaps = finalResult.insertions.size();
      // `swap.run` does not mutate `layout`; it is still the initial mapping
      // for this scoring forward pass. SabrePass must receive that same
      // pre-routing layout so its `swap.run(circ, initialLayout)` matches the
      // trial we scored. `finalResult.finalLayout` is post-routing and wrong.
      bestLayout = std::move(layout);
    }
  };

  std::vector<char> inPool(numPhys, 0);
  for (int p : physPool) inPool[p] = 1;

  std::vector<int> identity(circ.numQubits);
  bool identityOnDevice = true;
  for (int i = 0; i < circ.numQubits; i++) {
    identity[i] = i < numPhys ? i : i % numPhys;
    if (profile.used[i] && i >= numPhys) identityOnDevice = false;
  }
  if (identityOnDevice) consider(identity);

  // Place high-degree logical qubits on a connected high-readout region so a
  // circuit that does not embed still starts near its interaction edges.
  std::vector<int> degree(circ.numQubits, 0);
  for (const auto& g : circ.gates) {
    if (g.kind == GateKind::Unknown || g.qubits.size() < 2) continue;
    int a = g.qubits[0], b = g.qubits[1];
    if (a >= 0 && a < circ.numQubits) degree[a]++;
    if (b >= 0 && b < circ.numQubits) degree[b]++;
  }
  std::vector<int> logical(circ.numQubits);
  std::iota(logical.begin(), logical.end(), 0);
  std::sort(logical.begin(), logical.end(), [&](int a, int b) {
    if (degree[a] != degree[b]) return degree[a] > degree[b];
    return a < b;
  });
  int start = -1;
  double bestF = -1.0e300;
  int bestDeg = -1;
  for (int p : physPool) {
    double f = 0.0;
    if (p >= 0 && p < (int)opts_.readoutFidelity.size()) f = opts_.readoutFidelity[p];
    if (f < 0.0) continue;
    int pd = (int)coupling_.neighbors(p).size();
    if (start < 0 || f > bestF + 1.0e-15 ||
        (std::abs(f - bestF) <= 1.0e-15 && pd > bestDeg)) {
      start = p;
      bestF = f;
      bestDeg = pd;
    }
  }
  if (start >= 0) {
    std::vector<int> order;
    std::vector<char> seen(numPhys, 0);
    std::vector<int> wave;
    wave.push_back(start);
    seen[start] = 1;
    for (size_t qi = 0; qi < wave.size(); ++qi) {
      int p = wave[qi];
      if (inPool[p]) order.push_back(p);
      for (int nb : coupling_.neighbors(p)) {
        if (nb < 0 || nb >= numPhys || seen[nb] || !inPool[nb]) continue;
        seen[nb] = 1;
        wave.push_back(nb);
      }
    }
    for (int p : physPool)
      if (p >= 0 && p < numPhys && !seen[p]) order.push_back(p);
    if ((int)order.size() >= usedN) {
      std::vector<int> dense(circ.numQubits, -1);
      int oi = 0;
      for (int li : logical) {
        if (li < 0 || li >= circ.numQubits || !profile.used[li]) continue;
        if (oi >= (int)order.size()) break;
        dense[li] = order[oi++];
      }
      consider(std::move(dense));
    }
  }

  // One extra seed: park the busiest logical qubits on the best readout
  // qubits. Routing may still leave that patch through device ancillas.
  if (tightPatch && (int)readoutPatch.size() >= usedN) {
    std::vector<int> patch = readoutPatch;
    std::sort(patch.begin(), patch.end(), [&](int a, int b) {
      double fa = -1.0;
      double fb = -1.0;
      if (a >= 0 && a < (int)opts_.readoutFidelity.size())
        fa = opts_.readoutFidelity[a];
      if (b >= 0 && b < (int)opts_.readoutFidelity.size())
        fb = opts_.readoutFidelity[b];
      if (fa != fb) return fa > fb;
      return a < b;
    });
    std::vector<int> seeded(circ.numQubits, -1);
    int oi = 0;
    for (int li : logical) {
      if (li < 0 || li >= circ.numQubits || !profile.used[li]) continue;
      if (oi >= (int)patch.size()) break;
      seeded[li] = patch[oi++];
    }
    consider(std::move(seeded));
  }

  std::vector<int> physOrder = physPool;
  for (int trial = 0; trial < scoreTrials; trial++) {
    std::vector<int> layout(circ.numQubits, -1);
    physOrder = physPool;
    std::shuffle(physOrder.begin(), physOrder.end(), rng);
    int oi = 0;
    for (int i = 0; i < circ.numQubits; i++) {
      if (!profile.used[i]) continue;
      if (oi >= (int)physOrder.size()) break;
      layout[i] = physOrder[oi++];
    }
    consider(std::move(layout));
  }
  if (bestSwaps > 0)
    llvm::errs() << "[sabre] routed swaps=" << bestSwaps << "\n";

  if (bestLayout.empty()) {
    std::vector<int> trivial(circ.numQubits);
    for (int i = 0; i < circ.numQubits; i++) trivial[i] = i;
    return trivial;
  }
  return bestLayout;
}

}  // namespace sabre
}  // namespace qllvm
