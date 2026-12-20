#include <NGIN/Async/ExecutorTransitions.hpp>
#include <NGIN/IO/LocalFileSystem.hpp>
#include <cerrno>
#include <stdexcept>

#include "AsyncDispatch.hpp"
#include "LocalFileSystem.posix.internal.hpp"

#include <NGIN/Utilities/Expected.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace NGIN::IO::detail
{
    OpenedAsyncPosixFile::OpenedAsyncPosixFile(OpenedAsyncPosixFile&& other) noexcept
        : path(std::move(other.path)), canRead(other.canRead), canWrite(other.canWrite), appendMode(other.appendMode)
    {
        fd = std::exchange(other.fd, -1);
    }

    OpenedAsyncPosixFile& OpenedAsyncPosixFile::operator=(OpenedAsyncPosixFile&& other) noexcept
    {
        if (this != &other)
        {
            path = std::move(other.path);
            if (fd >= 0)
                (void) ::close(fd);
            fd         = std::exchange(other.fd, -1);
            canRead    = other.canRead;
            canWrite   = other.canWrite;
            appendMode = other.appendMode;
        }
        return *this;
    }

    OpenedAsyncPosixFile::~OpenedAsyncPosixFile()
    {
        if (fd >= 0)
            (void) ::close(fd);
    }

    LocalAsyncFileState::~LocalAsyncFileState()
    {
        if (fd >= 0)
            (void) ::close(fd);
    }

    bool LocalAsyncFileState::NativeIsOpen() const noexcept
    {
        std::lock_guard lock(mutex);
        return fd >= 0;
    }
}// namespace NGIN::IO::detail

namespace NGIN::IO
{
    namespace
    {
        using NativePath = NGIN::Text::String;
        using detail::BuildOpenFlags;
        using detail::JoinHandlePath;
        using detail::LocalAsyncFileState;
        using detail::MakeAsyncPosixFileHandle;
        using detail::MakeErrnoError;
        using detail::NormalizeRelativeHandlePath;
        using detail::OpenAsyncPosixFile;
        using detail::OpenedAsyncPosixFile;

        [[nodiscard]] IOError MakeError(IOErrorCode code, std::string_view message, const Path& path = {}, const Path& secondary = {}) noexcept
        {
            IOError error;
            error.code          = code;
            error.SetContext(message, path, secondary);
            return error;
        }

        [[nodiscard]] NativePath ToNativePath(const Path& path)
        {
            return path.ToNative();
        }

        [[nodiscard]] Path FromNativePath(std::string_view nativePath)
        {
            Path path {nativePath};
            path.Normalize();
            return path;
        }

        [[nodiscard]] FileTime ToFileTime(const timespec& ts) noexcept
        {
            FileTime out;
            out.unixNanoseconds = static_cast<Int64>(ts.tv_sec) * 1'000'000'000LL + static_cast<Int64>(ts.tv_nsec);
            out.valid           = true;
            return out;
        }

        [[nodiscard]] FileTime ToAccessTime(const struct stat& st) noexcept
        {
#if defined(__APPLE__)
            return ToFileTime(st.st_atimespec);
#else
            return ToFileTime(st.st_atim);
#endif
        }

        [[nodiscard]] FileTime ToModifyTime(const struct stat& st) noexcept
        {
#if defined(__APPLE__)
            return ToFileTime(st.st_mtimespec);
#else
            return ToFileTime(st.st_mtim);
#endif
        }

        [[nodiscard]] FileTime ToChangeTime(const struct stat& st) noexcept
        {
#if defined(__APPLE__)
            return ToFileTime(st.st_ctimespec);
#else
            return ToFileTime(st.st_ctim);
#endif
        }

        [[nodiscard]] FilePermissions ToPermissions(const mode_t mode) noexcept
        {
            FilePermissions out;
            out.nativeBits = static_cast<UInt32>(mode);
            out.readable   = (mode & (S_IRUSR | S_IRGRP | S_IROTH)) != 0;
            out.writable   = (mode & (S_IWUSR | S_IWGRP | S_IWOTH)) != 0;
            out.executable = (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
            out.setUserId  = (mode & S_ISUID) != 0;
            out.setGroupId = (mode & S_ISGID) != 0;
            out.sticky     = (mode & S_ISVTX) != 0;
            return out;
        }

        [[nodiscard]] EntryType ToEntryType(const mode_t mode) noexcept
        {
            if (S_ISREG(mode))
                return EntryType::File;
            if (S_ISDIR(mode))
                return EntryType::Directory;
            if (S_ISLNK(mode))
                return EntryType::Symlink;
            if (S_ISBLK(mode))
                return EntryType::BlockDevice;
            if (S_ISCHR(mode))
                return EntryType::CharacterDevice;
            if (S_ISFIFO(mode))
                return EntryType::Fifo;
            if (S_ISSOCK(mode))
                return EntryType::Socket;
            return EntryType::Other;
        }

        [[nodiscard]] EntryType ToEntryType(const dirent& entry) noexcept
        {
#if defined(DT_REG)
            switch (entry.d_type)
            {
                case DT_REG:
                    return EntryType::File;
                case DT_DIR:
                    return EntryType::Directory;
                case DT_LNK:
                    return EntryType::Symlink;
                case DT_BLK:
                    return EntryType::BlockDevice;
                case DT_CHR:
                    return EntryType::CharacterDevice;
                case DT_FIFO:
                    return EntryType::Fifo;
                case DT_SOCK:
                    return EntryType::Socket;
                default:
                    return EntryType::Unknown;
            }
#else
            (void) entry;
            return EntryType::Unknown;
#endif
        }

        [[nodiscard]] bool IsSizedEntryType(const EntryType type) noexcept
        {
            switch (type)
            {
                case EntryType::File:
                case EntryType::BlockDevice:
                case EntryType::CharacterDevice:
                case EntryType::Fifo:
                case EntryType::Socket:
                    return true;
                default:
                    return false;
            }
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

        [[nodiscard]] bool IncludesAllEntryTypes(const EnumerateOptions& options) noexcept
        {
            return options.includeFiles && options.includeDirectories && options.includeSymlinks;
        }

        [[nodiscard]] bool NeedsMetadataForEnumeration(const EntryType type, const EnumerateOptions& options) noexcept
        {
            if (options.populateInfo)
                return true;
            if (options.followSymlinks && type == EntryType::Symlink)
                return true;
            if (type == EntryType::Unknown)
                return options.recursive || !IncludesAllEntryTypes(options);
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
            FileInfo         info;
            info.path = path;

            struct stat st {};
            const int   rc = options.symlinkMode == SymlinkMode::Follow ? ::stat(nativePath.CStr(), &st) : ::lstat(nativePath.CStr(), &st);
            if (rc != 0)
            {
                if ((errno == ENOENT || errno == ENOTDIR) && options.symlinkMode == SymlinkMode::Follow)
                {
                    struct stat linkStat {};
                    if (::lstat(nativePath.CStr(), &linkStat) == 0 && S_ISLNK(linkStat.st_mode))
                    {
                        info.exists                 = true;
                        info.type                   = EntryType::Symlink;
                        info.permissions            = ToPermissions(linkStat.st_mode);
                        info.ownership.userId       = static_cast<UInt32>(linkStat.st_uid);
                        info.ownership.groupId      = static_cast<UInt32>(linkStat.st_gid);
                        info.ownership.valid        = true;
                        info.identity.device        = static_cast<UInt64>(linkStat.st_dev);
                        info.identity.inode         = static_cast<UInt64>(linkStat.st_ino);
                        info.identity.hardLinkCount = static_cast<UInt64>(linkStat.st_nlink);
                        info.identity.valid         = true;
                        info.accessed               = ToAccessTime(linkStat);
                        info.modified               = ToModifyTime(linkStat);
                        info.changed                = ToChangeTime(linkStat);
                        info.symlinkTargetExists    = false;
                        return Result<FileInfo>(std::move(info));
                    }
                }

                if (errno == ENOENT || errno == ENOTDIR)
                {
                    info.exists = false;
                    info.type   = EntryType::Unknown;
                    return Result<FileInfo>(std::move(info));
                }

                return Result<FileInfo>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "stat failed", path)));
            }

