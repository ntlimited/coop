#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace coop
{
namespace perf
{

// Fixed ring of trivially-copyable records with per-slot sequence validation: one signal-handler
// writer per record (SIGPROF, process-directed, so several threads may write concurrently), any
// number of readers on other threads. Writers take no lock, never allocate, never wait; readers
// never wait either.
//
// Invariant: a record returned by Read() equals some record that one Write() stored completely.
// It is never a mixture of two writes, and never a record whose write was still in progress.
//
// Mechanism. Write() claims a ticket t from a global counter; the record lives in slot t & MASK.
// The slot's `seq` names the ticket that owns it: 2t+1 while ticket t is being written, 2t+2 once
// it is complete (0 = never written). A writer moves a slot forward only by compare-exchange from
// an even value smaller than 2t+1; if the slot is mid-write by another writer, or already owned by
// a newer ticket (this writer was delayed by a whole lap), the sample is dropped. So the payload of
// a slot is written by at most one writer at a time and seq only grows.
//
// Reader of ticket t: load seq (acquire); it must equal exactly 2t+2; copy the payload; re-check
// seq. If either check fails the record is skipped. There is no retry, and none is needed: seq
// only grows, so a slot that is not 2t+2 now (in flight, dropped, or lapped) will never again be
// 2t+2. A reader therefore costs one pass over at most N slots whatever the writers do. Under
// sustained overwrite it returns fewer records (the lapped ones are skipped), never a torn one,
// and never spins.
//
// The payload is stored as relaxed atomic 64-bit words, which makes the concurrent copy a defined
// (and ThreadSanitizer-clean) race rather than a plain data race; on x86-64 and AArch64 those are
// ordinary loads and stores. Ordering is the standard seqlock one (Boehm, "Can Seqlocks Get Along
// With Programming Language Memory Models?"): release fence between the odd mark and the payload,
// release store of the even value; acquire load of seq before the copy, acquire fence before the
// re-check.
//
// Sessions. Reset() starts a new session without touching the tickets or the slot sequences:
// m_head and every seq only ever grow, so a ticket, and therefore a seq value, names one write for
// the life of the ring and a reader that paused across a Reset can never see its expected value
// again. The session just remembers the ticket it started at (m_base) and reads only tickets from
// there on. Reset() must not run concurrently with writers (sampling stopped or not yet started).
//
template <typename T, size_t N>
class SeqRing
{
    static_assert((N & (N - 1)) == 0, "capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "records are copied word by word");
    static_assert(sizeof(T) % sizeof(uint64_t) == 0, "record size must be a whole number of words");
    static_assert(std::atomic<uint64_t>::is_always_lock_free, "handler writes must not use a lock");

  public:
    static constexpr size_t CAPACITY = N;
    static constexpr size_t WORDS = sizeof(T) / sizeof(uint64_t);

    // Claim the next ticket and store `value`. False when the sample was dropped.
    //
    bool Write(const T& value)
    {
        size_t ticket = m_head.fetch_add(1, std::memory_order_relaxed);
        if (!Begin(ticket)) return false;
        StoreWords(ticket, value, WORDS);
        End(ticket);
        m_total.fetch_add(1, std::memory_order_release);
        return true;
    }

    // The three steps of a write, separate so a test can stop between them. Write() is exactly
    // Claim, Begin, StoreWords(all), End, then the total bump.
    //
    size_t Claim() { return m_head.fetch_add(1, std::memory_order_relaxed); }

    bool Begin(size_t ticket)
    {
        Slot& slot = m_slots[ticket & MASK];
        uint64_t mine = 2 * static_cast<uint64_t>(ticket) + 1;
        uint64_t cur = slot.seq.load(std::memory_order_relaxed);
        if ((cur & 1) || cur >= mine) return false;
        if (!slot.seq.compare_exchange_strong(cur, mine, std::memory_order_relaxed,
                                              std::memory_order_relaxed))
        {
            return false;
        }
        std::atomic_thread_fence(std::memory_order_release);
        return true;
    }

    // Store the first `words` words of `value` (all of them for a real write).
    //
    void StoreWords(size_t ticket, const T& value, size_t words)
    {
        uint64_t local[WORDS];
        std::memcpy(local, &value, sizeof(T));
        Slot& slot = m_slots[ticket & MASK];
        for (size_t i = 0; i < words; i++)
        {
            slot.words[i].store(local[i], std::memory_order_relaxed);
        }
    }

    void End(size_t ticket)
    {
        m_slots[ticket & MASK].seq.store(2 * static_cast<uint64_t>(ticket) + 2,
                                         std::memory_order_release);
    }

    // Copy up to `max` of the retained records into `out`, oldest first. Returns the number
    // copied. Records being written or overwritten during the call are skipped.
    //
    size_t Read(T* out, size_t max) const
    {
        size_t head = m_head.load(std::memory_order_acquire);
        size_t base = m_base.load(std::memory_order_relaxed);
        size_t available = head <= base ? 0 : (head - base < N ? head - base : N);
        size_t n = 0;
        for (size_t ticket = head - available; ticket < head && n < max; ticket++)
        {
            if (TryRead(ticket, out[n])) n++;
        }
        return n;
    }

    // One wait-free attempt to read the record of `ticket`. Exactly ReadBegin, ReadWords(all),
    // ReadEnd.
    //
    bool TryRead(size_t ticket, T& out) const
    {
        if (!ReadBegin(ticket)) return false;
        uint64_t local[WORDS];
        ReadWords(ticket, local, 0, WORDS);
        if (!ReadEnd(ticket)) return false;
        std::memcpy(&out, local, sizeof(T));
        return true;
    }

    // The three steps of a read, separate so a test can pause a reader mid-copy.
    //
    bool ReadBegin(size_t ticket) const
    {
        return m_slots[ticket & MASK].seq.load(std::memory_order_acquire) == WantSeq(ticket);
    }

    void ReadWords(size_t ticket, uint64_t* local, size_t from, size_t to) const
    {
        const Slot& slot = m_slots[ticket & MASK];
        for (size_t i = from; i < to; i++)
        {
            local[i] = slot.words[i].load(std::memory_order_relaxed);
        }
    }

    bool ReadEnd(size_t ticket) const
    {
        std::atomic_thread_fence(std::memory_order_acquire);
        return m_slots[ticket & MASK].seq.load(std::memory_order_relaxed) == WantSeq(ticket);
    }

    // Number of records completely written since Reset(). Retained records are those of the
    // current session only.
    //
    size_t Total() const { return m_total.load(std::memory_order_relaxed); }

    void Reset()
    {
        m_base.store(m_head.load(std::memory_order_relaxed), std::memory_order_relaxed);
        m_total.store(0, std::memory_order_relaxed);
    }

  private:
    static constexpr size_t MASK = N - 1;

    static uint64_t WantSeq(size_t ticket) { return 2 * static_cast<uint64_t>(ticket) + 2; }

    struct Slot
    {
        std::atomic<uint64_t> seq{0};
        std::atomic<uint64_t> words[WORDS];
    };

    Slot                m_slots[N];
    std::atomic<size_t> m_head{0};
    std::atomic<size_t> m_base{0};  // first ticket of the current session
    std::atomic<size_t> m_total{0};
};

} // end namespace coop::perf
} // end namespace coop
