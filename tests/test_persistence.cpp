// Coherence Fabric -- Apache License 2.0 -- Copyright 2026 Summon Software Labs.
//
// Durable state coverage: framing integrity, corruption and truncation
// rejection, atomic replacement, real process exit followed by reload, and
// conservative recovery of in-flight publications.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "coherence/engine.hpp"
#include "coherence/persistence.hpp"
#include "coherence/platform_file.hpp"
#include "contract_support.hpp"
#include "process_util.hpp"
#include "test_framework.hpp"

namespace {

std::filesystem::path scratch(const std::string& name) {
  const std::filesystem::path base = std::filesystem::current_path() / "persistence-scratch" / name;
  std::error_code ec;
  std::filesystem::remove_all(base, ec);
  std::filesystem::create_directories(base, ec);
  return base;
}

std::vector<std::byte> read_file_bytes(const std::filesystem::path& path) {
  auto read = coherence::read_entire_file(path, 1ull << 30);
  if (read.has_value()) return read.value().bytes;
  std::printf("MARK read_file_bytes failed path=%s status=%s\n", path.string().c_str(),
              read.status().to_string().c_str());
  std::fflush(stdout);
  return std::vector<std::byte>{};
}

void write_file_bytes(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
  (void)coherence::atomic_replace_file(path, coherence::ByteSpan(bytes));
}

coherence::DurableImage sample_image() {
  coherence::DurableImage image;
  image.sequence = 12;
  image.epoch = coherence::CoordinatorEpoch::from_value(3);

  coherence::CoherencePolicy policy = coherence::strict_policy("durable-policy");
  policy.id = coherence::PolicyId::from_value(1);
  policy.generation = coherence::PolicyGeneration::from_value(1);
  image.policies.emplace(policy.id, policy);

  coherence::DomainRecord domain;
  domain.id = coherence::CoherenceDomainId::from_value(1);
  domain.name = "durable";
  domain.generation = 1;
  domain.lifecycle = coherence::DomainLifecycle::Active;
  domain.created_epoch = image.epoch;
  domain.current_epoch = image.epoch;
  image.domains.emplace(domain.id, domain);

  coherence::ParticipantRecord participant;
  participant.id = coherence::ParticipantId::from_value(1);
  participant.name = "writer";
  participant.boot = coherence::ParticipantBootId::from_value(coherence::UInt128{4, 4});
  participant.lifecycle = coherence::ParticipantLifecycle::Active;
  participant.admitted_epoch = image.epoch;
  participant.last_epoch = image.epoch;
  participant.region_count = 1;
  image.participants.emplace(participant.id, participant);

  coherence::ObjectRecord object;
  object.id = coherence::ObjectId::from_value(1);
  object.generation = coherence::ObjectGeneration::from_value(1);
  object.domain = domain.id;
  object.name = "object";
  object.length = 4096;
  object.policy = policy.id;
  object.policy_generation = policy.generation;
  object.lifecycle = coherence::ObjectLifecycle::Active;
  object.ownership_generation = coherence::OwnershipGeneration::from_value(2);
  object.authoritative_version = coherence::VersionId::from_value(1);
  object.published_version = coherence::VersionId::from_value(1);
  object.publication = coherence::PublicationId::from_value(1);
  object.publication_state = coherence::PublicationState::Committed;
  object.replicas.push_back(coherence::RegionId::from_value(1));
  image.objects.emplace(object.id, object);

  coherence::RegionRecord region;
  region.id = coherence::RegionId::from_value(1);
  region.generation = coherence::RegionGeneration::from_value(1);
  region.replica = coherence::ReplicaId::from_value(1);
  region.replica_generation = coherence::ReplicaGeneration::from_value(1);
  region.domain = domain.id;
  region.object = object.id;
  region.object_generation = object.generation;
  region.participant = participant.id;
  region.boot = participant.boot;
  region.memory_domain = coherence::MemoryDomain::HostPageable;
  region.evidence_class = coherence::EvidenceClass::Real;
  region.name = "replica";
  region.offset = 0;
  region.length = 4096;
  region.lifecycle = coherence::RegionLifecycle::Active;
  region.state = coherence::CoherenceState::Current;
  region.version = coherence::VersionId::from_value(1);
  region.ownership_generation = object.ownership_generation;
  image.regions.emplace(region.id, region);
  return image;
}

coherence::Status write_sample_state(const std::filesystem::path& directory) {
  // One store, one handle: a second handle for the same journal in the same
  // process is a sharing violation and is refused by design.
  coherence::CoherenceEngine engine;
  auto attached = engine.attach_store(
      std::make_shared<coherence::FileDurableStore>(directory));
  if (!attached.has_value()) return attached.status();
  auto domain = engine.create_domain("durable");
  if (!domain.has_value()) return domain.status();
  auto object = engine.register_object(domain.value().id, "object", 4096,
                                       coherence::strict_policy("p"));
  if (!object.has_value()) return object.status();
  auto participant = engine.register_participant("writer",
                                                 coherence::generate_participant_boot_id(),
                                                 engine.epoch(), "node");
  if (!participant.has_value()) return participant.status();
  coherence::RegionRegistration registration;
  registration.context.epoch = engine.epoch();
  registration.context.participant = participant.value().id;
  registration.context.boot = participant.value().boot;
  registration.context.object = object.value().id;
  registration.context.object_generation = object.value().generation;
  registration.context.policy_generation = object.value().policy_generation;
  registration.domain = domain.value().id;
  registration.name = "replica";
  registration.memory_domain = coherence::MemoryDomain::HostPageable;
  registration.evidence_class = coherence::EvidenceClass::Real;
  registration.offset = 0;
  registration.length = 4096;
  auto region = engine.register_region(registration);
  if (!region.has_value()) return region.status();
  coherence::RevalidateRequest revalidate;
  revalidate.context = registration.context;
  revalidate.region = region.value().id;
  revalidate.region_generation = region.value().generation;
  revalidate.observed_version = coherence::VersionId::from_value(1);
  revalidate.content.length = 4096;
  revalidate.content.defined = true;
  revalidate.content.crc32c = 0x1234;
  if (!engine.revalidate_region(revalidate).has_value()) {
    return coherence::Status(coherence::StatusCode::InternalError, "revalidation failed");
  }
  coherence::WriteRequest write;
  write.context = registration.context;
  write.region = region.value().id;
  write.region_generation = region.value().generation;
  auto grant = engine.acquire_write(write);
  if (!grant.has_value()) return grant.status();
  coherence::PublishRequest publish;
  publish.context = registration.context;
  publish.ownership_generation = grant.value().context.ownership_generation;
  publish.region = region.value().id;
  publish.region_generation = region.value().generation;
  publish.expected_base_version = coherence::VersionId::nil();
  publish.allow_without_dirty = true;
  publish.content = revalidate.content;
  auto receipt = engine.publish(publish);
  if (!receipt.has_value()) return receipt.status();
  (void)engine.flush_durable();
  return coherence::Status::success();
}

} // namespace

