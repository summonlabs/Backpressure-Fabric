// Backpressure Fabric - documented promises of the propagation engine.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "backpressure/backpressure.hpp"
#include "framework.hpp"
#include "support.hpp"

using namespace backpressure;
using bpfab_test::build_chain;
using bpfab_test::build_topology;
using bpfab_test::find_hop;
using bpfab_test::find_node;
using bpfab_test::has_suppression;
using bpfab_test::mag;
using bpfab_test::make_edge;
using bpfab_test::make_resource;
using bpfab_test::run_propagation;
using bpfab_test::test_policy;

namespace {

constexpr std::uint32_t kFull = 100000u;

PressureSignal signal_at(const Topology& topo, const PropagationPolicy& policy, std::uint64_t id,
                         std::uint64_t source, std::uint64_t origin, std::uint32_t milli,
                         Tick tick = 100) {
  return bpfab_test::make_signal(id, source, origin, topo.digest(), Epoch(1), policy, milli, tick);
}

/// Same, with an exact Q0.16 magnitude.
PressureSignal raw_signal_at(const Topology& topo, const PropagationPolicy& policy,
                             std::uint64_t id, std::uint64_t source, std::uint64_t origin,
                             std::uint32_t raw, Tick tick) {
  PressureSignal signal = signal_at(topo, policy, id, source, origin, 50000u, tick);
  signal.observation =
      PressureObservation::observed(Magnitude::from_raw_q16_saturating(raw), policy.thresholds);
  signal.bind_lineage();
  return signal;
}

PropagationOutcome publish(const Topology& topo, const PropagationPolicy& policy,
                           PropagationLedger& ledger, std::vector<PressureSignal> signals,
                           Tick now = 100, const FenceTable* fences = nullptr) {
  return run_propagation(topo, policy, ledger, Epoch(1), now, std::move(signals), fences);
}

PropagationOutcome recover(const Topology& topo, const PropagationPolicy& policy,
                           PropagationLedger& ledger, std::uint64_t source, Magnitude residual,
                           Tick now, const AuthorityVector& authority = AuthorityVector::none()) {
  EngineContext ctx;
  ctx.topology = &topo;
  ctx.policy = &policy;
  ctx.ledger = &ledger;
  ctx.live_epoch = Epoch(1);
  RecoveryRequest request;
  request.id = PropagationId(900u);
  request.source = SourceId(source);
  request.origin = ResourceId(1u);
  request.origin_generation = Generation::initial();
  request.topology_digest = topo.digest();
  request.epoch = Epoch(1);
  request.now = now;
  request.residual = residual;
  request.authority = authority;
  return PropagationEngine::recover(ctx, request);
}

/// Exact number of edges an explanation reports as refused for one reason.
std::uint64_t refused(const PropagationExplanation& expl, SuppressionReason reason) {
  std::uint64_t count = 0;
  for (const SuppressedEdgeRecord& record : expl.suppressed) {
    if (record.reason == reason) {
      count += record.count;
    }
  }
  return count;
}

/// What every complete explanation of one signal has to satisfy.
void check_books(const PropagationOutcome& outcome) {
  BPFAB_REQUIRE(outcome.explanations.size() == 1u);
  const PropagationExplanation& expl = outcome.explanations[0];
  std::uint64_t refusals = 0;
  for (const SuppressedEdgeRecord& record : expl.suppressed) {
    refusals += record.count;
  }
  BPFAB_CHECK(refusals == outcome.counters.hops_suppressed);
  BPFAB_CHECK(expl.hops.size() == outcome.counters.hops_propagated);
  BPFAB_CHECK(outcome.counters.hops_considered ==
              outcome.counters.hops_propagated + outcome.counters.hops_suppressed);
  for (const HopRecord& hop : expl.hops) {
    const NodeOutcome* target = find_node(outcome, hop.to.value());
    BPFAB_CHECK(target != nullptr && target->received);
    const NodeOutcome* from = find_node(outcome, hop.from.value());
    BPFAB_CHECK(from != nullptr && from->forwarded);
  }
}

}  // namespace

// --- edges, fences and boundaries ------------------------------------------

BPFAB_TEST(contract_engine, a_barrier_edge_stops_pressure_behind_its_target) {
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u)},
                                            {make_edge(1u, 1u, 2u, 90000u, 0u, 0u,
                                                       EdgeFlags::of(EdgeFlagKind::Barrier)),
                                             make_edge(2u, 2u, 3u, 90000u)}));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  const NodeOutcome* target = find_node(outcome, 2u);
  BPFAB_REQUIRE(target != nullptr);
  BPFAB_CHECK(target->received);
  BPFAB_CHECK(!target->forwarded);
  BPFAB_CHECK(target->blocked_reason == SuppressionReason::ProtectedBoundary);
  BPFAB_CHECK(find_node(outcome, 3u) == nullptr);
  BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::ProtectedBoundary) == 1u);
}

BPFAB_TEST(contract_engine, a_provisional_edge_carries_no_pressure) {
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u)},
                                            {make_edge(1u, 1u, 2u, 90000u, 0u, 0u,
                                                       EdgeFlags::of(EdgeFlagKind::Provisional)),
                                             make_edge(2u, 1u, 3u, 90000u)}));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(find_node(outcome, 2u) == nullptr);
  BPFAB_CHECK(find_node(outcome, 3u) != nullptr);
  BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::UnauthorizedScope) == 1u);
  BPFAB_CHECK(outcome.counters.unauthorized_rejections == 1u);
}

