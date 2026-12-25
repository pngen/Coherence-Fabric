// Coherence Fabric -- Apache License 2.0 -- Copyright 2026 Summon Software Labs.
//
// Framing and protocol validation coverage, including malformed input.
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "coherence/adapters/region_store.hpp"
#include "coherence/agent.hpp"
#include "coherence/client.hpp"
#include "coherence/codec.hpp"
#include "coherence/coordinator.hpp"
#include "coherence/protocol.hpp"
#include "coherence/transport.hpp"
#include "coherence/version.hpp"
#include "test_framework.hpp"

namespace {

coherence::FrameHeader make_header(coherence::MessageType type) {
  coherence::FrameHeader header;
  header.version = static_cast<std::uint16_t>(coherence::protocol_version());
  header.type = type;
  header.session = coherence::generate_session_id();
  header.epoch = coherence::CoordinatorEpoch::from_value(3);
  header.sequence = 1;
  header.correlation = 42;
  return header;
}

coherence::ByteSpan as_bytes(const std::string& text) {
  return coherence::ByteSpan(reinterpret_cast<const std::byte*>(text.data()), text.size());
}

} // namespace

CF_TEST(frames_round_trip_through_the_wire_encoding) {
  context.phase("SETUP");
  const std::string body = "payload-bytes";
  const coherence::FrameHeader header = make_header(coherence::MessageType::Ping);
  const std::vector<std::byte> encoded = coherence::encode_frame(header, as_bytes(body));
  CF_EXPECT_EQ_U(static_cast<std::uint64_t>(encoded.size()),
                 static_cast<std::uint64_t>(coherence::kFrameHeaderSize + body.size()));
  coherence::FrameHeader decoded;
  const coherence::ByteSpan head(encoded.data(), coherence::kFrameHeaderSize);
  CF_REQUIRE(coherence::decode_frame_header(head, coherence::FrameLimits{}, decoded).ok());
  CF_EXPECT(decoded.type == coherence::MessageType::Ping);
  CF_EXPECT(decoded.session == header.session);
  CF_EXPECT(decoded.epoch == header.epoch);
  CF_EXPECT_EQ_U(decoded.sequence, header.sequence);
  CF_EXPECT_EQ_U(decoded.correlation, header.correlation);
}

CF_TEST(frame_headers_reject_damage) {
  context.phase("SETUP");
  const coherence::FrameHeader header = make_header(coherence::MessageType::Ping);
  const std::vector<std::byte> encoded = coherence::encode_frame(header, as_bytes("x"));
  const coherence::ByteSpan head(encoded.data(), coherence::kFrameHeaderSize);

  // Magic mismatch.
  std::vector<std::byte> wrong_magic(encoded);
  coherence::store_u32(coherence::MutableByteSpan(wrong_magic), 0, 0xDEADBEEFu);
  coherence::FrameHeader ignored;
  CF_EXPECT(!coherence::decode_frame_header(
                 coherence::ByteSpan(wrong_magic.data(), coherence::kFrameHeaderSize),
                 coherence::FrameLimits{}, ignored)
                 .ok());

  // Protocol version mismatch.
  std::vector<std::byte> wrong_version(encoded);
  coherence::store_u16(coherence::MutableByteSpan(wrong_version), 4, 99);
  CF_EXPECT(!coherence::decode_frame_header(
                 coherence::ByteSpan(wrong_version.data(), coherence::kFrameHeaderSize),
                 coherence::FrameLimits{}, ignored)
                 .ok());

  // Undeclared message type.
  std::vector<std::byte> wrong_type(encoded);
  coherence::store_u16(coherence::MutableByteSpan(wrong_type), 6, 4000);
  const auto type_status = coherence::decode_frame_header(
      coherence::ByteSpan(wrong_type.data(), coherence::kFrameHeaderSize),
      coherence::FrameLimits{}, ignored);
  CF_EXPECT(!type_status.ok());
  CF_EXPECT(type_status.code() == coherence::StatusCode::ProtocolViolation);

  // Oversized declared body is rejected before reading anything.
  std::vector<std::byte> oversized(encoded);
  coherence::store_u32(coherence::MutableByteSpan(oversized), 52, 0x7FFFFFFFu);
  coherence::FrameLimits limits;
  limits.max_body_bytes = 4096;
  const auto size_status = coherence::decode_frame_header(
      coherence::ByteSpan(oversized.data(), coherence::kFrameHeaderSize), limits, ignored);
  CF_EXPECT(!size_status.ok());
  CF_EXPECT(size_status.code() == coherence::StatusCode::OversizedInput);

  // A short header is a truncation, not a valid frame.
  CF_EXPECT(!coherence::decode_frame_header(coherence::ByteSpan(head.data(), 12),
                                            coherence::FrameLimits{}, ignored)
                 .ok());
}