CF_TEST(durable_store_round_trips_through_files) {
  context.phase("SETUP");
  const std::filesystem::path directory = scratch("round-trip");
  coherence::FileDurableStore store(directory);
  coherence::DurableImage empty;
  auto opened = store.open(empty);
  CF_REQUIRE(opened.has_value());
  CF_EXPECT(!opened.value().snapshot_loaded);

  coherence::DurableImage image = sample_image();
  {
    coherence::JournalEntry entry;
    entry.kind = coherence::JournalEntryKind::UpsertObject;
    entry.object = image.objects.at(coherence::ObjectId::from_value(1));
    CF_REQUIRE(store.append(entry).ok());
    entry.kind = coherence::JournalEntryKind::UpsertRegion;
    entry.region = image.regions.at(coherence::RegionId::from_value(1));
    CF_REQUIRE(store.append(entry).ok());
    entry.kind = coherence::JournalEntryKind::UpsertDomain;
    entry.domain = image.domains.at(coherence::CoherenceDomainId::from_value(1));
    CF_REQUIRE(store.append(entry).ok());
    entry.kind = coherence::JournalEntryKind::UpsertParticipant;
    entry.participant = image.participants.at(coherence::ParticipantId::from_value(1));
    CF_REQUIRE(store.append(entry).ok());
    entry.kind = coherence::JournalEntryKind::UpsertPolicy;
    entry.policy = image.policies.at(coherence::PolicyId::from_value(1));
    CF_REQUIRE(store.append(entry).ok());
  }
  CF_REQUIRE(store.compact(image).ok());
  CF_REQUIRE(store.close().ok());

  context.phase("RELOAD");
  coherence::FileDurableStore reopened(directory);
  coherence::DurableImage loaded;
  auto reloaded = reopened.open(loaded);
  CF_REQUIRE(reloaded.has_value());
  CF_EXPECT(reloaded.value().snapshot_loaded);
  CF_EXPECT_EQ_U(static_cast<std::uint64_t>(loaded.objects.size()), 1u);
  CF_EXPECT_EQ_U(static_cast<std::uint64_t>(loaded.regions.size()), 1u);
  CF_EXPECT(loaded.epoch == image.epoch);
  CF_REQUIRE(reopened.close().ok());

  // Atomic replacement leaves no temporary files behind.
  int entries = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    (void)entry;
    ++entries;
  }
  CF_EXPECT_EQ_U(static_cast<std::uint64_t>(entries), 2u);
}

CF_TEST(snapshot_corruption_and_truncation_are_rejected) {
  context.phase("SETUP");
  const std::filesystem::path directory = scratch("corruption");
  const std::vector<std::byte> good = coherence::encode_snapshot(sample_image());
  coherence::FileDurableStore store(directory);
  coherence::DurableImage ignored;
  CF_REQUIRE(store.open(ignored).has_value());

  context.phase("CORRUPT");
  for (std::size_t index = 0; index < good.size(); index += 5) {
    std::vector<std::byte> damaged = good;
    damaged[index] =
        static_cast<std::byte>(std::to_integer<std::uint8_t>(damaged[index]) ^ 0x5Au);
    write_file_bytes(store.snapshot_path(), damaged);
    coherence::FileDurableStore probe(directory);
    coherence::DurableImage image;
    const auto opened = probe.open(image);
    CF_EXPECT(!opened.has_value());
    if (opened.has_value()) (void)probe.close();
  }

  context.phase("TRUNCATE");
  for (std::size_t length = 1; length < good.size(); length += 11) {
    std::vector<std::byte> shortened(good.begin(),
                                     good.begin() + static_cast<std::ptrdiff_t>(length));
    write_file_bytes(store.snapshot_path(), shortened);
    coherence::FileDurableStore probe(directory);
    coherence::DurableImage image;
    CF_EXPECT(!probe.open(image).has_value());
  }

  context.phase("TRAILING");
  std::vector<std::byte> extended = good;
  extended.push_back(std::byte{0x7F});
  write_file_bytes(store.snapshot_path(), extended);
  coherence::FileDurableStore probe(directory);
  coherence::DurableImage image;
  const auto opened = probe.open(image);
  CF_EXPECT(!opened.has_value());
  CF_REQUIRE(!opened.has_value());
  CF_EXPECT(opened.status().code() == coherence::StatusCode::TrailingGarbage);

  // A snapshot larger than the configured bound is refused rather than read.
  coherence::StoreLimits limits;
  limits.max_snapshot_bytes = 64;
  CF_EXPECT(!coherence::decode_snapshot(coherence::ByteSpan(good), limits, image).ok());
}

