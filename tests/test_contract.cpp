// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "experiment_fabric/persistence.hpp"
#include "fixtures.hpp"
#include "test_support.hpp"

/// \file
/// Documented contracts of the governance core, the decision rules, and the
/// durable state.

namespace {
namespace ef = experiment_fabric;
using ef_fixture::BranchFixture;

std::vector<BranchFixture> pair_of(double baseline, double candidate, std::uint32_t trials = 1) {
  return {BranchFixture{"baseline", ef::BranchRole::BASELINE, baseline, trials, false},
          BranchFixture{"candidate", ef::BranchRole::CANDIDATE, candidate, trials, false}};
}

ef::ExperimentSpec pair_spec(double baseline = 120.0, double candidate = 95.0, std::uint32_t trials = 1) {
  return ef_fixture::latency_spec(pair_of(baseline, candidate, trials));
}

ef::Coordinator::Config config_at(const std::filesystem::path& state = {}) {
  ef::Coordinator::Config config;
  config.state_path = state;
  return config;
}

/// One experiment with its branches in declaration order and one worker.
struct Lab {
  std::unique_ptr<ef::Coordinator> coordinator;
  ef::ExperimentId experiment;
  std::vector<ef::BranchId> branches;
  ef_fixture::TestWorker worker;

  bool open(const ef::ExperimentSpec& spec, const ef::Coordinator::Config& config = config_at()) {
    auto created = ef::Coordinator::create(config);
    if (!created.ok()) {
      return false;
    }
    coordinator = std::move(created.value());
    const auto identity = coordinator->create_experiment(spec);
    auto joined = ef_fixture::register_worker(*coordinator, 1);
    if (!identity.ok() || !joined.ok()) {
      return false;
    }
    experiment = identity.value();
    worker = joined.value();
    for (const ef::BranchDefinition& branch : state().definition.branches) {
      branches.push_back(branch.id);
    }
    return true;
  }

  /// Starts a coordinator on the state the previous one left behind.
  bool restart(const ef::Coordinator::Config& config, std::uint64_t boot = 0x2222) {
    coordinator.reset();
    auto created = ef::Coordinator::create(config);
    if (!created.ok()) {
      ef_test::fail(__FILE__, __LINE__, "restart: " + created.status().to_string());
      return false;
    }
    coordinator = std::move(created.value());
    auto joined = ef_fixture::register_worker(*coordinator, 1, boot);
    if (joined.ok()) {
      worker = joined.value();
    }
    return joined.ok();
  }

  [[nodiscard]] ef::ExperimentSnapshot state() const { return coordinator->snapshot(experiment).value(); }

  ef::TrialAssignment claim(std::size_t branch) {
    (void)coordinator->create_trial(experiment, branches[branch], "contract");
    return claim_next();
  }

  ef::TrialAssignment claim_next() {
    auto assignment = ef_fixture::claim_one(*coordinator, worker);
    return assignment.ok() ? assignment.value() : ef::TrialAssignment{};
  }

  ef::Status publish(const ef::TrialAssignment& assignment, double value,
                     ef::ObservationValidity validity = ef::ObservationValidity::VALID,
                     const std::string& metric = "latency_ms") {
    return ef_fixture::publish_value(*coordinator, worker, assignment, metric, value, validity);
  }

  ef::Status commit(const ef::TrialAssignment& assignment) {
    return ef_fixture::commit(*coordinator, worker, assignment);
  }

  ef::Status fail(const ef::TrialAssignment& assignment, bool retryable) {
    ef::FailTrialRequest request;
    request.epoch = worker.epoch;
    request.worker = worker.worker;
    request.boot = worker.boot;
    request.envelope = assignment.envelope;
    request.kind = ef::FailureKind::EXECUTION_FAILURE;
    request.detail = "contract failure";
    request.retryable = retryable;
    return coordinator->fail_trial(request);
  }

  /// Creates, executes, and commits one trial.
  bool complete(std::size_t branch, double value, const std::string& metric = "latency_ms") {
    const ef::TrialAssignment assignment = claim(branch);
    return publish(assignment, value, ef::ObservationValidity::VALID, metric).ok() && commit(assignment).ok();
  }

  /// One trial per value, for the baseline and the candidate branch.
  bool complete_all(const std::vector<double>& baseline, const std::vector<double>& candidate) {
    bool done = true;
    for (const double value : baseline) {
      done = complete(0, value) && done;
    }
    for (const double value : candidate) {
      done = complete(1, value) && done;
    }
    return done;
  }

  [[nodiscard]] ef::Decision decide(std::size_t branch = 1) const {
    return coordinator->evaluate(experiment, branches[branch]).value();
  }

