// Backpressure Fabric - documented promises of the transport, the child
// processes and the command line tool.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "backpressure/backpressure.hpp"
#include "framework.hpp"
#include "run_program.hpp"

using namespace backpressure;

namespace {

constexpr const char* kRoleVariable = "BPFAB_CONTRACT_CHILD";

// This program starts itself again as the child. The role stands in the
// environment and is taken before any case runs.
int take_child_role() {
  const char* const role = std::getenv(kRoleVariable);
  if (role == nullptr || *role == '\0') {
    return 0;
  }
  if (std::strncmp(role, "stay:", 5) == 0) {
    // Lives until the parent closes the connection.
    Result<Connection> parent =
        Connection::connect_loopback(static_cast<std::uint16_t>(std::atoi(role + 5)));
    if (!parent.ok()) {
      std::_Exit(3);
    }
    (void)parent.value().receive();
  }
  std::_Exit(0);
}

[[maybe_unused]] const int g_child_role = take_child_role();

void set_role(const std::string& role) {
#if defined(_WIN32)
  (void)::_putenv_s(kRoleVariable, role.c_str());
#else
  (void)::setenv(kRoleVariable, role.c_str(), 1);
#endif
}

Result<ProcessHandle> start_role(const std::string& role) {
  BPFAB_TRY_DECL(const std::string, executable, current_executable_path());
  set_role(role);
  Result<ProcessHandle> child = spawn_process({executable}, SpawnOptions{});
  set_role("");
  return child;
}

/// A child that is running when start() returns and until this object ends.
class RunningChild {
 public:
  RunningChild() = default;
  RunningChild(const RunningChild&) = delete;
  RunningChild& operator=(const RunningChild&) = delete;
  ~RunningChild() {
    (void)link_.close();
    if (process_.valid()) {
      (void)wait_process(process_);
    }
  }

  Status start() {
    BPFAB_TRY_DECL(Listener, control, Listener::bind_loopback(0));
    BPFAB_TRY_ASSIGN(process_, start_role("stay:" + std::to_string(control.port())));
    for (;;) {
      Result<Connection> accepted = control.accept_within(1000u);
      if (accepted.ok()) {
        link_ = std::move(accepted).value();
        return Status::success();
      }
      BPFAB_TRY_DECL(const bool, running, process_running(process_));
      if (!running) {
        return Status::error(ErrorCode::NotFound, "child ended before it connected");
      }
    }
  }

 private:
  ProcessHandle process_{};
  Connection link_{};
};

struct ConnectionPair {
  Connection near_end{};
  Connection far_end{};
};

Result<ConnectionPair> connected_pair() {
  BPFAB_TRY_DECL(Listener, listener, Listener::bind_loopback(0));
  ConnectionPair pair;
  BPFAB_TRY_ASSIGN(pair.near_end, Connection::connect_loopback(listener.port()));
  BPFAB_TRY_ASSIGN(pair.far_end, listener.accept_one());
  return Result<ConnectionPair>(std::move(pair));
}

}  // namespace

BPFAB_TEST(contract_programs, a_stream_is_not_read_on_after_a_refused_frame) {
  BPFAB_REQUIRE_RESULT(pair, connected_pair());
  // The payload of a frame that is too large for the receiver looks like a
  // complete frame itself.
  Frame hidden;
  hidden.type = MessageType::Shutdown;
  Frame outer;
  outer.type = MessageType::Publish;
  BPFAB_REQUIRE_OK(encode_frame(hidden, outer.payload));
  BPFAB_REQUIRE_OK(pair.near_end.send(outer));

  BPFAB_REQUIRE_CODE(pair.far_end.receive(8u), ErrorCode::OversizedInput);
  BPFAB_REQUIRE_CODE(pair.far_end.receive(), ErrorCode::NotReady);

  // The refusal can still be reported to the peer, also after a move.
  Connection moved = std::move(pair.far_end);
  BPFAB_REQUIRE_CODE(moved.receive(), ErrorCode::NotReady);
  Frame reason;
  reason.type = MessageType::Error;
  BPFAB_REQUIRE_OK(moved.send(reason));
  BPFAB_REQUIRE_RESULT(reported, pair.near_end.receive());
  BPFAB_CHECK(reported.type == MessageType::Error);
}

BPFAB_TEST(contract_programs, a_frame_of_an_undefined_type_is_not_sent) {
  BPFAB_REQUIRE_RESULT(pair, connected_pair());
  const std::uint16_t undefined[] = {0u, 10u, 77u, 0xFFFFu};
  for (const std::uint16_t raw : undefined) {
    Frame frame;
    frame.type = static_cast<MessageType>(raw);
    BPFAB_CHECK(pair.near_end.send(frame).code() == ErrorCode::InvalidArgument);
  }
  Frame valid;
  valid.type = MessageType::Heartbeat;
  BPFAB_REQUIRE_OK(pair.near_end.send(valid));
  BPFAB_REQUIRE_RESULT(received, pair.far_end.receive());
  BPFAB_CHECK(received.type == MessageType::Heartbeat);
}