BPFAB_TEST(contract_engine, a_fence_bound_to_a_generation_spares_the_others) {
  std::vector<DependencyEdge> edges = {make_edge(1u, 1u, 2u, 90000u), make_edge(2u, 2u, 3u, 90000u),
                                       make_edge(3u, 2u, 4u, 90000u)};
  edges[0].dependency_generation = Generation::from_raw(2u);
  edges[2].dependency_generation = Generation::from_raw(2u);
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                                             make_resource(4u)},
                                            edges));
  const PropagationPolicy policy = test_policy();
  const PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 90000u);

  Fence fence;
  fence.id = FenceId(7u);
  fence.resource = ResourceId(2u);
  fence.epoch = Epoch(1);
  fence.dependency_generation = Generation::from_raw(1u);

  // Ingress: the only edge into 2 has generation 2, the fence concerns 1.
  {
    FenceTable fences;
    fence.kind = FenceKind::RefuseIngress;
    BPFAB_REQUIRE_OK(fences.add(fence));
    PropagationLedger ledger(64, 64, 64);
    const PropagationOutcome outcome = publish(topo, policy, ledger, {signal}, 100, &fences);
    BPFAB_REQUIRE_OK(outcome.status);
    BPFAB_CHECK(find_node(outcome, 2u) != nullptr);
  }
  // Egress: 2 -> 3 has generation 1 and is refused, 2 -> 4 is not.
  {
    FenceTable fences;
    fence.kind = FenceKind::RefuseEgress;
    BPFAB_REQUIRE_OK(fences.add(fence));
    PropagationLedger ledger(64, 64, 64);
    const PropagationOutcome outcome = publish(topo, policy, ledger, {signal}, 100, &fences);
    BPFAB_REQUIRE_OK(outcome.status);
    BPFAB_CHECK(find_node(outcome, 3u) == nullptr);
    BPFAB_CHECK(find_node(outcome, 4u) != nullptr);
    BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::Fenced) == 1u);
    const NodeOutcome* middle = find_node(outcome, 2u);
    BPFAB_CHECK(middle != nullptr && middle->governing_fence == FenceId(7u));
  }
  // A fence bound to the live generation still refuses.
  {
    FenceTable fences;
    fence.kind = FenceKind::RefuseIngress;
    fence.dependency_generation = Generation::from_raw(2u);
    BPFAB_REQUIRE_OK(fences.add(fence));
    PropagationLedger ledger(64, 64, 64);
    const PropagationOutcome outcome = publish(topo, policy, ledger, {signal}, 100, &fences);
    BPFAB_REQUIRE_OK(outcome.status);
    BPFAB_CHECK(find_node(outcome, 2u) == nullptr);
  }
}

BPFAB_TEST(contract_engine, boundaries_and_fences_are_named_at_the_last_hop) {
  PropagationPolicy policy = test_policy();
  policy.max_hops = 1;
  {
    BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u),
                                               make_resource(2u, ProtectionClass::Barrier),
                                               make_resource(3u)},
                                              {make_edge(1u, 1u, 2u, 90000u),
                                               make_edge(2u, 2u, 3u, 90000u)}));
    PropagationLedger ledger(64, 64, 64);
    const PropagationOutcome outcome =
        publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
    BPFAB_REQUIRE_OK(outcome.status);
    const NodeOutcome* barrier = find_node(outcome, 2u);
    BPFAB_REQUIRE(barrier != nullptr);
    BPFAB_CHECK(barrier->blocked_reason == SuppressionReason::ProtectedBoundary);
    BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::ProtectedBoundary) == 1u);
  }
  {
    BPFAB_REQUIRE_RESULT(topo, build_chain(3u, 90000u));
    FenceTable fences;
    Fence fence;
    fence.id = FenceId(5u);
    fence.resource = ResourceId(2u);
    fence.kind = FenceKind::RefuseEgress;
    fence.epoch = Epoch(1);
    BPFAB_REQUIRE_OK(fences.add(fence));
    PropagationLedger ledger(64, 64, 64);
    const PropagationOutcome outcome = publish(
        topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)}, 100, &fences);
    BPFAB_REQUIRE_OK(outcome.status);
    const NodeOutcome* fenced = find_node(outcome, 2u);
    BPFAB_REQUIRE(fenced != nullptr);
    BPFAB_CHECK(fenced->blocked_reason == SuppressionReason::Fenced);
    BPFAB_CHECK(fenced->governing_fence == FenceId(5u));
  }
}

BPFAB_TEST(contract_engine, a_fence_refusal_is_counted_once_per_edge) {
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                                             make_resource(4u)},
                                            {make_edge(1u, 1u, 2u, 90000u), make_edge(2u, 2u, 3u, 90000u),
                                             make_edge(3u, 2u, 4u, 90000u)}));
  const PropagationPolicy policy = test_policy();
  FenceTable fences;
  Fence fence;
  fence.id = FenceId(5u);
  fence.resource = ResourceId(2u);
  fence.kind = FenceKind::RefuseEgress;
  fence.epoch = Epoch(1);
  BPFAB_REQUIRE_OK(fences.add(fence));
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome = publish(
      topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)}, 100, &fences);
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::Fenced) == 2u);
  BPFAB_CHECK(outcome.counters.fence_rejections == 2u);
}

BPFAB_TEST(contract_engine, contradictory_pins_are_refused_in_any_order) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  DependencyPin live;
  live.edge = EdgeId(1u);
  live.generation = Generation::initial();
  DependencyPin stale = live;
  stale.generation = Generation::from_raw(9u);
  for (const bool stale_first : {true, false}) {
    PropagationLedger ledger(64, 64, 64);
    const std::vector<DependencyPin> pins =
        stale_first ? std::vector<DependencyPin>{stale, live} : std::vector<DependencyPin>{live, stale};
    const PropagationOutcome outcome =
        run_propagation(topo, policy, ledger, Epoch(1), 100,
                        {signal_at(topo, policy, 1u, 1u, 1u, 90000u)}, nullptr, 1u, 0u, pins);
    BPFAB_REQUIRE_OK(outcome.status);
    BPFAB_CHECK(find_node(outcome, 2u) == nullptr);
    BPFAB_CHECK(outcome.counters.stale_rejections == 1u);
  }
}

