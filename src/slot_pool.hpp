#pragma once

// SlotPool: hands a uniapi stream's slots to a worker thread.
//
// uniapi's Stream::acquire and Stream::publish work only on the UI thread, but decoding (and
// filling a slot's memory) happens on workers. The pool acquires every free slot on the UI thread
// (refill), workers take() one, fill it and post a publish back to the UI thread. A slot that
// isn't needed after all (a seek made its frame stale) goes back with giveBack().
//
// Each attach() starts a new generation: slots of an older stream are never published to the new
// one, so a worker that was holding a slot while the stream was replaced can't write a frame of
// the wrong size into it.

#include <uniapi/uniapi.hpp>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

namespace kaa {

class SlotPool {
public:
    using Slot = uniapi::Stream::Slot;

    // UI thread: the stream whose slots the pool hands out from now on (nullptr: none). Slots of
    // the previous stream that the pool held are forgotten.
    void attach(uniapi::Stream* stream);
    // UI thread: acquires every slot the page has handed back.
    void refill();
    // UI thread: publishes a slot taken in this generation; false (and nothing sent) otherwise.
    bool publish(const Slot& slot, uint64_t generation, size_t size, const uniapi::json& meta);

    // Any thread: waits for a free slot. False, without a slot, once `cancelled` returns true
    // (checked whenever the pool is woken, and at least every 20 ms).
    bool take(Slot& slot, uint64_t& generation, const std::function<bool()>& cancelled);
    // Any thread: a free slot if there is one now; false otherwise (no waiting).
    bool tryTake(Slot& slot, uint64_t& generation);
    // Any thread: a taken slot that won't be published after all.
    void giveBack(const Slot& slot, uint64_t generation);
    // Any thread: wakes every take() so it checks its `cancelled` again.
    void wake();

    size_t slotSize() const;

private:
    uniapi::Stream* stream_ = nullptr;  // UI thread only
    mutable std::mutex mutex_;
    std::condition_variable available_;
    std::deque<Slot> free_;
    uint64_t generation_ = 0;
    size_t slotSize_ = 0;
};

}  // namespace kaa