  ef::Status finalize(std::size_t branch = 1) {
    const auto decision = coordinator->finalize_experiment(experiment, branches[branch], "");
    return decision.status();
  }
};

ef::PublishObservationRequest observation_of(const Lab& lab, const ef::TrialAssignment& assignment, double value) {
  ef::PublishObservationRequest request;
  request.epoch = lab.worker.epoch;
  request.worker = lab.worker.worker;
  request.boot = lab.worker.boot;
  request.observation.id = assignment.metrics.front().observation_id;
  request.observation.experiment = assignment.envelope.experiment;
  request.observation.generation = assignment.envelope.generation;
  request.observation.branch = assignment.envelope.branch;
  request.observation.branch_generation = assignment.envelope.branch_generation;
  request.observation.trial = assignment.envelope.trial;
  request.observation.attempt = assignment.envelope.attempt;
  request.observation.metric = assignment.metrics.front().metric;
  request.observation.producer = lab.worker.producer;
  request.observation.worker = lab.worker.worker;
  request.observation.boot = lab.worker.boot;
  request.observation.epoch = lab.worker.epoch;
  request.observation.value.kind = ef::MetricKind::REAL;
  request.observation.value.real = value;
  return request;
}

ef::ArtifactRecord artifact_of(const ef::TrialAssignment& assignment, std::size_t index, const std::string& locator) {
  ef::ArtifactRecord artifact;
  artifact.id = assignment.artifact_ids[index];
  artifact.experiment = assignment.envelope.experiment;
  artifact.generation = assignment.envelope.generation;
  artifact.branch = assignment.envelope.branch;
  artifact.trial = assignment.envelope.trial;
  artifact.attempt = assignment.envelope.attempt;
  artifact.category = "trace";
  artifact.locator = locator;
  return artifact;
}

bool refused(const ef::ExperimentSpec& spec) {
  auto coordinator = ef::Coordinator::create(config_at());
  return coordinator.ok() && !coordinator.value()->create_experiment(spec).ok();
}

/// The durable state of a lab with one completed trial.
ef::Result<ef::CoordinatorState> recorded_state(const std::filesystem::path& path) {
  Lab lab;
  if (!lab.open(pair_spec(), config_at(path)) || !lab.complete(0, 120.0) || !lab.finalize().ok()) {
    return ef::make_error(ef::ErrorCode::INTERNAL, ef::ErrorStage::NONE, "the recorded lab could not be set up");
  }
  return ef::persistence::load(path, ef::Limits::defaults());
}

ef::Result<ef::CoordinatorState> round_trip(const ef::CoordinatorState& state) {
  const auto image = ef::persistence::serialize(state, ef::Limits::defaults());
  if (!image.ok()) {
    return image.status();
  }
  return ef::persistence::deserialize(image.value(), ef::Limits::defaults());
}
}  // namespace

// --- Durable state ------------------------------------------------------------

EF_TEST(contract, a_retried_trial_survives_a_restart) {
  const auto config = config_at(ef_test::scratch_directory("contract-retry") / "state.efstate");
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(), config));
  const ef::TrialAssignment first = lab.claim(0);
  EF_REQUIRE(lab.publish(first, 119.0).ok());
  EF_REQUIRE(lab.fail(first, true).ok());
  const ef::TrialAssignment second = lab.claim_next();
  EF_REQUIRE(lab.publish(second, 121.0).ok());
  EF_REQUIRE(lab.commit(second).ok());
  EF_CHECK(lab.coordinator->validate_state().ok());
  EF_REQUIRE(lab.restart(config));
  EF_CHECK(lab.state().trials.front().trial.state == ef::TrialState::COMPLETED);
}

EF_TEST(contract, a_large_experiment_can_be_loaded_again) {
  auto state = recorded_state(ef_test::scratch_directory("contract-large") / "state.efstate");
  EF_REQUIRE(state.ok());
  ef::ExperimentRecord& record = state.value().experiments.begin()->second;
  ef::TrialRecord open = record.trials.begin()->second;
  open.state = ef::TrialState::READY;
  open.committed_attempts = 0;
  open.authoritative_attempt = ef::TrialAttemptId{};
  for (int index = 0; index < 5000; ++index) {
    open.id = ef::TrialId::from_value(++state.value().id_watermark_trial);
    record.trials.emplace(open.id, open);
  }
  const auto loaded = round_trip(state.value());
  EF_REQUIRE_MESSAGE(loaded.ok(), loaded.status().to_string());
  EF_CHECK_EQ(loaded.value().experiments.begin()->second.trials.size(), std::size_t{5001});
}

EF_TEST(contract, a_decision_over_many_rejections_can_be_loaded_again) {
  auto state = recorded_state(ef_test::scratch_directory("contract-rejections") / "state.efstate");
  EF_REQUIRE(state.ok());
  ef::Decision& decision = state.value().experiments.begin()->second.decisions.front();
  ef::RejectedEvidence rejection;
  rejection.kind = "observation";
  rejection.reason = ef::ErrorCode::STALE_ATTEMPT;
  decision.rejected_evidence.assign(5000, rejection);
  const auto loaded = round_trip(state.value());
  EF_CHECK_MESSAGE(loaded.ok(), loaded.status().to_string());
}

EF_TEST(contract, a_decision_over_many_metrics_can_be_loaded_again) {
  auto state = recorded_state(ef_test::scratch_directory("contract-constraints") / "state.efstate");
  EF_REQUIRE(state.ok());
  ef::Decision& decision = state.value().experiments.begin()->second.decisions.front();
  const std::string name = "candidate_required_metric:" + std::string(128, 'm');
  decision.constraints.assign(700, ef::ConstraintResult{name, true, "present"});
  const auto loaded = round_trip(state.value());
  EF_REQUIRE_MESSAGE(loaded.ok(), loaded.status().to_string());
  EF_CHECK_EQ(loaded.value().experiments.begin()->second.decisions.front().constraints.back().name, name);
}