            info.exists                 = true;
            info.type                   = ToEntryType(st.st_mode);
            info.size                   = IsSizedEntryType(info.type) ? static_cast<UInt64>(st.st_size) : 0;
            info.permissions            = ToPermissions(st.st_mode);
            info.ownership.userId       = static_cast<UInt32>(st.st_uid);
            info.ownership.groupId      = static_cast<UInt32>(st.st_gid);
            info.ownership.valid        = true;
            info.identity.device        = static_cast<UInt64>(st.st_dev);
            info.identity.inode         = static_cast<UInt64>(st.st_ino);
            info.identity.hardLinkCount = static_cast<UInt64>(st.st_nlink);
            info.identity.valid         = true;
            info.accessed               = ToAccessTime(st);
            info.modified               = ToModifyTime(st);
            info.changed                = ToChangeTime(st);
            info.symlinkTargetExists    = true;

            if (options.symlinkMode == SymlinkMode::DoNotFollow && info.type == EntryType::Symlink)
            {
                struct stat target {};
                info.symlinkTargetExists = ::stat(nativePath.CStr(), &target) == 0;
            }

            return Result<FileInfo>(std::move(info));
        }

        [[nodiscard]] mode_t ToModeBits(const FilePermissions& permissions) noexcept
        {
            if (permissions.nativeBits != 0)
                return static_cast<mode_t>(permissions.nativeBits);

            mode_t mode = 0;
            if (permissions.readable)
                mode |= static_cast<mode_t>(S_IRUSR | S_IRGRP | S_IROTH);
            if (permissions.writable)
                mode |= static_cast<mode_t>(S_IWUSR | S_IWGRP | S_IWOTH);
            if (permissions.executable)
                mode |= static_cast<mode_t>(S_IXUSR | S_IXGRP | S_IXOTH);
            if (permissions.setUserId)
                mode |= static_cast<mode_t>(S_ISUID);
            if (permissions.setGroupId)
                mode |= static_cast<mode_t>(S_ISGID);
            if (permissions.sticky)
                mode |= static_cast<mode_t>(S_ISVTX);
            return mode;
        }

