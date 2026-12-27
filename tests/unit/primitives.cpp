#include <array>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <jaffarCommon/bitwise.hpp>
#include <jaffarCommon/deserializers/contiguous.hpp>
#include <jaffarCommon/hash.hpp>
#include <jaffarCommon/serializers/contiguous.hpp>
#include <vector>

namespace
{
void refBitcopy(void* dstPtr, size_t dstOffBits, const void* srcPtr, size_t srcOffBits, size_t totalBits)
{
  auto*       dst = reinterpret_cast<uint8_t*>(dstPtr);
  const auto* src = reinterpret_cast<const uint8_t*>(srcPtr);
  for (size_t i = 0; i < totalBits; i++)
  {
    const size_t  db = (dstOffBits + i) >> 3;
    const uint8_t di = (uint8_t)((dstOffBits + i) & 7);
    const size_t  sb = (srcOffBits + i) >> 3;
    const uint8_t si = (uint8_t)((srcOffBits + i) & 7);
    dst[db] &= (uint8_t)~(1u << di);
    if ((src[sb] >> si) & 1u) dst[db] |= (uint8_t)(1u << di);
  }
}
} // namespace

TEST(MetroHashInline, VerificationAndChunkedEquivalence)
{
  EXPECT_TRUE(MetroHash128::ImplementationVerified());

  uint8_t buf[97];
  for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(i * 37 + 11);

  for (size_t len = 0; len <= sizeof(buf); len++)
  {
    uint8_t expected[16];
    MetroHash128::Hash(buf, len, expected, 0);

    // Whole update
    const auto h1 = jaffarCommon::hash::calculateMetroHash(buf, len);
    ASSERT_EQ(std::memcmp(&h1, expected, 16), 0) << "len=" << len;

    // Scalar + mixed-size incremental updates (exercising rem + length < 32 fast path & wrap)
    MetroHash128 m;
    size_t       pos = 0;
    uint64_t     rng = 0x9E3779B97F4A7C15ULL + len;
    while (pos < len)
    {
      rng ^= rng >> 12;
      rng ^= rng << 25;
      rng ^= rng >> 27;
      const size_t take = std::min(len - pos, (size_t)(1 + (rng % 11)));
      if (take == 4)
      {
        uint32_t v;
        std::memcpy(&v, buf + pos, 4);
        m.Update(v);
      }
      else if (take == 8)
      {
        uint64_t v;
        std::memcpy(&v, buf + pos, 8);
        m.Update(v);
      }
      else if (take == 1)
      {
        m.Update(buf[pos]);
      }
      else
      {
        m.Update(buf + pos, take);
      }
      pos += take;
    }
    jaffarCommon::hash::hash_t h2;
    m.Finalize(reinterpret_cast<uint8_t*>(&h2));
    ASSERT_EQ(std::memcmp(&h2, expected, 16), 0) << "incremental len=" << len;
  }
}

TEST(BitwiseFastCopy, ExhaustiveSmallAndBoundaryBufferEnds)
{
  // Test every elementBitSize in 1..64 at exact end-of-buffer boundaries (catches ASAN over-reads/writes)
  uint64_t rng      = 0x123456789ABCDEF0ULL;
  auto     nextByte = [&]() -> uint8_t
  {
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return (uint8_t)((rng * 0x2545F4914F6CDD1DULL) >> 56);
  };

  for (size_t elemBits = 1; elemBits <= 64; elemBits++)
  {
    for (size_t sOff = 0; sOff < 5; sOff++)
      for (size_t dOff = 0; dOff < 5; dOff++)
        for (size_t count : {size_t(0), size_t(1), size_t(2), size_t(3)})
        {
          const size_t         srcBytes = std::max<size_t>(1, ((sOff + count) * elemBits + 7) / 8);
          const size_t         dstBytes = std::max<size_t>(1, ((dOff + count) * elemBits + 7) / 8);
          std::vector<uint8_t> src(srcBytes), dstOpt(dstBytes), dstRef(dstBytes);
          for (auto& b : src) b = nextByte();
          for (auto& b : dstOpt) b = nextByte();
          dstRef = dstOpt;

          jaffarCommon::bitwise::bitcopy(dstOpt.data(), dstBytes, dOff, src.data(), srcBytes, sOff, count, elemBits);
          refBitcopy(dstRef.data(), dOff * elemBits, src.data(), sOff * elemBits, count * elemBits);
          ASSERT_EQ(dstOpt, dstRef) << "elemBits=" << elemBits << " sOff=" << sOff << " dOff=" << dOff << " count=" << count;
        }
  }
}

TEST(SerializationContiguous, ZeroCopyAndNullSizeProbe)
{
  // Null output buffer (size probing): reserveContiguous returns nullptr without advancing position
  jaffarCommon::serializer::Contiguous probe;
  EXPECT_EQ(probe.reserveContiguous(16), nullptr);
  EXPECT_EQ(probe.getOutputSize(), 0u);
  probe.pushContiguous(nullptr, 16);
  EXPECT_EQ(probe.getOutputSize(), 16u);

  uint8_t                              buf[32] = {};
  jaffarCommon::serializer::Contiguous s(buf, sizeof(buf));
  void*                                p = s.reserveContiguous(8);
  ASSERT_NE(p, nullptr);
  std::memcpy(p, "ABCDEFGH", 8);
  EXPECT_EQ(s.getOutputSize(), 8u);

  jaffarCommon::deserializer::Contiguous d(buf, 8);
  const void*                            r = d.consumeContiguous(8);
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(std::memcmp(r, "ABCDEFGH", 8), 0);
  EXPECT_EQ(d.getInputSize(), 8u);
}
