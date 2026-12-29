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

#include "qllvm/passes/PlacementCost.hpp"

#include <algorithm>
#include <map>

namespace qllvm {
namespace sabre {

namespace {

bool isTwoQubit(const Gate& g) {
  return g.qubits.size() >= 2 && g.kind != GateKind::Unknown &&
         g.kind != GateKind::Mz && g.kind != GateKind::Reset;
}

}  // namespace

int countUsedQubits(const Circuit& circ) {
  int n = 0;
  std::vector<char> seen(std::max(0, circ.numQubits), 0);
  for (const Gate& g : circ.gates) {
    if (g.kind == GateKind::Unknown) continue;
    for (int q : g.qubits) {
      if (q < 0 || q >= circ.numQubits || seen[q]) continue;
      seen[q] = 1;
      ++n;
    }
  }
  return n;
}

CircuitProfile profileCircuit(const Circuit& circ) {
  CircuitProfile p;
  p.numQubits = circ.numQubits;
  p.used.assign(std::max(0, circ.numQubits), 0);
  p.measured.assign(std::max(0, circ.numQubits), 0);
  std::map<std::pair<int, int>, int> counts;
  for (const Gate& g : circ.gates) {
    if (g.kind == GateKind::Unknown) continue;
    for (int q : g.qubits) {
      if (q >= 0 && q < circ.numQubits) p.used[q] = 1;
    }
    if (g.kind == GateKind::Mz) {
      for (int q : g.qubits)
        if (q >= 0 && q < circ.numQubits) p.measured[q] = 1;
    }
    if (!isTwoQubit(g) || g.qubits.size() < 2) continue;
    int a = g.qubits[0], b = g.qubits[1];
    if (a > b) std::swap(a, b);
    if (a < 0 || b < 0 || a >= circ.numQubits || b >= circ.numQubits || a == b)
      continue;
    counts[{a, b}]++;
  }
  bool anyMeas = false;
  for (char m : p.measured)
    if (m) anyMeas = true;
  if (!anyMeas) p.measured = p.used;
  for (int q = 0; q < circ.numQubits; ++q)
    if (p.used[q]) ++p.usedCount;
  p.pairs.reserve(counts.size());
  p.pairCount.reserve(counts.size());
  for (const auto& kv : counts) {
    p.pairs.push_back(kv.first);
    p.pairCount.push_back(kv.second);
  }
  return p;
}

double layoutCost(const CircuitProfile& profile, const std::vector<int>& layout,
                  const CouplingMap& coupling, const DeviceNoise& noise,
                  int extraSwaps) {
  if (profile.numQubits <= 0) return 0.0;
  if ((int)layout.size() < profile.numQubits) return 1.0e12;
  double cost = 0.0;
  for (int q = 0; q < profile.numQubits; ++q) {
    if (!profile.measured[q]) continue;
    int p = layout[q];
    if (p < 0 || p >= coupling.numQubits()) return 1.0e12;
    cost += noise.readoutError(p);
  }
  for (size_t i = 0; i < profile.pairs.size(); ++i) {
    int u = profile.pairs[i].first;
    int v = profile.pairs[i].second;
    int a = layout[u];
    int b = layout[v];
    int d = coupling.distance(a, b);
    if (d < 0) return 1.0e12;
    cost += profile.pairCount[i] * noise.hopWeight(d, a, b);
  }
  for (int q = 0; q < profile.numQubits; ++q) {
    if (!profile.used[q]) continue;
    int p = layout[q];
    if (p < 0 || p >= coupling.numQubits()) return 1.0e12;
    cost += noise.spectatorWeight * (double)coupling.neighbors(p).size();
  }
  cost += extraSwaps * 3.0 * (1.0 + 8.0 * noise.meanTwoQubitError);
  return cost;
}

}  // namespace sabre
}  // namespace qllvm
