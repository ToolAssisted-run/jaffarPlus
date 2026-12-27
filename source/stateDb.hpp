#pragma once

/**
 * @file stateDb.hpp
 * @brief Per-NUMA/LLC-sharded database of serialized game states, with reward-ordered queues that feed
 *        the search one step at a time and a free-slot pool the workers draw from.
 */

#include "environment.hpp"
#include "inputHistory/inputHistory.hpp"
#include "numa.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <jaffarCommon/bitwise.hpp>
#include <jaffarCommon/concurrent.hpp>
#include <jaffarCommon/deserializers/contiguous.hpp>
#include <jaffarCommon/json.hpp>
#include <jaffarCommon/logger.hpp>
#include <jaffarCommon/parallel.hpp>
#include <jaffarCommon/serializers/contiguous.hpp>
#include <limits>
#include <memory>
#include <omp.h>
#include <utmpx.h>
#include <vector>

/// @brief Alignment boundary (in bytes) each stored state is padded up to, for vectorized access and false-sharing avoidance.
#define _JAFFAR_STATE_PADDING_BYTES 16

namespace jaffarPlus
{

/**
 * @brief Stores serialized game states across the machine's NUMA domains and LLC-sharded queues,
 *        serving them to the search engine in reward-ordered, per-step batches.
 *
 * @details Each NUMA domain owns a contiguous slab of state slots (allocated on that node) and a
 * parallel cold history slab. Within each active NUMA domain, current-state DrainBuffers and
 * free-slot queues are sharded across its Last-Level Cache (LLC) domains so concurrent pop/getFree/
 * return operations avoid cross-chiplet atomic bouncing. Workers collect produced states per thread
 * in private next buffers; @ref advanceStep gathers them per NUMA domain, sorts them best-reward first
 * with an OpenMP-parallel MSD/LSD float radix sort, and scatters their pointers across that
 * domain's LLC current-state queues.
 */
class StateDb
{
public:
  /**
   * @brief Constructs the state database and reads its maximum size from configuration.
   * @param r Runner whose serialized state sizes determine slab capacity.
   * @param config JSON object supplying `"Max Size (Mb)"` (also overridable via `JAFFAR_ENGINE_OVERRIDE_MAX_STATEDB_SIZE_MB`).
   */
  StateDb(Runner& r, nlohmann::json& config) : _runner(&r)
  {
    jaffarCommon::logger::log("[J+] Initializing State Database...\n");

    // Getting maximum state db size from config (optionally overridden from env)
    _maxSizeMb = jaffarCommon::json::popNumber<size_t>(config, "Max Size (Mb)");
    getEnvironmentUnsigned("JAFFAR_ENGINE_OVERRIDE_MAX_STATEDB_SIZE_MB", _maxSizeMb);
  }

  /// @brief Configured maximum state-DB footprint in bytes (used by the engine's combined RAM guard).
  __INLINE__ size_t getMaxBudgetBytes() const { return _maxSizeMb * 1024UL * 1024UL; }

  /**
   * @brief Memory the per-state queue structures can take on top of the slabs, in bytes.
   * @details Worst-case sum per state slot: two entries in the domain's radix sort/scratch buffers, up
   *          to two in the per-thread next-state buffers (vectors grow by doubling), and one pointer in
   *          the current-state buffer.
   */
  __INLINE__ size_t getQueueOverheadBytes() const
  {
    size_t slotSize = _runner->getHotStateSize();
    if (slotSize % _JAFFAR_STATE_PADDING_BYTES != 0) slotSize = (slotSize / _JAFFAR_STATE_PADDING_BYTES + 1) * _JAFFAR_STATE_PADDING_BYTES;
    slotSize += _runner->getHistorySize();
    const size_t states = getMaxBudgetBytes() / std::max(slotSize, (size_t)1);
    return states * (4 * sizeof(nextEntry_t) + sizeof(void*));
  }

  /**
   * @brief Frees the per-NUMA state slabs, history slabs, sharded current-state queues and sort buffers.
   */
  ~StateDb()
  {
    for (auto* queue : _shardCurrentStateQueues) delete queue;
    for (size_t i = 0; i < _numaSortBuffers.size(); i++)
      if (_numaSortBuffers[i] != nullptr) numa_free(_numaSortBuffers[i], _maxStatesPerNuma[i] * sizeof(nextEntry_t));
    for (size_t i = 0; i < _numaSortScratch.size(); i++)
      if (_numaSortScratch[i] != nullptr) numa_free(_numaSortScratch[i], _maxStatesPerNuma[i] * sizeof(nextEntry_t));
    for (size_t i = 0; i < _internalBuffersStart.size(); i++)
      if (_internalBuffersStart[i] != nullptr) numa_free(_internalBuffersStart[i], _allocableBytesPerNuma[i]);
    for (size_t i = 0; i < _histBuffersStart.size(); i++)
      if (_histBuffersStart[i] != nullptr) numa_free(_histBuffersStart[i], _maxStatesPerNuma[i] * _histSize);
  }