        [[nodiscard]] Result<Path> CanonicalizeExistingPath(const Path& path) noexcept
        {
            const auto nativePath = ToNativePath(path);
            char*      resolved   = ::realpath(nativePath.CStr(), nullptr);
            if (resolved == nullptr)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "realpath failed", path)));

            Path output = FromNativePath(std::string_view(resolved));
            std::free(resolved);
            return Result<Path>(std::move(output));
        }

        [[nodiscard]] Result<Path> MakeAbsolutePath(const Path& path, const Path& base) noexcept
        {
            Path absolute = path;
            if (absolute.IsAbsolute())
            {
                absolute.Normalize();
                return Result<Path>(std::move(absolute));
            }

            Path resolvedBase = base;
            if (resolvedBase.IsEmpty())
            {
                std::vector<char> buffer(256, '\0');
                for (;;)
                {
                    if (::getcwd(buffer.data(), buffer.size()) != nullptr)
                    {
                        resolvedBase = FromNativePath(std::string_view(buffer.data()));
                        break;
                    }
                    if (errno != ERANGE)
                        return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "getcwd failed")));
                    buffer.resize(buffer.size() * 2);
                }
            }
            else if (resolvedBase.IsRelative())
            {
                auto absoluteBase = MakeAbsolutePath(resolvedBase, {});
                if (!absoluteBase.has_value())
                    return absoluteBase;
                resolvedBase = std::move(absoluteBase.value());
            }

            absolute = resolvedBase.Join(path.View());
            absolute.Normalize();
            return Result<Path>(std::move(absolute));
        }

        [[nodiscard]] Result<Path> MakeWeaklyCanonicalPath(const Path& path) noexcept
        {
            auto canonical = CanonicalizeExistingPath(path);
            if (canonical.has_value())
                return canonical;

            auto absolute = MakeAbsolutePath(path, {});
            if (!absolute.has_value())
                return absolute;

            Path                     current = absolute.value();
            std::vector<std::string> suffixes;

            while (!current.IsEmpty())
            {
                auto currentInfo = BuildFileInfo(current, MetadataOptions {.symlinkMode = SymlinkMode::Follow});
                if (currentInfo.has_value() && currentInfo.value().exists)
                    break;

                const auto filename = current.Filename();
                if (filename.empty())
                    break;
                suffixes.emplace_back(filename);
                current = current.Parent();
            }

            if (current.IsEmpty())
                return absolute;

            auto baseCanonical = CanonicalizeExistingPath(current);
            if (!baseCanonical.has_value())
                return baseCanonical;

            Path output = std::move(baseCanonical.value());
            for (auto it = suffixes.rbegin(); it != suffixes.rend(); ++it)
                output.Append(*it);
            output.Normalize();
            return Result<Path>(std::move(output));
        }

        [[nodiscard]] Result<FileInfo> BuildFileInfoAt(
                const int directoryFd, const Path& resolvedPath, const Path& relativePath, const MetadataOptions& options) noexcept
        {
            auto relativeResult = NormalizeRelativeHandlePath(relativePath);
            if (!relativeResult.has_value())
                return Result<FileInfo>(NGIN::Utilities::Unexpected<IOError>(std::move(relativeResult.error())));

            const auto nativeRelative = relativeResult.value().ToNative();
            FileInfo   info;
            info.path = resolvedPath;

            struct stat st {};
            const int   flags = options.symlinkMode == SymlinkMode::DoNotFollow ? AT_SYMLINK_NOFOLLOW : 0;
            if (::fstatat(directoryFd, nativeRelative.CStr(), &st, flags) != 0)
            {
                if ((errno == ENOENT || errno == ENOTDIR) && options.symlinkMode == SymlinkMode::Follow)
                {
                    struct stat linkStat {};
                    if (::fstatat(directoryFd, nativeRelative.CStr(), &linkStat, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(linkStat.st_mode))
                    {
                        info.exists                 = true;
                        info.type                   = EntryType::Symlink;
                        info.permissions            = ToPermissions(linkStat.st_mode);
                        info.ownership.userId       = static_cast<UInt32>(linkStat.st_uid);
                        info.ownership.groupId      = static_cast<UInt32>(linkStat.st_gid);
                        info.ownership.valid        = true;
                        info.identity.device        = static_cast<UInt64>(linkStat.st_dev);
                        info.identity.inode         = static_cast<UInt64>(linkStat.st_ino);
                        info.identity.hardLinkCount = static_cast<UInt64>(linkStat.st_nlink);
                        info.identity.valid         = true;
                        info.accessed               = ToAccessTime(linkStat);
                        info.modified               = ToModifyTime(linkStat);
                        info.changed                = ToChangeTime(linkStat);
                        info.symlinkTargetExists    = false;
                        return Result<FileInfo>(std::move(info));
                    }
                }

                if (errno == ENOENT || errno == ENOTDIR)
                {
                    info.exists = false;
                    info.type   = EntryType::Unknown;
                    return Result<FileInfo>(std::move(info));
                }

                return Result<FileInfo>(
                        NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "fstatat failed", resolvedPath)));
            }

            info.exists                 = true;
            info.type                   = ToEntryType(st.st_mode);
            info.size                   = IsSizedEntryType(info.type) ? static_cast<UInt64>(st.st_size) : 0;
            info.permissions            = ToPermissions(st.st_mode);
            info.ownership.userId       = static_cast<UInt32>(st.st_uid);
            info.ownership.groupId      = static_cast<UInt32>(st.st_gid);
            info.ownership.valid        = true;
            info.identity.device        = static_cast<UInt64>(st.st_dev);
            info.identity.inode         = static_cast<UInt64>(st.st_ino);
            info.identity.hardLinkCount = static_cast<UInt64>(st.st_nlink);
            info.identity.valid         = true;
            info.accessed               = ToAccessTime(st);
            info.modified               = ToModifyTime(st);
            info.changed                = ToChangeTime(st);
            info.symlinkTargetExists    = true;

            if (options.symlinkMode == SymlinkMode::DoNotFollow && info.type == EntryType::Symlink)
            {
                struct stat target {};
                info.symlinkTargetExists = ::fstatat(directoryFd, nativeRelative.CStr(), &target, 0) == 0;
            }

            return Result<FileInfo>(std::move(info));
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

            static Result<std::unique_ptr<LocalFileHandle>> OpenAt(
                    const int directoryFd, const Path& basePath, const Path& relativePath, const FileOpenOptions& options) noexcept
            {
                auto normalizedRelative = NormalizeRelativeHandlePath(relativePath);
                if (!normalizedRelative.has_value())
                {
                    return Result<std::unique_ptr<LocalFileHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(std::move(normalizedRelative.error())));
                }

                const Path resolvedPath = JoinHandlePath(basePath, normalizedRelative.value());
                try
                {
                    auto handle = std::unique_ptr<LocalFileHandle>(new LocalFileHandle());
                    auto result = handle->OpenAtImpl(directoryFd, resolvedPath, normalizedRelative.value(), options);
                    if (!result.has_value())
                    {
                        return Result<std::unique_ptr<LocalFileHandle>>(
                                NGIN::Utilities::Unexpected<IOError>(std::move(result.error())));
                    }
                    return Result<std::unique_ptr<LocalFileHandle>>(std::move(handle));
                } catch (const std::bad_alloc&)
                {
                    return Result<std::unique_ptr<LocalFileHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::SystemError, "allocation failed", resolvedPath)));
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

                for (;;)
                {
                    const ssize_t bytesRead = ::read(m_fd, destination.data(), destination.size());
                    if (bytesRead >= 0)
                        return Result<UIntSize>(static_cast<UIntSize>(bytesRead));
                    if (errno == EINTR)
                        continue;
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "read failed", m_path)));
                }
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

                for (;;)
                {
                    const ssize_t bytesWritten = ::write(m_fd, source.data(), source.size());
                    if (bytesWritten >= 0)
                        return Result<UIntSize>(static_cast<UIntSize>(bytesWritten));
                    if (errno == EINTR)
                        continue;
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "write failed", m_path)));
                }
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

                for (;;)
                {
                    const ssize_t bytesRead = ::pread(m_fd, destination.data(), destination.size(), static_cast<off_t>(offset));
                    if (bytesRead >= 0)
                        return Result<UIntSize>(static_cast<UIntSize>(bytesRead));
                    if (errno == EINTR)
                        continue;
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "pread failed", m_path)));
                }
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

                for (;;)
                {
                    const ssize_t bytesWritten = ::pwrite(m_fd, source.data(), source.size(), static_cast<off_t>(offset));
                    if (bytesWritten >= 0)
                        return Result<UIntSize>(static_cast<UIntSize>(bytesWritten));
                    if (errno == EINTR)
                        continue;
                    return Result<UIntSize>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "pwrite failed", m_path)));
                }
            }

            ResultVoid Flush() noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (::fsync(m_fd) != 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "fsync failed", m_path)));
                return {};
            }

            ResultVoid Seek(Int64 offset, SeekOrigin origin) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                int whence = SEEK_SET;
                if (origin == SeekOrigin::Current)
                    whence = SEEK_CUR;
                else if (origin == SeekOrigin::End)
                    whence = SEEK_END;

                if (::lseek(m_fd, static_cast<off_t>(offset), whence) == static_cast<off_t>(-1))
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "lseek failed", m_path)));
                return {};
            }

            Result<UInt64> Tell() const noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                const off_t position = ::lseek(m_fd, 0, SEEK_CUR);
                if (position == static_cast<off_t>(-1))
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "lseek failed", m_path)));
                return Result<UInt64>(static_cast<UInt64>(position));
            }

            Result<UInt64> Size() const noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));

                struct stat st {};
                if (::fstat(m_fd, &st) != 0)
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "fstat failed", m_path)));
                return Result<UInt64>(static_cast<UInt64>(st.st_size));
            }

            ResultVoid SetSize(UInt64 size) noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (!IsOpenUnlocked())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::InvalidArgument, "file not open", m_path)));
                if (::ftruncate(m_fd, static_cast<off_t>(size)) != 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "ftruncate failed", m_path)));
                return {};
            }

            void Close() noexcept override
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                if (m_fd >= 0)
                {
                    ::close(m_fd);
                    m_fd = -1;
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
                return m_fd >= 0;
            }

            ResultVoid OpenImpl(const Path& path, const FileOpenOptions& options)
            {
                m_path     = path;
                m_canRead  = options.access == FileAccess::Read || options.access == FileAccess::ReadWrite;
                m_canWrite = options.access == FileAccess::Write || options.access == FileAccess::ReadWrite || options.access == FileAccess::Append;
                m_fd       = ::open(ToNativePath(path).CStr(), BuildOpenFlags(options), 0666);
                if (m_fd < 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "open failed", m_path)));
                return {};
            }

            ResultVoid OpenAtImpl(const int directoryFd, const Path& resolvedPath, const Path& relativePath, const FileOpenOptions& options)
            {
                m_path     = resolvedPath;
                m_canRead  = options.access == FileAccess::Read || options.access == FileAccess::ReadWrite;
                m_canWrite = options.access == FileAccess::Write || options.access == FileAccess::ReadWrite || options.access == FileAccess::Append;

                const auto nativeRelative = relativePath.ToNative();
                m_fd                      = ::openat(directoryFd, nativeRelative.CStr(), BuildOpenFlags(options), 0666);
                if (m_fd < 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "openat failed", m_path)));
                return {};
            }

            mutable std::mutex m_mutex {};
            Path               m_path {};
            bool               m_canRead {false};
            bool               m_canWrite {false};
            int                m_fd {-1};
        };

        class LocalDirectoryHandle final : public IDirectoryHandle
        {
        public:
            static Result<std::unique_ptr<LocalDirectoryHandle>> Open(const Path& path) noexcept
            {
                try
                {
                    auto handle = std::unique_ptr<LocalDirectoryHandle>(new LocalDirectoryHandle());
                    auto result = handle->OpenImpl(path);
                    if (!result.has_value())
                    {
                        return Result<std::unique_ptr<LocalDirectoryHandle>>(
                                NGIN::Utilities::Unexpected<IOError>(std::move(result.error())));
                    }
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(std::move(handle));
                } catch (const std::bad_alloc&)
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM}));
                }
            }

            static Result<std::unique_ptr<LocalDirectoryHandle>> OpenAt(const int directoryFd, const Path& basePath, const Path& relativePath) noexcept
            {
                auto normalized = NormalizeRelativeHandlePath(relativePath);
                if (!normalized.has_value())
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                }

                const Path resolvedPath = JoinHandlePath(basePath, normalized.value());
                try
                {
                    auto handle = std::unique_ptr<LocalDirectoryHandle>(new LocalDirectoryHandle());
                    auto result = handle->OpenAtImpl(directoryFd, resolvedPath, normalized.value());
                    if (!result.has_value())
                    {
                        return Result<std::unique_ptr<LocalDirectoryHandle>>(
                                NGIN::Utilities::Unexpected<IOError>(std::move(result.error())));
                    }
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(std::move(handle));
                } catch (const std::bad_alloc&)
                {
                    return Result<std::unique_ptr<LocalDirectoryHandle>>(
                            NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::SystemError, "allocation failed", resolvedPath)));
                }
            }

            ~LocalDirectoryHandle() override
            {
                if (m_directoryFd >= 0)
                    ::close(m_directoryFd);
            }

            Result<bool> Exists(const Path& path) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return Result<bool>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));

                struct stat st {};
                const auto  nativeRelative = normalized.value().ToNative();
                if (::fstatat(m_directoryFd, nativeRelative.CStr(), &st, AT_SYMLINK_NOFOLLOW) == 0)
                    return Result<bool>(true);
                if (errno == ENOENT || errno == ENOTDIR)
                    return Result<bool>(false);
                return Result<bool>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "fstatat failed", JoinHandlePath(m_path, normalized.value()))));
            }

            Result<FileInfo> GetInfo(const Path& path, const MetadataOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return Result<FileInfo>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));
                return BuildFileInfoAt(m_directoryFd, JoinHandlePath(m_path, normalized.value()), normalized.value(), options);
            }

            Result<FileHandle> OpenFile(const Path& path, const FileOpenOptions& options) noexcept override
            {
                auto opened = LocalFileHandle::OpenAt(m_directoryFd, m_path, path, options);
                if (!opened.has_value())
                    return Result<FileHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(opened.error())));
                return Result<FileHandle>(FileHandle(std::move(opened).value()));
            }

            Result<DirectoryHandle> OpenDirectory(const Path& path) noexcept override
            {
                auto opened = OpenAt(m_directoryFd, m_path, path);
                if (!opened.has_value())
                    return Result<DirectoryHandle>(NGIN::Utilities::Unexpected<IOError>(std::move(opened.error())));
                return Result<DirectoryHandle>(DirectoryHandle(std::move(opened).value()));
            }

            ResultVoid CreateDirectory(const Path& path, const DirectoryCreateOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));

                if (options.recursive)
                    return m_fileSystem.CreateDirectories(JoinHandlePath(m_path, normalized.value()), options);

                const auto nativeRelative = normalized.value().ToNative();
                if (::mkdirat(m_directoryFd, nativeRelative.CStr(), 0777) == 0)
                    return {};
                if (options.ignoreIfExists && errno == EEXIST)
                {
                    auto existing = BuildFileInfoAt(m_directoryFd, JoinHandlePath(m_path, normalized.value()), normalized.value(), {});
                    if (existing.has_value() && existing.value().exists && existing.value().type == EntryType::Directory)
                        return {};
                }
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "mkdirat failed", JoinHandlePath(m_path, normalized.value()))));
            }

            ResultVoid RemoveFile(const Path& path, const RemoveOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));

                const auto nativeRelative = normalized.value().ToNative();
                if (::unlinkat(m_directoryFd, nativeRelative.CStr(), 0) == 0)
                    return {};
                if (options.ignoreMissing && (errno == ENOENT || errno == ENOTDIR))
                    return {};
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "unlinkat failed", JoinHandlePath(m_path, normalized.value()))));
            }

            ResultVoid RemoveDirectory(const Path& path, const RemoveOptions& options = {}) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));

                if (options.recursive)
                    return m_fileSystem.RemoveDirectory(JoinHandlePath(m_path, normalized.value()), options);

                const auto nativeRelative = normalized.value().ToNative();
                if (::unlinkat(m_directoryFd, nativeRelative.CStr(), AT_REMOVEDIR) == 0)
                    return {};
                if (options.ignoreMissing && (errno == ENOENT || errno == ENOTDIR))
                    return {};
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "unlinkat directory failed", JoinHandlePath(m_path, normalized.value()))));
            }

            Result<Path> ReadSymlink(const Path& path) noexcept override
            {
                auto normalized = NormalizeRelativeHandlePath(path);
                if (!normalized.has_value())
                    return Result<Path>(NGIN::Utilities::Unexpected<IOError>(std::move(normalized.error())));

                const auto        nativeRelative = normalized.value().ToNative();
                std::vector<char> buffer(256, '\0');
                for (;;)
                {
                    const ssize_t count = ::readlinkat(m_directoryFd, nativeRelative.CStr(), buffer.data(), buffer.size());
                    if (count < 0)
                    {
                        return Result<Path>(NGIN::Utilities::Unexpected<IOError>(
                                MakeErrnoError(errno, "readlinkat failed", JoinHandlePath(m_path, normalized.value()))));
                    }
                    if (static_cast<std::size_t>(count) < buffer.size())
                        return Result<Path>(Path::FromNative(std::string_view(buffer.data(), static_cast<std::size_t>(count))));
                    buffer.resize(buffer.size() * 2);
                }
            }

        private:
            ResultVoid OpenImpl(const Path& path)
            {
                m_path        = path.LexicallyNormal();
                m_directoryFd = ::open(ToNativePath(m_path).CStr(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                if (m_directoryFd < 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "open directory failed", m_path)));
                return {};
            }

            ResultVoid OpenAtImpl(const int directoryFd, const Path& resolvedPath, const Path& relativePath)
            {
                m_path                    = resolvedPath;
                const auto nativeRelative = relativePath.ToNative();
                m_directoryFd             = ::openat(directoryFd, nativeRelative.CStr(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                if (m_directoryFd < 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "openat directory failed", m_path)));
                return {};
            }

            Path            m_path {};
            int             m_directoryFd {-1};
            LocalFileSystem m_fileSystem {};
        };

        [[nodiscard]] Result<bool> ExistsNative(const Path& path) noexcept
        {
            const auto  nativePath = ToNativePath(path);
            struct stat st {};
            if (::lstat(nativePath.CStr(), &st) == 0)
                return Result<bool>(true);
            if (errno == ENOENT || errno == ENOTDIR)
                return Result<bool>(false);
            return Result<bool>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "lstat failed", path)));
        }

        ResultVoid CreateDirectoryNative(const Path& path, const DirectoryCreateOptions& options) noexcept
        try
        {
            const auto nativePath = ToNativePath(path);
            if (::mkdir(nativePath.CStr(), 0777) == 0)
                return {};
            if (options.ignoreIfExists && errno == EEXIST)
            {
                MetadataOptions metadataOptions;
                metadataOptions.symlinkMode = SymlinkMode::Follow;
                auto existing               = BuildFileInfo(path, metadataOptions);
                if (existing.has_value() && existing.value().exists && existing.value().type == EntryType::Directory)
                    return {};
            }
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "mkdir failed", path)));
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
            const auto nativePath = ToNativePath(path);
            if (::unlink(nativePath.CStr()) == 0)
                return {};
            if (options.ignoreMissing && (errno == ENOENT || errno == ENOTDIR))
                return {};
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "unlink failed", path)));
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
                const auto nativePath = ToNativePath(directoryPath);
                DIR*       directory  = ::opendir(nativePath.CStr());
                if (directory == nullptr)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "opendir failed", directoryPath)));

                while (dirent* record = ::readdir(directory))
                {
                    const std::string_view nameView {record->d_name};
                    if (nameView == "." || nameView == "..")
                        continue;

                    DirectoryEntry entry;
                    Path           childPath = directoryPath.Join(nameView);
                    entry.path               = childPath;
                    entry.name               = Path {nameView};
                    entry.type               = ToEntryType(*record);

                    if (NeedsMetadataForEnumeration(entry.type, options))
                    {
                        MetadataOptions metadataOptions;
                        metadataOptions.symlinkMode = options.followSymlinks ? SymlinkMode::Follow : SymlinkMode::DoNotFollow;
                        auto infoResult             = BuildFileInfo(childPath, metadataOptions);
                        if (!infoResult.has_value())
                        {
                            const IOError error = std::move(infoResult.error());
                            ::closedir(directory);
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
                            ::closedir(directory);
                            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(error)));
                        }
                    }
                }

                if (::closedir(directory) != 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "closedir failed", directoryPath)));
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
            MetadataOptions metadataOptions;
            metadataOptions.symlinkMode = SymlinkMode::DoNotFollow;
            auto infoResult             = BuildFileInfo(path, metadataOptions);
            if (!infoResult.has_value())
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(infoResult.error())));

            auto& info = infoResult.value();
            if (!info.exists)
            {
                if (options.ignoreMissing)
                    return Result<UInt64>(UInt64 {0});
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotFound, "path not found", path)));
            }

            if (info.type != EntryType::Directory)
            {
                auto removed = RemoveFileNative(path, options);
                if (!removed.has_value())
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(removed.error())));
                return Result<UInt64>(UInt64 {1});
            }

            const auto nativePath = ToNativePath(path);
            DIR*       directory  = ::opendir(nativePath.CStr());
            if (directory == nullptr)
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "opendir failed", path)));

            UInt64 removedCount = 0;
            while (dirent* record = ::readdir(directory))
            {
                const std::string_view nameView {record->d_name};
                if (nameView == "." || nameView == "..")
                    continue;

                Path child        = path.Join(nameView);
                auto childRemoved = RemoveAllNative(child, options);
                if (!childRemoved.has_value())
                {
                    const IOError error = std::move(childRemoved.error());
                    ::closedir(directory);
                    return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(std::move(error)));
                }
                removedCount += childRemoved.value();
            }

            if (::closedir(directory) != 0)
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "closedir failed", path)));
            if (::rmdir(nativePath.CStr()) != 0)
                return Result<UInt64>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "rmdir failed", path)));

            return Result<UInt64>(removedCount + 1);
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

            if (::rmdir(ToNativePath(path).CStr()) == 0)
                return {};
            if (options.ignoreMissing && (errno == ENOENT || errno == ENOTDIR))
                return {};
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "rmdir failed", path)));
        }

        [[nodiscard]] Result<NGIN::Text::String> ReadSymlinkTargetString(const Path& path) noexcept
        {
            const auto        nativePath = ToNativePath(path);
            std::vector<char> buffer(256, '\0');

            for (;;)
            {
                const ssize_t count = ::readlink(nativePath.CStr(), buffer.data(), buffer.size());
                if (count < 0)
                    return Result<NGIN::Text::String>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "readlink failed", path)));
                if (static_cast<std::size_t>(count) < buffer.size())
                    return Result<NGIN::Text::String>(NGIN::Text::String(std::string_view(buffer.data(), static_cast<std::size_t>(count))));
                buffer.resize(buffer.size() * 2);
            }
        }

        ResultVoid FlushPath(const Path& path, const bool directory) noexcept
        try
        {
            int flags = O_RDONLY;
#if defined(O_DIRECTORY)
            if (directory)
                flags |= O_DIRECTORY;
#else
            (void) directory;
#endif
            const int descriptor = ::open(ToNativePath(path).CStr(), flags);
            if (descriptor < 0)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "open for durability flush failed", path)));

            if (::fsync(descriptor) != 0)
            {
                const int error = errno;
                ::close(descriptor);
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(error, "fsync failed", path)));
            }
            if (::close(descriptor) != 0)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "close after fsync failed", path)));
            return {};
        } catch (const std::bad_alloc&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
        } catch (const std::length_error&)
        {
            return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
        }

        ResultVoid CopyRegularFile(const Path& from, const Path& to, const CopyOptions& options) noexcept
        {
            MetadataOptions metadataOptions;
            metadataOptions.symlinkMode = SymlinkMode::Follow;
            auto sourceInfo             = BuildFileInfo(from, metadataOptions);
            if (!sourceInfo.has_value())
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(sourceInfo.error())));

            const int sourceFd = ::open(ToNativePath(from).CStr(), O_RDONLY);
            if (sourceFd < 0)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "open source failed", from)));

            int destinationFlags = O_WRONLY | O_CREAT;
            if (options.overwriteExisting)
                destinationFlags |= O_TRUNC;
            else
                destinationFlags |= O_EXCL;

            struct stat destinationStat {};
            const bool  destinationExisted = ::lstat(ToNativePath(to).CStr(), &destinationStat) == 0;
            const int   destinationFd      = ::open(
                    ToNativePath(to).CStr(),
                    destinationFlags,
                    options.preservePermissions
                                   ? static_cast<mode_t>(sourceInfo.value().permissions.nativeBits & 07777u)
                                   : static_cast<mode_t>(0666));
            if (destinationFd < 0)
            {
                const int error = errno;
                ::close(sourceFd);
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(error, "open destination failed", to, from)));
            }

            std::vector<NGIN::Byte> buffer(64 * 1024);
            for (;;)
            {
                ssize_t readCount = 0;
                do
                {
                    readCount = ::read(sourceFd, buffer.data(), buffer.size());
                } while (readCount < 0 && errno == EINTR);

                if (readCount < 0)
                {
                    const int error = errno;
                    ::close(destinationFd);
                    ::close(sourceFd);
                    if (!destinationExisted && options.cleanupOnFailure)
                        (void) ::unlink(ToNativePath(to).CStr());
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(error, "read failed during copy", from, to)));
                }
                if (readCount == 0)
                    break;

                ssize_t writtenTotal = 0;
                while (writtenTotal < readCount)
                {
                    ssize_t writeCount = 0;
                    do
                    {
                        writeCount = ::write(destinationFd, buffer.data() + writtenTotal, static_cast<std::size_t>(readCount - writtenTotal));
                    } while (writeCount < 0 && errno == EINTR);

                    if (writeCount < 0)
                    {
                        const int error = errno;
                        ::close(destinationFd);
                        ::close(sourceFd);
                        if (!destinationExisted && options.cleanupOnFailure)
                            (void) ::unlink(ToNativePath(to).CStr());
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(error, "write failed during copy", to, from)));
                    }
                    writtenTotal += writeCount;
                }
            }

            (void) ::close(destinationFd);
            (void) ::close(sourceFd);
            return {};
        }

        ResultVoid CopyPathNative(
                const Path&                from,
                const Path&                to,
                const CopyOptions&         options,
                std::vector<FileIdentity>& activeDirectories) noexcept
        {
            MetadataOptions metadataOptions;
            metadataOptions.symlinkMode = SymlinkMode::DoNotFollow;
            auto sourceInfo             = BuildFileInfo(from, metadataOptions);
            if (!sourceInfo.has_value())
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(sourceInfo.error())));

            auto& info = sourceInfo.value();
            if (!info.exists)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotFound, "source not found", from, to)));

            if (info.type == EntryType::Symlink && options.symlinks == CopySymlinkMode::Reject)
            {
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                        MakeError(IOErrorCode::NotSupported, "copy rejected a symbolic link", from, to)));
            }

            if (info.type == EntryType::Symlink && options.symlinks == CopySymlinkMode::Follow)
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
                    return ResultVoid(
                            NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "directory copy requires recursive option", from, to)));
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
                    auto createResult = CreateDirectoryNative(to, DirectoryCreateOptions {.ignoreIfExists = false});
                    if (!createResult.has_value())
                        return createResult;
                    createdDestination = true;
                }

                const auto nativePath = ToNativePath(from);
                DIR*       directory  = ::opendir(nativePath.CStr());
                if (directory == nullptr)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "opendir failed during copy", from, to)));

                while (dirent* record = ::readdir(directory))
                {
                    const std::string_view nameView {record->d_name};
                    if (nameView == "." || nameView == "..")
                        continue;

                    auto childCopy = CopyPathNative(from.Join(nameView), to.Join(nameView), options, activeDirectories);
                    if (!childCopy.has_value())
                    {
                        const IOError error = std::move(childCopy.error());
                        ::closedir(directory);
                        if (sourceInfo.value().identity.valid)
                            activeDirectories.pop_back();
                        if (createdDestination && options.cleanupOnFailure)
                            (void) RemoveAllNative(to, RemoveOptions {.recursive = true, .ignoreMissing = true});
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(error)));
                    }
                }

                if (::closedir(directory) != 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "closedir failed during copy", from, to)));
                if (sourceInfo.value().identity.valid)
                    activeDirectories.pop_back();
                if (options.preservePermissions &&
                    ::chmod(ToNativePath(to).CStr(), static_cast<mode_t>(sourceInfo.value().permissions.nativeBits & 07777u)) != 0)
                {
                    const int error = errno;
                    if (createdDestination && options.cleanupOnFailure)
                        (void) RemoveAllNative(to, RemoveOptions {.recursive = true, .ignoreMissing = true});
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(error, "chmod after copy failed", to, from)));
                }
                return {};
            }

            if (sourceInfo.value().type == EntryType::Symlink)
            {
                auto targetResult = ReadSymlinkTargetString(from);
                if (!targetResult.has_value())
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(targetResult.error())));

                if (options.overwriteExisting)
                {
                    RemoveOptions removeOptions;
                    removeOptions.recursive     = true;
                    removeOptions.ignoreMissing = true;
                    auto removed                = RemoveAllNative(to, removeOptions);
                    if (!removed.has_value())
                        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(std::move(removed.error())));
                }

                if (::symlink(targetResult.value().CStr(), ToNativePath(to).CStr()) != 0)
                    return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "symlink copy failed", to, from)));
                return {};
            }

            if (sourceInfo.value().type != EntryType::File)
                return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::NotSupported, "copy not supported for entry type", from, to)));

            return CopyRegularFile(from, to, options);
        }

        ResultVoid CopyPathNative(const Path& from, const Path& to, const CopyOptions& options) noexcept
        {
            std::vector<FileIdentity> activeDirectories;
            return CopyPathNative(from, to, options, activeDirectories);
        }
    }// namespace

    FileSystemCapabilities LocalFileSystem::GetCapabilities() const noexcept
    {
        FileSystemCapabilities capabilities;
        capabilities.symlinks             = true;
        capabilities.hardLinks            = true;
        capabilities.blockDevices         = true;
        capabilities.characterDevices     = true;
        capabilities.fifos                = true;
        capabilities.sockets              = true;
        capabilities.posixModeBits        = true;
        capabilities.ownership            = true;
        capabilities.setIdBits            = true;
        capabilities.stickyBit            = true;
        capabilities.fileIdentity         = true;
        capabilities.hardLinkCount        = true;
        capabilities.memoryMappedFiles    = true;
        capabilities.nanosecondTimestamps = true;
        capabilities.metadataNoFollow     = true;
#if defined(__linux__) || defined(__APPLE__)
        capabilities.atomicRenameNoReplace = true;
#endif
        capabilities.atomicReplace  = true;
        capabilities.durableReplace = true;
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
        return MakeWeaklyCanonicalPath(path);
    }

    Result<bool> LocalFileSystem::SameFile(const Path& lhs, const Path& rhs) noexcept
    {
        MetadataOptions options;
        options.symlinkMode = SymlinkMode::Follow;

        auto lhsInfo = GetInfo(lhs, options);
        if (!lhsInfo.has_value())
            return Result<bool>(NGIN::Utilities::Unexpected<IOError>(std::move(lhsInfo.error())));

        auto rhsInfo = GetInfo(rhs, options);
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
        auto target = ReadSymlinkTargetString(path);
        if (!target.has_value())
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(std::move(target.error())));

        return Result<Path>(Path::FromNative(std::string_view(target.value().Data(), target.value().Size())));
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
        const auto targetNative   = target.ToNative();
        const auto linkPathNative = ToNativePath(linkPath);
        if (::symlink(targetNative.CStr(), linkPathNative.CStr()) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "symlink failed", linkPath, target)));
    }

    ResultVoid LocalFileSystem::CreateHardLink(const Path& target, const Path& linkPath) noexcept
    {
        if (::link(ToNativePath(target).CStr(), ToNativePath(linkPath).CStr()) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "link failed", linkPath, target)));
    }

    ResultVoid LocalFileSystem::SetPermissions(const Path& path, const FilePermissions& permissions, const SymlinkMode symlinkMode) noexcept
    {
        const mode_t mode       = ToModeBits(permissions);
        const auto   nativePath = ToNativePath(path);

#if defined(AT_SYMLINK_NOFOLLOW)
        if (symlinkMode == SymlinkMode::DoNotFollow)
        {
            if (::fchmodat(AT_FDCWD, nativePath.CStr(), mode, AT_SYMLINK_NOFOLLOW) == 0)
                return {};
            return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "fchmodat failed", path)));
        }