CF_TEST(journal_replay_stops_at_the_first_damaged_record) {
  context.phase("SETUP");
  const std::filesystem::path directory = scratch("journal");
  coherence::FileDurableStore store(directory);
  coherence::DurableImage image;
  CF_REQUIRE(store.open(image).has_value());
  coherence::JournalEntry first;
  first.kind = coherence::JournalEntryKind::UpsertDomain;
  first.domain = sample_image().domains.at(coherence::CoherenceDomainId::from_value(1));
  CF_REQUIRE(store.append(first).ok());
  coherence::JournalEntry second;
  second.kind = coherence::JournalEntryKind::UpsertObject;
  second.object = sample_image().objects.at(coherence::ObjectId::from_value(1));
  CF_REQUIRE(store.append(second).ok());
  coherence::JournalEntry third;
  third.kind = coherence::JournalEntryKind::UpsertRegion;
  third.region = sample_image().regions.at(coherence::RegionId::from_value(1));
  CF_REQUIRE(store.append(third).ok());
  // The journal handle is closed before the file is read from outside the
  // store, which is also the ordering the store itself uses before it rotates
  // the journal.
  CF_REQUIRE(store.close().ok());
  const std::vector<std::byte> journal = read_file_bytes(store.journal_path());
  context.mark("journal bytes=" + std::to_string(journal.size()));
  CF_REQUIRE(!journal.empty());

  context.phase("TRUNCATE_TAIL");
  // A partial final record must not be applied, but earlier records must be.
  std::vector<std::byte> partial(journal.begin(), journal.end() - 3);
  write_file_bytes(store.journal_path(), partial);
  coherence::FileDurableStore probe(directory);
  coherence::DurableImage loaded;
  const auto opened = probe.open(loaded);
  CF_REQUIRE(opened.has_value());
  CF_EXPECT_EQ_U(opened.value().journal_records_replayed, 2u);
  CF_EXPECT_EQ_U(opened.value().corrupt_records, 1u);
  CF_EXPECT_EQ_U(static_cast<std::uint64_t>(loaded.regions.size()), 0u);
  CF_REQUIRE(probe.close().ok());

  context.phase("CORRUPT_BODY");
  std::vector<std::byte> damaged = journal;
  damaged[damaged.size() - 1] =
      static_cast<std::byte>(std::to_integer<std::uint8_t>(damaged.back()) ^ 0xFFu);
  write_file_bytes(store.journal_path(), damaged);
  coherence::FileDurableStore second_probe(directory);
  coherence::DurableImage second_image;
  const auto second_opened = second_probe.open(second_image);
  CF_REQUIRE(second_opened.has_value());
  CF_EXPECT_EQ_U(second_opened.value().journal_records_replayed, 2u);
  CF_EXPECT_EQ_U(second_opened.value().corrupt_records, 1u);
  CF_REQUIRE(second_probe.close().ok());
}

CF_TEST(a_real_process_exit_then_reload_recovers_conservatively) {
  context.phase("SETUP");
  const std::filesystem::path directory = scratch("process-exit");
  const std::filesystem::path executable = cfproc::executable_path("cf_test_persistence");
  context.mark("executable=" + executable.string());
  CF_REQUIRE(std::filesystem::exists(executable));

  context.phase("CHILD");
  std::vector<std::string> transcript;
  const int code = cfproc::run_to_completion(executable, {"--write-and-exit", directory.string()},
                                             &transcript);
  CF_EXPECT_EQ_U(static_cast<std::uint64_t>(code < 0 ? 1u : 0u), 0u);
  if (code != 0) {
    for (const std::string& line : transcript) context.mark(line);
  }
  CF_REQUIRE(code == 0);

  context.phase("RECOVER");
  coherence::CoherenceEngine engine;
  auto store = std::make_shared<coherence::FileDurableStore>(directory);
  const auto recovered = engine.attach_store(store);
  CF_REQUIRE(recovered.has_value());
  CF_EXPECT(recovered.value().performed);
  CF_EXPECT(recovered.value().new_epoch.value() > recovered.value().previous_epoch.value());
  CF_EXPECT(recovered.value().objects_restored >= 1);
  CF_EXPECT(recovered.value().regions_restored >= 1);
  CF_EXPECT(recovered.value().regions_downgraded >= 1);

  const auto snapshot = engine.snapshot(coherence::SnapshotOptions{});
  CF_REQUIRE(snapshot.has_value());
  CF_REQUIRE(!snapshot.value().objects.empty());
  for (const coherence::ObjectRecord& object : snapshot.value().objects) {
    // Dynamic authority must not survive the restart.
    CF_EXPECT(!object.writer.defined());
    CF_EXPECT(object.authority == coherence::AuthorityMode::RevalidationRequired ||
              object.authority == coherence::AuthorityMode::None);
    CF_EXPECT(object.reads.empty());
  }
  for (const coherence::RegionRecord& region : snapshot.value().regions) {
    CF_EXPECT(region.state == coherence::CoherenceState::RevalidationRequired);
    CF_EXPECT(region.state != coherence::CoherenceState::Current);
    // The evidence attached after recovery is provenance, not proof.
    CF_EXPECT(region.evidence.defined());
  }
  // The published version itself is durable metadata and is restored.
  CF_EXPECT(snapshot.value().objects.front().authoritative_version.defined());
  CF_EXPECT(engine.audit().clean);
}

