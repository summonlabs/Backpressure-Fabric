// Backpressure Fabric - runtime host implementation.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include "backpressure/runtime/fabric.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>

#include "backpressure/core/byteio.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace backpressure {
namespace {

[[nodiscard]] std::uint32_t current_process_id() noexcept {
#if defined(_WIN32)
  return static_cast<std::uint32_t>(::GetCurrentProcessId());
#else
  return static_cast<std::uint32_t>(::getpid());
#endif
}

}  // namespace

// ===========================================================================
// WorkerPool
// ===========================================================================

WorkerPool::~WorkerPool() {
  if (started_.load()) {
    (void)abort();
  }
}

Status WorkerPool::start(std::size_t threads, std::size_t queue_capacity) {
  if (started_.load()) {
    return Status::error(ErrorCode::Conflict, "worker pool already started");
  }
  if (threads == 0) {
    return Status::error(ErrorCode::InvalidArgument, "worker thread count");
  }
  if (queue_capacity == 0) {
    return Status::error(ErrorCode::InvalidArgument, "worker queue capacity");
  }
  {
    std::unique_lock lock(mutex_);
    capacity_ = queue_capacity;
    stopping_ = false;
    discard_ = false;
  }
  threads_.reserve(threads);
  for (std::size_t i = 0; i < threads; ++i) {
    threads_.emplace_back([this]() { worker_loop(); });
  }
  started_.store(true);
  return Status::success();
}

void WorkerPool::worker_loop() {
  for (;;) {
    std::function<void()> job;
    {
      std::unique_lock lock(mutex_);
      work_available_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stopping_) {
          break;
        }
        continue;
      }
      if (discard_) {
        queue_.clear();
        discarded_.fetch_add(1);
        if (stopping_) {
          break;
        }
        continue;
      }
      job = std::move(queue_.front());
      queue_.pop_front();
      ++active_;
    }
    // The pool mutex is deliberately not held while the job runs: jobs take the
    // fabric state lock, and holding both would risk inversion.
    job();
    {
      std::unique_lock lock(mutex_);
      if (active_ > 0) {
        --active_;
      }
      completed_.fetch_add(1);
      if (queue_.empty() && active_ == 0) {
        idle_.notify_all();
      }
    }
  }
  {
    std::unique_lock lock(mutex_);
    idle_.notify_all();
  }
}

Status WorkerPool::submit(std::function<void()> work) {
  if (!started_.load()) {
    return Status::error(ErrorCode::NotReady, "worker pool not started");
  }
  if (!work) {
    return Status::error(ErrorCode::InvalidArgument, "empty work item");
  }
  {
    std::unique_lock lock(mutex_);
    if (stopping_) {
      return Status::error(ErrorCode::ShuttingDown, "worker pool stopping");
    }
    if (queue_.size() >= capacity_) {
      return Status::error(ErrorCode::LimitExceeded, "worker queue", queue_.size());
    }
    queue_.push_back(std::move(work));
  }
  work_available_.notify_one();
  return Status::success();
}

Status WorkerPool::drain() {
  std::unique_lock lock(mutex_);
  idle_.wait(lock, [this]() { return queue_.empty() && active_ == 0; });
  return Status::success();
}

Status WorkerPool::shutdown() { return stop(false); }

Status WorkerPool::abort() { return stop(true); }

Status WorkerPool::stop(bool discard) {
  std::vector<std::thread> joining;
  {
    std::unique_lock lock(mutex_);
    if (!started_.load()) {
      return Status::success();
    }
    stopping_ = true;
    if (discard) {
      discard_ = true;
      discarded_.fetch_add(queue_.size());
      queue_.clear();
    }
    joining.swap(threads_);
    if (joining.empty()) {
      // Another caller already joins the workers. They are stopped only when it
      // is done, so this call must not report that earlier.
      idle_.wait(lock, [this]() { return !started_.load(); });
      return Status::success();
    }
  }
  work_available_.notify_all();
  // Join without holding the pool mutex: workers need it to finish.
  for (std::thread& thread : joining) {
    thread.join();
  }
  {
    std::unique_lock lock(mutex_);
    started_.store(false);
  }
  idle_.notify_all();
  return Status::success();
}

std::size_t WorkerPool::queued() const {
  std::unique_lock lock(mutex_);
  return queue_.size();
}

std::size_t WorkerPool::active() const {
  std::unique_lock lock(mutex_);
  return active_;
}

// ===========================================================================
// Fabric
// ===========================================================================

Fabric::~Fabric() {
  if (pool_.started()) {
    (void)pool_.abort();
  }
}

