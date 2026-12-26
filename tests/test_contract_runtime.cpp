// Backpressure Fabric - contract tests of the runtime host.
//
// Each case holds one promise of the README or of fabric.hpp that was broken.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "backpressure/backpressure.hpp"
#include "framework.hpp"
#include "support.hpp"

using namespace backpressure;
using bpfab_test::make_edge;
using bpfab_test::make_resource;
using bpfab_test::outcome_code;

namespace {

struct Host {
  FabricConfig config;
  PropagationPolicy policy = bpfab_test::test_policy();
  std::unique_ptr<Fabric> fabric;

  /// Opens the fabric only.
  Status open() {
    fabric.reset();
    Result<std::unique_ptr<Fabric>> opened = Fabric::open(config);
    if (!opened.ok()) {
      return opened.status();
    }
    fabric = std::move(opened).value();
    return Status::success();
  }

  /// Opens the fabric and installs two resources and the policy.
  Status start() {
    Status status = open();
    if (status.ok()) {
      status = fabric->install_topology({make_resource(1u), make_resource(2u)},
                                        {make_edge(1u, 1u, 2u, 90000u)}, 0);
    }
    return status.ok() ? fabric->install_policy(policy, 0) : status;
  }

  PressureSignal signal(std::uint64_t id, std::uint64_t source,
                        const Incarnation& incarnation) const {
    return bpfab_test::make_signal(id, source, 1u, fabric->topology()->digest(), fabric->epoch(),
                                   policy, 90000u, 100u, AuthorityLevel::Global, 8u, incarnation);
  }
};

Fence make_fence(std::uint64_t id, bool durable, Tick expires_at = kNoTick) {
  Fence fence;
  fence.id = FenceId(id);
  fence.resource = ResourceId(id);
  fence.kind = FenceKind::Barrier;
  fence.durable = durable;
  fence.expires_at = expires_at;
  return fence;
}

/// A chain that takes long to build, so that a thread installing it holds the
/// state lock nearly all the time.
constexpr std::uint64_t kLongChain = 40000u;

Status install_long_chain(Fabric& fabric) {
  std::vector<Resource> resources;
  std::vector<DependencyEdge> edges;
  resources.reserve(kLongChain);
  edges.reserve(kLongChain);
  for (std::uint64_t i = 1; i <= kLongChain; ++i) {
    resources.push_back(make_resource(i));
    if (i > 1u) {
      edges.push_back(make_edge(i, i - 1u, i, 90000u));
    }
  }
  return fabric.install_topology(std::move(resources), std::move(edges), 0);
}

/// Two shutdowns at once while publishes are in flight. Returns the tickets as
/// they are when the second shutdown has returned.
struct StoppedInFlight {
  std::size_t pending_after_second = 0;
  std::vector<PublishTicket> tickets;
};

StoppedInFlight stop_in_flight() {
  Host host;
  host.config.worker_threads = 2;
  host.config.worker_queue_capacity = 64;
  BPFAB_REQUIRE_OK(host.start());
  BPFAB_REQUIRE_OK(install_long_chain(*host.fabric));
  Fabric& fabric = *host.fabric;
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 1u);
  std::vector<PressureSignal> signals;
  for (std::uint32_t s = 1; s <= 32u; ++s) {
    BPFAB_REQUIRE_OK(fabric.register_publisher(SourceId(s), incarnation, 0));
    signals.push_back(host.signal(s, s, incarnation));
  }

  // Installing the same topology again changes nothing but holds the lock.
  std::atomic<std::uint32_t> installs{0};
  std::thread installer([&fabric, &installs]() {
    while (install_long_chain(fabric).ok()) {
      installs.fetch_add(1);
    }
  });
  while (installs.load() == 0u) {
    std::this_thread::yield();
  }
  std::vector<TicketId> ids;
  bool submitted = true;
  for (const PressureSignal& signal : signals) {
    const Result<TicketId> id = fabric.publish_async(signal, 100);
    submitted = submitted && id.ok();
    if (id.ok()) {
      ids.push_back(id.value());
    }
  }
  bool running = false;
  while (submitted && !running) {
    std::size_t open = 0;
    for (const TicketId id : ids) {
      const Result<PublishTicket> ticket = fabric.ticket(id);
      running = running || (ticket.ok() && ticket.value().state == TicketState::Running);
      open += ticket.ok() && ticket.value().state == TicketState::Pending ? 1u : 0u;
    }
    if (open == 0u) {
      break;
    }
  }