  /**
   * @brief Allocates and initializes the per-NUMA state slabs, LLC-sharded queues, and per-thread caches.
   *
   * @details Computes the padded hot state size and its magic-reciprocal multiplier, checks per-NUMA
   * free memory, sets up per-LLC (or fallback per-NUMA) sharded current/free queues, allocates and
   * first-touch faults all slabs on their owning NUMA node, initializes cold input-history slots, and
   * populates every shard's free-state queue in parallel.
   */
  __INLINE__ void initialize()
  {
    // Cold (input history) and hot (emulator/game state) sizes from the runner
    _ih                 = _runner->getInputHistory();
    _stateSizeRaw       = _runner->getHotStateSize();
    _histSize           = _runner->getHistorySize();
    _fullStateSizeBytes = _runner->getStateSize();

    // Calculating padded hot state size, aligned to _JAFFAR_STATE_PADDING_BYTES
    _stateSize                 = _stateSizeRaw;
    const size_t baseStateSize = _stateSize;
    if (_stateSize % _JAFFAR_STATE_PADDING_BYTES != 0) _stateSize = ((baseStateSize / _JAFFAR_STATE_PADDING_BYTES) + 1) * _JAFFAR_STATE_PADDING_BYTES;
    _stateSizePadding = _stateSize - baseStateSize;

    // Precompute exact 64-bit magic reciprocal for fast slot index computation:
    // For s > 1, k = floor(log2(s)), shift = 63 + k, M = ceil(2^(63+k) / s) <= 2^63 (fits in uint64_t).
    // For any diff = i * s with i < 2^30 and s < 2^30, ((__uint128_t)diff * M) >> shift == i exact.
    _stateSizeInvMult  = 0;
    _stateSizeInvShift = 0;
    if (_stateSize > 1)
    {
      const uint32_t k   = 63u - (uint32_t)__builtin_clzll((uint64_t)_stateSize);
      _stateSizeInvShift = (uint8_t)(63u + k);
      _stateSizeInvMult  = (uint64_t)((((__uint128_t)1 << _stateSizeInvShift) + (uint64_t)_stateSize - 1) / (uint64_t)_stateSize);
    }

    // Allocating per-thread statistics counters and free-slot caches (all zero-initialized)
    _statCounters.assign(_threadCount, statCounters_t{});
    _freeStateCache.assign(_threadCount, freeStateCache_t{});

    // Distributing memory only across NUMA domains that actually have worker threads
    size_t activeNumaCount = 0;
    for (int i = 0; i < _numaCount; i++)
      if (isNumaDomainActive(i)) activeNumaCount++;
    if (activeNumaCount == 0) JAFFAR_THROW_LOGIC("No NUMA domain has a worker thread. This must be a bug in Jaffar\n");

    const size_t stateDbSizePerNUMA = (_maxSizeMb * 1024 * 1024) / activeNumaCount;

    _maxSizePerNuma.assign(_numaCount, 0);
    for (int i = 0; i < _numaCount; i++)
      if (isNumaDomainActive(i)) _maxSizePerNuma[i] = stateDbSizePerNUMA;

    // Getting maximum number of states for each NUMA domain (hot padded slot + cold history slot)
    _maxStatesPerNuma.assign(_numaCount, 0);
    _currentStatesPerNuma.assign(_numaCount, 0);
    for (int i = 0; i < _numaCount; i++)
      if (isNumaDomainActive(i)) _maxStatesPerNuma[i] = std::max(_maxSizePerNuma[i] / (_stateSize + _histSize), 1ul);

    // Checking that each domain's free memory holds its slabs plus the per-slot queue structures
    // allocated on it (the next-state sort/scratch buffers and the current-state buffer)
    for (int i = 0; i < _numaCount; i++)
    {
      if (_maxStatesPerNuma[i] == 0) continue;
      long long freeMemory = 0;
      numa_node_size64(i, &freeMemory);
      const size_t required = _maxSizePerNuma[i] + _maxStatesPerNuma[i] * (2 * sizeof(nextEntry_t) + sizeof(void*));
      if (required > (size_t)freeMemory) JAFFAR_THROW_RUNTIME("The requested memory (%lu) for NUMA domain %d exceeds its available free space (%lld)\n", required, i, freeMemory);
    }

    // Getting totals for statistics
    _maxSize   = 0;
    _maxStates = 0;
    for (int i = 0; i < _numaCount; i++)
    {
      _maxSize += _maxSizePerNuma[i];
      _maxStates += _maxStatesPerNuma[i];
    }

    // DrainBuffer uses 32-bit claim counters and atomicQueue_t rounds capacity to a power of two <= 2^30
    constexpr size_t maxStatesPerNumaLimit = 1ul << 30;
    for (int i = 0; i < _numaCount; i++)
      if (_maxStatesPerNuma[i] > maxStatesPerNumaLimit)
        JAFFAR_THROW_RUNTIME("State count per NUMA domain (%lu) exceeds the free-slot queue limit (%lu). Reduce 'Max Size (Mb)' or use larger states\n", _maxStatesPerNuma[i],
                             maxStatesPerNumaLimit);

    // Build queue shard topology: use LLC shards when initialized by initializeNUMA(), else fall back to 1 shard per active NUMA domain.
    _myQueueShard.assign(_threadCount, 0);
    _domainShards.assign(_numaCount, {});
    const bool hasLlcTopo = (_threadLlcDomain.size() == (size_t)_threadCount && _llcToNumaDomain.size() == (size_t)_llcCount &&
                             _llcPreferenceMatrix.size() == (size_t)_llcCount && _llcCount > 1);
    if (hasLlcTopo)
    {
      _shardCount = _llcCount;
      _shardToNuma.resize(_shardCount);
      for (int s = 0; s < _shardCount; s++)
      {
        const int d     = _llcToNumaDomain[s];
        _shardToNuma[s] = d;
        _domainShards[d].push_back(s);
      }
      for (int t = 0; t < _threadCount; t++) _myQueueShard[t] = _threadLlcDomain[t];
      _shardPreferenceMatrix = _llcPreferenceMatrix;
    }
    else
    {
      std::vector<int> domainToShard(_numaCount, -1);
      for (int d = 0; d < _numaCount; d++)
        if (_maxStatesPerNuma[d] > 0)
        {
          const int s      = (int)_shardToNuma.size();
          domainToShard[d] = s;
          _shardToNuma.push_back(d);
          _domainShards[d].push_back(s);
        }
      _shardCount = (int)_shardToNuma.size();
      JAFFAR_PARALLEL
      {
        const int t = jaffarCommon::parallel::getThreadId();
        if (t < _threadCount) _myQueueShard[t] = domainToShard[_preferredNumaDomain] >= 0 ? domainToShard[_preferredNumaDomain] : 0;
      }
      _shardPreferenceMatrix.assign(_shardCount, std::vector<size_t>());
      for (int s = 0; s < _shardCount; s++)
      {
        const int d = _shardToNuma[s];
        for (const size_t dstD : _numaPreferenceMatrix[d])
          if (domainToShard[dstD] >= 0) _shardPreferenceMatrix[s].push_back((size_t)domainToShard[dstD]);
      }
    }

    // Clamp shards per domain when a tiny test DB has fewer slots than shards
    for (int d = 0; d < _numaCount; d++)
    {
      if (_domainShards[d].size() > 1 && _maxStatesPerNuma[d] < _domainShards[d].size())
      {
        const int primaryShard = _domainShards[d][0];
        for (int t = 0; t < _threadCount; t++)
          if (_shardToNuma[_myQueueShard[t]] == d) _myQueueShard[t] = primaryShard;
        _domainShards[d].resize(1);
      }
    }

    _shardDelegateThreadId.assign(_shardCount, -1);
    for (int t = 0; t < _threadCount; t++)
    {
      const int s = _myQueueShard[t];
      if (_shardDelegateThreadId[s] == -1) _shardDelegateThreadId[s] = t;
    }

    // Determine contiguous slot ranges [startSlot, endSlot) owned by each shard inside its domain's slab
    _shardStartSlot.assign(_shardCount, 0);
    _shardEndSlot.assign(_shardCount, 0);
    _domainShardStep.assign(_numaCount, 1);
    for (int d = 0; d < _numaCount; d++)
    {
      const auto& dShards = _domainShards[d];
      if (dShards.empty()) continue;
      const size_t K    = dShards.size();
      const size_t N    = _maxStatesPerNuma[d];
      const size_t step = (N + K - 1) / K;
      _domainShardStep[d] = std::max<size_t>(step, 1);
      for (size_t k = 0; k < K; k++)
      {
        const int    s     = dShards[k];
        const size_t st    = std::min(k * step, N);
        const size_t en    = std::min((k + 1) * step, N);
        _shardStartSlot[s] = st;
        _shardEndSlot[s]   = en;
      }
    }

    // Allocate current-state DrainBuffers (one per active shard) on each shard's delegate thread
    _shardCurrentStateQueues.assign(_shardCount, nullptr);
    JAFFAR_PARALLEL
    {
      const ssize_t tid = (ssize_t)jaffarCommon::parallel::getThreadId();
      if (tid < (ssize_t)_threadCount)
      {
        const int s = _myQueueShard[tid];
        if (tid == _shardDelegateThreadId[s] && _shardEndSlot[s] > _shardStartSlot[s])
        {
          const int    d   = _shardToNuma[s];
          const size_t K   = _domainShards[d].size();
          const size_t cap = (_maxStatesPerNuma[d] + K - 1) / K + 1;
          auto*        q   = new jaffarCommon::concurrent::DrainBuffer<void*>();
          q->reserve(cap);
          _shardCurrentStateQueues[s] = q;
        }
      }
    }

    // Per-thread next-state buffers and persistent advanceStep scratch
    _nextBuffers.clear();
    _nextBuffers.resize(_threadCount);
    _threadDomainOffset.assign((size_t)_threadCount * (size_t)_numaCount, 0);
    _threadAtLevel.assign((size_t)_threadCount, 0);
    _domainCount.assign((size_t)_numaCount, 0);
    _domainOrDiff.assign((size_t)_numaCount, 0);
    _radixHist.assign((size_t)_threadCount * RADIX_STRIDE, 0);

    // Per-domain sort and radix-scratch buffers on each domain's node
    _numaSortBuffers.assign(_numaCount, nullptr);
    _numaSortScratch.assign(_numaCount, nullptr);
    for (int i = 0; i < _numaCount; i++)
      if (_maxStatesPerNuma[i] > 0)
      {
        _numaSortBuffers[i] = (nextEntry_t*)numa_alloc_onnode(_maxStatesPerNuma[i] * sizeof(nextEntry_t), i);
        _numaSortScratch[i] = (nextEntry_t*)numa_alloc_onnode(_maxStatesPerNuma[i] * sizeof(nextEntry_t), i);
        if (_numaSortBuffers[i] == nullptr || _numaSortScratch[i] == nullptr)
          JAFFAR_THROW_RUNTIME("Error trying to allocate the next-state sort buffers for numa domain %d\n", i);
      }

    // Getting number of bytes to reserve for each NUMA domain
    _allocableBytesPerNuma.resize(_numaCount);
    for (int i = 0; i < _numaCount; i++) _allocableBytesPerNuma[i] = _maxStatesPerNuma[i] * _stateSize;

    // The domain holding every slot, when only one does (getStateNumaDomain needs no search then)
    _singleSlabDomain = -1;
    for (int i = 0; i < _numaCount; i++)
      if (_maxStatesPerNuma[i] > 0) _singleSlabDomain = (_singleSlabDomain == -1) ? i : -2;
    if (_singleSlabDomain < 0) _singleSlabDomain = -1;

    // Allocating state data blocks
    _internalBuffersStart.assign(_numaCount, nullptr);
    _internalBuffersEnd.assign(_numaCount, nullptr);
    for (int i = 0; i < _numaCount; i++)
    {
      if (_allocableBytesPerNuma[i] == 0) continue;
      _internalBuffersStart[i] = (uint8_t*)numa_alloc_onnode(_allocableBytesPerNuma[i], i);
      if (_internalBuffersStart[i] == NULL) JAFFAR_THROW_RUNTIME("Error trying to allocate memory for numa domain %d\n", i);
      _internalBuffersEnd[i] = &_internalBuffersStart[i][_allocableBytesPerNuma[i]];
    }

    // Allocating parallel cold (history) slabs on the same NUMA nodes
    _histBuffersStart.assign(_numaCount, nullptr);
    if (_histSize > 0)
      for (int i = 0; i < _numaCount; i++)
      {
        if (_maxStatesPerNuma[i] == 0) continue;
        _histBuffersStart[i] = (uint8_t*)numa_alloc_onnode(_maxStatesPerNuma[i] * _histSize, i);
        if (_histBuffersStart[i] == NULL) JAFFAR_THROW_RUNTIME("Error trying to allocate history slab for numa domain %d\n", i);
      }

    // Initializing slabs and sort buffers (first-touch page faulting in parallel)
    const size_t pageSize = sysconf(_SC_PAGESIZE);

    for (int numaNodeIdx = 0; numaNodeIdx < _numaCount; numaNodeIdx++) JAFFAR_PARALLEL_FOR
    for (size_t i = 0; i < _allocableBytesPerNuma[numaNodeIdx]; i += pageSize) _internalBuffersStart[numaNodeIdx][i] = 1;

    for (int numaNodeIdx = 0; numaNodeIdx < _numaCount; numaNodeIdx++) JAFFAR_PARALLEL_FOR
    for (size_t i = 0; i < _maxStatesPerNuma[numaNodeIdx] * _histSize; i += pageSize) _histBuffersStart[numaNodeIdx][i] = 1;

    for (int numaNodeIdx = 0; numaNodeIdx < _numaCount; numaNodeIdx++)
      if (_numaSortBuffers[numaNodeIdx] != nullptr)
      {
        auto* const b1 = (uint8_t*)_numaSortBuffers[numaNodeIdx];
        auto* const b2 = (uint8_t*)_numaSortScratch[numaNodeIdx];
        JAFFAR_PARALLEL_FOR
        for (size_t i = 0; i < _maxStatesPerNuma[numaNodeIdx] * sizeof(nextEntry_t); i += pageSize)
        {
          b1[i] = 0;
          b2[i] = 0;
        }
      }

    // Initialize every cold history slot (e.g. "empty" marker) in parallel
    if (_histSize > 0)
      for (int numaNodeIdx = 0; numaNodeIdx < _numaCount; numaNodeIdx++) JAFFAR_PARALLEL_FOR
    for (size_t s = 0; s < _maxStatesPerNuma[numaNodeIdx]; s++) _ih->initColdSlot(&_histBuffersStart[numaNodeIdx][s * _histSize]);

    // Build per-shard free-slot queues in parallel across shard delegates
    _freeStateQueues.resize(_shardCount);
    std::atomic<size_t> rejectedSlots{0};
    JAFFAR_PARALLEL
    {
      const ssize_t tid = (ssize_t)jaffarCommon::parallel::getThreadId();
      if (tid < (ssize_t)_threadCount)
      {
        const int s = _myQueueShard[tid];
        if (tid == _shardDelegateThreadId[s] && _shardEndSlot[s] > _shardStartSlot[s])
        {
          const int    d      = _shardToNuma[s];
          const size_t st     = _shardStartSlot[s];
          const size_t en     = _shardEndSlot[s];
          const size_t count  = en - st;
          _freeStateQueues[s] = std::make_unique<jaffarCommon::concurrent::atomicQueue_t<void*>>(count);
          for (size_t idx = st; idx < en; idx++)
            if (_freeStateQueues[s]->try_push((void*)&_internalBuffersStart[d][idx * _stateSize]) == false) rejectedSlots++;
        }
      }
    }
    if (rejectedSlots > 0) JAFFAR_THROW_RUNTIME("The free-slot queues rejected %lu state slots. This must be a bug in Jaffar\n", rejectedSlots.load());
  }

