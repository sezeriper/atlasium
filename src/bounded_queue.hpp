#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

namespace atl
{

// Bounded blocking MPMC queue.
// Close state is internal: close() wakes every waiter and makes all pushes fail.
template <typename T>
class BoundedQueue
{
public:
  // Sets the item capacity; clamped to at least 1.
  void init(std::size_t maxItems);

  bool tryPush(T value); // non-blocking; false when closed or full
  bool pushBlocking(
    T value, std::stop_token stopToken = {});          // waits for capacity; false on close/stop (item discarded)
  std::optional<T> tryPop();                           // non-blocking
  std::optional<T> waitPop(std::stop_token stopToken); // waits for item; nullopt on close/stop
  void close();                                        // idempotent; wakes all waiters
  void clear();                                        // drops items; caller guarantees no concurrent users
  std::size_t size() const;

private:
  bool admitsLocked() const;

  mutable std::mutex mutex_;
  std::condition_variable_any notEmpty_;
  std::condition_variable_any notFull_;
  std::deque<T> items_;
  std::size_t maxItems_ = 1;
  bool closed_ = false;
};

template <typename T>
void BoundedQueue<T>::init(std::size_t maxItems)
{
  maxItems_ = std::max<std::size_t>(1, maxItems);
}

template <typename T>
bool BoundedQueue<T>::admitsLocked() const
{
  return items_.size() < maxItems_;
}

template <typename T>
bool BoundedQueue<T>::tryPush(T value)
{
  {
    std::lock_guard lock(mutex_);
    if (closed_ || !admitsLocked())
    {
      return false;
    }
    items_.push_back(std::move(value));
  }
  notEmpty_.notify_one();
  return true;
}

template <typename T>
bool BoundedQueue<T>::pushBlocking(T value, std::stop_token stopToken)
{
  std::unique_lock lock(mutex_);
  notFull_.wait(lock, stopToken, [this] { return closed_ || admitsLocked(); });
  if (stopToken.stop_requested() || closed_)
  {
    return false; // discard on stop even if capacity exists
  }
  items_.push_back(std::move(value));
  lock.unlock();
  notEmpty_.notify_one();
  return true;
}

template <typename T>
std::optional<T> BoundedQueue<T>::tryPop()
{
  std::optional<T> value;
  {
    std::lock_guard lock(mutex_);
    if (items_.empty())
    {
      return std::nullopt;
    }
    value.emplace(std::move(items_.front()));
    items_.pop_front();
  }
  notFull_.notify_one();
  return value;
}

template <typename T>
std::optional<T> BoundedQueue<T>::waitPop(std::stop_token stopToken)
{
  std::unique_lock lock(mutex_);
  notEmpty_.wait(lock, stopToken, [this] { return closed_ || !items_.empty(); });
  if (stopToken.stop_requested() || closed_)
  {
    return std::nullopt; // buffered items are not drained on stop
  }
  std::optional<T> value(std::move(items_.front()));
  items_.pop_front();
  lock.unlock();
  notFull_.notify_one();
  return value;
}

template <typename T>
void BoundedQueue<T>::close()
{
  {
    std::lock_guard lock(mutex_);
    closed_ = true;
  }
  notEmpty_.notify_all();
  notFull_.notify_all();
}

template <typename T>
void BoundedQueue<T>::clear()
{
  std::lock_guard lock(mutex_);
  items_.clear();
}

template <typename T>
std::size_t BoundedQueue<T>::size() const
{
  std::lock_guard lock(mutex_);
  return items_.size();
}

} // namespace atl
