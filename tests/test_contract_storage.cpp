// Backpressure Fabric - durable store: one case for each documented promise
// that was once broken.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "backpressure/backpressure.hpp"
#include "framework.hpp"
#include "support.hpp"

using namespace backpressure;

namespace {

std::string journal_of(const std::string& directory) {
  return (std::filesystem::path(directory) / "fabric.bpfj").string();
}

std::string content_of(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

void write_content(const std::string& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << bytes;
}

DurableConfig config_for(const std::string& directory) {
  DurableConfig config;
  config.directory = directory;
  return config;
}

Fence fence_of(std::uint64_t id, Epoch epoch) {
  Fence fence;
  fence.id = FenceId(id);
  fence.resource = ResourceId(id);
  fence.kind = FenceKind::Barrier;
  fence.epoch = epoch;
  fence.durable = true;
  return fence;
}

// A store with an epoch and the given number of saved revalidation requests.
void fill(const DurableConfig& config, std::uint64_t requests) {
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
  BPFAB_REQUIRE_OK(store.establish_epoch(0));
  for (std::uint64_t i = 1; i <= requests; ++i) {
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(i), 0));
  }
}

}  // namespace

BPFAB_TEST(contract_storage, a_fence_refused_for_lack_of_room_is_not_saved) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("fence-room"));
  {
    // The table is filled through the journal, which spares four thousand
    // barriers to the disk.
    BPFAB_REQUIRE_RESULT(journal, Journal::open(journal_of(config.directory), config.journal_limits, true));
    ByteWriter epoch(8);
    BPFAB_REQUIRE_OK(epoch.u64(1));
    BPFAB_REQUIRE_OK(journal.append(RecordType::Epoch, 0, Epoch(1), epoch.take()));
    for (std::uint64_t id = 1; id <= FenceTable::kMaxFences; ++id) {
      std::vector<std::byte> payload;
      BPFAB_REQUIRE_OK(serialize_fence(fence_of(id, Epoch(1)), payload));
      BPFAB_REQUIRE_OK(journal.append(RecordType::FencePut, 0, Epoch(1), payload));
    }
    BPFAB_REQUIRE_OK(journal.sync());
  }
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE_CODE(store.put_fence(fence_of(FenceTable::kMaxFences + 1u, Epoch(1)), 0),
                       ErrorCode::LimitExceeded);
  }
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
  BPFAB_CHECK(store.fence_count() == FenceTable::kMaxFences);
}

BPFAB_TEST(contract_storage, a_refused_revalidation_request_is_not_saved) {
  DurableConfig config = config_for(bpfab_test::make_scratch_directory("revalidation-room"));
  config.max_footprint_entries = 2;
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE_OK(store.establish_epoch(0));
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(1), 0));
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(2), 0));
    BPFAB_REQUIRE_CODE(store.request_revalidation(ResourceId(3), 0), ErrorCode::LimitExceeded);
  }
  config.max_footprint_entries = 8;
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
  BPFAB_CHECK(store.state().revalidation_required.size() == 2u);
}

BPFAB_TEST(contract_storage, a_journal_above_the_record_limit_is_refused_and_kept) {
  DurableConfig config = config_for(bpfab_test::make_scratch_directory("record-limit"));
  fill(config, 9);
  const std::string before = content_of(journal_of(config.directory));
  config.journal_limits.max_records = 4;
  BPFAB_REQUIRE_CODE(DurableStore::open(config).status(), ErrorCode::LimitExceeded);
  BPFAB_CHECK(content_of(journal_of(config.directory)) == before);
}

