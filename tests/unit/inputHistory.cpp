// Unit tests for the input-history strategies (source/inputHistory/): None and Raw, plus the strict
// factory. The strategies are exercised through their public interface, which is what StateDb/Runner use.

#include "inputHistory/inputHistoryFactory.hpp"
#include "inputHistory/inputHistoryNone.hpp"
#include "inputHistory/inputHistoryRaw.hpp"
#include <atomic>
#include <gtest/gtest.h>
#include <jaffarCommon/deserializers/contiguous.hpp>
#include <jaffarCommon/json.hpp>
#include <jaffarCommon/serializers/contiguous.hpp>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace jaffarPlus;
using namespace jaffarPlus::inputHistory;

using idx_t  = InputSet::inputIndex_t;

static constexpr uint32_t MAX_INPUT_INDEX = 5; // input alphabet {0,1,2,3,4}

// A string for each input index, so toString() can render a reconstructed path.
static const std::map<idx_t, std::string> kMap = {{idx_t(0), "a"}, {idx_t(1), "b"}, {idx_t(2), "c"}, {idx_t(3), "d"}, {idx_t(4), "e"}};

// The newline-joined string toString() should produce for a given input sequence.
static std::string expectSeq(std::initializer_list<int> seq)
{
  std::string out;
  for (int i : seq) out += kMap.at(idx_t(i)) + "\n";
  return out;
}

// The Runner (not the strategy) owns the step counter now, so the tests track it too: pushAll writes each
// input at the running step position and returns the resulting step count, which callers thread into
// toString()/deserializeFull() exactly as the Runner does.
static size_t pushAll(InputHistory& h, std::initializer_list<int> seq, size_t start = 0)
{
  size_t count = start;
  for (int i : seq) h.pushInput(count++, idx_t(i));
  return count;
}

// Round-trips a history through serializeCold/deserializeCold into `dst`.
static void coldRoundTrip(const InputHistory& src, InputHistory& dst)
{
  std::vector<uint8_t>                 buf(src.getColdSize());
  jaffarCommon::serializer::Contiguous s(buf.data(), buf.size());
  src.serializeCold(s);
  EXPECT_EQ(s.getOutputSize(), src.getColdSize());
  jaffarCommon::deserializer::Contiguous d(buf.data(), buf.size());
  dst.deserializeCold(d);
}

static void fullRoundTrip(const InputHistory& src, InputHistory& dst, const size_t count)
{
  std::vector<uint8_t>                 buf(src.getFullSize());
  jaffarCommon::serializer::Contiguous s(buf.data(), buf.size());
  src.serializeFull(s);
  EXPECT_EQ(s.getOutputSize(), src.getFullSize());
  jaffarCommon::deserializer::Contiguous d(buf.data(), buf.size());
  dst.deserializeFull(d, count); // the runner supplies the step count; it is not in the stream
}

// --------------------------------------------------------------------------------------------------
// Factory (strict parsing)
// --------------------------------------------------------------------------------------------------

TEST(InputHistoryFactory, TypeAccessor)
{
  EXPECT_EQ(getType(nlohmann::json{{"Type", "None"}}), "None");
  EXPECT_EQ(getType(nlohmann::json{{"Type", "Raw"}}), "Raw");
}

TEST(InputHistoryFactory, CreatesEachStrategy)
{
  { // None
    nlohmann::json cfg{{"Type", "None"}};
    auto           h = create(cfg, MAX_INPUT_INDEX);
    size_t         n = pushAll(*h, {1, 2});
    EXPECT_EQ(n, 2u);
    EXPECT_EQ(h->toString(kMap, n), "");
  }
  { // Raw
    nlohmann::json cfg{{"Type", "Raw"}, {"Max Size", 50}};
    auto           h = create(cfg, MAX_INPUT_INDEX);
    size_t         n = pushAll(*h, {1, 2, 3});
    EXPECT_EQ(h->toString(kMap, n), expectSeq({1, 2, 3}));
  }
}

TEST(InputHistoryFactory, RejectsBadConfig)
{
  EXPECT_ANY_THROW(create(nlohmann::json{{"Type", "Bogus"}}, MAX_INPUT_INDEX));                              // unknown type
  EXPECT_THROW(create(nlohmann::json{{"Type", "Trie"}, {"Max Size", 50}}, MAX_INPUT_INDEX), std::logic_error); // removed Trie type
  EXPECT_ANY_THROW(create(nlohmann::json{{"Type", "Raw"}}, MAX_INPUT_INDEX));                                // Raw needs Max Size
  EXPECT_ANY_THROW(create(nlohmann::json{{"Type", "Raw"}, {"Max Size", 4}, {"Bogus", 1}}, MAX_INPUT_INDEX)); // stray key
  EXPECT_ANY_THROW(create(nlohmann::json{{"Type", "None"}, {"Max Size", 4}}, MAX_INPUT_INDEX));              // None takes no Max Size
}

// --------------------------------------------------------------------------------------------------
// None
// --------------------------------------------------------------------------------------------------