CF_TEST(frame_body_integrity_is_verified) {
  context.phase("CONNECT");
  coherence::initialize_networking();
  auto listener = coherence::Listener::bind("127.0.0.1", 0);
  CF_REQUIRE(listener.has_value());
  const std::uint16_t port = listener.value().port();

  std::thread server([&] {
    auto accepted = listener.value().accept();
    if (!accepted.has_value()) return;
    std::vector<std::byte> header_bytes(coherence::kFrameHeaderSize);
    if (!accepted.value().recv_exact(header_bytes).ok()) return;
    coherence::FrameHeader header;
    if (!coherence::decode_frame_header(header_bytes, coherence::FrameLimits{}, header).ok()) return;
    std::vector<std::byte> body(coherence::load_u32(header_bytes, 52));
    if (!body.empty() && !accepted.value().recv_exact(body).ok()) return;
    // Reply with a deliberately corrupted body.
    coherence::FrameHeader reply = header;
    reply.type = coherence::MessageType::Response;
    std::vector<std::byte> bytes = coherence::encode_frame(reply, as_bytes("hello"));
    bytes.back() = static_cast<std::byte>(std::to_integer<std::uint8_t>(bytes.back()) ^ 0xFFu);
    (void)accepted.value().send_all(bytes);
    (void)accepted.value().shutdown();
    (void)accepted.value().close();
  });

  auto socket = coherence::Socket::connect("127.0.0.1", port);
  CF_REQUIRE(socket.has_value());
  (void)socket.value().send_all(
      coherence::encode_frame(make_header(coherence::MessageType::Query), as_bytes("q")));
  coherence::Frame received;
  const coherence::Status status =
      coherence::read_frame(socket.value(), coherence::FrameLimits{}, received);
  CF_EXPECT(!status.ok());
  CF_EXPECT(status.code() == coherence::StatusCode::IntegrityFailure);
  (void)socket.value().close();
  (void)listener.value().interrupt();
  server.join();
}

CF_TEST(handshake_payloads_round_trip) {
  context.phase("SETUP");
  coherence::HelloRequest request;
  request.protocol_version = coherence::protocol_version();
  request.schema = coherence::persistence_schema();
  request.build = coherence::build_identification();
  request.participant_name = "alpha";
  request.boot = coherence::generate_participant_boot_id();
  request.node_label = "node";
  request.nonce = 0x1122334455667788ull;
  request.observer = false;
  coherence::ByteWriter writer;
  coherence::encode_hello_request(writer, request);
  coherence::HelloRequest decoded;
  coherence::ByteReader reader(writer.span());
  CF_REQUIRE(coherence::decode_hello_request(reader, decoded, coherence::default_decode_limits()));
  CF_EXPECT(reader.expect_end("hello").ok());
  CF_EXPECT_EQ(decoded.participant_name, request.participant_name);
  CF_EXPECT(decoded.boot == request.boot);
  CF_EXPECT_EQ_U(decoded.nonce, request.nonce);

  coherence::HelloResponse response;
  response.session = coherence::generate_session_id();
  response.epoch = coherence::CoordinatorEpoch::from_value(9);
  response.protocol_version = coherence::protocol_version();
  response.schema = coherence::persistence_schema();
  response.build = coherence::build_identification();
  response.nonce = 5;
  response.participant = coherence::ParticipantId::from_value(2);
  response.observer = true;
  coherence::ByteWriter response_writer;
  coherence::encode_hello_response(response_writer, response);
  coherence::HelloResponse response_decoded;
  coherence::ByteReader response_reader(response_writer.span());
  CF_REQUIRE(coherence::decode_hello_response(response_reader, response_decoded,
                                              coherence::default_decode_limits()));
  CF_EXPECT(response_decoded.session == response.session);
  CF_EXPECT(response_decoded.epoch == response.epoch);
  CF_EXPECT(response_decoded.observer);
}

