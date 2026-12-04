#pragma once

#include <expected>
#include <string>

namespace bjit
{
    enum class ErrorCode
    {
        FileNotReadable,
        InvalidImage,
        UnsupportedImage,
        AddressInUse,
        OutOfMemory,
        AlreadyLoaded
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