TEST(InputHistoryNone, CountOnlyNoSolution)
{
  InputHistoryNone h;
  size_t           n = pushAll(h, {1, 2, 3, 0});
  EXPECT_EQ(n, 4u);                   // the test tracks the count (the strategy no longer does)
  EXPECT_EQ(h.toString(kMap, n), ""); // no inputs recorded
  EXPECT_EQ(h.getColdSize(), h.getFullSize());
  EXPECT_EQ(h.getColdSize(), 0u); // None stores no path bytes; the count lives in the runner

  InputHistoryNone other;
  coldRoundTrip(h, other); // a no-op for None (nothing to round-trip)

  h.reset();

  std::vector<uint8_t> full(h.getFullSize());
  std::vector<uint8_t> cold(h.getColdSize());
  h.captureColdToFull(cold.data(), full.data());
}

// --------------------------------------------------------------------------------------------------
// Raw
// --------------------------------------------------------------------------------------------------

TEST(InputHistoryRaw, RecordsAndReconstructs)
{
  InputHistoryRaw h(MAX_INPUT_INDEX, 100);
  size_t          n = pushAll(h, {1, 3, 2, 4, 0});
  EXPECT_EQ(n, 5u);
  EXPECT_EQ(h.toString(kMap, n), expectSeq({1, 3, 2, 4, 0}));
  EXPECT_EQ(h.getColdSize(), h.getFullSize()); // self-contained: cold == full

  InputHistoryRaw other(MAX_INPUT_INDEX, 100);
  coldRoundTrip(h, other);
  EXPECT_EQ(other.toString(kMap, n), expectSeq({1, 3, 2, 4, 0}));

  InputHistoryRaw third(MAX_INPUT_INDEX, 100);
  fullRoundTrip(h, third, n);
  EXPECT_EQ(third.toString(kMap, n), expectSeq({1, 3, 2, 4, 0}));
}

TEST(InputHistoryRaw, CaptureColdToFullEqualsCopy)
{
  InputHistoryRaw                      h(MAX_INPUT_INDEX, 100);
  size_t                               n = pushAll(h, {2, 2, 1});
  std::vector<uint8_t>                 cold(h.getColdSize());
  jaffarCommon::serializer::Contiguous s(cold.data(), cold.size());
  h.serializeCold(s);

  std::vector<uint8_t> full(h.getFullSize());
  h.captureColdToFull(cold.data(), full.data());

  InputHistoryRaw                        restored(MAX_INPUT_INDEX, 100);
  jaffarCommon::deserializer::Contiguous d(full.data(), full.size());
  restored.deserializeFull(d, n);
  EXPECT_EQ(restored.toString(kMap, n), expectSeq({2, 2, 1}));
}

TEST(InputHistoryRaw, TruncatesPastMaxSize)
{
  InputHistoryRaw h(MAX_INPUT_INDEX, 3); // only 3 inputs are recorded
  size_t          n = pushAll(h, {1, 2, 3, 4, 0});
  EXPECT_EQ(n, 5u);                                     // count tracks every push
  EXPECT_EQ(h.toString(kMap, n), expectSeq({1, 2, 3})); // but only the first Max Size are reconstructible
}

// Raw moves only the used prefix of its buffer through a slot (the engine passes the path length): a slot
// whose bytes beyond that prefix hold leftovers of a longer, earlier path must still restore exactly the
// zero-padded history, and capturing it into a full snapshot must zero the leftovers too.
TEST(InputHistoryRaw, ColdPrefixIgnoresSlotLeftovers)
{
  InputHistoryRaw      longer(MAX_INPUT_INDEX, 64), shorter(MAX_INPUT_INDEX, 64), reloaded(MAX_INPUT_INDEX, 64), reference(MAX_INPUT_INDEX, 64);
  std::vector<uint8_t> slot(longer.getColdSize());

  // A longer path is stored first and leaves its bytes in the slot
  const size_t longCount = pushAll(longer, {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4});
  {
    jaffarCommon::serializer::Contiguous s(slot.data(), slot.size());
    longer.serializeCold(s, longCount);
  }

  // Then a shorter one overwrites only its own prefix
  const size_t shortCount = pushAll(shorter, {1, 2, 3});
  {
    jaffarCommon::serializer::Contiguous s(slot.data(), slot.size());
    shorter.serializeCold(s, shortCount);
    EXPECT_LT(s.getOutputSize(), slot.size());
  }

  // A cursor that held the long path reloads the short one: same string, same canonical full form
  {
    pushAll(reloaded, {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4});
    jaffarCommon::deserializer::Contiguous d(slot.data(), slot.size());
    reloaded.deserializeCold(d, shortCount);
  }
  EXPECT_EQ(reloaded.toString(kMap, shortCount), expectSeq({1, 2, 3}));
  pushAll(reference, {1, 2, 3});
  std::vector<uint8_t> a(reference.getFullSize()), b(reloaded.getFullSize());
  {
    jaffarCommon::serializer::Contiguous s(a.data(), a.size());
    reference.serializeFull(s);
  }
  {
    jaffarCommon::serializer::Contiguous s(b.data(), b.size());
    reloaded.serializeFull(s);
  }
  EXPECT_EQ(a, b);

  // A snapshot of the slot at the short length is the zero-padded history as well
  std::vector<uint8_t> full(reference.getFullSize(), 0xFF);
  reference.captureColdToFull(slot.data(), full.data(), shortCount);
  EXPECT_EQ(full, a);
}
