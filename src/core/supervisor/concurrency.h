#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace kantoku::supervisor {

// Deterministic FIFO ticket limiter.  A ticket is either admitted immediately
// or queued; releasing an admitted ticket admits the oldest waiting ticket.
class TicketLimiter {
 public:
  explicit TicketLimiter(int limit = 1);

  std::uint64_t acquire(const std::string& key = {});
  // Returns the tickets that became admitted because of this release.
  std::vector<std::uint64_t> release(std::uint64_t ticket);

  bool admitted(std::uint64_t ticket) const;
  bool waiting(std::uint64_t ticket) const;

  int active(const std::string& key = {}) const;
  std::size_t queued(const std::string& key = {}) const;
  std::size_t total_waiting() const;

  void set_limit(int limit);
  int limit() const { return limit_; }

 private:
  struct Entry {
    std::string key;
    bool admitted = false;
  };

  int limit_ = 1;
  std::uint64_t next_ticket_ = 1;
  std::map<std::uint64_t, Entry> entries_;
  std::map<std::string, std::deque<std::uint64_t>> queues_;
  std::map<std::string, int> active_;
  mutable std::mutex mutex_;
};

struct ConcurrencyLimits {
  int llm_requests_per_provider = 2;
  int worker_jobs = 4;
};

// Bundles the two resource limits from design §5.4.
class SupervisorConcurrency {
 public:
  explicit SupervisorConcurrency(ConcurrencyLimits limits = {});

  std::uint64_t acquire_llm(const std::string& provider);
  std::vector<std::uint64_t> release_llm(std::uint64_t ticket);

  std::uint64_t acquire_worker();
  std::vector<std::uint64_t> release_worker(std::uint64_t ticket);

  int active_llm(const std::string& provider) const;
  std::size_t waiting_llm(const std::string& provider) const;
  int active_workers() const;
  std::size_t waiting_workers() const;

  TicketLimiter& llm_limiter() { return llm_; }
  TicketLimiter& worker_limiter() { return worker_; }

 private:
  TicketLimiter llm_;
  TicketLimiter worker_;
};

}  // namespace kantoku::supervisor