  /**
   * @brief Serializes the runner's full state (hot data + full bit-packed input history) into a standalone buffer.
   * @param r Runner to read the state from.
   * @param statePtr Destination buffer of at least @ref getFullStateSize() bytes.
   * @return Total number of bytes written.
   */
  __INLINE__ size_t saveStateFromRunner(Runner& r, void* statePtr)
  {
    jaffarCommon::serializer::Contiguous s(statePtr, _fullStateSizeBytes);
    r.serializeState(s);
    return s.getOutputSize();
  }

  /**
   * @brief Serializes the runner into a state-database slab slot (hot state here, cold history in the mirror slab).
   * @param r Runner to serialize from.
   * @param statePtr Destination slot in one of the hot state slabs.
   * @return Number of hot-state bytes written.
   */
  __INLINE__ size_t saveStateToSlot(Runner& r, void* statePtr)
  {
    jaffarCommon::serializer::Contiguous s(statePtr, _stateSizeRaw);
    r.serializeHotState(s);
    jaffarCommon::serializer::Contiguous h(getHistoryPtr(statePtr), _histSize);
    r.serializeHistory(h);
    return s.getOutputSize();
  }

  /**
   * @brief Gathers a slab slot's hot state and its cold history mirror into a standalone full-state buffer.
   * @param slotPtr Source slot inside a state-DB slab.
   * @param buffer Destination buffer of at least @ref getFullStateSize() bytes.
   * @param stepCount Number of engine steps recorded in the slot's history.
   */
  __INLINE__ void captureSlotToBuffer(const void* slotPtr, void* buffer, const size_t stepCount)
  {
    memcpy(buffer, slotPtr, _stateSizeRaw);
    _ih->captureColdToFull(getHistoryPtr(const_cast<void*>(slotPtr)), (uint8_t*)buffer + _stateSizeRaw, stepCount);
  }

  /// @brief Full self-contained serialized state size ([hot][history]); for standalone state buffers.
  __INLINE__ size_t getFullStateSize() const { return _fullStateSizeBytes; }

  /**
   * @brief Serializes the runner's state into the given slot and appends it to the calling thread's next-state buffer.
   * @param reward Priority reward assigned to the state (higher is explored first; NaNs map to -inf).
   * @param r Runner whose current state will be serialized.
   * @param statePtr Pre-allocated destination slot inside a NUMA state slab.
   * @param threadId Calling worker's dense OpenMP thread id.
   * @param checkpointLevel Current checkpoint level associated with the state.
   * @return True if serialization succeeded and the entry was queued; false if the state did not fit.
   *
   * @details Once the buffer has been turned into a min-heap in this step (see @ref evictWorseNextState),
   * the heap property is maintained on every append.
   */
  __INLINE__ bool pushState(const float reward, Runner& r, void* statePtr, const size_t threadId, const size_t checkpointLevel)
  {
    if (statePtr == nullptr) JAFFAR_THROW_RUNTIME("Provided a null state -- probably ran out of free states\n");

    try
    {
      saveStateToSlot(r, statePtr);
    }
    catch (const std::runtime_error& x)
    {
      return false;
    }

    auto&      nb    = _nextBuffers[threadId];
    const auto level = (uint16_t)std::min(checkpointLevel, (size_t)std::numeric_limits<uint16_t>::max());
    nb.entries.push_back({sanitizeReward(reward), (uint16_t)getStateNumaDomain(statePtr), level, statePtr});
    if (nb.isHeap) std::push_heap(nb.entries.begin(), nb.entries.end(), isBetterEntry);

    return true;
  }

  /**
   * @brief Frees the slot of the worst state in the calling thread's next-state buffer if strictly worse than @p reward.
   * @param reward Reward of the incoming state looking for a slot.
   * @param threadId Calling worker's dense OpenMP thread id.
   * @return The reclaimed slot pointer, or nullptr if the buffer is empty or its worst state is at least as good.
   */
  __INLINE__ void* evictWorseNextState(const float reward, const size_t threadId)
  {
    auto& nb = _nextBuffers[threadId];
    if (nb.entries.empty()) return nullptr;

    if (nb.isHeap == false)
    {
      std::make_heap(nb.entries.begin(), nb.entries.end(), isBetterEntry);
      nb.isHeap = true;
    }

    if ((sanitizeReward(reward) > nb.entries.front().reward) == false) return nullptr;
    std::pop_heap(nb.entries.begin(), nb.entries.end(), isBetterEntry);
    void* const slot = nb.entries.back().statePtr;
    nb.entries.pop_back();

    _ih->releaseColdSlot(getHistoryPtr(slot), threadId);
    _statCounters[threadId].nextStateReplaced++;
    return slot;
  }

  /**
   * @brief Deserializes a standalone full state into the runner.
   * @param r Target runner.
   * @param statePtr Source buffer containing `[hot][full bit-packed history]`.
   */
  __INLINE__ void loadStateIntoRunner(Runner& r, const void* statePtr)
  {
    jaffarCommon::deserializer::Contiguous d(statePtr, _fullStateSizeBytes);
    r.deserializeState(d);
  }

  /**
   * @brief Deserializes a state-database slab slot into the runner.
   * @param r Target runner.
   * @param statePtr Source hot-state slot inside a state-DB slab.
   * @param runRuleActions Whether to execute rule actions after restoring the hot state.
   */
  __INLINE__ void loadStateFromSlot(Runner& r, const void* statePtr, const bool runRuleActions = true)
  {
    jaffarCommon::deserializer::Contiguous d(statePtr, _stateSizeRaw);
    r.deserializeHotState(d, runRuleActions);
    jaffarCommon::deserializer::Contiguous h(getHistoryPtr(statePtr), _histSize);
    r.deserializeHistory(h);
  }

  /**
   * @brief Deserializes a state-database slab slot right before advancing a sibling input (skips redundant state hooks when safe).
   * @param r Target runner.
   * @param statePtr Source hot-state slot inside a state-DB slab.
   * @param runRuleActions Whether to execute rule actions after restoring the hot state.
   */
  __INLINE__ void loadStateFromSlotForAdvance(Runner& r, const void* statePtr, const bool runRuleActions = true)
  {
    jaffarCommon::deserializer::Contiguous d(statePtr, _stateSizeRaw);
    r.deserializeHotStateForAdvance(d, runRuleActions);
    jaffarCommon::deserializer::Contiguous h(getHistoryPtr(statePtr), _histSize);
    r.deserializeHistory(h);
  }

