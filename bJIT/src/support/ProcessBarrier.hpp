#pragma once

namespace bjit
{
    /// Whether the system offers a process barrier, asked once. Where it does not, the
    /// frequent side of an asymmetric fence fences with a full barrier instead.
    ///
    /// @return Whether ProcessBarrier may be called.
    /// @see ProcessBarrier
    bool ProcessBarrierAvailable() noexcept;

    /// Issues a memory barrier on every thread of the process at once, from one thread: what
    /// makes an asymmetric fence, where the frequent side orders its accesses with no more
    /// than a compiler barrier and the rare side pays for both. Linux's membarrier, Windows'
    /// FlushProcessWriteBuffers.
    ///
    /// On return, every thread has passed a full barrier since the call began.
    ///
    /// @note Only where ProcessBarrierAvailable.
    void ProcessBarrier() noexcept;
}