// --- amplification ---------------------------------------------------------

BPFAB_TEST(contract_engine, cumulative_gain_never_passes_the_granted_bound) {
  const auto amplifying = [](std::uint64_t id, std::uint32_t raw) {
    DependencyEdge edge = make_edge(id, id, id + 1u, kFull, 0u, 0u,
                                    EdgeFlags::of(EdgeFlagKind::Amplifying), 200000u);
    edge.amplification = Gain::from_raw(raw).value();
    return edge;
  };
  const std::uint32_t bound = 98304u;  // 1.5
  PropagationPolicy policy = test_policy();
  policy.allow_amplification = true;
  policy.max_cumulative_gain = Gain::from_raw(bound).value();

  SplitMix64 rng(153u);
  for (std::uint32_t round = 0; round < 200u; ++round) {
    // The first round is the smallest pair whose product lies just above 1.5.
    const std::uint32_t steps = round == 0u ? 2u : 2u + static_cast<std::uint32_t>(rng.next_bounded(3u));
    std::vector<Resource> resources = {make_resource(1u)};
    std::vector<DependencyEdge> edges;
    for (std::uint32_t i = 1; i <= steps; ++i) {
      resources.push_back(make_resource(i + 1u));
      edges.push_back(amplifying(
          i, round == 0u ? 80265u : 65537u + static_cast<std::uint32_t>(rng.next_bounded(14000u))));
    }
    BPFAB_REQUIRE_RESULT(topo, build_topology(resources, edges));
    PropagationLedger ledger(64, 64, 64);
    PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 25000u);
    signal.authority.amplification_authorized = true;
    signal.authority.max_gain = Gain::from_raw(bound).value();
    signal.bind_lineage();
    const PropagationOutcome outcome = publish(topo, policy, ledger, {signal});
    BPFAB_REQUIRE_OK(outcome.status);
    const std::uint64_t seed = Potential::from_magnitude(signal.observation.magnitude()).raw();
    BPFAB_CHECK(!outcome.explanations[0].hops.empty());
    for (const HopRecord& hop : outcome.explanations[0].hops) {
      BPFAB_CHECK(hop.potential_after.raw() * 65536u <= seed * bound);
      BPFAB_CHECK(hop.cumulative_gain_q16 <= bound);
    }
  }
}

BPFAB_TEST(contract_engine, hop_records_name_the_gain_that_was_applied) {
  // 1 -> 2 amplifies, 2 -> 3 does not, 3 -> 4 declares a gain without the flag.
  const DependencyEdge unflagged =
      make_edge(3u, 3u, 4u, 50000u, 0u, 0u, EdgeFlags::none(), 150000u);
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                                             make_resource(4u)},
                                            {make_edge(1u, 1u, 2u, kFull, 0u, 0u,
                                                       EdgeFlags::of(EdgeFlagKind::Amplifying), 150000u),
                                             make_edge(2u, 2u, 3u, 50000u), unflagged}));
  PropagationPolicy policy = test_policy();
  policy.allow_amplification = true;
  policy.max_cumulative_gain = Gain::from_percent_milli(200000u).value();
  PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 40000u);
  signal.authority.amplification_authorized = true;
  signal.authority.max_gain = Gain::from_percent_milli(200000u).value();
  signal.bind_lineage();
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome = publish(topo, policy, ledger, {signal});
  BPFAB_REQUIRE_OK(outcome.status);
  const PropagationExplanation& expl = outcome.explanations[0];
  const HopRecord* first = find_hop(expl, 1u, 2u);
  const HopRecord* second = find_hop(expl, 2u, 3u);
  const HopRecord* third = find_hop(expl, 3u, 4u);
  BPFAB_REQUIRE(first != nullptr && second != nullptr && third != nullptr);
  BPFAB_CHECK(first->verdict == HopVerdict::Amplified);
  BPFAB_CHECK(second->verdict == HopVerdict::Propagated);
  BPFAB_CHECK(third->verdict == HopVerdict::Propagated);
  BPFAB_CHECK(third->gain.is_unity());

  // An amplifying edge that is refused amplified nothing.
  policy.min_propagatable = mag(90000u);
  PressureSignal weak = signal;
  weak.id = SignalId(2u);
  weak.bind_lineage();
  PropagationLedger second_ledger(64, 64, 64);
  const PropagationOutcome damped = publish(topo, policy, second_ledger, {weak});
  BPFAB_REQUIRE_OK(damped.status);
  BPFAB_CHECK(damped.counters.hops_propagated == 0u);
  BPFAB_CHECK(damped.counters.amplifications == 0u);
  BPFAB_CHECK(!damped.explanations[0].amplification_used);
}

// --- budgets and explanation -----------------------------------------------

BPFAB_TEST(contract_engine, a_valid_policy_explains_every_decision_completely) {
  BPFAB_REQUIRE_RESULT(
      topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                            make_resource(4u, ProtectionClass::Sealed)},
                           {make_edge(1u, 1u, 2u, 0u),
                            make_edge(2u, 1u, 3u, 90000u, 0u, 0u, EdgeFlags::of(EdgeFlagKind::RecoveryOnly)),
                            make_edge(3u, 1u, 4u, 90000u)}));
  PropagationPolicy policy = test_policy();
  policy.max_expansions = 1;
  policy.max_visited = 1;
  policy.max_records = 2;
  policy.max_path_records = 1;
  BPFAB_REQUIRE_OK(policy.validate());
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(outcome.complete);
  BPFAB_CHECK(!outcome.explanations[0].truncated);
  BPFAB_CHECK(outcome.explanations[0].suppressed.size() == 3u);
  BPFAB_CHECK(ledger.lineage_count() == 1u);
  check_books(outcome);
}