  /**
   * @brief Logs database occupancy, sizing, per-NUMA-domain figures, and reduced statistics counters.
   */
  __INLINE__ void printInfo() const
  {
    const size_t currentStateCount = getStateCount();
    const size_t currentStateBytes = currentStateCount * (_stateSize + _histSize);

    jaffarCommon::logger::log("[J+]  + Current State Count:                      %lu (%f Mstates) /  %lu (%f Mstates) Max / %5.2f%% Full\n", currentStateCount,
                              (double)currentStateCount * 1.0e-6, _maxStates, (double)_maxStates * 1.0e-6, 100.0 * (double)currentStateCount / std::max(1.0, (double)_maxStates));
    jaffarCommon::logger::log("[J+]  + Current State Size:                       %.3f Mb (%.6f Gb) / %.3f Mb (%.6f Gb) Max\n", (double)currentStateBytes / (1024.0 * 1024.0),
                              (double)currentStateBytes / (1024.0 * 1024.0 * 1024.0), (double)_maxSize / (1024.0 * 1024.0), (double)_maxSize / (1024.0 * 1024.0 * 1024.0));
    jaffarCommon::logger::log("[J+]  + State Size Raw:                           %lu bytes (hot %lu + cold/history %lu)\n", _stateSizeRaw + _histSize, _stateSizeRaw, _histSize);
    jaffarCommon::logger::log("[J+]  + State Size in DB:                         %lu bytes (hot %lu + %lu padding to %u, cold %lu)\n", _stateSize + _histSize, _stateSize,
                              _stateSizePadding, _JAFFAR_STATE_PADDING_BYTES, _histSize);
    const size_t historyMem = _ih->getApproxMemoryBytes();
    if (historyMem > 0)
    {
      const double MB        = 1024.0 * 1024.0;
      const double sharedMb  = historyMem / MB;
      const double coldMb    = currentStateCount * (double)_histSize / MB;
      const double bitpackMb = currentStateCount * (double)(_fullStateSizeBytes - _stateSizeRaw) / MB;
      jaffarCommon::logger::log("[J+]  + Input History (shared):                   %.1f Mb shared + %.1f Mb cold slots = %.1f Mb total (raw would be %.1f Mb)\n", sharedMb, coldMb,
                                sharedMb + coldMb, bitpackMb);
    }

    for (int i = 0; i < _numaCount; i++)
      if (i == 0 || i == _numaCount - 1)
        jaffarCommon::logger::log("[J+]  + NUMA Domain %3d                States: %lu (Max: %lu), Size: %.3f Mb (%.6f Gb)\n", i, _currentStatesPerNuma[i], _maxStatesPerNuma[i],
                                  (double)_maxSizePerNuma[i] / (1024.0 * 1024.0), (double)_maxSizePerNuma[i] / (1024.0 * 1024.0 * 1024.0));

    size_t localDatabaseState = 0, nonLocalDatabaseState = 0, databaseStateNotFound = 0;
    size_t localFreeState = 0, nonLocalFreeState = 0, stealingFreeState = 0, freeStateNotFound = 0;
    size_t distanceAccumulator = 0;
    size_t freeStateCacheHit = 0, freeStateCacheReturn = 0, nextStateReplaced = 0;
    for (const auto& sc : _statCounters)
    {
      localDatabaseState += sc.localDatabaseState;
      nonLocalDatabaseState += sc.nonLocalDatabaseState;
      databaseStateNotFound += sc.databaseStateNotFound;
      localFreeState += sc.localFreeState;
      nonLocalFreeState += sc.nonLocalFreeState;
      stealingFreeState += sc.stealingFreeState;
      freeStateNotFound += sc.freeStateNotFound;
      distanceAccumulator += sc.distanceAccumulator;
      freeStateCacheHit += sc.freeStateCacheHit;
      freeStateCacheReturn += sc.freeStateCacheReturn;
      nextStateReplaced += sc.nextStateReplaced;
    }

    size_t totalDatabaseStatesRequested = nonLocalDatabaseState + localDatabaseState + databaseStateNotFound;
    jaffarCommon::logger::log("[J+] + Database Popping State Rates:\n");
    jaffarCommon::logger::log("[J+]  + Numa Locality Success Rate:               %5.3f%%\n",
                              100.0 * (double)localDatabaseState / std::max(1.0, (double)totalDatabaseStatesRequested));
    jaffarCommon::logger::log("[J+]  + Numa Locality Fail Rate:                  %5.3f%%\n",
                              100.0 * (double)nonLocalDatabaseState / std::max(1.0, (double)totalDatabaseStatesRequested));
    jaffarCommon::logger::log("[J+]  + Numa No DB State Found Rate:              %5.3f%%\n",
                              100.0 * (double)databaseStateNotFound / std::max(1.0, (double)totalDatabaseStatesRequested));

    const size_t totalGets = freeStateCacheHit + nonLocalFreeState + localFreeState + stealingFreeState + freeStateNotFound;
    jaffarCommon::logger::log("[J+] + Free-Slot Cache:\n");
    jaffarCommon::logger::log("[J+]  + Get Cache Hit Rate:                       %5.3f%% (%lu hits)\n",
                              totalGets == 0 ? 0.0 : 100.0 * (double)freeStateCacheHit / (double)totalGets, freeStateCacheHit);
    jaffarCommon::logger::log("[J+]  + Return Cache Absorb Count:                %lu\n", freeStateCacheReturn);
    jaffarCommon::logger::log("[J+]  + Next States Replaced By Better Ones:      %lu\n", nextStateReplaced);

    size_t totalFreeStatesRequested = nonLocalFreeState + localFreeState + freeStateNotFound + stealingFreeState;
    jaffarCommon::logger::log("[J+] + Get Free State Rates (shared-queue only):\n");
    jaffarCommon::logger::log("[J+]  + Numa Locality Success Rate:               %5.3f%%\n", 100.0 * (double)localFreeState / std::max(1.0, (double)totalFreeStatesRequested));
    jaffarCommon::logger::log("[J+]  + Numa Locality Fail Rate:                  %5.3f%%\n", 100.0 * (double)nonLocalFreeState / std::max(1.0, (double)totalFreeStatesRequested));
    jaffarCommon::logger::log("[J+]  + State DB Stealing Rate:                   %5.3f%%\n", 100.0 * (double)stealingFreeState / std::max(1.0, (double)totalFreeStatesRequested));
    jaffarCommon::logger::log("[J+]  + Numa No Free State Found Rate:            %5.3f%%\n", 100.0 * (double)freeStateNotFound / std::max(1.0, (double)totalFreeStatesRequested));

    size_t NUMAAccessCount = nonLocalDatabaseState + localDatabaseState + nonLocalFreeState + localFreeState + stealingFreeState;
    jaffarCommon::logger::log("[J+]  + Average NUMA Distance:                    %lu / %lu = %5.3f\n", distanceAccumulator, NUMAAccessCount,
                              (double)distanceAccumulator / std::max(1.0, (double)NUMAAccessCount));
  }

  /**
   * @brief Obtains a free state slot for the calling thread to write a new state into.
   * @param threadId Calling worker's dense OpenMP thread id.
   * @return Pointer to an available state slot, or nullptr if both free queues and stealable current queues are empty.
   *
   * @details Serves LIFO from the calling thread's private free-slot cache first, then scans sharded
   * free-state queues in shard preference order, and finally steals up to @ref STEAL_BATCH_SIZE worst
   * states from the back of the first non-empty current-state shard.
   */
  __INLINE__ void* getFreeState(const size_t threadId)
  {
    auto& sc    = _statCounters[threadId];
    auto& cache = _freeStateCache[threadId];
    if (cache.count > 0)
    {
      sc.freeStateCacheHit++;
      return cache.slots[--cache.count];
    }

    const auto& pref     = _shardPreferenceMatrix[_myQueueShard[threadId]];
    const int   prefNuma = _preferredNumaDomain;

    void* stateSpace;
    for (const size_t s : pref)
    {
      if (_freeStateQueues[s] == nullptr) continue;
      if (_freeStateQueues[s]->try_pop(stateSpace))
      {
        const int numaIdx = _shardToNuma[s];
        sc.distanceAccumulator += _numaDistanceMatrix[prefNuma][numaIdx];
        if (numaIdx == prefNuma)
          sc.localFreeState++;
        else
          sc.nonLocalFreeState++;
        return stateSpace;
      }
    }

    for (const size_t s : pref)
    {
      if (_shardCurrentStateQueues[s] == nullptr) continue;
      void*        stolen[STEAL_BATCH_SIZE];
      const size_t stolenCount = _shardCurrentStateQueues[s]->pop_back_get_batch(stolen, STEAL_BATCH_SIZE);
      if (stolenCount > 0)
      {
        const int numaIdx = _shardToNuma[s];
        for (size_t j = 0; j < stolenCount; j++) _ih->releaseColdSlot(getHistoryPtr(stolen[j]), threadId);
        for (size_t j = 1; j < stolenCount; j++) cache.slots[cache.count++] = stolen[j];
        sc.distanceAccumulator += _numaDistanceMatrix[prefNuma][numaIdx] * stolenCount;
        sc.stealingFreeState += stolenCount;
        return stolen[0];
      }
    }

    sc.freeStateNotFound++;
    return nullptr;
  }

