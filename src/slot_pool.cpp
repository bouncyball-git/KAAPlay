#include "slot_pool.hpp"

#include <chrono>

namespace kaa {

void SlotPool::attach(uniapi::Stream* stream) {
    std::lock_guard<std::mutex> lock(mutex_);
    stream_ = stream;
    free_.clear();
    ++generation_;
    slotSize_ = stream ? stream->slotSize() : 0;
    available_.notify_all();
}

void SlotPool::refill() {
    if (!stream_) return;
    Slot slot;
    bool any = false;
    // acquire() fails once every slot is either here or with the page; the stream's onSlotFreed
    // then fires when the page hands one back.
    while (stream_->acquire(slot)) {
        std::lock_guard<std::mutex> lock(mutex_);
        free_.push_back(slot);
        any = true;
    }
    if (any) available_.notify_all();
}

bool SlotPool::publish(const Slot& slot, uint64_t generation, size_t size, const uniapi::json& meta) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (generation != generation_ || !stream_) return false;
    }
    return stream_->publish(slot, size, meta);
}

bool SlotPool::take(Slot& slot, uint64_t& generation, const std::function<bool()>& cancelled) {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        if (cancelled()) return false;
        if (!free_.empty()) {
            slot = free_.front();
            free_.pop_front();
            generation = generation_;
            return true;
        }
        available_.wait_for(lock, std::chrono::milliseconds(20));
    }
}

bool SlotPool::tryTake(Slot& slot, uint64_t& generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_.empty()) return false;
    slot = free_.front();
    free_.pop_front();
    generation = generation_;
    return true;
}

void SlotPool::giveBack(const Slot& slot, uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation != generation_) return;  // the stream was replaced: the slot is gone with it
    free_.push_front(slot);
    available_.notify_one();
}

void SlotPool::wake() {
    std::lock_guard<std::mutex> lock(mutex_);
    available_.notify_all();
}

size_t SlotPool::slotSize() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slotSize_;
}

}  // namespace kaa