BPFAB_TEST(contract_engine, accepted_edges_deliver_when_the_expansion_budget_ends) {
  std::vector<Resource> resources = {make_resource(1u)};
  std::vector<DependencyEdge> edges;
  for (std::uint64_t i = 2; i <= 6u; ++i) {
    resources.push_back(make_resource(i));
    edges.push_back(make_edge(i, 1u, i, 90000u));
  }
  BPFAB_REQUIRE_RESULT(topo, build_topology(resources, edges));
  PropagationPolicy policy = test_policy();
  policy.max_expansions = 2;
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(outcome.counters.hops_propagated == 2u);
  BPFAB_CHECK(outcome.counters.nodes_settled == 3u);
  BPFAB_CHECK(find_node(outcome, 2u) != nullptr);
  BPFAB_CHECK(find_node(outcome, 3u) != nullptr);
  BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::ExpansionBudgetExhausted) == 3u);
  check_books(outcome);
}

BPFAB_TEST(contract_engine, edges_cut_off_by_the_settlement_budget_are_refused) {
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                                             make_resource(4u)},
                                            {make_edge(1u, 1u, 2u, 90000u, 0u, 100u),
                                             make_edge(2u, 1u, 3u, 80000u, 0u, 100u),
                                             make_edge(3u, 1u, 4u, 70000u, 0u, 100u)}));
  PropagationPolicy policy = test_policy();
  policy.max_visited = 2;
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(find_node(outcome, 2u) != nullptr);
  BPFAB_CHECK(find_node(outcome, 3u) == nullptr);
  BPFAB_CHECK(outcome.counters.hops_propagated == 1u);
  BPFAB_CHECK(refused(outcome.explanations[0], SuppressionReason::VisitedBudgetExhausted) == 2u);
  check_books(outcome);

  // An edge that delivered nothing did not start a cooldown either.
  BPFAB_CHECK(!ledger.damping(ResourceId(3u), EdgeId(2u)).present);
  policy.max_visited = 512;
  const PropagationOutcome repeat =
      publish(topo, policy, ledger, {signal_at(topo, policy, 2u, 1u, 1u, 90000u, 110)}, 110);
  BPFAB_REQUIRE_OK(repeat.status);
  BPFAB_CHECK(find_node(repeat, 3u) != nullptr);
}

BPFAB_TEST(contract_engine, truncation_is_reported_for_the_signal_it_concerns) {
  // A chain 1 -> ... -> 6 that needs more than two records, and a lone resource.
  std::vector<Resource> resources;
  std::vector<DependencyEdge> edges;
  for (std::uint64_t i = 1; i <= 7u; ++i) {
    resources.push_back(make_resource(i));
    if (i < 6u) {
      edges.push_back(make_edge(i, i, i + 1u, 90000u));
    }
  }
  BPFAB_REQUIRE_RESULT(topo, build_topology(resources, edges));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      run_propagation(topo, policy, ledger, Epoch(1), 100,
                      {signal_at(topo, policy, 1u, 1u, 1u, 90000u),
                       signal_at(topo, policy, 2u, 2u, 7u, 90000u)},
                      nullptr, 1u, 2u);
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(!outcome.complete);
  BPFAB_REQUIRE(outcome.explanations.size() == 2u);
  BPFAB_CHECK(outcome.explanations[0].truncated);
  BPFAB_CHECK(!outcome.explanations[1].truncated);
}

BPFAB_TEST(contract_engine, the_path_record_bound_limits_the_path) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(6u, 90000u));
  PropagationPolicy policy = test_policy();
  policy.max_path_records = 2;
  BPFAB_REQUIRE_OK(policy.validate());
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(find_node(outcome, 3u) != nullptr);
  BPFAB_CHECK(find_node(outcome, 4u) == nullptr);
  BPFAB_CHECK(has_suppression(outcome.explanations[0], SuppressionReason::MaxHops));
}

BPFAB_TEST(contract_engine, equal_paths_are_won_by_the_first_one_found) {
  // All predecessors are equally strong and settle in the order of identity.
  for (std::uint64_t width = 2; width <= 24u; ++width) {
    std::vector<Resource> resources = {make_resource(1u), make_resource(100u)};
    std::vector<DependencyEdge> edges;
    for (std::uint64_t i = 2; i < 2u + width; ++i) {
      resources.push_back(make_resource(i));
      edges.push_back(make_edge(i, 1u, i, kFull));
      edges.push_back(make_edge(100u + i, i, 100u, 90000u));
    }
    BPFAB_REQUIRE_RESULT(topo, build_topology(resources, edges));
    const PropagationPolicy policy = test_policy();
    PropagationLedger ledger(64, 64, 64);
    const PropagationOutcome outcome =
        publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
    BPFAB_REQUIRE_OK(outcome.status);
    const NodeOutcome* target = find_node(outcome, 100u);
    BPFAB_REQUIRE(target != nullptr);
    BPFAB_CHECK_MSG(target->parent == ResourceId(2u), target->parent.value());
    BPFAB_CHECK(target->parent_edge == EdgeId(102u));
  }
}

