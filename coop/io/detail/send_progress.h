#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "coop/context.h"
#include "coop/io/send_policy.h"
#include "coop/time/now.h"
#include "coop/time/interval.h"
#include "yield_budget.h"

namespace coop
{
namespace io
{
namespace detail
{

// A slow reader may keep a transfer alive by accepting bytes, but cannot extend its
// context's deadline. Only completed socket writes refresh this inactivity budget.
//
struct SendProgress
{
    static constexpr size_t MAX_WRITE = 16384;

    SendProgress(Context* ctx, time::Interval timeout, size_t* sinceYield = nullptr,
                 SendPolicy const* policy = nullptr)
    : m_ctx(ctx)
    , m_timeout(timeout)
    , m_lastProgress(time::MonotonicMicros())
    , m_sinceYield(sinceYield)
    , m_policy(policy)
    {}

    // One admission check covers nested dispatch and staging until a socket attempt
    // consumes it. A requested wake or cancellation requires a fresh policy decision.
    //
    int Prepare(time::Interval& timeout)
    {
        int result = Prepare(timeout, true);
        m_policyPrepared = false;
        return result;
    }
    int Check(time::Interval& timeout) { return Prepare(timeout, true); }
    // Readiness and TLS input waits retain the pending policy wake without adding
    // a second callback after the preceding socket attempt.
    int WaitTimeout(time::Interval& timeout) { return Prepare(timeout, false); }
    bool HasPolicy() const { return m_policy != nullptr; }

    int Progress(size_t bytes, bool mayYield = true)
    {
        m_policyPrepared = false;
        m_lastProgress = time::MonotonicMicros();
        if (int error = Observe(bytes, m_lastProgress); error < 0) return error;
        if (m_ctx && m_sinceYield && !m_ctx->IsKilled())
        {
            *m_sinceYield += bytes;
            if (mayYield) YieldIfNeeded();
        }
        return 0;
    }

    // A record boundary may need one immediate nonwaiting control operation
    // after socket acceptance, before permitting a cooperative context switch.
    void YieldIfNeeded()
    {
        if (m_ctx && m_sinceYield && !m_ctx->IsKilled()
            && *m_sinceYield >= YieldBudget::kDefaultBytes)
        {
            *m_sinceYield = 0;
            m_ctx->Yield(true);
        }
    }

    // Only an expired policy wake can retry. A coincident inactivity expiry is
    // terminal, and neither timeout path refreshes the progress clock.
    //
    bool RetryTimeout(int error)
    {
        if (error != -ETIMEDOUT || !m_policy || !m_nextWakeUs || m_error) return false;
        int64_t const now = time::MonotonicMicros();
        if (m_timeout.count() > 0 && now - m_lastProgress >= m_timeout.count())
        {
            m_error = -ETIMEDOUT;
            return false;
        }
        if (now < m_nextWakeUs) return false;
        m_policyPrepared = false;
        return true;
    }
    bool PolicyFailed() const { return m_error != 0; }

  private:
    int Prepare(time::Interval& timeout, bool observePolicy)
    {
        if (m_error) return m_error;
        int64_t remaining = std::numeric_limits<int64_t>::max();
        if (m_ctx && m_ctx->DeadlineUs() != 0 && m_ctx->RemainingUs() <= 0)
        {
            m_ctx->KillSelf(KillCause::Deadline);
        }
        int64_t const now = time::MonotonicMicros();
        if (observePolicy && m_policy
            && (!m_policyPrepared || (m_nextWakeUs && now >= m_nextWakeUs)
                || (m_ctx && m_ctx->IsKilled())))
        {
            if (int error = Observe(0, now); error < 0) return error;
            m_policyPrepared = true;
        }
        if (m_ctx && m_ctx->IsKilled()) return -ECANCELED;
        // WaitKill enforces a future context deadline and records its cause. A
        // competing socket timeout at that same instant could hide that cause.
        //
        if (m_timeout.count() > 0)
        {
            int64_t idle = m_timeout.count() - (now - m_lastProgress);
            // Terminal inactivity must not be mistaken for a policy wake by
            // an enclosing file-send retry loop.
            if (idle <= 0) return m_error = -ETIMEDOUT;
            remaining = std::min(remaining, idle);
        }
        if (m_nextWakeUs)
            remaining = std::min(remaining, std::max(int64_t{1}, m_nextWakeUs - now));
        timeout = remaining == std::numeric_limits<int64_t>::max()
            ? time::Interval{} : time::Interval(remaining);
        return 0;
    }

    int Observe(size_t bytes, int64_t now)
    {
        if (m_error || !m_policy) return m_error;
        auto const next = m_policy->update(m_policy->userData, bytes, now);
        if (next.error > 0 || (next.error == 0 && next.nextWakeUs != 0
                              && next.nextWakeUs <= now))
            return m_error = -EINVAL;
        m_nextWakeUs = next.nextWakeUs;
        return m_error = next.error;
    }
    Context* m_ctx;
    time::Interval m_timeout;
    int64_t m_lastProgress;
    size_t* m_sinceYield;
    SendPolicy const* m_policy;
    int64_t m_nextWakeUs{0};
    int m_error{0};
    bool m_policyPrepared{false};
};

} // namespace coop::io::detail
} // namespace coop::io
} // namespace coop
