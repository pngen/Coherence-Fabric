// Coherence Fabric -- Apache License 2.0 -- Copyright 2026 Summon Software Labs.
#include "engine_helpers.hpp"

#include "coherence/codec.hpp"

#include <algorithm>
#include <string>

namespace coherence {
namespace engine_detail {

Status resolve_locked(CoherenceEngine::Impl& state, const AuthorityContext& ctx, Resolved& out) {
  if (state.shutting_down) {
    return Status(StatusCode::ShuttingDown, "the coherence engine is shutting down");
  }
  if (ctx.participant.is_nil()) {
    return Status(StatusCode::InvalidArgument,
                  "a participant-bound operation requires a participant identity");
  }
  if (ctx.epoch != state.epoch) {
    return Status(StatusCode::StaleEpoch, "request carries a stale coordinator epoch",
                  "request=" + ctx.epoch.to_string() + " current=" + state.epoch.to_string());
  }
  const auto object_it = state.objects.find(ctx.object);
  if (object_it == state.objects.end()) {
    return Status(StatusCode::UnknownObject, "no such coherence object", ctx.object.to_string());
  }
  out.object = &object_it->second;
  if (out.object->generation != ctx.object_generation) {
    return Status(StatusCode::StaleObjectGeneration,
                  "request references a stale object generation",
                  "request=" + ctx.object_generation.to_string() +
                      " current=" + out.object->generation.to_string());
  }
  if (out.object->lifecycle == ObjectLifecycle::Retired) {
    return Status(StatusCode::Retired, "the coherence object has been retired", out.object->name);
  }
  if (out.object->lifecycle == ObjectLifecycle::RecoveryRequired) {
    return Status(StatusCode::RecoveryRequired,
                  "the coherence object requires explicit recovery before further use",
                  out.object->recovery_note);
  }
  if (out.object->lifecycle == ObjectLifecycle::Quiescing) {
    return Status(StatusCode::Quiescing, "the coherence object is quiescing", out.object->name);
  }
  if (ctx.policy_generation.defined() && ctx.policy_generation != out.object->policy_generation) {
    return Status(StatusCode::StalePolicy, "request carries a stale policy generation",
                  "request=" + ctx.policy_generation.to_string() +
                      " current=" + out.object->policy_generation.to_string());
  }
  const auto participant_it = state.participants.find(ctx.participant);
  if (participant_it == state.participants.end()) {
    return Status(StatusCode::UnknownParticipant, "no such participant",
                  ctx.participant.to_string());
  }
  out.participant = &participant_it->second;
  if (out.participant->lifecycle == ParticipantLifecycle::Fenced) {
    return Status(StatusCode::Fenced, "the participant has been fenced",
                  out.participant->fence_reason);
  }
  if (out.participant->lifecycle == ParticipantLifecycle::Retired) {
    return Status(StatusCode::Retired, "the participant has been retired", out.participant->name);
  }
  if (out.participant->boot != ctx.boot) {
    return Status(StatusCode::StaleBoot, "request carries a boot identity that is not live",
                  "request=" + ctx.boot.to_string() + " live=" + out.participant->boot.to_string());
  }
  return Status::success();
}

Status resolve_internal_locked(CoherenceEngine::Impl& state, const AuthorityContext& ctx,
                               ObjectRecord*& object) {
  if (state.shutting_down) {
    return Status(StatusCode::ShuttingDown, "the coherence engine is shutting down");
  }
  if (ctx.epoch != state.epoch) {
    return Status(StatusCode::StaleEpoch, "request carries a stale coordinator epoch",
                  "request=" + ctx.epoch.to_string() + " current=" + state.epoch.to_string());
  }
  const auto it = state.objects.find(ctx.object);
  if (it == state.objects.end()) {
    return Status(StatusCode::UnknownObject, "no such coherence object", ctx.object.to_string());
  }
  if (it->second.generation != ctx.object_generation) {
    return Status(StatusCode::StaleObjectGeneration, "request references a stale object generation",
                  "request=" + ctx.object_generation.to_string() +
                      " current=" + it->second.generation.to_string());
  }
  if (it->second.lifecycle == ObjectLifecycle::Retired) {
    return Status(StatusCode::Retired, "the coherence object has been retired", it->second.name);
  }
  object = &it->second;
  return Status::success();
}

Status resolve_region_locked(CoherenceEngine::Impl& state, const Resolved& resolved, RegionId id,
                             RegionGeneration generation, RegionRecord*& out) {
  const auto it = state.regions.find(id);
  if (it == state.regions.end()) {
    return Status(StatusCode::UnknownRegion, "no such region", id.to_string());
  }
  if (it->second.object != resolved.object->id) {
    return Status(StatusCode::InvalidArgument, "the region does not belong to the object",
                  id.to_string());
  }
  if (generation.defined() && it->second.generation != generation) {
    return Status(StatusCode::StaleRegionGeneration,
                  "request references a stale region generation",
                  "request=" + generation.to_string() +
                      " current=" + it->second.generation.to_string());
  }
  out = &it->second;
  return Status::success();
}

const CoherencePolicy* policy_locked(CoherenceEngine::Impl& state, const ObjectRecord& object) {
  const auto it = state.policies.find(object.policy);
  return it == state.policies.end() ? nullptr : &it->second;
}

bool is_synthetic_domain(MemoryDomain domain) noexcept {
  // A synthetic CXL-class domain has no physical hardware behind it, so
  // fixture evidence is the strongest evidence it can produce.
  return domain == MemoryDomain::Synthetic || domain == MemoryDomain::CxlClass;
}

std::string bounded_text(std::string text) {
  const std::size_t limit = default_decode_limits().max_text;
  if (text.size() > limit) text.resize(limit);
  return text;
}

bool holds_established_contents(const RegionRecord& region) noexcept {
  return region.version.defined() &&
         (region.state == CoherenceState::Current || region.state == CoherenceState::Stale);
}

void settle_invalidation_locked(CoherenceEngine::Impl& state, InvalidationRecord& record,
                                InvalidationState outcome, std::string rationale) {
  record.state = outcome;
  record.settled_sequence = state.sequence;
  record.rationale = std::move(rationale);
  const auto object = state.objects.find(record.object);
  if (object != state.objects.end()) {
    auto& outstanding = object->second.outstanding_invalidations;
    outstanding.erase(std::remove(outstanding.begin(), outstanding.end(), record.id),
                      outstanding.end());
  }
  const auto region = state.regions.find(record.region);
  if (region != state.regions.end() && region->second.pending_invalidation == record.id) {
    region->second.invalidation_pending = false;
    region->second.pending_invalidation = InvalidationId::nil();
    region->second.pending_invalidation_target = RegionGeneration::nil();
  }
}

void release_reads_of_region_locked(CoherenceEngine::Impl& state, const RegionRecord& region) {
  const auto object = state.objects.find(region.object);
  if (object == state.objects.end()) return;
  for (ReadGrant& grant : object->second.reads) {
    if (grant.region == region.id) grant.released = true;
  }
  state.recompute_authority_locked(object->second);
}

void note_current_locked(ObjectRecord& object, RegionId region) noexcept {
  if (object.preferred_current_replica.defined() && region < object.preferred_current_replica) {
    object.preferred_current_replica = region;
  }
}

bool is_settled(SyncState state) noexcept {
  return state == SyncState::Completed || state == SyncState::Failed ||
         state == SyncState::Cancelled || state == SyncState::OutcomeUnknown;
}

void forget_settled_records_locked(CoherenceEngine::Impl& state) {
  constexpr std::size_t kRetained = 65536;
  const auto forget = [](auto& live, auto& durable, const auto& settled) {
    if (live.size() < 2 * kRetained) return;
    std::size_t surplus = live.size() - kRetained;
    for (auto it = live.begin(); it != live.end() && surplus != 0;) {
      if (!settled(it->second)) {
        ++it;
        continue;
      }
      durable.erase(it->first);
      it = live.erase(it);
      --surplus;
    }
  };
  forget(state.invalidations, state.durable.invalidations, [](const InvalidationRecord& record) {
    return record.state != InvalidationState::Requested;
  });
  forget(state.syncs, state.durable.syncs,
         [](const SyncRecord& record) { return is_settled(record.state); });
}

bool may_read_contents(const ObjectRecord& object, const RegionRecord& region,
                       const AuthorityContext& reader) noexcept {
  if (!is_readable_state(region.state)) return false;
  // Contents that belong to no version have nothing to be reported as.
  if (region.state == CoherenceState::Stale && !region.version.defined()) return false;
  return region.state != CoherenceState::Dirty ||
         (object.writer == reader.participant && object.writer_boot == reader.boot);
}

FreshnessAssessment assess_region_locked(CoherenceEngine::Impl& state, const CoherencePolicy& policy,
                                         const RegionRecord& region) {
  EvidenceContext context;
  context.current_epoch = state.epoch;
  context.participant = region.participant;
  const auto participant = state.participants.find(region.participant);
  context.live_boot =
      participant != state.participants.end() ? participant->second.boot : ParticipantBootId::nil();
  context.current_sequence = state.sequence;
  context.max_age_operations = policy.evidence_max_age_operations;
  context.synthetic_domain = is_synthetic_domain(region.memory_domain);

  EvidenceRecord record;
  if (region.evidence.defined()) {
    record.id = region.evidence;
    record.generation = region.evidence_generation;
    const auto source = state.evidence_sources.find(region.id);
    record.kind = source != state.evidence_sources.end() ? source->second.kind
                                                         : EvidenceKind::PersistedMetadata;
    record.evidence_class = region.evidence_class;
    record.participant = region.participant;
    record.boot = region.boot;
    record.epoch = state.epoch;
    record.region = region.id;
    record.region_generation = region.generation;
    record.observed_version = region.version;
    record.observed_digest = region.content.digest;
    record.observed_crc32c = region.content.crc32c;
    // The age runs from the observation, not from the last change of the record.
    if (source != state.evidence_sources.end()) record.sequence = source->second.sequence;
    record.process_local = true;
  } else {
    record.id = EvidenceId::nil();
    record.kind = EvidenceKind::None;
  }
  return assess_evidence(record, context);
}

RegionId select_read_region_locked(CoherenceEngine::Impl& state, ObjectRecord& object,
                                   RegionId requested, const AuthorityContext& reader) {
  if (requested.defined()) return requested;
  // Deterministic selection: lowest region identity that is current, else the
  // lowest region identity that holds any contents at all. Never dependent on
  // map iteration order or on insertion history.
  //
  // The previously selected replica is re-validated first. This is an
  // accelerator only: if it is no longer current the selection falls back to a
  // full scan, and a replica with a lower identity replaces it when it becomes
  // current, so a stale cache costs time and never changes the answer.
  if (object.preferred_current_replica.defined()) {
    const auto cached = state.regions.find(object.preferred_current_replica);
    if (cached != state.regions.end() && is_current_state(cached->second.state)) {
      return object.preferred_current_replica;
    }
    object.preferred_current_replica = RegionId::nil();
  }
  RegionId best_current;
  RegionId best_readable;
  for (const RegionId id : object.replicas) {
    const auto it = state.regions.find(id);
    if (it == state.regions.end()) continue;
    const CoherenceState st = it->second.state;
    if (is_current_state(st) && !best_current.defined()) best_current = id;
    if (!best_readable.defined() && may_read_contents(object, it->second, reader)) {
      best_readable = id;
    }
  }
  if (best_current.defined()) {
    object.preferred_current_replica = best_current;
    return best_current;
  }
  return best_readable;
}

void add_read_grant_locked(CoherenceEngine::Impl& state, ObjectRecord& object,
                           const RegionRecord& region, ParticipantId participant,
                           ParticipantBootId boot, LeaseId lease) {
  for (ReadGrant& grant : object.reads) {
    if (grant.released) continue;
    if (grant.participant == participant && grant.boot == boot && grant.region == region.id &&
        grant.version == region.version) {
      return;  // an identical live grant already exists
    }
  }
  // While an exclusive writer holds authority there is nobody left to protect
  // with a read lease: the next write transfer invalidates every live replica
  // regardless. Issuing one anyway would assert that read authority coexists
  // with exclusive write authority, which single-writer policy forbids.
  if (object.authority == AuthorityMode::ExclusiveWriter ||
      object.authority == AuthorityMode::TransferPending) {
    return;
  }
  // Released grants are remembered for a while, so that a repeated release is
  // answered as such. They must not use up the room for live ones.
  constexpr std::size_t kRememberedGrants = 64;
  if (object.reads.size() >= std::min<std::uint64_t>(state.config.max_reads_per_object, 1024)) {
    std::size_t released = static_cast<std::size_t>(
        std::count_if(object.reads.begin(), object.reads.end(),
                      [](const ReadGrant& grant) { return grant.released; }));
    const std::uint64_t live = object.reads.size() - released;
    // One place is kept free for the grant that is about to be added.
    const std::uint64_t room = state.config.max_reads_per_object > live
                                   ? state.config.max_reads_per_object - live - 1
                                   : 0;
    const std::size_t remembered =
        std::min(kRememberedGrants, static_cast<std::size_t>(room));
    object.reads.erase(std::remove_if(object.reads.begin(), object.reads.end(),
                                      [&released, remembered](const ReadGrant& grant) {
                                        return grant.released && released-- > remembered;
                                      }),
                       object.reads.end());
  }
  if (object.reads.size() >= state.config.max_reads_per_object) return;
  ReadGrant grant;
  grant.lease = lease;
  grant.participant = participant;
  grant.boot = boot;
  grant.object = object.id;
  grant.object_generation = object.generation;
  grant.ownership_generation = object.ownership_generation;
  grant.version = region.version;
  grant.region = region.id;
  grant.region_generation = region.generation;
  grant.granted_sequence = state.sequence;
  object.reads.push_back(grant);
  if (object.authority == AuthorityMode::None) object.authority = AuthorityMode::SharedReaders;
}

void push_region_entry(std::vector<JournalEntry>& entries, const RegionRecord& region) {
  JournalEntry entry;
  entry.kind = JournalEntryKind::UpsertRegion;
  entry.region = region;
  entries.push_back(std::move(entry));
}

void push_object_entry(std::vector<JournalEntry>& entries, const ObjectRecord& object) {
  JournalEntry entry;
  entry.kind = JournalEntryKind::UpsertObject;
  entry.object = object;
  scrub_object_for_persistence(entry.object);
  entries.push_back(std::move(entry));
}

void push_invalidation_entry(std::vector<JournalEntry>& entries,
                             const InvalidationRecord& record) {
  JournalEntry entry;
  entry.kind = JournalEntryKind::UpsertInvalidation;
  entry.invalidation = record;
  entries.push_back(std::move(entry));
}

void push_sync_entry(std::vector<JournalEntry>& entries, const SyncRecord& record) {
  JournalEntry entry;
  entry.kind = JournalEntryKind::UpsertSync;
  entry.sync = record;
  entries.push_back(std::move(entry));
}

} // namespace engine_detail
} // namespace coherence