EF_TEST(contract, an_undefined_rejection_reason_is_refused_on_load) {
  auto state = recorded_state(ef_test::scratch_directory("contract-reason") / "state.efstate");
  EF_REQUIRE(state.ok());
  ef::RejectedEvidence rejection;
  rejection.kind = "observation";
  rejection.reason = static_cast<ef::ErrorCode>(200);
  state.value().experiments.begin()->second.rejected_evidence.push_back(rejection);
  EF_CHECK_EQ(round_trip(state.value()).status().code(), ef::ErrorCode::CORRUPT_PERSISTENCE);
}

EF_TEST(contract, an_epoch_is_never_issued_twice) {
  const auto config = config_at(ef_test::scratch_directory("contract-epoch") / "state.efstate");
  auto first = ef::Coordinator::create(config);
  EF_REQUIRE(first.ok());
  const ef::CoordinatorEpoch issued = first.value()->epoch();
  first.value().reset();
  auto second = ef::Coordinator::create(config);
  EF_REQUIRE(second.ok());
  EF_CHECK(issued < second.value()->epoch());
  second.value().reset();

  ef::Coordinator::Config last = config;
  last.epoch_seed = std::numeric_limits<std::uint64_t>::max();
  {
    auto exhausted = ef::Coordinator::create(last);
    EF_REQUIRE(exhausted.ok());
    EF_REQUIRE(exhausted.value()->save().ok());
  }
  EF_CHECK(!ef::Coordinator::create(config).ok());
}

EF_TEST(contract, a_mutation_that_cannot_be_saved_does_not_happen) {
  const std::filesystem::path path = ef_test::scratch_directory("contract-undo") / "state.efstate";
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(), config_at(path)));
  // A directory in place of the image cannot be replaced.
  EF_REQUIRE(std::filesystem::remove(path) && std::filesystem::create_directory(path));
  ef::HypothesisRevisionSpec revision;
  revision.statement = "A revision that is never recorded.";
  EF_CHECK(!lab.coordinator->revise_hypothesis(lab.experiment, revision).ok());
  EF_CHECK(!lab.coordinator->retire_branch(lab.experiment, lab.branches[1], "").ok());
  EF_CHECK_EQ(lab.state().definition.generation.value(), 1ull);
  EF_CHECK(lab.state().definition.branches[1].state == ef::BranchState::ACTIVE);
}

EF_TEST(contract, an_acknowledged_commit_is_durable_after_a_failed_save) {
  const std::filesystem::path path = ef_test::scratch_directory("contract-commit") / "state.efstate";
  const std::filesystem::path aside = path.parent_path() / "aside";
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(), config_at(path)));
  const ef::TrialAssignment assignment = lab.claim(0);
  EF_REQUIRE(lab.publish(assignment, 120.0).ok());
  std::filesystem::rename(path, aside);
  EF_REQUIRE(std::filesystem::create_directory(path));
  EF_CHECK(!lab.commit(assignment).ok());
  EF_REQUIRE(std::filesystem::remove(path));
  std::filesystem::rename(aside, path);
  // The worker delivers its completion once more and is told that it holds.
  EF_REQUIRE(lab.commit(assignment).ok());
  EF_REQUIRE(lab.restart(config_at(path)));
  EF_CHECK(lab.state().trials.front().trial.state == ef::TrialState::COMPLETED);
}

EF_TEST(contract, a_state_beyond_the_file_bound_is_refused_before_it_is_written) {
  ef::Coordinator::Config config = config_at(ef_test::scratch_directory("contract-bound") / "state.efstate");
  config.limits.max_state_file_bytes = 6000;
  std::size_t recorded = 0;
  {
    auto coordinator = ef::Coordinator::create(config);
    EF_REQUIRE(coordinator.ok());
    while (recorded < 50 && coordinator.value()->create_experiment(pair_spec()).ok()) {
      ++recorded;
    }
  }
  EF_CHECK(recorded < 50);
  auto restarted = ef::Coordinator::create(config);
  EF_REQUIRE_MESSAGE(restarted.ok(), restarted.status().to_string());
  EF_CHECK_EQ(restarted.value()->list_experiments().value().size(), recorded);
}

EF_TEST(contract, a_trial_without_retries_fails_when_its_coordinator_is_lost) {
  const auto config = config_at(ef_test::scratch_directory("contract-no-retry") / "state.efstate");
  ef::ExperimentSpec spec = pair_spec();
  spec.retry_policy = ef::RetryPolicy::NO_RETRY;
  Lab lab;
  EF_REQUIRE(lab.open(spec, config));
  EF_REQUIRE(lab.claim(0).envelope.trial.valid());
  EF_REQUIRE(lab.restart(config));
  EF_CHECK(lab.state().trials.front().trial.state == ef::TrialState::FAILED);
}

