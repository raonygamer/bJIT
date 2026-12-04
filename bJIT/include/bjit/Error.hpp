#pragma once

#include <expected>
#include <string>

namespace bjit
{
    enum class ErrorCode
    {
        FileNotReadable,
        FileNotWritable,
        InvalidImage,
        UnsupportedImage,
        AddressInUse,
        OutOfMemory,
        AlreadyLoaded,
        // The operation needs a loaded image.
        NotLoaded,
        InvalidArgument,
        // No binding, reservation or other object exists at the given address.
        NotFound,
        // The operation needs the title's threads to have stopped, or cannot be made from one.
        Running,
        // The host cannot do what was asked, or not for the given memory.
        Unsupported
    };

    struct Error
    {
        ErrorCode Code;
        std::string Message;
    };

    template <typename T>
    using Result = std::expected<T, Error>;

    inline std::unexpected<Error> fail(ErrorCode code, std::string message)
    {
        return std::unexpected(Error{ code, std::move(message) });
    }
}
