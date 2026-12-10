#pragma once

#include "ledgerline/messages.hpp"
#include "ledgerline/sha256.hpp"

#include <cstddef>
#include <cstdint>

namespace ledgerline {

// Canonical event encoding. One line per event, no spaces, newline terminated.
// This byte string is what replay hashes. It is intentionally not the flash1
// harness line format: that hash is defined by their serializer.

namespace detail {

inline char* writeChar(char* p, char c) {
    *p = c;
    return p + 1;
}

inline char* writeU64(char* p, std::uint64_t value) {
    char tmp[20];
    int n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + static_cast<int>(value % 10u));
        value /= 10u;
    } while (value != 0);
    while (n > 0) {
        *p++ = tmp[--n];
    }
    return p;
}

inline char* writeI64(char* p, std::int64_t value) {
    if (value < 0) {
        *p++ = '-';
        const auto neg = static_cast<std::uint64_t>(-(value + 1)) + 1u;
        return writeU64(p, neg);
    }
    return writeU64(p, static_cast<std::uint64_t>(value));
}

}  // namespace detail

inline void appendCanonical(Sha256& sha, const Event& event) {
    char buf[160];
    char* p = buf;
    switch (event.kind) {
        case EventKind::Ack:
            p = detail::writeChar(p, 'A');
            break;
        case EventKind::Trade:
            p = detail::writeChar(p, 'T');
            break;
        case EventKind::Cancel:
            p = detail::writeChar(p, 'C');
            break;
        case EventKind::Modify:
            p = detail::writeChar(p, 'M');
            break;
        case EventKind::Reject:
            p = detail::writeChar(p, 'R');
            break;
    }
    p = detail::writeChar(p, ',');
    p = detail::writeU64(p, event.sequence);
    if (event.kind == EventKind::Reject) {
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, event.orderId);
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, static_cast<std::uint64_t>(event.reason));
    } else if (event.kind == EventKind::Trade) {
        p = detail::writeChar(p, ',');
        p = detail::writeI64(p, event.price.raw());
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, event.quantity);
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, event.makerId);
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, event.takerId);
    } else {
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, static_cast<std::uint64_t>(event.side));
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, event.orderId);
        p = detail::writeChar(p, ',');
        p = detail::writeI64(p, event.price.raw());
        p = detail::writeChar(p, ',');
        p = detail::writeU64(p, event.quantity);
    }
    p = detail::writeChar(p, '\n');
    sha.update(reinterpret_cast<const std::uint8_t*>(buf), static_cast<std::size_t>(p - buf));
}

struct HashingSink {
    Sha256& sha;
    std::uint64_t count = 0;

    void on(const Event& event) noexcept {
        appendCanonical(sha, event);
        ++count;
    }
};

}  // namespace ledgerline
