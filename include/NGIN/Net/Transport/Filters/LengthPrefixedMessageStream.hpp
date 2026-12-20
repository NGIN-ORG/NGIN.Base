/// @file LengthPrefixedMessageStream.hpp
/// @brief Length-prefixed message framing over an IByteStream.
#pragma once

#include <array>
#include <cstddef>
#include <limits>
#include <memory>

#include <NGIN/Async/Task.hpp>
#include <NGIN/Net/Transport/IByteStream.hpp>
#include <NGIN/Net/Types/Buffer.hpp>
#include <NGIN/Net/Types/NetError.hpp>

namespace NGIN::Net::Transport::Filters
{
    /// @brief Framing filter that prefixes each message with a 32-bit big-endian length.
    /// @details Serialize all operations including Close and keep the stream and
    /// borrowed buffers alive until completion. An incomplete frame or EOF closes
    /// both directions. Later operations report Disconnected. Cancellation before
    /// any bytes transfer leaves framing intact.
    class LengthPrefixedMessageStream final
    {
    public:
        static constexpr std::size_t LengthBytes = 4;

        /// @brief Takes ownership of the underlying byte stream.
        explicit LengthPrefixedMessageStream(std::unique_ptr<IByteStream> inner) noexcept
            : m_inner(std::move(inner))
        {
        }

        /// @brief Returns the underlying stream, or null when this filter is empty.
        [[nodiscard]] IByteStream* Inner() noexcept { return m_inner.get(); }
        /// @brief Returns the underlying stream, or null when this filter is empty.
        [[nodiscard]] const IByteStream* Inner() const noexcept { return m_inner.get(); }

        /// @brief Writes one message preceded by a 32-bit big-endian byte length.
        NGIN::Async::Task<void, NGIN::Net::NetError> WriteMessageAsync(NGIN::Async::TaskContext&      ctx,
                                                                       NGIN::Net::ConstByteSpan       message,
                                                                       NGIN::Async::CancellationToken token)
        {
            if (!m_inner)
            {
                co_await NGIN::Async::Faulted(
                        NGIN::Async::MakeAsyncFault(NGIN::Async::AsyncFaultCode::InvalidTaskUsage));
                co_return;
            }

            if (m_closed)
                co_await NGIN::Async::DomainFailure(NetError {NetErrorCode::Disconnected});
            if (token.IsCancellationRequested())
                co_await NGIN::Async::Stopped(token.GetStopReason());
            if (message.size() > std::numeric_limits<NGIN::UInt32>::max())
            {
                co_await NGIN::Async::DomainFailure(
                        NGIN::Net::NetError {NGIN::Net::NetErrorCode::MessageTooLarge, 0});
                co_return;
            }

            std::array<NGIN::Byte, LengthBytes> header {};
            EncodeLength(static_cast<NGIN::UInt32>(message.size()), header);

            Frame frame {*this};
            co_await WriteAll(ctx, *m_inner, header, token, frame);
            co_await WriteAll(ctx, *m_inner, message, token, frame);
            frame.incomplete = false;
            co_return;
        }

        /// @brief Reads one length-prefixed message into caller-owned buffer storage.
        /// @return A view borrowing @p messageBuffer until that buffer is reused or released.
        NGIN::Async::Task<NGIN::Net::ConstByteSpan, NGIN::Net::NetError> ReadMessageAsync(NGIN::Async::TaskContext&      ctx,
                                                                                          NGIN::Net::Buffer&             messageBuffer,
                                                                                          NGIN::Async::CancellationToken token)
        {
            using Outcome = NGIN::Async::Completion<ConstByteSpan, NetError>;
            if (m_closed)
                co_return Outcome::DomainFailure(NetError {NetErrorCode::Disconnected});
            if (!m_inner || (!messageBuffer.data && messageBuffer.capacity) || messageBuffer.size > messageBuffer.capacity)
                co_return Outcome::Faulted(NGIN::Async::MakeAsyncFault(NGIN::Async::AsyncFaultCode::InvalidTaskUsage));
            if (token.IsCancellationRequested())
                co_return Outcome::Stopped(token.GetStopReason());

            Frame                               frame {*this};
            std::array<NGIN::Byte, LengthBytes> header {};
            co_await ReadExact(ctx, *m_inner, header, token, frame);
            const NGIN::UInt32 messageSize = DecodeLength(header);
            if (messageBuffer.capacity < messageSize)
                co_return Outcome::DomainFailure(NetError {NetErrorCode::MessageTooLarge});

            messageBuffer.size = 0;
            if (messageSize)
                co_await ReadExact(ctx, *m_inner, ByteSpan {messageBuffer.data, messageSize}, token, frame);
            frame.incomplete   = false;
            messageBuffer.size = messageSize;
            co_return NGIN::Net::ConstByteSpan {messageBuffer.data, messageSize};
        }