BPFAB_TEST(contract_engine, fingerprints_cover_the_whole_explanation_and_outcome) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(3u, 90000u));
  PropagationPolicy policy = test_policy();
  policy.max_hops = 1;
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome =
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_REQUIRE(outcome.explanations.size() == 1u && outcome.nodes.size() == 2u);
  BPFAB_REQUIRE(!outcome.explanations[0].suppressed.empty());

  PropagationExplanation count = outcome.explanations[0];
  count.suppressed[0].count += 5u;
  count.finalize();
  BPFAB_CHECK(count.fingerprint != outcome.explanations[0].fingerprint);
  PropagationExplanation counters = outcome.explanations[0];
  ++counters.counters.loop_preventions;
  counters.finalize();
  BPFAB_CHECK(counters.fingerprint != outcome.explanations[0].fingerprint);

  const auto differs = [&](auto&& change) {
    PropagationOutcome other = outcome;
    change(other);
    other.finalize();
    return other.fingerprint != outcome.fingerprint;
  };
  BPFAB_CHECK(differs([](PropagationOutcome& o) { o.nodes[1].parent = ResourceId(9u); }));
  BPFAB_CHECK(differs([](PropagationOutcome& o) { o.nodes[1].parent_edge = EdgeId(9u); }));
  BPFAB_CHECK(differs([](PropagationOutcome& o) { o.nodes[1].strongest_single = Magnitude::full(); }));
  BPFAB_CHECK(differs([](PropagationOutcome& o) { o.nodes[1].governing_fence = FenceId(9u); }));
  BPFAB_CHECK(differs(
      [](PropagationOutcome& o) { o.nodes[1].blocked_reason = SuppressionReason::Fenced; }));
  BPFAB_CHECK(differs(
      [](PropagationOutcome& o) { o.nodes[1].contributions[0].source = SourceId(9u); }));
  BPFAB_CHECK(differs([](PropagationOutcome& o) { ++o.counters.fence_rejections; }));
}

BPFAB_TEST(contract_engine, severity_never_overstates_the_measurement_under_the_policy) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, 90000u));
  PropagationPolicy policy = test_policy();
  // Built with the default bands, where 80 percent is High.
  const PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 80000u);
  policy.thresholds.elevated_milli = 85000u;
  policy.thresholds.high_milli = 90000u;
  policy.thresholds.critical_milli = 95000u;
  policy.thresholds.exhausted_milli = 99000u;
  BPFAB_REQUIRE_OK(policy.validate());
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome = publish(topo, policy, ledger, {signal});
  BPFAB_REQUIRE_OK(outcome.status);
  const NodeOutcome* origin = find_node(outcome, 1u);
  BPFAB_REQUIRE(origin != nullptr);
  BPFAB_CHECK(origin->severity == Severity::Nominal);
  BPFAB_CHECK(outcome.explanations[0].source_severity == Severity::Nominal);
}

BPFAB_TEST(contract_engine, peak_depth_counts_every_source) {
  // Source 1 reaches 2 in one hop with more pressure than source 2 in two hops.
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                                             make_resource(4u)},
                                            {make_edge(1u, 1u, 2u, 90000u), make_edge(2u, 3u, 4u, 90000u),
                                             make_edge(3u, 4u, 2u, 90000u)}));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome outcome = publish(topo, policy, ledger,
                                             {signal_at(topo, policy, 1u, 1u, 1u, 90000u),
                                              signal_at(topo, policy, 2u, 2u, 3u, 30000u)});
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(outcome.peak_depth == 2u);
}

// --- independent calculation -----------------------------------------------

BPFAB_TEST(contract_engine, tight_budgets_agree_with_a_plain_calculation) {
  struct Candidate {
    std::uint64_t potential;
    std::uint32_t depth;
    std::uint64_t node;
    std::uint64_t parent;
    std::uint64_t edge;
  };
  for (std::uint64_t seed = 1; seed <= 60u; ++seed) {
    SplitMix64 rng(seed * 977u);
    constexpr std::uint64_t kNodes = 24;
    std::vector<Resource> resources;
    std::vector<DependencyEdge> edges;
    for (std::uint64_t i = 1; i <= kNodes; ++i) {
      resources.push_back(make_resource(i));
      for (std::uint64_t j = 1; j <= kNodes; ++j) {
        if (rng.next_bounded(100u) < 12u) {
          // Few distinct factors, so that equal potentials do occur.
          const std::uint32_t factor = 25000u * static_cast<std::uint32_t>(rng.next_bounded(5u));
          edges.push_back(make_edge(i * 100u + j, i, j, factor));
        }
      }
    }
    BPFAB_REQUIRE_RESULT(topo, build_topology(resources, edges));
    PropagationPolicy policy = test_policy();
    policy.max_hops = 5;
    policy.max_fanout = 2u + static_cast<std::uint32_t>(rng.next_bounded(3u));
    policy.max_expansions = 4u + static_cast<std::uint32_t>(rng.next_bounded(20u));
    policy.max_visited = 3u + static_cast<std::uint32_t>(rng.next_bounded(12u));
    policy.max_records = policy.max_expansions + policy.max_visited;
    policy.max_path_records = policy.max_records;
    BPFAB_REQUIRE_OK(policy.validate());

    PropagationLedger ledger(256, 256, 256);
    const PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 90000u);
    const PropagationOutcome outcome = publish(topo, policy, ledger, {signal});
    BPFAB_REQUIRE_OK(outcome.status);
    BPFAB_CHECK(outcome.complete);
    check_books(outcome);

    // The rules of the README, spelled out over plain lists.
    std::vector<Candidate> open = {
        {static_cast<std::uint64_t>(signal.observation.magnitude().raw()) << 16u, 0u, 1u, 0u, 0u}};
    std::vector<Candidate> settled;
    std::uint32_t expansions = 0;
    const auto is_settled = [&](std::uint64_t node) {
      return std::any_of(settled.begin(), settled.end(),
                         [&](const Candidate& c) { return c.node == node; });
    };
    while (!open.empty() && settled.size() < policy.max_visited) {
      // min_element keeps the first of equals: the path found first.
      const auto best = std::min_element(
          open.begin(), open.end(), [](const Candidate& a, const Candidate& b) {
            if (a.potential != b.potential) {
              return a.potential > b.potential;
            }
            return a.depth != b.depth ? a.depth < b.depth : a.node < b.node;
          });
      const Candidate current = *best;
      open.erase(best);
      if (is_settled(current.node)) {
        continue;
      }
      settled.push_back(current);
      if (current.depth >= policy.max_hops) {
        continue;
      }
      std::uint32_t fanout = 0;
      for (std::uint64_t to = 1; to <= kNodes; ++to) {
        const DependencyEdge* edge = topo.find_edge(EdgeId(current.node * 100u + to));
        if (edge == nullptr || fanout >= policy.max_fanout || expansions >= policy.max_expansions ||
            is_settled(to)) {
          continue;
        }
        const std::uint64_t next = (current.potential * edge->attenuation.q16().raw()) >> 16u;
        if (next == 0u ||
            next < static_cast<std::uint64_t>(policy.min_propagatable.raw()) << 16u) {
          continue;
        }
        open.push_back(Candidate{next, current.depth + 1u, to, current.node, edge->id.value()});
        ++fanout;
        ++expansions;
      }
    }

    BPFAB_CHECK(outcome.nodes.size() == settled.size());
    for (const Candidate& c : settled) {
      const NodeOutcome* node = find_node(outcome, c.node);
      BPFAB_REQUIRE(node != nullptr);
      BPFAB_CHECK(node->applied == Potential::from_raw(c.potential).to_magnitude());
      BPFAB_CHECK(node->best_depth == c.depth);
      if (c.depth > 0u) {
        BPFAB_CHECK(node->parent == ResourceId(c.parent));
        BPFAB_CHECK(node->parent_edge == EdgeId(c.edge));
      }
    }
  }
}

