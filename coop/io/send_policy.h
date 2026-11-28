#pragma once

#include <cstddef>
#include <cstdint>

namespace coop::io
{

// A borrowed policy for synchronous, timed sends. The callback runs once before
// each socket-write attempt, after actual positive socket progress, and when its
// requested wakeup expires during a blocked write. Encryption and userspace staging are not
// accepted bytes. The callback must not yield, throw, or change the policy.
// Neither the policy nor its state is allocated or owned by the send operation.
//
struct SendPolicy
{
    struct Decision
    {
        // Zero continues; a negative errno terminates the write stream.
        int error{0};
        // Absolute MonotonicMicros deadline, strictly after nowUs; zero means
        // no additional wakeup. Context deadlines and inactivity still apply.
        int64_t nextWakeUs{0};
    };

    Decision (*update)(void* userData, size_t acceptedBytes, int64_t nowUs){nullptr};
    void* userData{nullptr};
};

} // namespace coop::io
