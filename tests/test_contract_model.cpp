// Backpressure Fabric - promises of the model layer.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "backpressure/backpressure.hpp"
#include "framework.hpp"
#include "support.hpp"

using namespace backpressure;
using bpfab_test::find_node;
using bpfab_test::make_edge;
using bpfab_test::make_resource;
using bpfab_test::make_signal;
using bpfab_test::run_propagation;
using bpfab_test::test_policy;

namespace {

/// Exact 128-bit product and sum, independent of the arithmetic under test.
struct Wide {
  std::uint64_t hi = 0;
  std::uint64_t lo = 0;
};

[[nodiscard]] Wide product(std::uint64_t a, std::uint64_t b) {
  const std::uint64_t mask = 0xFFFFFFFFull;
  const std::uint64_t ll = (a & mask) * (b & mask);
  const std::uint64_t lh = (a & mask) * (b >> 32u);
  const std::uint64_t hl = (a >> 32u) * (b & mask);
  const std::uint64_t hh = (a >> 32u) * (b >> 32u);
  const std::uint64_t middle = (ll >> 32u) + (lh & mask) + (hl & mask);
  return Wide{hh + (lh >> 32u) + (hl >> 32u) + (middle >> 32u), (middle << 32u) | (ll & mask)};
}

[[nodiscard]] Wide sum(Wide a, std::uint64_t b) {
  const std::uint64_t lo = a.lo + b;
  return Wide{a.hi + (lo < b ? 1u : 0u), lo};
}

[[nodiscard]] bool less(Wide a, Wide b) { return a.hi != b.hi ? a.hi < b.hi : a.lo < b.lo; }

/// q is num/den in Q0.16, rounded to nearest with halves upwards, exactly when
/// 2q * den <= num * 2^17 + den < (2q + 2) * den.
[[nodiscard]] bool is_nearest(std::uint64_t num, std::uint64_t den, std::uint64_t q) {
  const Wide scaled = sum(product(num, 1ull << 17u), den);
  return !less(scaled, product(den, 2u * q)) && less(scaled, product(den, 2u * q + 2u));
}

[[nodiscard]] Fence make_fence(std::uint64_t id, std::uint64_t resource, FenceKind kind) {
  Fence fence;
  fence.id = FenceId(id);
  fence.resource = ResourceId(resource);
  fence.kind = kind;
  fence.epoch = Epoch(1);
  return fence;
}

}  // namespace

BPFAB_TEST(contract_model, an_edge_identity_declared_twice_is_refused_wherever_it_stands) {
  const std::vector<Resource> resources = {make_resource(1u), make_resource(2u), make_resource(3u),
                                           make_resource(4u)};
  // Another edge sorts between the two declarations of edge 7.
  std::vector<DependencyEdge> by_target = {make_edge(7u, 1u, 2u), make_edge(8u, 1u, 3u),
                                           make_edge(7u, 1u, 4u)};
  BPFAB_REQUIRE_CODE(bpfab_test::build_topology(resources, by_target).status(),
                     ErrorCode::Duplicate);
  std::reverse(by_target.begin(), by_target.end());
  BPFAB_REQUIRE_CODE(bpfab_test::build_topology(resources, by_target).status(),
                     ErrorCode::Duplicate);

  std::vector<DependencyEdge> by_priority = {make_edge(7u, 1u, 2u), make_edge(8u, 1u, 2u),
                                             make_edge(7u, 1u, 2u)};
  by_priority[2].priority = 5;
  BPFAB_REQUIRE_CODE(bpfab_test::build_topology(resources, by_priority).status(),
                     ErrorCode::Duplicate);

  by_target[0].id = EdgeId(9u);
  BPFAB_REQUIRE_RESULT(distinct, bpfab_test::build_topology(resources, by_target));
  for (std::uint64_t id = 7u; id <= 9u; ++id) {
    const DependencyEdge* edge = distinct.find_edge(EdgeId(id));
    BPFAB_CHECK(edge != nullptr && edge->id == EdgeId(id));
  }
}