CF_TEST(a_durable_pending_publication_is_completed_under_its_own_identity) {
  context.phase("SETUP");
  coherence::DurableImage image = sample_image();
  const coherence::ObjectId object_id = coherence::ObjectId::from_value(1);
  const coherence::PublicationId publication = coherence::PublicationId::from_value(77);
  const coherence::VersionId pending_version = coherence::VersionId::from_value(2);
  const coherence::RequestId request = coherence::RequestId::from_value(0xABCDEF);
  coherence::ObjectRecord& object = image.objects.at(object_id);
  object.publication_state = coherence::PublicationState::PendingDurable;
  object.pending_publication = publication;
  object.pending_version = pending_version;
  object.has_unpublished_dirty = true;
  object.dirty_condition = coherence::DirtyCondition::DirtyUnpublished;
  object.writer = coherence::ParticipantId::from_value(1);
  object.writer_boot = coherence::ParticipantBootId::from_value(coherence::UInt128{4, 4});

  coherence::PendingPublication pending;
  pending.id = publication;
  pending.object = object_id;
  pending.object_generation = object.generation;
  pending.version = pending_version;
  pending.prior_version = coherence::VersionId::from_value(1);
  pending.ownership_generation = object.ownership_generation;
  pending.epoch = image.epoch;
  pending.writer = object.writer;
  pending.writer_boot = object.writer_boot;
  pending.request = request;
  pending.content.length = 4096;
  pending.content.defined = true;
  pending.content.crc32c = 0x99;
  pending.sequence = coherence::OperationSequence::from_value(5);
  image.pending_publications.emplace(publication, pending);

  auto store = std::make_shared<coherence::MemoryDurableStore>();
  store->set_snapshot_bytes(coherence::encode_snapshot(image));

  context.phase("RECOVER");
  coherence::CoherenceEngine engine;
  const auto recovered = engine.attach_store(store);
  CF_REQUIRE(recovered.has_value());
  CF_EXPECT_EQ_U(recovered.value().publications_completed, 1u);
  const auto restored = engine.get_object(object_id);
  CF_REQUIRE(restored.has_value());
  // Recovery converges on the exact publication identity that was durably
  // recorded rather than inventing a second version.
  CF_EXPECT(restored.value().authoritative_version == pending_version);
  CF_EXPECT(restored.value().publication == publication);
  CF_EXPECT(restored.value().publication_state == coherence::PublicationState::Committed);
  CF_EXPECT(restored.value().has_unpublished_dirty == false);
  CF_EXPECT(engine.audit().clean);
}

CF_TEST(a_conservative_recovery_policy_refuses_to_complete_a_pending_publication) {
  context.phase("SETUP");
  coherence::DurableImage image = sample_image();
  coherence::CoherencePolicy conservative = coherence::strict_policy("conservative");
  conservative.recovery_policy = coherence::RecoveryPolicy::Conservative;
  conservative.id = coherence::PolicyId::from_value(1);
  conservative.generation = coherence::PolicyGeneration::from_value(1);
  image.policies.at(coherence::PolicyId::from_value(1)) = conservative;
  const coherence::ObjectId object_id = coherence::ObjectId::from_value(1);
  const coherence::PublicationId publication = coherence::PublicationId::from_value(88);
  coherence::ObjectRecord& object = image.objects.at(object_id);
  object.publication_state = coherence::PublicationState::PendingDurable;
  object.pending_publication = publication;
  object.pending_version = coherence::VersionId::from_value(9);
  coherence::PendingPublication pending;
  pending.id = publication;
  pending.object = object_id;
  pending.version = coherence::VersionId::from_value(9);
  pending.prior_version = coherence::VersionId::from_value(1);
  pending.ownership_generation = object.ownership_generation;
  pending.epoch = image.epoch;
  pending.writer = coherence::ParticipantId::from_value(1);
  pending.writer_boot = coherence::ParticipantBootId::from_value(coherence::UInt128{4, 4});
  image.pending_publications.emplace(publication, pending);

  auto store = std::make_shared<coherence::MemoryDurableStore>();
  store->set_snapshot_bytes(coherence::encode_snapshot(image));
  coherence::CoherenceEngine engine;
  const auto recovered = engine.attach_store(store);
  CF_REQUIRE(recovered.has_value());
  CF_EXPECT_EQ_U(recovered.value().publications_requiring_operator, 1u);
  CF_EXPECT_EQ_U(recovered.value().publications_completed, 0u);
  const auto restored = engine.get_object(object_id);
  CF_REQUIRE(restored.has_value());
  CF_EXPECT(restored.value().authoritative_version == coherence::VersionId::from_value(1));
  CF_EXPECT(restored.value().publication_state == coherence::PublicationState::RecoveryRequired);
  CF_EXPECT(restored.value().lifecycle == coherence::ObjectLifecycle::RecoveryRequired);
  CF_EXPECT_AUDIT_CLEAN(engine.audit());
}