  StoppedInFlight out;
  std::thread first([&fabric]() { (void)fabric.shutdown(200); });
  while (!fabric.shutting_down()) {
    std::this_thread::yield();
  }
  const Status second = fabric.shutdown(201);
  out.pending_after_second = fabric.pending_tickets();
  first.join();
  installer.join();
  BPFAB_CHECK(submitted);
  BPFAB_CHECK(second.ok());
  for (const TicketId id : ids) {
    const Result<PublishTicket> ticket = fabric.ticket(id);
    BPFAB_REQUIRE(ticket.ok());
    out.tickets.push_back(ticket.value());
  }
  return out;
}

}  // namespace

// --- publishers -------------------------------------------------------------

BPFAB_TEST(contract_runtime, a_superseded_incarnation_never_publishes_again) {
  Host host;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation before_reboot = bpfab_test::test_incarnation(1u, 10u);
  const Incarnation after_reboot = bpfab_test::test_incarnation(2u, 11u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), before_reboot, 0));
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), after_reboot, 1));
  BPFAB_CHECK(host.fabric->register_publisher(SourceId(1u), before_reboot, 2).code() ==
              ErrorCode::StaleIncarnation);
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(1u, 1u, before_reboot), 100)) ==
              ErrorCode::StaleIncarnation);
  // The live incarnation is not disturbed, and the next one is welcome.
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(2u, 1u, after_reboot), 100)) ==
              ErrorCode::Ok);
  BPFAB_REQUIRE_OK(
      host.fabric->register_publisher(SourceId(1u), after_reboot.reincarnate().value(), 3));
}

BPFAB_TEST(contract_runtime, a_retired_incarnation_stays_retired) {
  Host host;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_REQUIRE_OK(host.fabric->retire_publisher(SourceId(1u), incarnation, 1));
  // A late repetition of the registration must not bring the publisher back.
  BPFAB_CHECK(host.fabric->register_publisher(SourceId(1u), incarnation, 2).code() ==
              ErrorCode::StaleIncarnation);
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(1u, 1u, incarnation), 100)) !=
              ErrorCode::Ok);
  const Incarnation next = incarnation.reincarnate().value();
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), next, 3));
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(2u, 1u, next), 100)) == ErrorCode::Ok);
}

BPFAB_TEST(contract_runtime, retired_publishers_do_not_block_new_ones) {
  Host host;
  host.config.max_publishers = 2;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  for (std::uint64_t source = 1; source <= 6u; ++source) {
    BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(source), incarnation, source));
    BPFAB_REQUIRE_OK(host.fabric->retire_publisher(SourceId(source), incarnation, source));
  }
  BPFAB_CHECK(host.fabric->publishers().size() == 2u);
  // The first one left the registry and is refused all the same.
  BPFAB_CHECK(host.fabric->register_publisher(SourceId(1u), incarnation, 9).code() ==
              ErrorCode::StaleIncarnation);
  // Live publishers are never displaced.
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(7u), incarnation, 9));
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(8u), incarnation, 9));
  BPFAB_REQUIRE_CODE(host.fabric->register_publisher(SourceId(9u), incarnation, 9),
                     ErrorCode::LimitExceeded);
}

// --- fences -----------------------------------------------------------------

BPFAB_TEST(contract_runtime, a_volatile_fence_dies_with_its_epoch) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-volatile");
  BPFAB_REQUIRE_OK(host.start());
  BPFAB_REQUIRE_OK(host.fabric->put_fence(make_fence(1u, false), 0));
  BPFAB_REQUIRE_OK(host.fabric->put_fence(make_fence(2u, true), 0));
  BPFAB_REQUIRE_OK(host.fabric->shutdown(1));
  for (int restart = 0; restart < 2; ++restart) {
    BPFAB_REQUIRE_OK(host.open());
    const std::vector<Fence> fences = host.fabric->fences();
    BPFAB_REQUIRE(fences.size() == 1u);
    BPFAB_CHECK(fences[0].id == FenceId(2u));
    BPFAB_CHECK(fences[0].epoch == host.fabric->epoch());
  }
  host.fabric.reset();
  DurableConfig durable;
  durable.directory = host.config.state_directory;
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(durable));
  BPFAB_CHECK(store.fence_count() == 1u);
}