CF_TEST(response_envelopes_reject_unknown_status_codes) {
  context.phase("SETUP");
  coherence::ByteWriter writer;
  writer.u16(60000);
  writer.text("boom");
  writer.text("");
  coherence::ResponseEnvelope envelope;
  coherence::ByteReader reader(writer.span());
  CF_EXPECT(!coherence::decode_response_envelope(reader, envelope, coherence::default_decode_limits()));

  coherence::ByteWriter good;
  coherence::encode_response_envelope(
      good, coherence::ResponseEnvelope{coherence::StatusCode::StaleBoot, "m", "d"});
  coherence::ResponseEnvelope decoded;
  coherence::ByteReader good_reader(good.span());
  CF_REQUIRE(coherence::decode_response_envelope(good_reader, decoded,
                                                 coherence::default_decode_limits()));
  CF_EXPECT(decoded.code == coherence::StatusCode::StaleBoot);
  CF_EXPECT_EQ(decoded.message, std::string("m"));
}

CF_TEST(message_type_tokens_are_stable_and_validated) {
  context.phase("SETUP");
  CF_EXPECT_EQ(std::string(coherence::to_token(coherence::MessageType::Hello)),
               std::string("hello"));
  CF_EXPECT_EQ(std::string(coherence::to_token(coherence::MessageType::Publish)),
               std::string("publish"));
  CF_EXPECT_EQ(std::string(coherence::to_token(coherence::MessageType::AcknowledgeInvalidation)),
               std::string("acknowledge_invalidation"));
  CF_EXPECT(coherence::message_type_from_u16(1).has_value());
  CF_EXPECT(!coherence::message_type_from_u16(0).has_value());
  CF_EXPECT(!coherence::message_type_from_u16(500).has_value());
}

CF_TEST(a_short_connection_is_reported_as_closed_not_as_a_protocol_fault) {
  context.phase("CONNECT");
  coherence::initialize_networking();
  auto listener = coherence::Listener::bind("127.0.0.1", 0);
  CF_REQUIRE(listener.has_value());
  std::thread server([&] {
    auto accepted = listener.value().accept();
    if (accepted.has_value()) {
      (void)accepted.value().close();
    }
  });
  auto socket = coherence::Socket::connect("127.0.0.1", listener.value().port());
  CF_REQUIRE(socket.has_value());
  coherence::Frame frame;
  const coherence::Status status =
      coherence::read_frame(socket.value(), coherence::FrameLimits{}, frame);
  CF_EXPECT(!status.ok());
  CF_EXPECT(status.code() == coherence::StatusCode::ConnectionClosed ||
            status.code() == coherence::StatusCode::TransportFailure);
  (void)socket.value().close();
  (void)listener.value().interrupt();
  server.join();
}

// Regression: stop() joins every connection thread, so it has to end a read
// that is blocked on a peer that stays connected and silent. One peer here
// completed the handshake and is idle; the other connected and never sent a
// byte, so it is not a session yet.
CF_TEST(coordinator_stop_returns_while_peers_stay_connected) {
  context.phase("START");
  coherence::Coordinator coordinator{coherence::CoordinatorOptions{}};
  CF_REQUIRE(coordinator.start().ok());
  std::thread acceptor([&] { (void)coordinator.run(); });

  coherence::ClientOptions idle_options;
  idle_options.port = coordinator.port();
  idle_options.participant_name = "idle";
  idle_options.boot = coherence::generate_participant_boot_id();
  coherence::ControlClient idle;
  const bool idle_connected = idle.connect_and_handshake(idle_options).ok();
  auto silent = coherence::Socket::connect("127.0.0.1", coordinator.port());
  // Barrier: both connections are being served.
  while (silent.has_value() &&
         coordinator.render_status().find(" accepted=2 ") == std::string::npos) {
    std::this_thread::yield();
  }

  context.phase("STOP");
  std::promise<void> stopped;
  std::future<void> done = stopped.get_future();
  std::thread stopper([&] {
    (void)coordinator.stop();
    stopped.set_value();
  });
  const bool returned = done.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  // Closing the peers releases a stop() that is still waiting on them.
  if (silent.has_value()) (void)silent.value().close();
  (void)idle.close();
  stopper.join();
  acceptor.join();
  CF_EXPECT(idle_connected);
  CF_EXPECT(silent.has_value());
  CF_EXPECT(returned);
}