  /**
   * @brief Finds the NUMA domain whose slab contains the given state slot.
   * @param statePtr Pointer to a slot allocated by this database.
   * @return Zero-based NUMA domain index containing @p statePtr.
   */
  __INLINE__ int getStateNumaDomain(void* const statePtr) const
  {
    if (_singleSlabDomain >= 0) return _singleSlabDomain;

    for (int i = 0; i < _numaCount; i++)
      if (isStateInNumaDomain(statePtr, i)) return i;

    JAFFAR_THROW_RUNTIME("Did not find the corresponding numa domain for the provided state pointer. This must be a bug in Jaffar\n");
  }

  /**
   * @brief Returns the slot index of @p statePtr within NUMA domain @p numa's slab using magic-reciprocal multiplication.
   * @param statePtr Slot pointer known to reside in @p numa's slab.
   * @param numa NUMA domain index returned by @ref getStateNumaDomain.
   * @return Zero-based slot index inside `_internalBuffersStart[numa]`.
   */
  __INLINE__ size_t getSlotIndex(const void* const statePtr, const int numa) const
  {
    const size_t diff = (size_t)((const uint8_t*)statePtr - _internalBuffersStart[numa]);
    if (_stateSize <= 1) return diff;
    return (size_t)(((__uint128_t)diff * _stateSizeInvMult) >> _stateSizeInvShift);
  }

  /**
   * @brief Returns the cold history slot mirroring the given hot state slot.
   * @param statePtr Hot-state slot pointer, or unused if `_histSize == 0`.
   * @return Pointer to the corresponding cold history slot, or nullptr when cold history is disabled.
   */
  __INLINE__ void* getHistoryPtr(const void* const statePtr) const
  {
    if (_histSize == 0) return nullptr;
    const int    numa = getStateNumaDomain(const_cast<void*>(statePtr));
    const size_t idx  = getSlotIndex(statePtr, numa);
    return _histBuffersStart[numa] + idx * _histSize;
  }

  /**
   * @brief Returns the owning free-queue shard for a state slot.
   * @param statePtr Slot pointer inside a NUMA slab.
   * @return Shard index whose free queue owns @p statePtr.
   */
  __INLINE__ int getStateHomeShard(void* const statePtr) const
  {
    const int   numa    = getStateNumaDomain(statePtr);
    const auto& dShards = _domainShards[numa];
    if (dShards.size() == 1) return dShards[0];
    const size_t idx = getSlotIndex(statePtr, numa);
    const size_t k   = std::min(idx / _domainShardStep[numa], dShards.size() - 1);
    return dShards[k];
  }

  /**
   * @brief Tests whether a state slot lies within a given NUMA domain's slab.
   * @param statePtr Slot pointer to test.
   * @param numaDomainId NUMA domain index.
   * @return True if @p statePtr falls in `[ _internalBuffersStart[numaDomainId], _internalBuffersEnd[numaDomainId] )`.
   */
  __INLINE__ bool isStateInNumaDomain(void* const statePtr, const int numaDomainId) const
  {
    return statePtr >= _internalBuffersStart[numaDomainId] && statePtr < _internalBuffersEnd[numaDomainId];
  }

  /**
   * @brief Returns a state slot to the free pool for later reuse.
   * @param statePtr Slot pointer previously obtained from @ref getFreeState.
   * @param threadId Calling worker's dense OpenMP thread id.
   */
  __INLINE__ void returnFreeState(void* const statePtr, const size_t threadId)
  {
    _ih->releaseColdSlot(getHistoryPtr(statePtr), threadId);

    auto& cache = _freeStateCache[threadId];
    if (cache.count < FREE_STATE_CACHE_CAPACITY)
    {
      _statCounters[threadId].freeStateCacheReturn++;
      cache.slots[cache.count++] = statePtr;
      return;
    }

    const int  shard   = getStateHomeShard(statePtr);
    const bool success = _freeStateQueues[shard]->try_push(statePtr);
    if (success == false) JAFFAR_THROW_RUNTIME("Failed on pushing free state back. This must be a bug in Jaffar\n");
  }

  /**
   * @brief Converts an IEEE-754 float reward (already sanitized for NaN) to a 32-bit key whose ascending
   *        unsigned integer order matches descending reward order (higher reward -> smaller key).
   * @param f Sanitized reward float.
   * @return 32-bit unsigned radix-sort key.
   */
  static __INLINE__ uint32_t floatToDescKey(const float f)
  {
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    if (bits == 0x80000000u) bits = 0u; // normalize -0.0f == +0.0f
    const uint32_t mask = (int32_t(bits) < 0) ? 0xFFFFFFFFu : 0x80000000u;
    const uint32_t asc  = bits ^ mask;
    return ~asc;
  }

