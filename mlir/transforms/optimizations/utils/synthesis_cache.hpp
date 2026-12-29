// (C) Copyright QCFlow 2026. Licensed under Apache-2.0.
// Modified 2026-11-24: bounded, pure synthesis results survive optimization
// rounds within one compilation; no MLIR operation or SSA value is cached.
#pragma once
#include "gate_matrix.hpp"
#include "kak.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace qllvm {
namespace synthesis {
inline size_t storageBytes(const std::vector<utils::qop_t> &gates) {
  size_t bytes = gates.size() * sizeof(utils::qop_t);
  for (const auto &g : gates) bytes += g.first.size() + g.second.size() * sizeof(double);
  return bytes;
}
inline size_t storageBytes(const std::vector<kak::TMP_OP> &gates) {
  size_t bytes = gates.size() * sizeof(kak::TMP_OP);
  for (const auto &g : gates)
    bytes += g.name.size() + g.params.size() * sizeof(double) + g.indexs.size() * sizeof(int);
  return bytes;
}
template <typename Value> struct Memo {
  std::unordered_map<std::string, Value> values;
  size_t bytes = 0, hits = 0, misses = 0;
  bool find(const std::string &key, Value &out) {
    auto it = values.find(key);
    if (it == values.end()) {
      ++misses;
      return false;
    }
    ++hits;
    out = it->second;
    return true;
  }
  void insert(const std::string &key, const Value &value) {
    const size_t charge = key.size() + storageBytes(value) + sizeof(Value) + 64;
    if (values.size() < 4096 && key.size() <= 4096 && charge <= 4 * 1024 * 1024 - bytes) {
      if (values.emplace(key, value).second) bytes += charge;
    }
  }
};
struct CompilationCache {
  Memo<std::vector<utils::qop_t>> sequences1q;
  Memo<std::vector<kak::TMP_OP>> expand2q;
};
inline thread_local CompilationCache *currentCache = nullptr;

inline bool synthesisCacheEnabled() {
  const char *disabled = std::getenv("QLLVM_DISABLE_SYNTHESIS_CACHE");
  return !(disabled && std::strcmp(disabled, "1") == 0);
}

inline CompilationCache &persistentCompilationCache() {
  static thread_local CompilationCache cache;
  return cache;
}

/// Attach the bounded persistent synthesis cache for one pass invocation.
struct AttachPersistentCache {
  CompilationCache *previous = nullptr;
  AttachPersistentCache() {
    if (!synthesisCacheEnabled()) return;
    previous = currentCache;
    currentCache = &persistentCompilationCache();
  }
  ~AttachPersistentCache() { currentCache = previous; }
  AttachPersistentCache(const AttachPersistentCache &) = delete;
  AttachPersistentCache &operator=(const AttachPersistentCache &) = delete;
};

struct CacheScope {
  CompilationCache cache;
  CompilationCache *previous;
  CacheScope() : previous(currentCache) {
    if (!synthesisCacheEnabled()) {
      currentCache = nullptr;
      return;
    }
    currentCache = &cache;
  }
  ~CacheScope() { currentCache = previous; }
  CacheScope(const CacheScope &) = delete;
  CacheScope &operator=(const CacheScope &) = delete;
};

inline void appendComplex(std::string &key, std::complex<double> c) {
  double re = std::real(c);
  double im = std::imag(c);
  key.append(reinterpret_cast<const char *>(&re), sizeof(re));
  key.append(reinterpret_cast<const char *>(&im), sizeof(im));
}

template <typename Matrix> inline void canonicalizeGlobalPhase(Matrix &u) {
  std::complex<double> phase = u(0, 0);
  const int rows = static_cast<int>(u.rows());
  const int cols = static_cast<int>(u.cols());
  if (std::abs(phase) <= 1e-15) {
    for (int i = 0; i < rows && std::abs(phase) <= 1e-15; ++i)
      for (int j = 0; j < cols; ++j)
        if (std::abs(u(i, j)) > 1e-15) {
          phase = u(i, j);
          break;
        }
  }
  if (std::abs(phase) > 1e-15) u *= std::conj(phase) / std::abs(phase);
}

inline std::string matrix2cdCacheKey(const Eigen::Matrix2cd &unitary,
                                     const std::vector<utils::EulerBasis> &bases) {
  Eigen::Matrix2cd u = unitary;
  canonicalizeGlobalPhase(u);
  std::string key;
  key.reserve(64 + bases.size());
  appendComplex(key, u(0, 0));
  appendComplex(key, u(0, 1));
  appendComplex(key, u(1, 0));
  appendComplex(key, u(1, 1));
  for (auto basis : bases) key.push_back(static_cast<char>(basis));
  return key;
}

inline std::string basisKey(const std::unordered_set<std::string> &basis) {
  std::vector<std::string> names(basis.begin(), basis.end());
  std::sort(names.begin(), names.end());
  std::string result;
  for (const auto &name : names) {
    result += name;
    result.push_back('\0');
  }
  result.push_back('\0');
  return result;
}

inline std::string matrix4cdCacheKey(const Eigen::Matrix4cd &unitary,
                                     const std::unordered_set<std::string> &basis) {
  Eigen::Matrix4cd u = unitary;
  canonicalizeGlobalPhase(u);
  std::string key = basisKey(basis);
  key.reserve(key.size() + 4 * 4 * 16);
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) appendComplex(key, u(i, j));
  return key;
}
} // namespace synthesis
} // namespace qllvm