// Regression: a shutdown request has to end the accept loop by itself, not
// when the next connection happens to arrive.
CF_TEST(a_shutdown_request_ends_the_accept_loop) {
  context.phase("START");
  coherence::Coordinator coordinator{coherence::CoordinatorOptions{}};
  CF_REQUIRE(coordinator.start().ok());
  std::promise<void> finished;
  std::future<void> done = finished.get_future();
  std::thread acceptor([&] {
    (void)coordinator.run();
    finished.set_value();
  });

  context.phase("SHUTDOWN");
  coherence::ClientOptions admin_options;
  admin_options.port = coordinator.port();
  admin_options.participant_name = "admin";
  admin_options.boot = coherence::generate_participant_boot_id();
  coherence::ControlClient admin;
  const bool connected = admin.connect_and_handshake(admin_options).ok();
  bool accepted = false;
  if (connected) {
    const auto reply = admin.request(coherence::MessageType::Shutdown, coherence::ByteSpan{});
    accepted = reply.has_value() && reply.value().envelope.code == coherence::StatusCode::Ok;
  }
  (void)admin.close();
  const bool returned = done.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  // stop() releases an accept loop that is still waiting.
  (void)coordinator.stop();
  acceptor.join();
  CF_EXPECT(connected);
  CF_EXPECT(accepted);
  CF_EXPECT(returned);
}

// Regression: the session bound applies to observer sessions as well. They
// are sessions, and an unbounded number of them would also keep participants
// out, because the bound a participant is checked against counts them.
CF_TEST(observer_sessions_count_against_the_session_bound) {
  context.phase("START");
  coherence::CoordinatorOptions options;
  options.max_sessions = 1;
  coherence::Coordinator coordinator{options};
  CF_REQUIRE(coordinator.start().ok());
  std::thread acceptor([&] { (void)coordinator.run(); });

  context.phase("CONNECT");
  coherence::ClientOptions observer_options;
  observer_options.port = coordinator.port();
  observer_options.observer = true;
  coherence::ControlClient first;
  const coherence::Status first_status = first.connect_and_handshake(observer_options);
  coherence::ControlClient second;
  const coherence::Status second_status = second.connect_and_handshake(observer_options);
  const std::uint64_t sessions = coordinator.active_sessions();

  (void)first.close();
  (void)second.close();
  (void)coordinator.stop();
  acceptor.join();
  CF_EXPECT(first_status.ok());
  CF_EXPECT(!second_status.ok());
  CF_EXPECT(second_status.code() == coherence::StatusCode::CapacityExceeded);
  CF_EXPECT_EQ_U(sessions, 1u);
}

// ---------------------------------------------------------------------------
// What a peer may send, and what a session may do to another one.
// ---------------------------------------------------------------------------
namespace {

/// A coordinator that serves until the case ends.
struct Serving {
  coherence::Coordinator coordinator;
  bool started;
  std::thread acceptor;

  explicit Serving(coherence::CoordinatorOptions options = coherence::CoordinatorOptions{})
      : coordinator(std::move(options)), started(coordinator.start().ok()) {
    if (started) {
      acceptor = std::thread([this] { (void)coordinator.run(); });
    }
  }
  ~Serving() {
    (void)coordinator.stop();
    if (acceptor.joinable()) acceptor.join();
  }
  Serving(const Serving&) = delete;
  Serving& operator=(const Serving&) = delete;

  [[nodiscard]] coherence::ClientOptions client(
      const std::string& name,
      coherence::ParticipantBootId boot = coherence::generate_participant_boot_id()) const {
    coherence::ClientOptions options;
    options.port = coordinator.port();
    options.participant_name = name;
    options.boot = boot;
    return options;
  }
};

bool answers(coherence::ControlClient& client) {
  const auto pong = client.ping(1);
  return pong.has_value() && pong.value().envelope.code == coherence::StatusCode::Ok;
}

/// One accepted connection whose answers the case writes itself.
struct Scripted {
  coherence::Listener listener = std::move(coherence::Listener::bind("127.0.0.1", 0).value());
  std::thread server;

  template <typename Script>
  explicit Scripted(Script script) {
    server = std::thread([this, script] {
      auto accepted = listener.accept();
      if (!accepted.has_value()) return;
      coherence::Socket socket = std::move(accepted.value());
      coherence::Frame hello;
      if (!coherence::read_frame(socket, coherence::FrameLimits{}, hello).ok()) return;
      script(socket, hello);
    });
  }
  ~Scripted() {
    (void)listener.interrupt();
    server.join();
  }
  Scripted(const Scripted&) = delete;
  Scripted& operator=(const Scripted&) = delete;

