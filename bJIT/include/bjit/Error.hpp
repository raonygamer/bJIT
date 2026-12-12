#pragma once

#include <expected>
#include <string>

/// bJIT's public interface.
namespace bjit
{
    /// Why an operation failed.
    enum class ErrorCode
    {
        FileNotReadable,  ///< A file could not be opened or read.
        FileNotWritable,  ///< A file could not be created or written.
        InvalidImage,     ///< An executable image is malformed.
        UnsupportedImage, ///< An executable image is well formed but uses what bJIT does not support.
        AddressInUse,     ///< The guest addresses asked for are taken.
        OutOfMemory,      ///< The host could not provide the memory asked for.
        AlreadyLoaded,    ///< An image is loaded already.
        /// The operation needs a loaded image.
        NotLoaded,
        InvalidArgument, ///< An argument is out of range or malformed.
        /// No binding, reservation or other object exists at the given address.
        NotFound,
        /// The operation needs the guest's threads to have stopped, or cannot be made from one.
        Running,
        /// The host cannot do what was asked, or not for the given memory.
        Unsupported
    };

    /// A failure: its kind, and a line that says what failed for a person to read.
    struct Error
    {
        ErrorCode Code;      ///< The kind of failure, for code to act on.
        std::string Message; ///< What failed, with the values involved.
    };

    /// A value, or the Error that kept it from being made.
    ///
    /// @tparam T The value's type.
    template <typename T>
    using Result = std::expected<T, Error>;

    /// Makes a failed Result of any type.
    ///
    /// @param code The kind of failure.
    /// @param message What failed, with the values involved.
    /// @return The failure, convertible to any Result.
    inline std::unexpected<Error> Fail(ErrorCode code, std::string message)
    {
        return std::unexpected(Error{ code, std::move(message) });
    }
}