Result<std::unique_ptr<Fabric>> Fabric::open(const FabricConfig& config) {
  auto fabric = std::unique_ptr<Fabric>(new Fabric());
  fabric->config_ = config;
  fabric->ledger_ = PropagationLedger(config.ledger_lineage_capacity,
                                      config.ledger_application_capacity,
                                      config.ledger_damping_capacity);

  const std::uint32_t pid = current_process_id();
  const std::uint64_t nonce = steady_nanos();
  const BootId boot = BootId::from_seed(nonce, pid, 0x9E3779B97F4A7C15ull);
  fabric->incarnation_ = Incarnation::mint(boot, pid, 0);

  if (!config.state_directory.empty()) {
    DurableConfig durable_config;
    durable_config.directory = config.state_directory;
    durable_config.journal_limits = config.journal_limits;
    // At least one, as in the ledger, and never so many that the saved lineages
    // alone fill the journal.
    durable_config.max_lineages = std::clamp<std::size_t>(
        config.ledger_lineage_capacity, 1u, config.journal_limits.max_records / 2u + 1u);
    durable_config.max_footprint_entries =
        config.max_revalidation_entries < config.ledger_application_capacity
            ? config.max_revalidation_entries
            : config.ledger_application_capacity;

    Result<DurableStore> opened = DurableStore::open(durable_config);
    if (!opened.ok()) {
      return fail<std::unique_ptr<Fabric>>(opened.status().code(), opened.status().context(),
                                           opened.status().detail());
    }
    fabric->store_ = std::make_unique<DurableStore>(std::move(opened).value());
    // An attempt that an earlier process left open keeps its identity, so new
    // attempts are numbered after every one the journal knows.
    for (const JournalRecord& record : fabric->store_->journal().records()) {
      if (record.type == RecordType::AttemptBegin) {
        const Result<std::uint64_t> id = ByteReader(record.payload).u64();
        if (id.ok() && id.value() >= fabric->attempts_.load()) {
          fabric->attempts_.store(id.value() + 1u);
        }
      }
    }
    (void)fabric->journal_compaction_locked(kNoTick);
    fabric->previous_epoch_ = fabric->store_->state().epoch;
    BPFAB_TRY(fabric->store_->establish_epoch(kNoTick));
    fabric->epoch_ = fabric->store_->state().epoch;
    BPFAB_TRY(fabric->store_->record_boot(fabric->incarnation_, kNoTick));

    const RecoveredState& recovered = fabric->store_->state();
    if (recovered.has_policy) {
      fabric->policy_ = std::make_shared<const PropagationPolicy>(recovered.policy);
    }
    const std::vector<Fence> recovered_fences = recovered.fences;
    for (const Fence& fence : recovered_fences) {
      if (!fence.durable) {
        // A volatile fence belongs to the epoch that declared it.
        BPFAB_TRY(fabric->store_->remove_fence(fence.id, kNoTick));
        continue;
      }
      Fence rebound = fence;
      // Explicit recovery step: a durable fence is re-bound to the new epoch,
      // never silently dropped and never silently trusted at its old epoch.
      rebound.epoch = fabric->epoch_;
      BPFAB_TRY(fabric->fences_.add(rebound));
    }
    for (const Digest128 lineage : recovered.lineages) {
      (void)fabric->ledger_.mark_lineage(lineage);
    }
    fabric->revalidation_ = recovered.revalidation_required;
  } else {
    fabric->previous_epoch_ = Epoch::none();
    fabric->epoch_ = Epoch(1);
  }

  if (config.worker_threads > 0) {
    BPFAB_TRY(fabric->pool_.start(config.worker_threads, config.worker_queue_capacity));
  }
  return Result<std::unique_ptr<Fabric>>(std::move(fabric));
}

Status Fabric::install_topology(std::vector<Resource> resources, std::vector<DependencyEdge> edges,
                                Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return Status::error(ErrorCode::ShuttingDown, "install topology");
  }
  Result<Topology> built = Topology::build(std::move(resources), std::move(edges),
                                           config_.topology_limits, true);
  if (!built.ok()) {
    return built.status();
  }
  auto topology = std::make_shared<const Topology>(std::move(built).value());
  if (store_ != nullptr) {
    (void)journal_compaction_locked(now);
    BPFAB_TRY(store_->bind_topology(topology->digest(), topology->generation(), now));
  }
  topology_ = std::move(topology);
  ++topologies_installed_;
  return Status::success();
}

Status Fabric::install_policy(PropagationPolicy policy, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return Status::error(ErrorCode::ShuttingDown, "install policy");
  }
  BPFAB_TRY(policy.validate());
  if (policy_ != nullptr && policy_->id == policy.id && policy.generation <= policy_->generation) {
    // An exact reinstall of the policy already in force is idempotent; a
    // different policy at or below the live generation is stale.
    if (policy_->digest() == policy.digest()) {
      return Status::success();
    }
    return Status::error(ErrorCode::StaleGeneration, "policy generation",
                         policy.generation.value());
  }
  if (store_ != nullptr) {
    (void)journal_compaction_locked(now);
    BPFAB_TRY(store_->persist_policy(policy, now));
  }
  policy_ = std::make_shared<const PropagationPolicy>(policy);
  ++policies_installed_;
  return Status::success();
}

