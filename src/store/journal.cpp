// Backpressure Fabric - crash-safe journal implementation.
//
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include "backpressure/store/journal.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace backpressure {
namespace {

constexpr std::uint16_t kFormatVersion = 1;
constexpr std::uint32_t kHeaderMagicCrcSeed = 0x42414650u;

void put_u16(std::byte* p, std::uint16_t v) noexcept {
  p[0] = std::byte{static_cast<unsigned char>(v & 0xFFu)};
  p[1] = std::byte{static_cast<unsigned char>((v >> 8u) & 0xFFu)};
}

void put_u32(std::byte* p, std::uint32_t v) noexcept {
  for (unsigned i = 0; i < 4u; ++i) {
    p[i] = std::byte{static_cast<unsigned char>((v >> (8u * i)) & 0xFFu)};
  }
}

void put_u64(std::byte* p, std::uint64_t v) noexcept {
  for (unsigned i = 0; i < 8u; ++i) {
    p[i] = std::byte{static_cast<unsigned char>((v >> (8u * i)) & 0xFFu)};
  }
}

[[nodiscard]] std::uint16_t get_u16(const std::byte* p) noexcept {
  return static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(p[0])) |
         static_cast<std::uint16_t>(static_cast<std::uint16_t>(
             std::to_integer<std::uint8_t>(p[1]))
                                    << 8u);
}

[[nodiscard]] std::uint32_t get_u32(const std::byte* p) noexcept {
  std::uint32_t v = 0;
  for (unsigned i = 0; i < 4u; ++i) {
    v |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[i])) << (8u * i);
  }
  return v;
}

[[nodiscard]] std::uint64_t get_u64(const std::byte* p) noexcept {
  std::uint64_t v = 0;
  for (unsigned i = 0; i < 8u; ++i) {
    v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[i])) << (8u * i);
  }
  return v;
}

[[nodiscard]] Status truncate_handle(std::FILE* f, std::uint64_t size) {
#if defined(_WIN32)
  if (::_chsize_s(::_fileno(f), static_cast<__int64>(size)) != 0) {
    return Status::error(ErrorCode::IoError, "truncate");
  }
#else
  if (::ftruncate(::fileno(f), static_cast<off_t>(size)) != 0) {
    return Status::error(ErrorCode::IoError, "truncate");
  }
#endif
  return Status::success();
}

[[nodiscard]] Status seek_end(std::FILE* f) {
  if (std::fseek(f, 0, SEEK_END) != 0) {
    return Status::error(ErrorCode::IoError, "seek end");
  }
  return Status::success();
}

[[nodiscard]] Digest128 chain_of(Digest128 previous, std::uint64_t sequence, RecordType type,
                                 Tick tick, Epoch epoch,
                                 std::span<const std::byte> payload) noexcept {
  DigestBuilder b;
  b.domain(0x90u);
  b.update_digest(previous);
  b.update_u64(sequence);
  b.update_u16(static_cast<std::uint16_t>(type));
  b.update_u64(tick);
  digest_epoch(b, epoch);
  b.update(payload);
  return b.finish();
}

[[nodiscard]] std::vector<std::byte> encoded_header() {
  std::vector<std::byte> header(Journal::kHeaderBytes);
  std::memcpy(header.data(), Journal::kMagic, 8);
  put_u16(header.data() + 8, kFormatVersion);
  put_u16(header.data() + 10, 0);
  put_u32(header.data() + 12, static_cast<std::uint32_t>(Journal::kHeaderBytes));
  put_u64(header.data() + 16, 0);
  put_u32(header.data() + 24, 0);
  put_u32(header.data() + 28,
          crc32_update(kHeaderMagicCrcSeed, std::span<const std::byte>(header.data(), 28)));
  return header;
}

[[nodiscard]] bool limits_are_usable(const JournalLimits& limits) noexcept {
  return limits.max_record_bytes >= 16 && limits.max_records != 0 &&
         limits.max_file_bytes >= Journal::kHeaderBytes;
}

}  // namespace