// --- aggregation -----------------------------------------------------------

BPFAB_TEST(contract_engine, the_aggregate_covers_more_than_sixteen_sources) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, kFull));
  PropagationPolicy policy = test_policy();
  policy.max_sources = 32;
  std::vector<PressureSignal> signals;
  std::uint64_t sum = 0;
  for (std::uint64_t s = 1; s <= 20u; ++s) {
    signals.push_back(signal_at(topo, policy, s, s, 1u, s == 20u ? 60000u : 2000u));
    sum += signals.back().observation.magnitude().raw();
  }
  PropagationLedger ledger(64, 256, 64);
  const PropagationOutcome strongest = publish(topo, policy, ledger, signals);
  BPFAB_REQUIRE_OK(strongest.status);
  const NodeOutcome* node = find_node(strongest, 2u);
  BPFAB_REQUIRE(node != nullptr);
  BPFAB_CHECK(node->contribution_count == 20u);
  BPFAB_CHECK(node->applied == signals.back().observation.magnitude());

  policy.aggregation = AggregationRule::SaturatingSum;
  PropagationLedger second_ledger(64, 256, 64);
  const PropagationOutcome total = publish(topo, policy, second_ledger, signals);
  BPFAB_REQUIRE_OK(total.status);
  node = find_node(total, 2u);
  BPFAB_REQUIRE(node != nullptr);
  BPFAB_CHECK(node->applied.raw() == sum);
}

BPFAB_TEST(contract_engine, every_source_of_a_batch_recovers_its_own_pressure) {
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u)},
                                            {make_edge(1u, 1u, 3u, 90000u), make_edge(2u, 2u, 3u, 90000u)}));
  const PropagationPolicy policy = test_policy();
  const std::vector<PressureSignal> signals = {signal_at(topo, policy, 1u, 1u, 1u, 80000u),
                                               signal_at(topo, policy, 2u, 2u, 2u, 40000u)};
  PropagationLedger batch(64, 64, 64);
  BPFAB_REQUIRE_OK(publish(topo, policy, batch, signals).status);
  PropagationLedger single(64, 64, 64);
  BPFAB_REQUIRE_OK(publish(topo, policy, single, {signals[0]}).status);
  BPFAB_REQUIRE_OK(publish(topo, policy, single, {signals[1]}).status);

  // Together or one by one: the same sources apply the same pressure.
  BPFAB_CHECK(batch.application_count() == single.application_count());
  single.for_each_application(
      [&](const SourceResourceKey& key, const PropagationLedger::ApplicationRecord& record) {
        BPFAB_CHECK(batch.application(key.source, key.resource).magnitude == record.magnitude);
      });

  // Source 1 recovers; what source 2 applies at the shared resource remains.
  BPFAB_REQUIRE_OK(recover(topo, policy, batch, 1u, Magnitude::zero(), 200).status);
  BPFAB_CHECK(batch.application(SourceId(1u), ResourceId(3u)).magnitude.is_zero());
  BPFAB_CHECK(!batch.application(SourceId(2u), ResourceId(3u)).magnitude.is_zero());
}

// --- ledger ----------------------------------------------------------------