BPFAB_TEST(contract_storage, an_intact_record_above_the_size_limit_is_refused_and_kept) {
  const std::string path = journal_of(bpfab_test::make_scratch_directory("record-size"));
  JournalLimits limits;
  {
    BPFAB_REQUIRE_RESULT(journal, Journal::open(path, limits, true));
    BPFAB_REQUIRE_OK(journal.append(RecordType::Lineage, 1, Epoch(1), std::vector<std::byte>(16)));
    BPFAB_REQUIRE_OK(journal.append(RecordType::Lineage, 2, Epoch(1), std::vector<std::byte>(200)));
    BPFAB_REQUIRE_OK(journal.sync());
  }
  const std::string before = content_of(path);
  limits.max_record_bytes = 64;
  BPFAB_REQUIRE_CODE(Journal::open(path, limits, false).status(), ErrorCode::LimitExceeded);
  BPFAB_CHECK(content_of(path) == before);
}

BPFAB_TEST(contract_storage, an_intact_record_of_a_later_build_is_refused_and_kept) {
  const std::string path = journal_of(bpfab_test::make_scratch_directory("later-record"));
  JournalLimits limits;
  {
    BPFAB_REQUIRE_RESULT(journal, Journal::open(path, limits, true));
    // A type behind the last one this build knows, written with a valid checksum.
    BPFAB_REQUIRE_OK(journal.append(static_cast<RecordType>(40), 1, Epoch(1), std::vector<std::byte>(16)));
    BPFAB_REQUIRE_OK(journal.sync());
  }
  const std::string before = content_of(path);
  BPFAB_REQUIRE_CODE(Journal::open(path, limits, false).status(), ErrorCode::VersionMismatch);
  BPFAB_CHECK(content_of(path) == before);
}

BPFAB_TEST(contract_storage, a_journal_whose_creation_was_interrupted_is_usable) {
  for (const std::size_t left : {std::size_t{0}, std::size_t{11}}) {
    const DurableConfig config = config_for(bpfab_test::make_scratch_directory("torn-header"));
    fill(config, 0);
    write_content(journal_of(config.directory), content_of(journal_of(config.directory)).substr(0, left));
    fill(config, 1);
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_CHECK(store.state().revalidation_required.size() == 1u);
  }
}

BPFAB_TEST(contract_storage, a_store_without_room_for_a_lineage_is_refused) {
  DurableConfig config = config_for(bpfab_test::make_scratch_directory("no-lineages"));
  config.max_lineages = 0;
  BPFAB_REQUIRE_CODE(DurableStore::open(config).status(), ErrorCode::InvalidArgument);
}

BPFAB_TEST(contract_storage, a_refused_second_owner_deletes_nothing) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("second-owner"));
  BPFAB_REQUIRE_RESULT(owner, DurableStore::open(config));
  // What the owner has on disk while it replaces its journal.
  const std::string temporary = journal_of(config.directory) + ".tmp";
  write_content(temporary, "next journal");
  BPFAB_REQUIRE_CODE(DurableStore::open(config).status(), ErrorCode::Conflict);
  BPFAB_CHECK(content_of(temporary) == "next journal");
  BPFAB_CHECK(owner.locked());
}

BPFAB_TEST(contract_storage, a_failed_compaction_leaves_the_store_usable) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("failed-compaction"));
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE_OK(store.establish_epoch(0));
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(1), 0));
    const std::filesystem::path blocker = journal_of(config.directory) + ".tmp";
    BPFAB_REQUIRE(std::filesystem::create_directory(blocker));
    BPFAB_CHECK(!store.compact().ok());
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(2), 0));
    BPFAB_REQUIRE(std::filesystem::remove(blocker));
    BPFAB_REQUIRE_OK(store.compact());
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(3), 0));
  }
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
  BPFAB_CHECK(store.state().epoch == Epoch(1));
  BPFAB_CHECK(store.state().revalidation_required.size() == 3u);
}

#if defined(_WIN32)