BPFAB_TEST(contract_runtime, expired_fences_do_not_block_new_ones) {
  Host host;
  BPFAB_REQUIRE_OK(host.start());
  bool put = true;
  for (std::uint64_t id = 1; id <= FenceTable::kMaxFences; ++id) {
    put = put && host.fabric->put_fence(make_fence(id, false, 10), 0).ok();
  }
  BPFAB_REQUIRE(put);
  BPFAB_REQUIRE_CODE(host.fabric->put_fence(make_fence(9000u, false), 10),
                     ErrorCode::LimitExceeded);
  BPFAB_REQUIRE_OK(host.fabric->put_fence(make_fence(9000u, false), 11));
  BPFAB_CHECK(host.fabric->status().fences == 1u);

  Host durable;
  durable.config.state_directory = bpfab_test::make_scratch_directory("runtime-expired");
  BPFAB_REQUIRE_OK(durable.start());
  BPFAB_REQUIRE_OK(durable.fabric->put_fence(make_fence(1u, true, 10), 0));
  BPFAB_REQUIRE_OK(durable.fabric->put_fence(make_fence(2u, true), 11));
  BPFAB_REQUIRE_OK(durable.open());
  BPFAB_CHECK(durable.fabric->fences().size() == 1u);
}

// --- publishing -------------------------------------------------------------

BPFAB_TEST(contract_runtime, publishing_goes_on_after_a_crash_inside_a_publish) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-crash");
  {
    // What a process leaves behind that dies between intent and commit.
    DurableConfig durable;
    durable.directory = host.config.state_directory;
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(durable));
    BPFAB_REQUIRE_OK(store.establish_epoch(0));
    for (std::uint64_t id = 1; id <= 4u; ++id) {
      BPFAB_REQUIRE_OK(store.begin_attempt(AttemptId(id), 0));
    }
  }
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  for (std::uint64_t id = 1; id <= 4u; ++id) {
    BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(id, 1u, incarnation), 100)) ==
                ErrorCode::Ok);
  }
  // The attempts of the dead process stay ambiguous; nobody guesses.
  BPFAB_CHECK(host.fabric->status().ambiguous_attempts == 4u);
}

BPFAB_TEST(contract_runtime, a_publish_whose_commit_is_not_saved_changes_nothing) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-commit");
  // Epoch, boot, topology and policy take four records; the publish finds room
  // for its intent and its lineage but not for its commit.
  host.config.journal_limits.max_records = 6;
  host.config.journal_compaction_threshold = 0;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  const PressureSignal signal = host.signal(1u, 1u, incarnation);
  BPFAB_CHECK(outcome_code(host.fabric->publish(signal, 100)) == ErrorCode::LimitExceeded);
  // The repetition is not answered as if the first one had been applied.
  BPFAB_CHECK(outcome_code(host.fabric->publish(signal, 100)) == ErrorCode::LimitExceeded);
  const FabricStatus status = host.fabric->status();
  BPFAB_CHECK(status.signals_accepted == 0u);
  BPFAB_CHECK(status.signals_rejected == 2u);
  // Neither the commit nor the abort could be saved.
  BPFAB_CHECK(status.ambiguous_attempts == 1u);
}

BPFAB_TEST(contract_runtime, a_publish_without_room_in_the_ledger_applies_nothing) {
  Host host;
  host.config.ledger_application_capacity = 3;
  host.config.worker_threads = 1;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  for (std::uint64_t source = 1; source <= 3u; ++source) {
    BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(source), incarnation, 0));
  }
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(1u, 1u, incarnation), 100)) ==
              ErrorCode::Ok);
  // Two entries are needed and one is free.
  const PressureSignal refused = host.signal(2u, 2u, incarnation);
  BPFAB_CHECK(outcome_code(host.fabric->publish(refused, 100)) == ErrorCode::LimitExceeded);
  BPFAB_CHECK(outcome_code(host.fabric->publish(refused, 100)) == ErrorCode::LimitExceeded);
  BPFAB_REQUIRE_RESULT(id, host.fabric->publish_async(host.signal(3u, 3u, incarnation), 100));
  BPFAB_REQUIRE_OK(host.fabric->drain());
  BPFAB_REQUIRE_RESULT(ticket, host.fabric->ticket(id));
  BPFAB_CHECK(ticket.state == TicketState::Failed);
  BPFAB_CHECK(!ticket.committed);
  BPFAB_CHECK(host.fabric->status().signals_accepted == 1u);
}

