// Bounded asynchronous file writers. See writer.hpp.
// Ownership: engine host workstream. Core thread enqueues; the writer thread writes.
#include <atlas/engine/writer.hpp>

namespace atlas::engine {

BoundedFileWriter::BoundedFileWriter(const std::filesystem::path &path, std::size_t capacity)
    : capacity_(capacity) {
  file_ = std::fopen(path.string().c_str(), "wb");
  if (!file_) {
    failed_ = true;
    return;
  }
  thread_ = std::thread([this] { run(); });
}

BoundedFileWriter::~BoundedFileWriter() { close(); }

// Enqueue without blocking; a record beyond the byte bound latches failure.
bool BoundedFileWriter::write(std::string bytes) {
  std::lock_guard lock(mutex_);
  if (failed_ || closing_ || !file_)
    return false;
  if (queued_bytes_ + bytes.size() > capacity_) {
    failed_ = true;
    return false;
  }
  queued_bytes_ += bytes.size();
  queue_.push_back(std::move(bytes));
  wake_.notify_one();
  return true;
}

bool BoundedFileWriter::failed() const {
  std::lock_guard lock(mutex_);
  return failed_;
}

// Drain every queued record, then flush and close the file exactly once.
bool BoundedFileWriter::close() {
  {
    std::lock_guard lock(mutex_);
    if (closed_)
      return !failed_;
    closing_ = true;
    wake_.notify_one();
  }
  if (thread_.joinable())
    thread_.join();
  std::lock_guard lock(mutex_);
  closed_ = true;
  if (file_) {
    if (std::fflush(file_) != 0)
      failed_ = true;
    if (std::fclose(file_) != 0)
      failed_ = true;
    file_ = nullptr;
  }
  return !failed_;
}

// Writer thread: pop in order, write outside the lock, flush after each batch.
void BoundedFileWriter::run() {
  std::unique_lock lock(mutex_);
  while (true) {
    wake_.wait(lock, [&] { return closing_ || !queue_.empty(); });
    if (queue_.empty() && closing_)
      return;
    auto record = std::move(queue_.front());
    queue_.pop_front();
    lock.unlock();
    const bool ok = std::fwrite(record.data(), 1, record.size(), file_) == record.size();
    lock.lock();
    queued_bytes_ -= record.size();
    if (!ok)
      failed_ = true;
    else {
      ++records_;
      written_bytes_ += record.size();
    }
    if (queue_.empty() && !failed_) {
      lock.unlock();
      const bool flushed = std::fflush(file_) == 0;
      lock.lock();
      if (!flushed)
        failed_ = true;
    }
  }
}

FileCoreJournal::FileCoreJournal(const std::filesystem::path &path, const RunId &run,
                                 const HostId &host, const BootId &boot, ContentHash config,
                                 std::size_t capacity)
    : run_(run), host_(host), boot_(boot), config_(config), writer_(path, capacity) {}

// Enqueue the header once, then the record bytes that follow it.
bool FileCoreJournal::emit(execution::MemoryJournal &frame) {
  const auto &bytes = frame.bytes();
  if (bytes.size() < execution::kCoreJournalHeaderBytes)
    return false;
  if (!header_written_) {
    if (!writer_.write(std::string(
            bytes.begin(),
            bytes.begin() + static_cast<std::ptrdiff_t>(execution::kCoreJournalHeaderBytes))))
      return false;
    header_written_ = true;
  }
  ++records_;
  return writer_.write(
      std::string(bytes.begin() + static_cast<std::ptrdiff_t>(execution::kCoreJournalHeaderBytes),
                  bytes.end()));
}

bool FileCoreJournal::input(std::uint64_t admission, const execution::CoreInput &input) {
  execution::MemoryJournal frame(run_, host_, boot_, config_);
  return frame.input(admission, input) && emit(frame);
}

bool FileCoreJournal::decision(const execution::CoreDecision &decision) {
  execution::MemoryJournal frame(run_, host_, boot_, config_);
  return frame.decision(decision) && emit(frame);
}

} // namespace atlas::engine
