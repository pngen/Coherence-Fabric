// Coherence Fabric -- Apache License 2.0 -- Copyright 2026 Summon Software Labs.
//
// One object with its participants, and a store that can refuse to record. Used
// by the cases that prove what a refused, late or foreign operation leaves behind.
#ifndef COHERENCE_CONTRACT_SUPPORT_HPP
#define COHERENCE_CONTRACT_SUPPORT_HPP

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "coherence/bytes.hpp"
#include "coherence/engine.hpp"
#include "coherence/persistence.hpp"

namespace cfcontract {

/// A store in memory that refuses every write on demand.
class RefusingStore final : public coherence::DurableStore {
 public:
  coherence::Result<coherence::LoadReport> open(coherence::DurableImage& image) override {
    return inner->open(image);
  }
  coherence::Status append(const coherence::JournalEntry& entry) override {
    if (on_append) on_append();
    return allowed() ? inner->append(entry) : refusal();
  }
  coherence::Status append_batch(const std::vector<coherence::JournalEntry>& entries) override {
    return allowed() ? inner->append_batch(entries) : refusal();
  }
  coherence::Status compact(const coherence::DurableImage& image) override {
    return allowed() ? inner->compact(image) : refusal();
  }
  [[nodiscard]] std::uint64_t journal_bytes() const override { return inner->journal_bytes(); }
  [[nodiscard]] std::string describe() const override { return "refusing_store"; }
  [[nodiscard]] const coherence::StoreLimits& limits() const noexcept override {
    return inner->limits();
  }

  /// What a process that starts after a crash finds.
  [[nodiscard]] std::shared_ptr<coherence::MemoryDurableStore> after_crash() const {
    auto copy = std::make_shared<coherence::MemoryDurableStore>();
    copy->set_snapshot_bytes(inner->snapshot_bytes_raw());
    copy->set_journal_bytes(inner->journal_bytes_raw());
    return copy;
  }

  std::shared_ptr<coherence::MemoryDurableStore> inner =
      std::make_shared<coherence::MemoryDurableStore>();
  /// Writes that still succeed before every later one is refused.
  std::uint64_t writes_left = UINT64_MAX;
  std::function<void()> on_append;

 private:
  bool allowed() {
    if (writes_left == UINT64_MAX) return true;
    if (writes_left == 0) return false;
    --writes_left;
    return true;
  }
  static coherence::Status refusal() {
    return coherence::Status(coherence::StatusCode::PersistenceFailure, "refused by the test");
  }
};

inline coherence::ContentFingerprint content(std::uint32_t tag, std::uint64_t length = 4096) {
  coherence::ContentFingerprint out;
  out.length = length;
  out.crc32c = tag;
  out.defined = true;
  return out;
}

inline coherence::VersionId version(std::uint64_t value) {
  return coherence::VersionId::from_value(value);
}

struct World {
  std::shared_ptr<RefusingStore> store;
  std::unique_ptr<coherence::CoherenceEngine> engine;
  coherence::CoherenceDomainId domain;
  coherence::ObjectId object;
  coherence::ParticipantRecord alpha;
  coherence::ParticipantRecord beta;

  explicit World(const coherence::CoherencePolicy& policy = coherence::strict_policy("p"),
                 bool durable = false, coherence::EngineConfig config = coherence::EngineConfig{}) {
    config.enable_durability = durable;
    engine = std::make_unique<coherence::CoherenceEngine>(config);
    if (durable) {
      store = std::make_shared<RefusingStore>();
      (void)engine->attach_store(store).value();
    }
    domain = engine->create_domain("contract").value().id;
    object = engine->register_object(domain, "object", 4096, policy).value().id;
    alpha = join("alpha");
    beta = join("beta");
  }

  coherence::ParticipantRecord join(
      const std::string& name,
      coherence::ParticipantBootId boot = coherence::generate_participant_boot_id()) {
    return engine->register_participant(name, boot, engine->epoch(), "").value();
  }

  [[nodiscard]] coherence::ObjectRecord record() const { return engine->get_object(object).value(); }
  [[nodiscard]] coherence::RegionRecord region(const coherence::RegionRecord& known) const {
    return engine->get_region(known.id).value();
  }

  coherence::AuthorityContext context(const coherence::ParticipantRecord& who) const {
    coherence::AuthorityContext out;
    out.epoch = engine->epoch();
    out.participant = who.id;
    out.boot = who.boot;
    out.object = object;
    out.object_generation = record().generation;
    out.policy_generation = record().policy_generation;
    out.request = coherence::generate_request_id();
    return out;
  }

  coherence::RegionRegistration registration(const coherence::ParticipantRecord& who,
                                             const std::string& name, std::uint64_t offset = 0,
                                             std::uint64_t length = 4096) const {
    coherence::RegionRegistration out;
    out.context = context(who);
    out.domain = domain;
    out.name = name;
    out.memory_domain = coherence::MemoryDomain::HostPageable;
    out.evidence_class = coherence::EvidenceClass::Real;
    out.offset = offset;
    out.length = length;
    return out;
  }
  coherence::RegionRecord add(const coherence::ParticipantRecord& who, const std::string& name,
                              std::uint64_t offset = 0, std::uint64_t length = 4096) {
    return engine->register_region(registration(who, name, offset, length)).value();
  }

