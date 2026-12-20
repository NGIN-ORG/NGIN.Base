#include <NGIN/Async/ExecutorTransitions.hpp>
#include <NGIN/IO/LocalFileSystem.hpp>
#include <cerrno>
#include <stdexcept>

#include "AsyncDispatch.hpp"
#include "FileOperationGate.hpp"
#include "NativeFileDispatch.hpp"
#include "RuntimePoller.hpp"
#include "NativeFileSystemBackend.hpp"

#include <NGIN/Text/Unicode/Convert.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

// Avoid Win32 A/W macro aliases rewriting NGIN API method names below.
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef CreateHardLink
#undef CreateHardLink
#endif
#ifdef RemoveDirectory
#undef RemoveDirectory
#endif
#ifdef ReplaceFile
#undef ReplaceFile
#endif
#ifdef CopyFile
#undef CopyFile
#endif

#include <NGIN/Utilities/Expected.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace NGIN::IO
{
    namespace
    {
        using NativePath = std::wstring;

        [[nodiscard]] IOError MakeError(IOErrorCode code, std::string_view message, const Path& path = {}, const Path& secondary = {}) noexcept
        {
            IOError error;
            error.code          = code;
            error.SetContext(message, path, secondary);
            return error;
        }

        [[nodiscard]] IOErrorCode MapWindowsErrorCode(const DWORD code) noexcept
        {
            switch (code)
            {
                case ERROR_SUCCESS:
                    return IOErrorCode::None;
                case ERROR_FILE_NOT_FOUND:
                case ERROR_PATH_NOT_FOUND:
                case ERROR_INVALID_NAME:
                    return IOErrorCode::NotFound;
                case ERROR_ALREADY_EXISTS:
                case ERROR_FILE_EXISTS:
                    return IOErrorCode::AlreadyExists;
                case ERROR_ACCESS_DENIED:
                case ERROR_PRIVILEGE_NOT_HELD:
                    return IOErrorCode::PermissionDenied;
                case ERROR_DIRECTORY:
                    return IOErrorCode::NotDirectory;
                case ERROR_DIR_NOT_EMPTY:
                    return IOErrorCode::DirectoryNotEmpty;
                case ERROR_BUFFER_OVERFLOW:
                case ERROR_FILENAME_EXCED_RANGE:
                    return IOErrorCode::PathTooLong;
                case ERROR_NOT_SAME_DEVICE:
                    return IOErrorCode::CrossDevice;
                case ERROR_BUSY:
                case ERROR_SHARING_VIOLATION:
                case ERROR_LOCK_VIOLATION:
                    return IOErrorCode::Busy;
                default:
                    return IOErrorCode::SystemError;
            }
        }

        [[nodiscard]] IOError MakeWindowsError(const DWORD code, std::string_view message, const Path& path = {}, const Path& secondary = {}) noexcept
        {
            IOError error;
            error.code          = MapWindowsErrorCode(code);
            error.systemCode    = static_cast<int>(code);
            error.SetContext(message, path, secondary);
            return error;
        }

        [[nodiscard]] NativePath ToNativePath(const Path& path)
        {
            const auto utf8 = path.View();
            if (utf8.empty())
                return {};

            const auto wideResult = NGIN::Text::Unicode::ToUtf16(utf8, NGIN::Text::Unicode::ErrorPolicy::Strict);
            if (!wideResult.has_value())
                return {};

            const auto& wide = wideResult.value();
            NativePath  result;
            result.reserve(static_cast<std::size_t>(wide.Size()));
            for (char16_t ch: wide)
                result.push_back(static_cast<wchar_t>(ch));

            for (auto& ch: result)
            {
                if (ch == L'/')
                    ch = L'\\';
            }
            return result;
        }

        [[nodiscard]] Path FromNativePath(std::wstring_view nativePath)
        {
            if (nativePath.empty())
                return {};

            static_assert(sizeof(wchar_t) == sizeof(char16_t), "Windows Unicode conversion expects 16-bit wchar_t.");
            const auto utf8Result = NGIN::Text::Unicode::ToUtf8(
                    std::u16string_view {reinterpret_cast<const char16_t*>(nativePath.data()), nativePath.size()},
                    NGIN::Text::Unicode::ErrorPolicy::Strict);
            if (!utf8Result.has_value())
                return {};

            Path path {NGIN::Text::AsBytes(utf8Result.value().View())};
            path.Normalize();
            return path;
        }

        struct ReparseDataBuffer
        {
            ULONG  tag;
            USHORT dataLength;
            USHORT reserved;
            union
            {
                struct
                {
                    USHORT substituteNameOffset;
                    USHORT substituteNameLength;
                    USHORT printNameOffset;
                    USHORT printNameLength;
                    ULONG  flags;
                    WCHAR  pathBuffer[1];
                } symbolicLink;
                struct
                {
                    USHORT substituteNameOffset;
                    USHORT substituteNameLength;
                    USHORT printNameOffset;
                    USHORT printNameLength;
                    WCHAR  pathBuffer[1];
                } mountPoint;
            } value;
        };

        [[nodiscard]] std::wstring NormalizeReparseTarget(std::wstring target)
        {
            constexpr std::wstring_view UncPrefix {L"\\??\\UNC\\"};
            constexpr std::wstring_view DevicePrefix {L"\\??\\"};
            if (target.starts_with(UncPrefix))
                return L"\\\\" + target.substr(UncPrefix.size());
            if (target.starts_with(DevicePrefix))
                return target.substr(DevicePrefix.size());
            return target;
        }

        [[nodiscard]] Result<Path> ReadReparseTarget(const Path& path) noexcept
        {
            const HANDLE handle = CreateFileW(
                    ToNativePath(path).c_str(),
                    0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                    nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "open reparse point failed", path)));

            alignas(ReparseDataBuffer) std::array<Byte, MAXIMUM_REPARSE_DATA_BUFFER_SIZE> storage {};
            DWORD                                                                         returned = 0;
            if (!DeviceIoControl(
                        handle,
                        FSCTL_GET_REPARSE_POINT,
                        nullptr,
                        0,
                        storage.data(),
                        static_cast<DWORD>(storage.size()),
                        &returned,
                        nullptr))
            {
                const DWORD error = GetLastError();
                CloseHandle(handle);
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "read reparse point failed", path)));
            }
            CloseHandle(handle);

            if (returned < 8)
            {
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(
                        MakeError(IOErrorCode::CorruptData, "reparse point data is truncated", path)));
            }
            const auto*  data               = reinterpret_cast<const ReparseDataBuffer*>(storage.data());
            const WCHAR* buffer             = nullptr;
            USHORT       offsetBytes        = 0;
            USHORT       lengthBytes        = 0;
            std::size_t  pathBytesAvailable = 0;
            if (data->tag == IO_REPARSE_TAG_SYMLINK)
            {
                if (data->dataLength < 12)
                    return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::CorruptData, "symbolic-link data is truncated", path)));
                buffer             = data->value.symbolicLink.pathBuffer;
                offsetBytes        = data->value.symbolicLink.printNameLength == 0
                                             ? data->value.symbolicLink.substituteNameOffset
                                             : data->value.symbolicLink.printNameOffset;
                lengthBytes        = data->value.symbolicLink.printNameLength == 0
                                             ? data->value.symbolicLink.substituteNameLength
                                             : data->value.symbolicLink.printNameLength;
                pathBytesAvailable = data->dataLength - 12u;
            }
            else if (data->tag == IO_REPARSE_TAG_MOUNT_POINT)
            {
                if (data->dataLength < 8)
                    return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::CorruptData, "mount-point data is truncated", path)));
                buffer             = data->value.mountPoint.pathBuffer;
                offsetBytes        = data->value.mountPoint.printNameLength == 0
                                             ? data->value.mountPoint.substituteNameOffset
                                             : data->value.mountPoint.printNameOffset;
                lengthBytes        = data->value.mountPoint.printNameLength == 0
                                             ? data->value.mountPoint.substituteNameLength
                                             : data->value.mountPoint.printNameLength;
                pathBytesAvailable = data->dataLength - 8u;
            }
            else
            {
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(
                        MakeError(IOErrorCode::NotSupported, "reparse point is not a symbolic link", path)));
            }

            if ((offsetBytes % sizeof(WCHAR)) != 0 || (lengthBytes % sizeof(WCHAR)) != 0 ||
                static_cast<std::size_t>(offsetBytes) + lengthBytes > pathBytesAvailable)
            {
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(
                        MakeError(IOErrorCode::CorruptData, "reparse point target range is invalid", path)));
            }
            const auto offset = static_cast<std::size_t>(offsetBytes / sizeof(WCHAR));
            const auto length = static_cast<std::size_t>(lengthBytes / sizeof(WCHAR));
            return Result<Path>(FromNativePath(NormalizeReparseTarget(std::wstring(buffer + offset, length))));
        }

        [[nodiscard]] FileTime ToFileTime(const FILETIME& fileTime) noexcept
        {
            ULARGE_INTEGER value {};
            value.LowPart  = fileTime.dwLowDateTime;
            value.HighPart = fileTime.dwHighDateTime;

            static constexpr UInt64 WindowsEpochDifference100ns = 116444736000000000ULL;
            FileTime                out;
            if (value.QuadPart >= WindowsEpochDifference100ns)
            {
                out.unixNanoseconds = static_cast<Int64>((value.QuadPart - WindowsEpochDifference100ns) * 100ULL);
                out.valid           = true;
            }
            return out;
        }

        [[nodiscard]] FilePermissions ToPermissions(const DWORD attributes) noexcept
        {
            FilePermissions permissions;
            permissions.nativeBits = attributes;
            permissions.readable   = true;
            permissions.writable   = (attributes & FILE_ATTRIBUTE_READONLY) == 0;
            permissions.executable = true;
            return permissions;
        }

        [[nodiscard]] EntryType ToEntryType(const DWORD attributes) noexcept
        {
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                return EntryType::Symlink;
            if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                return EntryType::Directory;
            return EntryType::File;
        }

        [[nodiscard]] bool IncludeEntry(const DirectoryEntry& entry, const EnumerateOptions& options) noexcept
        {
            switch (entry.type)
            {
                case EntryType::File:
                case EntryType::BlockDevice:
                case EntryType::CharacterDevice:
                case EntryType::Fifo:
                case EntryType::Socket:
                    return options.includeFiles;
                case EntryType::Directory:
                    return options.includeDirectories;
                case EntryType::Symlink:
                    return options.includeSymlinks;
                default:
                    return true;
            }
        }

        [[nodiscard]] bool NeedsMetadataForEnumeration(const EntryType type, const EnumerateOptions& options) noexcept
        {
            if (options.populateInfo)
                return true;
            if (options.followSymlinks && type == EntryType::Symlink)
                return true;
            if (type == EntryType::Unknown)
                return options.recursive || !(options.includeFiles && options.includeDirectories && options.includeSymlinks);
            return false;
        }

        void SortEntries(std::vector<DirectoryEntry>& entries, const DirectorySortOrder sortOrder)
        {
            switch (sortOrder)
            {
                case DirectorySortOrder::LexicalPath:
                    std::sort(entries.begin(), entries.end(), [](const DirectoryEntry& left, const DirectoryEntry& right) {
                        return left.path.View() < right.path.View();
                    });
                    break;
                case DirectorySortOrder::LexicalName:
                    std::sort(entries.begin(), entries.end(), [](const DirectoryEntry& left, const DirectoryEntry& right) {
                        if (left.name.View() != right.name.View())
                            return left.name.View() < right.name.View();
                        return left.path.View() < right.path.View();
                    });
                    break;
                case DirectorySortOrder::Unspecified:
                    break;
            }
        }

        [[nodiscard]] Result<FileInfo> BuildFileInfo(const Path& path, const MetadataOptions& options) noexcept
        {
            const NativePath nativePath = ToNativePath(path);
            if (nativePath.empty())
            {
                FileInfo info;
                info.path = path;
                return Result<FileInfo>(std::move(info));
            }

            const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS |
                                (options.symlinkMode == SymlinkMode::DoNotFollow ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
            HANDLE handle = CreateFileW(
                    nativePath.c_str(),
                    FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    flags,
                    nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                const DWORD error = GetLastError();
                FileInfo    info;
                info.path = path;
                if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_INVALID_NAME)
                {
                    info.exists = false;
                    info.type   = EntryType::Unknown;
                    return Result<FileInfo>(std::move(info));
                }
                return Result<FileInfo>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "CreateFileW failed", path)));
            }

            FileInfo info;
            info.path = path;

            BY_HANDLE_FILE_INFORMATION byHandle {};
            if (!GetFileInformationByHandle(handle, &byHandle))
            {
                const DWORD error = GetLastError();
                CloseHandle(handle);
                return Result<FileInfo>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "GetFileInformationByHandle failed", path)));
            }

            const DWORD attributes      = byHandle.dwFileAttributes;
            info.exists                 = true;
            info.type                   = ToEntryType(attributes);
            info.permissions            = ToPermissions(attributes);
            info.modified               = ToFileTime(byHandle.ftLastWriteTime);
            info.accessed               = ToFileTime(byHandle.ftLastAccessTime);
            info.created                = ToFileTime(byHandle.ftCreationTime);
            info.identity.device        = byHandle.dwVolumeSerialNumber;
            info.identity.inode         = (static_cast<UInt64>(byHandle.nFileIndexHigh) << 32u) | byHandle.nFileIndexLow;
            info.identity.hardLinkCount = byHandle.nNumberOfLinks;
            info.identity.valid         = true;
            info.symlinkTargetExists    = true;
            if (info.type == EntryType::File)
                info.size = (static_cast<UInt64>(byHandle.nFileSizeHigh) << 32u) | byHandle.nFileSizeLow;

            CloseHandle(handle);
            return Result<FileInfo>(std::move(info));
        }

        [[nodiscard]] Result<Path> MakeAbsolutePath(const Path& path, const Path& base) noexcept
        {
            Path input = path;
            if (!base.IsEmpty() && input.IsRelative())
            {
                input = base.Join(path.View());
                input.Normalize();
            }

            const auto nativeInput = ToNativePath(input);
            DWORD      required    = GetFullPathNameW(nativeInput.c_str(), 0, nullptr, nullptr);
            if (required == 0)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetFullPathNameW failed", path)));

            std::wstring buffer(static_cast<std::size_t>(required), L'\0');
            const DWORD  count = GetFullPathNameW(nativeInput.c_str(), required, buffer.data(), nullptr);
            if (count == 0)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetFullPathNameW failed", path)));
            if (!buffer.empty() && buffer.back() == L'\0')
                buffer.pop_back();
            return Result<Path>(FromNativePath(buffer));
        }

        [[nodiscard]] Result<Path> CanonicalizeExistingPath(const Path& path) noexcept
        {
            HANDLE handle = CreateFileW(
                    ToNativePath(path).c_str(),
                    0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS,
                    nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateFileW failed", path)));

            DWORD required = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
            if (required == 0)
            {
                const DWORD error = GetLastError();
                CloseHandle(handle);
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "GetFinalPathNameByHandleW failed", path)));
            }

            std::wstring buffer(static_cast<std::size_t>(required), L'\0');
            if (GetFinalPathNameByHandleW(handle, buffer.data(), required, FILE_NAME_NORMALIZED) == 0)
            {
                const DWORD error = GetLastError();
                CloseHandle(handle);
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "GetFinalPathNameByHandleW failed", path)));
            }
            CloseHandle(handle);

            if (!buffer.empty() && buffer.back() == L'\0')
                buffer.pop_back();
            constexpr std::wstring_view verbatimPrefix = LR"(\\?\)";
            if (buffer.starts_with(verbatimPrefix))
                buffer.erase(0, verbatimPrefix.size());
            return Result<Path>(FromNativePath(buffer));
        }

        [[nodiscard]] Result<Path> NormalizeRelativeHandlePath(const Path& path) noexcept
        {
            Path normalized = path.LexicallyNormal();
            if (normalized.IsAbsolute())
            {
                return Result<Path>(
                        NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidPath, "directory handle path must be relative", path)));
            }

            if (normalized.IsEmpty())
                return Result<Path>(Path {"."});
            if (normalized.StartsWith(Path {".."}))
            {
                return Result<Path>(
                        NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidPath, "directory handle path escapes handle root", path)));
            }

            return Result<Path>(std::move(normalized));
        }

        [[nodiscard]] Path JoinHandlePath(const Path& base, const Path& relativePath)
        {
            if (relativePath.View() == ".")
                return base;
            Path joined = base.Join(relativePath.View());
            joined.Normalize();
            return joined;
        }

        class VectorDirectoryEnumerator final : public IDirectoryEnumerator
        {
        public:
            explicit VectorDirectoryEnumerator(std::vector<DirectoryEntry> entries)
                : m_entries(std::move(entries))
            {
            }

            Result<DirectoryEnumerationNext> Next() noexcept override
            {
                if (m_index >= m_entries.size())
                    return Result<DirectoryEnumerationNext>(DirectoryEnumerationNext {});
                return Result<DirectoryEnumerationNext>(DirectoryEnumerationNext(std::move(m_entries[m_index++])));
            }

        private:
            std::vector<DirectoryEntry> m_entries {};
            std::size_t                 m_index {0};
        };

        class LocalFileHandle final : public IFileHandle
        {
        public:
            static Result<std::unique_ptr<LocalFileHandle>> Open(const Path& path, const FileOpenOptions& options) noexcept
            {
                try
                {
                    auto handle = std::unique_ptr<LocalFileHandle>(new LocalFileHandle());
                    auto result = handle->OpenImpl(path, options);
                    if (!result.has_value())
                    {
                        return Result<std::unique_ptr<LocalFileHandle>>(
                                NGIN::Utilities::Unexpected<IOError>(std::move(result.error())));
                    }
                    return Result<std::unique_ptr<LocalFileHandle>>(std::move(handle));
                } catch (const std::bad_alloc&)
                {
                    return Result<std::unique_ptr<LocalFileHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM}));
                }
            }

            ~LocalFileHandle() override
            {
                Close();
            }

            Result<UIntSize> Read(std::span<NGIN::Byte> destination) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (!m_canRead)
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "file not opened for read", m_path)));
                if (destination.empty())
                    return Result<UIntSize>(UIntSize {0});

                DWORD bytesRead = 0;
                if (!ReadFile(m_handle, destination.data(), static_cast<DWORD>(destination.size()), &bytesRead, nullptr))
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "ReadFile failed", m_path)));
                return Result<UIntSize>(static_cast<UIntSize>(bytesRead));
            }

            Result<UIntSize> Write(std::span<const NGIN::Byte> source) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (!m_canWrite)
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "file not opened for write", m_path)));
                if (source.empty())
                    return Result<UIntSize>(UIntSize {0});

                DWORD bytesWritten = 0;
                if (!WriteFile(m_handle, source.data(), static_cast<DWORD>(source.size()), &bytesWritten, nullptr))
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "WriteFile failed", m_path)));
                return Result<UIntSize>(static_cast<UIntSize>(bytesWritten));
            }

            Result<UIntSize> ReadAt(UInt64 offset, std::span<NGIN::Byte> destination) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (!m_canRead)
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "file not opened for read", m_path)));
                if (destination.empty())
                    return Result<UIntSize>(UIntSize {0});

                OVERLAPPED overlapped {};
                overlapped.Offset     = static_cast<DWORD>(offset & 0xffffffffULL);
                overlapped.OffsetHigh = static_cast<DWORD>((offset >> 32u) & 0xffffffffULL);
                DWORD bytesRead       = 0;
                if (!ReadFile(m_handle, destination.data(), static_cast<DWORD>(destination.size()), &bytesRead, &overlapped))
                {
                    return Result<UIntSize>(
                            NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "ReadFile overlapped failed", m_path)));
                }
                return Result<UIntSize>(static_cast<UIntSize>(bytesRead));
            }

            Result<UIntSize> WriteAt(UInt64 offset, std::span<const NGIN::Byte> source) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (!m_canWrite)
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "file not opened for write", m_path)));
                if (source.empty())
                    return Result<UIntSize>(UIntSize {0});

                OVERLAPPED overlapped {};
                overlapped.Offset     = static_cast<DWORD>(offset & 0xffffffffULL);
                overlapped.OffsetHigh = static_cast<DWORD>((offset >> 32u) & 0xffffffffULL);
                DWORD bytesWritten    = 0;
                if (!WriteFile(m_handle, source.data(), static_cast<DWORD>(source.size()), &bytesWritten, &overlapped))
                {
                    return Result<UIntSize>(
                            NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "WriteFile overlapped failed", m_path)));
                }
                return Result<UIntSize>(static_cast<UIntSize>(bytesWritten));
            }

            ResultVoid Flush() noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (!FlushFileBuffers(m_handle))
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "FlushFileBuffers failed", m_path)));
                return {};
            }

            ResultVoid Seek(Int64 offset, SeekOrigin origin) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                LARGE_INTEGER move {};
                move.QuadPart = offset;
                DWORD method  = FILE_BEGIN;
                if (origin == SeekOrigin::Current)
                    method = FILE_CURRENT;
                else if (origin == SeekOrigin::End)
                    method = FILE_END;

                LARGE_INTEGER ignored {};
                if (!SetFilePointerEx(m_handle, move, &ignored, method))
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "SetFilePointerEx failed", m_path)));
                return {};
            }

            Result<UInt64> Tell() const noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                LARGE_INTEGER zero {};
                LARGE_INTEGER position {};
                if (!SetFilePointerEx(m_handle, zero, &position, FILE_CURRENT))
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "SetFilePointerEx failed", m_path)));
                return Result<UInt64>(static_cast<UInt64>(position.QuadPart));
            }

            Result<UInt64> Size() const noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                LARGE_INTEGER size {};
                if (!GetFileSizeEx(m_handle, &size))
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetFileSizeEx failed", m_path)));
                return Result<UInt64>(static_cast<UInt64>(size.QuadPart));
            }

            ResultVoid SetSize(UInt64 size) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                LARGE_INTEGER position {};
                position.QuadPart = static_cast<LONGLONG>(size);
                if (!SetFilePointerEx(m_handle, position, nullptr, FILE_BEGIN))
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "SetFilePointerEx failed", m_path)));
                if (!SetEndOfFile(m_handle))
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "SetEndOfFile failed", m_path)));
                return {};
            }

            void Close() noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (m_handle != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(m_handle);
                    m_handle = INVALID_HANDLE_VALUE;
                }
            }

            [[nodiscard]] bool IsOpen() const noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                return IsOpenUnlocked();
            }

        private:
            [[nodiscard]] bool IsOpenUnlocked() const noexcept
            {
                return m_handle != INVALID_HANDLE_VALUE;
            }

            ResultVoid OpenImpl(const Path& path, const FileOpenOptions& options)
            {
                m_path     = path;
                m_canRead  = options.access == FileAccess::Read || options.access == FileAccess::ReadWrite;
                m_canWrite = options.access == FileAccess::Write || options.access == FileAccess::ReadWrite || options.access == FileAccess::Append;

                DWORD desiredAccess = 0;
                switch (options.access)
                {
                    case FileAccess::Read:
                        desiredAccess = GENERIC_READ;
                        break;
                    case FileAccess::Write:
                        desiredAccess = GENERIC_WRITE;
                        break;
                    case FileAccess::ReadWrite:
                        desiredAccess = GENERIC_READ | GENERIC_WRITE;
                        break;
                    case FileAccess::Append:
                        desiredAccess = FILE_APPEND_DATA;
                        break;
                }

                DWORD shareMode = 0;
                if ((options.share & FileShare::Read) == FileShare::Read)
                    shareMode |= FILE_SHARE_READ;
                if ((options.share & FileShare::Write) == FileShare::Write)
                    shareMode |= FILE_SHARE_WRITE;
                if ((options.share & FileShare::Delete) == FileShare::Delete)
                    shareMode |= FILE_SHARE_DELETE;

                DWORD creationDisposition = OPEN_EXISTING;
                switch (options.disposition)
                {
                    case FileCreateDisposition::OpenExisting:
                        creationDisposition = OPEN_EXISTING;
                        break;
                    case FileCreateDisposition::CreateAlways:
                        creationDisposition = CREATE_ALWAYS;
                        break;
                    case FileCreateDisposition::CreateNew:
                        creationDisposition = CREATE_NEW;
                        break;
                    case FileCreateDisposition::OpenAlways:
                        creationDisposition = OPEN_ALWAYS;
                        break;
                    case FileCreateDisposition::TruncateExisting:
                        creationDisposition = TRUNCATE_EXISTING;
                        break;
                }

                DWORD flags = FILE_ATTRIBUTE_NORMAL;
                if ((options.flags & FileOpenFlags::WriteThrough) == FileOpenFlags::WriteThrough)
                    flags |= FILE_FLAG_WRITE_THROUGH;
                if ((options.flags & FileOpenFlags::DeleteOnClose) == FileOpenFlags::DeleteOnClose)
                    flags |= FILE_FLAG_DELETE_ON_CLOSE;
                if ((options.flags & FileOpenFlags::Sequential) == FileOpenFlags::Sequential)
                    flags |= FILE_FLAG_SEQUENTIAL_SCAN;
                if ((options.flags & FileOpenFlags::RandomAccess) == FileOpenFlags::RandomAccess)
                    flags |= FILE_FLAG_RANDOM_ACCESS;

                m_handle = CreateFileW(ToNativePath(path).c_str(), desiredAccess, shareMode, nullptr, creationDisposition, flags, nullptr);
                if (m_handle == INVALID_HANDLE_VALUE)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateFileW failed", m_path)));
                return {};
            }

            mutable std::mutex m_mutex {};
            Path               m_path {};
            bool               m_canRead {false};
            bool               m_canWrite {false};
            HANDLE             m_handle {INVALID_HANDLE_VALUE};
        };

        class LocalDirectoryHandle final : public IDirectoryHandle
        {
        public:
            static Result<std::unique_ptr<LocalDirectoryHandle>> Open(const Path& path) noexcept
            {
                auto info = BuildFileInfo(path, {});
                if (!info.has_value())
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(std::move(info.error())));
                }
                if (!info.value().exists)
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotFound, "directory not found", path)));
                }
                if (info.value().type != EntryType::Directory)
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotDirectory, "path is not a directory", path)));
                }

                try
                {
                    auto handle    = std::unique_ptr<LocalDirectoryHandle>(new LocalDirectoryHandle());
                    handle->m_path = path.LexicallyNormal();
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(std::move(handle));
                } catch (const std::bad_alloc&)
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM}));
                }
            }

            Result<bool> Exists(const Path& path) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return Result<bool>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                return m_fileSystem.Exists(JoinHandlePath(m_path, normalized.value()));
            }

            Result<FileInfo> GetInfo(const Path& path, const MetadataOptions& options) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return Result<FileInfo>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                return m_fileSystem.GetInfo(JoinHandlePath(m_path, normalized.value()), options);
            }

            Result<FileHandle> OpenFile(const Path& path, const FileOpenOptions& options) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                {
                    return Result<FileHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                }
                return m_fileSystem.OpenFile(JoinHandlePath(m_path, normalized.value()), options);
            }

            Result<DirectoryHandle> OpenDirectory(const Path& path) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                {
                    return Result<DirectoryHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                }

                auto opened = Open(JoinHandlePath(m_path, normalized.value()));
                if (!opened.has_value())
                {
                    return Result<DirectoryHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(opened.error())));
                }

                return Result<DirectoryHandle>(DirectoryHandle(std::move(opened).value()));
            }

            ResultVoid CreateDirectory(const Path& path, const DirectoryCreateOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));

                const Path resolvedPath = JoinHandlePath(m_path, normalized.value());
                if (options.recursive)
                    return m_fileSystem.CreateDirectories(resolvedPath, options);
                return m_fileSystem.CreateDirectory(resolvedPath, options);
            }

            ResultVoid RemoveFile(const Path& path, const RemoveOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                return m_fileSystem.RemoveFile(JoinHandlePath(m_path, normalized.value()), options);
            }

            ResultVoid RemoveDirectory(const Path& path, const RemoveOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                return m_fileSystem.RemoveDirectory(JoinHandlePath(m_path, normalized.value()), options);
            }

            Result<Path> ReadSymlink(const Path& path) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return Result<Path>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                return m_fileSystem.ReadSymlink(JoinHandlePath(m_path, normalized.value()));
            }

        private:
            Path            m_path {};
            LocalFileSystem m_fileSystem {};
        };

        [[nodiscard]] Result<bool> ExistsNative(const Path& path) noexcept
        {
            const auto attributes = GetFileAttributesW(ToNativePath(path).c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES)
            {
                const DWORD error = GetLastError();
                if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_INVALID_NAME)
                    return Result<bool>(false);
                return Result<bool>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "GetFileAttributesW failed", path)));
            }
            return Result<bool>(true);
        }

        ResultVoid CreateDirectoryNative(const Path& path, const DirectoryCreateOptions& options) noexcept
        try
        {
            if (CreateDirectoryW(ToNativePath(path).c_str(), nullptr) != 0)
                return {};

            const DWORD error = GetLastError();
            if (options.ignoreIfExists && (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS))
            {
                auto existing = BuildFileInfo(path, {});
                if (existing.has_value() && existing.value().exists && existing.value().type == EntryType::Directory)
                    return {};
            }
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "CreateDirectoryW failed", path)));
        } catch (const std::bad_alloc&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
        } catch (const std::length_error&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
        }

        ResultVoid CreateDirectoriesNative(const Path& path, const DirectoryCreateOptions& options) noexcept
        try
        {
            Path normalized = path.LexicallyNormal();
            if (normalized.IsEmpty() || normalized.IsRoot())
                return {};

            auto parent = normalized.Parent();
            if (!parent.IsEmpty() && parent.View() != normalized.View())
            {
                auto parentCreated = CreateDirectoriesNative(parent, options);
                if (!parentCreated.has_value())
                    return parentCreated;
            }

            return CreateDirectoryNative(normalized, options);
        } catch (const std::bad_alloc&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
        } catch (const std::length_error&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
        }

        ResultVoid RemoveFileNative(const Path& path, const RemoveOptions& options) noexcept
        try
        {
            if (DeleteFileW(ToNativePath(path).c_str()) != 0)
                return {};

            const DWORD error = GetLastError();
            if (options.ignoreMissing && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_INVALID_NAME))
                return {};
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "DeleteFileW failed", path)));
        } catch (const std::bad_alloc&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
        } catch (const std::length_error&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
        }

        ResultVoid     RemoveDirectoryNative(const Path& path, const RemoveOptions& options) noexcept;
        Result<UInt64> RemoveAllNative(const Path& path, const RemoveOptions& options) noexcept;

        [[nodiscard]] Result<std::vector<DirectoryEntry>> EnumerateEntries(const Path& path, const EnumerateOptions& options) noexcept
        {
            std::vector<DirectoryEntry> entries;

            const auto collect = [&](const auto& self, const Path& directoryPath) -> ResultVoid {
                std::wstring pattern = ToNativePath(directoryPath);
                if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
                    pattern.push_back(L'\\');
                pattern.push_back(L'*');

                WIN32_FIND_DATAW findData {};
                HANDLE           handle = FindFirstFileW(pattern.c_str(), &findData);
                if (handle == INVALID_HANDLE_VALUE)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "FindFirstFileW failed", directoryPath)));

                do
                {
                    const std::wstring_view nameView {findData.cFileName};
                    if (nameView == L"." || nameView == L"..")
                        continue;

                    const Path childName = FromNativePath(nameView);
                    Path       childPath = directoryPath.Join(childName.View());

                    DirectoryEntry entry;
                    entry.path = childPath;
                    entry.name = childName;
                    entry.type = ToEntryType(findData.dwFileAttributes);

                    if (NeedsMetadataForEnumeration(entry.type, options))
                    {
                        MetadataOptions metadataOptions;
                        metadataOptions.symlinkMode = options.followSymlinks ? SymlinkMode::Follow : SymlinkMode::DoNotFollow;
                        auto infoResult             = BuildFileInfo(childPath, metadataOptions);
                        if (!infoResult.has_value())
                        {
                            const IOError error = std::move(infoResult.error());
                            FindClose(handle);
                            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(error)));
                        }

                        entry.type = infoResult.value().type;
                        if (options.populateInfo)
                            entry.info = std::move(infoResult.value());
                    }

                    if (IncludeEntry(entry, options))
                        entries.push_back(std::move(entry));

                    if (options.recursive && entry.type == EntryType::Directory)
                    {
                        auto childResult = self(self, childPath);
                        if (!childResult.has_value())
                        {
                            const IOError error = std::move(childResult.error());
                            FindClose(handle);
                            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(error)));
                        }
                    }
                } while (FindNextFileW(handle, &findData) != 0);

                const DWORD lastError = GetLastError();
                FindClose(handle);
                if (lastError != ERROR_NO_MORE_FILES)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(lastError, "FindNextFileW failed", directoryPath)));
                return {};
            };

            auto collectResult = collect(collect, path);
            if (!collectResult.has_value())
                return Result<std::vector<DirectoryEntry>>(NGIN::Utilities::Unexpected<IOError>(std::move(collectResult.error())));

            SortEntries(entries, options.sortOrder);

            return Result<std::vector<DirectoryEntry>>(std::move(entries));
        }

        Result<UInt64> RemoveAllNative(const Path& path, const RemoveOptions& options) noexcept
        {
            EnumerateOptions enumerateOptions;
            enumerateOptions.recursive       = true;
            enumerateOptions.includeSymlinks = true;
            enumerateOptions.sortOrder       = DirectorySortOrder::LexicalPath;
            auto entries                     = EnumerateEntries(path, enumerateOptions);
            if (!entries.has_value())
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(entries.error())));

            RemoveOptions removeLeafOptions = options;
            removeLeafOptions.recursive     = false;

            UInt64 removed = 0;
            auto&  values  = entries.value();
            for (auto it = values.rbegin(); it != values.rend(); ++it)
            {
                auto entryInfo = BuildFileInfo(it->path, {});
                if (!entryInfo.has_value())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(entryInfo.error())));

                ResultVoid result;
                if (entryInfo.value().type == EntryType::Directory)
                    result = RemoveDirectoryNative(it->path, removeLeafOptions);
                else
                    result = RemoveFileNative(it->path, options);
                if (!result.has_value())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(result.error())));
                ++removed;
            }

            auto rootInfo = BuildFileInfo(path, {});
            if (!rootInfo.has_value())
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(rootInfo.error())));
            if (!rootInfo.value().exists)
            {
                if (options.ignoreMissing)
                    return Result<UInt64>(UInt64 {0});
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotFound, "path not found", path)));
            }

            ResultVoid removeRoot;
            if (rootInfo.value().type == EntryType::Directory)
                removeRoot = RemoveDirectoryNative(path, removeLeafOptions);
            else
                removeRoot = RemoveFileNative(path, options);
            if (!removeRoot.has_value())
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(removeRoot.error())));

            return Result<UInt64>(removed + 1);
        }

        ResultVoid RemoveDirectoryNative(const Path& path, const RemoveOptions& options) noexcept
        {
            if (options.recursive)
            {
                auto removed = RemoveAllNative(path, options);
                if (!removed.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(removed.error())));
                return {};
            }

            if (RemoveDirectoryW(ToNativePath(path).c_str()) != 0)
                return {};
            const DWORD error = GetLastError();
            if (options.ignoreMissing && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_INVALID_NAME))
                return {};
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "RemoveDirectoryW failed", path)));
        }

        ResultVoid CopyPathNative(
                const Path&                from,
                const Path&                to,
                const CopyOptions&         options,
                std::vector<FileIdentity>& activeDirectories) noexcept
        {
            auto sourceInfo = BuildFileInfo(from, MetadataOptions {.symlinkMode = SymlinkMode::DoNotFollow});
            if (!sourceInfo.has_value())
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(sourceInfo.error())));
            if (!sourceInfo.value().exists)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotFound, "source not found", from, to)));

            const bool sourceIsSymlink = sourceInfo.value().type == EntryType::Symlink;
            if (sourceIsSymlink && options.symlinks == CopySymlinkMode::Reject)
            {
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                        MakeError(IOErrorCode::NotSupported, "copy rejected a symbolic link", from, to)));
            }

            if (sourceIsSymlink && options.symlinks == CopySymlinkMode::Preserve)
            {
                auto existing = BuildFileInfo(to, MetadataOptions {.symlinkMode = SymlinkMode::DoNotFollow});
                if (!existing.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(existing.error())));
                if (existing.value().exists)
                {
                    if (!options.overwriteExisting)
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::AlreadyExists, "destination exists", to, from)));
                    auto removed = RemoveAllNative(to, RemoveOptions {.recursive = true, .ignoreMissing = true});
                    if (!removed.has_value())
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(removed.error())));
                }

                auto target = ReadReparseTarget(from);
                if (!target.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(target.error())));
                const DWORD attributes = GetFileAttributesW(ToNativePath(from).c_str());
                DWORD       flags      = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                                                 ? SYMBOLIC_LINK_FLAG_DIRECTORY
                                                 : 0;
