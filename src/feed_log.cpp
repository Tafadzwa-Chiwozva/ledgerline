#include "ledgerline/feed_log.hpp"

#include "ledgerline/feed_parse.hpp"

#include <cstring>
#include <limits>
#include <vector>

namespace ledgerline {
namespace {

void storeU32(char* dest, std::uint32_t value) {
    dest[0] = static_cast<char>(value & 0xffu);
    dest[1] = static_cast<char>((value >> 8) & 0xffu);
    dest[2] = static_cast<char>((value >> 16) & 0xffu);
    dest[3] = static_cast<char>((value >> 24) & 0xffu);
}

void storeU64(char* dest, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        dest[i] = static_cast<char>((value >> (8 * i)) & 0xffu);
    }
}

std::uint32_t loadU32(const unsigned char* src) {
    return static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1]) << 8) |
           (static_cast<std::uint32_t>(src[2]) << 16) | (static_cast<std::uint32_t>(src[3]) << 24);
}

std::uint64_t loadU64(const unsigned char* src) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(src[i]) << (8 * i);
    }
    return value;
}

}  // namespace

bool FeedLogWriter::open(const std::string& path) {
    out_.open(path, std::ios::binary | std::ios::trunc);
    if (!out_) {
        return false;
    }
    char header[8];
    header[0] = 'L';
    header[1] = 'L';
    header[2] = 'F';
    header[3] = '3';
    storeU32(header + 4, 1);
    out_.write(header, 8);
    bytes_ = 8;
    return static_cast<bool>(out_);
}

bool FeedLogWriter::write(std::uint64_t recvNs, const char* data, std::uint32_t nbytes) {
    if (!out_ || data == nullptr) {
        return false;
    }
    char prefix[12];
    storeU32(prefix, nbytes);
    storeU64(prefix + 4, recvNs);
    out_.write(prefix, 12);
    out_.write(data, static_cast<std::streamsize>(nbytes));
    bytes_ += 12u + nbytes;
    return static_cast<bool>(out_);
}

void FeedLogWriter::close() {
    out_.close();
}

bool readFeedLog(const std::string& path,
                 const std::function<bool(std::uint64_t, std::string_view)>& onRecord,
                 std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open log";
        return false;
    }
    char header[8];
    in.read(header, 8);
    if (in.gcount() != 8 || header[0] != 'L' || header[1] != 'L' || header[2] != 'F' ||
        header[3] != '3' || loadU32(reinterpret_cast<const unsigned char*>(header + 4)) != 1u) {
        error = "bad log header";
        return false;
    }
    std::vector<char> payload;
    while (in) {
        unsigned char prefix[12];
        in.read(reinterpret_cast<char*>(prefix), 12);
        if (in.gcount() == 0) {
            break;
        }
        if (in.gcount() != 12) {
            error = "truncated record header";
            return false;
        }
        const std::uint32_t nbytes = loadU32(prefix);
        const std::uint64_t recvNs = loadU64(prefix + 4);
        payload.resize(nbytes);
        if (nbytes > 0) {
            in.read(payload.data(), static_cast<std::streamsize>(nbytes));
            if (static_cast<std::uint32_t>(in.gcount()) != nbytes) {
                error = "truncated record";
                return false;
            }
        }
        if (!onRecord(recvNs, std::string_view(payload.data(), payload.size()))) {
            error = "reader stopped";
            return false;
        }
    }
    return true;
}

FeedReplayResult replayFeedLog(const std::string& path, const std::string& product) {
    FeedReplayResult result;
    FeedController controller(product);
    FeedParser parser;
    std::string error;
    const bool read = readFeedLog(
        path,
        [&](std::uint64_t, std::string_view payload) {
            const ParsedEnvelope envelope = parser.parse(payload.data(), payload.size());
            const FeedDecision decision = controller.onEnvelope(envelope);
            if (decision.resubscribe || decision.anomaly == FeedAnomaly::Gap ||
                decision.anomaly == FeedAnomaly::Malformed ||
                decision.anomaly == FeedAnomaly::Crossed) {
                result.reason = "replay saw an anomaly";
                return false;
            }
            return true;
        },
        error);
    result.stats = controller.stats();
    result.live = controller.live();
    if (!read) {
        if (result.reason.empty()) {
            result.reason = error;
        }
        return result;
    }
    if (!controller.live()) {
        result.reason = "replay ended before a snapshot";
        return result;
    }
    result.digest = bookDigestHex(controller.book());
    result.ok = true;
    return result;
}

}  // namespace ledgerline
