// Bounded asynchronous file writers for the engine's durable run artifacts.
//
// Purpose and responsibilities
//   * BoundedFileWriter owns one output file and one writer thread. The core thread
//     enqueues complete byte records with a nonblocking call; the writer thread appends
//     them in enqueue order and flushes. The queue is bounded in bytes: a record that does
//     not fit, or any write after an I/O failure, is refused and latches `failed()`; the
//     caller treats that as material evidence loss (never a silent drop).
//   * FileCoreJournal implements the core's `JournalSink` over a BoundedFileWriter. Each
//     record is framed by the core's own `MemoryJournal` codec (proposed atlas-core-journal/1,
//     ATJR v5 kind 4): a fresh MemoryJournal per record yields the 92-byte file header plus
//     exactly that record, so the file is byte-identical to what one MemoryJournal would
//     have produced, while memory stays bounded. The header is written once.
//
// Ownership and threads
//   `write`/`input`/`decision` run on the core thread only; the writer thread only touches
//   the file. `close` (supervisor/core thread) drains the queue, flushes, closes and joins.
#pragma once
#include <atlas/execution/core_journal.hpp>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace atlas::engine {

class BoundedFileWriter {
public:
  // Open (truncate) `path` and start the writer thread; `capacity` bounds queued bytes.
  BoundedFileWriter(const std::filesystem::path &path, std::size_t capacity);
  ~BoundedFileWriter();
  BoundedFileWriter(const BoundedFileWriter &) = delete;
  BoundedFileWriter &operator=(const BoundedFileWriter &) = delete;

  // Enqueue one record; false (and failed() latched) if it does not fit or I/O failed.
  bool write(std::string bytes);
  // Drain, flush, close and join; returns true only if every record reached the file.
  bool close();
  bool failed() const;
  bool open() const noexcept { return file_ != nullptr; }
  std::uint64_t records() const noexcept { return records_; }
  std::uint64_t bytes() const noexcept { return written_bytes_; }

private:
  // Writer thread body.
  void run();
  std::FILE *file_ = nullptr;
  std::size_t capacity_ = 0, queued_bytes_ = 0;
  std::deque<std::string> queue_;
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::thread thread_;
  bool closing_ = false, failed_ = false, closed_ = false;
  std::uint64_t records_ = 0, written_bytes_ = 0;
};

class FileCoreJournal final : public execution::JournalSink {
public:
  // Bind run/host/boot/config identity (file header) and the destination file.
  FileCoreJournal(const std::filesystem::path &path, const RunId &run, const HostId &host,
                  const BootId &boot, ContentHash config, std::size_t capacity);
  // Record one admitted input at its admission CoreSeq; false means material loss.
  bool input(std::uint64_t admission, const execution::CoreInput &input) override;
  // Record the decision of that input; false means material loss.
  bool decision(const execution::CoreDecision &decision) override;
  // Drain and close the file.
  bool close() { return writer_.close(); }
  bool failed() const { return writer_.failed(); }
  std::uint64_t records() const noexcept { return records_; }

private:
  // Frame one record with a fresh MemoryJournal and enqueue its bytes after the header.
  bool emit(execution::MemoryJournal &frame);
  RunId run_;
  HostId host_;
  BootId boot_;
  ContentHash config_;
  BoundedFileWriter writer_;
  bool header_written_ = false;
  std::uint64_t records_ = 0;
};

} // namespace atlas::engine
