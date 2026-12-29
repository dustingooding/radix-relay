#include <async/async_queue.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <cli_utils/app_init.hpp>
#include <cli_utils/cli_parser.hpp>
#include <core/command_handler.hpp>
#include <core/command_parser.hpp>
#include <core/connection_monitor.hpp>
#include <core/display_filter.hpp>
#include <core/event_handler.hpp>
#include <core/events.hpp>
#include <core/periodic_event.hpp>
#include <core/presentation_handler.hpp>
#include <core/processor_runner.hpp>
#include <core/standard_processor.hpp>
#include <cstdlib>
#include <gui/processor.hpp>
#include <nostr/request_tracker.hpp>
#include <nostr/session_orchestrator.hpp>
#include <nostr/transport.hpp>
#include <signal/signal_bridge.hpp>
#include <spdlog/spdlog.h>
#include <string>
#include <thread>
#include <transport/websocket_stream.hpp>
#include <tui/processor.hpp>

namespace radix_relay {

// NOLINTNEXTLINE(bugprone-exception-escape)
auto main(int argc, char **argv) -> int
{
  using bridge_t = signal::bridge;

  auto args = cli_utils::parse_cli_args(argc, argv);

  if (not cli_utils::validate_cli_args(args)) { return 1; }

  auto io_context = std::make_shared<boost::asio::io_context>();
  auto cancel_signal = std::make_shared<boost::asio::cancellation_signal>();
  auto cancel_slot = std::make_shared<boost::asio::cancellation_slot>(cancel_signal->slot());

  {
    auto bridge = std::make_shared<bridge_t>(args.identity_path);
    auto node_fingerprint = bridge->get_node_fingerprint();
    const auto saved_relays = bridge->saved_relays();

    auto display_filter_queue = std::make_shared<async::async_queue<core::events::display_filter_input_t>>(io_context);
    auto ui_event_queue = std::make_shared<async::async_queue<core::events::ui_event_t>>(io_context);
    auto transport_queue = std::make_shared<async::async_queue<core::events::transport::in_t>>(io_context);
    auto session_queue = std::make_shared<async::async_queue<core::events::session_orchestrator::in_t>>(io_context);
    auto event_handler_queue = std::make_shared<async::async_queue<core::events::raw_command>>(io_context);
    auto connection_monitor_queue =
      std::make_shared<async::async_queue<core::events::connection_monitor::in_t>>(io_context);

    auto command_handler = std::make_shared<core::command_handler<bridge_t>>(core::make_command_handler(
      bridge, display_filter_queue, transport_queue, session_queue, connection_monitor_queue));

    if (cli_utils::execute_cli_command(args, *command_handler)) {
      cli_utils::configure_logging(args);
      while (auto msg = display_filter_queue->try_pop()) {
        std::visit(
          [](const auto &evt) {
            if constexpr (std::same_as<std::decay_t<decltype(evt)>, core::events::display_message>) {
              fmt::print("{}", evt.message);
            }
          },
          *msg);
      }
      return 0;
    }

    cli_utils::configure_logging(args, display_filter_queue);
    auto presentation_event_queue =
      std::make_shared<async::async_queue<core::events::presentation_event_variant_t>>(io_context);

    using connection_monitor_processor_t = core::standard_processor<core::connection_monitor>;
    auto connection_monitor_proc = std::make_shared<connection_monitor_processor_t>(
      io_context, connection_monitor_queue, core::connection_monitor::out_queues_t{ .display = display_filter_queue });

    using display_filter_processor_t = core::standard_processor<core::display_filter>;
    auto display_filter_proc = std::make_shared<display_filter_processor_t>(
      io_context, display_filter_queue, core::display_filter::out_queues_t{ .ui = ui_event_queue });

    auto request_tracker = std::make_shared<nostr::request_tracker>(io_context);

    auto orchestrator = std::make_shared<nostr::session_orchestrator<bridge_t, nostr::request_tracker>>(bridge,
      request_tracker,
      io_context,
      session_queue,
      transport_queue,
      presentation_event_queue,
      connection_monitor_queue);

    auto transport = std::make_shared<nostr::transport<transport::websocket_stream>>(
      [io_context]() { return std::make_shared<transport::websocket_stream>(io_context); },
      io_context,
      transport_queue,
      session_queue);

    auto command_parser = std::make_shared<core::command_parser<bridge_t>>(bridge);

    using evt_handler_t = core::event_handler<core::command_handler<bridge_t>, core::command_parser<bridge_t>>;
    using cmd_processor_t = core::standard_processor<evt_handler_t>;
    using presentation_evt_handler_t = core::presentation_handler;
    using presentation_processor_t = core::standard_processor<presentation_evt_handler_t>;

    auto event_handler_queues = evt_handler_t::out_queues_t{ .display = display_filter_queue,
      .transport = transport_queue,
      .session = session_queue,
      .connection_monitor = connection_monitor_queue };

    auto cmd_processor = std::make_shared<cmd_processor_t>(
      io_context, event_handler_queue, event_handler_queues, command_handler, command_parser);

    auto presentation_evt_processor = std::make_shared<presentation_processor_t>(io_context,
      presentation_event_queue,
      presentation_evt_handler_t::out_queues_t{ .display = display_filter_queue });

    auto work_guard = boost::asio::make_work_guard(*io_context);

    auto orch_state = core::spawn_processor(io_context, orchestrator, cancel_slot, "session_orchestrator");
    auto transport_state = core::spawn_processor(io_context, transport, cancel_slot, "transport");
    auto cmd_proc_state = core::spawn_processor(io_context, cmd_processor, cancel_slot, "command_processor");
    auto presentation_proc_state =
      core::spawn_processor(io_context, presentation_evt_processor, cancel_slot, "presentation_processor");
    auto conn_mon_proc_state =
      core::spawn_processor(io_context, connection_monitor_proc, cancel_slot, "connection_monitor_processor");
    auto display_filter_proc_state =
      core::spawn_processor(io_context, display_filter_proc, cancel_slot, "display_filter_processor");

    constexpr auto key_maintenance_interval = std::chrono::hours(24);
    boost::asio::co_spawn(*io_context,
      core::push_periodically(std::weak_ptr(session_queue), core::events::maintain_keys{}, key_maintenance_interval),
      boost::asio::detached);

    constexpr auto message_retry_interval = std::chrono::minutes(5);
    boost::asio::co_spawn(*io_context,
      core::push_periodically(std::weak_ptr(session_queue), core::events::retry_messages{}, message_retry_interval),
      boost::asio::detached);

    std::thread io_thread([&io_context]() -> void {
      spdlog::debug("io_context thread started");
      io_context->run();
      spdlog::debug("io_context thread stopped");
    });

    for (const auto &relay_url : saved_relays) {
      transport_queue->push(core::events::transport::connect{ .url = relay_url });
    }

    if (args.ui_mode == "gui") {
      auto window = gui::make_window();
      auto message_model = gui::make_message_model();

      gui::processor<bridge_t> gui_processor(
        node_fingerprint, args.mode, bridge, event_handler_queue, ui_event_queue, window, message_model);
      gui_processor.run();

      spdlog::debug("GUI exited, posting cancellation signal to io_context thread...");
    } else {
      tui::processor<bridge_t> tui_processor(node_fingerprint, args.mode, bridge, event_handler_queue, ui_event_queue);
      tui_processor.run();

      spdlog::debug("TUI exited, posting cancellation signal to io_context thread...");
    }

    boost::asio::post(*io_context, [cancel_signal]() -> void {
      spdlog::debug("[main] Emitting cancellation signal on io_context thread");
      cancel_signal->emit(boost::asio::cancellation_type::all);
    });

    spdlog::debug("Closing all queues...");
    event_handler_queue->close();
    display_filter_queue->close();
    ui_event_queue->close();
    session_queue->close();
    transport_queue->close();
    presentation_event_queue->close();
    connection_monitor_queue->close();

    spdlog::debug("Waiting for coroutines to complete...");
    auto start = std::chrono::steady_clock::now();
    constexpr auto timeout = std::chrono::seconds(2);
    while ((orch_state->started != orch_state->done) or (transport_state->started != transport_state->done)
           or (cmd_proc_state->started != cmd_proc_state->done)
           or (presentation_proc_state->started != presentation_proc_state->done)
           or (conn_mon_proc_state->started != conn_mon_proc_state->done)
           or (display_filter_proc_state->started != display_filter_proc_state->done)) {
      const auto coroutine_complete_wait{ 10 };
      std::this_thread::sleep_for(std::chrono::milliseconds(coroutine_complete_wait));
      if (std::chrono::steady_clock::now() - start > timeout) {
        spdlog::warn("Timeout waiting for coroutines to complete, forcing shutdown");
        spdlog::debug(
          "Coroutine states: orch({}/{}), transport({}/{}), cmd({}/{}), pres({}/{}), conn_mon({}/{}), "
          "disp_filter({}/{})",
          orch_state->started.load(),
          orch_state->done.load(),
          transport_state->started.load(),
          transport_state->done.load(),
          cmd_proc_state->started.load(),
          cmd_proc_state->done.load(),
          presentation_proc_state->started.load(),
          presentation_proc_state->done.load(),
          conn_mon_proc_state->started.load(),
          conn_mon_proc_state->done.load(),
          display_filter_proc_state->started.load(),
          display_filter_proc_state->done.load());
        break;
      }
    }

    spdlog::debug("Resetting work guard...");
    work_guard.reset();

    spdlog::debug("Stopping io_context...");
    io_context->stop();

    spdlog::debug("Waiting for io_thread to join...");
    if (io_thread.joinable()) {
      io_thread.join();
      spdlog::debug("io_thread joined");
    }

    spdlog::debug("Cleaning up resources...");
  }

  return 0;
}

}// namespace radix_relay

// NOLINTNEXTLINE(bugprone-exception-escape)
auto main(int argc, char **argv) -> int { return radix_relay::main(argc, argv); }
