/// @file WholeFile.cpp
/// @brief Scripted file transfers for whole-file convenience functions.
#include <NGIN/IO/FileSystemUtilities.hpp>
#include <NGIN/IO/VirtualFileSystem.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

namespace
{
    using namespace NGIN;
    using namespace NGIN::IO;
    auto Error(IOErrorCode code = IOErrorCode::NotSupported)
    {
        return Utilities::Unexpected<IOError>(IOError {code});
    }

    struct Script
    {
        std::string           contents;
        std::array<int, 3>    writes {3, 1, 4};
        UInt64                reportedSize {};
        UIntSize              transfers {}, offset {}, flushes {}, closes {}, replacements {}, removals {};
        bool                  failFlush {}, failReplace {}, directoryFlush {};
        FileAccess            access {};
        FileCreateDisposition disposition {};
    };

    struct Handle final : IFileHandle
    {
        explicit Handle(Script& script) : state(script) {}
        ~Handle() override { Close(); }
        Script& state;
        bool    open {true};
        void    Close() noexcept override
        {
            if (open)
                ++state.closes;
            open = false;
        }
        bool             IsOpen() const noexcept override { return open; }
        Result<UInt64>   Size() const noexcept override { return state.reportedSize; }
        Result<UIntSize> Read(std::span<Byte> destination) noexcept override
        {
            const auto count = std::min(destination.size(), state.contents.size() - state.offset);
            std::memcpy(destination.data(), state.contents.data() + state.offset, count);
            state.offset += count;
            return count;
        }
        Result<UIntSize> Write(std::span<const Byte> source) noexcept override
        {
            if (state.transfers >= state.writes.size())
                return Error();
            const auto scripted = state.writes[state.transfers++];
            if (scripted < 0)
                return Error(IOErrorCode::PermissionDenied);
            auto count = std::min(source.size(), static_cast<std::size_t>(scripted));
            state.contents.append(reinterpret_cast<const char*>(source.data()), count);
            return count;
        }
        ResultVoid Flush() noexcept override
        {
            ++state.flushes;
            if (state.failFlush)
                return Error(IOErrorCode::Busy);
            return {};
        }
        Result<UIntSize> ReadAt(UInt64, std::span<Byte>) noexcept override { return Error(); }
        Result<UIntSize> WriteAt(UInt64, std::span<const Byte>) noexcept override { return Error(); }
        ResultVoid       Seek(Int64, SeekOrigin) noexcept override { return Error(); }
        Result<UInt64>   Tell() const noexcept override { return Error(); }
        ResultVoid       SetSize(UInt64) noexcept override { return Error(); }
    };

