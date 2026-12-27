#include "inputHistory/inputHistory.hpp"
#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <jaffarCommon/concurrent.hpp>
#include <jaffarCommon/deserializers/base.hpp>
#include <jaffarCommon/serializers/base.hpp>
#include <limits>
#include <vector>

namespace jaffarPlus
{

// Minimal Runner stub covering only the interface invoked by StateDb (keeps unit-stateDb emulator-independent).
class Runner
{
public:
  InputHistory* getInputHistory() const { return nullptr; }
  size_t        getHotStateSize() const { return 0; }
  size_t        getHistorySize() const { return 0; }
  size_t        getStateSize() const { return 0; }
  void          serializeState(jaffarCommon::serializer::Base&) const {}
  void          serializeHotState(jaffarCommon::serializer::Base&) const {}
  void          serializeHistory(jaffarCommon::serializer::Base&) const {}
  void          deserializeState(jaffarCommon::deserializer::Base&) {}
  void          deserializeHotState(jaffarCommon::deserializer::Base&, const bool = true) {}
  void          deserializeHotStateForAdvance(jaffarCommon::deserializer::Base&, const bool = true) {}
  void          deserializeHistory(jaffarCommon::deserializer::Base&) {}
};

} // namespace jaffarPlus

#include "stateDb.hpp"

using namespace jaffarPlus;

TEST(StateDbMath, FloatToDescKeyStrictOrder)
{
  const std::vector<float> vals = {
      std::numeric_limits<float>::infinity(),
      1e30f,
      100.5f,
      1.0f,
      1e-30f,
      0.0f,
      -0.0f,
      -1e-30f,
      -1.0f,
      -100.5f,
      -1e30f,
      -std::numeric_limits<float>::infinity(),
  };

  for (size_t i = 0; i < vals.size(); i++)
    for (size_t j = 0; j < vals.size(); j++)
    {
      const uint32_t ka = StateDb::floatToDescKey(vals[i]);
      const uint32_t kb = StateDb::floatToDescKey(vals[j]);
      if (vals[i] > vals[j])
        EXPECT_LT(ka, kb) << "i=" << i << " j=" << j;
      else if (vals[i] < vals[j])
        EXPECT_GT(ka, kb) << "i=" << i << " j=" << j;
      else
        EXPECT_EQ(ka, kb) << "i=" << i << " j=" << j;
    }
}

TEST(StateDbMath, MagicReciprocalSlotIndex)
{
  const std::vector<size_t> stateSizes = {16, 32, 48, 64, 80, 96, 112, 160, 256, 2560, 5008};
  for (const size_t s : stateSizes)
  {
    const uint32_t k     = 63u - (uint32_t)__builtin_clzll((uint64_t)s);
    const uint8_t  shift = (uint8_t)(63u + k);
    const uint64_t mult  = (uint64_t)((((__uint128_t)1 << shift) + (uint64_t)s - 1) / (uint64_t)s);

    for (const size_t idx : {size_t(0), size_t(1), size_t(2), size_t(7), size_t(13), size_t(1023), size_t(100000), size_t(18724570), (size_t(1) << 29)})
    {
      const size_t diff = idx * s;
      const size_t got  = (size_t)(((__uint128_t)diff * mult) >> shift);
      ASSERT_EQ(got, idx) << "s=" << s << " idx=" << idx;
    }
  }
}

TEST(StateDbConcurrent, DrainBufferParallelFillAndBothEndsDrain)
{
  constexpr size_t N = 50000;
  jaffarCommon::concurrent::DrainBuffer<void*> db;
  db.reserve(N);
  db.resetForParallelFill(N);
  void** raw = db.rawData();
  for (size_t i = 0; i < N; i++) raw[i] = reinterpret_cast<void*>(uintptr_t(i + 1));

  EXPECT_EQ(db.wasSize(), N);
  void*        frontBatch[16];
  void*        backBatch[16];
  const size_t f = db.pop_front_get_batch(frontBatch, 16);
  const size_t b = db.pop_back_get_batch(backBatch, 16);
  EXPECT_EQ(f, 16u);
  EXPECT_EQ(b, 16u);
  EXPECT_EQ(frontBatch[0], reinterpret_cast<void*>(uintptr_t(1)));
  EXPECT_EQ(frontBatch[15], reinterpret_cast<void*>(uintptr_t(16)));
  EXPECT_EQ(backBatch[0], reinterpret_cast<void*>(uintptr_t(N)));
  EXPECT_EQ(backBatch[15], reinterpret_cast<void*>(uintptr_t(N - 15)));
  EXPECT_EQ(db.wasSize(), N - 32);
}