BPFAB_TEST(contract_runtime, a_publish_that_was_cut_short_is_not_counted_as_applied) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-cut");
  // The first resource alone needs one hop record and four refusal records.
  host.policy.max_expansions = 2;
  host.policy.max_visited = 2;
  host.policy.max_records = 4;
  host.policy.max_path_records = 4;
  BPFAB_REQUIRE_OK(host.start());
  BPFAB_REQUIRE_OK(host.fabric->install_topology(
      {make_resource(1u), make_resource(2u), make_resource(3u, ProtectionClass::Sealed),
       make_resource(4u, ProtectionClass::None, ResourceClass::QueueGroup, false),
       make_resource(5u), make_resource(6u)},
      {make_edge(1u, 1u, 2u, 90000u), make_edge(2u, 1u, 3u, 90000u), make_edge(3u, 1u, 4u, 90000u),
       make_edge(4u, 1u, 5u, 100u),
       make_edge(5u, 1u, 6u, 90000u, 0u, 0u, EdgeFlags::of(EdgeFlagKind::RecoveryOnly))},
      0));
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  const Result<PropagationOutcome> outcome =
      host.fabric->publish(host.signal(1u, 1u, incarnation), 100);
  const bool applied =
      outcome.ok() && outcome.value().status.ok() && outcome.value().complete;
  const FabricStatus status = host.fabric->status();
  BPFAB_CHECK(status.signals_accepted == (applied ? 1u : 0u));
  BPFAB_CHECK(status.recovered_lineages == (applied ? 1u : 0u));
}

BPFAB_TEST(contract_runtime, a_batch_saves_and_counts_only_what_it_applied) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-batch");
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(2u), incarnation, 0));
  const PressureSignal stale =
      bpfab_test::make_signal(2u, 2u, 1u, host.fabric->topology()->digest(), Epoch(99), host.policy,
                              90000u, 100u, AuthorityLevel::Global, 8u, incarnation);
  BPFAB_REQUIRE_RESULT(outcome,
                       host.fabric->publish_batch({host.signal(1u, 1u, incarnation), stale}, 100));
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(host.fabric->status().recovered_lineages == 1u);
  const std::vector<PublisherRecord> publishers = host.fabric->publishers();
  BPFAB_REQUIRE(publishers.size() == 2u);
  BPFAB_CHECK(publishers[0].accepted == 1u);
  BPFAB_CHECK(publishers[0].rejected == 0u);
  BPFAB_CHECK(publishers[1].accepted == 0u);
  BPFAB_CHECK(publishers[1].rejected == 1u);
}

BPFAB_TEST(contract_runtime, one_unbound_signal_does_not_refuse_the_whole_batch) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-unbound");
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(2u), incarnation, 0));
  PressureSignal unbound = host.signal(2u, 2u, incarnation);
  unbound.lineage = Digest128{};
  const Result<PropagationOutcome> outcome =
      host.fabric->publish_batch({host.signal(1u, 1u, incarnation), unbound}, 100);
  BPFAB_REQUIRE(outcome_code(outcome) == ErrorCode::Ok);
  BPFAB_CHECK(outcome.value().rejections.size() == 1u);
  BPFAB_CHECK(host.fabric->status().signals_accepted == 1u);
  BPFAB_CHECK(host.fabric->status().signals_rejected == 1u);
}

BPFAB_TEST(contract_runtime, a_replay_is_not_counted_as_another_accepted_signal) {
  Host host;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  const PressureSignal signal = host.signal(1u, 1u, incarnation);
  for (int repeat = 0; repeat < 3; ++repeat) {
    BPFAB_CHECK(outcome_code(host.fabric->publish(signal, 100)) == ErrorCode::Ok);
  }
  BPFAB_CHECK(host.fabric->status().signals_accepted == 1u);
  BPFAB_CHECK(host.fabric->publishers().at(0).accepted == 1u);
}

