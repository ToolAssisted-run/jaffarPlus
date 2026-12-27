#pragma once

/**
 * @file inputHistoryFactory.hpp
 * @brief Builds the configured InputHistory strategy from the "Store Input History" config object.
 */

#include "inputHistory.hpp"
#include "inputHistoryNone.hpp"
#include "inputHistoryRaw.hpp"
#include <jaffarCommon/exceptions.hpp>
#include <jaffarCommon/json.hpp>

namespace jaffarPlus
{

namespace inputHistory
{

/// @brief The configured strategy name ("None" | "Raw"). Required -- JaffarPlus configs must set
/// every option explicitly, so an absent "Type" is an error (thrown by the strict accessor).
__INLINE__ std::string getType(const nlohmann::json& config) { return jaffarCommon::json::getString(config, "Type"); }

/**
 * @brief Creates one runner's input-history instance.
 * @param config        The "Store Input History" configuration object ("Type" plus any per-strategy keys).
 * @param maxInputIndex One past the highest input index (per-step bit width for raw encoding).
 */
__INLINE__ std::unique_ptr<InputHistory> create(const nlohmann::json& config, const uint32_t maxInputIndex)
{
  // Strictly consume the config: pop the recognized keys, then reject any leftover (unknown) key.
  auto                          cfg  = config;
  const auto                    type = jaffarCommon::json::popString(cfg, "Type");
  std::unique_ptr<InputHistory> result;
  if (type == "None")
    result = std::make_unique<InputHistoryNone>();
  else if (type == "Raw")
    result = std::make_unique<InputHistoryRaw>(maxInputIndex, jaffarCommon::json::popNumber<uint32_t>(cfg, "Max Size"));
  else
    JAFFAR_THROW_LOGIC("Unrecognized 'Store Input History' Type: '%s' (expected None or Raw)", type.c_str());
  jaffarCommon::json::checkEmpty(cfg, "Runner Configuration > Store Input History");
  return result;
}

} // namespace inputHistory

} // namespace jaffarPlus
