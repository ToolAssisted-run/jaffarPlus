#pragma once

/**
 * @file numa.hpp
 * @brief NUMA & LLC topology detection: distance/preference matrices, default core/LLC thread pinning,
 *        and per-domain delegate-thread selection, identifying threads by OpenMP thread id.
 */

#include "environment.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <jaffarCommon/exceptions.hpp>
#include <jaffarCommon/logger.hpp>
#include <jaffarCommon/parallel.hpp>
#include <map>
#include <mutex>
#include <numa.h>
#include <omp.h>
#include <sched.h>
#include <tuple>
#include <utility>
#include <vector>

namespace jaffarPlus
{

inline int _numaCount = 0; ///< Number of NUMA domains detected (numa_max_node() + 1, whatever the thread count).

inline int _threadCount = 0; ///< Number of threads to use.

inline int _llcCount = 1; ///< Number of active last-level cache (LLC) groups detected across worker threads.

inline std::vector<std::vector<size_t>> _numaDistanceMatrix; ///< NUMA distance matrix; entry [i][j] is the reported distance from domain i to domain j.

inline std::vector<std::vector<size_t>>
    _numaPreferenceMatrix; ///< NUMA preference matrix; row i lists domains ordered by ascending distance from domain i (ties rotated per source domain).

inline std::vector<int>                 _threadLlcDomain;     ///< Dense active LLC group id [0.._llcCount-1] for each OpenMP thread id.
inline std::vector<int>                 _llcToNumaDomain;     ///< NUMA domain owning each dense LLC group id.
inline std::vector<std::vector<size_t>> _llcPreferenceMatrix; ///< Per-LLC preference order: self, sibling LLCs on same NUMA node, then remote LLCs by NUMA distance.

inline std::vector<ssize_t> _numaDelegateThreadId; ///< Delegate thread (OpenMP thread id) per NUMA domain, or -1 if none assigned.

inline thread_local int _preferredNumaDomain = 0; ///< Thread-local preferred NUMA domain (the NUMA node of the CPU the thread ran on at initialization).

inline thread_local int _myThreadId = 0; ///< Thread-local dense OpenMP thread id of the current thread.

/**
 * @brief Tells whether a NUMA domain owns a delegate (worker) thread, i.e. whether it holds state storage.
 * @param numaDomain The NUMA domain index.
 * @return true if at least one worker thread runs on that domain.
 */
__INLINE__ bool isNumaDomainActive(const int numaDomain) { return _numaDelegateThreadId[numaDomain] >= 0; }

/**
 * @brief Reads a small non-negative integer sysfs attribute, returning @p fallback if unavailable.
 * @param path     Sysfs attribute file path.
 * @param fallback Value returned when the attribute cannot be read.
 * @return Parsed integer attribute or @p fallback.
 */
__INLINE__ int readSysfsInt(const char* path, const int fallback)
{
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) return fallback;
  int val = fallback;
  if (std::fscanf(f, "%d", &val) != 1) val = fallback;
  std::fclose(f);
  return val;
}

/**
 * @brief Returns the sysfs L3 (or L2 fallback, then NUMA node) cache group id for logical CPU @p cpu.
 * @param cpu              Logical CPU id.
 * @param numaNodeFallback Fallback id returned if sysfs cache topology is unavailable.
 * @return Cache group id for @p cpu, or @p numaNodeFallback.
 */
__INLINE__ int cpuLlcId(const int cpu, const int numaNodeFallback)
{
  if (cpu < 0) return numaNodeFallback;
  char path[128];
  std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index3/id", cpu);
  int id = readSysfsInt(path, -1);
  if (id >= 0) return id;
  std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index2/id", cpu);
  id = readSysfsInt(path, -1);
  return id >= 0 ? id : numaNodeFallback;
}