  static void acknowledge(coherence::Socket& socket, const coherence::Frame& hello,
                          std::uint64_t nonce) {
    coherence::HelloResponse response;
    response.session = coherence::generate_session_id();
    response.epoch = coherence::CoordinatorEpoch::from_value(1);
    response.protocol_version = coherence::protocol_version();
    response.schema = coherence::persistence_schema();
    response.build = "scripted";
    response.nonce = nonce;
    response.participant = coherence::ParticipantId::from_value(1);
    coherence::ByteWriter body;
    coherence::encode_hello_response(body, response);
    coherence::FrameHeader header = hello.header;
    header.type = coherence::MessageType::HelloAck;
    (void)coherence::write_frame(socket, header, body.span());
  }
  static void answer(coherence::Socket& socket, const coherence::Frame& request,
                     std::uint64_t correlation) {
    coherence::ByteWriter body;
    coherence::encode_response_envelope(
        body, coherence::ResponseEnvelope{coherence::StatusCode::Ok, "ok", ""});
    coherence::FrameHeader header = request.header;
    header.type = coherence::MessageType::Response;
    header.correlation = correlation;
    (void)coherence::write_frame(socket, header, body.span());
  }
};

coherence::AgentOptions agent_options(const Serving& serving, const std::string& name) {
  coherence::AgentOptions options;
  options.client = serving.client(name);
  options.domain_name = "proof";
  options.object_name = "shared";
  options.object_length = 4096;
  return options;
}

coherence::RegionSpec region_spec(const std::string& name) {
  coherence::RegionSpec spec;
  spec.name = name;
  spec.length = 4096;
  spec.seed = 5;
  return spec;
}

}  // namespace

CF_TEST(a_port_that_is_in_use_is_not_shared) {
  coherence::initialize_networking();
  auto first = coherence::Listener::bind("127.0.0.1", 0);
  CF_REQUIRE(first.has_value());
  CF_EXPECT(!coherence::Listener::bind("127.0.0.1", first.value().port()).has_value());
}

CF_TEST(a_coordinator_without_a_port_leaves_the_durable_state_alone) {
  const std::filesystem::path state = std::filesystem::current_path() / "protocol-scratch";
  std::error_code ec;
  std::filesystem::remove_all(state, ec);
  Serving first;
  CF_REQUIRE(first.started);
  coherence::CoordinatorOptions options;
  options.port = first.coordinator.port();
  options.state_directory = state;
  {
    coherence::Coordinator second{options};
    CF_EXPECT(!second.start().ok());
  }
  CF_EXPECT(!std::filesystem::exists(state));
  std::filesystem::remove_all(state, ec);
}

CF_TEST(an_undeclared_value_in_a_request_is_refused) {
  Serving serving;
  coherence::ControlClient client;
  CF_REQUIRE(client.connect_and_handshake(serving.client("p")).ok());
  coherence::CoherencePolicy policy = coherence::strict_policy("p");
  policy.consistency = static_cast<coherence::ConsistencyModel>(200);
  coherence::ByteWriter body;
  body.strong_id(serving.coordinator.domain());
  body.text("object");
  body.u64(64);
  coherence::encode_policy(body, policy);
  const auto reply = client.request(coherence::MessageType::RegisterObject, body.span());
  CF_REQUIRE(reply.has_value());
  CF_EXPECT(reply.value().envelope.code != coherence::StatusCode::Ok);
}

CF_TEST(bytes_behind_a_request_are_refused) {
  Serving serving;
  coherence::ControlClient client;
  CF_REQUIRE(client.connect_and_handshake(serving.client("p")).ok());
  coherence::ByteWriter body;
  body.text("extra");
  body.u64(7);
  const auto reply = client.request(coherence::MessageType::CreateDomain, body.span());
  CF_REQUIRE(reply.has_value());
  CF_EXPECT(reply.value().envelope.code != coherence::StatusCode::Ok);
  CF_EXPECT_EQ_U(serving.coordinator.engine().snapshot().value().domains.size(), 1u);
}