#if defined(SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
                flags |= SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
#endif
                if (CreateSymbolicLinkW(ToNativePath(to).c_str(), ToNativePath(target.value()).c_str(), flags) != 0)
                    return {};
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "symbolic-link copy failed", to, from)));
            }

            if (sourceIsSymlink)
            {
                sourceInfo = BuildFileInfo(from, MetadataOptions {.symlinkMode = SymlinkMode::Follow});
                if (!sourceInfo.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(sourceInfo.error())));
                if (!sourceInfo.value().exists || sourceInfo.value().type == EntryType::Symlink)
                {
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                            MakeError(IOErrorCode::NotFound, "symbolic-link target does not exist", from, to)));
                }
            }

            if (sourceInfo.value().type == EntryType::Directory)
            {
                if (!options.recursive)
                {
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                            MakeError(IOErrorCode::NotSupported, "directory copy requires recursive option", from, to)));
                }

                if (sourceInfo.value().identity.valid)
                {
                    const auto duplicate = std::find_if(activeDirectories.begin(), activeDirectories.end(), [&](const FileIdentity& identity) {
                        return identity.device == sourceInfo.value().identity.device && identity.inode == sourceInfo.value().identity.inode;
                    });
                    if (duplicate != activeDirectories.end())
                    {
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                                MakeError(IOErrorCode::InvalidPath, "symbolic-link cycle detected during copy", from, to)));
                    }
                    activeDirectories.push_back(sourceInfo.value().identity);
                }

                auto destinationInfo = BuildFileInfo(to, MetadataOptions {.symlinkMode = SymlinkMode::DoNotFollow});
                if (!destinationInfo.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(destinationInfo.error())));
                bool createdDestination = false;
                if (destinationInfo.value().exists && destinationInfo.value().type != EntryType::Directory)
                {
                    if (!options.overwriteExisting)
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::AlreadyExists, "destination exists", to, from)));
                    auto removed = RemoveAllNative(to, RemoveOptions {.recursive = true, .ignoreMissing = true});
                    if (!removed.has_value())
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(removed.error())));
                    destinationInfo.value().exists = false;
                }
                if (!destinationInfo.value().exists)
                {
                    auto created = CreateDirectoryNative(to, DirectoryCreateOptions {.recursive = false, .ignoreIfExists = false});
                    if (!created.has_value())
                        return created;
                    createdDestination = true;
                }

                auto entries = EnumerateEntries(
                        from,
                        EnumerateOptions {
                                .recursive          = false,
                                .includeFiles       = true,
                                .includeDirectories = true,
                                .includeSymlinks    = true,
                        });
                if (entries.has_value())
                {
                    for (const auto& entry: entries.value())
                    {
                        auto copied = CopyPathNative(entry.path, to.Join(entry.name.View()), options, activeDirectories);
                        if (!copied.has_value())
                        {
                            entries = Result<std::vector<DirectoryEntry>>(
                                    NGIN::Utilities::Unexpected<IOError>(std::move(copied.error())));
                            break;
                        }
                    }
                }

                if (sourceInfo.value().identity.valid)
                    activeDirectories.pop_back();
                if (!entries.has_value())
                {
                    const IOError error = std::move(entries.error());
                    if (createdDestination && options.cleanupOnFailure)
                        (void) RemoveAllNative(to, RemoveOptions {.recursive = true, .ignoreMissing = true});
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(error)));
                }

                if (options.preservePermissions)
                {
                    const DWORD sourceAttributes = GetFileAttributesW(ToNativePath(from).c_str());
                    if (sourceAttributes != INVALID_FILE_ATTRIBUTES)
                    {
                        constexpr DWORD CopiedAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                                           FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
                                                           FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
                        (void) SetFileAttributesW(ToNativePath(to).c_str(), sourceAttributes & CopiedAttributes);
                    }
                }
                return {};
            }

            if (sourceInfo.value().type != EntryType::File)
            {
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                        MakeError(IOErrorCode::NotSupported, "copy is unsupported for this entry type", from, to)));
            }

            auto destinationInfo = BuildFileInfo(to, MetadataOptions {.symlinkMode = SymlinkMode::DoNotFollow});
            if (!destinationInfo.has_value())
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(destinationInfo.error())));
            const bool destinationExisted = destinationInfo.value().exists;
            const BOOL failIfExists       = options.overwriteExisting ? FALSE : TRUE;
            if (CopyFileW(ToNativePath(from).c_str(), ToNativePath(to).c_str(), failIfExists) != 0)
            {
                if (!options.preservePermissions)
                {
                    DWORD attributes = GetFileAttributesW(ToNativePath(to).c_str());
                    if (attributes != INVALID_FILE_ATTRIBUTES)
                        (void) SetFileAttributesW(ToNativePath(to).c_str(),
                                                  attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
                }
                return {};
            }

            const DWORD error = GetLastError();
            if (!destinationExisted && options.cleanupOnFailure)
                (void) DeleteFileW(ToNativePath(to).c_str());
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "CopyFileW failed", from, to)));
        }
    }// namespace

    FileSystemCapabilities LocalFileSystem::GetCapabilities() const noexcept
    {
        FileSystemCapabilities capabilities;
        capabilities.symlinks              = true;
        capabilities.hardLinks             = true;
        capabilities.memoryMappedFiles     = true;
        capabilities.nanosecondTimestamps  = true;
        capabilities.metadataNoFollow      = true;
        capabilities.atomicRenameNoReplace = true;
        capabilities.atomicReplace         = true;
        capabilities.durableReplace        = false;
        return capabilities;
    }

    Result<bool> LocalFileSystem::Exists(const Path& path) noexcept
    {
        return ExistsNative(path);
    }

    Result<FileInfo> LocalFileSystem::GetInfo(const Path& path, const MetadataOptions& options) noexcept
    {
        return BuildFileInfo(path, options);
    }

    Result<Path> LocalFileSystem::Absolute(const Path& path, const Path& base) noexcept
    {
        return MakeAbsolutePath(path, base);
    }

    Result<Path> LocalFileSystem::Canonical(const Path& path) noexcept
    {
        return CanonicalizeExistingPath(path);
    }

    Result<Path> LocalFileSystem::WeaklyCanonical(const Path& path) noexcept
    {
        auto canonical = CanonicalizeExistingPath(path);
        if (canonical.has_value())
            return canonical;
        return MakeAbsolutePath(path, {});
    }

    Result<bool> LocalFileSystem::SameFile(const Path& lhs, const Path& rhs) noexcept
    {
        auto lhsInfo = BuildFileInfo(lhs, MetadataOptions {.symlinkMode = SymlinkMode::Follow});
        if (!lhsInfo.has_value())
            return Result<bool>(NGIN::Utilities::Unexpected<IOError>(std::move(lhsInfo.error())));

        auto rhsInfo = BuildFileInfo(rhs, MetadataOptions {.symlinkMode = SymlinkMode::Follow});
        if (!rhsInfo.has_value())
            return Result<bool>(NGIN::Utilities::Unexpected<IOError>(std::move(rhsInfo.error())));

        if (!lhsInfo.value().exists || !rhsInfo.value().exists)
            return Result<bool>(false);
        if (!lhsInfo.value().identity.valid || !rhsInfo.value().identity.valid)
            return Result<bool>(false);

        return Result<bool>(
                lhsInfo.value().identity.device == rhsInfo.value().identity.device &&
                lhsInfo.value().identity.inode == rhsInfo.value().identity.inode);
    }

    Result<Path> LocalFileSystem::ReadSymlink(const Path& path) noexcept
    {
        return ReadReparseTarget(path);
    }

    ResultVoid LocalFileSystem::CreateDirectory(const Path& path, const DirectoryCreateOptions& options) noexcept
    {
        return CreateDirectoryNative(path, options);
    }

    ResultVoid LocalFileSystem::CreateDirectories(const Path& path, const DirectoryCreateOptions& options) noexcept
    {
        return CreateDirectoriesNative(path, options);
    }

    ResultVoid LocalFileSystem::CreateSymlink(const Path& target, const Path& linkPath) noexcept
    {
        DWORD flags      = 0;
        auto  targetInfo = BuildFileInfo(target, MetadataOptions {});
        if (targetInfo.has_value() && targetInfo.value().exists && targetInfo.value().type == EntryType::Directory)
            flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
#if defined(SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
        flags |= SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
#endif
        if (CreateSymbolicLinkW(ToNativePath(linkPath).c_str(), ToNativePath(target).c_str(), flags) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateSymbolicLinkW failed", linkPath, target)));
    }

    ResultVoid LocalFileSystem::CreateHardLink(const Path& target, const Path& linkPath) noexcept
    {
        if (CreateHardLinkW(ToNativePath(linkPath).c_str(), ToNativePath(target).c_str(), nullptr) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateHardLinkW failed", linkPath, target)));
    }

    ResultVoid LocalFileSystem::SetPermissions(const Path& path, const FilePermissions& permissions, const SymlinkMode) noexcept
    {
        DWORD attributes = GetFileAttributesW(ToNativePath(path).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetFileAttributesW failed", path)));

        if (permissions.writable)
            attributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
        else
            attributes |= FILE_ATTRIBUTE_READONLY;

        if (SetFileAttributesW(ToNativePath(path).c_str(), attributes) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "SetFileAttributesW failed", path)));
    }

    ResultVoid LocalFileSystem::RemoveFile(const Path& path, const RemoveOptions& options) noexcept
    {
        return RemoveFileNative(path, options);
    }

    ResultVoid LocalFileSystem::RemoveDirectory(const Path& path, const RemoveOptions& options) noexcept
    {
        return RemoveDirectoryNative(path, options);
    }

    Result<UInt64> LocalFileSystem::RemoveAll(const Path& path, const RemoveOptions& options) noexcept
    {
        return RemoveAllNative(path, options);
    }

    ResultVoid LocalFileSystem::Rename(const Path& from, const Path& to) noexcept
    try
    {
        if (MoveFileExW(ToNativePath(from).c_str(), ToNativePath(to).c_str(), MOVEFILE_REPLACE_EXISTING) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "MoveFileExW failed", from, to)));
    } catch (const std::bad_alloc&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
    } catch (const std::length_error&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
    }

    ResultVoid LocalFileSystem::RenameNoReplace(const Path& from, const Path& to) noexcept
    {
        if (MoveFileExW(ToNativePath(from).c_str(), ToNativePath(to).c_str(), 0) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "MoveFileExW no-replace failed", from, to)));
    }

    ResultVoid LocalFileSystem::ReplaceFile(
            const Path& source, const Path& destination, const ReplaceOptions& options) noexcept
    try
    {
        if (options.flushParentDirectory)
        {
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(
                    IOErrorCode::Unsupported,
                    "durable parent-directory replacement is unsupported on Windows",
                    source,
                    destination)));
        }

        if (options.flushSource)
        {
            const HANDLE sourceHandle = CreateFileW(
                    ToNativePath(source).c_str(),
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr);
            if (sourceHandle == INVALID_HANDLE_VALUE)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "open source for flush failed", source)));
            if (!FlushFileBuffers(sourceHandle))
            {
                const DWORD error = GetLastError();
                CloseHandle(sourceHandle);
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "FlushFileBuffers failed", source)));
            }
            CloseHandle(sourceHandle);
        }

        if (MoveFileExW(ToNativePath(source).c_str(), ToNativePath(destination).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "MoveFileExW replace failed", source, destination)));
    } catch (const std::bad_alloc&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
    } catch (const std::length_error&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
    }

    ResultVoid LocalFileSystem::CopyFile(const Path& from, const Path& to, const CopyOptions& options) noexcept
    {
        std::vector<FileIdentity> activeDirectories;
        return CopyPathNative(from, to, options, activeDirectories);
    }

    Result<FileHandle> LocalFileSystem::OpenFile(const Path& path, const FileOpenOptions& options) noexcept
    {
        auto opened = LocalFileHandle::Open(path, options);
        if (!opened.has_value())
            return Result<FileHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(opened.error())));
        return Result<FileHandle>(FileHandle(std::move(opened).value()));
    }

    Result<DirectoryHandle> LocalFileSystem::OpenDirectory(const Path& path) noexcept
    {
        auto opened = LocalDirectoryHandle::Open(path);
        if (!opened.has_value())
            return Result<DirectoryHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(opened.error())));
        return Result<DirectoryHandle>(DirectoryHandle(std::move(opened).value()));
    }

    Result<DirectoryEnumerator> LocalFileSystem::Enumerate(const Path& path, const EnumerateOptions& options) noexcept
    {
        auto entries = EnumerateEntries(path, options);
        if (!entries.has_value())
            return Result<DirectoryEnumerator>(NGIN::Utilities::Unexpected<IOError>(std::move(entries.error())));

        try
        {
            return Result<DirectoryEnumerator>(DirectoryEnumerator(std::unique_ptr<IDirectoryEnumerator>(new VectorDirectoryEnumerator(std::move(entries.value())))));
        } catch (const std::bad_alloc&)
        {
            return Result<DirectoryEnumerator>(
                    NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM}));
        }
    }

    Result<Path> LocalFileSystem::CurrentWorkingDirectory() noexcept
    {
        DWORD required = GetCurrentDirectoryW(0, nullptr);
        if (required == 0)
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetCurrentDirectoryW failed")));

        std::wstring buffer(static_cast<std::size_t>(required), L'\0');
        const DWORD  count = GetCurrentDirectoryW(required, buffer.data());
        if (count == 0)
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetCurrentDirectoryW failed")));
        if (!buffer.empty() && buffer.back() == L'\0')
            buffer.pop_back();
        return Result<Path>(FromNativePath(buffer));
    }

    ResultVoid LocalFileSystem::SetCurrentWorkingDirectory(const Path& path) noexcept
    {
        if (SetCurrentDirectoryW(ToNativePath(path).c_str()) != 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "SetCurrentDirectoryW failed", path)));
    }

    Result<Path> LocalFileSystem::TempDirectory() noexcept
    {
        std::wstring buffer(MAX_PATH, L'\0');
        const DWORD  count = GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
        if (count == 0 || count > buffer.size())
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetTempPathW failed")));
        buffer.resize(count);
        if (!buffer.empty() && (buffer.back() == L'\\' || buffer.back() == L'/'))
            buffer.pop_back();
        return Result<Path>(FromNativePath(buffer));
    }

    Result<Path> LocalFileSystem::CreateTempDirectory(const Path& directory, std::string_view prefix) noexcept
    {
        Path baseDirectory = directory;
        if (baseDirectory.IsEmpty())
        {
            auto tempDirectory = TempDirectory();
            if (!tempDirectory.has_value())
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(std::move(tempDirectory.error())));
            baseDirectory = std::move(tempDirectory.value());
        }

        for (unsigned int attempt = 0; attempt < 128; ++attempt)
        {
            const auto candidate =
                    baseDirectory.Join(std::string(prefix) + "_" + std::to_string(GetTickCount64()) + "_" + std::to_string(attempt));
            if (CreateDirectoryW(ToNativePath(candidate).c_str(), nullptr) != 0)
                return Result<Path>(candidate);

            const DWORD error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "CreateDirectoryW temp failed", candidate)));
        }

        return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::Busy, "unable to allocate unique temp directory", baseDirectory)));
    }

    Result<Path> LocalFileSystem::CreateTempFile(const Path& directory, std::string_view prefix) noexcept
    {
        Path baseDirectory = directory;
        if (baseDirectory.IsEmpty())
        {
            auto tempDirectory = TempDirectory();
            if (!tempDirectory.has_value())
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(std::move(tempDirectory.error())));
            baseDirectory = std::move(tempDirectory.value());
        }

        wchar_t    tempBuffer[MAX_PATH] {};
        const auto baseNative = ToNativePath(baseDirectory);
        if (GetTempFileNameW(baseNative.c_str(), std::wstring(prefix.begin(), prefix.end()).c_str(), 0, tempBuffer) == 0)
        {
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetTempFileNameW failed", baseDirectory)));
        }
        return Result<Path>(FromNativePath(std::wstring_view(tempBuffer)));
    }

    Result<SpaceInfo> LocalFileSystem::GetSpaceInfo(const Path& path) noexcept
    {
        ULARGE_INTEGER available {};
        ULARGE_INTEGER capacity {};
        ULARGE_INTEGER free {};
        if (GetDiskFreeSpaceExW(ToNativePath(path).c_str(), &available, &capacity, &free) == 0)
        {
            return Result<SpaceInfo>(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "GetDiskFreeSpaceExW failed", path)));
        }

        SpaceInfo info;
        info.available = available.QuadPart;
        info.capacity  = capacity.QuadPart;
        info.free      = free.QuadPart;
        return Result<SpaceInfo>(info);
    }

    namespace
    {
        struct OpenedAsyncWindowsFile final
        {
            OpenedAsyncWindowsFile() = default;
            OpenedAsyncWindowsFile(OpenedAsyncWindowsFile&& other) noexcept
                : path(std::move(other.path)), canRead(other.canRead), canWrite(other.canWrite),
                  appendMode(other.appendMode), cursor(other.cursor)
            {
                handle = std::exchange(other.handle, INVALID_HANDLE_VALUE);
            }
            OpenedAsyncWindowsFile& operator=(OpenedAsyncWindowsFile&& other) noexcept
            {
                if (this != &other)
                {
                    path = std::move(other.path);
                    if (handle != INVALID_HANDLE_VALUE)
                        (void) CloseHandle(handle);
                    handle     = std::exchange(other.handle, INVALID_HANDLE_VALUE);
                    canRead    = other.canRead;
                    canWrite   = other.canWrite;
                    appendMode = other.appendMode;
                    cursor     = other.cursor;
                }
                return *this;
            }
            OpenedAsyncWindowsFile(const OpenedAsyncWindowsFile&)            = delete;
            OpenedAsyncWindowsFile& operator=(const OpenedAsyncWindowsFile&) = delete;
            ~OpenedAsyncWindowsFile()
            {
                if (handle != INVALID_HANDLE_VALUE)
                    (void) CloseHandle(handle);
            }

            HANDLE handle {INVALID_HANDLE_VALUE};
            Path   path {};
            bool   canRead {false};
            bool   canWrite {false};
            bool   appendMode {false};
            UInt64 cursor {0};
        };

        struct LocalAsyncFileState final
        {
            explicit LocalAsyncFileState(std::shared_ptr<detail::FileSystemDriver> owner) noexcept
                : driver(std::move(owner)), operations(*driver) {}
            ~LocalAsyncFileState()
            {
                if (handle != INVALID_HANDLE_VALUE)
                    (void) CloseHandle(handle);
            }

            bool NativeIsOpen() const noexcept
            {
                std::lock_guard lock(mutex);
                return handle != INVALID_HANDLE_VALUE;
            }
            std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver {};
            detail::FileOperationGate                           operations;
            detail::NativeCompletionBinding                     completionBinding;
            HANDLE                                              handle {INVALID_HANDLE_VALUE};
            Path                                                path {};
            bool                                                canRead {false};
            bool                                                canWrite {false};
            bool                                                appendMode {false};
            UInt64                                              cursor {0};
            mutable std::mutex                                  mutex {};
        };

        struct LocalAsyncDirectoryState final
        {
            std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver {};
            std::unique_ptr<LocalDirectoryHandle>               handle {};
            Path                                                path {};
        };

        extern const AsyncDirectoryHandle::Operations LocalAsyncDirectoryOperations;

        [[nodiscard]] Result<OpenedAsyncWindowsFile> OpenAsyncWindowsFile(const Path& path, const FileOpenOptions& options) noexcept
        {
            OpenedAsyncWindowsFile opened;
            opened.path       = path;
            opened.canRead    = options.access == FileAccess::Read || options.access == FileAccess::ReadWrite;
            opened.canWrite   = options.access == FileAccess::Write || options.access == FileAccess::ReadWrite || options.access == FileAccess::Append;
            opened.appendMode = options.access == FileAccess::Append;

            DWORD desiredAccess = 0;
            switch (options.access)
            {
                case FileAccess::Read:
                    desiredAccess = GENERIC_READ;
                    break;
                case FileAccess::Write:
                    desiredAccess = GENERIC_WRITE;
                    break;
                case FileAccess::ReadWrite:
                    desiredAccess = GENERIC_READ | GENERIC_WRITE;
                    break;
                case FileAccess::Append:
                    desiredAccess = FILE_APPEND_DATA;
                    break;
            }

            DWORD shareMode = 0;
            if ((options.share & FileShare::Read) == FileShare::Read)
                shareMode |= FILE_SHARE_READ;
            if ((options.share & FileShare::Write) == FileShare::Write)
                shareMode |= FILE_SHARE_WRITE;
            if ((options.share & FileShare::Delete) == FileShare::Delete)
                shareMode |= FILE_SHARE_DELETE;

            DWORD creationDisposition = OPEN_EXISTING;
            switch (options.disposition)
            {
                case FileCreateDisposition::OpenExisting:
                    creationDisposition = OPEN_EXISTING;
                    break;
                case FileCreateDisposition::CreateAlways:
                    creationDisposition = CREATE_ALWAYS;
                    break;
                case FileCreateDisposition::CreateNew:
                    creationDisposition = CREATE_NEW;
                    break;
                case FileCreateDisposition::OpenAlways:
                    creationDisposition = OPEN_ALWAYS;
                    break;
                case FileCreateDisposition::TruncateExisting:
                    creationDisposition = TRUNCATE_EXISTING;
                    break;
            }

            DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED;
            if ((options.flags & FileOpenFlags::WriteThrough) == FileOpenFlags::WriteThrough)
                flags |= FILE_FLAG_WRITE_THROUGH;
            if ((options.flags & FileOpenFlags::DeleteOnClose) == FileOpenFlags::DeleteOnClose)
                flags |= FILE_FLAG_DELETE_ON_CLOSE;
            if ((options.flags & FileOpenFlags::Sequential) == FileOpenFlags::Sequential)
                flags |= FILE_FLAG_SEQUENTIAL_SCAN;
            if ((options.flags & FileOpenFlags::RandomAccess) == FileOpenFlags::RandomAccess)
                flags |= FILE_FLAG_RANDOM_ACCESS;

            opened.handle = CreateFileW(ToNativePath(path).c_str(), desiredAccess, shareMode, nullptr, creationDisposition, flags, nullptr);
            if (opened.handle == INVALID_HANDLE_VALUE)
            {
                return Result<OpenedAsyncWindowsFile>(
                        NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateFileW failed", path)));
            }

            if (opened.appendMode)
            {
                LARGE_INTEGER size {};
                if (GetFileSizeEx(opened.handle, &size))
                {
                    opened.cursor = static_cast<UInt64>(size.QuadPart);
                }
            }
            return Result<OpenedAsyncWindowsFile>(std::move(opened));
        }

        [[nodiscard]] UInt64 SequentialOffset(LocalAsyncFileState& state, bool writing) noexcept
        {
            // The position admission owns the cursor until backend completion.
            if (writing && state.appendMode)
            {
                LARGE_INTEGER size {};
                if (GetFileSizeEx(state.handle, &size))
                    return static_cast<UInt64>(size.QuadPart);
            }
            return state.cursor;
        }

        [[nodiscard]] Result<UIntSize> LocalAsyncFileReadAtSync(
                LocalAsyncFileState& state, const UInt64 offset, std::span<NGIN::Byte> destination) noexcept
        {
            if (state.handle == INVALID_HANDLE_VALUE)
                return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", state.path)));
            if (!state.canRead)
                return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "file not opened for read", state.path)));
            if (destination.empty())
                return Result<UIntSize>(UIntSize {0});

            OVERLAPPED overlapped {};
            overlapped.Offset     = static_cast<DWORD>(offset & 0xffffffffULL);
            overlapped.OffsetHigh = static_cast<DWORD>((offset >> 32u) & 0xffffffffULL);
            overlapped.hEvent     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!overlapped.hEvent)
                return NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateEventW failed", state.path));

            DWORD transferred = 0;
            DWORD error       = ERROR_SUCCESS;
            if (!ReadFile(state.handle, destination.data(), static_cast<DWORD>(destination.size()), nullptr, &overlapped))
                error = GetLastError();
            if (error == ERROR_SUCCESS || error == ERROR_IO_PENDING)
                error = GetOverlappedResult(state.handle, &overlapped, &transferred, TRUE) ? ERROR_SUCCESS : GetLastError();
            CloseHandle(overlapped.hEvent);
            if (error == ERROR_HANDLE_EOF)
                return UIntSize {0};
            if (error != ERROR_SUCCESS)
                return NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "ReadFile overlapped failed", state.path));
            return static_cast<UIntSize>(transferred);
        }

        [[nodiscard]] Result<UIntSize> LocalAsyncFileWriteAtSync(
                LocalAsyncFileState& state, const UInt64 offset, std::span<const NGIN::Byte> source) noexcept
        {
            if (state.handle == INVALID_HANDLE_VALUE)
                return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", state.path)));
            if (!state.canWrite)
                return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "file not opened for write", state.path)));
            if (source.empty())
                return Result<UIntSize>(UIntSize {0});

            OVERLAPPED overlapped {};
            overlapped.Offset     = static_cast<DWORD>(offset & 0xffffffffULL);
            overlapped.OffsetHigh = static_cast<DWORD>((offset >> 32u) & 0xffffffffULL);
            overlapped.hEvent     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!overlapped.hEvent)
                return NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "CreateEventW failed", state.path));

            DWORD transferred = 0;
            DWORD error       = ERROR_SUCCESS;
            if (!WriteFile(state.handle, source.data(), static_cast<DWORD>(source.size()), nullptr, &overlapped))
                error = GetLastError();
            if (error == ERROR_SUCCESS || error == ERROR_IO_PENDING)
                error = GetOverlappedResult(state.handle, &overlapped, &transferred, TRUE) ? ERROR_SUCCESS : GetLastError();
            CloseHandle(overlapped.hEvent);
            if (error != ERROR_SUCCESS)
                return NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(error, "WriteFile overlapped failed", state.path));
            return static_cast<UIntSize>(transferred);
        }

        [[nodiscard]] Result<UIntSize> LocalAsyncFileReadSync(LocalAsyncFileState& state, std::span<NGIN::Byte> destination) noexcept
        {
            const UInt64 offset = SequentialOffset(state, false);
            auto         result = LocalAsyncFileReadAtSync(state, offset, destination);
            if (result)
                state.cursor = offset + result.value();
            return result;
        }

        [[nodiscard]] Result<UIntSize> LocalAsyncFileWriteSync(LocalAsyncFileState& state, std::span<const NGIN::Byte> source) noexcept
        {
            const UInt64 offset = SequentialOffset(state, true);
            auto         result = LocalAsyncFileWriteAtSync(state, offset, source);
            if (result)
                state.cursor = offset + result.value();
            return result;
        }

        [[nodiscard]] ResultVoid LocalAsyncFileFlushSync(LocalAsyncFileState& state) noexcept
        {
            if (state.handle == INVALID_HANDLE_VALUE)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", state.path)));
            if (!FlushFileBuffers(state.handle))
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeWindowsError(GetLastError(), "FlushFileBuffers failed", state.path)));
            return {};
        }

        [[nodiscard]] ResultVoid LocalAsyncFileCloseSync(LocalAsyncFileState& state) noexcept
        {
            std::lock_guard<std::mutex> guard(state.mutex);
            if (state.handle != INVALID_HANDLE_VALUE)
            {
                ::CloseHandle(state.handle);
                state.handle = INVALID_HANDLE_VALUE;
            }
            return {};
        }

        using NativeWindowsFileCompletion = detail::NativeOperationCompletion;

        [[nodiscard]] auto SubmitNativeWindowsFile(detail::FileSystemDriver&  driver,
                                                   detail::NativeFileBackend& backend, NGIN::Async::TaskContext& ctx,
                                                   detail::NativeFileRequest request)
        {
            return detail::NativeFileAwaiter(driver, backend, ctx, std::move(request));
        }

        AsyncTask<UIntSize> LocalAsyncFileRead(
                const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx, std::span<NGIN::Byte> destination)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Position);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return 0;
            }
            if (auto valid = detail::ValidateFileTransfer(state->path, state->canRead, false, state->appendMode, destination.size()); !valid)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(valid).error());
            if (auto* backend = detail::GetNativeFileBackend(*state->driver); backend != nullptr)
            {
                const auto offset     = SequentialOffset(*state, false);
                auto       completion = co_await SubmitNativeWindowsFile(
                        *state->driver, *backend,
                        ctx,
                        detail::NativeFileRequest {
                                .kind              = detail::NativeFileOperationKind::Read,
                                .handleValue       = reinterpret_cast<std::uintptr_t>(state->handle),
                                .completionBinding = &state->completionBinding,
                                .offset            = offset,
                                .buffer            = destination.data(),
                                .size              = static_cast<UInt32>(destination.size()),
                        });
                // Cancellation can win delivery after a successful OS transfer.
                if (completion.submitted && completion.systemCode == 0 &&
                    completion.status != NativeWindowsFileCompletion::Status::Fault)
                    state->cursor = offset + static_cast<UInt64>(completion.value);
                if (completion.status == NativeWindowsFileCompletion::Status::Canceled)
                {
                    co_await NGIN::Async::Stopped(completion.stopReason);
                    co_return 0;
                }
                if (completion.status == NativeWindowsFileCompletion::Status::Fault)
                {
                    co_await NGIN::Async::Faulted(completion.fault);
                    co_return 0;
                }
                if (completion.systemCode == ERROR_HANDLE_EOF)
                {
                    co_return UIntSize {0};
                }
                if (completion.systemCode != 0)
                {
                    co_return NGIN::Utilities::Unexpected<IOError>(
                            MakeWindowsError(static_cast<DWORD>(completion.systemCode), "ReadFile overlapped failed", state->path));
                }
                co_return static_cast<UIntSize>(completion.value);
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, destination]() mutable noexcept {
                return LocalAsyncFileReadSync(*state, destination);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return 0;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return 0;
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        AsyncTask<UIntSize> LocalAsyncFileWrite(
                const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx, std::span<const NGIN::Byte> source)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Position);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return 0;
            }
            if (auto valid = detail::ValidateFileTransfer(state->path, state->canWrite, true, state->appendMode, source.size()); !valid)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(valid).error());
            if (auto* backend = detail::GetNativeFileBackend(*state->driver); backend != nullptr)
            {
                const auto offset     = SequentialOffset(*state, true);
                auto       completion = co_await SubmitNativeWindowsFile(
                        *state->driver, *backend,
                        ctx,
                        detail::NativeFileRequest {
                                .kind              = detail::NativeFileOperationKind::Write,
                                .handleValue       = reinterpret_cast<std::uintptr_t>(state->handle),
                                .completionBinding = &state->completionBinding,
                                .offset            = offset,
                                .buffer            = const_cast<NGIN::Byte*>(source.data()),
                                .size              = static_cast<UInt32>(source.size()),
                        });
                // Cancellation can win delivery after a successful OS transfer.
                if (completion.submitted && completion.systemCode == 0 &&
                    completion.status != NativeWindowsFileCompletion::Status::Fault)
                    state->cursor = offset + static_cast<UInt64>(completion.value);
                if (completion.status == NativeWindowsFileCompletion::Status::Canceled)
                {
                    co_await NGIN::Async::Stopped(completion.stopReason);
                    co_return 0;
                }
                if (completion.status == NativeWindowsFileCompletion::Status::Fault)
                {
                    co_await NGIN::Async::Faulted(completion.fault);
                    co_return 0;
                }
                if (completion.systemCode != 0)
                {
                    co_return NGIN::Utilities::Unexpected<IOError>(
                            MakeWindowsError(static_cast<DWORD>(completion.systemCode), "WriteFile overlapped failed", state->path));
                }
                co_return static_cast<UIntSize>(completion.value);
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, source]() mutable noexcept {
                return LocalAsyncFileWriteSync(*state, source);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return 0;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return 0;
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        AsyncTask<UIntSize> LocalAsyncFileReadAt(const std::shared_ptr<void>& rawState,
                                                 NGIN::Async::TaskContext&    ctx,
                                                 UInt64                       offset,
                                                 std::span<NGIN::Byte>        destination)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Independent);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return 0;
            }
            if (auto valid = detail::ValidateFileTransfer(state->path, state->canRead, false, state->appendMode, destination.size(), offset); !valid)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(valid).error());
            if (auto* backend = detail::GetNativeFileBackend(*state->driver); backend != nullptr)
            {
                auto completion = co_await SubmitNativeWindowsFile(
                        *state->driver, *backend,
                        ctx,
                        detail::NativeFileRequest {
                                .kind              = detail::NativeFileOperationKind::Read,
                                .handleValue       = reinterpret_cast<std::uintptr_t>(state->handle),
                                .completionBinding = &state->completionBinding,
                                .offset            = offset,
                                .buffer            = destination.data(),
                                .size              = static_cast<UInt32>(destination.size()),
                        });
                if (completion.status == NativeWindowsFileCompletion::Status::Canceled)
                {
                    co_await NGIN::Async::Stopped(completion.stopReason);
                    co_return 0;
                }
                if (completion.status == NativeWindowsFileCompletion::Status::Fault)
                {
                    co_await NGIN::Async::Faulted(completion.fault);
                    co_return 0;
                }
                if (completion.systemCode == ERROR_HANDLE_EOF)
                {
                    co_return UIntSize {0};
                }
                if (completion.systemCode != 0)
                {
                    co_return NGIN::Utilities::Unexpected<IOError>(
                            MakeWindowsError(static_cast<DWORD>(completion.systemCode), "ReadFile overlapped failed", state->path));
                }
                co_return static_cast<UIntSize>(completion.value);
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, offset, destination]() mutable noexcept {
                return LocalAsyncFileReadAtSync(*state, offset, destination);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return 0;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return 0;
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        AsyncTask<UIntSize> LocalAsyncFileWriteAt(const std::shared_ptr<void>& rawState,
                                                  NGIN::Async::TaskContext&    ctx,
                                                  UInt64                       offset,
                                                  std::span<const NGIN::Byte>  source)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Independent);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return 0;
            }
            if (auto valid = detail::ValidateFileTransfer(state->path, state->canWrite, true, state->appendMode, source.size(), offset); !valid)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(valid).error());
            if (auto* backend = detail::GetNativeFileBackend(*state->driver); backend != nullptr)
            {
                auto completion = co_await SubmitNativeWindowsFile(
                        *state->driver, *backend,
                        ctx,
                        detail::NativeFileRequest {
                                .kind              = detail::NativeFileOperationKind::Write,
                                .handleValue       = reinterpret_cast<std::uintptr_t>(state->handle),
                                .completionBinding = &state->completionBinding,
                                .offset            = offset,
                                .buffer            = const_cast<NGIN::Byte*>(source.data()),
                                .size              = static_cast<UInt32>(source.size()),
                        });
                if (completion.status == NativeWindowsFileCompletion::Status::Canceled)
                {
                    co_await NGIN::Async::Stopped(completion.stopReason);
                    co_return 0;
                }
                if (completion.status == NativeWindowsFileCompletion::Status::Fault)
                {
                    co_await NGIN::Async::Faulted(completion.fault);
                    co_return 0;
                }
                if (completion.systemCode != 0)
                {
                    co_return NGIN::Utilities::Unexpected<IOError>(
                            MakeWindowsError(static_cast<DWORD>(completion.systemCode), "WriteFile overlapped failed", state->path));
                }
                co_return static_cast<UIntSize>(completion.value);
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, offset, source]() mutable noexcept {
                return LocalAsyncFileWriteAtSync(*state, offset, source);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return 0;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return 0;
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        AsyncTaskVoid LocalAsyncFileFlush(const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Flush);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return;
            }
            if (auto* backend = detail::GetNativeFileBackend(*state->driver); backend != nullptr)
            {
                auto completion = co_await SubmitNativeWindowsFile(
                        *state->driver, *backend,
                        ctx,
                        detail::NativeFileRequest {
                                .kind              = detail::NativeFileOperationKind::Flush,
                                .handleValue       = reinterpret_cast<std::uintptr_t>(state->handle),
                                .completionBinding = &state->completionBinding,
                        });
                if (completion.status == NativeWindowsFileCompletion::Status::Canceled)
                {
                    co_await NGIN::Async::Stopped(completion.stopReason);
                    co_return;
                }
                if (completion.status == NativeWindowsFileCompletion::Status::Fault)
                {
                    co_await NGIN::Async::Faulted(completion.fault);
                    co_return;
                }
                if (completion.systemCode != 0)
                {
                    co_await NGIN::Async::DomainFailure(
                            MakeWindowsError(static_cast<DWORD>(completion.systemCode), "FlushFileBuffers failed", state->path));
                    co_return;
                }
                co_return;
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state]() mutable noexcept {
                return LocalAsyncFileFlushSync(*state);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return;
            }
            auto result = std::move(*completion.result);
            if (!result)
            {
                co_await NGIN::Async::DomainFailure(std::move(result).error());
                co_return;
            }
            co_return;
        }

        AsyncTaskVoid LocalAsyncFileClose(const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Close);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return;
            }
            if (auto* backend = detail::GetNativeFileBackend(*state->driver); backend != nullptr)
            {
                HANDLE handleToClose = INVALID_HANDLE_VALUE;
                {
                    std::lock_guard<std::mutex> guard(state->mutex);
                    handleToClose = state->handle;
                    state->handle = INVALID_HANDLE_VALUE;
                }
                if (handleToClose == INVALID_HANDLE_VALUE)
                {
                    co_return;
                }
                struct RestoreUnsubmittedClose
                {
                    LocalAsyncFileState&    state;
                    decltype(handleToClose) original;
                    bool                    submitted {false};
                    ~RestoreUnsubmittedClose()
                    {
                        if (!submitted)
                        {
                            std::lock_guard lock(state.mutex);
                            state.handle = original;
                        }
                    }
                } restore {*state, handleToClose};
                auto completion = co_await SubmitNativeWindowsFile(
                        *state->driver, *backend,
                        ctx,
                        detail::NativeFileRequest {
                                .kind        = detail::NativeFileOperationKind::Close,
                                .handleValue = reinterpret_cast<std::uintptr_t>(handleToClose),
                        });
                restore.submitted = completion.submitted;
                if (completion.status == NativeWindowsFileCompletion::Status::Canceled)
                {
                    co_await NGIN::Async::Stopped(completion.stopReason);
                    co_return;
                }
                if (completion.status == NativeWindowsFileCompletion::Status::Fault)
                {
                    co_await NGIN::Async::Faulted(completion.fault);
                    co_return;
                }
                if (completion.systemCode != 0)
                {
                    co_await NGIN::Async::DomainFailure(
                            MakeWindowsError(static_cast<DWORD>(completion.systemCode), "CloseHandle failed", state->path));
                    co_return;
                }
                co_return;
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state]() mutable noexcept {
                return LocalAsyncFileCloseSync(*state);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return;
            }
            co_return;
        }

        [[nodiscard]] bool LocalAsyncFileIsOpen(const std::shared_ptr<void>& rawState) noexcept
        {
            auto state = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            if (!state)
                return false;
            return !state->operations.IsClosing() && state->NativeIsOpen();
        }

        const AsyncFileHandle::Operations LocalAsyncFileOperations {
                .read    = &LocalAsyncFileRead,
                .write   = &LocalAsyncFileWrite,
                .readAt  = &LocalAsyncFileReadAt,
                .writeAt = &LocalAsyncFileWriteAt,
                .flush   = &LocalAsyncFileFlush,
                .close   = &LocalAsyncFileClose,
                .isOpen  = &LocalAsyncFileIsOpen,
        };

        [[nodiscard]] AsyncFileHandle MakeAsyncFileHandle(
                std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver, OpenedAsyncWindowsFile opened)
        {
            auto state        = std::make_shared<LocalAsyncFileState>(std::move(driver));
            state->handle     = std::exchange(opened.handle, INVALID_HANDLE_VALUE);
            state->path       = std::move(opened.path);
            state->canRead    = opened.canRead;
            state->canWrite   = opened.canWrite;
            state->appendMode = opened.appendMode;
            state->cursor     = opened.cursor;
            return AsyncFileHandle(std::move(state), &LocalAsyncFileOperations);
        }

        [[nodiscard]] Path ResolveAsyncDirectoryPath(const LocalAsyncDirectoryState& state, const Path& relativePath)
        {
            return JoinHandlePath(state.path, relativePath);
        }

        AsyncTask<bool> LocalAsyncDirectoryExists(
                const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx, const Path& path)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state      = std::static_pointer_cast<LocalAsyncDirectoryState>(rawState);
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, path]() mutable noexcept {
                return state->handle->Exists(path);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return false;
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return false;
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        AsyncTask<FileInfo> LocalAsyncDirectoryGetInfo(const std::shared_ptr<void>& rawState,
                                                       NGIN::Async::TaskContext&    ctx,
                                                       const Path&                  path,
                                                       const MetadataOptions&       options)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state      = std::static_pointer_cast<LocalAsyncDirectoryState>(rawState);
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, path, options]() mutable noexcept {
                return state->handle->GetInfo(path, options);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return FileInfo {};
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return FileInfo {};
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        AsyncTask<AsyncFileHandle> LocalAsyncDirectoryOpenFile(const std::shared_ptr<void>& rawState,
                                                               NGIN::Async::TaskContext&    ctx,
                                                               const Path&                  path,
                                                               const FileOpenOptions&       options)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state      = std::static_pointer_cast<LocalAsyncDirectoryState>(rawState);
            auto normalized = NormalizeRelativeHandlePath(path);
            if (!normalized.has_value())
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(normalized).error());

            const Path resolvedPath = ResolveAsyncDirectoryPath(*state, normalized.value());
            auto       completion   = co_await detail::DispatchToDriver(*state->driver, ctx, [resolvedPath, options]() mutable noexcept {
                return OpenAsyncWindowsFile(resolvedPath, options);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return AsyncFileHandle {};
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return AsyncFileHandle {};
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return MakeAsyncFileHandle(state->driver, std::move(result).value());
        }

        AsyncTask<AsyncDirectoryHandle> LocalAsyncDirectoryOpenDirectory(
                const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx, const Path& path)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state      = std::static_pointer_cast<LocalAsyncDirectoryState>(rawState);
            auto normalized = NormalizeRelativeHandlePath(path);
            if (!normalized.has_value())
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(normalized).error());

            const Path resolvedPath = ResolveAsyncDirectoryPath(*state, normalized.value());
            auto       completion   = co_await detail::DispatchToDriver(*state->driver, ctx, [resolvedPath]() mutable noexcept {
                return LocalDirectoryHandle::Open(resolvedPath);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return AsyncDirectoryHandle {};
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return AsyncDirectoryHandle {};
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());

            auto nextState    = std::make_shared<LocalAsyncDirectoryState>();
            nextState->driver = state->driver;
            nextState->handle = std::move(result).value();
            nextState->path   = resolvedPath;
            co_return AsyncDirectoryHandle(std::move(nextState), &LocalAsyncDirectoryOperations);
        }

        AsyncTask<Path> LocalAsyncDirectoryReadSymlink(
                const std::shared_ptr<void>& rawState, NGIN::Async::TaskContext& ctx, const Path& path)
        {
            co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
            auto state      = std::static_pointer_cast<LocalAsyncDirectoryState>(rawState);
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, path]() mutable noexcept {
                return state->handle->ReadSymlink(path);
            });
            if (completion.IsStopped())
            {
                co_await NGIN::Async::Stopped(completion.stopReason);
                co_return Path {};
            }
            if (completion.IsFault())
            {
                co_await NGIN::Async::Faulted(std::move(*completion.fault));
                co_return Path {};
            }
            auto result = std::move(*completion.result);
            if (!result)
                co_return NGIN::Utilities::Unexpected<IOError>(std::move(result).error());
            co_return std::move(result).value();
        }

        const AsyncDirectoryHandle::Operations LocalAsyncDirectoryOperations {
                .exists        = &LocalAsyncDirectoryExists,
                .getInfo       = &LocalAsyncDirectoryGetInfo,
                .openFile      = &LocalAsyncDirectoryOpenFile,
                .openDirectory = &LocalAsyncDirectoryOpenDirectory,
                .readSymlink   = &LocalAsyncDirectoryReadSymlink,
        };
    }// namespace

    AsyncTask<AsyncFileHandle> LocalFileSystem::OpenFileAsync(
            NGIN::Async::TaskContext& ctx, Path path, FileOpenOptions options)
    {
        co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
        const std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver = AcquireDriver();
        if (!driver)
        {
            const auto fault = NGIN::Async::MakeAsyncFault(NGIN::Async::AsyncFaultCode::InvalidTaskUsage, 0,
                                                           "Async filesystem operations require a bound, running IO::Runtime");
            co_return NGIN::Async::Completion<AsyncFileHandle, IOError>::Faulted(fault);
        }

        auto completion = co_await detail::DispatchToDriver(
                *driver, ctx, [path = std::move(path), options]() mutable noexcept {
                    return OpenAsyncWindowsFile(path, options);
                });
        if (completion.IsStopped())
        {
            co_await NGIN::Async::Stopped(completion.stopReason);
            co_return AsyncFileHandle {};
        }
        if (completion.IsFault())
        {
            co_await NGIN::Async::Faulted(std::move(*completion.fault));
            co_return AsyncFileHandle {};
        }
        auto opened = std::move(*completion.result);
        if (!opened)
            co_return NGIN::Utilities::Unexpected<IOError>(std::move(opened).error());
        co_return MakeAsyncFileHandle(driver, std::move(opened).value());
    }

    AsyncTask<AsyncDirectoryHandle> LocalFileSystem::OpenDirectoryAsync(
            NGIN::Async::TaskContext& ctx, Path path)
    {
        co_await NGIN::Async::SwitchTo(ctx.GetExecutor());
        const std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver = AcquireDriver();
        if (!driver)
        {
            const auto fault = NGIN::Async::MakeAsyncFault(NGIN::Async::AsyncFaultCode::InvalidTaskUsage, 0,
                                                           "Async filesystem operations require a bound, running IO::Runtime");
            co_return NGIN::Async::Completion<AsyncDirectoryHandle, IOError>::Faulted(fault);
        }

        const Path normalizedPath = path.LexicallyNormal();
        auto       completion     = co_await detail::DispatchToDriver(*driver, ctx, [path = std::move(path)]() mutable noexcept {
            return LocalDirectoryHandle::Open(path);
        });
        if (completion.IsStopped())
        {
            co_await NGIN::Async::Stopped(completion.stopReason);
            co_return AsyncDirectoryHandle {};
        }
        if (completion.IsFault())
        {
            co_await NGIN::Async::Faulted(std::move(*completion.fault));
            co_return AsyncDirectoryHandle {};
        }
        auto opened = std::move(*completion.result);
        if (!opened)
            co_return NGIN::Utilities::Unexpected<IOError>(std::move(opened).error());

        auto state    = std::make_shared<LocalAsyncDirectoryState>();
        state->driver = driver;
        state->handle = std::move(opened).value();
        state->path   = normalizedPath;
        co_return AsyncDirectoryHandle(std::move(state), &LocalAsyncDirectoryOperations);
    }
}// namespace NGIN::IO