EF_TEST(contract, an_artifact_reference_survives_a_restart_unchanged) {
  const auto config = config_at(ef_test::scratch_directory("contract-artifact") / "state.efstate");
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(), config));
  const ef::TrialAssignment assignment = lab.claim(0);
  ef::PublishArtifactRequest request;
  request.epoch = lab.worker.epoch;
  request.worker = lab.worker.worker;
  request.boot = lab.worker.boot;
  request.artifact = artifact_of(assignment, 0, "synthetic://trace");
  request.artifact.provenance.assign(1000, 'p');
  EF_REQUIRE(lab.coordinator->publish_artifact(request).ok());
  EF_REQUIRE(lab.restart(config));
  EF_CHECK_EQ(lab.state().artifacts.front().provenance, request.artifact.provenance);
}

// --- Definitions --------------------------------------------------------------

EF_TEST(contract, a_definition_the_state_cannot_hold_is_refused) {
  ef::ExperimentSpec key = pair_spec();
  key.branches[0].parameters.push_back(ef::make_text_parameter(std::string(200, 'k'), "1"));
  EF_CHECK(refused(key));
  ef::ExperimentSpec fingerprint = pair_spec();
  fingerprint.branches[0].environment_fingerprint.assign(600, 'f');
  EF_CHECK(refused(fingerprint));
  ef::ExperimentSpec categories = pair_spec();
  categories.metrics[0].categories.assign(300, "c");
  EF_CHECK(refused(categories));
  ef::ExperimentSpec role = pair_spec();
  role.branches[1].role = static_cast<ef::BranchRole>(9);
  EF_CHECK(refused(role));
}

EF_TEST(contract, a_bound_that_is_not_a_number_is_refused) {
  ef::ExperimentSpec bound = pair_spec();
  bound.metrics[0].lower_bound = std::nan("");
  EF_CHECK(refused(bound));
  ef::ExperimentSpec threshold = pair_spec();
  threshold.rules[0].threshold = std::nan("");
  EF_CHECK(refused(threshold));
}

EF_TEST(contract, a_second_baseline_is_refused_at_definition) {
  ef::ExperimentSpec spec = pair_spec();
  spec.branches.push_back(spec.branches[0]);
  spec.branches.back().name = "second-baseline";
  EF_CHECK(refused(spec));
}

EF_TEST(contract, a_rule_cannot_decide_on_a_category) {
  ef::ExperimentSpec spec = pair_spec();
  spec.metrics[0].kind = ef::MetricKind::CATEGORICAL;
  spec.metrics[0].aggregation = ef::AggregationRule::MAJORITY;
  spec.rules[0].op = ef::ComparisonOp::MAX_REGRESSION_TOLERANCE;
  EF_CHECK(refused(spec));
  spec.rules[0].op = ef::ComparisonOp::REPORT_ONLY;
  EF_CHECK(!refused(spec));
}

EF_TEST(contract, a_fork_keeps_the_environment_it_declares) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  ef::BranchSpec fork;
  fork.name = "other-host";
  fork.environment_fingerprint = "other-x64";
  fork.input_set = std::string("other-inputs");
  EF_REQUIRE(lab.coordinator->fork_branch(lab.experiment, lab.branches[1], fork).ok());
  EF_CHECK_EQ(lab.state().definition.branches.back().environment_fingerprint, std::string("other-x64"));
  EF_CHECK(lab.state().definition.branches.back().input_set_present);
}

// --- Lifecycle ----------------------------------------------------------------

EF_TEST(contract, finalizing_an_unknown_branch_leaves_the_experiment_open) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  const auto decision = lab.coordinator->finalize_experiment(lab.experiment, ef::BranchId::from_value(999), "typo");
  EF_CHECK_EQ(decision.status().code(), ef::ErrorCode::NOT_FOUND);
  EF_CHECK(lab.state().state == ef::ExperimentState::OPEN);
  EF_CHECK(lab.coordinator->validate_state().ok());
}

EF_TEST(contract, a_restored_generation_can_be_executed_again) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_REQUIRE(lab.finalize().ok());
  const auto first = ef::ExperimentGeneration::from_value(1);
  EF_REQUIRE(lab.coordinator->rollback(lab.experiment, first, "reopen").ok());
  ef::HypothesisRevisionSpec revision;
  revision.statement = "A second revision.";
  EF_REQUIRE(lab.coordinator->revise_hypothesis(lab.experiment, revision).ok());
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_REQUIRE(lab.coordinator->rollback(lab.experiment, first, "restore").ok());
  EF_CHECK(lab.complete_all({120.0}, {95.0}));
  EF_CHECK(lab.decide().outcome == ef::DecisionOutcome::ACCEPT);
  // The next revision uses the number of the abandoned generation again.
  EF_REQUIRE(lab.coordinator->revise_hypothesis(lab.experiment, revision).ok());
  EF_CHECK(lab.complete_all({120.0}, {95.0}));
}