BPFAB_TEST(contract_engine, a_refused_propagation_leaves_the_ledger_unchanged) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(4u, 90000u));
  const PropagationPolicy policy = test_policy();
  const PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 90000u);
  PropagationLedger ledger(64, 3, 64);
  const PropagationOutcome planned = run_propagation(topo, policy, ledger, Epoch(1), 100, {signal},
                                                     nullptr, 1u, 0u, {}, true);
  BPFAB_CHECK(planned.status.code() == ErrorCode::LimitExceeded);
  // Twice: a refused signal must not turn into an accepted replay.
  for (int attempt = 0; attempt < 2; ++attempt) {
    const PropagationOutcome outcome = publish(topo, policy, ledger, {signal});
    BPFAB_CHECK(outcome.status.code() == ErrorCode::LimitExceeded);
    BPFAB_CHECK(!outcome.complete);
    BPFAB_CHECK(ledger.lineage_count() == 0u);
    BPFAB_CHECK(ledger.application_count() == 0u);
    BPFAB_CHECK(ledger.damping_count() == 0u);
  }
  BPFAB_CHECK(ledger.application_rejections() >= 1u);
}

BPFAB_TEST(contract_engine, a_refused_signal_of_a_batch_stays_refused) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  const PressureSignal good = signal_at(topo, policy, 1u, 1u, 1u, 90000u);
  const PressureSignal lost = signal_at(topo, policy, 2u, 2u, 99u, 90000u);
  const PropagationOutcome batch = publish(topo, policy, ledger, {good, lost});
  BPFAB_REQUIRE_OK(batch.status);
  BPFAB_CHECK(batch.counters.signals_rejected == 1u);
  BPFAB_CHECK(ledger.has_lineage(good.lineage));
  BPFAB_CHECK(!ledger.has_lineage(lost.lineage));
  BPFAB_REQUIRE_CODE(publish(topo, policy, ledger, {lost}).status, ErrorCode::NotFound);
}

BPFAB_TEST(contract_engine, a_repeated_batch_is_idempotent) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  const PressureSignal good = signal_at(topo, policy, 1u, 1u, 1u, 90000u);
  const PressureSignal lost = signal_at(topo, policy, 2u, 2u, 99u, 90000u);
  PressureSignal expired = signal_at(topo, policy, 3u, 3u, 1u, 90000u);
  expired.valid_until = 50;
  expired.bind_lineage();
  BPFAB_REQUIRE_OK(publish(topo, policy, ledger, {good, expired}).status);
  const PropagationOutcome repeat = publish(topo, policy, ledger, {good, expired});
  BPFAB_REQUIRE_OK(repeat.status);
  BPFAB_CHECK(repeat.counters.signals_idempotent == 1u);
  BPFAB_CHECK(repeat.counters.signals_rejected == 1u);
  BPFAB_REQUIRE_OK(publish(topo, policy, ledger, {good, lost}).status);
}

// --- damping ---------------------------------------------------------------

BPFAB_TEST(contract_engine, a_cooldown_holds_when_the_damping_ledger_is_full) {
  // Two undamped edges come first and would use up the whole ledger.
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u), make_resource(3u),
                                             make_resource(4u)},
                                            {make_edge(1u, 1u, 2u, 90000u), make_edge(2u, 1u, 3u, 90000u),
                                             make_edge(3u, 1u, 4u, 90000u, 0u, 100u)}));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 2);
  BPFAB_REQUIRE_OK(
      publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 80000u, 100)}, 100).status);
  const PropagationOutcome repeat =
      publish(topo, policy, ledger, {signal_at(topo, policy, 2u, 1u, 1u, 80000u, 110)}, 110);
  BPFAB_REQUIRE_OK(repeat.status);
  BPFAB_CHECK(find_node(repeat, 2u) != nullptr);
  BPFAB_CHECK(find_node(repeat, 4u) == nullptr);
  const PropagationOutcome later =
      publish(topo, policy, ledger, {signal_at(topo, policy, 3u, 1u, 1u, 80000u, 300)}, 300);
  BPFAB_REQUIRE_OK(later.status);
  BPFAB_CHECK(find_node(later, 4u) != nullptr);

  // Windows that are all open leave no room: refused, and nothing is written.
  BPFAB_REQUIRE_RESULT(damped, build_topology({make_resource(1u), make_resource(2u), make_resource(3u)},
                                              {make_edge(1u, 1u, 2u, 90000u, 0u, 100u),
                                               make_edge(2u, 1u, 3u, 90000u, 0u, 100u)}));
  PropagationLedger small_ledger(64, 64, 1);
  const PropagationOutcome refusal =
      publish(damped, policy, small_ledger, {signal_at(damped, policy, 4u, 1u, 1u, 80000u)});
  BPFAB_REQUIRE_CODE(refusal.status, ErrorCode::LimitExceeded);
  BPFAB_CHECK(small_ledger.lineage_count() == 0u && small_ledger.application_count() == 0u);
}

BPFAB_TEST(contract_engine, simultaneous_crossings_damp_alike_in_any_order) {
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u)},
                                            {make_edge(1u, 1u, 2u, 90000u, 0u, 100u)}));
  const PropagationPolicy policy = test_policy();
  const PressureSignal strong = signal_at(topo, policy, 1u, 1u, 1u, 80000u);
  const PressureSignal weak = signal_at(topo, policy, 2u, 2u, 1u, 30000u);
  for (const bool strong_first : {true, false}) {
    PropagationLedger ledger(64, 64, 64);
    const std::vector<PressureSignal> signals =
        strong_first ? std::vector<PressureSignal>{strong, weak} : std::vector<PressureSignal>{weak, strong};
    BPFAB_REQUIRE_OK(publish(topo, policy, ledger, signals).status);
    const PropagationOutcome repeat =
        publish(topo, policy, ledger, {signal_at(topo, policy, 3u, 3u, 1u, 60000u, 110)}, 110);
    BPFAB_REQUIRE_OK(repeat.status);
    BPFAB_CHECK(find_node(repeat, 2u) == nullptr);
  }
}