BPFAB_TEST(contract_programs, a_child_does_not_keep_the_port_of_a_closed_listener) {
  BPFAB_REQUIRE_RESULT(listener, Listener::bind_loopback(0));
  const std::uint16_t port = listener.port();
  RunningChild child;
  BPFAB_REQUIRE_OK(child.start());
  BPFAB_REQUIRE_OK(listener.close());
  BPFAB_REQUIRE_OK(Listener::bind_loopback(port));
}

BPFAB_TEST(contract_programs, a_child_does_not_keep_a_closed_connection_open) {
  BPFAB_REQUIRE_RESULT(pair, connected_pair());
  RunningChild child;
  BPFAB_REQUIRE_OK(child.start());
  BPFAB_REQUIRE_OK(pair.far_end.close());
  // Waits for ever while the child holds the other end.
  BPFAB_REQUIRE_CODE(pair.near_end.receive(), ErrorCode::TruncatedInput);
}

BPFAB_TEST(contract_programs, a_child_does_not_keep_the_state_directory_of_its_parent) {
  DurableConfig config;
  config.directory = bpfab_test::make_scratch_directory("child-store");
  RunningChild child;
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE_OK(store.establish_epoch(1));
    BPFAB_REQUIRE_OK(child.start());
  }
  BPFAB_REQUIRE_OK(DurableStore::open(config));
}

BPFAB_TEST(contract_programs, a_child_that_has_already_ended_can_be_terminated) {
  BPFAB_REQUIRE_RESULT(child, start_role("end"));
  for (;;) {
    BPFAB_REQUIRE_RESULT(running, process_running(child));
    if (!running) {
      break;
    }
    std::this_thread::yield();
  }
  const Status terminated = terminate_process(child);
  BPFAB_CHECK_MSG(terminated.ok(), bpfab_test::describe(terminated));
  BPFAB_CHECK(!child.valid());
  close_process(child);
}

BPFAB_TEST(contract_programs, an_argument_with_a_null_character_starts_nothing) {
  BPFAB_REQUIRE_RESULT(executable, current_executable_path());
  const std::string cut("--li\0st", 7);
  Result<ProcessHandle> child =
      spawn_process({executable, "--list", cut, "--filter=never-seen"}, SpawnOptions{});
  BPFAB_CHECK(child.status().code() == ErrorCode::InvalidArgument);
  if (child.ok()) {
    (void)wait_process(child.value());
  }
}

#if defined(BPFAB_TOOL_EXE)

namespace {

struct ToolRun {
  int exit_code = -1;
  std::string output{};
  std::string errors{};
};

ToolRun run_tool(const std::vector<std::string>& arguments) {
  ToolRun run;
  BPFAB_REQUIRE(bpfab_test::run_program(BPFAB_TOOL_EXE, arguments, run.exit_code, run.output,
                                        run.errors));
  return run;
}

std::vector<std::string> names_in(const std::string& directory) {
  std::vector<std::string> names;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
    names.push_back(entry.path().filename().string());
  }
  std::sort(names.begin(), names.end());
  return names;
}

bool contains(const std::string& text, const char* part) {
  return text.find(part) != std::string::npos;
}

/// Runs the tool with a standard output that accepts no byte.
bool run_without_output(const std::string& argument, int& exit_code) {
#if defined(_WIN32)
  SECURITY_ATTRIBUTES inherit{};
  inherit.nLength = sizeof(inherit);
  inherit.bInheritHandle = TRUE;
  HANDLE closed = ::CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                OPEN_EXISTING, 0, nullptr);
  std::string command_line =
      bpfab_test::quoted(BPFAB_TOOL_EXE) + " " + bpfab_test::quoted(argument);
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = closed;
  startup.hStdError = closed;
  PROCESS_INFORMATION info{};
  bool finished = false;
  if (::CreateProcessA(nullptr, command_line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &startup, &info) != FALSE) {
    (void)::WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = 0;
    finished = ::GetExitCodeProcess(info.hProcess, &code) != FALSE;
    exit_code = static_cast<int>(code);
    ::CloseHandle(info.hThread);
    ::CloseHandle(info.hProcess);
  }
  ::CloseHandle(closed);
  return finished;
#else
  std::string executable = BPFAB_TOOL_EXE;
  std::string word = argument;
  char* const argv[] = {executable.data(), word.data(), nullptr};
  const pid_t child = ::fork();
  if (child == 0) {
    const int closed = ::open("/dev/null", O_RDONLY);
    if (::dup2(closed, 1) < 0) ::_exit(126);
    ::execv(argv[0], argv);
    ::_exit(127);
  }
  int status = 0;
  if (child < 0 || ::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
    return false;
  }
  exit_code = WEXITSTATUS(status);
  return true;