CF_TEST(a_failed_durable_append_never_publishes_a_version) {
  context.phase("SETUP");
  coherence::EngineConfig config;
  config.enable_durability = true;
  coherence::CoherenceEngine engine(config);
  auto store = std::make_shared<coherence::MemoryDurableStore>();
  CF_REQUIRE(engine.attach_store(store).has_value());
  const auto domain = engine.create_domain("fail");
  const auto object = engine.register_object(domain.value().id, "o", 4096,
                                            coherence::strict_policy("p"));
  const auto participant = engine.register_participant(
      "p", coherence::generate_participant_boot_id(), engine.epoch(), "");
  coherence::RegionRegistration registration;
  registration.context.epoch = engine.epoch();
  registration.context.participant = participant.value().id;
  registration.context.boot = participant.value().boot;
  registration.context.object = object.value().id;
  registration.context.object_generation = object.value().generation;
  registration.context.policy_generation = object.value().policy_generation;
  registration.domain = domain.value().id;
  registration.name = "replica";
  registration.memory_domain = coherence::MemoryDomain::HostPageable;
  registration.evidence_class = coherence::EvidenceClass::Real;
  registration.offset = 0;
  registration.length = 4096;
  const auto region = engine.register_region(registration);
  CF_REQUIRE(region.has_value());
  coherence::RevalidateRequest revalidate;
  revalidate.context = registration.context;
  revalidate.region = region.value().id;
  revalidate.region_generation = region.value().generation;
  revalidate.observed_version = coherence::VersionId::from_value(1);
  revalidate.content.length = 4096;
  revalidate.content.defined = true;
  revalidate.content.crc32c = 0x55;
  CF_REQUIRE(engine.revalidate_region(revalidate).has_value());
  coherence::WriteRequest write;
  write.context = registration.context;
  write.region = region.value().id;
  write.region_generation = region.value().generation;
  const auto grant = engine.acquire_write(write);
  CF_REQUIRE(grant.has_value() && grant.value().granted);

  context.phase("INJECT");
  // Every subsequent durable append fails.
  store->fail_append_at(store->append_count() + 1);
  coherence::PublishRequest publish;
  publish.context = registration.context;
  publish.ownership_generation = grant.value().context.ownership_generation;
  publish.region = region.value().id;
  publish.region_generation = region.value().generation;
  publish.expected_base_version = coherence::VersionId::nil();
  publish.allow_without_dirty = true;
  publish.content = revalidate.content;
  const auto receipt = engine.publish(publish);
  CF_EXPECT(!receipt.has_value());
  CF_EXPECT(receipt.status().code() == coherence::StatusCode::PersistenceFailure);
  const auto object_after = engine.get_object(object.value().id);
  CF_REQUIRE(object_after.has_value());
  // No version became authoritative, and no reader can observe one.
  CF_EXPECT(!object_after.value().authoritative_version.defined());
  CF_EXPECT(object_after.value().publication_state == coherence::PublicationState::Aborted);
  CF_EXPECT(!object_after.value().pending_publication.defined());
  coherence::ReadRequest read;
  read.context = registration.context;
  const auto decision = engine.acquire_read(read);
  CF_REQUIRE(decision.has_value());
  CF_EXPECT(decision.value().outcome != coherence::ReadOutcome::ReadCurrent);
  CF_EXPECT(decision.value().reason == coherence::StatusCode::NotAuthoritative);
  // The durable store reports its own failure through the invariant auditor.
  CF_EXPECT(!engine.audit().clean);
}

// ---------------------------------------------------------------------------
// What a refused write, a crash or a damaged file leaves behind.
// ---------------------------------------------------------------------------
using cfcontract::RefusingStore;
using cfcontract::version;
using cfcontract::World;

namespace {

/// Run one operation while the store refuses to record it. It has to fail and to
/// leave the engine as it was.
template <typename Operation>
void expect_taken_back(cftest::Context& context, World& world, Operation operation) {
  const std::string before = world.state();
  world.store->writes_left = 0;
  const bool succeeded = operation();
  world.store->writes_left = UINT64_MAX;
  CF_EXPECT(!succeeded);
  const std::string after = world.state();
  if (after != before) context.mark("state changed to:\n" + after);
  CF_EXPECT(after == before);
}

World durable_world() { return World(coherence::strict_policy("p"), true); }

/// The engine a restarted coordinator has.
struct Restarted {
  std::unique_ptr<coherence::CoherenceEngine> engine =
      std::make_unique<coherence::CoherenceEngine>();
  coherence::RecoveryReport report;

  explicit Restarted(const World& world)
      : report(engine->attach_store(world.store->after_crash()).value()) {}
};

coherence::JournalEntry domain_entry(std::uint64_t id, const std::string& name) {
  coherence::JournalEntry entry;
  entry.kind = coherence::JournalEntryKind::UpsertDomain;
  entry.domain.id = coherence::CoherenceDomainId::from_value(id);
  entry.domain.name = name;
  entry.domain.generation = 1;
  return entry;
}

}  // namespace

CF_TEST(a_policy_change_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto record = world.record();
  expect_taken_back(context, world, [&] {
    return world.engine
        ->set_policy(world.object, record.generation, record.policy_generation,
                     coherence::release_acquire_policy("next"))
        .has_value();
  });
  CF_EXPECT(world.record().policy_generation == record.policy_generation);
}

CF_TEST(a_registration_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  expect_taken_back(context, world, [&] {
    return world.engine->register_region(world.registration(world.alpha, "a")).has_value();
  });
  CF_EXPECT_AUDIT_CLEAN([&] {
    (void)world.engine->create_domain("next");
    return world.engine->audit();
  }());
}

CF_TEST(a_region_retirement_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  expect_taken_back(context, world, [&] {
    return world.engine->retire_region(region.id, region.generation, world.engine->epoch()).ok();
  });
}

CF_TEST(an_object_retirement_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  CF_REQUIRE(world.establish(world.alpha, world.add(world.alpha, "a")));
  expect_taken_back(context, world, [&] {
    return world.engine
        ->retire_object(world.object, world.record().generation, world.engine->epoch())
        .ok();
  });
}

CF_TEST(a_recovery_decision_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  CF_REQUIRE(world.give_up(world.alpha).has_value());
  CF_REQUIRE(world.record().lifecycle == coherence::ObjectLifecycle::RecoveryRequired);
  expect_taken_back(context, world, [&] {
    return world.engine
        ->resolve_recovery(world.object, world.record().generation, world.engine->epoch(), "")
        .has_value();
  });
}

CF_TEST(a_write_transfer_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  const auto other = world.add(world.beta, "b");
  CF_REQUIRE(world.establish(world.alpha, region));
  const auto plan = world.begin(world.beta, other);
  CF_REQUIRE(plan.has_value());
  CF_REQUIRE(
      world.engine->complete_sync(world.completion(world.beta, other, plan.value())).has_value());
  CF_REQUIRE(world.give_up(world.alpha).has_value());
  CF_REQUIRE(world.engine->acquire_read(world.reading(world.beta, other.id)).has_value());
  CF_REQUIRE(world.engine->invalidate(world.invalidation(region)).has_value());
  expect_taken_back(context, world, [&] {
    const auto grant = world.write(world.beta, other);
    return grant.has_value() && grant.value().granted;
  });
  CF_EXPECT_EQ_U(world.record().outstanding_invalidations.size(), 1u);
}