Status Fabric::register_publisher(SourceId source, const Incarnation& incarnation, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return Status::error(ErrorCode::ShuttingDown, "register publisher");
  }
  if (!source.valid() || !incarnation.valid()) {
    return Status::error(ErrorCode::InvalidArgument, "publisher identity");
  }
  const auto ended = ended_incarnations_.find(source);
  if (ended != ended_incarnations_.end()) {
    for (const Incarnation& old : ended->second) {
      if (same_boot(old, incarnation) && incarnation.seq <= old.seq) {
        return Status::error(ErrorCode::StaleIncarnation, "publisher incarnation",
                             incarnation.seq);
      }
    }
  }
  const auto it = publishers_.find(source);
  if (it != publishers_.end()) {
    if (it->second.incarnation == incarnation) {
      it->second.last_heartbeat = now;
      return Status::success();
    }
    if (same_boot(it->second.incarnation, incarnation) &&
        incarnation.seq <= it->second.incarnation.seq) {
      return Status::error(ErrorCode::StaleIncarnation, "publisher incarnation",
                           incarnation.seq);
    }
    end_incarnation_locked(source, it->second.incarnation);
  } else if (publishers_.size() >= config_.max_publishers) {
    // A retired publisher never publishes again, so it makes room for a live one.
    auto oldest = publishers_.end();
    for (auto candidate = publishers_.begin(); candidate != publishers_.end(); ++candidate) {
      if (candidate->second.state == PublisherState::Retired &&
          (oldest == publishers_.end() ||
           std::pair(candidate->second.last_heartbeat, candidate->first) <
               std::pair(oldest->second.last_heartbeat, oldest->first))) {
        oldest = candidate;
      }
    }
    if (oldest == publishers_.end()) {
      return Status::error(ErrorCode::LimitExceeded, "publisher registry", publishers_.size());
    }
    publishers_.erase(oldest);
  }
  PublisherRecord record;
  record.source = source;
  record.incarnation = incarnation;
  record.state = PublisherState::Live;
  record.registered_at = now;
  record.last_heartbeat = now;
  record.restored_from_durable = false;
  publishers_[source] = record;
  return Status::success();
}

Status Fabric::heartbeat(SourceId source, const Incarnation& incarnation, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return Status::error(ErrorCode::ShuttingDown, "heartbeat");
  }
  const auto it = publishers_.find(source);
  if (it == publishers_.end()) {
    return Status::error(ErrorCode::NotFound, "publisher", source.value());
  }
  if (it->second.incarnation != incarnation) {
    return Status::error(ErrorCode::StaleIncarnation, "publisher incarnation",
                         incarnation.seq);
  }
  if (it->second.state != PublisherState::Live) {
    return Status::error(ErrorCode::NotReady, "publisher not live");
  }
  if (now < it->second.last_heartbeat) {
    return Status::error(ErrorCode::InvalidArgument, "heartbeat regression", now);
  }
  it->second.last_heartbeat = now;
  return Status::success();
}

Status Fabric::retire_publisher(SourceId source, const Incarnation& incarnation, Tick now) {
  std::unique_lock lock(mutex_);
  const auto it = publishers_.find(source);
  if (it == publishers_.end()) {
    return Status::error(ErrorCode::NotFound, "publisher", source.value());
  }
  if (it->second.incarnation != incarnation) {
    return Status::error(ErrorCode::StaleIncarnation, "publisher incarnation", incarnation.seq);
  }
  it->second.state = PublisherState::Retired;
  it->second.last_heartbeat = now;
  end_incarnation_locked(source, incarnation);
  return Status::success();
}

void Fabric::end_incarnation_locked(SourceId source, const Incarnation& incarnation) {
  std::vector<Incarnation>& ended = ended_incarnations_[source];
  for (Incarnation& old : ended) {
    if (same_boot(old, incarnation)) {
      if (old.seq < incarnation.seq) {
        old = incarnation;
      }
      return;
    }
  }
  ended.push_back(incarnation);
}

Status Fabric::put_fence(Fence fence, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return Status::error(ErrorCode::ShuttingDown, "put fence");
  }
  if (!fence.epoch.known()) {
    fence.epoch = epoch_;
  }
  if (fence.epoch != epoch_) {
    return Status::error(ErrorCode::StaleEpoch, "fence epoch", fence.epoch.value());
  }
  // An expired fence refuses nothing any more and must not take up the room.
  const std::vector<Fence> held(fences_.fences().begin(), fences_.fences().end());
  for (const Fence& old : held) {
    if (old.expired_at(now)) {
      if (store_ != nullptr) {
        (void)journal_compaction_locked(now);
        BPFAB_TRY(store_->remove_fence(old.id, now));
      }
      BPFAB_TRY(fences_.remove(old.id));
    }
  }
  if (store_ != nullptr) {
    (void)journal_compaction_locked(now);
    BPFAB_TRY(store_->put_fence(fence, now));
  }
  return fences_.add(fence);
}

Status Fabric::clear_fence(FenceId id, Tick now) {
  std::unique_lock lock(mutex_);
  if (store_ != nullptr) {
    (void)journal_compaction_locked(now);
    BPFAB_TRY(store_->remove_fence(id, now));
  }
  return fences_.remove(id);
}

std::vector<Fence> Fabric::fences() const {
  std::unique_lock lock(mutex_);
  const std::span<const Fence> view = fences_.fences();
  return std::vector<Fence>(view.begin(), view.end());
}

