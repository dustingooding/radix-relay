#pragma once

#include <async/async_queue.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <memory>

namespace radix_relay::core {

/**
 * @brief Pushes an event to a queue at a fixed interval until the queue is destroyed.
 *
 * @param queue Queue to push to, held weakly so that the timer does not keep it alive
 * @param event Event to push
 * @param interval Time between events, and before the first one
 * @return Awaitable that completes once the queue no longer exists
 */
template<typename Queue, typename Event>
auto push_periodically(std::weak_ptr<Queue> queue, Event event, std::chrono::milliseconds interval)
  -> boost::asio::awaitable<void>
{
  boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor);
  while (not queue.expired()) {
    timer.expires_after(interval);
    co_await timer.async_wait(boost::asio::use_awaitable);
    if (const auto target = queue.lock()) { target->push(event); }
  }
}

}// namespace radix_relay::core