  /**
   * @brief Turns the states produced during the step into the next step's sharded current-state queues,
   *        best reward first, and empties the next-state buffers.
   * @param checkpointLevel Current checkpoint cutoff; states at or above this level are counted.
   * @return Number of produced states whose level is at least @p checkpointLevel.
   */
  __INLINE__ size_t advanceStep(const size_t checkpointLevel)
  {
    const size_t numaCount = (size_t)_numaCount;
    const size_t tCount    = (size_t)_threadCount;

    size_t totalN = 0;
    for (size_t t = 0; t < tCount; t++) totalN += _nextBuffers[t].entries.size();

    // Fast quiescent path when no states were produced
    if (totalN == 0)
    {
      for (int d = 0; d < _numaCount; d++) _currentStatesPerNuma[d] = 0;
      for (auto* q : _shardCurrentStateQueues)
        if (q != nullptr) q->clear();
      for (size_t t = 0; t < tCount; t++)
      {
        _nextBuffers[t].entries.clear();
        _nextBuffers[t].isHeap = false;
      }
      _bestState  = nullptr;
      _worstState = nullptr;
      return 0;
    }

    std::fill(_domainCount.begin(), _domainCount.end(), 0);
    std::fill(_domainOrDiff.begin(), _domainOrDiff.end(), 0);
    size_t statesAtCheckpointLevel = 0;

    // Small-batch serial path: avoids OpenMP fork/barrier overhead on early steps (< 16384 states)
    constexpr size_t PARALLEL_THRESHOLD = 16384;
    if (totalN < PARALLEL_THRESHOLD)
    {
      if (_singleSlabDomain >= 0)
      {
        const size_t d   = (size_t)_singleSlabDomain;
        nextEntry_t* dst = _numaSortBuffers[d];
        size_t       pos = 0;
        for (size_t t = 0; t < tCount; t++)
        {
          auto& nb = _nextBuffers[t];
          for (const auto& e : nb.entries)
          {
            dst[pos++] = e;
            if (e.level >= checkpointLevel) statesAtCheckpointLevel++;
          }
          nb.entries.clear();
          nb.isHeap = false;
        }
        _domainCount[d] = pos;
      }
      else
      {
        std::fill(_threadDomainOffset.begin(), _threadDomainOffset.end(), 0);
        for (size_t t = 0; t < tCount; t++)
          for (const auto& e : _nextBuffers[t].entries)
          {
            _threadDomainOffset[t * numaCount + e.numaIdx]++;
            if (e.level >= checkpointLevel) statesAtCheckpointLevel++;
          }
        for (size_t d = 0; d < numaCount; d++)
          for (size_t t = 0; t < tCount; t++)
          {
            const size_t c                        = _threadDomainOffset[t * numaCount + d];
            _threadDomainOffset[t * numaCount + d] = _domainCount[d];
            _domainCount[d] += c;
          }
        for (size_t d = 0; d < numaCount; d++)
        {
          if (_domainCount[d] > 0 && _numaSortBuffers[d] == nullptr)
            JAFFAR_THROW_RUNTIME("Next states found for NUMA domain %lu, which has no state queues. This must be a bug in Jaffar\n", d);
          if (_domainCount[d] > _maxStatesPerNuma[d])
            JAFFAR_THROW_RUNTIME("NUMA domain %lu received %lu next states for %lu slots. This must be a bug in Jaffar\n", d, _domainCount[d], _maxStatesPerNuma[d]);
        }
        for (size_t t = 0; t < tCount; t++)
        {
          auto&         nb      = _nextBuffers[t];
          size_t* const offsets = &_threadDomainOffset[t * numaCount];
          for (const auto& e : nb.entries) _numaSortBuffers[e.numaIdx][offsets[e.numaIdx]++] = e;
          nb.entries.clear();
          nb.isHeap = false;
        }
      }

      _bestState             = nullptr;
      _worstState            = nullptr;
      float bestStateReward  = 0.0f;
      float worstStateReward = 0.0f;

      for (size_t d = 0; d < numaCount; d++)
      {
        const size_t n           = _domainCount[d];
        _currentStatesPerNuma[d] = n;
        const auto& dShards      = _domainShards[d];
        if (dShards.empty()) continue;

        if (n == 0)
        {
          for (const int s : dShards) _shardCurrentStateQueues[s]->clear();
          continue;
        }

        nextEntry_t* const entries = _numaSortBuffers[d];
        if (n > 1) std::sort(entries, entries + n, isBetterEntry);

        const size_t K = dShards.size();
        if (K == 1)
        {
          auto* const q = _shardCurrentStateQueues[dShards[0]];
          q->resetForParallelFill(n);
          void** const qBuf = q->rawData();
          for (size_t i = 0; i < n; i++) qBuf[i] = entries[i].statePtr;
        }
        else
        {
          for (size_t k = 0; k < K; k++)
          {
            const size_t cnt = (n > k) ? (n - 1 - k) / K + 1 : 0;
            _shardCurrentStateQueues[dShards[k]]->resetForParallelFill(cnt);
          }
          for (size_t i = 0; i < n; i++) _shardCurrentStateQueues[dShards[i % K]]->rawData()[i / K] = entries[i].statePtr;
        }

        if (_bestState == nullptr || entries[0].reward > bestStateReward)
        {
          bestStateReward = entries[0].reward;
          _bestState      = entries[0].statePtr;
        }
        if (_worstState == nullptr || entries[n - 1].reward < worstStateReward)
        {
          worstStateReward = entries[n - 1].reward;
          _worstState      = entries[n - 1].statePtr;
        }
      }

      return statesAtCheckpointLevel;
    }

    // Parallel path for large frontiers (>= PARALLEL_THRESHOLD)
    if (_singleSlabDomain >= 0)
    {
      const size_t d      = (size_t)_singleSlabDomain;
      size_t       offset = 0;
      for (size_t t = 0; t < tCount; t++)
      {
        _threadDomainOffset[t * numaCount + d] = offset;
        offset += _nextBuffers[t].entries.size();
      }
      _domainCount[d] = offset;
      if (offset > _maxStatesPerNuma[d])
        JAFFAR_THROW_RUNTIME("NUMA domain %lu received %lu next states for %lu slots. This must be a bug in Jaffar\n", d, offset, _maxStatesPerNuma[d]);

      // Sample reference key for byte-skipping optimization in radix sort
      uint32_t refKey = 0;
      for (size_t t = 0; t < tCount; t++)
        if (!_nextBuffers[t].entries.empty())
        {
          refKey = floatToDescKey(_nextBuffers[t].entries[0].reward);
          break;
        }

      std::fill(_threadAtLevel.begin(), _threadAtLevel.end(), 0);
      std::vector<uint32_t> threadOrDiff(tCount, 0);
      JAFFAR_PARALLEL
      {
        const size_t tid = jaffarCommon::parallel::getThreadId();
        if (tid < tCount)
        {
          auto&              nb      = _nextBuffers[tid];
          nextEntry_t* const dst     = _numaSortBuffers[d] + _threadDomainOffset[tid * numaCount + d];
          const size_t       cnt     = nb.entries.size();
          const nextEntry_t* src     = nb.entries.data();
          size_t             atLevel = 0;
          uint32_t           orDiff  = 0;
          if (checkpointLevel == 0)
          {
            atLevel = cnt;
            for (size_t i = 0; i < cnt; i++)
            {
              dst[i] = src[i];
              orDiff |= floatToDescKey(src[i].reward) ^ refKey;
            }
          }
          else
          {
            for (size_t i = 0; i < cnt; i++)
            {
              dst[i] = src[i];
              if (src[i].level >= checkpointLevel) atLevel++;
              orDiff |= floatToDescKey(src[i].reward) ^ refKey;
            }
          }
          _threadAtLevel[tid] = atLevel;
          threadOrDiff[tid]   = orDiff;
          nb.entries.clear();
          nb.isHeap = false;
        }
      }
      for (size_t t = 0; t < tCount; t++)
      {
        statesAtCheckpointLevel += _threadAtLevel[t];
        _domainOrDiff[d] |= threadOrDiff[t];
      }
    }
    else
    {
      std::fill(_threadDomainOffset.begin(), _threadDomainOffset.end(), 0);
      std::fill(_threadAtLevel.begin(), _threadAtLevel.end(), 0);
      JAFFAR_PARALLEL
      {
        const size_t tid = jaffarCommon::parallel::getThreadId();
        if (tid < tCount)
        {
          size_t* const counts  = &_threadDomainOffset[tid * numaCount];
          size_t        atLevel = 0;
          for (const auto& e : _nextBuffers[tid].entries)
          {
            counts[e.numaIdx]++;
            if (e.level >= checkpointLevel) atLevel++;
          }
          _threadAtLevel[tid] = atLevel;
        }
      }
      for (const auto c : _threadAtLevel) statesAtCheckpointLevel += c;

      for (size_t d = 0; d < numaCount; d++)
        for (size_t t = 0; t < tCount; t++)
        {
          const size_t c                        = _threadDomainOffset[t * numaCount + d];
          _threadDomainOffset[t * numaCount + d] = _domainCount[d];
          _domainCount[d] += c;
        }
      for (size_t d = 0; d < numaCount; d++)
      {
        if (_domainCount[d] > 0 && _numaSortBuffers[d] == nullptr)
          JAFFAR_THROW_RUNTIME("Next states found for NUMA domain %lu, which has no state queues. This must be a bug in Jaffar\n", d);
        if (_domainCount[d] > _maxStatesPerNuma[d])
          JAFFAR_THROW_RUNTIME("NUMA domain %lu received %lu next states for %lu slots. This must be a bug in Jaffar\n", d, _domainCount[d], _maxStatesPerNuma[d]);
      }

      std::vector<uint32_t> refKeys(numaCount, 0);
      std::vector<bool>     hasRef(numaCount, false);
      for (size_t t = 0; t < tCount; t++)
        for (const auto& e : _nextBuffers[t].entries)
          if (!hasRef[e.numaIdx])
          {
            refKeys[e.numaIdx] = floatToDescKey(e.reward);
            hasRef[e.numaIdx]  = true;
          }

      std::vector<uint32_t> threadOrDiff(tCount * numaCount, 0);
      JAFFAR_PARALLEL
      {
        const size_t tid = jaffarCommon::parallel::getThreadId();
        if (tid < tCount)
        {
          auto&           nb      = _nextBuffers[tid];
          size_t* const   offsets = &_threadDomainOffset[tid * numaCount];
          uint32_t* const orDiffs = &threadOrDiff[tid * numaCount];
          for (const auto& e : nb.entries)
          {
            const size_t d                      = e.numaIdx;
            _numaSortBuffers[d][offsets[d]++]   = e;
            orDiffs[d] |= floatToDescKey(e.reward) ^ refKeys[d];
          }
          nb.entries.clear();
          nb.isHeap = false;
        }
      }
      for (size_t d = 0; d < numaCount; d++)
        for (size_t t = 0; t < tCount; t++) _domainOrDiff[d] |= threadOrDiff[t * numaCount + d];
    }

    _bestState             = nullptr;
    _worstState            = nullptr;
    float bestStateReward  = 0.0f;
    float worstStateReward = 0.0f;

    // Radix sort + parallel strided shard fill per NUMA domain inside one OpenMP parallel region per domain
    for (size_t d = 0; d < numaCount; d++)
    {
      const size_t n           = _domainCount[d];
      _currentStatesPerNuma[d] = n;
      const auto& dShards      = _domainShards[d];
      if (dShards.empty()) continue;

      if (n == 0)
      {
        for (const int s : dShards) _shardCurrentStateQueues[s]->clear();
        continue;
      }

      const uint32_t orDiff = _domainOrDiff[d];
      nextEntry_t*   src    = _numaSortBuffers[d];
      nextEntry_t*   dst    = _numaSortScratch[d];

      int passes = 0;
      int passShifts[4];
      for (int sh = 0; sh < 32; sh += 8)
        if ((orDiff >> sh) & 0xFFu) passShifts[passes++] = sh;

      const size_t K = dShards.size();
      for (size_t k = 0; k < K; k++)
      {
        const size_t cnt = (n > k) ? (n - 1 - k) / K + 1 : 0;
        _shardCurrentStateQueues[dShards[k]]->resetForParallelFill(cnt);
      }

      const int P = std::max(1, std::min<int>(_threadCount, (int)(n / 4096)));

      if (passes == 0 && P == 1)
      {
        if (K == 1)
        {
          void** const qBuf = _shardCurrentStateQueues[dShards[0]]->rawData();
          for (size_t i = 0; i < n; i++) qBuf[i] = src[i].statePtr;
        }
        else
        {
          for (size_t i = 0; i < n; i++) _shardCurrentStateQueues[dShards[i % K]]->rawData()[i / K] = src[i].statePtr;
        }
      }
      else
      {
        nextEntry_t* sortedPtr = src;
        uint32_t     bucketTotals[256];

        // Materialize shard raw pointers so the inner parallel fill touches no std::vector metadata
        std::vector<void**> shardBufs(K);
        for (size_t k = 0; k < K; k++) shardBufs[k] = _shardCurrentStateQueues[dShards[k]]->rawData();

JAFFAR_PARALLEL
        {
          const int    tid         = (int)jaffarCommon::parallel::getThreadId();
          const bool   activeSort  = tid < P;
          const size_t chunk       = (n + (size_t)P - 1) / (size_t)P;
          const size_t lo          = activeSort ? std::min((size_t)tid * chunk, n) : 0;
          const size_t hi          = activeSort ? std::min(lo + chunk, n) : 0;
          uint32_t*    myH         = activeSort ? &_radixHist[(size_t)tid * RADIX_STRIDE] : nullptr;
          const int    histWorkers = std::min(16, (int)tCount);
          nextEntry_t* curS        = src;
          nextEntry_t* curD        = dst;

          for (int p = 0; p < passes; p++)
          {
            const int shift = passShifts[p];
            if (activeSort)
            {
              std::memset(myH, 0, 256 * sizeof(uint32_t));
              for (size_t i = lo; i < hi; i++)
              {
                const uint32_t b = (floatToDescKey(curS[i].reward) >> shift) & 0xFFu;
                myH[b]++;
              }
            }
#pragma omp barrier

            // Cache-line-aligned 16-bucket strips (16 * 4B = 64B per thread) eliminate false sharing in bucketTotals
            if (tid < histWorkers)
            {
              const int bLo = (tid * 256) / histWorkers;
              const int bHi = ((tid + 1) * 256) / histWorkers;
              for (int b = bLo; b < bHi; b++)
              {
                uint32_t sum = 0;
                for (int t = 0; t < P; t++)
                {
                  const uint32_t c                                 = _radixHist[(size_t)t * RADIX_STRIDE + (size_t)b];
                  _radixHist[(size_t)t * RADIX_STRIDE + (size_t)b] = sum;
                  sum += c;
                }
                bucketTotals[b] = sum;
              }
            }
#pragma omp barrier

            if (tid == 0)
            {
              uint32_t acc = 0;
              for (int b = 0; b < 256; b++)
              {
                const uint32_t c = bucketTotals[b];
                bucketTotals[b]  = acc;
                acc += c;
              }
            }
#pragma omp barrier

            if (activeSort)
            {
              uint32_t localOff[256];
              for (int b = 0; b < 256; b++) localOff[b] = bucketTotals[b] + myH[b];

              for (size_t i = lo; i < hi; i++)
              {
                const nextEntry_t e = curS[i];
                const uint32_t    b = (floatToDescKey(e.reward) >> shift) & 0xFFu;
                curD[localOff[b]++] = e;
              }
            }
#pragma omp barrier
            std::swap(curS, curD);
          }

          if (tid == 0) sortedPtr = curS;

          // Parallel strided fill into domain d's LLC shards using curS, aligned to 8-slot (64B) row strips
          if (K == 1)
          {
            const int pFill = std::max(1, std::min<int>((int)tCount, (int)(n / 4096)));
            if (tid < pFill)
            {
              const size_t rawChunk = ((n + (size_t)pFill - 1) / (size_t)pFill + 7) & ~size_t(7);
              const size_t fLo      = std::min((size_t)tid * rawChunk, n);
              const size_t fHi      = std::min(fLo + rawChunk, n);
              void** const qBuf     = shardBufs[0];
              for (size_t i = fLo; i < fHi; i++) qBuf[i] = curS[i].statePtr;
            }
          }
          else
          {
            const size_t totalRows = (n + K - 1) / K;
            const int    pFill     = std::max(1, std::min<int>((int)tCount, (int)(totalRows / 256)));
            if (tid < pFill)
            {
              const size_t rowChunk = ((totalRows + (size_t)pFill - 1) / (size_t)pFill + 7) & ~size_t(7);
              const size_t rLo      = std::min((size_t)tid * rowChunk, totalRows);
              const size_t rHi      = std::min(rLo + rowChunk, totalRows);
              if (rLo < rHi)
              {
                const size_t fullEnd = (rHi * K <= n) ? rHi : (rHi - 1);
                for (size_t r = rLo; r < fullEnd; r++)
                {
                  const size_t base = r * K;
                  for (size_t k = 0; k < K; k++) shardBufs[k][r] = curS[base + k].statePtr;
                }
                if (fullEnd < rHi)
                {
                  const size_t base = fullEnd * K;
                  for (size_t k = 0; base + k < n; k++) shardBufs[k][fullEnd] = curS[base + k].statePtr;
                }
              }
            }
          }
        }
        src = sortedPtr;
      }

      const nextEntry_t* entries = src;
      if (_bestState == nullptr || entries[0].reward > bestStateReward)
      {
        bestStateReward = entries[0].reward;
        _bestState      = entries[0].statePtr;
      }
      if (_worstState == nullptr || entries[n - 1].reward < worstStateReward)
      {
        worstStateReward = entries[n - 1].reward;
        _worstState      = entries[n - 1].statePtr;
      }
    }

    return statesAtCheckpointLevel;
  }

