// Coherence Fabric -- Apache License 2.0 -- Copyright 2026 Summon Software Labs.
// Internal engine helpers shared across the operation translation units.
#ifndef COHERENCE_SRC_ENGINE_HELPERS_HPP
#define COHERENCE_SRC_ENGINE_HELPERS_HPP

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "coherence/decision.hpp"
#include "coherence/engine.hpp"
#include "coherence/evidence.hpp"
#include "engine_impl.hpp"

namespace coherence {
namespace engine_detail {

struct Resolved {
  ObjectRecord* object = nullptr;
  RegionRecord* region = nullptr;
  ParticipantRecord* participant = nullptr;
};

/// Takes the changes of one operation back when its journal group was refused:
/// a failed append leaves live state as untouched as the durable record. The
/// entries it covers are copied only while there is a store that can refuse.
class UndoLog {
 public:
  explicit UndoLog(bool active) : active_(active) {}

  template <typename Key, typename Value>
  void keep(std::map<Key, Value>& records, const Key& key) {
    if (!active_) return;
    const auto found = records.find(key);
    std::optional<Value> previous;
    if (found != records.end()) previous = found->second;
    steps_.push_back([&records, key, previous = std::move(previous)]() {
      if (previous.has_value()) {
        records.insert_or_assign(key, *previous);
      } else {
        records.erase(key);
      }
    });
  }

  void run() {
    for (auto step = steps_.rbegin(); step != steps_.rend(); ++step) (*step)();
    steps_.clear();
  }

 private:
  bool active_;
  std::vector<std::function<void()>> steps_;
};

/// Free text that is recorded is cut to what a record may hold; a longer one
/// could never be read back.
std::string bounded_text(std::string text);

/// True for a replica whose contents were established at its version. Only such
/// contents become stale; anything else is simply not valid.
bool holds_established_contents(const RegionRecord& region) noexcept;

/// Settle an invalidation: it leaves the outstanding list of its object and is
/// no longer pending on the replica it targeted.
void settle_invalidation_locked(CoherenceEngine::Impl& state, InvalidationRecord& record,
                                InvalidationState outcome, std::string rationale);

/// Release every live read grant on a replica that can no longer serve it.
void release_reads_of_region_locked(CoherenceEngine::Impl& state, const RegionRecord& region);

/// Record that a replica became current, so that the remembered selection stays
/// the lowest identity that is current.
void note_current_locked(ObjectRecord& object, RegionId region) noexcept;

/// Drop the oldest settled invalidations and synchronizations once many have
/// accumulated. Outstanding ones always stay.
void forget_settled_records_locked(CoherenceEngine::Impl& state);

[[nodiscard]] bool is_settled(SyncState state) noexcept;

/// Full participant-bound authority validation: coordinator epoch, object
/// generation, object lifecycle, policy generation, participant lifecycle and
/// participant boot identity. Every failure maps to a distinct status code.
Status resolve_locked(CoherenceEngine::Impl& state, const AuthorityContext& ctx, Resolved& out);

/// Coordinator-internal validation for operations the coordinator performs on
/// its own behalf (invalidation). Such a request carries a nil participant
/// identity but is still bound to the epoch, object generation and ownership
/// generation.
Status resolve_internal_locked(CoherenceEngine::Impl& state, const AuthorityContext& ctx,
                               ObjectRecord*& object);

Status resolve_region_locked(CoherenceEngine::Impl& state, const Resolved& resolved, RegionId id,
                             RegionGeneration generation, RegionRecord*& out);

const CoherencePolicy* policy_locked(CoherenceEngine::Impl& state, const ObjectRecord& object);

bool is_synthetic_domain(MemoryDomain domain) noexcept;

FreshnessAssessment assess_region_locked(CoherenceEngine::Impl& state, const CoherencePolicy& policy,
                                         const RegionRecord& region);

RegionId select_read_region_locked(CoherenceEngine::Impl& state, ObjectRecord& object,
                                   RegionId requested, const AuthorityContext& reader);
/// An unpublished modification may be read by its holder only.
bool may_read_contents(const ObjectRecord& object, const RegionRecord& region,
                       const AuthorityContext& reader) noexcept;

void add_read_grant_locked(CoherenceEngine::Impl& state, ObjectRecord& object,
                           const RegionRecord& region, ParticipantId participant,
                           ParticipantBootId boot, LeaseId lease);

void push_region_entry(std::vector<JournalEntry>& entries, const RegionRecord& region);
void push_object_entry(std::vector<JournalEntry>& entries, const ObjectRecord& object);
void push_invalidation_entry(std::vector<JournalEntry>& entries, const InvalidationRecord& record);
void push_sync_entry(std::vector<JournalEntry>& entries, const SyncRecord& record);

} // namespace engine_detail
} // namespace coherence

#endif // COHERENCE_SRC_ENGINE_HELPERS_HPP