    struct Files final : IFileSystem
    {
        Script             state;
        Result<FileHandle> OpenFile(const Path&, const FileOpenOptions& options) noexcept override
        {
            state.access      = options.access;
            state.disposition = options.disposition;
            state.offset      = 0;
            return FileHandle(std::make_unique<Handle>(state));
        }
        ResultVoid RemoveFile(const Path&, const RemoveOptions&) noexcept override
        {
            ++state.removals;
            return {};
        }
        ResultVoid ReplaceFile(const Path&, const Path&, const ReplaceOptions& options) noexcept override
        {
            ++state.replacements;
            state.directoryFlush = options.flushParentDirectory;
            if (state.failReplace)
                return Error(IOErrorCode::Unsupported);
            return {};
        }
        FileSystemCapabilities      GetCapabilities() const noexcept override { return {}; }
        Result<bool>                Exists(const Path&) noexcept override { return Error(); }
        Result<FileInfo>            GetInfo(const Path&, const MetadataOptions&) noexcept override { return Error(); }
        Result<Path>                Absolute(const Path&, const Path&) noexcept override { return Error(); }
        Result<Path>                Canonical(const Path&) noexcept override { return Error(); }
        Result<Path>                WeaklyCanonical(const Path&) noexcept override { return Error(); }
        Result<bool>                SameFile(const Path&, const Path&) noexcept override { return Error(); }
        Result<Path>                ReadSymlink(const Path&) noexcept override { return Error(); }
        ResultVoid                  CreateDirectory(const Path&, const DirectoryCreateOptions&) noexcept override { return Error(); }
        ResultVoid                  CreateDirectories(const Path&, const DirectoryCreateOptions&) noexcept override { return Error(); }
        ResultVoid                  CreateSymlink(const Path&, const Path&) noexcept override { return Error(); }
        ResultVoid                  CreateHardLink(const Path&, const Path&) noexcept override { return Error(); }
        ResultVoid                  SetPermissions(const Path&, const FilePermissions&, const SymlinkMode) noexcept override { return Error(); }
        ResultVoid                  RemoveDirectory(const Path&, const RemoveOptions&) noexcept override { return Error(); }
        Result<UInt64>              RemoveAll(const Path&, const RemoveOptions&) noexcept override { return Error(); }
        ResultVoid                  Rename(const Path&, const Path&) noexcept override { return Error(); }
        ResultVoid                  RenameNoReplace(const Path&, const Path&) noexcept override { return Error(); }
        ResultVoid                  CopyFile(const Path&, const Path&, const CopyOptions&) noexcept override { return Error(); }
        ResultVoid                  Move(const Path&, const Path&, const CopyOptions&) noexcept override { return Error(); }
        Result<DirectoryHandle>     OpenDirectory(const Path&) noexcept override { return Error(); }
        Result<FileView>            OpenFileView(const Path&) noexcept override { return Error(); }
        Result<DirectoryEnumerator> Enumerate(const Path&, const EnumerateOptions&) noexcept override { return Error(); }
        Result<Path>                CurrentWorkingDirectory() noexcept override { return Error(); }
        ResultVoid                  SetCurrentWorkingDirectory(const Path&) noexcept override { return Error(); }
        Result<Path>                TempDirectory() noexcept override { return Error(); }
        Result<Path>                CreateTempDirectory(const Path&, std::string_view) noexcept override { return Error(); }
        Result<Path>                CreateTempFile(const Path&, std::string_view) noexcept override { return Error(); }
        Result<SpaceInfo>           GetSpaceInfo(const Path&) noexcept override { return Error(); }
    };
}// namespace

TEST_CASE("A mount selection failure stops routing and preserves the error category")
{
    struct Mount final : IVirtualMount
    {
        MountPoint  point;
        Files       files;
        mutable int calls {};
        int         failure {};

        const MountPoint& GetMountPoint() const noexcept override { return point; }
        bool CanResolve(const Path&) const override
        {
            ++calls;
            if (failure == ENOMEM)
                throw std::bad_alloc {};
            if (failure == EOVERFLOW)
                throw std::length_error("mount");
            if (failure)
                throw std::runtime_error("mount");
            return true;
        }
        Result<Path>      Translate(const Path&) noexcept override { return Path {}; }
        Result<Path>      Virtualize(const Path&) noexcept override { return Path {}; }
        IFileSystem&      GetFileSystem() noexcept override { return files; }
        IAsyncFileSystem* GetAsyncFileSystem() noexcept override { return nullptr; }
    };

    VirtualFileSystem vfs;
    auto              first    = std::make_shared<Mount>();
    auto              fallback = std::make_shared<Mount>();
    first->point.priority       = 1;
    vfs.AddMount(fallback);
    vfs.AddMount(first);
    const Path path {"/file"};
    for (int failure: {ENOMEM, EOVERFLOW, -1})
    {
        first->failure = failure;
        auto result    = ReadAllText(vfs, path);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == IOErrorCode::SystemError);
        CHECK(result.error().systemCode == (failure == -1 ? 0 : failure));
        CHECK(fallback->calls == 0);
    }
    first->failure              = 0;
    first->files.state.contents = "ok";
    auto recovered              = ReadAllText(vfs, path);
    REQUIRE(recovered.has_value());
    CHECK(std::string_view(recovered->Data(), recovered->Size()) == "ok");
    CHECK(first->calls == 4);
    CHECK(fallback->calls == 0);
}

