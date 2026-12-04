#pragma once

#include <memory>

#include "core/blocking_pool.h"
#include "core/event_loop.h"

// The actual owner retains unstarted work. A capacity notification must neither
// extend that work's lifetime nor invoke its continuation on a pool thread.
template <typename Work, typename Resume>
void when_available_on(
    BlockingPool& pool,
    EventLoop& loop,
    const std::weak_ptr<Work>& work,
    const Resume& resume
) {
    EventLoop* owner = &loop;
    pool.when_available([owner, work, resume]() {
        if (work.expired())
            return;
        owner->post([work, resume]() {
            if (const auto held = work.lock())
                resume(held);
        });
    });
}