EF_TEST(contract, a_superseded_branch_does_not_supersede_its_experiment) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_REQUIRE(lab.finalize().ok());
  const auto first = ef::ExperimentGeneration::from_value(1);
  EF_REQUIRE(lab.coordinator->rollback(lab.experiment, first, "reopen").ok());
  ef::BranchSpec fork;
  fork.name = "later";
  const auto later = lab.coordinator->fork_branch(lab.experiment, lab.branches[1], fork);
  EF_REQUIRE(later.ok());
  EF_REQUIRE(lab.coordinator->retire_branch(lab.experiment, later.value(), "").ok());
  EF_REQUIRE(lab.finalize().ok());
  // The later branch did not exist at the recorded point of the first decision.
  const auto points = lab.state().rollback_points;
  EF_REQUIRE(lab.coordinator->rollback(lab.experiment, first, "reopen again").ok());
  ef::HypothesisRevisionSpec revision;
  revision.statement = "Another revision.";
  EF_REQUIRE(lab.coordinator->revise_hypothesis(lab.experiment, revision).ok());
  ef::BranchSpec last;
  last.name = "last";
  const auto superseded = lab.coordinator->fork_branch(lab.experiment, lab.branches[1], last);
  EF_REQUIRE(superseded.ok());
  EF_REQUIRE(lab.coordinator->retire_branch(lab.experiment, superseded.value(), "").ok());
  EF_REQUIRE(lab.coordinator->rollback(lab.experiment, first, "drop it").ok());
  EF_CHECK(lab.state().definition.branches.back().state == ef::BranchState::SUPERSEDED);
  const auto decision = lab.coordinator->finalize_experiment(lab.experiment, superseded.value(), "");
  EF_REQUIRE(decision.ok());
  EF_CHECK(decision.value().outcome == ef::DecisionOutcome::SUPERSEDED);
  EF_CHECK(lab.state().state == ef::ExperimentState::OPEN);
}

EF_TEST(contract, a_finalized_experiment_refuses_branch_retirement) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_REQUIRE(lab.finalize().ok());
  EF_CHECK_EQ(lab.coordinator->retire_branch(lab.experiment, lab.branches[1], "").status().code(),
              ef::ErrorCode::INVALID_TRANSITION);
}

EF_TEST(contract, a_retry_can_take_a_new_trial_identity) {
  ef::ExperimentSpec spec = pair_spec();
  spec.retry_policy = ef::RetryPolicy::NEW_TRIAL_IDENTITY;
  spec.max_attempts_per_trial = 2;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  const ef::TrialAssignment first = lab.claim(0);
  EF_REQUIRE(lab.fail(first, true).ok());
  const ef::TrialAssignment second = lab.claim_next();
  EF_REQUIRE(second.envelope.trial.valid());
  EF_CHECK(second.envelope.trial != first.envelope.trial);
  EF_CHECK_EQ(second.attempt_number.value(), 2ull);
  // The new identity inherits the budget, so the chain ends here.
  EF_REQUIRE(lab.fail(second, true).ok());
  EF_CHECK(!lab.claim_next().envelope.trial.valid());
  EF_CHECK(lab.coordinator->validate_state().ok());
}

EF_TEST(contract, only_a_final_failure_invalidates_the_branch) {
  ef::ExperimentSpec spec = pair_spec();
  spec.partial_failure_policy = ef::PartialFailurePolicy::INVALIDATE_BRANCH;
  spec.max_attempts_per_trial = 2;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.fail(lab.claim(1), true).ok());
  EF_CHECK(lab.state().definition.branches[1].state == ef::BranchState::ACTIVE);
  EF_REQUIRE(lab.fail(lab.claim_next(), true).ok());
  EF_CHECK(lab.state().definition.branches[1].state == ef::BranchState::INVALID);
}

EF_TEST(contract, a_lost_worker_invalidates_the_branch_like_a_reported_failure) {
  ef::ExperimentSpec spec = pair_spec();
  spec.partial_failure_policy = ef::PartialFailurePolicy::INVALIDATE_BRANCH;
  spec.max_attempts_per_trial = 1;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.claim(1).envelope.trial.valid());
  EF_REQUIRE(lab.coordinator
                 ->revoke_worker(lab.worker.worker, lab.worker.boot, ef::FailureKind::PRODUCER_LOSS, "lost")
                 .ok());
  EF_CHECK(lab.state().definition.branches[1].state == ef::BranchState::INVALID);
}

// --- Workers ------------------------------------------------------------------

EF_TEST(contract, a_replayed_registration_does_not_displace_the_live_worker) {
  const auto config = config_at(ef_test::scratch_directory("contract-replay") / "state.efstate");
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(), config));
  const ef_fixture::TestWorker previous = lab.worker;
  EF_REQUIRE(lab.restart(config, 0x3333));
  EF_CHECK(!ef_fixture::register_worker(*lab.coordinator, 1, previous.boot.value()).ok());
  ef::HeartbeatRequest heartbeat;
  heartbeat.epoch = lab.worker.epoch;
  heartbeat.worker = lab.worker.worker;
  heartbeat.boot = lab.worker.boot;
  EF_CHECK(lab.coordinator->heartbeat(heartbeat).ok());
}

