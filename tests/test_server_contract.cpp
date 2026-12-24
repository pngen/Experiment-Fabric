// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <memory>
#include <string>
#include <vector>

#include "experiment_fabric/client.hpp"
#include "experiment_fabric/worker.hpp"
#include "fixtures.hpp"
#include "test_support.hpp"

/// \file
/// Documented contracts of the control plane, over real loopback sockets.

namespace {
namespace ef = experiment_fabric;
using ef_fixture::BranchFixture;

ef::Result<std::unique_ptr<ef::Coordinator>> serve(const ef::Coordinator::Config& config) {
  auto coordinator = ef::Coordinator::create(config);
  if (coordinator.ok()) {
    const ef::Status started = coordinator.value()->start_server();
    if (!started.ok()) {
      return started;
    }
  }
  return coordinator;
}

std::unique_ptr<ef::Client> connect(const ef::Coordinator& coordinator) {
  ef::Client::Config config;
  config.host = "127.0.0.1";
  config.port = coordinator.port();
  auto client = ef::Client::connect(config);
  return client.ok() ? std::move(client.value()) : nullptr;
}

ef::ExperimentSpec two_branches() {
  return ef_fixture::latency_spec({BranchFixture{"baseline", ef::BranchRole::BASELINE, 120.0, 1, false},
                                   BranchFixture{"candidate", ef::BranchRole::CANDIDATE, 95.0, 1, false}});
}
}  // namespace

EF_TEST(contract, a_port_in_use_is_refused) {
  auto first = serve(ef::Coordinator::Config{});
  EF_REQUIRE(first.ok());
  ef::Coordinator::Config config;
  config.listen_port = first.value()->port();
  EF_CHECK(!serve(config).ok());
}

EF_TEST(contract, connections_beyond_the_bound_are_refused) {
  ef::Coordinator::Config config;
  config.max_connection_threads = 1;
  config.limits.max_connections = 2;
  auto coordinator = serve(config);
  EF_REQUIRE(coordinator.ok());
  const auto served = connect(*coordinator.value());
  EF_REQUIRE(served != nullptr && served->query(ef::QueryKind::STATUS, "").ok());
  const auto waiting = connect(*coordinator.value());
  const auto refused = connect(*coordinator.value());
  EF_REQUIRE(waiting != nullptr && refused != nullptr);
  EF_CHECK(!refused->query(ef::QueryKind::STATUS, "").ok());
}

EF_TEST(contract, a_reply_beyond_the_frame_bound_is_reported) {
  ef::Coordinator::Config config;
  config.limits.max_frame_payload_bytes = 600;
  auto coordinator = serve(config);
  EF_REQUIRE(coordinator.ok());
  const auto experiment = coordinator.value()->create_experiment(two_branches());
  EF_REQUIRE(experiment.ok());
  const auto client = connect(*coordinator.value());
  EF_REQUIRE(client != nullptr);
  EF_CHECK_EQ(client->query(ef::QueryKind::EXPERIMENT_SNAPSHOT, experiment.value().to_string()).status().code(),
              ef::ErrorCode::RESOURCE_EXHAUSTED);
  EF_CHECK(client->query(ef::QueryKind::STATUS, "").ok());
}

EF_TEST(contract, a_request_without_a_body_refuses_trailing_bytes) {
  auto coordinator = serve(ef::Coordinator::Config{});
  EF_REQUIRE(coordinator.ok());
  const auto client = connect(*coordinator.value());
  EF_REQUIRE(client != nullptr);
  const std::vector<std::uint8_t> trailing = {1};
  EF_CHECK(client->request(ef::MessageType::HELLO, {}).ok());
  EF_CHECK_EQ(client->request(ef::MessageType::HELLO, trailing).status().code(), ef::ErrorCode::PROTOCOL_ERROR);
  EF_CHECK_EQ(client->request(ef::MessageType::SHUTDOWN, trailing).status().code(), ef::ErrorCode::PROTOCOL_ERROR);
  EF_CHECK(!coordinator.value()->shutdown_requested());
}

EF_TEST(contract, artifacts_without_a_reserved_identity_fail_the_trial) {
  ef::Coordinator::Config config;
  config.limits.max_artifacts_per_attempt = 1;
  auto coordinator = serve(config);
  EF_REQUIRE(coordinator.ok());
  const auto experiment = coordinator.value()->create_experiment(two_branches());
  EF_REQUIRE(experiment.ok());
  const auto branch = coordinator.value()->snapshot(experiment.value()).value().definition.branches[0].id;
  EF_REQUIRE(coordinator.value()->create_trial(experiment.value(), branch, "").ok());
  ef::Worker::Config worker_config;
  worker_config.port = coordinator.value()->port();
  worker_config.worker = ef::WorkerId::from_value(1);
  auto worker = ef::Worker::create(worker_config);
  EF_REQUIRE(worker.ok() && worker.value()->connect_and_register().ok());
  EF_REQUIRE(worker.value()
                 ->run_once([](const ef::TrialAssignment& assignment, const ef::WorkerTaskContext&) {
                   ef::TrialOutcome outcome;
                   outcome.succeeded = true;
                   ef::NamedObservation observation;
                   observation.metric = assignment.metrics.front().name;
                   observation.value.real = 120.0;
                   outcome.observations.push_back(observation);
                   ef::NamedArtifact artifact;
                   artifact.category = "trace";
                   artifact.locator = "synthetic://trace";
                   outcome.artifacts.assign(2, artifact);
                   return outcome;
                 })
                 .ok());
  const auto state = coordinator.value()->snapshot(experiment.value());
  EF_REQUIRE(state.ok());
  EF_CHECK(state.value().trials.front().trial.state == ef::TrialState::FAILED);
  EF_CHECK(state.value().artifacts.empty());
}
