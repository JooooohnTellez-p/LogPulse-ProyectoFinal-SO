#ifndef LOGPULSE_BOUNDED_QUEUE_HPP
#define LOGPULSE_BOUNDED_QUEUE_HPP

#include "types.hpp"

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace logpulse {

// Thread-safe circular bounded buffer for producer-consumer synchronization.
// Uses condition variables without busy-waiting or sleep loops.
class BoundedQueue {
public:
    explicit BoundedQueue(size_t capacity = 64)
        : buffer_(capacity), capacity_(capacity) {
        if (capacity_ == 0) {
            throw std::invalid_argument("BoundedQueue capacity must be > 0");
        }
    }

    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    void push(LineBatch&& item) {
        std::unique_lock<std::mutex> lock(mtx_);
        not_full_.wait(lock, [this]() { return count_ < capacity_; });

        buffer_[tail_] = std::move(item);
        tail_ = (tail_ + 1) % capacity_;
        ++count_;

        lock.unlock();
        not_empty_.notify_one();
    }

    void pop(LineBatch& out) {
        std::unique_lock<std::mutex> lock(mtx_);
        not_empty_.wait(lock, [this]() { return count_ > 0; });

        out = std::move(buffer_[head_]);
        buffer_[head_] = LineBatch{};
        head_ = (head_ + 1) % capacity_;
        --count_;

        lock.unlock();
        not_full_.notify_one();
    }

    void push_poison_pills(int count) {
        for (int i = 0; i < count; ++i) {
            LineBatch poison;
            poison.is_poison = true;
            push(std::move(poison));
        }
    }

    size_t capacity() const noexcept {
        return capacity_;
    }

private:
    std::vector<LineBatch> buffer_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    size_t capacity_ = 0;

    std::mutex mtx_;
    std::condition_variable not_full_;
    std::condition_variable not_empty_;
};

}  // namespace logpulse

#endif  // LOGPULSE_BOUNDED_QUEUE_HPP