TEST_CASE("Append retries short writes and preserves the first error")
{
    Files files;
    auto& script    = files.state;
    script.contents = "prefix";
    const Path path {"log"};
    SECTION("all fragments")
    {
        REQUIRE(AppendAllText(files, path, "abcdefgh").has_value());
        CHECK(script.contents == "prefixabcdefgh");
        CHECK(script.transfers == 3);
        CHECK(script.flushes == 1);
    }
    SECTION("empty")
    {
        REQUIRE(AppendAllText(files, path, "").has_value());
        CHECK(script.transfers == 0);
        CHECK(script.flushes == 1);
    }
    SECTION("zero progress")
    {
        script.writes[1] = 0;
        CHECK(AppendAllText(files, path, "abcdefgh").error().code == IOErrorCode::SystemError);
        CHECK(script.contents == "prefixabc");
        CHECK(script.flushes == 0);
    }
    SECTION("late failure")
    {
        script.writes[2] = -1;
        CHECK(AppendAllText(files, path, "abcdefgh").error().code == IOErrorCode::PermissionDenied);
        CHECK(script.contents == "prefixabcd");
        CHECK(script.flushes == 0);
    }
    SECTION("flush failure")
    {
        script.failFlush = true;
        CHECK(AppendAllText(files, path, "abcdefgh").error().code == IOErrorCode::Busy);
        CHECK(script.contents == "prefixabcdefgh");
    }
    CHECK(script.access == FileAccess::Append);
    CHECK(script.disposition == FileCreateDisposition::OpenAlways);
    CHECK(script.closes == 1);
}

TEST_CASE("Whole-file reads follow EOF and reject unrepresentable sizes before allocation")
{
    Files      files;
    auto&      script = files.state;
    const Path path {"data"};
    script.reportedSize = UINT64_MAX;
    auto oversized      = ReadAllText(files, path);
    REQUIRE_FALSE(oversized.has_value());
    CHECK(oversized.error().systemCode == EOVERFLOW);
    CHECK(script.closes == 1);
    for (auto size: {0U, 2U, 135000U})
    {
        script.contents.assign(size, 'q');
        script.reportedSize = 16;
        auto text           = ReadAllText(files, path);
        REQUIRE(text.has_value());
        CHECK(std::string_view(text->Data(), text->Size()) == script.contents);
    }
    CHECK(script.closes == 4);
}

TEST_CASE("Atomic writes flush only the file and clean up before failed replacement")
{
    Files files;
    auto& script = files.state;
    SECTION("durable")
    {
        CHECK(WriteAllTextAtomic(files, Path {"log"}, "abcdefgh").has_value());
        CHECK(script.flushes == 1);
        CHECK(script.replacements == 1);
        CHECK_FALSE(script.directoryFlush);
        CHECK(script.removals == 0);
    }
    SECTION("flush failure")
    {
        script.failFlush = true;
        CHECK_FALSE(WriteAllTextAtomic(files, Path {"log"}, "abcdefgh").has_value());
        CHECK(script.replacements == 0);
        CHECK(script.removals == 1);
    }
    SECTION("replacement failure")
    {
        script.failReplace = true;
        CHECK_FALSE(WriteAllTextAtomic(files, Path {"log"}, "abcdefgh", {.bestEffortDurable = false}).has_value());
        CHECK(script.flushes == 0);
        CHECK(script.removals == 1);
    }
    CHECK(script.closes == 1);
}

#if defined(NGIN_TEST_LINUX_FILE_LIMITS)
#include <NGIN/IO/LocalFileSystem.hpp>
#include <csignal>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
    thread_local int  allocationsBeforeFailure = -1;
    thread_local bool failDirectoryFlush       = false;
}// namespace