#endif
}

}  // namespace

BPFAB_TEST(contract_programs, the_tool_refuses_command_lines_it_does_not_understand) {
  const std::string directory = bpfab_test::make_scratch_directory("usage");
  const std::vector<std::vector<std::string>> refused = {
      {"bench", "--cases=1x"},
      {"bench", "--cases=-1"},
      {"bench", "--cases="},
      {"bench", "--cases=0"},
      {"bench", "--cases=99999999999999999999999999"},
      {"bench", "--case=1"},
      {"bench", "--cases=1", "--cases=2"},
      {"bench", "--cases=1", "extra"},
      {"version", "extra"},
      {"selftest", "--quick"},
      {"explain", "extra"},
      {"store-inspect"},
      {"store-inspect", ""},
      {"store-inspect", directory, "extra"},
  };
  for (const std::vector<std::string>& arguments : refused) {
    const ToolRun run = run_tool(arguments);
    std::string line;
    for (const std::string& argument : arguments) {
      line += " [" + argument + "]";
    }
    BPFAB_CHECK_MSG(run.exit_code == 2 && !run.errors.empty(),
                    line + " exit code " + std::to_string(run.exit_code));
  }
  const ToolRun one = run_tool({"bench", "--cases=1"});
  BPFAB_CHECK(one.exit_code == 0);
  BPFAB_CHECK(contains(one.output, "size-small") && !contains(one.output, "size-large"));
}

BPFAB_TEST(contract_programs, store_inspect_creates_nothing_where_nothing_is) {
  const std::string empty = bpfab_test::make_scratch_directory("inspect-empty");
  const std::string missing = empty + "/not/there";
  const ToolRun absent = run_tool({"store-inspect", missing});
  BPFAB_CHECK(absent.exit_code == 1 && contains(absent.errors, "NotFound"));
  BPFAB_CHECK(!std::filesystem::exists(missing));
  const ToolRun bare = run_tool({"store-inspect", empty});
  BPFAB_CHECK(bare.exit_code == 1 && contains(bare.errors, "NotFound"));
  BPFAB_CHECK(names_in(empty).empty());
}

BPFAB_TEST(contract_programs, store_inspect_leaves_a_damaged_store_as_it_is) {
  DurableConfig config;
  config.directory = bpfab_test::make_scratch_directory("inspect-damaged");
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE_OK(store.establish_epoch(1));
    BPFAB_REQUIRE_OK(store.sync());
  }
  const std::string journal = config.directory + "/" + config.journal_name;
  const ToolRun intact = run_tool({"store-inspect", config.directory});
  BPFAB_CHECK(intact.exit_code == 0 && contains(intact.output, "damaged tail         : no"));
  {
    std::ofstream tail(journal, std::ios::binary | std::ios::app);
    tail << "a record that was torn";
    std::ofstream interrupted(journal + ".tmp", std::ios::binary);
    interrupted << "x";
  }
  const std::string before = bpfab_test::whole_file(journal);
  const std::vector<std::string> names = names_in(config.directory);

  const ToolRun damaged = run_tool({"store-inspect", config.directory});
  BPFAB_CHECK(damaged.exit_code == 0);
  BPFAB_CHECK(contains(damaged.output, "damaged tail         : yes"));
  BPFAB_CHECK(contains(damaged.output, "epoch in force       : 1\n"));
  BPFAB_CHECK(bpfab_test::whole_file(journal) == before);
  BPFAB_CHECK(names_in(config.directory) == names);
}

BPFAB_TEST(contract_programs, store_inspect_describes_a_store_whose_owner_is_running) {
  DurableConfig config;
  config.directory = bpfab_test::make_scratch_directory("inspect-live");
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
  BPFAB_REQUIRE_OK(store.establish_epoch(1));
  BPFAB_REQUIRE_OK(store.sync());
  const ToolRun run = run_tool({"store-inspect", config.directory});
  BPFAB_CHECK_MSG(run.exit_code == 0, run.errors);
  BPFAB_CHECK(contains(run.output, "epoch in force       : 1\n"));
  BPFAB_REQUIRE_OK(store.establish_epoch(2));
}

BPFAB_TEST(contract_programs, output_that_nobody_received_is_no_success) {
  const char* const commands[] = {"version", "help", "selftest", "explain"};
  for (const char* const command : commands) {
    int exit_code = -1;
    BPFAB_REQUIRE(run_without_output(command, exit_code));
    BPFAB_CHECK_MSG(exit_code == 1, std::string(command) + " exit code " +
                                        std::to_string(exit_code));
  }
}

#endif