Journal::Journal(Journal&& other) noexcept
    : path_(std::move(other.path_)),
      limits_(other.limits_),
      handle_(other.handle_),
      records_(std::move(other.records_)),
      stats_(other.stats_),
      file_bytes_(other.file_bytes_),
      retained_bytes_(other.retained_bytes_),
      reopen_needed_(other.reopen_needed_) {
  other.handle_ = nullptr;
  other.reopen_needed_ = false;
}

Journal& Journal::operator=(Journal&& other) noexcept {
  if (this != &other) {
    close();
    path_ = std::move(other.path_);
    limits_ = other.limits_;
    handle_ = other.handle_;
    records_ = std::move(other.records_);
    stats_ = other.stats_;
    file_bytes_ = other.file_bytes_;
    retained_bytes_ = other.retained_bytes_;
    reopen_needed_ = other.reopen_needed_;
    other.handle_ = nullptr;
    other.reopen_needed_ = false;
  }
  return *this;
}

Journal::~Journal() { close(); }

void Journal::close() noexcept {
  reopen_needed_ = false;
  if (handle_ != nullptr) {
    std::fclose(handle_);
    handle_ = nullptr;
  }
}

Status Journal::open_handle(bool for_append) {
  if (handle_ != nullptr) {
    std::fclose(handle_);
    handle_ = nullptr;
  }
  handle_ = std::fopen(path_.c_str(), for_append ? fsutil::kOpenUpdate : fsutil::kOpenRead);
  if (handle_ == nullptr) {
    return Status::error(ErrorCode::IoError, "open journal");
  }
  return Status::success();
}

Status Journal::reopen_at_end() {
  reopen_needed_ = true;
  BPFAB_TRY(open_handle(true));
  Status ready = truncate_handle(handle_, file_bytes_);
  if (ready.ok()) {
    ready = seek_end(handle_);
  }
  if (!ready.ok()) {
    std::fclose(handle_);
    handle_ = nullptr;
    return ready;
  }
  reopen_needed_ = false;
  return Status::success();
}

Status Journal::require_handle() {
  if (handle_ == nullptr && reopen_needed_) {
    return reopen_at_end();
  }
  if (handle_ == nullptr) {
    return Status::error(ErrorCode::NotReady, "journal closed");
  }
  return Status::success();
}