extern "C" int __real_posix_memalign(void**, std::size_t, std::size_t);
extern "C" int __wrap_posix_memalign(void** ptr, std::size_t alignment, std::size_t size)
{
    if (allocationsBeforeFailure >= 0 && allocationsBeforeFailure-- == 0)
        return ENOMEM;
    return __real_posix_memalign(ptr, alignment, size);
}

extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd)
{
    struct stat status {};
    if (failDirectoryFlush && ::fstat(fd, &status) == 0 && S_ISDIR(status.st_mode))
    {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

TEST_CASE("Whole-file reserve, growth, conversion and diagnostics tolerate exhaustion")
{
    Files      files;
    const Path path {"short"};
    files.state.contents.assign(4096, 'z');
    for (auto reported: {32U, 4096U})
    {
        files.state.reportedSize = reported;
        for (auto fail: {0, 1})
        {
            allocationsBeforeFailure = fail;
            auto result              = ReadAllText(files, path);
            allocationsBeforeFailure = -1;
            REQUIRE_FALSE(result.has_value());
            CHECK(result.error().systemCode == ENOMEM);
            REQUIRE(ReadAllText(files, path).has_value());
        }
    }
    CHECK(files.state.closes == 8);
    const Path longPath {std::string(256, 'x')};
    IOError    diagnostic {IOErrorCode::NotFound, ENOENT};
    allocationsBeforeFailure = 0;
    diagnostic.SetContext("open failed", longPath);
    allocationsBeforeFailure = -1;
    CHECK(diagnostic.code == IOErrorCode::NotFound);
    CHECK(diagnostic.systemCode == ENOENT);
}

TEST_CASE("A real short append reports failure and a sparse read returns ENOMEM")
{
    LocalFileSystem files;
    auto            directory = files.CreateTempDirectory();
    REQUIRE(directory.has_value());
    const auto text   = directory->Join("log");
    const auto sparse = directory->Join("sparse");
    REQUIRE(AppendAllText(files, text, "").has_value());
    REQUIRE(WriteAllText(files, sparse, "").has_value());
    REQUIRE(::truncate(sparse.ToNative().CStr(), 128 * 1024 * 1024) == 0);
    const auto child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0)
    {
        std::signal(SIGXFSZ, SIG_IGN);
        const rlimit limit {4, 4};
        const rlimit memory {64 * 1024 * 1024, 64 * 1024 * 1024};
        if (::setrlimit(RLIMIT_FSIZE, &limit) || ::setrlimit(RLIMIT_AS, &memory))
            ::_exit(2);
        auto appended = AppendAllText(files, text, "abcdefgh");
        auto read     = ReadAllText(files, sparse);
        auto small    = ReadAllText(files, text);
        ::_exit(!appended && !read && read.error().systemCode == ENOMEM && small && small->Size() == 4 ? 0 : 3);
    }
    int status {};
    REQUIRE(::waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    REQUIRE(files.RemoveAll(*directory).has_value());
}

TEST_CASE("Directory flush failure reports an already replaced destination")
{
    LocalFileSystem files;
    auto            directory = files.CreateTempDirectory();
    REQUIRE(directory.has_value());
    const auto destination = directory->Join("log");
    const auto source      = directory->Join("new");
    REQUIRE(WriteAllText(files, destination, "old"));
    REQUIRE(WriteAllText(files, source, "new"));
    failDirectoryFlush = true;
    auto result        = files.ReplaceFile(source, destination, {.flushParentDirectory = true});
    failDirectoryFlush = false;
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().path.View() == destination.View());
    CHECK(result.error().systemCode == EIO);
    CHECK_FALSE(files.Exists(source).value());
    auto text = ReadAllText(files, destination);
    REQUIRE(text.has_value());
    CHECK(std::string_view(text->Data(), text->Size()) == "new");
    REQUIRE(files.RemoveAll(*directory).has_value());
}
#endif