CF_TEST(an_answer_above_the_frame_bound_does_not_cost_the_session) {
  coherence::CoordinatorOptions options;
  options.frames.max_body_bytes = 4096;
  Serving serving(options);
  for (int i = 0; i < 60; ++i) {
    CF_REQUIRE(serving.coordinator.engine()
                   .register_object(serving.coordinator.domain(), "object-" + std::to_string(i),
                                    64, coherence::strict_policy("p"))
                   .has_value());
  }
  coherence::ControlClient client;
  coherence::ClientOptions connection = serving.client("p");
  connection.frames.max_body_bytes = 4096;
  CF_REQUIRE(client.connect_and_handshake(connection).ok());
  const auto reply = client.request(coherence::MessageType::ListObjects, {});
  CF_REQUIRE(reply.has_value());
  CF_EXPECT(reply.value().envelope.code != coherence::StatusCode::Ok);
  CF_EXPECT(answers(client));
}

CF_TEST(a_superseded_process_cannot_take_the_session_of_its_successor) {
  Serving serving;
  const auto old_boot = coherence::generate_participant_boot_id();
  coherence::ControlClient first;
  CF_REQUIRE(first.connect_and_handshake(serving.client("p", old_boot)).ok());
  coherence::ControlClient successor;
  CF_REQUIRE(successor.connect_and_handshake(serving.client("p")).ok());
  coherence::ControlClient returned;
  CF_EXPECT(!returned.connect_and_handshake(serving.client("p", old_boot)).ok());
  CF_EXPECT(answers(successor));
  const auto live = serving.coordinator.engine().find_participant("p").value();
  CF_EXPECT(live.boot != old_boot);
  CF_EXPECT(live.lifecycle == coherence::ParticipantLifecycle::Active);
}

CF_TEST(a_participant_reconnects_at_the_session_bound) {
  coherence::CoordinatorOptions options;
  options.max_sessions = 1;
  Serving serving(options);
  const auto boot = coherence::generate_participant_boot_id();
  coherence::ControlClient first;
  CF_REQUIRE(first.connect_and_handshake(serving.client("p", boot)).ok());
  coherence::ControlClient second;
  CF_EXPECT(second.connect_and_handshake(serving.client("p", boot)).ok());
  CF_EXPECT(answers(second));
  CF_EXPECT_EQ_U(serving.coordinator.active_sessions(), 1u);
}

CF_TEST(hellos_that_arrive_together_leave_one_live_session) {
  Serving serving;
  const auto boot = coherence::generate_participant_boot_id();
  for (int round = 0; round < 20; ++round) {
    std::vector<std::unique_ptr<coherence::ControlClient>> clients;
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) clients.push_back(std::make_unique<coherence::ControlClient>());
    for (auto& client : clients) {
      threads.emplace_back([&serving, &boot, peer = client.get()] {
        (void)peer->connect_and_handshake(serving.client("p", boot));
      });
    }
    for (std::thread& thread : threads) thread.join();
    CF_REQUIRE(serving.coordinator.active_sessions() == 1);
    int live = 0;
    for (auto& client : clients) live += answers(*client) ? 1 : 0;
    CF_REQUIRE(live == 1);
    CF_REQUIRE(serving.coordinator.engine().find_participant("p").value().lifecycle ==
               coherence::ParticipantLifecycle::Active);
  }
}

CF_TEST(a_client_never_reads_the_answer_to_an_earlier_request) {
  const Scripted peer([](coherence::Socket& socket, const coherence::Frame& hello) {
    Scripted::acknowledge(socket, hello, hello.header.correlation);
    coherence::Frame request;
    if (!coherence::read_frame(socket, coherence::FrameLimits{}, request).ok()) return;
    Scripted::answer(socket, request, request.header.correlation + 1);
    Scripted::answer(socket, request, request.header.correlation + 1);
    // Held open until the client gives the connection up.
    (void)coherence::read_frame(socket, coherence::FrameLimits{}, request);
  });
  coherence::ClientOptions options;
  options.port = peer.listener.port();
  options.participant_name = "p";
  options.boot = coherence::generate_participant_boot_id();
  coherence::ControlClient client;
  CF_REQUIRE(client.connect_and_handshake(options).ok());
  CF_EXPECT(!client.ping(1).has_value());
  // The second answer in the stream carries the correlation of this request,
  // although nothing was read of it when it was written.
  CF_EXPECT(!client.ping(2).has_value());
}