CF_TEST(a_modification_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  expect_taken_back(context, world,
                    [&] { return world.modify(world.alpha, region).has_value(); });
}

CF_TEST(an_invalidation_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  expect_taken_back(context, world, [&] {
    return world.engine->invalidate(world.invalidation(region)).has_value();
  });
}

CF_TEST(an_acknowledgement_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  const auto pending = world.engine->invalidate(world.invalidation(region));
  CF_REQUIRE(pending.has_value());
  expect_taken_back(context, world, [&] {
    return world.engine
        ->acknowledge_invalidation(
            world.acknowledgement(world.alpha, region, pending.value().invalidation))
        .has_value();
  });
}

CF_TEST(an_observation_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  expect_taken_back(context, world,
                    [&] { return world.observe(world.alpha, region, 1, 1).has_value(); });
}

CF_TEST(a_transfer_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto source = world.add(world.alpha, "a");
  const auto target = world.add(world.beta, "b");
  CF_REQUIRE(world.establish(world.alpha, source));
  expect_taken_back(context, world,
                    [&] { return world.begin(world.beta, target).has_value(); });
  const auto plan = world.begin(world.beta, target);
  CF_REQUIRE(plan.has_value());
  expect_taken_back(context, world, [&] {
    return world.engine->complete_sync(world.completion(world.beta, target, plan.value()))
        .has_value();
  });
  expect_taken_back(context, world,
                    [&] { return world.fail(world.beta, plan.value()).has_value(); });
}

CF_TEST(a_release_that_is_not_recorded_is_taken_back) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  expect_taken_back(context, world, [&] { return world.give_up(world.alpha).has_value(); });
}

CF_TEST(a_publication_reported_as_committed_survives_a_crash_before_its_marker) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  // Only the pending record is written. The process ends before the marker.
  world.store->writes_left = 1;
  const auto receipt = world.engine->publish(world.publication(world.alpha, region, 2));
  CF_REQUIRE(receipt.has_value());
  CF_REQUIRE(receipt.value().state == coherence::PublicationState::Committed);
  CF_REQUIRE(receipt.value().durable);
  const Restarted after(world);
  const auto object = after.engine->get_object(world.object).value();
  CF_EXPECT(object.authoritative_version == receipt.value().version);
  CF_EXPECT(object.publication == receipt.value().publication);
  CF_EXPECT_EQ_U(after.report.publications_completed, 1u);
  CF_EXPECT_AUDIT_CLEAN(after.engine->audit());
}

CF_TEST(a_publication_from_before_a_change_of_ownership_is_not_completed) {
  coherence::DurableImage image = sample_image();
  coherence::ObjectRecord& object = image.objects.at(coherence::ObjectId::from_value(1));
  coherence::PendingPublication pending;
  pending.id = coherence::PublicationId::from_value(77);
  pending.object = object.id;
  pending.object_generation = object.generation;
  pending.version = version(2);
  pending.prior_version = version(1);
  pending.ownership_generation = object.ownership_generation;
  pending.writer = coherence::ParticipantId::from_value(1);
  image.pending_publications.emplace(pending.id, pending);
  object.publication_state = coherence::PublicationState::PendingDurable;
  object.pending_publication = pending.id;
  object.pending_version = pending.version;
  // The writer was fenced after its record had been written. The engine reported
  // that publication as aborted.
  object.ownership_generation = object.ownership_generation.next();
  auto store = std::make_shared<coherence::MemoryDurableStore>();
  store->set_snapshot_bytes(coherence::encode_snapshot(image));
  coherence::CoherenceEngine engine;
  CF_REQUIRE(engine.attach_store(store).has_value());
  const auto restored = engine.get_object(object.id).value();
  CF_EXPECT(restored.authoritative_version == version(1));
  CF_EXPECT(!restored.pending_publication.defined());
}

CF_TEST(a_modification_lost_in_a_crash_is_reported_and_can_be_resolved) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  const Restarted after(world);
  const auto object = after.engine->get_object(world.object).value();
  CF_EXPECT(object.dirty_condition == coherence::DirtyCondition::DirtyUnknown);
  CF_EXPECT(object.lifecycle == coherence::ObjectLifecycle::RecoveryRequired);
  CF_EXPECT(after.engine->get_region(region.id).value().dirty !=
            coherence::DirtyCondition::DirtyUnpublished);
  (void)after.engine->resolve_recovery(world.object, object.generation, after.engine->epoch(), "");
  CF_REQUIRE(after.engine
                 ->register_participant("alpha", world.alpha.boot, after.engine->epoch(), "")
                 .has_value());
  coherence::RevalidateRequest observed;
  observed.context = world.context(world.alpha);
  observed.context.epoch = after.engine->epoch();
  observed.region = region.id;
  observed.region_generation = region.generation;
  observed.observed_version = version(1);
  observed.content = cfcontract::content(1);
  CF_EXPECT(after.engine->revalidate_region(observed).has_value());
}

CF_TEST(a_publication_identity_is_never_used_twice) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  const auto published = world.record().publication;
  auto second = std::make_unique<coherence::CoherenceEngine>();
  CF_REQUIRE(second->attach_store(world.store->after_crash()).has_value());
  world.engine = std::move(second);
  world.alpha = world.join("alpha", world.alpha.boot);
  CF_REQUIRE(world.observe(world.alpha, region, 1, 1).has_value());
  CF_REQUIRE(world.write(world.alpha, region).value().may_mutate_now);
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  const auto receipt = world.engine->publish(world.publication(world.alpha, region, 2));
  CF_REQUIRE(receipt.has_value());
  CF_REQUIRE(receipt.value().state == coherence::PublicationState::Committed);
  CF_EXPECT(receipt.value().publication > published);
}

