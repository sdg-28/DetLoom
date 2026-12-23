#pragma once

#include "detloom/task.hpp"
#include "detloom/tcp.hpp"

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace detloom::rpc {

inline constexpr size_t kDefaultMaxFrameBytes = 4u * 1024u * 1024u;
inline constexpr size_t kRpcHeaderBytes = 12u;

struct RpcMessage {
    uint32_t method = 0;
    uint64_t request_id = 0;
    std::string body;

    std::string encode() const {
        std::string out;
        out.resize(kRpcHeaderBytes + body.size());
        auto* p = reinterpret_cast<uint8_t*>(out.data());
        p[0] = static_cast<uint8_t>((method >> 24) & 0xFFu);
        p[1] = static_cast<uint8_t>((method >> 16) & 0xFFu);
        p[2] = static_cast<uint8_t>((method >> 8) & 0xFFu);
        p[3] = static_cast<uint8_t>(method & 0xFFu);
        for (int i = 0; i < 8; ++i) {
            p[4 + i] = static_cast<uint8_t>((request_id >> (56 - i * 8)) & 0xFFu);
        }
        if (!body.empty()) {
            std::memcpy(out.data() + kRpcHeaderBytes, body.data(), body.size());
        }
        return out;
    }

    static std::optional<RpcMessage> decode(std::string_view frame) {
        if (frame.size() < kRpcHeaderBytes) return std::nullopt;
        const auto* p = reinterpret_cast<const uint8_t*>(frame.data());
        RpcMessage msg;
        msg.method = (static_cast<uint32_t>(p[0]) << 24) |
                     (static_cast<uint32_t>(p[1]) << 16) |
                     (static_cast<uint32_t>(p[2]) << 8) |
                     static_cast<uint32_t>(p[3]);
        uint64_t id = 0;
        for (int i = 0; i < 8; ++i) {
            id = (id << 8) | static_cast<uint64_t>(p[4 + i]);
        }
        msg.request_id = id;
        msg.body.assign(frame.data() + kRpcHeaderBytes, frame.size() - kRpcHeaderBytes);
        return msg;
    }
};

namespace detail {

inline void append_u32_be(std::string& dst, uint32_t v) {
    dst.push_back(static_cast<char>((v >> 24) & 0xFFu));
    dst.push_back(static_cast<char>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<char>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<char>(v & 0xFFu));
}

inline uint32_t read_u32_be(const char* src) {
    const auto* p = reinterpret_cast<const uint8_t*>(src);
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

} // namespace detail

inline std::string encode_frame(std::string_view payload) {
    if (payload.size() > std::numeric_limits<uint32_t>::max()) {
        throw std::length_error("DetLoom rpc::encode_frame: payload exceeds 4 GiB uint32 length prefix");
    }
    std::string framed;
    framed.reserve(4u + payload.size());
    detail::append_u32_be(framed, static_cast<uint32_t>(payload.size()));
    framed.append(payload.data(), payload.size());
    return framed;
}

// Streaming 4-byte big-endian length-prefixed frame decoder with amortized O(1) cursor reads.
// Works cleanly inside any TcpStream read loop with arbitrary chunk boundaries.
class FrameDecoder {
public:
    explicit FrameDecoder(size_t max_frame_bytes = kDefaultMaxFrameBytes)
        : max_frame_bytes_(max_frame_bytes) {}

    void feed(std::string_view chunk) {
        if (chunk.empty()) return;
        buf_.append(chunk.data(), chunk.size());
    }

    // Returns the next complete frame payload, or std::nullopt if more bytes are needed
    // or if an error state (`oversized()` / `malformed()`) has been entered.
    std::optional<std::string> next_frame() {
        if (oversized_ || malformed_) return std::nullopt;
        const size_t avail = buf_.size() - read_offset_;
        if (avail < 4u) return std::nullopt;

        const uint32_t len = detail::read_u32_be(buf_.data() + read_offset_);
        if (len > max_frame_bytes_) {
            oversized_ = true;
            return std::nullopt;
        }
        const size_t total = 4u + static_cast<size_t>(len);
        if (avail < total) {
            return std::nullopt;
        }

        std::string payload = buf_.substr(read_offset_ + 4u, len);
        read_offset_ += total;
        compact_if_needed();
        return payload;
    }

    // Decodes the next RPC frame. Sets `malformed()` if a complete frame is shorter than
    // the 12-byte RPC header (distinct from incomplete buffering).
    std::optional<RpcMessage> next_rpc() {
        auto frame = next_frame();
        if (!frame.has_value()) return std::nullopt;
        auto msg = RpcMessage::decode(*frame);
        if (!msg.has_value()) {
            malformed_ = true;
            return std::nullopt;
        }
        return msg;
    }

    bool oversized() const noexcept { return oversized_; }
    bool malformed() const noexcept { return malformed_; }
    bool has_error() const noexcept { return oversized_ || malformed_; }
    size_t buffered_bytes() const noexcept { return buf_.size() - read_offset_; }

    void clear() {
        buf_.clear();
        read_offset_ = 0;
        oversized_ = false;
        malformed_ = false;
    }

private:
    void compact_if_needed() {
        if (read_offset_ == buf_.size()) {
            buf_.clear();
            read_offset_ = 0;
        } else if (read_offset_ >= 4096u && read_offset_ * 2u >= buf_.size()) {
            buf_.erase(0, read_offset_);
            read_offset_ = 0;
        }
    }

    size_t max_frame_bytes_;
    std::string buf_;
    size_t read_offset_ = 0;
    bool oversized_ = false;
    bool malformed_ = false;
};

// Direct coroutine awaiter writing a 4-byte big-endian length prefix + payload onto a TcpStream.
// Note: `TcpWriteResult::bytes_written` includes the 4-byte length prefix header (i.e. payload.size() + 4).
// Safely returns `TcpError::BrokenPipe` if `stream` is null.
struct WriteFrameAwaiter {
    std::shared_ptr<TcpStream> stream;
    std::optional<TcpStream::WriteAwaiter> inner;

    WriteFrameAwaiter(std::shared_ptr<TcpStream> s, std::string_view payload,
                      std::optional<Duration> timeout = std::nullopt)
        : stream(std::move(s)) {
        if (stream) {
            inner.emplace(stream->write(encode_frame(payload), timeout));
        }
    }

    void set_cancel_hook(CancelHookSlot slot) {
        if (inner.has_value()) inner->set_cancel_hook(std::move(slot));
    }
    void set_race_context(RaceContext ctx) {
        if (inner.has_value()) inner->set_race_context(std::move(ctx));
    }

    bool await_ready() noexcept { return !inner.has_value() || inner->await_ready(); }
    void await_suspend(std::coroutine_handle<> h) {
        if (inner.has_value()) inner->await_suspend(h);
    }
    TcpWriteResult await_resume() noexcept {
        if (!inner.has_value()) return TcpWriteResult{0, TcpError::BrokenPipe};
        return inner->await_resume();
    }
};

inline WriteFrameAwaiter write_frame(std::shared_ptr<TcpStream> stream,
                                     std::string_view payload,
                                     std::optional<Duration> timeout = std::nullopt) {
    return WriteFrameAwaiter(std::move(stream), payload, timeout);
}

inline WriteFrameAwaiter send_rpc(std::shared_ptr<TcpStream> stream,
                                  const RpcMessage& msg,
                                  std::optional<Duration> timeout = std::nullopt) {
    const std::string encoded = msg.encode();
    return WriteFrameAwaiter(std::move(stream), encoded, timeout);
}

struct FrameReadResult {
    std::string payload;
    TcpError error = TcpError::Ok;
    bool eof = false;
    bool protocol_error = false;

    bool ok() const noexcept { return error == TcpError::Ok && !eof && !protocol_error; }
};

struct RpcReadResult {
    std::optional<RpcMessage> message;
    TcpError error = TcpError::Ok;
    bool eof = false;
    bool protocol_error = false;

    bool ok() const noexcept { return error == TcpError::Ok && !eof && !protocol_error && message.has_value(); }
};

// Symmetric async framed reader over TcpStream with accurate overall deadline tracking.
inline ValueTask<FrameReadResult> read_frame(std::shared_ptr<TcpStream> stream,
                                             FrameDecoder& decoder,
                                             std::optional<Duration> timeout = std::nullopt,
                                             size_t chunk_size = 4096) {
    if (!stream) {
        co_return FrameReadResult{{}, TcpError::Closed, false, false};
    }
    if (auto f = decoder.next_frame(); f.has_value()) {
        co_return FrameReadResult{std::move(*f), TcpError::Ok, false, false};
    }
    if (decoder.has_error()) {
        co_return FrameReadResult{{}, TcpError::Ok, false, true};
    }

    const std::optional<TimePoint> deadline =
        timeout.has_value() ? std::optional<TimePoint>(stream->now() + *timeout) : std::nullopt;
    const size_t read_sz = chunk_size == 0 ? 4096u : chunk_size;

    while (true) {
        std::optional<Duration> rem;
        if (deadline.has_value()) {
            const TimePoint now = stream->now();
            if (now >= *deadline) {
                co_return FrameReadResult{{}, TcpError::TimedOut, false, false};
            }
            rem = *deadline - now;
        }

        auto r = co_await stream->read(read_sz, rem);
        if (!r.ok()) {
            co_return FrameReadResult{{}, r.error, false, false};
        }
        if (r.eof) {
            const bool truncated = decoder.buffered_bytes() > 0;
            co_return FrameReadResult{{}, TcpError::Ok, true, truncated};
        }
        decoder.feed(r.data);
        if (auto f = decoder.next_frame(); f.has_value()) {
            co_return FrameReadResult{std::move(*f), TcpError::Ok, false, false};
        }
        if (decoder.has_error()) {
            co_return FrameReadResult{{}, TcpError::Ok, false, true};
        }
    }
}

inline ValueTask<RpcReadResult> recv_rpc(std::shared_ptr<TcpStream> stream,
                                         FrameDecoder& decoder,
                                         std::optional<Duration> timeout = std::nullopt,
                                         size_t chunk_size = 4096) {
    auto fr = co_await read_frame(std::move(stream), decoder, timeout, chunk_size);
    if (!fr.ok()) {
        co_return RpcReadResult{std::nullopt, fr.error, fr.eof, fr.protocol_error};
    }
    auto msg = RpcMessage::decode(fr.payload);
    if (!msg.has_value()) {
        co_return RpcReadResult{std::nullopt, TcpError::Ok, false, true};
    }
    co_return RpcReadResult{std::move(msg), TcpError::Ok, false, false};
}

} // namespace detloom::rpc
