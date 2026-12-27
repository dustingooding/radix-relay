#include <async/async_queue.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <core/periodic_event.hpp>
#include <memory>

TEST_CASE("push_periodically repeats an event until its queue is destroyed", "[core][periodic_event]")
{
  const auto io_context = std::make_shared<boost::asio::io_context>();
  auto queue = std::make_shared<radix_relay::async::async_queue<int>>(io_context);
  constexpr int event = 7;

  boost::asio::co_spawn(*io_context,
    radix_relay::core::push_periodically(std::weak_ptr(queue), event, std::chrono::milliseconds(1)),
    boost::asio::detached);

  for (int repetition = 0; repetition < 2; ++repetition) {
    while (queue->empty()) { io_context->run_one(); }
    CHECK(queue->try_pop() == event);
  }

  queue.reset();
  io_context->run();
  CHECK(io_context->stopped());
}
