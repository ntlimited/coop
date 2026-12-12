#include <gtest/gtest.h>

#include "send_test_helpers.h"

extern "C" bool __real__ZN4coop2io7TimeoutERNS0_6HandleENSt6chrono8durationIlSt5ratioILl1ELl1000000EEEE(
    coop::io::Handle&, coop::time::Interval);

extern "C" bool __wrap__ZN4coop2io7TimeoutERNS0_6HandleENSt6chrono8durationIlSt5ratioILl1ELl1000000EEEE(
    coop::io::Handle& handle, coop::time::Interval timeout)
{
    if (!__real__ZN4coop2io7TimeoutERNS0_6HandleENSt6chrono8durationIlSt5ratioILl1ELl1000000EEEE(
            handle, timeout))
    {
        return false;
    }

    auto* probe = test::sendDeadlineProbe;
    if (probe && probe->sender == coop::Self() && probe->staged->IsReady())
    {
        if (probe->firstArmUs == 0)
            probe->firstArmUs = coop::time::MonotonicMicros();
        if (probe->peerProgressUs > probe->firstArmUs)
        {
            // The reader's checkpoint precedes the sender's budget sample on the
            // same cooperator, even if the kernel preempts it before arming.
            const int64_t budget = std::max(int64_t{0}, probe->deadlineUs - probe->peerProgressUs);
            ++probe->armsAfterProgress;
            probe->largestOverrunUs = std::max(probe->largestOverrunUs, timeout.count() - budget);
        }
    }
    return true;
}
