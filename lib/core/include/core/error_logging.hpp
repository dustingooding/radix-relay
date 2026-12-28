#pragma once

#include <concepts>
#include <exception>
#include <functional>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <utility>

namespace radix_relay::core {

/**
 * @brief Runs an action and logs its error, so that one failed event does not end a processor's loop.
 *
 * @param source Name of the processor for the log
 * @param action Action to run
 */
template<std::invocable Action> auto log_errors(std::string_view source, Action &&action) -> void
{
  try {
    std::invoke(std::forward<Action>(action));
  } catch (const std::exception &error) {
    spdlog::error("[{}] {}", source, error.what());
  }
}

/**
 * @brief Creates a completion handler that logs the error of a coroutine instead of dropping it.
 *
 * @param source Name of the coroutine's owner for the log
 * @return Handler to pass to boost::asio::co_spawn
 */
[[nodiscard]] inline auto log_coroutine_error(std::string source)
{
  return [source = std::move(source)](const std::exception_ptr &error) -> void {
    if (error) {
      log_errors(source, [&error]() -> void { std::rethrow_exception(error); });
    }
  };
}

}// namespace radix_relay::core