Result<std::size_t> Journal::replay_file(bool repair) {
  // A read that fails is not the end of the file: a repair based on it would cut
  // intact records off.
  const auto read_failed = [this] { return std::ferror(handle_) != 0; };
  if (std::fseek(handle_, 0, SEEK_SET) != 0) {
    return fail<std::size_t>(ErrorCode::IoError, "seek start");
  }
  std::error_code size_error;
  const std::uint64_t file_size =
      std::filesystem::file_size(std::filesystem::path(path_), size_error);
  if (size_error) {
    return fail<std::size_t>(ErrorCode::IoError, "journal size");
  }
  std::byte header[kHeaderBytes] = {};
  const std::size_t header_bytes = std::fread(header, 1, kHeaderBytes, handle_);
  if (read_failed()) {
    return fail<std::size_t>(ErrorCode::IoError, "read journal header");
  }
  if (header_bytes != kHeaderBytes) {
    const std::vector<std::byte> complete = encoded_header();
    if (!repair || std::memcmp(header, complete.data(), header_bytes) != 0) {
      return fail<std::size_t>(ErrorCode::TruncatedInput, "journal header");
    }
    // The creation of the journal was interrupted. Records follow a complete
    // header only, so none was ever accepted.
    if (std::fseek(handle_, 0, SEEK_SET) != 0 ||
        std::fwrite(complete.data(), 1, complete.size(), handle_) != complete.size()) {
      return fail<std::size_t>(ErrorCode::IoError, "write journal header");
    }
    BPFAB_TRY(fsutil::sync_handle(handle_));
    stats_.repaired = true;
    stats_.bytes = kHeaderBytes;
    file_bytes_ = kHeaderBytes;
    return Result<std::size_t>(kHeaderBytes);
  }
  if (std::memcmp(header, kMagic, 8) != 0) {
    return fail<std::size_t>(ErrorCode::MalformedInput, "journal magic");
  }
  if (get_u16(header + 8) != kFormatVersion) {
    return fail<std::size_t>(ErrorCode::VersionMismatch, "journal version", get_u16(header + 8));
  }
  const std::uint32_t crc =
      crc32_update(kHeaderMagicCrcSeed, std::span<const std::byte>(header, 28));
  if (crc != get_u32(header + 28)) {
    return fail<std::size_t>(ErrorCode::IntegrityMismatch, "journal header crc");
  }

  std::uint64_t offset = kHeaderBytes;
  Digest128 previous{};
  std::vector<std::byte> record_header(kRecordHeaderBytes);
  for (;;) {
    const std::size_t got = std::fread(record_header.data(), 1, kRecordHeaderBytes, handle_);
    if (read_failed()) {
      return fail<std::size_t>(ErrorCode::IoError, "read journal record");
    }
    if (got == 0) {
      break;
    }
    if (got != kRecordHeaderBytes) {
      ++stats_.truncated_tail_records;
      break;
    }
    const std::uint32_t length = get_u32(record_header.data());
    const std::uint32_t stored_crc = get_u32(record_header.data() + 4);
    if (length > file_size - offset) {
      ++stats_.truncated_tail_records;
      break;
    }
    std::vector<std::byte> payload(length);
    const std::size_t payload_bytes =
        length > 0 ? std::fread(payload.data(), 1, length, handle_) : 0u;
    if (read_failed()) {
      return fail<std::size_t>(ErrorCode::IoError, "read journal record");
    }
    if (payload_bytes != length) {
      ++stats_.truncated_tail_records;
      break;
    }
    const std::uint32_t crc_value =
        crc32_update(crc32(std::span<const std::byte>(record_header.data() + 8, kRecordHeaderBytes - 8u)),
                     payload);
    if (crc_value != stored_crc) {
      ++stats_.truncated_tail_records;
      break;
    }
    JournalRecord record;
    record.sequence = get_u64(record_header.data() + 8);
    const std::uint16_t raw_type = get_u16(record_header.data() + 16);
    record.type = static_cast<RecordType>(raw_type);
    record.tick = get_u64(record_header.data() + 20);
    record.epoch = Epoch::from_raw(get_u64(record_header.data() + 28));
    record.chain = Digest128{get_u64(record_header.data() + 36), get_u64(record_header.data() + 44)};
    const Digest128 expected =
        chain_of(previous, record.sequence, record.type, record.tick, record.epoch, payload);
    if (expected != record.chain) {
      ++stats_.truncated_tail_records;
      break;
    }
    if (!records_.empty() && record.sequence != records_.back().sequence + 1u) {
      ++stats_.truncated_tail_records;
      break;
    }
    if (records_.empty() && record.sequence != 1u) {
      ++stats_.truncated_tail_records;
      break;
    }
    // From here on the record is intact. One that this configuration or this
    // build cannot hold is no damage: it is refused and never cut off.
    if (raw_type == 0 || raw_type >= static_cast<std::uint16_t>(RecordType::Count)) {
      return fail<std::size_t>(ErrorCode::VersionMismatch, "journal record type", raw_type);
    }
    if (length > limits_.max_record_bytes) {
      return fail<std::size_t>(ErrorCode::LimitExceeded, "journal record bytes", length);
    }
    if (records_.size() >= limits_.max_records) {
      return fail<std::size_t>(ErrorCode::LimitExceeded, "journal records", records_.size());
    }
    previous = record.chain;
    stats_.sequence = record.sequence;
    record.payload = std::move(payload);
    retained_bytes_ += record.payload.size();
    if (retained_bytes_ > limits_.max_retained_bytes) {
      return fail<std::size_t>(ErrorCode::LimitExceeded, "journal retained bytes",
                               retained_bytes_);
    }
    records_.push_back(std::move(record));
    offset += kRecordHeaderBytes + length;
  }

  stats_.records = records_.size();
  stats_.chain = previous;
  stats_.bytes = offset;

  if (repair) {
    if (file_size > offset) {
      BPFAB_TRY(truncate_handle(handle_, offset));
      BPFAB_TRY(fsutil::sync_handle(handle_));
      stats_.repaired = true;
    }
    BPFAB_TRY(seek_end(handle_));
  }
  file_bytes_ = offset;
  return Result<std::size_t>(static_cast<std::size_t>(offset));
}