/**
 * @brief Initializes NUMA / LLC / core-affinity state.
 * @details Checks for libnuma support, applies the JAFFAR_ENGINE_OVERRIDE_MAX_THREAD_COUNT environment
 * variable (if set), fixes the OpenMP team size (dynamic adjustment off, so every parallel region runs
 * exactly the same threads and the thread-local identities below stay valid), detects NUMA and LLC
 * topology, builds the NUMA and LLC distance/preference matrices, and selects one delegate thread per
 * active NUMA domain. Unless OMP_PROC_BIND or GOMP_CPU_AFFINITY is set, binds workers cleanly across
 * LLCs/nodes (preferring distinct physical cores per LLC first and contiguous worker ids per LLC).
 * @throws A runtime error if the system does not provide NUMA detection support, or if the thread
 *         count override is not a positive number.
 */
__INLINE__ void initializeNUMA()
{
  if (numa_available() < 0) JAFFAR_THROW_RUNTIME("The system does not provide NUMA detection support.\n");

  size_t threadCountOverride = 0;
  if (getEnvironmentUnsigned("JAFFAR_ENGINE_OVERRIDE_MAX_THREAD_COUNT", threadCountOverride))
  {
    if (threadCountOverride == 0) JAFFAR_THROW_RUNTIME("[ERROR] JAFFAR_ENGINE_OVERRIDE_MAX_THREAD_COUNT must be at least 1\n");
    jaffarCommon::parallel::setThreadCount(threadCountOverride);
  }

  omp_set_dynamic(0);

  _threadCount = jaffarCommon::parallel::getMaxThreadCount();
  _numaCount   = numa_max_node() + 1;

  _numaDistanceMatrix.assign(_numaCount, std::vector<size_t>(_numaCount, 0));
  for (ssize_t i = 0; i < _numaCount; i++)
    for (ssize_t j = 0; j < _numaCount; j++) _numaDistanceMatrix[i][j] = (size_t)numa_distance(i, j);

  _numaPreferenceMatrix.assign(_numaCount, std::vector<size_t>());
  for (ssize_t i = 0; i < _numaCount; i++)
  {
    std::map<size_t, std::vector<int>> localPreferenceMap;
    for (ssize_t j = 0; j < _numaCount; j++) localPreferenceMap[_numaDistanceMatrix[i][j]].push_back(j);
    for (const auto& entry : localPreferenceMap)
    {
      const auto& grp = entry.second;
      for (ssize_t j = 0; j < (ssize_t)grp.size(); j++)
      {
        const size_t offset = (j + i) % grp.size();
        _numaPreferenceMatrix[i].push_back(grp[offset]);
      }
    }
  }

  _numaDelegateThreadId.assign(_numaCount, -1);

  const bool             userPlacement = std::getenv("OMP_PROC_BIND") != nullptr || std::getenv("GOMP_CPU_AFFINITY") != nullptr;
  std::vector<int>       threadAssignedCpu;
  std::vector<int>       threadAssignedNode;
  std::vector<cpu_set_t> nodeCpus;
  if (userPlacement == false)
  {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0)
    {
      nodeCpus.resize(_numaCount);
      for (auto& set : nodeCpus) CPU_ZERO(&set);

      struct LlcBucket
      {
        std::vector<int> primaries;
        std::vector<int> siblings;
      };
      std::vector<std::map<int, LlcBucket>>     nodeLlcs(_numaCount);
      std::map<std::tuple<int, int, int>, bool> seenPhysCore;
      std::vector<size_t>                       nodeCpuCount(_numaCount, 0);
      size_t                                    totalCpus = 0;

      for (int cpu = 0; cpu < CPU_SETSIZE; cpu++)
      {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        int node = numa_node_of_cpu(cpu);
        if (node < 0 || node >= _numaCount) node = 0;
        CPU_SET(cpu, &nodeCpus[node]);
        nodeCpuCount[node]++;
        totalCpus++;

        const int llcId = cpuLlcId(cpu, node);
        char      pPath[128], cPath[128];
        std::snprintf(pPath, sizeof(pPath), "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
        std::snprintf(cPath, sizeof(cPath), "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
        const int pkgId  = readSysfsInt(pPath, 0);
        const int coreId = readSysfsInt(cPath, cpu);

        auto& bucket = nodeLlcs[node][llcId];
        auto  key    = std::make_tuple(pkgId, llcId, coreId);
        if (seenPhysCore.emplace(key, true).second)
          bucket.primaries.push_back(cpu);
        else
          bucket.siblings.push_back(cpu);
      }

      if (totalCpus > 0 && _threadCount <= (int)totalCpus)
      {
        std::vector<int> nodeThreadCount(_numaCount, 0);
        for (int t = 0; t < _threadCount; t++)
        {
          const double position   = ((double)t + 0.5) / (double)_threadCount * (double)totalCpus;
          size_t       cumulative = 0, node = 0;
          for (node = 0; node < (size_t)_numaCount; node++)
          {
            cumulative += nodeCpuCount[node];
            if (position < (double)cumulative) break;
          }
          nodeThreadCount[std::min(node, (size_t)_numaCount - 1)]++;
        }

        threadAssignedCpu.assign(_threadCount, -1);
        int tCursor = 0;
        for (int n = 0; n < _numaCount; n++)
        {
          const int m = nodeThreadCount[n];
          if (m <= 0 || nodeLlcs[n].empty()) continue;

          std::vector<LlcBucket*> llcList;
          size_t                  nodePrimaries = 0;
          for (auto& kv : nodeLlcs[n])
          {
            llcList.push_back(&kv.second);
            nodePrimaries += kv.second.primaries.size();
          }

          const bool       useOnlyPrimaries = ((size_t)m <= nodePrimaries);
          const size_t     capTotal         = useOnlyPrimaries ? nodePrimaries : nodeCpuCount[n];
          const size_t     numLlcs          = llcList.size();
          std::vector<int> llcQuota(numLlcs, 0);

          for (int k = 0; k < m; k++)
          {
            const double pos = ((double)k + 0.5) / (double)m * (double)capTotal;
            size_t       acc = 0, idx = 0;
            for (idx = 0; idx < numLlcs; idx++)
            {
              acc += useOnlyPrimaries ? llcList[idx]->primaries.size() : (llcList[idx]->primaries.size() + llcList[idx]->siblings.size());
              if (pos < (double)acc) break;
            }
            llcQuota[std::min(idx, numLlcs - 1)]++;
          }

          int deficit = 0;
          for (size_t idx = 0; idx < numLlcs; idx++)
          {
            const int maxHere = (int)(useOnlyPrimaries ? llcList[idx]->primaries.size() : (llcList[idx]->primaries.size() + llcList[idx]->siblings.size()));
            if (llcQuota[idx] > maxHere)
            {
              deficit += llcQuota[idx] - maxHere;
              llcQuota[idx] = maxHere;
            }
          }
          for (size_t idx = 0; idx < numLlcs && deficit > 0; idx++)
          {
            const int maxHere = (int)(useOnlyPrimaries ? llcList[idx]->primaries.size() : (llcList[idx]->primaries.size() + llcList[idx]->siblings.size()));
            const int give    = std::min(deficit, maxHere - llcQuota[idx]);
            llcQuota[idx] += give;
            deficit -= give;
          }

          for (size_t idx = 0; idx < numLlcs; idx++)
          {
            const int q     = llcQuota[idx];
            int       taken = 0;
            for (int c : llcList[idx]->primaries)
            {
              if (taken >= q) break;
              threadAssignedCpu[tCursor++] = c;
              taken++;
            }
            if (!useOnlyPrimaries)
              for (int c : llcList[idx]->siblings)
              {
                if (taken >= q) break;
                threadAssignedCpu[tCursor++] = c;
                taken++;
              }
          }
        }
      }
      else if (totalCpus > 0 && _numaCount > 1)
      {
        threadAssignedNode.resize(_threadCount);
        for (int t = 0; t < _threadCount; t++)
        {
          const double position   = ((double)t + 0.5) / (double)_threadCount * (double)totalCpus;
          size_t       cumulative = 0, node = 0;
          for (node = 0; node < (size_t)_numaCount; node++)
          {
            cumulative += nodeCpuCount[node];
            if (position < (double)cumulative) break;
          }
          threadAssignedNode[t] = (int)std::min(node, (size_t)_numaCount - 1);
        }
      }
    }
  }

  const bool bindCpu  = threadAssignedCpu.empty() == false;
  const bool bindNode = threadAssignedNode.empty() == false;

  std::vector<int> threadMemNode(_threadCount, 0);
  std::vector<int> threadSysLlc(_threadCount, 0);

  std::mutex workMutex;
  JAFFAR_PARALLEL
  {
    const int t        = jaffarCommon::parallel::getThreadId();
    int       boundCpu = -1;
    int       boundN   = -1;
    if (bindCpu && t < _threadCount && threadAssignedCpu[t] >= 0)
    {
      cpu_set_t one;
      CPU_ZERO(&one);
      CPU_SET(threadAssignedCpu[t], &one);
      if (sched_setaffinity(0, sizeof(cpu_set_t), &one) == 0)
      {
        boundCpu = threadAssignedCpu[t];
        boundN   = numa_node_of_cpu(boundCpu);
      }
    }
    else if (bindNode && t < _threadCount)
    {
      if (sched_setaffinity(0, sizeof(cpu_set_t), &nodeCpus[threadAssignedNode[t]]) == 0) boundN = threadAssignedNode[t];
    }

    _myThreadId          = t;
    const int actualCpu  = boundCpu >= 0 ? boundCpu : sched_getcpu();
    const int node       = boundN >= 0 ? boundN : numa_node_of_cpu(actualCpu);
    _preferredNumaDomain = (node >= 0 && node < _numaCount) ? node : 0;

    if (t < _threadCount)
    {
      threadMemNode[t] = _preferredNumaDomain;
      threadSysLlc[t]  = cpuLlcId(actualCpu, _preferredNumaDomain);
    }

    workMutex.lock();
    if (_numaDelegateThreadId[_preferredNumaDomain] == -1) _numaDelegateThreadId[_preferredNumaDomain] = _myThreadId;
    workMutex.unlock();
  }

  std::map<std::pair<int, int>, int> llcGroupMap;
  _threadLlcDomain.resize(_threadCount);
  _llcToNumaDomain.clear();
  for (int t = 0; t < _threadCount; t++)
  {
    const auto key = std::make_pair(threadMemNode[t], threadSysLlc[t]);
    auto       it  = llcGroupMap.find(key);
    if (it == llcGroupMap.end())
    {
      const int denseId = (int)_llcToNumaDomain.size();
      llcGroupMap.emplace(key, denseId);
      _llcToNumaDomain.push_back(threadMemNode[t]);
      _threadLlcDomain[t] = denseId;
    }
    else
      _threadLlcDomain[t] = it->second;
  }
  _llcCount = std::max(1, (int)_llcToNumaDomain.size());
  if (_llcToNumaDomain.empty()) _llcToNumaDomain.push_back(0);

  _llcPreferenceMatrix.assign(_llcCount, std::vector<size_t>());
  for (int c = 0; c < _llcCount; c++)
  {
    const int srcNode = _llcToNumaDomain[c];
    for (const size_t dstNode : _numaPreferenceMatrix[srcNode])
    {
      std::vector<int> sameNode;
      for (int k = 0; k < _llcCount; k++)
        if (_llcToNumaDomain[k] == (int)dstNode) sameNode.push_back(k);
      if (sameNode.empty()) continue;

      if ((int)dstNode == srcNode)
      {
        size_t pos = 0;
        for (size_t idx = 0; idx < sameNode.size(); idx++)
          if (sameNode[idx] == c)
          {
            pos = idx;
            break;
          }
        for (size_t idx = 0; idx < sameNode.size(); idx++) _llcPreferenceMatrix[c].push_back((size_t)sameNode[(pos + idx) % sameNode.size()]);
      }
      else
      {
        for (size_t idx = 0; idx < sameNode.size(); idx++) _llcPreferenceMatrix[c].push_back((size_t)sameNode[(idx + (size_t)c) % sameNode.size()]);
      }
    }
  }

  if (bindCpu)
    jaffarCommon::logger::log("[J+] Worker threads pinned across %d LLC(s) / %d NUMA node(s) (physical cores first; set OMP_PROC_BIND to override)\n", _llcCount, _numaCount);
  else if (bindNode)
    jaffarCommon::logger::log("[J+] Worker threads bound to their NUMA node, spread over the nodes (set OMP_PROC_BIND to choose the placement yourself)\n");
}

} // namespace jaffarPlus