BPFAB_TEST(contract_model, a_ratio_of_large_counters_is_exact) {
  const std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
  BPFAB_REQUIRE_RESULT(whole, Q16::from_ratio(1ull << 48u, 1ull << 48u));
  BPFAB_CHECK(whole.is_one());
  BPFAB_REQUIRE_RESULT(three_quarters, Q16::from_ratio(3ull << 50u, 1ull << 52u));
  BPFAB_CHECK(three_quarters.raw() == 49152u);
  BPFAB_REQUIRE_RESULT(largest, Q16::from_ratio(max, max));
  BPFAB_CHECK(largest.is_one());
  BPFAB_REQUIRE_RESULT(almost, Q16::from_ratio(max - 1u, max));
  BPFAB_CHECK(almost.is_one());

  SplitMix64 random(153u);
  int wrong = 0;
  for (int round = 0; round < 20000; ++round) {
    const std::uint64_t den = (random.next_u64() >> random.next_bounded(64u)) | 1u;
    const std::uint64_t num = random.next_bounded(den);
    const Result<Q16> ratio = Q16::from_ratio(num, den);
    if (!ratio.ok() || !is_nearest(num, den, ratio.value().raw())) {
      ++wrong;
    }
  }
  BPFAB_CHECK_MSG(wrong == 0, wrong);
}

BPFAB_TEST(contract_model, a_magnitude_exactly_at_a_threshold_has_reached_it) {
  const SeverityThresholds defaults = SeverityThresholds::defaults();
  const auto severity_at = [&defaults](std::uint32_t milli) {
    const Result<Magnitude> m = Magnitude::from_percent_milli(milli);
    return m.ok() ? severity_from_magnitude(m.value(), defaults) : Severity::Unknown;
  };
  BPFAB_CHECK(severity_at(defaults.elevated_milli) == Severity::Elevated);
  BPFAB_CHECK(severity_at(defaults.high_milli) == Severity::High);
  BPFAB_CHECK(severity_at(defaults.critical_milli) == Severity::Critical);
  BPFAB_CHECK(severity_at(defaults.exhausted_milli) == Severity::Exhausted);

  // Every threshold there is: reached by itself, missed by one step less.
  int wrong = 0;
  for (std::uint32_t milli = 1u; milli <= 99997u; ++milli) {
    SeverityThresholds bands;
    bands.elevated_milli = milli;
    bands.high_milli = milli + 1u;
    bands.critical_milli = milli + 2u;
    bands.exhausted_milli = milli + 3u;
    const Result<Magnitude> at = Magnitude::from_percent_milli(milli);
    if (!at.ok() || at.value().is_zero()) {
      ++wrong;
      continue;
    }
    const Magnitude below = Magnitude::from_raw_q16_saturating(at.value().raw() - 1u);
    if (severity_from_magnitude(at.value(), bands) < Severity::Elevated ||
        severity_from_magnitude(below, bands) != Severity::Nominal) {
      ++wrong;
    }
  }
  BPFAB_CHECK_MSG(wrong == 0, wrong);
}

BPFAB_TEST(contract_model, a_fence_against_entry_is_never_hidden_by_one_against_exit) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(3u, 90000u));
  const PropagationPolicy policy = test_policy();
  const PressureSignal signal =
      make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 90000u, 100u);

  for (const std::uint64_t fenced : {1u, 2u}) {
    for (const bool exit_first : {true, false}) {
      const Fence against_entry = make_fence(1u, fenced, FenceKind::RefuseIngress);
      const Fence against_exit = make_fence(2u, fenced, FenceKind::RefuseEgress);
      FenceTable fences;
      BPFAB_REQUIRE_OK(fences.add(exit_first ? against_exit : against_entry));
      BPFAB_REQUIRE_OK(fences.add(exit_first ? against_entry : against_exit));
      const Fence* governing = fences.governing(ResourceId(fenced), 100u);
      BPFAB_CHECK(governing != nullptr && governing->refuses_ingress());

      PropagationLedger ledger(64, 64, 64);
      const PropagationOutcome outcome =
          run_propagation(topo, policy, ledger, Epoch(1), 100u, {signal}, &fences);
      BPFAB_REQUIRE_OK(outcome.status);
      const NodeOutcome* node = find_node(outcome, fenced);
      BPFAB_CHECK(node == nullptr || (!node->received && node->applied.is_zero()));
      BPFAB_CHECK(find_node(outcome, 3u) == nullptr);
    }
  }
}

BPFAB_TEST(contract_model, a_grant_that_ran_out_starts_no_propagation) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(3u, 90000u));
  const PropagationPolicy policy = test_policy();
  PressureSignal signal = make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 90000u, 100u);
  signal.authority.expires_at = 150u;
  signal.bind_lineage();
  BPFAB_REQUIRE_OK(signal.validate(policy, 150u));
  BPFAB_REQUIRE_CODE(signal.validate(policy, 151u), ErrorCode::Expired);

  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome late =
      run_propagation(topo, policy, ledger, Epoch(1), 151u, {signal});
  BPFAB_REQUIRE_CODE(late.status, ErrorCode::Expired);
  BPFAB_CHECK(late.nodes.empty());
  BPFAB_CHECK(late.counters.signals_accepted == 0u);
  BPFAB_CHECK(ledger.lineage_count() == 0u);
  const PropagationOutcome in_time =
      run_propagation(topo, policy, ledger, Epoch(1), 150u, {signal});
  BPFAB_REQUIRE_OK(in_time.status);
}