EF_TEST(contract, worker_restarts_do_not_use_up_the_worker_bound) {
  ef::Coordinator::Config config = config_at(ef_test::scratch_directory("contract-restarts") / "state.efstate");
  config.limits.max_registered_workers = 4;
  auto coordinator = ef::Coordinator::create(config);
  EF_REQUIRE(coordinator.ok());
  for (std::uint64_t boot = 1; boot <= 10; ++boot) {
    EF_CHECK(ef_fixture::register_worker(*coordinator.value(), 1, boot).ok());
  }
  coordinator.value().reset();
  EF_CHECK(ef::Coordinator::create(config).ok());
}

EF_TEST(contract, a_closed_experiment_gives_its_worker_back) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(120.0, 95.0, 2)));
  ef::RegisterWorkerRequest request;
  request.worker = ef::WorkerId::from_value(2);
  request.boot = ef::WorkerBootId::from_value(0x77);
  request.max_concurrent_assignments = 1;
  const auto single = lab.coordinator->register_worker(request);
  EF_REQUIRE(single.ok() && single.value().accepted);
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_REQUIRE(lab.coordinator->create_trial(lab.experiment, lab.branches[0], "").ok());
  ef_fixture::TestWorker slow;
  slow.worker = request.worker;
  slow.boot = request.boot;
  slow.epoch = single.value().epoch;
  slow.producer = single.value().producer;
  EF_REQUIRE(ef_fixture::claim_one(*lab.coordinator, slow).ok());
  EF_REQUIRE(lab.finalize().ok());
  EF_REQUIRE(lab.state().state == ef::ExperimentState::FINALIZED);
  const auto next = lab.coordinator->create_experiment(pair_spec());
  EF_REQUIRE(next.ok());
  const ef::BranchId branch = lab.coordinator->snapshot(next.value()).value().definition.branches[0].id;
  EF_REQUIRE(lab.coordinator->create_trial(next.value(), branch, "").ok());
  EF_CHECK(ef_fixture::claim_one(*lab.coordinator, slow).ok());
}

// --- Evidence -----------------------------------------------------------------

EF_TEST(contract, a_refused_commit_records_none_of_its_artifacts) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  const ef::TrialAssignment assignment = lab.claim(0);
  EF_REQUIRE(lab.publish(assignment, 120.0).ok());
  ef::CommitTrialRequest request;
  request.epoch = lab.worker.epoch;
  request.worker = lab.worker.worker;
  request.boot = lab.worker.boot;
  request.envelope = assignment.envelope;
  request.artifacts = {artifact_of(assignment, 0, "synthetic://ok"), artifact_of(assignment, 1, "")};
  EF_CHECK(!lab.coordinator->commit_trial(request).ok());
  EF_CHECK(lab.state().artifacts.empty());
  EF_CHECK(lab.state().trials.front().trial.artifacts.empty());
}

EF_TEST(contract, an_identity_the_coordinator_never_reserved_is_refused) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  const ef::TrialAssignment assignment = lab.claim(0);
  ef::PublishObservationRequest observation = observation_of(lab, assignment, 120.0);
  observation.observation.id = ef::ObservationId::from_value(1000000);
  EF_CHECK(!lab.coordinator->publish_observation(observation).ok());
  observation.observation.id = ef::ObservationId{};
  EF_CHECK(!lab.coordinator->publish_observation(observation).ok());
  ef::PublishArtifactRequest artifact;
  artifact.epoch = lab.worker.epoch;
  artifact.worker = lab.worker.worker;
  artifact.boot = lab.worker.boot;
  artifact.artifact = artifact_of(assignment, 0, "synthetic://trace");
  artifact.artifact.id = ef::ArtifactId::from_value(1000000);
  EF_CHECK(!lab.coordinator->publish_artifact(artifact).ok());
  EF_CHECK(lab.coordinator->validate_state().ok());
}

EF_TEST(contract, an_observation_records_the_incarnation_that_published_it) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  ef::PublishObservationRequest request = observation_of(lab, lab.claim(0), 120.0);
  request.observation.worker = ef::WorkerId::from_value(99);
  request.observation.boot = ef::WorkerBootId::from_value(99);
  EF_REQUIRE(lab.coordinator->publish_observation(request).ok());
  EF_CHECK(lab.state().observations.front().worker == lab.worker.worker);
  EF_CHECK(lab.state().observations.front().boot == lab.worker.boot);
}

EF_TEST(contract, evidence_delivered_twice_is_accepted_after_the_commit_too) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  const ef::TrialAssignment assignment = lab.claim(0);
  const ef::PublishObservationRequest request = observation_of(lab, assignment, 120.0);
  EF_REQUIRE(lab.coordinator->publish_observation(request).ok());
  EF_REQUIRE(lab.commit(assignment).ok());
  EF_CHECK(lab.coordinator->publish_observation(request).ok());
  EF_CHECK(lab.state().rejected_evidence.empty());
}

EF_TEST(contract, a_repeated_nan_observation_is_the_same_evidence) {
  ef::ExperimentSpec spec = pair_spec();
  spec.metrics[0].accepts_non_finite = true;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  const ef::PublishObservationRequest request = observation_of(lab, lab.claim(0), std::nan(""));
  EF_REQUIRE(lab.coordinator->publish_observation(request).ok());
  EF_CHECK(lab.coordinator->publish_observation(request).ok());
}