Status Fabric::mark_revalidation_required(ResourceId resource, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return Status::error(ErrorCode::ShuttingDown, "mark revalidation");
  }
  if (store_ != nullptr) {
    (void)journal_compaction_locked(now);
    BPFAB_TRY(store_->request_revalidation(resource, now));
  }
  if (std::find(revalidation_.begin(), revalidation_.end(), resource) == revalidation_.end()) {
    if (revalidation_.size() >= config_.max_revalidation_entries) {
      return Status::error(ErrorCode::LimitExceeded, "revalidation list", revalidation_.size());
    }
    revalidation_.push_back(resource);
  }
  return Status::success();
}

Status Fabric::clear_revalidation(ResourceId resource, Tick now) {
  std::unique_lock lock(mutex_);
  if (store_ != nullptr) {
    (void)journal_compaction_locked(now);
    BPFAB_TRY(store_->clear_revalidation(resource, now));
  }
  const auto it = std::find(revalidation_.begin(), revalidation_.end(), resource);
  if (it != revalidation_.end()) {
    revalidation_.erase(it);
  }
  return Status::success();
}

std::vector<ResourceId> Fabric::revalidation_required() const {
  std::unique_lock lock(mutex_);
  return revalidation_;
}

Result<PropagationOutcome> Fabric::publish_locked(const PressureSignal& signal, Tick now,
                                                  const std::atomic<bool>* cancel_flag) {
  if (shutting_down_.load()) {
    return fail<PropagationOutcome>(ErrorCode::ShuttingDown, "publish");
  }
  if (topology_ == nullptr || policy_ == nullptr) {
    return fail<PropagationOutcome>(ErrorCode::NotReady, "fabric not configured");
  }
  const auto it = publishers_.find(signal.source);
  if (it == publishers_.end()) {
    ++signals_rejected_;
    return fail<PropagationOutcome>(ErrorCode::NotFound, "publisher", signal.source.value());
  }
  if (it->second.incarnation != signal.publisher) {
    ++it->second.rejected;
    ++signals_rejected_;
    return fail<PropagationOutcome>(ErrorCode::StaleIncarnation, "publisher incarnation",
                                    signal.publisher.seq);
  }
  if (it->second.state != PublisherState::Live) {
    ++it->second.rejected;
    ++signals_rejected_;
    return fail<PropagationOutcome>(ErrorCode::NotReady, "publisher not live");
  }
  if (signal.epoch != epoch_) {
    ++it->second.rejected;
    ++signals_rejected_;
    return fail<PropagationOutcome>(ErrorCode::StaleEpoch, "signal epoch", signal.epoch.value());
  }
  if (signal.topology_digest != topology_->digest()) {
    ++it->second.rejected;
    ++signals_rejected_;
    return fail<PropagationOutcome>(ErrorCode::StaleGeneration, "signal topology");
  }

  EngineContext ctx;
  ctx.topology = topology_.get();
  ctx.policy = policy_.get();
  ctx.ledger = &ledger_;
  ctx.fences = &fences_;
  ctx.live_epoch = epoch_;

  const PropagationId propagation_id(attempts_.fetch_add(1));

  PropagationRequest request;
  request.id = propagation_id;
  request.policy_id = policy_->id;
  request.policy_generation = policy_->generation;
  request.topology_digest = topology_->digest();
  request.epoch = epoch_;
  request.now = now;
  request.signals.push_back(signal);

  // Phase 1: plan. Deterministic, side-effect free.
  request.dry_run = true;
  PropagationOutcome planned = PropagationEngine::propagate(ctx, request);
  if (!planned.status.ok()) {
    ++it->second.rejected;
    ++signals_rejected_;
    return Result<PropagationOutcome>(std::move(planned));
  }

  // Cancellation boundary: the decision may be abandoned here at no cost,
  // because nothing authoritative has been written yet.
  if (cancel_flag != nullptr && cancel_flag->load()) {
    PropagationOutcome cancelled = planned;
    cancelled.status = Status::error(ErrorCode::Cancelled, "publish cancelled");
    cancelled.complete = false;
    cancelled.finalize();
    ++signals_rejected_;
    return Result<PropagationOutcome>(std::move(cancelled));
  }

  Result<PropagationOutcome> committed = commit_locked(ctx, request, planned);
  if (!committed.ok() || !committed.value().status.ok()) {
    ++it->second.rejected;
    ++signals_rejected_;
  }
  return committed;
}