BPFAB_TEST(contract_runtime, a_signal_from_an_unregistered_source_is_counted_as_refused) {
  Host host;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  const PressureSignal signal = host.signal(1u, 1u, incarnation);
  BPFAB_CHECK(outcome_code(host.fabric->publish(signal, 100)) == ErrorCode::NotFound);
  BPFAB_CHECK(host.fabric->status().signals_rejected == 1u);
  BPFAB_CHECK(outcome_code(host.fabric->publish_batch({signal, signal}, 100)) ==
              ErrorCode::NotFound);
  BPFAB_CHECK(host.fabric->status().signals_rejected == 3u);
}

// --- journal bounds ---------------------------------------------------------

BPFAB_TEST(contract_runtime, a_small_journal_never_stops_the_fabric) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-small");
  host.config.journal_limits.max_records = 64;
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  for (std::uint64_t round = 0; round < 3u; ++round) {
    BPFAB_REQUIRE_OK(host.start());
    BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
    for (std::uint64_t id = 1; id <= 60u; ++id) {
      BPFAB_REQUIRE_CODE(host.fabric->publish(host.signal(id, 1u, incarnation), 100),
                         ErrorCode::Ok);
    }
    for (std::uint64_t id = 1; id <= 60u; ++id) {
      BPFAB_REQUIRE_OK(host.fabric->put_fence(make_fence(id, true), 100));
      BPFAB_REQUIRE_OK(host.fabric->clear_fence(FenceId(id), 100));
      BPFAB_REQUIRE_OK(host.fabric->mark_revalidation_required(ResourceId(id), 100));
      BPFAB_REQUIRE_OK(host.fabric->clear_revalidation(ResourceId(id), 100));
    }
    BPFAB_REQUIRE_OK(host.fabric->shutdown(200));
    BPFAB_CHECK(host.fabric->epoch() == Epoch(round + 1u));
  }
}

BPFAB_TEST(contract_runtime, a_full_journal_can_be_opened_again) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-full");
  host.config.journal_limits.max_records = 32;
  {
    DurableConfig durable;
    durable.directory = host.config.state_directory;
    durable.journal_limits = host.config.journal_limits;
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(durable));
    BPFAB_REQUIRE_OK(store.establish_epoch(0));
    Fence fence = make_fence(7u, true);
    fence.epoch = store.state().epoch;
    Status status = Status::success();
    for (int i = 0; i < 64 && status.ok(); ++i) {
      status = store.put_fence(fence, 0);
    }
    BPFAB_REQUIRE_CODE(status, ErrorCode::LimitExceeded);
  }
  BPFAB_REQUIRE_OK(host.start());
  BPFAB_CHECK(host.fabric->epoch() == Epoch(2));
  BPFAB_CHECK(host.fabric->status().previous_epoch == Epoch(1));
  BPFAB_CHECK(host.fabric->fences().size() == 1u);
}

BPFAB_TEST(contract_runtime, a_durable_fabric_works_with_a_lineage_capacity_of_zero) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-zero");
  host.config.ledger_lineage_capacity = 0;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  for (std::uint64_t id = 1; id <= 3u; ++id) {
    BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(id, 1u, incarnation), 100)) ==
                ErrorCode::Ok);
  }
  BPFAB_CHECK(host.fabric->status().recovered_lineages == 1u);
}

// --- footprint --------------------------------------------------------------

BPFAB_TEST(contract_runtime, pressure_that_ended_needs_no_revalidation_after_a_restart) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-ended");
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_REQUIRE_OK(host.fabric->mark_revalidation_required(ResourceId(77u), 0));
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(1u, 1u, incarnation), 100)) ==
              ErrorCode::Ok);
  BPFAB_REQUIRE_OK(host.fabric->flush(100));
  const AuthorityVector authority =
      AuthorityVector::make_global(host.fabric->epoch(), host.policy.generation, 8u);
  BPFAB_CHECK(outcome_code(host.fabric->recover(SourceId(1u), ResourceId(1u), Generation::initial(),
                                                Magnitude::zero(), authority, 200)) ==
              ErrorCode::Ok);
  BPFAB_REQUIRE_OK(host.fabric->shutdown(200));
  BPFAB_REQUIRE_OK(host.open());
  // Only what was marked by hand is left.
  BPFAB_CHECK(host.fabric->revalidation_required() == std::vector<ResourceId>{ResourceId(77u)});
  // Pressure that is still applied stays listed, also when a flush follows the
  // shutdown.
  BPFAB_REQUIRE_OK(host.start());
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(2u, 1u, incarnation), 100)) ==
              ErrorCode::Ok);
  BPFAB_REQUIRE_OK(host.fabric->shutdown(200));
  BPFAB_REQUIRE_OK(host.fabric->flush(201));
  BPFAB_REQUIRE_OK(host.open());
  BPFAB_CHECK(host.fabric->revalidation_required().size() == 3u);
}