EF_TEST(contract, retained_late_evidence_keeps_the_state_valid) {
  ef::ExperimentSpec spec = pair_spec();
  spec.late_evidence_policy = ef::LateEvidencePolicy::RETAIN_HISTORICAL;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  const ef::TrialAssignment assignment = lab.claim(0);
  EF_REQUIRE(lab.publish(assignment, 120.0).ok());
  EF_REQUIRE(lab.commit(assignment).ok());
  EF_CHECK(!lab.publish(assignment, 60.0).ok());
  EF_CHECK_MESSAGE(lab.coordinator->validate_state().ok(), lab.coordinator->validate_state().to_string());
}

EF_TEST(contract, retained_late_evidence_never_counts) {
  ef::ExperimentSpec spec = pair_spec();
  spec.late_evidence_policy = ef::LateEvidencePolicy::RETAIN_HISTORICAL;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  const ef::TrialAssignment assignment = lab.claim(0);
  const ef::TrialAssignment other = lab.claim(1);
  EF_REQUIRE(lab.publish(assignment, 120.0).ok());
  EF_REQUIRE(lab.commit(assignment).ok());
  ef::PublishObservationRequest late = observation_of(lab, assignment, 60.0);
  late.observation.id = other.metrics.front().observation_id;
  EF_CHECK(!lab.coordinator->publish_observation(late).ok());
  EF_CHECK_EQ(lab.state().observations.size(), std::size_t{2});
  EF_CHECK_EQ(lab.decide().evidence[0].aggregates[0].invalid_count, 0u);
}

EF_TEST(contract, one_trial_cannot_use_the_observation_budget_of_the_others) {
  ef::Coordinator::Config config = config_at();
  config.limits.max_observations_per_trial = 2;
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec(120.0, 95.0, 2), config));
  const std::vector<ef::TrialAssignment> claims = {lab.claim(0), lab.claim(0), lab.claim(1)};
  std::vector<bool> accepted;
  for (const ef::TrialAssignment& reserved : claims) {
    ef::PublishObservationRequest request = observation_of(lab, claims[0], 1.0);
    request.observation.id = reserved.metrics.front().observation_id;
    request.observation.validity = ef::ObservationValidity::INVALID;
    accepted.push_back(lab.coordinator->publish_observation(request).ok());
  }
  EF_CHECK(accepted == (std::vector<bool>{true, true, false}));
}

EF_TEST(contract, an_artifact_of_a_superseded_generation_is_not_current) {
  Lab lab;
  EF_REQUIRE(lab.open(pair_spec()));
  const ef::TrialAssignment assignment = lab.claim(0);
  ef::PublishArtifactRequest request;
  request.epoch = lab.worker.epoch;
  request.worker = lab.worker.worker;
  request.boot = lab.worker.boot;
  request.artifact = artifact_of(assignment, 0, "synthetic://trace");
  EF_REQUIRE(lab.coordinator->publish_artifact(request).ok());
  ef::HypothesisRevisionSpec revision;
  revision.statement = "The generation of the artifact is superseded.";
  EF_REQUIRE(lab.coordinator->revise_hypothesis(lab.experiment, revision).ok());
  EF_CHECK(!lab.state().artifacts.front().current);
}

// --- Aggregation and decision -------------------------------------------------

EF_TEST(contract, an_aggregate_over_a_value_that_is_not_a_number_is_none) {
  ef::ExperimentSpec spec = pair_spec(1.0, 1.0, 3);
  spec.metrics[0].accepts_non_finite = true;
  spec.metrics[0].aggregation = ef::AggregationRule::MIN;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete_all({1.0, std::nan(""), 2.0}, {1.0}));
  EF_CHECK(std::isnan(lab.decide().evidence[0].aggregates[0].value));
}

EF_TEST(contract, a_boolean_metric_has_a_majority) {
  ef::ExperimentSpec spec = pair_spec(1.0, 1.0, 3);
  spec.metrics[0].kind = ef::MetricKind::BOOLEAN;
  spec.metrics[0].direction = ef::MetricDirection::MAXIMIZE;
  spec.metrics[0].aggregation = ef::AggregationRule::MAJORITY;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete_all({0.0, 0.0, 1.0}, {1.0, 0.0, 1.0}));
  const ef::Decision decision = lab.decide();
  EF_CHECK_EQ(decision.evidence[0].aggregates[0].value, 0.0);
  EF_CHECK_EQ(decision.evidence[1].aggregates[0].value, 1.0);
  EF_CHECK(decision.outcome == ef::DecisionOutcome::ACCEPT);
}

EF_TEST(contract, improvement_of_a_target_metric_means_closer_to_the_target) {
  ef::ExperimentSpec spec = pair_spec(100.0, 200.0);
  spec.metrics[0].direction = ef::MetricDirection::TARGET;
  EF_CHECK(refused(spec));
  spec.metrics[0].target_low = 90.0;
  spec.metrics[0].target_high = 110.0;
  Lab away;
  EF_REQUIRE(away.open(spec));
  EF_REQUIRE(away.complete_all({100.0}, {200.0}));
  EF_CHECK(away.decide().outcome == ef::DecisionOutcome::REJECT);
  Lab closer;
  EF_REQUIRE(closer.open(spec));
  EF_REQUIRE(closer.complete_all({200.0}, {100.0}));
  EF_CHECK(closer.decide().outcome == ef::DecisionOutcome::ACCEPT);
}