CF_TEST(an_acknowledgement_of_another_hello_opens_no_session) {
  const Scripted peer([](coherence::Socket& socket, const coherence::Frame& hello) {
    Scripted::acknowledge(socket, hello, hello.header.correlation + 1);
  });
  coherence::ClientOptions options;
  options.port = peer.listener.port();
  options.participant_name = "p";
  options.boot = coherence::generate_participant_boot_id();
  coherence::ControlClient client;
  CF_EXPECT(!client.connect_and_handshake(options).ok());
}

CF_TEST(an_agent_finds_its_domain_by_its_whole_name) {
  coherence::CoordinatorOptions options;
  options.domain_name = "proof-2";
  Serving serving(options);
  coherence::Agent agent;
  CF_REQUIRE(agent.configure(agent_options(serving, "a")).ok());
  CF_REQUIRE(agent.join().ok());
  const auto object = serving.coordinator.engine().get_object(agent.object()).value();
  CF_EXPECT(object.domain != serving.coordinator.domain());
}

CF_TEST(an_agent_never_takes_the_object_of_another_domain) {
  Serving serving;
  coherence::CoherenceEngine& engine = serving.coordinator.engine();
  const auto other = engine.create_domain("elsewhere").value();
  const auto foreign =
      engine.register_object(other.id, "shared", 4096, coherence::strict_policy("p")).value();
  coherence::Agent agent;
  CF_REQUIRE(agent.configure(agent_options(serving, "a")).ok());
  CF_REQUIRE(agent.join().ok());
  CF_EXPECT(agent.object() != foreign.id);
}

CF_TEST(two_agents_can_both_bring_synthetic_regions) {
  Serving serving;
  coherence::Agent first;
  coherence::Agent second;
  for (coherence::Agent* agent : {&first, &second}) {
    const std::string name = agent == &first ? "a" : "b";
    coherence::AgentOptions options = agent_options(serving, name);
    coherence::RegionSpec spec = region_spec(name);
    spec.backing = coherence::adapters::RegionBacking::Synthetic;
    options.regions.push_back(spec);
    CF_REQUIRE(agent->configure(options).ok());
    CF_EXPECT(agent->join().ok());
  }
}

CF_TEST(a_refused_publication_leaves_the_staged_version_in_place) {
  Serving serving;
  const std::string segment =
      "cf-staged-" + std::to_string(coherence::generate_request_id().value());
  auto staged = coherence::adapters::SharedSegment::open(segment, 4096, true);
  CF_REQUIRE(staged.has_value());
  coherence::AgentOptions options = agent_options(serving, "a");
  options.regions.push_back(region_spec("a"));
  options.staging_segment = segment;
  options.staging_length = 4096;
  coherence::Agent agent;
  CF_REQUIRE(agent.configure(options).ok());
  CF_REQUIRE(agent.join().ok());
  std::vector<std::string> sink;
  CF_REQUIRE(agent.execute("revalidate a", sink).ok());
  CF_REQUIRE(agent.execute("write a", sink).ok());
  CF_REQUIRE(agent.execute("publish a 0", sink).ok());
  CF_REQUIRE(agent.authoritative_version().defined());
  const std::vector<std::byte> published(staged.value().data(), staged.value().data() + 4096);
  // Changed without being marked dirty, so the coordinator refuses to publish it.
  CF_REQUIRE(agent.execute("poke a 0 171", sink).ok());
  (void)agent.execute("publish a", sink);
  CF_REQUIRE(agent.authoritative_version() == coherence::VersionId::from_value(1));
  const std::vector<std::byte> after(staged.value().data(), staged.value().data() + 4096);
  CF_EXPECT(after == published);
}

CF_TEST(an_agent_reports_the_reason_the_coordinator_gave) {
  Serving serving;
  coherence::AgentOptions options = agent_options(serving, "a");
  options.regions.push_back(region_spec("a"));
  coherence::Agent agent;
  CF_REQUIRE(agent.configure(options).ok());
  CF_REQUIRE(agent.join().ok());
  coherence::CoherenceEngine& engine = serving.coordinator.engine();
  CF_REQUIRE(engine
                 .fence_participant(agent.client().participant(), engine.epoch(), "by the operator")
                 .has_value());
  std::vector<std::string> sink;
  CF_EXPECT(agent.execute("write a", sink).code() == coherence::StatusCode::Fenced);
}

CF_TEST_MAIN()

