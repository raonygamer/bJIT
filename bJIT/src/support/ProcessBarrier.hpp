#pragma once

namespace bjit
{
    // A memory barrier on every thread of the process at once, issued by one thread: what
    // makes an asymmetric fence, where the frequent side orders its accesses with no more
    // than a compiler barrier and the rare side pays for both. Linux's membarrier, Windows'
    // FlushProcessWriteBuffers.

    // Whether the system offers it, asked once. Where it does not, the frequent side fences
    // with a full barrier instead.
    bool processBarrierAvailable() noexcept;

    // Issues it: on return, every thread has passed a full barrier since the call began.
    // Only where processBarrierAvailable.
    void processBarrier() noexcept;
}
