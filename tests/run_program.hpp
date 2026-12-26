#pragma once

// Backpressure Fabric - runs a one-shot program of this repository and collects
// what it wrote. The program runs to its own end; no wait is bounded.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace bpfab_test {

#if defined(_WIN32)
// Quotes one argument the way the C runtime of the child takes it apart again.
inline std::string quoted(const std::string& argument) {
  std::string out = "\"";
  std::size_t backslashes = 0;
  for (const char c : argument) {
    if (c == '\\') {
      ++backslashes;
      continue;
    }
    out.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
    backslashes = 0;
    out.push_back(c);
  }
  out.append(backslashes * 2, '\\');
  out.push_back('"');
  return out;
}

inline unsigned long own_pid() { return ::GetCurrentProcessId(); }
#else
inline unsigned long own_pid() { return static_cast<unsigned long>(::getpid()); }
#endif

inline std::string whole_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string text = buffer.str();
  std::string out;
  for (const char c : text) {
    if (c != '\r') out.push_back(c);
  }
  return out;
}

/// Returns false when the program could not be started.
inline bool run_program(const std::string& executable, const std::vector<std::string>& arguments, int& exit_code,
         std::string& output, std::string& errors) {
  static std::atomic<unsigned> sequence{0};
  const std::string stem = (std::filesystem::temp_directory_path() /
                            ("bpfab_run_" + std::to_string(own_pid()) + "_" +
                             std::to_string(sequence.fetch_add(1))))
                               .string();
  const std::string out_path = stem + ".out";
  const std::string err_path = stem + ".err";
  bool finished = false;
#if defined(_WIN32)
  SECURITY_ATTRIBUTES inherit{};
  inherit.nLength = sizeof(inherit);
  inherit.bInheritHandle = TRUE;
  HANDLE out_file = ::CreateFileA(out_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  HANDLE err_file = ::CreateFileA(err_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  std::string command_line = quoted(executable);
  for (const auto& argument : arguments) command_line += " " + quoted(argument);
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = out_file;
  startup.hStdError = err_file;
  PROCESS_INFORMATION info{};
  if (::CreateProcessA(nullptr, command_line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &startup, &info) != FALSE) {
    (void)::WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = 0;
    finished = ::GetExitCodeProcess(info.hProcess, &code) != FALSE;
    exit_code = static_cast<int>(code);
    ::CloseHandle(info.hThread);
    ::CloseHandle(info.hProcess);
  }
  ::CloseHandle(out_file);
  ::CloseHandle(err_file);
#else
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(executable.c_str()));
  for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
  argv.push_back(nullptr);
  const pid_t child = ::fork();
  if (child == 0) {
    const int out_file = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    const int err_file = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (::dup2(out_file, 1) < 0 || ::dup2(err_file, 2) < 0) ::_exit(126);
    ::execv(executable.c_str(), argv.data());
    ::_exit(127);
  }
  int status = 0;
  if (child > 0 && ::waitpid(child, &status, 0) == child) {
    finished = true;
    exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  }
#endif
  output = whole_file(out_path);
  errors = whole_file(err_path);
  std::error_code ec;
  std::filesystem::remove(out_path, ec);
  std::filesystem::remove(err_path, ec);
  return finished;
}

}  // namespace bpfab_test