#endif

        if (symlinkMode == SymlinkMode::DoNotFollow)
        {
            return ResultVoid(
                    NGIN::Utilities::Unexpected<IOError>(MakeError(IOErrorCode::Unsupported, "symlink no-follow chmod is unsupported on this platform", path)));
        }

        if (::chmod(nativePath.CStr(), mode) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "chmod failed", path)));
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
        if (::rename(ToNativePath(from).CStr(), ToNativePath(to).CStr()) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "rename failed", from, to)));
    } catch (const std::bad_alloc&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
    } catch (const std::length_error&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
    }

    ResultVoid LocalFileSystem::RenameNoReplace(const Path& from, const Path& to) noexcept
    {
#if defined(__linux__) && defined(SYS_renameat2)
        constexpr unsigned int RenameNoReplaceFlag = 1u;
        if (::syscall(
                    SYS_renameat2,
                    AT_FDCWD,
                    ToNativePath(from).CStr(),
                    AT_FDCWD,
                    ToNativePath(to).CStr(),
                    RenameNoReplaceFlag) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "renameat2 no-replace failed", from, to)));
#elif defined(__APPLE__) && defined(RENAME_EXCL)
        if (::renamex_np(ToNativePath(from).CStr(), ToNativePath(to).CStr(), RENAME_EXCL) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "renamex_np no-replace failed", from, to)));
