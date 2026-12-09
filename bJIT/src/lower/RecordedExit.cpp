#include "lower/RecordedExit.hpp"

#include "execute/ThreadContext.hpp"

namespace bjit::lower
{
    void leaveAsRecorded(ThreadContext* context, const bil::BlockExit* exit) noexcept
    {
        if (exit->Kind != bil::ExitKind::Stop)
        {
            context->EIP = exit->Target;
            return;
        }
        context->EIP = exit->Source;
        context->Fault = exit->Fault;
        context->FaultAddress = 0;
        context->Stop = exit->Reason;
    }
}