namespace {

// A second handle on a file, as a scanner or a backup program holds it.
class Holder {
 public:
  Holder(const std::string& path, DWORD access)
      : handle_(::CreateFileA(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {
    BPFAB_REQUIRE(handle_ != INVALID_HANDLE_VALUE);
  }
  ~Holder() { ::CloseHandle(handle_); }
  Holder(const Holder&) = delete;
  Holder& operator=(const Holder&) = delete;

  void lock(DWORD offset, DWORD bytes) const {
    BPFAB_REQUIRE(::LockFile(handle_, offset, 0, bytes, 0) != FALSE);
  }
  void unlock(DWORD offset, DWORD bytes) const {
    BPFAB_REQUIRE(::UnlockFile(handle_, offset, 0, bytes, 0) != FALSE);
  }
  void mark_for_deletion(bool deleted) const {
    FILE_DISPOSITION_INFO info{};
    info.DeleteFile = deleted ? TRUE : FALSE;
    BPFAB_REQUIRE(::SetFileInformationByHandle(handle_, FileDispositionInfo, &info, sizeof(info)) != FALSE);
  }

 private:
  HANDLE handle_;
};

}  // namespace

BPFAB_TEST(contract_storage, a_refused_record_hides_no_later_one) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("refused-record"));
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE_OK(store.establish_epoch(0));
    {
      const Holder holder(journal_of(config.directory), GENERIC_READ | GENERIC_WRITE);
      const auto end = static_cast<DWORD>(std::filesystem::file_size(journal_of(config.directory)));
      holder.lock(end + 8u, 4096);
      BPFAB_CHECK(!store.request_revalidation(ResourceId(1), 0).ok());
      holder.unlock(end + 8u, 4096);
    }
    BPFAB_CHECK(store.state().revalidation_required.empty());
    BPFAB_REQUIRE_OK(store.request_revalidation(ResourceId(2), 0));
  }
  BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
  BPFAB_REQUIRE(store.state().revalidation_required.size() == 1u);
  BPFAB_CHECK(store.state().revalidation_required[0] == ResourceId(2));
}

BPFAB_TEST(contract_storage, a_failed_read_is_not_repaired_as_a_torn_tail) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("failed-read"));
  fill(config, 300);
  const std::string before = content_of(journal_of(config.directory));
  {
    const Holder holder(journal_of(config.directory), GENERIC_READ | GENERIC_WRITE);
    holder.lock(9000, 100);
    const Status opened = DurableStore::open(config).status();
    holder.unlock(9000, 100);
    BPFAB_CHECK(opened.code() == ErrorCode::IoError);
  }
  BPFAB_CHECK(content_of(journal_of(config.directory)) == before);
}

BPFAB_TEST(contract_storage, a_journal_that_cannot_be_examined_is_not_replaced) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("unreadable-journal"));
  fill(config, 2);
  Status opened = Status::success();
  {
    // While it is marked for deletion the file can be neither opened nor examined.
    const Holder holder(journal_of(config.directory), GENERIC_READ | DELETE);
    holder.mark_for_deletion(true);
    opened = Journal::open(journal_of(config.directory), config.journal_limits, false).status();
    holder.mark_for_deletion(false);
  }
  BPFAB_CHECK(opened.code() == ErrorCode::IoError);
}

BPFAB_TEST(contract_storage, a_child_process_does_not_keep_the_store_locked) {
  const DurableConfig config = config_for(bpfab_test::make_scratch_directory("inherited-lock"));
  PROCESS_INFORMATION child{};
  {
    BPFAB_REQUIRE_RESULT(store, DurableStore::open(config));
    BPFAB_REQUIRE(store.locked());
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    std::string command = "cmd.exe /c exit";
    // Suspended, so that it holds what it inherited until it is ended below.
    BPFAB_REQUIRE(::CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE,
                                   CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                                   &child) != FALSE);
  }
  const Status reopened = DurableStore::open(config).status();
  ::TerminateProcess(child.hProcess, 0);
  ::WaitForSingleObject(child.hProcess, INFINITE);
  ::CloseHandle(child.hThread);
  ::CloseHandle(child.hProcess);
  BPFAB_CHECK(reopened.ok());
}

#endif
