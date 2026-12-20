/// @file Framing.cpp
/// @brief Fragmented message and terminal stream behavior.
#include <NGIN/Execution/ThreadPoolScheduler.hpp>
#include <NGIN/Net/Transport/Filters/LengthPrefixedMessageStream.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <vector>

namespace
{
    using namespace NGIN;
    using namespace NGIN::Net;
    using Stream = Transport::Filters::LengthPrefixedMessageStream;

    struct Script final : Transport::IByteStream
    {
        enum class End
        {
            Eof,
            Error,
            Stop
        };
        std::vector<Byte> bytes;
        std::size_t       offset {};
        std::size_t       limit {SIZE_MAX};
        End               end {End::Eof};
        int               closes {};

        Async::Completion<UInt32, NetError> Finish() const
        {
            using Result = Async::Completion<UInt32, NetError>;
            if (end == End::Stop)
                return Result::Stopped();
            if (end == End::Error)
                return Result::DomainFailure(NetError {NetErrorCode::ConnectionReset});
            return Result::Success(0U);
        }

        Async::Task<UInt32, NetError> ReadAsync(Async::TaskContext&, ByteSpan destination, Async::CancellationToken) override
        {
            if (offset >= limit || offset == bytes.size())
                co_return Finish();
            destination.front() = bytes[offset++];
            co_return 1U;
        }

        Async::Task<UInt32, NetError> WriteAsync(Async::TaskContext&, ConstByteSpan source, Async::CancellationToken) override
        {
            if (bytes.size() >= limit)
                co_return Finish();
            bytes.push_back(source.front());
            co_return 1U;
        }

        NetExpected<void> Close() override
        {
            ++closes;
            return {};
        }
    };
}// namespace

TEST_CASE("Fragmented frames round trip and reject lost alignment", "[Net][Framing]")
{
    Execution::ThreadPoolScheduler pool {1};
    Async::TaskContext             ctx(pool);
    Stream                         stream(std::make_unique<Script>());
    auto&                          script = *static_cast<Script*>(stream.Inner());
    std::array<Byte, 5>            payload {Byte {0}, Byte {0}, Byte {0}, Byte {1}, Byte {'X'}};
    std::array<Byte, 5>            result {};
    Buffer                         buffer;
    buffer.data     = result.data();
    buffer.capacity = 5;
    auto read       = [&] { return Async::SyncWait(ctx, stream.ReadMessageAsync(ctx, buffer, {})); };
    auto write      = [&](ConstByteSpan data) { return Async::SyncWait(ctx, stream.WriteMessageAsync(ctx, data, {})); };
    REQUIRE(write({}).HasValue());
    REQUIRE(write(payload).HasValue());
    REQUIRE(write(payload).HasValue());
    REQUIRE(write(payload).HasValue());
    Async::CancellationSource canceled;
    canceled.Cancel();
    CHECK(Async::SyncWait(ctx, stream.ReadMessageAsync(ctx, buffer, canceled.GetToken())).IsStopped());
    buffer.size = 6;
    REQUIRE(read().Error().IsFault());
    CHECK(script.offset == 0);
    buffer.size = 0;
    REQUIRE(read().Value().empty());
    REQUIRE(read().Value().size() == 5);
    REQUIRE(result == payload);
    buffer.size     = 0;
    buffer.capacity = 4;
    REQUIRE(read().Error().DomainError().code == NetErrorCode::MessageTooLarge);
    CHECK(script.closes == 1);
    CHECK(read().Error().DomainError().code == NetErrorCode::Disconnected);
    CHECK(write(payload).Error().DomainError().code == NetErrorCode::Disconnected);
    CHECK(script.offset == 17);
    CHECK(stream.Close().has_value());
    CHECK(script.closes == 1);
}

TEST_CASE("Incomplete transfers preserve stop, EOF and error in either direction", "[Net][Framing]")
{
    Execution::ThreadPoolScheduler pool {1};
    Async::TaskContext             ctx(pool);
    for (auto end: {Script::End::Stop, Script::End::Eof, Script::End::Error})
        for (auto limit: {0U, 2U, 5U})
            for (bool writing: {false, true})
            {
                CAPTURE(limit, writing, end);
                Stream stream(std::make_unique<Script>());
                auto&  script = *static_cast<Script*>(stream.Inner());
                script.end    = end;
                script.limit  = limit;
                std::array<Byte, 2> data {};
                Buffer              buffer;
                buffer.data     = data.data();
                buffer.capacity = 2;
                auto check      = [&](auto result) {
                    if (end == Script::End::Stop)
                        REQUIRE(result.IsStopped());
                    else
                    {
                        REQUIRE(result.HasError());
                        REQUIRE(result.Error().IsDomainError());
                        CHECK(result.Error().DomainError().code == (end == Script::End::Eof ? NetErrorCode::Disconnected : NetErrorCode::ConnectionReset));
                    }
                };
                if (writing)
                    check(Async::SyncWait(ctx, stream.WriteMessageAsync(ctx, data, {})));
                else
                {
                    script.bytes = {Byte {}, Byte {}, Byte {}, Byte {2}, Byte {1}, Byte {2}};
                    check(Async::SyncWait(ctx, stream.ReadMessageAsync(ctx, buffer, {})));
                }
                CHECK(script.closes == (limit || end == Script::End::Eof ? 1 : 0));
                if (script.closes)
                {
                    CHECK(Async::SyncWait(ctx, stream.WriteMessageAsync(ctx, data, {})).Error().DomainError().code == NetErrorCode::Disconnected);
                    CHECK((writing ? script.bytes.size() : script.offset) == limit);
                }
            }
}
