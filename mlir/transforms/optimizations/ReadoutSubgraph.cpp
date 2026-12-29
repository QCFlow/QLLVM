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

#include "optimizations/ReadoutSubgraph.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <vector>

namespace qllvm {
namespace sabre {

namespace {

struct Patch {
  double errorSum = 0;
  int edgeCount = 0;
  std::vector<int> qubits;
};

bool betterPatch(const Patch& a, const Patch& b) {
  if (a.errorSum != b.errorSum) return a.errorSum < b.errorSum;
  if (a.edgeCount != b.edgeCount) return a.edgeCount > b.edgeCount;
  return a.qubits < b.qubits;
}

}  // namespace

std::vector<int> selectReadoutSubgraph(
    const std::vector<std::pair<int, int>>& edges,
    const std::vector<double>& assignmentFidelity, int logicalQubits,
    const std::vector<double>& twoQubitError) {
  if (logicalQubits <= 0 || assignmentFidelity.empty()) return {};

  const int nFid = static_cast<int>(assignmentFidelity.size());
  auto eligible = [&](int q) {
    return q >= 0 && q < nFid && assignmentFidelity[q] >= 0.0 &&
           assignmentFidelity[q] <= 1.0;
  };
  auto linkErr = [&](int a, int b) {
    if (twoQubitError.empty() || a < 0 || b < 0 || a >= nFid || b >= nFid)
      return 0.0;
    if ((int)twoQubitError.size() < nFid * nFid) return 0.0;
    double e = twoQubitError[(size_t)a * (size_t)nFid + (size_t)b];
    return e < 0.0 ? 0.0 : e;
  };
  auto readoutErr = [&](int q) { return 1.0 - assignmentFidelity[q]; };

  int nPhys = nFid;
  std::set<std::pair<int, int>> uniqueEdges;
  std::vector<char> isVertex(nPhys, 0);
  for (const auto& e : edges) {
    int a = e.first;
    int b = e.second;
    if (a == b) continue;
    if (eligible(a)) isVertex[a] = 1;
    if (eligible(b)) isVertex[b] = 1;
    if (!eligible(a) || !eligible(b)) continue;
    if (a > b) std::swap(a, b);
    uniqueEdges.insert({a, b});
  }

  std::vector<std::vector<int>> adj(nPhys);
  for (const auto& e : uniqueEdges) {
    adj[e.first].push_back(e.second);
    adj[e.second].push_back(e.first);
  }
  auto errorOf = [&](int q) {
    return readoutErr(q) + 0.0015 * (double)adj[q].size();
  };

  std::vector<int> vertices;
  for (int q = 0; q < nPhys; ++q)
    if (isVertex[q]) vertices.push_back(q);
  if (static_cast<int>(vertices.size()) < logicalQubits) return {};

  if (logicalQubits == 1) {
    int best = -1;
    double bestErr = std::numeric_limits<double>::infinity();
    for (int q : vertices) {
      double err = errorOf(q);
      if (best < 0 || err < bestErr || (err == bestErr && q < best)) {
        best = q;
        bestErr = err;
      }
    }
    return best < 0 ? std::vector<int>{} : std::vector<int>{best};
  }

  bool have = false;
  Patch best;
  std::vector<char> inPatch(nPhys, 0);

  for (int seed : vertices) {
    std::fill(inPatch.begin(), inPatch.end(), 0);
    std::vector<int> patch;
    patch.push_back(seed);
    inPatch[seed] = 1;

    bool grew = true;
    while (static_cast<int>(patch.size()) < logicalQubits && grew) {
      grew = false;
      int pick = -1;
      double pickErr = 0;
      int pickLinks = -1;
      for (int q : patch) {
        for (int nb : adj[q]) {
          if (inPatch[nb]) continue;
          int links = 0;
          for (int back : adj[nb])
            if (inPatch[back]) ++links;
          double err = errorOf(nb);
          if (links > 0) {
            double le = 0;
            for (int back : adj[nb])
              if (inPatch[back]) le += linkErr(nb, back);
            err += 0.5 * (le / links);
          }
          if (pick < 0 || err < pickErr ||
              (err == pickErr && links > pickLinks) ||
              (err == pickErr && links == pickLinks && nb < pick)) {
            pick = nb;
            pickErr = err;
            pickLinks = links;
            grew = true;
          }
        }
      }
      if (pick >= 0) {
        patch.push_back(pick);
        inPatch[pick] = 1;
      }
    }
    if (static_cast<int>(patch.size()) != logicalQubits) continue;

    Patch candidate;
    std::sort(patch.begin(), patch.end());
    candidate.qubits = patch;
    for (int q : patch) candidate.errorSum += errorOf(q);
    for (const auto& e : uniqueEdges) {
      if (inPatch[e.first] && inPatch[e.second]) ++candidate.edgeCount;
    }
    if (!have || betterPatch(candidate, best)) {
      best = std::move(candidate);
      have = true;
    }
  }

  return have ? best.qubits : std::vector<int>{};
}

}  // namespace sabre
}  // namespace qllvm