BPFAB_TEST(contract_engine, a_repeat_stronger_by_exactly_the_delta_is_accepted) {
  struct Repeat {
    std::uint32_t raw;
    bool accepted;
  };
  BPFAB_REQUIRE_RESULT(topo, build_topology({make_resource(1u), make_resource(2u)},
                                            {make_edge(1u, 1u, 2u, kFull, 0u, 100u)}));
  PropagationPolicy policy = test_policy();
  policy.hysteresis_delta = Magnitude::from_raw_q16_saturating(4000u);
  const std::vector<Repeat> repeats = {
      {30000u, false}, {33999u, false}, {34000u, true}, {34001u, true}};
  std::uint64_t id = 10;
  for (const Repeat& repeat : repeats) {
    PropagationLedger ledger(64, 64, 64);
    BPFAB_REQUIRE_OK(
        publish(topo, policy, ledger, {raw_signal_at(topo, policy, 1u, 1u, 1u, 30000u, 100)}, 100)
            .status);
    ++id;
    const PropagationOutcome outcome = publish(
        topo, policy, ledger, {raw_signal_at(topo, policy, id, 1u, 1u, repeat.raw, 110)}, 110);
    BPFAB_REQUIRE_OK(outcome.status);
    BPFAB_CHECK_MSG((find_node(outcome, 2u) != nullptr) == repeat.accepted, repeat.raw);
  }
}

// --- recovery --------------------------------------------------------------

BPFAB_TEST(contract_engine, frequent_recovery_decays_like_a_single_one) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(3u, 90000u));
  PropagationPolicy policy = test_policy();
  policy.recovery_decay.per_step = Q16::from_percent_milli(90000u).value();
  policy.recovery_decay.step_ticks = 10;
  policy.recovery_decay.max_steps = 64;
  SplitMix64 rng(4711u);
  for (std::uint32_t round = 0; round < 50u; ++round) {
    PropagationLedger often(64, 64, 64);
    PropagationLedger once(64, 64, 64);
    const PressureSignal signal = signal_at(topo, policy, 1u, 1u, 1u, 90000u, 100);
    BPFAB_REQUIRE_OK(publish(topo, policy, often, {signal}, 100).status);
    BPFAB_REQUIRE_OK(publish(topo, policy, once, {signal}, 100).status);
    Tick now = 100;
    for (std::uint32_t i = 0; i < 40u; ++i) {
      now += 1u + rng.next_bounded(9u);
      BPFAB_REQUIRE_OK(recover(topo, policy, often, 1u, Magnitude::full(), now).status);
    }
    BPFAB_REQUIRE_OK(recover(topo, policy, once, 1u, Magnitude::full(), now).status);
    for (std::uint64_t r = 1; r <= 3u; ++r) {
      const Magnitude decayed = often.application(SourceId(1u), ResourceId(r)).magnitude;
      BPFAB_CHECK(decayed == once.application(SourceId(1u), ResourceId(r)).magnitude);
      BPFAB_CHECK(decayed < signal.observation.magnitude());
    }
  }
}

BPFAB_TEST(contract_engine, recovered_pressure_frees_the_ledger) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 2, 64);
  for (std::uint64_t source = 1; source <= 5u; ++source) {
    BPFAB_REQUIRE_OK(
        publish(topo, policy, ledger, {signal_at(topo, policy, source, source, 1u, 90000u)}).status);
    BPFAB_REQUIRE_OK(recover(topo, policy, ledger, source, Magnitude::zero(), 200).status);
    BPFAB_CHECK(ledger.application(SourceId(source), ResourceId(2u)).magnitude.is_zero());
  }
}

BPFAB_TEST(contract_engine, recovery_stays_within_the_scope_of_its_authority) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(3u, 90000u));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  BPFAB_REQUIRE_OK(publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)}).status);
  const Magnitude before = ledger.application(SourceId(1u), ResourceId(3u)).magnitude;
  AuthorityVector scoped = AuthorityVector::make_global(Epoch(1), policy.generation, 4u);
  scoped.level = AuthorityLevel::Scoped;
  BPFAB_REQUIRE_OK(scoped.scope.add(ResourceId(1u)));
  BPFAB_REQUIRE_OK(scoped.scope.add(ResourceId(2u)));
  const PropagationOutcome outcome =
      recover(topo, policy, ledger, 1u, Magnitude::zero(), 100, scoped);
  BPFAB_REQUIRE_OK(outcome.status);
  BPFAB_CHECK(outcome.recovery_nodes.size() == 2u);
  BPFAB_CHECK(ledger.application(SourceId(1u), ResourceId(2u)).magnitude.is_zero());
  BPFAB_CHECK(ledger.application(SourceId(1u), ResourceId(3u)).magnitude == before);
}

BPFAB_TEST(contract_engine, recovery_refuses_authority_of_another_policy_generation) {
  BPFAB_REQUIRE_RESULT(topo, build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  PropagationLedger ledger(64, 64, 64);
  BPFAB_REQUIRE_OK(publish(topo, policy, ledger, {signal_at(topo, policy, 1u, 1u, 1u, 90000u)}).status);
  const Magnitude before = ledger.application(SourceId(1u), ResourceId(2u)).magnitude;
  const AuthorityVector stale =
      AuthorityVector::make_global(Epoch(1), Generation::from_raw(77u), 4u);
  BPFAB_REQUIRE_CODE(recover(topo, policy, ledger, 1u, Magnitude::zero(), 100, stale).status,
                     ErrorCode::StaleGeneration);
  BPFAB_CHECK(ledger.application(SourceId(1u), ResourceId(2u)).magnitude == before);
}
