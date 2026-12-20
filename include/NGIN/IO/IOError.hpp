#pragma once

#include <NGIN/Defines.hpp>
#include <NGIN/IO/Path.hpp>
#include <NGIN/Primitives.hpp>
#include <NGIN/Text/String.hpp>
#include <NGIN/Utilities/Error.hpp>
#include <string_view>

namespace NGIN::IO
{
    using NGIN::Text::String;

    /// @brief Error codes for low-level IO operations.
    enum class IOErrorCode : UInt8
    {
        None,
        EndOfStream,
        InvalidArgument,
        SystemError,
        NotSupported,
        NotFound,
        AlreadyExists,
        PermissionDenied,
        PathTooLong,
        InvalidPath,
        IsDirectory,
        NotDirectory,
        DirectoryNotEmpty,
        WouldBlock,
        Canceled,
        Busy,
        CrossDevice,
        Unsupported,
        CorruptData,
    };

    /// @brief IO error payload with optional system code.
    struct IOError
    {
        IOErrorCode code {IOErrorCode::None};
        Int32       systemCode {0};
        Path        path {};
        Path        secondaryPath {};
        String      message {};

        /// @brief Constructs an empty error payload.
        IOError() noexcept = default;

        /// @brief Constructs an error from its portable and optional native codes.
        explicit IOError(IOErrorCode errorCode, Int32 errorSystemCode = 0) noexcept
            : code(errorCode), systemCode(errorSystemCode)
        {
        }

        /// @brief Attach optional diagnostics without losing the primary failure
        /// if the system is too short of memory to copy a path or message.
        void SetContext(std::string_view description, const Path& primary, const Path& secondary = {}) noexcept
        {
            try
            {
                path          = primary;
                secondaryPath = secondary;
                message       = description;
            } catch (...)
            {
                // Numeric codes are sufficient even when diagnostics are partial.
            }
        }

        /// @brief Converts this payload to the common error-domain representation.
        [[nodiscard]] constexpr NGIN::Utilities::ErrorInfo ToErrorInfo() const noexcept
        {
            return {NGIN::Utilities::ErrorDomain::IO, code, systemCode};
        }
    };
}// namespace NGIN::IO