  /**
   * @brief Pops a single base state from the current-state database, preferring shard-local and NUMA-local queues.
   * @return Pointer to the next state to expand, or nullptr if every sharded current-state queue is empty.
   */
  __INLINE__ void* popState()
  {
    const size_t threadId = jaffarCommon::parallel::getThreadId();
    auto&        sc       = _statCounters[threadId];
    const auto&  pref     = _shardPreferenceMatrix[_myQueueShard[threadId]];
    const int    prefNuma = _preferredNumaDomain;

    void* statePtr;
    for (const size_t s : pref)
    {
      if (_shardCurrentStateQueues[s] == nullptr) continue;
      if (_shardCurrentStateQueues[s]->pop_front_get(statePtr))
      {
        const int numaIdx = _shardToNuma[s];
        sc.distanceAccumulator += _numaDistanceMatrix[prefNuma][numaIdx];
        if (numaIdx == prefNuma)
          sc.localDatabaseState++;
        else
          sc.nonLocalDatabaseState++;
        return statePtr;
      }
    }

    sc.databaseStateNotFound++;
    return nullptr;
  }

  /**
   * @brief Pops a batch of base states from the current-state database, preferring shard-local and NUMA-local queues.
   * @param elements Output array receiving up to @p maxCount popped state pointers.
   * @param maxCount Maximum number of state pointers to claim in one batch.
   * @param threadId Calling worker's dense OpenMP thread id.
   * @return Number of state pointers retrieved (0 when all current queues are drained).
   */
  __INLINE__ size_t popStates(void** elements, const size_t maxCount, const size_t threadId)
  {
    auto&       sc       = _statCounters[threadId];
    const auto& pref     = _shardPreferenceMatrix[_myQueueShard[threadId]];
    const int   prefNuma = _preferredNumaDomain;

    for (const size_t s : pref)
    {
      if (_shardCurrentStateQueues[s] == nullptr) continue;
      const size_t count = _shardCurrentStateQueues[s]->pop_front_get_batch(elements, maxCount);
      if (count > 0)
      {
        const int numaIdx = _shardToNuma[s];
        sc.distanceAccumulator += _numaDistanceMatrix[prefNuma][numaIdx] * count;
        if (numaIdx == prefNuma)
          sc.localDatabaseState += count;
        else
          sc.nonLocalDatabaseState += count;
        return count;
      }
    }

    sc.databaseStateNotFound++;
    return 0;
  }

  /**
   * @brief Returns the total number of states currently held in the current-state database.
   * @return Sum of remaining elements across all allocated shard current-state queues.
   */
  __INLINE__ size_t getStateCount() const
  {
    size_t stateCount = 0;
    for (const auto* q : _shardCurrentStateQueues)
      if (q != nullptr) stateCount += q->wasSize();
    return stateCount;
  }

  /** @brief Returns a pointer to the highest-reward state recorded by the last @ref advanceStep (null if it produced none). */
  __INLINE__ void* getBestState() const { return _bestState; }

  /** @brief Returns a pointer to the lowest-reward state recorded by the last @ref advanceStep (null if it produced none). */
  __INLINE__ void* getWorstState() const { return _worstState; }

  /** @brief Returns the per-state size (including padding) as stored in the database. */
  __INLINE__ size_t getStateSizeInDatabase() const { return _stateSize; }

  /** @brief Returns the memory one state takes in the database: its padded hot slot plus its cold history slot. */
  __INLINE__ size_t getSlotSize() const { return _stateSize + _histSize; }

  /** @brief Returns the number of states the database can hold. */
  __INLINE__ size_t getMaxStates() const { return _maxStates; }

private:
  void* _bestState  = nullptr; ///< Pointer to the best (highest-reward) state from the last advanceStep().
  void* _worstState = nullptr; ///< Pointer to the worst (lowest-reward) state from the last advanceStep().

  Runner* const _runner; ///< The runner used to serialize states into and deserialize states out of the database.

  /// @brief Size occupied by each stored hot state, including alignment padding.
  size_t _stateSize;

  /// @brief Raw (unpadded) serialized size of a single hot state.
  size_t _stateSizeRaw;

  /// @brief Number of padding bytes added to the raw size to reach @ref _stateSize.
  size_t _stateSizePadding;

  /// @brief 64-bit magic reciprocal multiplier for fast division by @ref _stateSize in @ref getSlotIndex.
  uint64_t _stateSizeInvMult = 0;

