#pragma once

#include "bil/Interpreter.hpp"

namespace bjit
{
    struct ThreadContext;
}

namespace bjit::lower
{
    // Makes the exit a handler recorded the thread's, for the dispatcher: where the guest
    // goes on, or why and where its thread stops. Lowered code calls it as it leaves by
    // ExitCode::Recorded, with the rest of the guest's state already in context.
    void leaveAsRecorded(ThreadContext* context, const bil::BlockExit* exit) noexcept;
}