Result<Journal> Journal::open(const std::string& path, const JournalLimits& limits,
                              bool create_if_missing) {
  if (!limits_are_usable(limits)) {
    return fail<Journal>(ErrorCode::InvalidArgument, "journal limits");
  }
  Journal journal;
  journal.path_ = path;
  journal.limits_ = limits;
  errno = 0;
  Status opened = journal.open_handle(true);
  if (!opened.ok()) {
    // Only a file that does not exist is missing. One that cannot be opened at
    // the moment must not be replaced by an empty journal.
    if (errno != ENOENT) {
      return fail<Journal>(opened.code(), opened.context());
    }
    if (!create_if_missing) {
      return fail<Journal>(ErrorCode::NotFound, "journal missing");
    }
    BPFAB_TRY(fsutil::write_file_atomic(path, encoded_header()));
    BPFAB_TRY(journal.open_handle(true));
  }
  const Result<std::size_t> replayed = journal.replay_file(true);
  if (!replayed.ok()) {
    return fail<Journal>(replayed.status().code(), replayed.status().context());
  }
  return Result<Journal>(std::move(journal));
}

Result<Journal> Journal::inspect(const std::string& path, const JournalLimits& limits) {
  if (!limits_are_usable(limits)) {
    return fail<Journal>(ErrorCode::InvalidArgument, "journal limits");
  }
  Journal journal;
  journal.path_ = path;
  journal.limits_ = limits;
  errno = 0;
  const Status opened = journal.open_handle(false);
  if (!opened.ok()) {
    return errno == ENOENT ? fail<Journal>(ErrorCode::NotFound, "journal missing")
                           : fail<Journal>(opened.code(), opened.context());
  }
  const Result<std::size_t> replayed = journal.replay_file(false);
  if (!replayed.ok()) {
    return fail<Journal>(replayed.status().code(), replayed.status().context());
  }
  journal.close();
  return Result<Journal>(std::move(journal));
}

Status Journal::append(RecordType type, Tick tick, Epoch epoch,
                       std::span<const std::byte> payload) {
  BPFAB_TRY(require_handle());
  if (type == RecordType::Count) {
    return Status::error(ErrorCode::InvalidArgument, "record type");
  }
  if (payload.size() > limits_.max_record_bytes) {
    return Status::error(ErrorCode::OversizedInput, "record payload", payload.size());
  }
  if (records_.size() >= limits_.max_records) {
    return Status::error(ErrorCode::LimitExceeded, "journal records", records_.size());
  }
  const std::size_t record_bytes = kRecordHeaderBytes + payload.size();
  if (file_bytes_ + record_bytes > limits_.max_file_bytes) {
    return Status::error(ErrorCode::LimitExceeded, "journal file bytes", file_bytes_);
  }
  if (retained_bytes_ + payload.size() > limits_.max_retained_bytes) {
    return Status::error(ErrorCode::LimitExceeded, "journal retained bytes", retained_bytes_);
  }

  const std::uint64_t sequence = stats_.sequence + 1u;
  const Digest128 chain = chain_of(stats_.chain, sequence, type, tick, epoch, payload);

  std::vector<std::byte> buffer(record_bytes);
  put_u32(buffer.data(), static_cast<std::uint32_t>(payload.size()));
  put_u64(buffer.data() + 8, sequence);
  put_u16(buffer.data() + 16, static_cast<std::uint16_t>(type));
  put_u16(buffer.data() + 18, 0);
  put_u64(buffer.data() + 20, tick);
  put_u64(buffer.data() + 28, epoch.value());
  put_u64(buffer.data() + 36, chain.hi);
  put_u64(buffer.data() + 44, chain.lo);
  if (!payload.empty()) {
    std::memcpy(buffer.data() + kRecordHeaderBytes, payload.data(), payload.size());
  }
  const std::uint32_t crc_value = crc32_update(
      crc32(std::span<const std::byte>(buffer.data() + 8, kRecordHeaderBytes - 8u)), payload);
  put_u32(buffer.data() + 4, crc_value);

  // The record leaves the buffer of the C library at once, so that a failure is
  // seen here and not by a later record.
  if (std::fwrite(buffer.data(), 1, buffer.size(), handle_) != buffer.size() ||
      std::fflush(handle_) != 0) {
    (void)reopen_at_end();
    return Status::error(ErrorCode::IoError, "journal append");
  }

  JournalRecord record;
  record.sequence = sequence;
  record.type = type;
  record.tick = tick;
  record.epoch = epoch;
  record.chain = chain;
  record.payload.assign(payload.begin(), payload.end());

  stats_.sequence = sequence;
  stats_.chain = chain;
  stats_.records = records_.size() + 1u;
  file_bytes_ += record_bytes;
  stats_.bytes = file_bytes_;
  retained_bytes_ += record.payload.size();
  records_.push_back(std::move(record));
  return Status::success();
}