Result<PropagationOutcome> Fabric::commit_locked(const EngineContext& ctx,
                                                 PropagationRequest& request,
                                                 const PropagationOutcome& planned) {
  const auto refuse = [&planned](Status status) {
    PropagationOutcome refused = planned;
    refused.status = status;
    refused.complete = false;
    refused.finalize();
    return Result<PropagationOutcome>(std::move(refused));
  };
  if (!planned.complete) {
    // The traversal stopped at pressure it could not explain; none is applied.
    return refuse(Status::error(ErrorCode::LimitExceeded, "explanation record budget"));
  }
  // A lineage the ledger already holds is a replay: it changes and counts nothing.
  std::vector<const PropagationExplanation*> fresh;
  for (const PropagationExplanation& explanation : planned.explanations) {
    if (!ledger_.has_lineage(explanation.lineage)) {
      fresh.push_back(&explanation);
    }
  }

  // Phase 2: durable intent, verification and durable commit. The ledger is
  // changed only after the commit is saved, so a failed save leaves no pressure
  // behind that the caller was told is not there.
  if (store_ != nullptr && !fresh.empty()) {
    (void)journal_compaction_locked(request.now);
    const AttemptId attempt(attempts_.fetch_add(1));
    Status st = store_->begin_attempt(attempt, request.now);
    if (!st.ok()) {
      return fail<PropagationOutcome>(st.code(), st.context(), st.detail());
    }
    for (const PropagationExplanation* explanation : fresh) {
      st = store_->record_lineage(explanation->lineage, request.now);
      if (!st.ok()) {
        break;
      }
    }
    // Plan and commit must agree exactly.
    if (st.ok() &&
        PropagationEngine::propagate(ctx, request).fingerprint != planned.fingerprint) {
      st = Status::error(ErrorCode::Internal, "plan/commit fingerprint mismatch");
    }
    if (st.ok()) {
      st = store_->commit_attempt(attempt, request.now);
    }
    if (!st.ok()) {
      // When the abort cannot be saved either, the attempt stays open and
      // status() reports it as ambiguous.
      (void)store_->abort_attempt(attempt, request.now);
      return fail<PropagationOutcome>(st.code(), st.context(), st.detail());
    }
  }

  // Phase 3: apply to the ledger.
  request.dry_run = false;
  PropagationOutcome outcome = PropagationEngine::propagate(ctx, request);
  if (!outcome.status.ok()) {
    return Result<PropagationOutcome>(std::move(outcome));
  }
  if (outcome.fingerprint != planned.fingerprint) {
    return fail<PropagationOutcome>(ErrorCode::Internal, "plan/commit fingerprint mismatch");
  }
  signals_accepted_ += outcome.counters.signals_accepted;
  for (const PropagationExplanation* explanation : fresh) {
    const auto publisher = publishers_.find(explanation->source);
    if (publisher != publishers_.end()) {
      ++publisher->second.accepted;
    }
  }
  return Result<PropagationOutcome>(std::move(outcome));
}

Result<PropagationOutcome> Fabric::publish(const PressureSignal& signal, Tick now) {
  std::unique_lock lock(mutex_);
  return publish_locked(signal, now, nullptr);
}

Result<PropagationOutcome> Fabric::publish_batch(std::vector<PressureSignal> signals, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return fail<PropagationOutcome>(ErrorCode::ShuttingDown, "publish batch");
  }
  if (topology_ == nullptr || policy_ == nullptr) {
    return fail<PropagationOutcome>(ErrorCode::NotReady, "fabric not configured");
  }
  if (signals.empty()) {
    return fail<PropagationOutcome>(ErrorCode::InvalidArgument, "empty signal batch");
  }
  const std::uint64_t batch_size = signals.size();
  for (const PressureSignal& signal : signals) {
    const auto it = publishers_.find(signal.source);
    if (it == publishers_.end()) {
      signals_rejected_ += batch_size;
      return fail<PropagationOutcome>(ErrorCode::NotFound, "publisher", signal.source.value());
    }
    if (it->second.incarnation != signal.publisher) {
      signals_rejected_ += batch_size;
      return fail<PropagationOutcome>(ErrorCode::StaleIncarnation, "publisher incarnation",
                                      signal.publisher.seq);
    }
    if (it->second.state != PublisherState::Live) {
      signals_rejected_ += batch_size;
      return fail<PropagationOutcome>(ErrorCode::NotReady, "publisher not live");
    }
  }

  EngineContext ctx;
  ctx.topology = topology_.get();
  ctx.policy = policy_.get();
  ctx.ledger = &ledger_;
  ctx.fences = &fences_;
  ctx.live_epoch = epoch_;

  const PropagationId propagation_id(attempts_.fetch_add(1));
  PropagationRequest request;
  request.id = propagation_id;
  request.policy_id = policy_->id;
  request.policy_generation = policy_->generation;
  request.topology_digest = topology_->digest();
  request.epoch = epoch_;
  request.now = now;
  request.signals = std::move(signals);

  request.dry_run = true;
  PropagationOutcome planned = PropagationEngine::propagate(ctx, request);
  if (!planned.status.ok()) {
    signals_rejected_ += batch_size;
    return Result<PropagationOutcome>(std::move(planned));
  }

  Result<PropagationOutcome> committed = commit_locked(ctx, request, planned);
  if (!committed.ok() || !committed.value().status.ok()) {
    signals_rejected_ += batch_size;
    return committed;
  }
  for (const RejectionRecord& rejection : committed.value().rejections) {
    const auto it = publishers_.find(rejection.source);
    if (it != publishers_.end()) {
      ++it->second.rejected;
    }
  }
  signals_rejected_ += committed.value().counters.signals_rejected;
  return committed;
}

