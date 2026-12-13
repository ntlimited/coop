#include <gtest/gtest.h>

#include "send_test_helpers.h"

#define COOP_STRINGIFY_IMPL(symbol) #symbol
#define COOP_STRINGIFY(symbol) COOP_STRINGIFY_IMPL(symbol)

// The chrono ABI in coop::io::Timeout's mangled name follows the standard library this
// file is compiled against. The build wraps both spellings; only the active one is referenced.
#if defined(_LIBCPP_VERSION)
#define COOP_TEST_TIMEOUT_SYMBOL COOP_TEST_TIMEOUT_SYMBOL_LIBCXX
#elif defined(__GLIBCXX__)
#define COOP_TEST_TIMEOUT_SYMBOL COOP_TEST_TIMEOUT_SYMBOL_LIBSTDCXX
#else
#error "Unknown C++ standard library: cannot select the coop::io::Timeout symbol"
#endif

// Both labels use the same ABI symbol as the build's --wrap option.
extern "C" bool RealTimeout(coop::io::Handle&, coop::time::Interval)
    asm("__real_" COOP_STRINGIFY(COOP_TEST_TIMEOUT_SYMBOL));
extern "C" bool WrapTimeout(coop::io::Handle&, coop::time::Interval)
    asm("__wrap_" COOP_STRINGIFY(COOP_TEST_TIMEOUT_SYMBOL));

bool WrapTimeout(coop::io::Handle& handle, coop::time::Interval timeout)
{
    if (!RealTimeout(handle, timeout))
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
            probe->largestOverrunUs = std::max<int64_t>(probe->largestOverrunUs, timeout.count() - budget);
        }
    }
    return true;
}
