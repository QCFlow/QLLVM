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
 * SabreSwap implementation - basic heuristic
 *******************************************************************************/

#include "qllvm/passes/SabreSwap.hpp"
#include "qllvm/passes/DeviceNoise.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <random>
#include <set>

namespace qllvm {
namespace sabre {

SabreSwap::SabreSwap(const CouplingMap& coupling, const SabreOptions& opts)
    : coupling_(coupling), opts_(opts), noise_(deviceNoiseFromOptions(opts_)) {}

double SabreSwap::scoreSwap(int v0, int v1, const std::vector<int>& layout,
                            const std::vector<int>& frontLayerGates,
                            const std::vector<int>& extendedGates,
                            const std::vector<double>& decay,
                            const Circuit& circ) {
  std::vector<int> newLayout = layout;
  std::swap(newLayout[v0], newLayout[v1]);

  auto accumulate = [&](const std::vector<int>& gates, double& cost, int& n) {
    for (int gi : gates) {
      const Gate& g = circ.gates[gi];
      if (g.qubits.size() < 2 || g.kind == GateKind::Unknown) continue;
      int a = newLayout[g.qubits[0]];
      int b = newLayout[g.qubits[1]];
      int d = coupling_.distance(a, b);
      if (d < 0) return false;
      cost += noise_.active() ? noise_.hopWeight(d, a, b) : (double)d;
      ++n;
    }
    return true;
  };
  auto layerSum = [&](const std::vector<int>& gates) {
    double cost = 0;
    int n = 0;
    if (!accumulate(gates, cost, n)) return std::numeric_limits<double>::max();
    return cost;
  };
  auto layerMean = [&](const std::vector<int>& gates) {
    double cost = 0;
    int n = 0;
    if (!accumulate(gates, cost, n)) return std::numeric_limits<double>::max();
    if (n == 0) return 0.0;
    return cost / static_cast<double>(n);
  };

  // Two aggregations of the same lookahead. Averaging matches Qiskit and
  // stops a 20-gate extended set from outweighing a small front layer.
  // Summing is the previous score, which still inserts fewer SWAPs on some
  // circuits. W = 0.5. "basic" stays the front-layer sum with no lookahead.
  const bool lookahead = opts_.heuristic != "basic";
  const bool normalized = lookahead && opts_.normalizeLayerCost;
  const double front = normalized ? layerMean(frontLayerGates)
                                  : layerSum(frontLayerGates);
  if (front == std::numeric_limits<double>::max())
    return std::numeric_limits<double>::max();
  double cost = front;
  if (lookahead) {
    const double extended = normalized ? layerMean(extendedGates)
                                       : layerSum(extendedGates);
    if (extended == std::numeric_limits<double>::max())
      return std::numeric_limits<double>::max();
    cost += 0.5 * extended;
  }
  if (opts_.heuristic == "decay" && v0 >= 0 && v1 >= 0 &&
      v0 < (int)decay.size() && v1 < (int)decay.size())
    cost *= std::max(decay[v0], decay[v1]);
  return cost;
}

SabreSwapResult SabreSwap::run(const Circuit& circ,
                                const std::vector<int>& initialLayout) {
  if (opts_.swapTrials > 1) {
    SabreOptions trialOpts = opts_;
    const int trials = trialOpts.swapTrials;
    trialOpts.swapTrials = 1;
    const unsigned baseSeed = trialOpts.seed ? *trialOpts.seed : 42u;
    SabreSwapResult best;
    size_t bestSwaps = std::numeric_limits<size_t>::max();
    bool have = false;
    for (int trial = 0; trial < trials; ++trial) {
      trialOpts.seed = baseSeed + static_cast<unsigned>(trial) * 997u;
      SabreSwap once(coupling_, trialOpts);
      auto result = once.run(circ, initialLayout);
      if (!have || result.insertions.size() < bestSwaps) {
        bestSwaps = result.insertions.size();
        best = std::move(result);
        have = true;
      }
    }
    return best;
  }

  SabreSwapResult result;
  result.finalLayout = initialLayout;
  result.layoutBeforeGate.assign(circ.gates.size(), {});
  if (circ.numQubits == 0 || circ.gates.empty()) return result;

  noise_ = deviceNoiseFromOptions(opts_);
  std::vector<int> layout = initialLayout;
  if (opts_.flexibleFrontLayer && (int)layout.size() >= circ.numQubits) {
    // Idle physical qubits are ancilla waypoints, as in Qiskit SABRE.
    std::vector<char> occupied(coupling_.numQubits(), 0);
    for (int p : layout) {
      if (p >= 0 && p < coupling_.numQubits()) occupied[p] = 1;
    }
    // A readout patch the size of the program has no idle qubit. Routing only
    // inside it turns a line of high-readout qubits into a long SWAP chain.
    // Waypoints are then the rest of the device; the initial layout can still
    // start on the patch. A larger patch stays a closed region.
    std::vector<int> scope;
    const bool tightPatch = !opts_.allowedPhysical.empty() &&
                            (int)opts_.allowedPhysical.size() <= circ.numQubits;
    if (!opts_.allowedPhysical.empty() && !tightPatch) {
      scope = opts_.allowedPhysical;
    } else {
      scope.resize(coupling_.numQubits());
      std::iota(scope.begin(), scope.end(), 0);
    }
    for (int p : scope) {
      if (p < 0 || p >= coupling_.numQubits() || occupied[p]) continue;
      layout.push_back(p);
      occupied[p] = 1;
    }
  }
  result.routingLayout = layout;
  std::vector<bool> executed(circ.gates.size(), false);
  std::vector<int> inDegree(circ.gates.size(), 0);
  for (size_t i = 0; i < circ.gates.size(); i++)
    inDegree[i] = 0;
  for (size_t i = 0; i < circ.successors.size(); i++)
    for (int s : circ.successors[i]) inDegree[s]++;

  std::vector<int> currentValueIndex(circ.numQubits, -1);

  std::mt19937 rng(opts_.seed ? *opts_.seed : 42);
  std::vector<double> decay(layout.size(), 1.0);

  size_t executedCount = 0;
  size_t num2qGates = 0;
  for (const auto& g : circ.gates)
    if (g.qubits.size() >= 2) num2qGates++;

  // Limits must scale with circuit size: padded logical width (ancilla wires)
  // and dense CX layers can require many swap steps; tiny caps (e.g. 500)
  // abort routing on MQTBench-style circuits and trigger SabrePass fatal.
  const size_t kMaxSwapIterations =
      std::max<size_t>(2000, 80 * circ.gates.size() +
                                  32 * (size_t)std::max(0, circ.numQubits));
  const size_t kMaxInsertions =
      std::max<size_t>(500, 8 * num2qGates + 6 * circ.gates.size());
  size_t swapIterations = 0;
  std::set<std::vector<int>> seenLayouts;
  seenLayouts.insert(layout);

  bool anyOperands = false;
  for (const auto& g : circ.gates) {
    if (!g.operands.empty()) {
      anyOperands = true;
      break;
    }
  }

  // Gates whose predecessors have all executed. Rebuilt from the previous
  // front layer plus newly unlocked successors, instead of scanning every gate
  // on every SWAP. A circuit of several thousand two-qubit gates otherwise
  // spends the whole compile in that scan.
  std::vector<int> ready;
  ready.reserve(64);
  for (size_t i = 0; i < circ.gates.size(); ++i)
    if (inDegree[i] == 0) ready.push_back(static_cast<int>(i));

  while (executedCount < circ.gates.size()) {
    if (swapIterations++ >= kMaxSwapIterations) break;
    if (result.insertions.size() >= kMaxInsertions) break;
    if (ready.empty()) break;
    std::sort(ready.begin(), ready.end());
    ready.erase(std::unique(ready.begin(), ready.end()), ready.end());
    std::vector<int> frontLayer = ready;
    std::vector<int> unlocked;
    int minFrontGi = frontLayer.empty() ? -1 : frontLayer.front();
    bool routed = false;
    auto executeGate = [&](int gi) {
      result.layoutBeforeGate[gi] = layout;
      result.schedule.push_back(RouteStep{gi, -1, -1});
      executed[gi] = true;
      executedCount++;
      for (int q : circ.gates[gi].qubits) currentValueIndex[q] = gi;
      if (gi >= 0 && gi < (int)circ.successors.size()) {
        for (int s : circ.successors[gi]) {
          if (s < 0 || s >= (int)inDegree.size()) continue;
          if (--inDegree[s] == 0) unlocked.push_back(s);
        }
      }
      routed = true;
    };
    if (opts_.flexibleFrontLayer) {
      // Qiskit SABRE: every front-layer gate that is already on the coupling
      // map runs before the next SWAP. Independent gates are not held behind
      // an earlier blocked gate.
      for (int gi : frontLayer) {
        const Gate& g = circ.gates[gi];
        const bool oneQ = g.kind == GateKind::Unknown || g.qubits.size() < 2;
        if (!oneQ &&
            !coupling_.adjacent(layout[g.qubits[0]], layout[g.qubits[1]]))
          continue;
        executeGate(gi);
      }
    } else {
      // Program order, so the LLVM rewriter can splice each SWAP in front of
      // the earliest gate that still needs it.
      for (int gi : frontLayer) {
        const Gate& g = circ.gates[gi];
        const bool oneQ = g.kind == GateKind::Unknown || g.qubits.size() < 2;
        if (!oneQ &&
            !coupling_.adjacent(layout[g.qubits[0]], layout[g.qubits[1]])) {
          minFrontGi = gi;
          break;
        }
        executeGate(gi);
        minFrontGi = gi;
      }
    }
    if (routed) {
      std::vector<int> still;
      still.reserve(frontLayer.size() + unlocked.size());
      for (int gi : frontLayer)
        if (!executed[gi]) still.push_back(gi);
      still.insert(still.end(), unlocked.begin(), unlocked.end());
      ready.swap(still);
      swapIterations = 0;
      continue;
    }

    std::vector<int> twoQInFront;
    for (int gi : frontLayer) {
      const Gate& g = circ.gates[gi];
      if (g.kind != GateKind::Unknown && g.qubits.size() >= 2)
        twoQInFront.push_back(gi);
    }
    if (twoQInFront.empty()) continue;

    // invLayout[phys] = logical qubit index (or -1 if unused) - O(1) lookup
    std::vector<int> invLayout(coupling_.numQubits(), -1);
    for (int v = 0; v < (int)layout.size(); v++) {
      int p = layout[v];
      if (p >= 0 && p < coupling_.numQubits()) invLayout[p] = v;
    }

    std::set<std::pair<int, int>> candidateSwaps;
    for (int gi : twoQInFront) {
      const Gate& g = circ.gates[gi];
      int v0 = g.qubits[0], v1 = g.qubits[1];
      int p0 = layout[v0], p1 = layout[v1];
      for (int other : coupling_.neighbors(p0)) {
        int vOther = invLayout[other];
        if (vOther >= 0)
          candidateSwaps.insert({std::min(v0, vOther), std::max(v0, vOther)});
      }
      for (int other : coupling_.neighbors(p1)) {
        int vOther = invLayout[other];
        if (vOther >= 0)
          candidateSwaps.insert({std::min(v1, vOther), std::max(v1, vOther)});
      }
    }

    if (candidateSwaps.empty()) break;

    std::vector<int> extended;
    std::vector<char> seenExt(circ.gates.size(), 0);
    std::vector<int> wave = twoQInFront;
    for (int gi : twoQInFront) {
      if (gi >= 0 && gi < (int)seenExt.size()) seenExt[gi] = 1;
    }
    for (size_t wi = 0; wi < wave.size() && extended.size() < 20; ++wi) {
      int gi = wave[wi];
      if (gi < 0 || gi >= (int)circ.successors.size()) continue;
      for (int s : circ.successors[gi]) {
        if (s < 0 || s >= (int)seenExt.size() || seenExt[s] || executed[s])
          continue;
        seenExt[s] = 1;
        wave.push_back(s);
        if (circ.gates[s].qubits.size() >= 2 &&
            circ.gates[s].kind != GateKind::Unknown)
          extended.push_back(s);
        if (extended.size() >= 20) break;
      }
    }

    double bestScore = std::numeric_limits<double>::max();
    std::vector<std::pair<int, int>> bestCandidates;
    std::vector<std::pair<std::pair<int, int>, double>> allScored;
    for (const auto& sw : candidateSwaps) {
      double sc = scoreSwap(sw.first, sw.second, layout, twoQInFront, extended,
                            decay, circ);
      allScored.push_back({sw, sc});
      if (sc < bestScore) {
        bestScore = sc;
        bestCandidates = {{sw.first, sw.second}};
      } else if (sc == bestScore) {
        bestCandidates.push_back({sw.first, sw.second});
      }
    }

    auto applySwap = [&layout](int a, int b) {
      std::vector<int> next = layout;
      std::swap(next[a], next[b]);
      return next;
    };

    int v0 = -1, v1 = -1;
    std::vector<int> nextLayout;

    for (const auto& pick : bestCandidates) {
      nextLayout = applySwap(pick.first, pick.second);
      if (seenLayouts.find(nextLayout) == seenLayouts.end()) {
        v0 = pick.first;
        v1 = pick.second;
        break;
      }
    }

    if (v0 < 0) {
      std::sort(allScored.begin(), allScored.end(),
                [](const auto& a, const auto& b) { return a.second < b.second; });
      for (const auto& [sw, sc] : allScored) {
        if (sc > bestScore * 1.5) break;
        nextLayout = applySwap(sw.first, sw.second);
        if (seenLayouts.find(nextLayout) == seenLayouts.end()) {
          v0 = sw.first;
          v1 = sw.second;
          break;
        }
      }
    }

    // Full-layout tabu can strand: all top swaps may revisit prior permutations
    // while routing is still required. Take a random feasible swap to explore.
    if (v0 < 0) {
      std::vector<std::pair<int, int>> finiteSwaps;
      finiteSwaps.reserve(allScored.size());
      for (const auto& [sw, sc] : allScored) {
        if (sc < std::numeric_limits<double>::max()) finiteSwaps.push_back(sw);
      }
      if (!finiteSwaps.empty()) {
        std::uniform_int_distribution<size_t> pick(0, finiteSwaps.size() - 1);
        auto sw = finiteSwaps[pick(rng)];
        v0 = sw.first;
        v1 = sw.second;
      }
    }

    // scoreSwap uses summed distances on the front layer; a swap can be needed
    // even when every candidate scores +∞ (e.g. lookahead pessimistic on large
    // maps). Any connected SWAP along the blocking CX qubits may still make
    // progress toward adjacency — pick one at random when no finite score exists.
    if (v0 < 0 && !candidateSwaps.empty()) {
      std::vector<std::pair<int, int>> allCand(candidateSwaps.begin(),
                                               candidateSwaps.end());
      std::uniform_int_distribution<size_t> pick(0, allCand.size() - 1);
      auto sw = allCand[pick(rng)];
      v0 = sw.first;
      v1 = sw.second;
    }

    if (v0 < 0) break;

    std::vector<int> layoutBeforeThisSwap = layout;
    std::swap(layout[v0], layout[v1]);
    if (v0 >= 0 && v0 < (int)decay.size()) decay[v0] += 0.001;
    if (v1 >= 0 && v1 < (int)decay.size()) decay[v1] += 0.001;
    seenLayouts.insert(layout);

    int insertBefore = minFrontGi;
    SwapInsertion ins;
    ins.layoutBeforeSwap = std::move(layoutBeforeThisSwap);
    ins.beforeGateIndex = insertBefore;
    ins.v0 = v0;
    ins.v1 = v1;
    // MLIR routing has no LLVM values. Skip the program-order scan there;
    // it is O(gates) per SWAP and dominates large circuits.
    if (anyOperands) {
      for (int gi = 0; gi < insertBefore; gi++) {
        const Gate& g = circ.gates[gi];
        for (size_t i = 0; i < g.qubits.size() && i < g.operands.size(); i++) {
          if (g.qubits[i] == v0 && g.operands[i]) ins.val0 = g.operands[i];
          if (g.qubits[i] == v1 && g.operands[i]) ins.val1 = g.operands[i];
        }
      }
    }
    // Include blocking gates (their operands are already computed before them)
    if (anyOperands)
    for (int gi : twoQInFront) {
      const Gate& g = circ.gates[gi];
      for (size_t i = 0; i < g.qubits.size() && i < g.operands.size(); i++) {
        if (g.qubits[i] == v0 && g.operands[i]) ins.val0 = g.operands[i];
        if (g.qubits[i] == v1 && g.operands[i]) ins.val1 = g.operands[i];
      }
    }
    // If still missing, search all gates (SabrePass will create load if needed).
    if (anyOperands && (!ins.val0 || !ins.val1)) {
      for (size_t gi = 0; gi < circ.gates.size(); gi++) {
        const Gate& g = circ.gates[gi];
        for (size_t i = 0; i < g.qubits.size() && i < g.operands.size(); i++) {
          if (g.qubits[i] == v0 && g.operands[i]) ins.val0 = g.operands[i];
          if (g.qubits[i] == v1 && g.operands[i]) ins.val1 = g.operands[i];
        }
        if (ins.val0 && ins.val1) break;
      }
    }

    result.insertions.push_back(ins);
    result.schedule.push_back(RouteStep{-1, v0, v1});
  }

  result.finalLayout = layout;
  return result;
}

}  // namespace sabre
}  // namespace qllvm