  coherence::Result<coherence::RegionRecord> observe(const coherence::ParticipantRecord& who,
                                                     const coherence::RegionRecord& where,
                                                     std::uint64_t seen, std::uint32_t tag) {
    coherence::RevalidateRequest request;
    request.context = context(who);
    request.region = where.id;
    request.region_generation = where.generation;
    request.observed_version = version(seen);
    request.content = content(tag, where.length);
    return engine->revalidate_region(request);
  }
  coherence::Result<coherence::WriteGrant> write(const coherence::ParticipantRecord& who,
                                                 const coherence::RegionRecord& where) {
    coherence::WriteRequest request;
    request.context = context(who);
    request.region = where.id;
    request.region_generation = where.generation;
    return engine->acquire_write(request);
  }
  coherence::Result<coherence::DirtyCondition> modify(const coherence::ParticipantRecord& who,
                                                      const coherence::RegionRecord& where) {
    coherence::DirtyRequest request;
    request.context = context(who);
    request.region = where.id;
    request.region_generation = where.generation;
    request.ownership_generation = record().ownership_generation;
    request.base_version = record().authoritative_version;
    return engine->mark_dirty(request);
  }
  coherence::PublishRequest publication(const coherence::ParticipantRecord& who,
                                        const coherence::RegionRecord& where,
                                        std::uint32_t tag) const {
    coherence::PublishRequest request;
    request.context = context(who);
    request.ownership_generation = record().ownership_generation;
    request.region = where.id;
    request.region_generation = where.generation;
    request.expected_base_version = record().authoritative_version;
    request.allow_without_dirty = !record().authoritative_version.defined();
    request.content = content(tag, where.length);
    return request;
  }
  /// Establish version 1 from a replica, with write authority held afterwards.
  bool establish(const coherence::ParticipantRecord& who, const coherence::RegionRecord& where,
                 std::uint32_t tag = 1) {
    if (!observe(who, where, 1, tag).has_value()) return false;
    const auto grant = write(who, where);
    if (!grant.has_value() || !grant.value().may_mutate_now) return false;
    const auto receipt = engine->publish(publication(who, where, tag));
    return receipt.has_value() && receipt.value().state == coherence::PublicationState::Committed;
  }
  coherence::Result<coherence::ReleaseOutcome> give_up(const coherence::ParticipantRecord& who) {
    coherence::ReleaseRequest request;
    request.context = context(who);
    request.ownership_generation = record().ownership_generation;
    request.release_write_authority = true;
    return engine->release(request);
  }

  coherence::ReadRequest reading(const coherence::ParticipantRecord& who,
                                 coherence::RegionId where = coherence::RegionId::nil()) const {
    coherence::ReadRequest request;
    request.context = context(who);
    request.region = where;
    return request;
  }

  coherence::InvalidationRequest invalidation(const coherence::RegionRecord& where,
                                              bool acknowledged = true) const {
    coherence::InvalidationRequest request;
    request.context = context(alpha);
    request.context.participant = coherence::ParticipantId::nil();
    request.context.boot = coherence::ParticipantBootId::nil();
    request.target_region = where.id;
    request.target_region_generation = where.generation;
    request.target_replica_generation = where.replica_generation;
    request.ownership_generation = record().ownership_generation;
    request.published_version = record().authoritative_version;
    request.acknowledgement_required = acknowledged;
    return request;
  }
  coherence::InvalidationAck acknowledgement(const coherence::ParticipantRecord& who,
                                             const coherence::RegionRecord& where,
                                             coherence::InvalidationId invalidation) const {
    coherence::InvalidationAck out;
    out.context = context(who);
    out.invalidation = invalidation;
    out.region = where.id;
    out.region_generation = where.generation;
    out.replica_generation = where.replica_generation;
    return out;
  }

  coherence::Result<coherence::SyncOutcome> begin(const coherence::ParticipantRecord& who,
                                                  const coherence::RegionRecord& to,
                                                  coherence::RegionId from = {}) {
    coherence::SyncRequest request;
    request.context = context(who);
    request.source_region = from;
    request.destination_region = to.id;
    request.destination_region_generation = to.generation;
    return engine->begin_sync(request);
  }
  coherence::SyncCompleteRequest completion(const coherence::ParticipantRecord& who,
                                            const coherence::RegionRecord& to,
                                            const coherence::SyncOutcome& plan) const {
    coherence::SyncCompleteRequest request;
    request.context = context(who);
    request.operation = plan.operation;
    request.destination_region = to.id;
    request.destination_region_generation = to.generation;
    request.destination_new_version = plan.plan.source_version;
    request.observed_content = plan.plan.expected_content;
    return request;
  }
  coherence::Result<coherence::SyncOutcome> fail(const coherence::ParticipantRecord& who,
                                                 const coherence::SyncOutcome& plan) {
    coherence::SyncFailRequest request;
    request.context = context(who);
    request.operation = plan.operation;
    return engine->fail_sync(request);
  }

  /// Everything the engine holds, without the counters that also move for a
  /// request that is refused.
  [[nodiscard]] std::string state() const {
    const std::string text = engine->snapshot().value().render();
    return text.substr(text.find('\n') + 1);
  }
};

}  // namespace cfcontract

#endif  // COHERENCE_CONTRACT_SUPPORT_HPP
