#pragma once

#include <functional>

#include "coop/cooperator.h"
#include "coop/thread.h"

namespace test
{

// Per-thread heap allocation counter hooked into coop_tests' --wrap=malloc / operator new
// wrappers (defined in test_cooperate.cpp). Tracks allocations on the calling OS thread only.
//
void BeginThreadAllocationProbe(size_t slot);
unsigned EndThreadAllocationProbe(size_t slot);
unsigned ReadThreadAllocationProbe(size_t slot);

struct ScopedAllocationProbe
{
    size_t slot;
    explicit ScopedAllocationProbe(size_t s) : slot(s) { BeginThreadAllocationProbe(slot); }
    ~ScopedAllocationProbe() { EndThreadAllocationProbe(slot); }
    ScopedAllocationProbe(ScopedAllocationProbe const&) = delete;
    ScopedAllocationProbe& operator=(ScopedAllocationProbe const&) = delete;
    unsigned Count() const { return ReadThreadAllocationProbe(slot); }
};

// Run a test function inside a cooperator. The function receives the Context* and can use all
// cooperative APIs. The cooperator shuts down automatically when the function returns.
//
// GTest assertions work inside the function because Thread::~Thread joins, establishing a
// happens-before relationship with the calling test.
//
inline void RunInCooperator(
    std::function<void(coop::Context*)> fn,
    coop::SpawnConfiguration const& config = coop::s_defaultConfiguration)
{
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* fn = static_cast<std::function<void(coop::Context*)>*>(arg);
        (*fn)(ctx);
        ctx->GetCooperator()->Shutdown();
    }, &fn, config);
}

} // end namespace test