  /// @brief Right-shift amount paired with @ref _stateSizeInvMult for exact slot-index recovery.
  uint8_t _stateSizeInvShift = 0;

  /// @brief User-provided maximum megabytes to use for the entire state database.
  size_t _maxSizeMb;

  /// @brief Total maximum size (bytes) the state database may grow to across all NUMA domains.
  size_t _maxSize;

  /// @brief Total maximum number of states the database can hold across all NUMA domains.
  size_t _maxStates;

  /**
   * @brief Per-thread statistics counters for state-DB popping and free-state acquisition.
   *
   * @details Cache-line aligned to avoid false sharing between adjacent threads' counters; reduced
   * into totals only when @ref printInfo runs (off the hot path).
   */
  struct alignas(64) statCounters_t
  {
    size_t localDatabaseState    = 0; ///< Base states popped from the thread's own (preferred) NUMA domain.
    size_t nonLocalDatabaseState = 0; ///< Base states popped from a non-preferred NUMA domain.
    size_t databaseStateNotFound = 0; ///< Pop attempts that found every current-state queue drained.
    size_t localFreeState        = 0; ///< Free slots obtained from the preferred NUMA domain's free queue.
    size_t nonLocalFreeState     = 0; ///< Free slots obtained from a non-preferred domain's free queue.
    size_t stealingFreeState     = 0; ///< Free slots stolen from the back of a current-state queue.
    size_t freeStateNotFound     = 0; ///< getFreeState attempts that found no slot anywhere.
    size_t distanceAccumulator   = 0; ///< Sum of NUMA distances over all accesses, for the average-distance metric.
    size_t freeStateCacheHit     = 0; ///< getFreeState requests served from the thread-local free-slot cache.
    size_t freeStateCacheReturn  = 0; ///< returnFreeState calls absorbed by the thread-local free-slot cache.
    size_t nextStateReplaced     = 0; ///< Next states evicted by evictWorseNextState for a better new state.
  };
  std::vector<statCounters_t> _statCounters; ///< Per-thread (OpenMP-thread-indexed) statistics counters.

  /// @brief Capacity of each worker's thread-local free-slot cache ("magazine").
  static constexpr size_t FREE_STATE_CACHE_CAPACITY = 32;

  /// @brief Number of unexpanded current states claimed at once from the back of a shard queue when free queues are empty.
  static constexpr size_t STEAL_BATCH_SIZE = 16;
  static_assert(STEAL_BATCH_SIZE <= FREE_STATE_CACHE_CAPACITY, "Stolen slots must fit the (empty) free-slot cache");

  /// @brief Per-thread (OpenMP-thread-indexed) cache of free state slots fronting the shared free-state queues.
  struct alignas(64) freeStateCache_t
  {
    size_t count = 0;                        ///< Number of slots currently held in @ref slots.
    void*  slots[FREE_STATE_CACHE_CAPACITY]; ///< Cached free-slot pointers (LIFO stack).
  };
  std::vector<freeStateCache_t> _freeStateCache; ///< Per-thread free-slot caches, indexed by OpenMP thread id.

  /// @brief Maximum size (bytes) of the state database in each NUMA domain.
  std::vector<size_t> _maxSizePerNuma;

  /// @brief Calculated maximum number of states the state database can hold in each NUMA domain.
  std::vector<size_t> _maxStatesPerNuma;

  /// @brief Number of current states held in each NUMA domain (updated each advanceStep()).
  std::vector<size_t> _currentStatesPerNuma;

  /// @brief Mutex retained for cross-domain synchronization when needed.
  std::mutex _workMutex;

  /// @brief Total number of queue shards (one per LLC domain when available, else one per active NUMA domain).
  int _shardCount = 0;

  /// @brief Queue shard assigned to each OpenMP worker thread.
  std::vector<int> _myQueueShard;

  /// @brief Owning NUMA domain index for each queue shard.
  std::vector<int> _shardToNuma;

  /// @brief First OpenMP thread id owning each shard (allocates the shard's queues on its local node/LLC).
  std::vector<ssize_t> _shardDelegateThreadId;

  /// @brief Ordered list of queue shard indices belonging to each NUMA domain.
  std::vector<std::vector<int>> _domainShards;

  /// @brief Contiguous slot-index stride owned by each shard within its NUMA domain's slab.
  std::vector<size_t> _domainShardStep;

  /// @brief Inclusive start slot index in its NUMA domain owned by each shard.
  std::vector<size_t> _shardStartSlot;

  /// @brief Exclusive end slot index in its NUMA domain owned by each shard.
  std::vector<size_t> _shardEndSlot;

  /// @brief Ordered list of shards each shard probes when popping current states or acquiring free slots.
  std::vector<std::vector<size_t>> _shardPreferenceMatrix;

  /// @brief Per-shard current-state DrainBuffers drained concurrently by workers during each step.
  std::vector<jaffarCommon::concurrent::DrainBuffer<void*>*> _shardCurrentStateQueues;

  /// @brief One state produced during the current step: its ordering reward, owning NUMA domain, checkpoint level and slot (16 bytes).
  struct nextEntry_t
  {
    float    reward;   ///< Ordering reward (NaN stored as -infinity, see @ref sanitizeReward).
    uint16_t numaIdx;  ///< NUMA domain owning the slot.
    uint16_t level;    ///< The state's checkpoint level (saturated at 65535), counted by @ref advanceStep.
    void*    statePtr; ///< The state slot.
  };
  static_assert(sizeof(nextEntry_t) == 16, "nextEntry_t is expected to take 16 bytes");

  /// @brief A worker's private collection of the states it produced in the current step.
  struct alignas(64) nextBuffer_t
  {
    std::vector<nextEntry_t> entries;        ///< Entries in push order, or a min-heap (worst first) when @ref isHeap.
    bool                     isHeap = false; ///< Whether @ref entries was heapified by @ref evictWorseNextState this step.
  };

  /// @brief Per-thread (OpenMP-thread-indexed) next-state buffers, gathered and sorted by @ref advanceStep.
  std::vector<nextBuffer_t> _nextBuffers;

  /// @brief Per-NUMA-domain primary buffers (one entry per slot) where @ref advanceStep gathers and radix-sorts next states.
  std::vector<nextEntry_t*> _numaSortBuffers;

  /// @brief Per-NUMA-domain scratch buffers paired with @ref _numaSortBuffers for ping-pong radix-sort passes.
  std::vector<nextEntry_t*> _numaSortScratch;

  /// @brief Per-thread bin stride (256 radix buckets + 64B cache-line pad) inside @ref _radixHist.
  static constexpr size_t RADIX_STRIDE = 256 + 16;

  /// @brief Flattened `[threadId][numaDomain]` scatter offsets reused across @ref advanceStep calls.
  std::vector<size_t> _threadDomainOffset;

  /// @brief Per-thread counts of produced states at or above the active checkpoint level.
  std::vector<size_t> _threadAtLevel;

  /// @brief Per-NUMA-domain produced-state totals for the current step.
  std::vector<size_t> _domainCount;

  /// @brief Bitwise XOR mask across all produced keys in each NUMA domain, used to skip constant radix bytes.
  std::vector<uint32_t> _domainOrDiff;

  /// @brief Flattened per-thread 256-bucket radix-sort histogram table of stride @ref RADIX_STRIDE.
  std::vector<uint32_t> _radixHist;

  /// @brief Strict weak order "a is better than b" (higher reward first); also the heap comparator making front() the worst entry.
  static __INLINE__ bool isBetterEntry(const nextEntry_t& a, const nextEntry_t& b) { return a.reward > b.reward; }

  /// @brief Maps NaN to -infinity so rewards always form a strict weak order.
  static __INLINE__ float sanitizeReward(const float reward) { return std::isnan(reward) ? -std::numeric_limits<float>::infinity() : reward; }

  /// @brief Per-shard queues holding pointers to all currently free state slots.
  std::vector<std::unique_ptr<jaffarCommon::concurrent::atomicQueue_t<void*>>> _freeStateQueues;

  /// @brief Start pointer of each NUMA domain's contiguous hot-state slab.
  std::vector<uint8_t*> _internalBuffersStart;

  /// @brief End pointer of each NUMA domain's contiguous hot-state slab.
  std::vector<uint8_t*> _internalBuffersEnd;

  /// @brief The only NUMA domain holding slots, or -1 if several do.
  int _singleSlabDomain = -1;

  /// @brief Number of bytes allocated for the hot-state slab in each NUMA domain.
  std::vector<size_t> _allocableBytesPerNuma;

  /// @brief Unpadded size of one state's cold input-history slot in @ref _histBuffersStart.
  size_t _histSize = 0;

  /// @brief Start pointer of each NUMA domain's parallel cold-history slab.
  std::vector<uint8_t*> _histBuffersStart;

  /// @brief The reference runner's input-history strategy, used for per-slot cold initialization and capture.
  InputHistory* _ih = nullptr;

  /// @brief Full self-contained serialized state size (`[hot][full bit-packed history]`) for standalone snapshot buffers.
  size_t _fullStateSizeBytes = 0;
};

} // namespace jaffarPlus