BPFAB_TEST(contract_runtime, a_footprint_that_does_not_fit_is_not_reported_as_saved) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-overflow");
  host.config.max_revalidation_entries = 2;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_REQUIRE_OK(host.fabric->mark_revalidation_required(ResourceId(77u), 0));
  BPFAB_CHECK(outcome_code(host.fabric->publish(host.signal(1u, 1u, incarnation), 100)) ==
              ErrorCode::Ok);
  // Two resources carry pressure and one place is left.
  BPFAB_REQUIRE_CODE(host.fabric->flush(100), ErrorCode::LimitExceeded);
}

// --- shutdown ---------------------------------------------------------------

BPFAB_TEST(contract_runtime, a_shutdown_that_could_not_save_is_not_a_success_the_second_time) {
  Host host;
  host.config.state_directory = bpfab_test::make_scratch_directory("runtime-unsaved");
  // Room for the start (four records) and one publish (three), not for the
  // footprint.
  host.config.journal_limits.max_records = 7;
  host.config.journal_compaction_threshold = 0;
  BPFAB_REQUIRE_OK(host.start());
  const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
  BPFAB_REQUIRE_OK(host.fabric->register_publisher(SourceId(1u), incarnation, 0));
  BPFAB_REQUIRE_CODE(host.fabric->publish(host.signal(1u, 1u, incarnation), 100), ErrorCode::Ok);
  BPFAB_CHECK(host.fabric->shutdown(200).code() == ErrorCode::LimitExceeded);
  BPFAB_CHECK(host.fabric->shutdown(201).code() == ErrorCode::LimitExceeded);
  BPFAB_CHECK(host.fabric->status().live_publishers == 0u);
}

BPFAB_TEST(contract_runtime, a_second_shutdown_returns_only_when_the_work_has_ended) {
  for (int round = 0; round < 3; ++round) {
    BPFAB_CHECK(stop_in_flight().pending_after_second == 0u);
  }
}

BPFAB_TEST(contract_runtime, a_publish_stopped_by_shutdown_is_reported_as_cancelled) {
  for (int round = 0; round < 3; ++round) {
    for (const PublishTicket& ticket : stop_in_flight().tickets) {
      BPFAB_CHECK((ticket.state == TicketState::Completed && ticket.committed &&
                   !ticket.cancelled) ||
                  (ticket.state == TicketState::Cancelled && !ticket.committed &&
                   ticket.cancelled && ticket.status.code() == ErrorCode::Cancelled));
    }
  }
}

BPFAB_TEST(contract_runtime, no_ticket_stays_pending_after_a_shutdown) {
  constexpr std::size_t kSubmitters = 16;
  // The gap between the cancellation and the end of the workers is short: many
  // rounds, each with threads that submit without a pause.
  std::size_t lost = 0;
  for (int round = 0; round < 1500 && lost == 0u; ++round) {
    Host host;
    host.config.worker_threads = 1;
    host.config.worker_queue_capacity = 1u << 16;
    host.config.max_tickets = 1u << 16;
    BPFAB_REQUIRE_OK(host.start());
    Fabric& fabric = *host.fabric;
    const Incarnation incarnation = bpfab_test::test_incarnation(1u, 10u);
    BPFAB_REQUIRE_OK(fabric.register_publisher(SourceId(1u), incarnation, 0));
    const PressureSignal signal = host.signal(1u, 1u, incarnation);
    std::atomic<std::size_t> submitted{0};
    std::vector<std::thread> submitters;
    for (std::size_t t = 0; t < kSubmitters; ++t) {
      submitters.emplace_back([&fabric, &signal, &submitted]() {
        while (fabric.publish_async(signal, 100).ok()) {
          submitted.fetch_add(1);
        }
      });
    }
    while (submitted.load() < 2u * kSubmitters) {
      std::this_thread::yield();
    }
    const Status stopped = fabric.shutdown(200);
    for (std::thread& submitter : submitters) {
      submitter.join();
    }
    BPFAB_CHECK(stopped.ok());
    lost = fabric.pending_tickets();
  }
  BPFAB_CHECK(lost == 0u);
}
