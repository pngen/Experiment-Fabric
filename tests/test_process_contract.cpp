// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#include <algorithm>
#include <string>
#include <vector>

#include "fixtures.hpp"
#include "test_support.hpp"

/// \file
/// Documented contracts of the command-line programs, run as real processes.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
namespace ef = experiment_fabric;

/// Runs a program to its end and returns its exit code. The program ends with
/// the test process if that ends first.
int run(const std::string& executable, const std::vector<std::string>& arguments) {
  static const HANDLE job = []() {
    const HANDLE created = CreateJobObjectA(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    (void)SetInformationJobObject(created, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    return created;
  }();
  std::string command = "\"" + executable + "\"";
  std::replace(command.begin(), command.end(), '/', '\\');
  for (const std::string& argument : arguments) {
    command += " \"" + argument + "\"";
  }
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                     nullptr, &startup, &process) == FALSE) {
    return -1;
  }
  (void)AssignProcessToJobObject(job, process.hProcess);
  (void)ResumeThread(process.hThread);
  (void)WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 0;
  (void)GetExitCodeProcess(process.hProcess, &code);
  (void)CloseHandle(process.hThread);
  (void)CloseHandle(process.hProcess);
  return static_cast<int>(code);
}
}  // namespace

EF_TEST(contract, malformed_numbers_are_refused) {
  EF_CHECK_EQ(run(EF_WORKER_EXE, {"--port", "1x"}), 2);
  EF_CHECK_EQ(run(EF_WORKER_EXE, {"--port", "70000"}), 2);
  EF_CHECK_EQ(run(EF_CTL_EXE, {"--port", "-1", "status"}), 2);
  EF_CHECK_EQ(run(EF_COORDINATOR_EXE, {"--port", "70000"}), 2);
}

EF_TEST(contract, a_coordinator_without_its_port_adds_no_experiment) {
  const std::filesystem::path state = ef_test::scratch_directory("contract-port") / "state.efstate";
  auto running = ef::Coordinator::create(ef::Coordinator::Config{});
  EF_REQUIRE(running.ok() && running.value()->start_server().ok());
  EF_CHECK_EQ(run(EF_COORDINATOR_EXE, {"--state", state.string(), "--port", std::to_string(running.value()->port()),
                                       "--scenario", "latency"}),
              3);
  const auto left = ef::persistence::load(state, ef::Limits::defaults());
  EF_REQUIRE(left.ok());
  EF_CHECK(left.value().experiments.empty());
}

EF_TEST(contract, a_port_file_that_cannot_be_written_is_a_failure) {
  const std::filesystem::path missing = ef_test::scratch_directory("contract-port-file") / "missing" / "port";
  EF_CHECK_EQ(run(EF_COORDINATOR_EXE, {"--port-file", missing.string()}), 3);
}
#endif  // _WIN32