CF_TEST(an_epoch_that_cannot_be_recorded_is_not_served) {
  auto store = std::make_shared<RefusingStore>();
  store->writes_left = 0;
  coherence::CoherenceEngine engine;
  CF_EXPECT(!engine.attach_store(store).has_value());
}

CF_TEST(recovery_names_every_record_it_ignores) {
  class MismatchedStore final : public coherence::DurableStore {
   public:
    coherence::Result<coherence::LoadReport> open(coherence::DurableImage& image) override {
      image = sample_image();
      coherence::RegionRecord region = image.regions.begin()->second;
      image.regions.emplace(coherence::RegionId::from_value(99), region);
      return coherence::Result<coherence::LoadReport>::success(coherence::LoadReport{});
    }
    coherence::Status append(const coherence::JournalEntry&) override {
      return coherence::Status::success();
    }
    coherence::Status compact(const coherence::DurableImage&) override {
      return coherence::Status::success();
    }
    [[nodiscard]] std::uint64_t journal_bytes() const override { return 0; }
    [[nodiscard]] std::string describe() const override { return "mismatched"; }
    [[nodiscard]] const coherence::StoreLimits& limits() const noexcept override { return limits_; }

   private:
    coherence::StoreLimits limits_;
  };
  coherence::CoherenceEngine engine;
  const auto recovered = engine.attach_store(std::make_shared<MismatchedStore>());
  CF_REQUIRE(recovered.has_value());
  CF_EXPECT(recovered.value().render().find("1 durable record(s) were ignored") !=
            std::string::npos);
}

CF_TEST(a_record_written_after_a_damaged_one_is_read_again) {
  const std::filesystem::path directory = scratch("cut-tail");
  {
    coherence::FileDurableStore store(directory);
    coherence::DurableImage image;
    CF_REQUIRE(store.open(image).has_value());
    CF_REQUIRE(store.append(domain_entry(1, "first")).ok());
    CF_REQUIRE(store.append(domain_entry(2, "second")).ok());
    CF_REQUIRE(store.close().ok());
    std::vector<std::byte> bytes = read_file_bytes(store.journal_path());
    bytes.resize(bytes.size() - 3);
    write_file_bytes(store.journal_path(), bytes);
  }
  {
    coherence::FileDurableStore store(directory);
    coherence::DurableImage image;
    CF_REQUIRE(store.open(image).has_value());
    CF_REQUIRE(store.append(domain_entry(3, "third")).ok());
    CF_REQUIRE(store.close().ok());
  }
  coherence::FileDurableStore store(directory);
  coherence::DurableImage image;
  const auto opened = store.open(image);
  CF_REQUIRE(opened.has_value());
  CF_EXPECT_EQ_U(opened.value().corrupt_records, 0u);
  CF_EXPECT_EQ_U(image.domains.size(), 2u);
  CF_EXPECT(image.domains.count(coherence::CoherenceDomainId::from_value(3)) == 1);
}

CF_TEST(a_group_is_recorded_whole_or_not_at_all) {
  coherence::MemoryDurableStore store;
  coherence::DurableImage image;
  CF_REQUIRE(store.open(image).has_value());
  store.fail_append_at(2);
  CF_EXPECT(!store.append_batch({domain_entry(1, "first"), domain_entry(2, "second")}).ok());
  CF_EXPECT_EQ_U(store.journal_bytes(), 0u);
}

CF_TEST(a_record_that_could_not_be_read_back_is_refused) {
  const std::filesystem::path directory = scratch("read-back");
  coherence::FileDurableStore store(directory);
  coherence::DurableImage image;
  CF_REQUIRE(store.open(image).has_value());
  CF_EXPECT(!store.append(domain_entry(1, std::string(10000, 'x'))).ok());
  CF_EXPECT(store.append(domain_entry(2, "second")).ok());
  CF_REQUIRE(store.close().ok());
  coherence::FileDurableStore reopened(directory);
  CF_REQUIRE(reopened.open(image).has_value());
  CF_EXPECT_EQ_U(image.domains.size(), 1u);
}

CF_TEST(a_long_reason_does_not_end_the_journal) {
  World world = durable_world();
  CF_REQUIRE(world.engine
                 ->fence_participant(world.beta.id, world.engine->epoch(), std::string(20000, 'r'))
                 .has_value());
  CF_REQUIRE(world.engine->create_domain("later").has_value());
  const Restarted after(world);
  CF_EXPECT_EQ_U(after.report.corrupt_records_skipped, 0u);
  CF_EXPECT(after.engine->get_participant(world.beta.id).value().lifecycle ==
            coherence::ParticipantLifecycle::Fenced);
  CF_EXPECT_EQ_U(after.engine->snapshot().value().domains.size(), 2u);
}

CF_TEST(a_journal_stays_within_the_bound_it_is_read_with) {
  const std::filesystem::path directory = scratch("bounded");
  coherence::StoreLimits limits;
  limits.max_journal_bytes = 4096;
  {
    coherence::CoherenceEngine engine;
    CF_REQUIRE(
        engine.attach_store(std::make_shared<coherence::FileDurableStore>(directory, limits))
            .has_value());
    for (int i = 0; i < 60; ++i) {
      CF_REQUIRE(engine.create_domain("domain-" + std::to_string(i)).has_value());
    }
  }
  coherence::CoherenceEngine engine;
  const auto reopened =
      engine.attach_store(std::make_shared<coherence::FileDurableStore>(directory, limits));
  CF_REQUIRE(reopened.has_value());
  CF_EXPECT_EQ_U(engine.snapshot().value().domains.size(), 60u);
}