        /// @brief Closes the underlying stream.
        NGIN::Net::NetExpected<void> Close()
        {
            if (!m_inner)
            {
                return NGIN::Utilities::Unexpected(NGIN::Net::NetError {NGIN::Net::NetErrorCode::Unknown, 0});
            }
            if (m_closed)
                return {};
            m_closed = true;
            return m_inner->Close();
        }

    private:
        struct Frame
        {
            LengthPrefixedMessageStream& owner;
            bool                         incomplete {false};

            ~Frame()
            {
                if (incomplete)
                {
                    try
                    {
                        (void) owner.Close();
                    } catch (...)
                    {
                        // Closing must preserve the transfer's terminal outcome.
                    }
                }
            }
        };

        static void EncodeLength(NGIN::UInt32 length, std::array<NGIN::Byte, LengthBytes>& header) noexcept
        {
            header[0] = static_cast<NGIN::Byte>((length >> 24) & 0xFF);
            header[1] = static_cast<NGIN::Byte>((length >> 16) & 0xFF);
            header[2] = static_cast<NGIN::Byte>((length >> 8) & 0xFF);
            header[3] = static_cast<NGIN::Byte>(length & 0xFF);
        }

        static NGIN::UInt32 DecodeLength(const std::array<NGIN::Byte, LengthBytes>& header) noexcept
        {
            const NGIN::UInt32 b0 = static_cast<NGIN::UInt32>(std::to_integer<NGIN::UInt8>(header[0]));
            const NGIN::UInt32 b1 = static_cast<NGIN::UInt32>(std::to_integer<NGIN::UInt8>(header[1]));
            const NGIN::UInt32 b2 = static_cast<NGIN::UInt32>(std::to_integer<NGIN::UInt8>(header[2]));
            const NGIN::UInt32 b3 = static_cast<NGIN::UInt32>(std::to_integer<NGIN::UInt8>(header[3]));
            return (b0 << 24) | (b1 << 16) | (b2 << 8) | b3;
        }

        static NGIN::Async::Task<void, NGIN::Net::NetError> WriteAll(NGIN::Async::TaskContext&      ctx,
                                                                     IByteStream&                   stream,
                                                                     NGIN::Net::ConstByteSpan       data,
                                                                     NGIN::Async::CancellationToken token, Frame& frame)
        {
            std::size_t offset = 0;
            while (offset < data.size())
            {
                const NGIN::UInt32 bytes = co_await stream.WriteAsync(ctx, data.subspan(offset), token);
                frame.incomplete         = true;
                if (bytes == 0)
                {
                    co_await NGIN::Async::DomainFailure(
                            NGIN::Net::NetError {NGIN::Net::NetErrorCode::Disconnected, 0});
                    co_return;
                }
                offset += bytes;
            }
            co_return;
        }

        static NGIN::Async::Task<void, NGIN::Net::NetError> ReadExact(NGIN::Async::TaskContext&      ctx,
                                                                      IByteStream&                   stream,
                                                                      NGIN::Net::ByteSpan            destination,
                                                                      NGIN::Async::CancellationToken token, Frame& frame)
        {
            std::size_t offset = 0;
            while (offset < destination.size())
            {
                const NGIN::UInt32 bytes = co_await stream.ReadAsync(ctx, destination.subspan(offset), token);
                frame.incomplete         = true;
                if (bytes == 0)
                {
                    co_await NGIN::Async::DomainFailure(
                            NGIN::Net::NetError {NGIN::Net::NetErrorCode::Disconnected, 0});
                    co_return;
                }
                offset += bytes;
            }
            co_return;
        }

        std::unique_ptr<IByteStream> m_inner {};
        bool                         m_closed {false};
    };
}// namespace NGIN::Net::Transport::Filters