BPFAB_TEST(contract_model, a_signal_changed_after_its_lineage_was_bound_is_refused) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(3u, 90000u));
  const PropagationPolicy policy = test_policy();
  const PressureSignal original =
      make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 40000u, 100u);
  BPFAB_REQUIRE_OK(original.validate(policy, 100u));

  std::vector<PressureSignal> changed(11u, original);
  changed[0].id = SignalId(2u);
  changed[1].source = SourceId(2u);
  changed[2].origin = ResourceId(2u);
  changed[3].observation =
      PressureObservation::observed(bpfab_test::mag(90000u), policy.thresholds);
  changed[4].origin_generation = Generation::from_raw(2u);
  changed[5].topology_digest = Digest128{1u, 2u};
  changed[6].issued_at = 101u;
  changed[7].valid_until = 5000u;
  changed[8].source_priority = 1u;
  changed[9].weight_q16 = 1u;
  changed[10].authority.max_hops_granted = 2u;
  ProvenanceHop link;
  link.epoch = Epoch(1);
  link.tick = 99u;
  changed.push_back(original);
  changed.back().provenance.push(link);
  for (PressureSignal& signal : changed) {
    BPFAB_REQUIRE_CODE(signal.validate(policy, 100u), ErrorCode::IntegrityMismatch);
    signal.bind_lineage();
    BPFAB_REQUIRE_OK(signal.validate(policy, 100u));
  }
}

BPFAB_TEST(contract_model, stronger_evidence_is_never_discarded_as_a_repeat) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(3u, 90000u));
  const PropagationPolicy policy = test_policy();
  const PressureSignal original =
      make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 40000u, 100u);
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome first =
      run_propagation(topo, policy, ledger, Epoch(1), 100u, {original});
  BPFAB_REQUIRE_OK(first.status);
  PressureSignal stronger = original;
  stronger.observation = PressureObservation::observed(bpfab_test::mag(90000u), policy.thresholds);
  const PropagationOutcome swallowed =
      run_propagation(topo, policy, ledger, Epoch(1), 100u, {stronger});
  BPFAB_CHECK(swallowed.counters.signals_idempotent == 0u);
  BPFAB_REQUIRE_CODE(swallowed.status, ErrorCode::IntegrityMismatch);
}

BPFAB_TEST(contract_model, a_repeat_under_an_invented_lineage_is_not_applied_again) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(3u, 90000u));
  const PropagationPolicy policy = test_policy();
  const PressureSignal original =
      make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 40000u, 100u);
  PropagationLedger ledger(64, 64, 64);
  const PropagationOutcome first =
      run_propagation(topo, policy, ledger, Epoch(1), 100u, {original});
  BPFAB_REQUIRE_OK(first.status);
  PressureSignal replay = original;
  replay.lineage = digest_of("another lineage");
  const PropagationOutcome repeated =
      run_propagation(topo, policy, ledger, Epoch(1), 100u, {replay});
  BPFAB_CHECK(repeated.nodes.empty());
  BPFAB_CHECK(ledger.lineage_count() == 1u);
  BPFAB_REQUIRE_CODE(repeated.status, ErrorCode::IntegrityMismatch);
}

BPFAB_TEST(contract_model, a_provenance_chain_above_its_bound_is_refused) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  const PressureSignal signal =
      make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 90000u, 100u);

  PressureSignal long_chain = signal;
  long_chain.provenance.count = static_cast<std::uint32_t>(Provenance::kMaxChain) + 1u;
  BPFAB_REQUIRE_CODE(long_chain.validate(policy, 100u), ErrorCode::LimitExceeded);
}

BPFAB_TEST(contract_model, an_authority_scope_above_its_bound_is_refused) {
  BPFAB_REQUIRE_RESULT(topo, bpfab_test::build_chain(2u, 90000u));
  const PropagationPolicy policy = test_policy();
  PressureSignal wide_scope =
      make_signal(1u, 1u, 1u, topo.digest(), Epoch(1), policy, 90000u, 100u);
  wide_scope.authority.scope.count = static_cast<std::uint32_t>(AuthorityScope::kMaxEntries) + 1u;
  BPFAB_REQUIRE_CODE(wide_scope.authority.validate(), ErrorCode::LimitExceeded);
  BPFAB_REQUIRE_CODE(wide_scope.validate(policy, 100u), ErrorCode::LimitExceeded);
}