#else
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(
                MakeError(IOErrorCode::Unsupported, "atomic no-replace rename is unsupported on this platform", from, to)));
#endif
    }

    ResultVoid LocalFileSystem::ReplaceFile(
            const Path& source, const Path& destination, const ReplaceOptions& options) noexcept
    try
    {
        if (options.flushSource)
        {
            auto flushed = FlushPath(source, false);
            if (!flushed.has_value())
                return flushed;
        }

        Path parent;
        if (options.flushParentDirectory)
        {
            parent = destination.Parent();
            if (parent.IsEmpty())
                parent = Path {"."};
        }
        auto replaced = Rename(source, destination);
        if (!replaced.has_value() || !options.flushParentDirectory)
            return replaced;

        auto flushed = FlushPath(parent, true);
        if (!flushed)
            flushed.error().SetContext("destination replaced, directory flush failed", destination, parent);
        return flushed;
    } catch (const std::bad_alloc&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, ENOMEM});
    } catch (const std::length_error&)
    {
        return NGIN::Utilities::Unexpected<IOError>(IOError {IOErrorCode::SystemError, EOVERFLOW});
    }

    ResultVoid LocalFileSystem::CopyFile(const Path& from, const Path& to, const CopyOptions& options) noexcept
    {
        return CopyPathNative(from, to, options);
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
        std::vector<char> buffer(256, '\0');
        for (;;)
        {
            if (::getcwd(buffer.data(), buffer.size()) != nullptr)
                return Result<Path>(FromNativePath(std::string_view(buffer.data())));
            if (errno != ERANGE)
                return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "getcwd failed")));
            buffer.resize(buffer.size() * 2);
        }
    }

    ResultVoid LocalFileSystem::SetCurrentWorkingDirectory(const Path& path) noexcept
    {
        if (::chdir(ToNativePath(path).CStr()) == 0)
            return {};
        return ResultVoid(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "chdir failed", path)));
    }

    Result<Path> LocalFileSystem::TempDirectory() noexcept
    {
        const char* tempDir = std::getenv("TMPDIR");
        if (tempDir == nullptr || *tempDir == '\0')
            tempDir = "/tmp";
        return Result<Path>(FromNativePath(std::string_view(tempDir)));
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

        std::string nativeTemplate = ToNativePath(baseDirectory.Join(std::string(prefix) + "XXXXXX")).CStr();
        nativeTemplate.push_back('\0');
        char* created = ::mkdtemp(nativeTemplate.data());
        if (created == nullptr)
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "mkdtemp failed", baseDirectory)));
        return Result<Path>(FromNativePath(std::string_view(created)));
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

        std::string nativeTemplate = ToNativePath(baseDirectory.Join(std::string(prefix) + "XXXXXX")).CStr();
        nativeTemplate.push_back('\0');
        const int fd = ::mkstemp(nativeTemplate.data());
        if (fd < 0)
            return Result<Path>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "mkstemp failed", baseDirectory)));
        (void) ::close(fd);
        return Result<Path>(FromNativePath(std::string_view(nativeTemplate.data())));
    }

    Result<SpaceInfo> LocalFileSystem::GetSpaceInfo(const Path& path) noexcept
    {
        struct statvfs stats {};
        if (::statvfs(ToNativePath(path).CStr(), &stats) != 0)
            return Result<SpaceInfo>(NGIN::Utilities::Unexpected<IOError>(MakeErrnoError(errno, "statvfs failed", path)));

        SpaceInfo info;
        info.capacity  = static_cast<UInt64>(stats.f_blocks) * static_cast<UInt64>(stats.f_frsize);
        info.free      = static_cast<UInt64>(stats.f_bfree) * static_cast<UInt64>(stats.f_frsize);
        info.available = static_cast<UInt64>(stats.f_bavail) * static_cast<UInt64>(stats.f_frsize);
        return Result<SpaceInfo>(info);
    }

    namespace
    {
        struct LocalAsyncDirectoryState final
        {
            std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver {};
            std::unique_ptr<LocalDirectoryHandle>               handle {};
            Path                                                path {};
        };

        extern const AsyncDirectoryHandle::Operations LocalAsyncDirectoryOperations;

#if !defined(__linux__)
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
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, destination]() mutable noexcept {
                return detail::LocalAsyncFileReadSync(*state, destination);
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
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, source]() mutable noexcept {
                return detail::LocalAsyncFileWriteSync(*state, source);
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
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, offset, destination]() mutable noexcept {
                return detail::LocalAsyncFileReadAtSync(*state, offset, destination);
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
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state, offset, source]() mutable noexcept {
                return detail::LocalAsyncFileWriteAtSync(*state, offset, source);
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
            auto state      = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Flush);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return;
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state]() mutable noexcept {
                return detail::LocalAsyncFileFlushSync(*state);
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
            auto state      = std::static_pointer_cast<LocalAsyncFileState>(rawState);
            detail::FileOperationLease lease(*state, ctx, detail::FileOperationGate::Kind::Close);
            if (auto rejected = co_await lease)
            {
                co_await AsyncTaskVoid::FromCompletion(std::move(*rejected));
                co_return;
            }
            auto completion = co_await detail::DispatchToDriver(*state->driver, ctx, [state]() mutable noexcept {
                return detail::LocalAsyncFileCloseSync(*state);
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
            {
                return false;
            }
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
#endif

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
                return OpenAsyncPosixFile(resolvedPath, options);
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
            co_return MakeAsyncPosixFileHandle(state->driver, std::move(result).value());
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

#if !defined(__linux__)
    [[nodiscard]] AsyncFileHandle detail::MakeAsyncPosixFileHandle(
            std::shared_ptr<NGIN::IO::detail::FileSystemDriver> driver, OpenedAsyncPosixFile opened)
    {
        auto state        = std::make_shared<LocalAsyncFileState>(std::move(driver));
        state->path       = std::move(opened.path);
        state->canRead    = opened.canRead;
        state->canWrite   = opened.canWrite;
        state->appendMode = opened.appendMode;
        state->fd         = std::exchange(opened.fd, -1);
        return AsyncFileHandle(std::move(state), &LocalAsyncFileOperations);
    }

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
                    return detail::OpenAsyncPosixFile(path, options);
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
        {
            co_return NGIN::Utilities::Unexpected<IOError>(std::move(opened).error());
        }

        co_return detail::MakeAsyncPosixFileHandle(driver, std::move(opened).value());
    }
#endif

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
        {
            co_return NGIN::Utilities::Unexpected<IOError>(std::move(opened).error());
        }

        auto state    = std::make_shared<LocalAsyncDirectoryState>();
        state->driver = driver;
        state->handle = std::move(opened).value();
        state->path   = normalizedPath;
        co_return AsyncDirectoryHandle(std::move(state), &LocalAsyncDirectoryOperations);
    }
}// namespace NGIN::IO