EF_TEST(contract, a_range_can_be_decided_without_a_baseline) {
  ef::ExperimentSpec spec = pair_spec();
  spec.branches.erase(spec.branches.begin());
  spec.require_baseline = false;
  spec.rules[0].op = ef::ComparisonOp::TARGET_RANGE;
  spec.rules[0].target_low = 90.0;
  spec.rules[0].target_high = 100.0;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete(0, 95.0));
  EF_CHECK(lab.decide(0).outcome == ef::DecisionOutcome::ACCEPT);
}

EF_TEST(contract, majority_wins_needs_the_fraction_the_policy_sets) {
  ef::ExperimentSpec spec = pair_spec(100.0, 100.0, 4);
  spec.rules[0].op = ef::ComparisonOp::MAJORITY_WINS;
  spec.rules[0].threshold = 0.0;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete_all({100.0, 100.0, 100.0, 100.0}, {90.0, 110.0, 120.0, 130.0}));
  EF_CHECK(lab.decide().outcome == ef::DecisionOutcome::REJECT);
}

EF_TEST(contract, a_weighted_score_decides_on_its_own) {
  ef::ExperimentSpec spec = pair_spec();
  spec.rules.clear();
  spec.use_weighted_score = true;
  spec.accept_score_threshold = 0.1;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_CHECK(lab.decide().outcome == ef::DecisionOutcome::ACCEPT);
}

EF_TEST(contract, a_report_only_rule_is_reported) {
  ef::ExperimentSpec spec = pair_spec();
  spec.rules.push_back(spec.rules[0]);
  spec.rules[1].op = ef::ComparisonOp::REPORT_ONLY;
  spec.rules[1].priority = 1;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  const ef::Decision decision = lab.decide();
  EF_REQUIRE(decision.factors.size() == 2);
  EF_CHECK(!decision.factors[1].decisive);
  EF_CHECK_EQ(decision.factors[1].candidate_value, 95.0);
  EF_CHECK(decision.outcome == ef::DecisionOutcome::ACCEPT);
}

EF_TEST(contract, an_invalid_observation_of_an_optional_metric_counts) {
  ef::ExperimentSpec spec = pair_spec();
  spec.reject_on_any_invalid_observation = true;
  spec.metrics.push_back(spec.metrics[0]);
  spec.metrics[1].name = "memory";
  spec.metrics[1].required = false;
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete(0, 120.0));
  const ef::TrialAssignment candidate = lab.claim(1);
  EF_REQUIRE(lab.publish(candidate, 95.0).ok());
  EF_REQUIRE(lab.publish(candidate, 1.0, ef::ObservationValidity::INVALID, "memory").ok());
  EF_REQUIRE(lab.commit(candidate).ok());
  EF_CHECK(lab.decide().outcome == ef::DecisionOutcome::INVALID);
}

EF_TEST(contract, an_undeclared_environment_does_not_match_a_declared_one) {
  ef::ExperimentSpec spec = pair_spec();
  spec.branches[1].environment_fingerprint.clear();
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  EF_REQUIRE(lab.complete_all({120.0}, {95.0}));
  EF_CHECK(lab.decide().outcome == ef::DecisionOutcome::INVALID);
}

// --- Reproducibility ----------------------------------------------------------

EF_TEST(contract, a_missing_executable_identity_is_named) {
  ef::ExperimentSpec spec = pair_spec();
  spec.provenance.clear();
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  const auto record = lab.coordinator->reproducibility(lab.experiment, lab.branches[1]);
  EF_REQUIRE(record.ok());
  const auto& missing = record.value().missing_materials;
  EF_CHECK(std::find(missing.begin(), missing.end(), "executable-identity") != missing.end());
}

EF_TEST(contract, a_reproducibility_record_holds_only_authoritative_evidence) {
  ef::ExperimentSpec spec = pair_spec();
  spec.seed_policy = ef::SeedPolicy::NONE;
  spec.experiment_seed.reset();
  Lab lab;
  EF_REQUIRE(lab.open(spec));
  const ef::TrialAssignment abandoned = lab.claim(1);
  EF_REQUIRE(lab.publish(abandoned, 90.0).ok());
  EF_REQUIRE(lab.fail(abandoned, true).ok());
  const ef::TrialAssignment committed = lab.claim_next();
  EF_REQUIRE(lab.publish(committed, 95.0).ok());
  EF_REQUIRE(lab.commit(committed).ok());
  const auto record = lab.coordinator->reproducibility(lab.experiment, lab.branches[1]);
  EF_REQUIRE(record.ok());
  EF_CHECK_EQ(record.value().observation_count, 1u);
  // The seed policy says that no seed is needed.
  const auto& missing = record.value().missing_materials;
  EF_CHECK(std::find(missing.begin(), missing.end(), "seed") == missing.end());
}