Result<PropagationOutcome> Fabric::recover(SourceId source, ResourceId origin,
                                           Generation origin_generation, Magnitude residual,
                                           const AuthorityVector& authority, Tick now) {
  std::unique_lock lock(mutex_);
  if (shutting_down_.load()) {
    return fail<PropagationOutcome>(ErrorCode::ShuttingDown, "recover");
  }
  if (topology_ == nullptr || policy_ == nullptr) {
    return fail<PropagationOutcome>(ErrorCode::NotReady, "fabric not configured");
  }
  const auto it = publishers_.find(source);
  if (it == publishers_.end()) {
    return fail<PropagationOutcome>(ErrorCode::NotFound, "publisher", source.value());
  }
  if (it->second.state != PublisherState::Live) {
    return fail<PropagationOutcome>(ErrorCode::NotReady, "publisher not live");
  }

  EngineContext ctx;
  ctx.topology = topology_.get();
  ctx.policy = policy_.get();
  ctx.ledger = &ledger_;
  ctx.fences = &fences_;
  ctx.live_epoch = epoch_;

  RecoveryRequest request;
  request.id = PropagationId(attempts_.fetch_add(1));
  request.source = source;
  request.origin = origin;
  request.origin_generation = origin_generation;
  request.topology_digest = topology_->digest();
  request.epoch = epoch_;
  request.now = now;
  request.residual = residual;
  request.authority = authority;
  return Result<PropagationOutcome>(PropagationEngine::recover(ctx, request));
}

Status Fabric::journal_compaction_locked(Tick now) {
  (void)now;
  if (store_ == nullptr || config_.journal_compaction_threshold == 0) {
    return Status::success();
  }
  // Called before a change is saved. A journal that reaches one of its bounds
  // refuses every later change, the epoch of the next open included, so it is
  // rewritten while there is still room.
  const Journal& journal = store_->journal();
  const JournalLimits& limits = config_.journal_limits;
  const std::size_t records = journal.records().size();
  if (records <= compacted_records_) {
    return Status::success();
  }
  const bool nearly_full = records > limits.max_records / 4u * 3u ||
                           journal.stats().bytes > limits.max_file_bytes / 4u * 3u ||
                           journal.retained_bytes() > limits.max_retained_bytes / 4u * 3u;
  if (!nearly_full && records - compacted_records_ < config_.journal_compaction_threshold) {
    return Status::success();
  }
  const Status compacted = store_->compact();
  if (compacted.ok()) {
    compacted_records_ = journal.records().size();
  }
  return compacted;
}

FabricStatus Fabric::status() const {
  std::unique_lock lock(mutex_);
  FabricStatus out;
  out.epoch = epoch_;
  out.previous_epoch = previous_epoch_;
  out.incarnation = incarnation_;
  out.durable = store_ != nullptr;
  out.has_topology = topology_ != nullptr;
  out.has_policy = policy_ != nullptr;
  if (topology_ != nullptr) {
    out.topology_digest = topology_->digest();
    out.topology_generation = topology_->generation();
  }
  if (policy_ != nullptr) {
    out.policy_id = policy_->id;
    out.policy_generation = policy_->generation;
  }
  out.publishers = publishers_.size();
  for (const auto& pair : publishers_) {
    if (pair.second.state == PublisherState::Live) {
      ++out.live_publishers;
    }
  }
  out.fences = fences_.size();
  out.revalidation_required = revalidation_.size();
  out.lineage_evictions = ledger_.lineage_evictions();
  if (store_ != nullptr) {
    out.recovered_lineages = store_->state().lineages.size();
    // Between two calls no attempt is in progress: one that is open here has
    // an outcome that could not be saved.
    out.ambiguous_attempts = store_->state().attempts_open;
    out.corrupt_records = store_->state().corrupt_records;
  }
  out.signals_accepted = signals_accepted_;
  out.signals_rejected = signals_rejected_;
  out.topologies_installed = topologies_installed_;
  out.policies_installed = policies_installed_;
  out.shutting_down = shutting_down_.load();
  out.restored_liveness = false;
  return out;
}

std::vector<PublisherRecord> Fabric::publishers() const {
  std::unique_lock lock(mutex_);
  std::vector<PublisherRecord> out;
  out.reserve(publishers_.size());
  for (const auto& pair : publishers_) {
    out.push_back(pair.second);
  }
  std::sort(out.begin(), out.end(),
            [](const PublisherRecord& a, const PublisherRecord& b) { return a.source < b.source; });
  return out;
}

std::shared_ptr<const Topology> Fabric::topology() const {
  std::unique_lock lock(mutex_);
  return topology_;
}

std::shared_ptr<const PropagationPolicy> Fabric::policy() const {
  std::unique_lock lock(mutex_);
  return policy_;
}

Epoch Fabric::epoch() const {
  std::unique_lock lock(mutex_);
  return epoch_;
}

// --- asynchronous publishing ----------------------------------------------

void Fabric::mark_ticket_running(TicketId id) {
  std::unique_lock lock(ticket_mutex_);
  const auto it = tickets_.find(id);
  if (it != tickets_.end()) {
    it->second.state = TicketState::Running;
  }
}

bool Fabric::ticket_cancelled(TicketId id) const {
  std::unique_lock lock(ticket_mutex_);
  const auto it = tickets_.find(id);
  if (it == tickets_.end()) {
    return true;
  }
  return it->second.cancel_flag != nullptr && it->second.cancel_flag->load();
}