CF_TEST(a_compaction_that_fails_leaves_the_store_in_service) {
  const std::filesystem::path directory = scratch("blocked-compaction");
  coherence::FileDurableStore store(directory);
  coherence::DurableImage image;
  CF_REQUIRE(store.open(image).has_value());
  CF_REQUIRE(store.append(domain_entry(1, "first")).ok());
  CF_REQUIRE(apply_journal_entry(image,
                                 [] {
                                   auto entry = domain_entry(1, "first");
                                   entry.sequence = 1;
                                   return entry;
                                 }(),
                                 store.limits())
                 .ok());
  // A directory that is not empty stands where the old journal is moved to.
  const std::filesystem::path blocked = store.journal_path().string() + ".compacted";
  std::filesystem::create_directories(blocked / "kept");
  CF_EXPECT(!store.compact(image).ok());
  CF_EXPECT(store.append(domain_entry(2, "second")).ok());
  CF_REQUIRE(store.close().ok());
  coherence::FileDurableStore reopened(directory);
  CF_REQUIRE(reopened.open(image).has_value());
  CF_EXPECT_EQ_U(image.domains.size(), 2u);
}

CF_TEST(a_journal_older_than_the_snapshot_does_not_undo_it) {
  const std::filesystem::path directory = scratch("older-journal");
  coherence::FileDurableStore store(directory);
  coherence::DurableImage image;
  CF_REQUIRE(store.open(image).has_value());
  CF_REQUIRE(store.append(domain_entry(1, "before")).ok());
  CF_REQUIRE(store.close().ok());
  // The process ended after the snapshot was replaced and before the journal was
  // removed.
  coherence::DurableImage newer;
  newer.sequence = 5;
  newer.epoch = coherence::CoordinatorEpoch::from_value(1);
  newer.domains.emplace(coherence::CoherenceDomainId::from_value(1),
                        domain_entry(1, "after").domain);
  write_file_bytes(store.snapshot_path(), coherence::encode_snapshot(newer));
  coherence::FileDurableStore reopened(directory);
  CF_REQUIRE(reopened.open(image).has_value());
  CF_EXPECT_EQ(image.domains.at(coherence::CoherenceDomainId::from_value(1)).name,
               std::string("after"));
}

CF_TEST(a_shutdown_that_is_not_saved_is_not_reported_as_complete) {
  World world = durable_world();
  CF_REQUIRE(world.engine->begin_shutdown(world.engine->epoch()).ok());
  world.store->writes_left = 0;
  CF_EXPECT(!world.engine->complete_shutdown(world.engine->epoch()).ok());
  world.store->writes_left = UINT64_MAX;
  CF_EXPECT(world.engine->complete_shutdown(world.engine->epoch()).ok());
}

CF_TEST(a_store_that_works_again_is_healthy_again) {
  World world = durable_world();
  world.store->writes_left = 0;
  CF_REQUIRE(!world.engine->create_domain("refused").has_value());
  CF_EXPECT(!world.engine->audit().clean);
  world.store->writes_left = UINT64_MAX;
  CF_REQUIRE(world.engine->create_domain("recorded").has_value());
  CF_EXPECT_AUDIT_CLEAN(world.engine->audit());
}

CF_TEST(a_fence_that_could_not_be_recorded_is_made_up_for) {
  World world = durable_world();
  world.store->writes_left = 0;
  (void)world.engine->fence_participant(world.alpha.id, world.engine->epoch(), "lost");
  world.store->writes_left = UINT64_MAX;
  CF_REQUIRE(world.engine->get_participant(world.alpha.id).value().lifecycle ==
             coherence::ParticipantLifecycle::Fenced);
  CF_REQUIRE(world.engine->create_domain("later").has_value());
  const Restarted after(world);
  CF_EXPECT(after.engine->get_participant(world.alpha.id).value().lifecycle ==
            coherence::ParticipantLifecycle::Fenced);
}

CF_TEST(a_replica_is_not_modified_while_its_publication_is_made_durable) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  bool modified = false;
  const auto request = world.publication(world.alpha, region, 2);
  world.store->on_append = [&] {
    // The hook runs on the thread that writes the record. A second write from
    // here would wait for that record for ever.
    if (world.record().publication_state != coherence::PublicationState::PendingDurable) return;
    world.store->on_append = nullptr;
    modified = world.modify(world.alpha, region).has_value();
  };
  const auto receipt = world.engine->publish(request);
  CF_REQUIRE(receipt.has_value());
  CF_EXPECT(!modified);
  CF_EXPECT(receipt.value().state == coherence::PublicationState::Committed);
}

CF_TEST(a_second_publication_waits_for_the_one_being_made_durable) {
  World world = durable_world();
  const auto region = world.add(world.alpha, "a");
  CF_REQUIRE(world.establish(world.alpha, region));
  CF_REQUIRE(world.modify(world.alpha, region).has_value());
  const auto first = world.publication(world.alpha, region, 2);
  const auto second = world.publication(world.alpha, region, 3);
  bool committed = false;
  world.store->on_append = [&] {
    world.store->on_append = nullptr;
    const auto receipt = world.engine->publish(second);
    committed = receipt.has_value() &&
                receipt.value().state == coherence::PublicationState::Committed;
  };
  const auto receipt = world.engine->publish(first);
  CF_REQUIRE(receipt.has_value());
  CF_EXPECT(!committed);
  CF_EXPECT(receipt.value().state == coherence::PublicationState::Committed);
  CF_EXPECT_AUDIT_CLEAN(world.engine->audit());
}

int main(int argc, char** argv) {
  if (argc > 2 && std::strcmp(argv[1], "--write-and-exit") == 0) {
    const std::filesystem::path directory = argv[2];
    const coherence::Status written = write_sample_state(directory);
    if (!written.ok()) {
      std::fprintf(stderr, "child failed: %s\n", written.to_string().c_str());
      return 1;
    }
    // Exit without unwinding: this is a real process termination, so nothing
    // in-process can be relied upon to make the state valid.
    std::fflush(stdout);
    std::_Exit(0);
  }
  return cftest::run_suite(argc, argv);
}
