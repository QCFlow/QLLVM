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
 * Per-device readout and two-qubit errors for placement / routing.
 *
 * Mirrors tket BackendInfo (node / link / readout) and Qiskit Target. Missing
 * CZ error rates are filled from pulse length: longer CZ -> larger proxy error.
 *******************************************************************************/
#pragma once

#include "qllvm/passes/SabreOptions.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace qllvm {
namespace sabre {

struct DeviceNoise {
  const std::vector<double>* readoutFid = nullptr;
  const std::vector<double>* twoQubitError = nullptr;
  int width = 0;
  double meanTwoQubitError = 0.01;
  double spectatorWeight = 0.0015;

  bool hasReadout() const { return readoutFid && !readoutFid->empty(); }
  bool hasTwoQubit() const { return twoQubitError && !twoQubitError->empty(); }
  bool active() const { return hasReadout() || hasTwoQubit(); }

  double readoutError(int q) const {
    if (!hasReadout() || q < 0 || q >= (int)readoutFid->size())
      return 0.02;
    double f = (*readoutFid)[q];
    if (f < 0.0 || f > 1.0) return 0.02;
    return 1.0 - f;
  }

  double linkError(int a, int b) const {
    if (a > b) std::swap(a, b);
    if (!hasTwoQubit() || width <= 0 || a < 0 || b < 0 || a >= width ||
        b >= width)
      return meanTwoQubitError;
    double e = (*twoQubitError)[(size_t)a * (size_t)width + (size_t)b];
    if (e < 0.0) return meanTwoQubitError;
    return e;
  }

  double hopWeight(int dist, int a, int b) const {
    if (dist < 0) return 1.0e12;
    if (dist == 0) return 0.0;
    if (dist == 1) return 1.0 + 8.0 * linkError(a, b);
    return (double)dist * (1.0 + 8.0 * meanTwoQubitError);
  }
};

inline DeviceNoise deviceNoiseFromOptions(const SabreOptions& opts) {
  DeviceNoise n;
  if (!opts.readoutFidelity.empty()) n.readoutFid = &opts.readoutFidelity;
  if (!opts.twoQubitError.empty()) n.twoQubitError = &opts.twoQubitError;
  n.width = opts.noiseWidth;
  if (n.width <= 0) {
    n.width = (int)opts.readoutFidelity.size();
    if (n.width <= 0 && !opts.twoQubitError.empty()) {
      n.width = (int)std::sqrt((double)opts.twoQubitError.size());
    }
  }
  if (n.hasTwoQubit() && n.width > 0) {
    double sum = 0;
    int cnt = 0;
    for (int a = 0; a < n.width; ++a) {
      for (int b = a + 1; b < n.width; ++b) {
        double e = (*n.twoQubitError)[(size_t)a * (size_t)n.width + (size_t)b];
        if (e >= 0.0) {
          sum += e;
          ++cnt;
        }
      }
    }
    if (cnt > 0) n.meanTwoQubitError = sum / cnt;
  }
  return n;
}

/// Map CZ pulse length to a proxy error in (0, 1). Longer pulses cost more.
inline std::vector<double> twoQubitErrorFromLengths(
    int width, const std::vector<std::pair<int, int>>& edges,
    const std::vector<double>& lengthNs) {
  std::vector<double> err((size_t)std::max(0, width) * (size_t)std::max(0, width),
                          -1.0);
  if (width <= 0 || edges.size() != lengthNs.size()) return err;
  double med = 80.0;
  std::vector<double> sorted = lengthNs;
  std::sort(sorted.begin(), sorted.end());
  if (!sorted.empty()) med = sorted[sorted.size() / 2];
  if (med < 1.0) med = 1.0;
  for (size_t i = 0; i < edges.size(); ++i) {
    int a = edges[i].first;
    int b = edges[i].second;
    if (a > b) std::swap(a, b);
    if (a < 0 || b < 0 || a >= width || b >= width) continue;
    double e = 0.008 * (lengthNs[i] / med);
    if (e < 0.001) e = 0.001;
    if (e > 0.25) e = 0.25;
    err[(size_t)a * (size_t)width + (size_t)b] = e;
    err[(size_t)b * (size_t)width + (size_t)a] = e;
  }
  return err;
}

}  // namespace sabre
}  // namespace qllvm