void Fabric::complete_ticket(TicketId id, PublishTicket ticket) {
  std::unique_lock lock(ticket_mutex_);
  ticket.id = id;
  tickets_[id] = std::move(ticket);
}

Result<TicketId> Fabric::publish_async(PressureSignal signal, Tick now) {
  if (shutting_down_.load()) {
    return fail<TicketId>(ErrorCode::ShuttingDown, "publish async");
  }
  if (!pool_.started()) {
    return fail<TicketId>(ErrorCode::NotReady, "worker pool not started");
  }
  const TicketId id = next_ticket_.fetch_add(1);
  {
    std::unique_lock lock(ticket_mutex_);
    if (tickets_.size() >= config_.max_tickets) {
      // Reclaim the oldest settled ticket before refusing.
      bool reclaimed = false;
      for (auto it = ticket_order_.begin(); it != ticket_order_.end(); ++it) {
        const auto found = tickets_.find(*it);
        if (found != tickets_.end() && found->second.state != TicketState::Pending &&
            found->second.state != TicketState::Running) {
          tickets_.erase(found);
          ticket_order_.erase(it);
          reclaimed = true;
          break;
        }
      }
      if (!reclaimed) {
        return fail<TicketId>(ErrorCode::LimitExceeded, "ticket store", tickets_.size());
      }
    }
    PublishTicket ticket;
    ticket.id = id;
    ticket.state = TicketState::Pending;
    ticket.cancel_flag = std::make_shared<std::atomic<bool>>(false);
    tickets_[id] = std::move(ticket);
    ticket_order_.push_back(id);
  }

  const Status submitted = pool_.submit([this, id, signal, now]() {
    mark_ticket_running(id);
    std::shared_ptr<std::atomic<bool>> flag;
    {
      std::unique_lock lock(ticket_mutex_);
      const auto it = tickets_.find(id);
      if (it != tickets_.end()) {
        flag = it->second.cancel_flag;
      }
    }
    if (flag == nullptr) {
      return;
    }
    if (flag->load()) {
      PublishTicket ticket;
      ticket.state = TicketState::Cancelled;
      ticket.status = Status::error(ErrorCode::Cancelled, "publish cancelled");
      ticket.cancelled = true;
      ticket.committed = false;
      ticket.cancel_flag = flag;
      complete_ticket(id, std::move(ticket));
      return;
    }
    PublishTicket ticket;
    ticket.cancel_flag = flag;
    Result<PropagationOutcome> result =
        fail<PropagationOutcome>(ErrorCode::Internal, "publish not attempted");
    {
      std::unique_lock lock(mutex_);
      result = publish_locked(signal, now, flag.get());
    }
    if (result.ok()) {
      ticket.outcome = std::move(result).value();
      ticket.status = ticket.outcome.status;
      if (ticket.status.code() == ErrorCode::Cancelled) {
        ticket.state = TicketState::Cancelled;
        ticket.cancelled = true;
        ticket.committed = false;
      } else if (ticket.status.ok()) {
        ticket.state = TicketState::Completed;
        ticket.committed = true;
      } else {
        ticket.state = TicketState::Failed;
      }
    } else {
      ticket.status = result.status();
      if (ticket.status.code() == ErrorCode::ShuttingDown) {
        // Shutdown cancels every ticket that has not reached its boundary.
        ticket.status = Status::error(ErrorCode::Cancelled, "fabric shutdown");
      }
      ticket.state = ticket.status.code() == ErrorCode::Cancelled ? TicketState::Cancelled
                                                                  : TicketState::Failed;
      ticket.cancelled = ticket.status.code() == ErrorCode::Cancelled;
    }
    complete_ticket(id, std::move(ticket));
  });

  if (!submitted.ok()) {
    std::unique_lock lock(ticket_mutex_);
    tickets_.erase(id);
    const auto it = std::find(ticket_order_.begin(), ticket_order_.end(), id);
    if (it != ticket_order_.end()) {
      ticket_order_.erase(it);
    }
    return fail<TicketId>(submitted.code(), submitted.context(), submitted.detail());
  }
  return Result<TicketId>(id);
}

Result<PublishTicket> Fabric::ticket(TicketId id) const {
  std::unique_lock lock(ticket_mutex_);
  const auto it = tickets_.find(id);
  if (it == tickets_.end()) {
    return fail<PublishTicket>(ErrorCode::NotFound, "ticket", id);
  }
  return Result<PublishTicket>(it->second);
}

Status Fabric::release_ticket(TicketId id) {
  std::unique_lock lock(ticket_mutex_);
  const auto it = tickets_.find(id);
  if (it == tickets_.end()) {
    return Status::error(ErrorCode::NotFound, "ticket", id);
  }
  if (it->second.state == TicketState::Pending || it->second.state == TicketState::Running) {
    return Status::error(ErrorCode::Conflict, "ticket still in flight", id);
  }
  tickets_.erase(it);
  const auto order = std::find(ticket_order_.begin(), ticket_order_.end(), id);
  if (order != ticket_order_.end()) {
    ticket_order_.erase(order);
  }
  return Status::success();
}

