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
 * Swap-free layout: subgraph-isomorphism on the interaction graph, ranked by
 * DeviceNoise cost (tket GraphPlacement + NoiseAwarePlacement).
 *******************************************************************************/

#include "qllvm/passes/PlacementCost.hpp"
#include "qllvm/passes/SabreLayout.hpp"

#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <vector>

namespace qllvm {
namespace sabre {
namespace {

bool is2Q(const Gate& g) {
  return g.qubits.size() >= 2 && g.kind != GateKind::Unknown &&
         g.kind != GateKind::Mz && g.kind != GateKind::Reset;
}

double fidelityOf(const std::vector<double>& fidelity, int p) {
  if (fidelity.empty()) return 0.0;
  if (p < 0 || p >= static_cast<int>(fidelity.size()) || fidelity[p] < 0.0)
    return -1.0e9;
  return fidelity[p];
}

bool calibrated(const std::vector<double>& fidelity, int p) {
  return fidelity.empty() || fidelityOf(fidelity, p) > -1.0e8;
}

}  // namespace

std::optional<std::vector<int>> findSwapFreeLayout(
    const Circuit& circ, const CouplingMap& coupling, const SabreOptions& opts) {
  const int n = circ.numQubits;
  const int np = coupling.numQubits();
  if (n <= 0 || n > np) return std::nullopt;

  const std::vector<double>& readoutFidelity = opts.readoutFidelity;
  DeviceNoise noise = deviceNoiseFromOptions(opts);
  CircuitProfile profile = profileCircuit(circ);

  // GraphPlacement / VF2 searches the full architecture; allowedPhysical is a
  // dense seed for SABRE fallback, not a hard box for swap-free embedding.
  std::vector<char> inPool(np, 1);

  std::vector<char> used(n, 0);
  std::vector<std::vector<int>> inter(n);
  for (const Gate& g : circ.gates) {
    if (g.kind == GateKind::Unknown) continue;
    for (int q : g.qubits) {
      if (q >= 0 && q < n) used[q] = 1;
    }
    if (!is2Q(g)) continue;
    int a = g.qubits[0], b = g.qubits[1];
    if (a < 0 || b < 0 || a >= n || b >= n || a == b) continue;
    inter[a].push_back(b);
    inter[b].push_back(a);
  }
  for (auto& nbrs : inter) {
    std::sort(nbrs.begin(), nbrs.end());
    nbrs.erase(std::unique(nbrs.begin(), nbrs.end()), nbrs.end());
  }

  std::vector<int> order;
  for (int i = 0; i < n; ++i)
    if (used[i]) order.push_back(i);
  std::sort(order.begin(), order.end(), [&](int a, int b) {
    if (inter[a].size() != inter[b].size())
      return inter[a].size() > inter[b].size();
    return a < b;
  });

  auto edgesOk = [&](const std::vector<int>& layout) {
    for (int a = 0; a < n; ++a) {
      for (int b : inter[a]) {
        if (b < a) continue;
        if (layout[a] < 0 || layout[b] < 0) return false;
        if (!coupling.adjacent(layout[a], layout[b])) return false;
      }
    }
    return true;
  };

  auto complete = [&](std::vector<int> layout) -> std::optional<std::vector<int>> {
    std::vector<char> taken(np, 0);
    for (int q : layout) {
      if (q >= 0 && q < np) taken[q] = 1;
    }
    for (int i = 0; i < n; ++i) {
      if (layout[i] >= 0) continue;
      int pick = -1;
      if (used[i]) {
        for (int p = 0; p < np; ++p) {
          if (!taken[p] && inPool[p] && calibrated(readoutFidelity, p)) {
            pick = p;
            break;
          }
        }
      } else {
        pick = (i < np && !taken[i]) ? i : -1;
        if (pick < 0) {
          for (int p = 0; p < np; ++p) {
            if (!taken[p]) {
              pick = p;
              break;
            }
          }
        }
      }
      if (pick < 0) return std::nullopt;
      layout[i] = pick;
      taken[pick] = 1;
    }
    if (!edgesOk(layout)) return std::nullopt;
    for (int i = 0; i < n; ++i) {
      if (!used[i]) continue;
      int p = layout[i];
      if (p < 0 || p >= np || !inPool[p]) return std::nullopt;
    }
    return layout;
  };

  double bestScore = 1.0e300;
  std::vector<int> best;
  bool have = false;
  auto consider = [&](const std::vector<int>& partial) {
    auto layout = complete(partial);
    if (!layout) return;
    double score;
    if (noise.active()) {
      score = layoutCost(profile, *layout, coupling, noise, 0);
    } else {
      score = 0;
      for (int q = 0; q < n; ++q) {
        if (!used[q]) continue;
        double f = fidelityOf(readoutFidelity, (*layout)[q]);
        if (f < -1.0e8) return;
        score -= f;
      }
    }
    if (!have || score < bestScore - 1.0e-12) {
      bestScore = score;
      best = std::move(*layout);
      have = true;
    }
  };

  std::vector<int> identity(n, -1);
  bool identityOk = true;
  for (int i = 0; i < n; ++i) {
    if (i >= np || !calibrated(readoutFidelity, i)) {
      identityOk = false;
      break;
    }
    if (used[i] && !inPool[i]) {
      identityOk = false;
      break;
    }
    identity[i] = i;
  }
  if (identityOk) {
    for (int a = 0; a < n && identityOk; ++a) {
      for (int b : inter[a]) {
        if (b > a && !coupling.adjacent(a, b)) identityOk = false;
      }
    }
  }
  if (identityOk) consider(identity);
  if (have && readoutFidelity.empty() && opts.allowedPhysical.empty()) {
    llvm::errs() << "[sabre] swap-free identity layout logical_qubits=" << n
                 << "\n";
    return best;
  }

  std::vector<int> assign(n, -1);
  std::vector<char> taken(np, 0);
  int nodes = 0;
  const int kBudget = 200000;
  auto dfs = [&](auto&& self, int k) -> void {
    if (++nodes > kBudget) return;
    if (k == static_cast<int>(order.size())) {
      consider(assign);
      return;
    }
    const int logical = order[k];
    std::vector<int> cand;
    bool constrained = false;
    std::vector<char> allow(np, 1);
    for (int nb : inter[logical]) {
      if (assign[nb] < 0) continue;
      std::vector<char> next(np, 0);
      for (int p : coupling.neighbors(assign[nb])) next[p] = 1;
      if (!constrained) {
        allow.swap(next);
        constrained = true;
      } else {
        for (int p = 0; p < np; ++p) allow[p] = allow[p] && next[p];
      }
    }
    if (!constrained) {
      for (int p = 0; p < np; ++p)
        if (inPool[p]) cand.push_back(p);
    } else {
      for (int p = 0; p < np; ++p)
        if (allow[p] && inPool[p]) cand.push_back(p);
    }
    std::sort(cand.begin(), cand.end(), [&](int a, int b) {
      double ea = noise.readoutError(a) + noise.spectatorWeight *
                                              (double)coupling.neighbors(a).size();
      double eb = noise.readoutError(b) + noise.spectatorWeight *
                                              (double)coupling.neighbors(b).size();
      if (ea != eb) return ea < eb;
      return a < b;
    });
    for (int p : cand) {
      if (taken[p] || !calibrated(readoutFidelity, p)) continue;
      bool ok = true;
      for (int nb : inter[logical]) {
        if (assign[nb] >= 0 && !coupling.adjacent(p, assign[nb])) ok = false;
      }
      if (!ok) continue;
      assign[logical] = p;
      taken[p] = 1;
      self(self, k + 1);
      assign[logical] = -1;
      taken[p] = 0;
      if (nodes > kBudget && have) return;
    }
  };
  dfs(dfs, 0);

  if (!have) return std::nullopt;

  // Identity is only a candidate when the interaction graph already embeds
  // on q_i -> i. The winner is min C(π); equal cost keeps identity.

  double sum = 0;
  int known = 0;
  llvm::errs() << "[sabre] swap-free layout physical";
  for (int q = 0; q < n; ++q) {
    if (!used[q]) continue;
    llvm::errs() << ' ' << best[q];
    double f = fidelityOf(readoutFidelity, best[q]);
    if (f > -1.0e8) {
      sum += f;
      ++known;
    }
  }
  if (known > 0)
    llvm::errs() << " mean_assignment_fidelity=" << (sum / known);
  llvm::errs() << " cost=" << bestScore << " nodes=" << nodes << "\n";
  return best;
}

}  // namespace sabre
}  // namespace qllvm