Status Journal::append_durable(RecordType type, Tick tick, Epoch epoch,
                               std::span<const std::byte> payload) {
  const JournalStats stats = stats_;
  const std::uint64_t file_bytes = file_bytes_;
  BPFAB_TRY(append(type, tick, epoch, payload));
  const Status synced = sync();
  if (!synced.ok()) {
    records_.pop_back();
    retained_bytes_ -= payload.size();
    stats_ = stats;
    file_bytes_ = file_bytes;
    (void)reopen_at_end();
  }
  return synced;
}

Status Journal::flush() {
  BPFAB_TRY(require_handle());
  if (std::fflush(handle_) != 0) {
    return Status::error(ErrorCode::IoError, "journal flush");
  }
  return Status::success();
}

Status Journal::sync() {
  BPFAB_TRY(require_handle());
  return fsutil::sync_handle(handle_);
}

Status Journal::rewrite(const std::vector<JournalRecord>& records) {
  BPFAB_TRY(require_handle());
  if (records.size() > limits_.max_records) {
    return Status::error(ErrorCode::LimitExceeded, "rewrite records", records.size());
  }
  std::vector<std::byte> buffer = encoded_header();
  std::vector<JournalRecord> rewritten;
  rewritten.reserve(records.size());
  std::size_t retained = 0;
  Digest128 previous{};
  std::uint64_t sequence = 0;
  for (const JournalRecord& record : records) {
    if (record.payload.size() > limits_.max_record_bytes) {
      return Status::error(ErrorCode::OversizedInput, "rewrite payload", record.payload.size());
    }
    ++sequence;
    const Digest128 chain =
        chain_of(previous, sequence, record.type, record.tick, record.epoch, record.payload);
    const std::size_t base = buffer.size();
    buffer.resize(base + kRecordHeaderBytes + record.payload.size());
    std::byte* p = buffer.data() + base;
    put_u32(p, static_cast<std::uint32_t>(record.payload.size()));
    put_u64(p + 8, sequence);
    put_u16(p + 16, static_cast<std::uint16_t>(record.type));
    put_u16(p + 18, 0);
    put_u64(p + 20, record.tick);
    put_u64(p + 28, record.epoch.value());
    put_u64(p + 36, chain.hi);
    put_u64(p + 44, chain.lo);
    if (!record.payload.empty()) {
      std::memcpy(p + kRecordHeaderBytes, record.payload.data(), record.payload.size());
    }
    put_u32(p + 4, crc32_update(crc32(std::span<const std::byte>(p + 8, kRecordHeaderBytes - 8u)),
                                record.payload));
    previous = chain;
    retained += record.payload.size();
    rewritten.push_back(record);
    rewritten.back().sequence = sequence;
    rewritten.back().chain = chain;
    if (buffer.size() > limits_.max_file_bytes) {
      return Status::error(ErrorCode::LimitExceeded, "rewrite file bytes", buffer.size());
    }
    if (retained > limits_.max_retained_bytes) {
      return Status::error(ErrorCode::LimitExceeded, "rewrite retained bytes", retained);
    }
  }

  close();
  const Status written =
      fsutil::write_file_atomic(path_, std::span<const std::byte>(buffer.data(), buffer.size()));
  if (!written.ok()) {
    // The previous journal is still in place and stays in use.
    (void)reopen_at_end();
    return written;
  }
  records_ = std::move(rewritten);
  stats_ = JournalStats{};
  stats_.records = records_.size();
  stats_.bytes = buffer.size();
  stats_.sequence = sequence;
  stats_.chain = previous;
  retained_bytes_ = retained;
  file_bytes_ = buffer.size();
  return reopen_at_end();
}

}  // namespace backpressure