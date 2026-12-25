// Coherence Fabric -- Apache License 2.0 -- Copyright 2026 Summon Software Labs.
//
// coherence_coordinator: the process that owns distributed coherence authority.
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "coherence/coordinator.hpp"
#include "coherence/platform_file.hpp"
#include "coherence/version.hpp"

namespace {

// A signal handler may do no more than set this. Stopping takes locks and joins
// threads, which the interrupted thread may be in the middle of.
std::atomic<bool> g_stop_requested{false};
void handle_signal(int) { g_stop_requested.store(true); }

/// A number is decimal digits and nothing else. A cut or misread value would act
/// on something the caller never named.
template <typename Number>
bool parse_number(const std::string& text, Number& out) {
  Number value{};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
    return false;
  }
  out = value;
  return true;
}

void usage() {
  std::fputs(
      "coherence_coordinator -- Coherence Fabric coordinator\n"
      "\n"
      "usage: coherence_coordinator [options]\n"
      "\n"
      "  --bind HOST            bind address (default 127.0.0.1)\n"
      "  --port N               TCP port; 0 selects an ephemeral port (default 0)\n"
      "  --state DIR            durable state directory; omit for an ephemeral coordinator\n"
      "  --domain NAME          coherence domain name (default 'default')\n"
      "  --node LABEL           node label used in inspection output\n"
      "  --max-sessions N       bound on concurrent sessions (default 256)\n"
      "  --ready-file PATH      write 'port=N\n' to PATH once the listener is bound\n"
      "  --accept-once          serve exactly one connection and then exit\n"
      "  --max-object-length N  bound on a logical object extent\n"
      "  --max-frame N          bound on a control frame body in bytes\n"
      "  --version              print the version and exit\n"
      "  --help                 print this help and exit\n",
      stdout);
}

bool next_value(int argc, char** argv, int& index, std::string& out) {
  if (index + 1 >= argc) return false;
  out = argv[++index];
  return true;
}

int invalid(const std::string& option, const std::string& value) {
  std::fprintf(stderr, "coherence_coordinator: %s does not accept '%s'\n", option.c_str(),
               value.c_str());
  return 2;
}

} // namespace

int main(int argc, char** argv) {
  coherence::CoordinatorOptions options;
  options.bind_host = "127.0.0.1";
  options.port = 0;
  bool accept_once = false;
  std::string ready_file;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    std::string value;
    if (arg == "--help" || arg == "-h") {
      usage();
      return 0;
    }
    if (arg == "--version") {
      std::printf("coherence-fabric %s (%s)\n", coherence::version_string().c_str(),
                  coherence::build_identification());
      return 0;
    }
    if (arg == "--bind" && next_value(argc, argv, i, value)) {
      options.bind_host = value;
      continue;
    }
    if (arg == "--port" && next_value(argc, argv, i, value)) {
      if (!parse_number(value, options.port)) return invalid(arg, value);
      continue;
    }
    if (arg == "--state" && next_value(argc, argv, i, value)) {
      options.state_directory = std::filesystem::path(value);
      continue;
    }
    if (arg == "--domain" && next_value(argc, argv, i, value)) {
      options.domain_name = value;
      continue;
    }
    if (arg == "--node" && next_value(argc, argv, i, value)) {
      options.node_label = value;
      continue;
    }
    if (arg == "--max-sessions" && next_value(argc, argv, i, value)) {
      if (!parse_number(value, options.max_sessions)) return invalid(arg, value);
      continue;
    }
    if (arg == "--max-object-length" && next_value(argc, argv, i, value)) {
      if (!parse_number(value, options.engine.max_object_length)) return invalid(arg, value);
      continue;
    }
    if (arg == "--max-frame" && next_value(argc, argv, i, value)) {
      if (!parse_number(value, options.frames.max_body_bytes)) return invalid(arg, value);
      continue;
    }
    if (arg == "--ready-file" && next_value(argc, argv, i, value)) {
      ready_file = value;
      continue;
    }
    if (arg == "--accept-once") {
      accept_once = true;
      continue;
    }
    std::fprintf(stderr, "coherence_coordinator: unrecognised argument '%s'\n", arg.c_str());
    return 2;
  }

  coherence::Coordinator coordinator(std::move(options));
  coherence::Status started = coordinator.start();
  if (!started.ok()) {
    std::fprintf(stderr, "coherence_coordinator: %s\n", started.to_string().c_str());
    return 1;
  }

  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  std::printf("port=%u\n", static_cast<unsigned>(coordinator.port()));
  std::printf("epoch=%s\n", coordinator.engine().epoch().to_string().c_str());
  std::printf("domain=%s\n", coordinator.domain().to_string().c_str());
  std::fflush(stdout);

  if (!ready_file.empty()) {
    const std::string text = "port=" + std::to_string(coordinator.port()) + "\n";
    const coherence::Status written = coherence::atomic_replace_file(
        ready_file, coherence::ByteSpan(reinterpret_cast<const std::byte*>(text.data()),
                                        text.size()));
    if (!written.ok()) {
      std::fprintf(stderr, "coherence_coordinator: %s\n", written.to_string().c_str());
      return 1;
    }
  }

  std::atomic<bool> finished{false};
  std::thread stopper([&coordinator, &finished] {
    while (!finished.load()) {
      if (g_stop_requested.load()) {
        (void)coordinator.stop();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });
  coherence::Status served = accept_once ? coordinator.accept_and_serve_one() : coordinator.run();
  finished.store(true);
  stopper.join();
  (void)coordinator.stop();
  if (!served.ok() && served.code() != coherence::StatusCode::TransportFailure) {
    std::fprintf(stderr, "coherence_coordinator: %s\n", served.to_string().c_str());
  }
  std::printf("stopped=1\n");
  std::fflush(stdout);
  return accept_once || served.ok() ? 0 : 1;
}
