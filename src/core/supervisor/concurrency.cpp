#include "core/supervisor/concurrency.h"

#include <algorithm>

namespace kantoku::supervisor {

TicketLimiter::TicketLimiter(int limit) : limit_(std::max(1, limit)) {}

std::uint64_t TicketLimiter::acquire(const std::string& key) {
  std::lock_guard<std::mutex> guard(mutex_);
  const std::uint64_t ticket = next_ticket_++;
  Entry entry;
  entry.key = key;
  if (active_[key] < limit_) {
    entry.admitted = true;
    ++active_[key];
  } else {
    queues_[key].push_back(ticket);
  }
  entries_[ticket] = std::move(entry);
  return ticket;
}

std::vector<std::uint64_t> TicketLimiter::release(std::uint64_t ticket) {
  std::lock_guard<std::mutex> guard(mutex_);
  std::vector<std::uint64_t> admitted_tickets;
  const auto it = entries_.find(ticket);
  if (it == entries_.end()) {
    return admitted_tickets;
  }
  const std::string key = it->second.key;
  const bool was_admitted = it->second.admitted;
  entries_.erase(it);
  if (!was_admitted) {
    auto& queue = queues_[key];
    queue.erase(std::remove(queue.begin(), queue.end(), ticket), queue.end());
    return admitted_tickets;
  }

  --active_[key];
  if (active_[key] < 0) {
    active_[key] = 0;
  }
  auto& queue = queues_[key];
  if (!queue.empty()) {
    const std::uint64_t next = queue.front();
    queue.pop_front();
    entries_[next].admitted = true;
    ++active_[key];
    admitted_tickets.push_back(next);
  }
  return admitted_tickets;
}

bool TicketLimiter::admitted(std::uint64_t ticket) const {
  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = entries_.find(ticket);
  return it != entries_.end() && it->second.admitted;
}

bool TicketLimiter::waiting(std::uint64_t ticket) const {
  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = entries_.find(ticket);
  if (it == entries_.end() || it->second.admitted) {
    return false;
  }
  const auto queue_it = queues_.find(it->second.key);
  if (queue_it == queues_.end()) {
    return false;
  }
  return std::find(queue_it->second.begin(), queue_it->second.end(), ticket) !=
         queue_it->second.end();
}

int TicketLimiter::active(const std::string& key) const {
  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = active_.find(key);
  return it == active_.end() ? 0 : it->second;
}

std::size_t TicketLimiter::queued(const std::string& key) const {
  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = queues_.find(key);
  return it == queues_.end() ? 0 : it->second.size();
}

std::size_t TicketLimiter::total_waiting() const {
  std::lock_guard<std::mutex> guard(mutex_);
  std::size_t total = 0;
  for (const auto& [key, queue] : queues_) {
    (void)key;
    total += queue.size();
  }
  return total;
}

void TicketLimiter::set_limit(int limit) {
  std::lock_guard<std::mutex> guard(mutex_);
  limit_ = std::max(1, limit);
  // Admit queued tickets if the limit was raised.
  for (auto& [key, queue] : queues_) {
    while (!queue.empty() && active_[key] < limit_) {
      const std::uint64_t next = queue.front();
      queue.pop_front();
      entries_[next].admitted = true;
      ++active_[key];
    }
  }
}

SupervisorConcurrency::SupervisorConcurrency(ConcurrencyLimits limits)
    : llm_(std::max(1, limits.llm_requests_per_provider)),
      worker_(std::max(1, limits.worker_jobs)) {}

std::uint64_t SupervisorConcurrency::acquire_llm(const std::string& provider) {
  return llm_.acquire(provider);
}

std::vector<std::uint64_t> SupervisorConcurrency::release_llm(
    std::uint64_t ticket) {
  return llm_.release(ticket);
}

std::uint64_t SupervisorConcurrency::acquire_worker() {
  return worker_.acquire("worker");
}

std::vector<std::uint64_t> SupervisorConcurrency::release_worker(
    std::uint64_t ticket) {
  return worker_.release(ticket);
}

int SupervisorConcurrency::active_llm(const std::string& provider) const {
  return llm_.active(provider);
}

std::size_t SupervisorConcurrency::waiting_llm(
    const std::string& provider) const {
  return llm_.queued(provider);
}

int SupervisorConcurrency::active_workers() const {
  return worker_.active("worker");
}

std::size_t SupervisorConcurrency::waiting_workers() const {
  return worker_.queued("worker");
}

}  // namespace kantoku::supervisor