Status Fabric::cancel(TicketId id) {
  std::unique_lock lock(ticket_mutex_);
  const auto it = tickets_.find(id);
  if (it == tickets_.end()) {
    return Status::error(ErrorCode::NotFound, "ticket", id);
  }
  if (it->second.cancel_flag != nullptr) {
    it->second.cancel_flag->store(true);
  }
  if (it->second.state == TicketState::Pending) {
    it->second.state = TicketState::Cancelled;
    it->second.cancelled = true;
    it->second.status = Status::error(ErrorCode::Cancelled, "publish cancelled");
    it->second.committed = false;
  }
  return Status::success();
}

Status Fabric::drain() {
  if (!pool_.started()) {
    return Status::success();
  }
  return pool_.drain();
}

std::size_t Fabric::pending_tickets() const {
  std::unique_lock lock(ticket_mutex_);
  std::size_t pending = 0;
  for (const auto& pair : tickets_) {
    if (pair.second.state == TicketState::Pending || pair.second.state == TicketState::Running) {
      ++pending;
    }
  }
  return pending;
}

// --- lifecycle -------------------------------------------------------------

Status Fabric::flush_locked(Tick now) {
  if (store_ == nullptr) {
    return Status::success();
  }
  std::vector<std::pair<SourceId, ResourceId>> footprint;
  ledger_.for_each_application([&](const SourceResourceKey& key,
                                   const PropagationLedger::ApplicationRecord& record) {
    if (record.present && !record.magnitude.is_zero()) {
      footprint.emplace_back(key.source, key.resource);
    }
  });
  (void)journal_compaction_locked(now);
  // The footprint replaces the one of an earlier flush: a resource without
  // pressure needs no revalidation, unless that was asked for explicitly.
  std::unordered_set<ResourceId> wanted(revalidation_.begin(), revalidation_.end());
  for (const auto& entry : footprint) {
    wanted.insert(entry.second);
  }
  const std::vector<ResourceId> saved = store_->state().revalidation_required;
  for (const ResourceId resource : saved) {
    if (wanted.find(resource) == wanted.end()) {
      BPFAB_TRY(store_->clear_revalidation(resource, now));
    }
  }
  if (footprint.empty()) {
    return store_->sync();
  }
  const std::uint64_t overflow_before = store_->state().footprint_overflow;
  const std::size_t per_record =
      (config_.journal_limits.max_record_bytes > 16u)
          ? (config_.journal_limits.max_record_bytes - 16u) / 16u
          : 1u;
  const std::size_t chunk = per_record == 0 ? 1u : per_record;
  for (std::size_t offset = 0; offset < footprint.size(); offset += chunk) {
    const std::size_t end = (offset + chunk < footprint.size()) ? offset + chunk : footprint.size();
    const std::span<const std::pair<SourceId, ResourceId>> slice(footprint.data() + offset,
                                                                 end - offset);
    const Status st = store_->record_pressure_footprint(slice, now);
    if (!st.ok()) {
      return st;
    }
  }
  if (store_->state().footprint_overflow != overflow_before) {
    return Status::error(ErrorCode::LimitExceeded, "pressure footprint",
                         store_->state().revalidation_required.size());
  }
  return store_->sync();
}

Status Fabric::flush(Tick now) {
  std::unique_lock lock(mutex_);
  if (shutdown_complete_) {
    // The footprint is saved and the ledger is empty since then.
    return Status::success();
  }
  return flush_locked(now);
}

Status Fabric::shutdown(Tick now) {
  // A repeated or concurrent call goes through the same steps: it returns when
  // the shutdown is complete, and saves a footprint that could not be saved.
  shutting_down_.store(true);

  // 1. Cancel every ticket that has not crossed its completion boundary.
  const auto cancel_tickets = [this]() {
    std::unique_lock lock(ticket_mutex_);
    for (auto& pair : tickets_) {
      if (pair.second.cancel_flag != nullptr) {
        pair.second.cancel_flag->store(true);
      }
      if (pair.second.state == TicketState::Pending) {
        pair.second.state = TicketState::Cancelled;
        pair.second.cancelled = true;
        pair.second.committed = false;
        pair.second.status = Status::error(ErrorCode::Cancelled, "fabric shutdown");
      }
    }
  };
  cancel_tickets();

  // 2. Stop workers. Joining happens without holding any state lock.
  BPFAB_TRY(pool_.abort());
  // A publish_async() that started before this call may have queued a ticket
  // since step 1; its work was discarded with the queue.
  cancel_tickets();

  // 3. Persist the pressure footprint and retire every publisher.
  std::unique_lock lock(mutex_);
  if (shutdown_complete_) {
    return Status::success();
  }
  for (auto& pair : publishers_) {
    pair.second.state = PublisherState::Retired;
  }
  BPFAB_TRY(flush_locked(now));
  // Dynamic pressure is not durable: the in-memory ledger is returned to a
  // valid empty baseline, and the footprint above records what must be
  // re-observed rather than assumed.
  ledger_.clear();
  shutdown_complete_ = true;
  return Status::success();
}

}  // namespace backpressure