#include "ledgerline/replay.hpp"

#include "ledgerline/canonical.hpp"
#include "ledgerline/order_book.hpp"

#include <cctype>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ledgerline {
namespace {

std::string_view trim(std::string_view in) {
    while (!in.empty() && std::isspace(static_cast<unsigned char>(in.front())) != 0) {
        in.remove_prefix(1);
    }
    while (!in.empty() && std::isspace(static_cast<unsigned char>(in.back())) != 0) {
        in.remove_suffix(1);
    }
    return in;
}

std::optional<std::uint64_t> parseU64(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (value > (UINT64_MAX - digit) / 10u) {
            return std::nullopt;
        }
        value = value * 10u + digit;
    }
    return value;
}

std::optional<Price> parsePrice(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    bool neg = false;
    if (text.front() == '-') {
        neg = true;
        text.remove_prefix(1);
        if (text.empty()) {
            return std::nullopt;
        }
    }
    const auto dot = text.find('.');
    if (dot == std::string_view::npos) {
        const auto whole = parseU64(text);
        if (!whole || *whole > static_cast<std::uint64_t>(INT64_MAX)) {
            return std::nullopt;
        }
        const auto raw = static_cast<Price::RawType>(*whole);
        return Price::fromRaw(neg ? -raw : raw);
    }
    const auto wholeText = text.substr(0, dot);
    const auto fracText = text.substr(dot + 1);
    if (fracText.size() > 8) {
        return std::nullopt;
    }
    for (char ch : fracText) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
    }
    const auto whole = wholeText.empty() ? std::optional<std::uint64_t>{0} : parseU64(wholeText);
    if (!whole) {
        return std::nullopt;
    }
    std::uint64_t frac = 0;
    if (!fracText.empty()) {
        std::string digits(fracText);
        while (digits.size() < 8) {
            digits.push_back('0');
        }
        const auto parsed = parseU64(digits);
        if (!parsed) {
            return std::nullopt;
        }
        frac = *parsed;
    }
    if (*whole > static_cast<std::uint64_t>(INT64_MAX / Price::MULTIPLIER)) {
        return std::nullopt;
    }
    const auto raw =
        static_cast<Price::RawType>(*whole) * Price::MULTIPLIER + static_cast<Price::RawType>(frac);
    return Price::fromRaw(neg ? -raw : raw);
}

std::optional<Side> parseSide(std::string_view text) {
    if (text == "B" || text == "BUY" || text == "b") {
        return Side::Buy;
    }
    if (text == "S" || text == "SELL" || text == "A" || text == "s") {
        return Side::Ask;
    }
    return std::nullopt;
}

std::optional<TimeInForce> parseTif(std::string_view text) {
    if (text == "GTC") {
        return TimeInForce::GTC;
    }
    if (text == "IOC") {
        return TimeInForce::IOC;
    }
    if (text == "FOK") {
        return TimeInForce::FOK;
    }
    return std::nullopt;
}

const char* reasonName(RejectReason reason) {
    switch (reason) {
        case RejectReason::None:
            return "NONE";
        case RejectReason::DuplicateId:
            return "DUPLICATE_ID";
        case RejectReason::UnknownOrder:
            return "UNKNOWN_ORDER";
        case RejectReason::InvalidQuantity:
            return "INVALID_QUANTITY";
        case RejectReason::InvalidPrice:
            return "INVALID_PRICE";
        case RejectReason::OutOfRange:
            return "OUT_OF_RANGE";
        case RejectReason::BookFull:
            return "BOOK_FULL";
        case RejectReason::FokUnfilled:
            return "FOK_UNFILLED";
        case RejectReason::InvalidOrder:
            return "INVALID_ORDER";
    }
    return "UNKNOWN";
}

void printEvent(const Event& event) {
    switch (event.kind) {
        case EventKind::Ack:
            std::cout << "ACK seq=" << event.sequence << " id=" << event.orderId
                      << " side=" << (event.side == Side::Buy ? "BUY" : "SELL")
                      << " px=" << event.price.raw() << " qty=" << event.quantity << '\n';
            break;
        case EventKind::Trade:
            std::cout << "TRADE seq=" << event.sequence << " px=" << event.price.raw()
                      << " qty=" << event.quantity << " maker=" << event.makerId
                      << " taker=" << event.takerId << '\n';
            break;
        case EventKind::Cancel:
            std::cout << "CANCEL seq=" << event.sequence << " id=" << event.orderId
                      << " side=" << (event.side == Side::Buy ? "BUY" : "SELL")
                      << " px=" << event.price.raw() << " qty=" << event.quantity << '\n';
            break;
        case EventKind::Modify:
            std::cout << "MODIFY seq=" << event.sequence << " id=" << event.orderId
                      << " side=" << (event.side == Side::Buy ? "BUY" : "SELL")
                      << " px=" << event.price.raw() << " qty=" << event.quantity << '\n';
            break;
        case EventKind::Reject:
            std::cout << "REJECT seq=" << event.sequence << " id=" << event.orderId
                      << " reason=" << reasonName(event.reason) << '\n';
            break;
    }
}

struct Printer {
    HashingSink* inner = nullptr;
    bool print = false;

    void on(const Event& event) noexcept {
        inner->on(event);
        if (print) {
            printEvent(event);
        }
    }
};

enum class OpKind : std::uint8_t { New, Market, Cancel, Modify, Replace };

struct Command {
    OpKind kind = OpKind::New;
    std::uint64_t sequence = 0;
    OrderId id = 0;
    Side side = Side::Buy;
    Price price{};
    Quantity quantity = 0;
    TimeInForce tif = TimeInForce::GTC;
};

void dispatch(OrderBook& book, const Command& cmd, Printer& printer) {
    switch (cmd.kind) {
        case OpKind::New: {
            NewOrder order;
            order.sequence = cmd.sequence;
            order.id = cmd.id;
            order.side = cmd.side;
            order.price = cmd.price;
            order.quantity = cmd.quantity;
            order.tif = cmd.tif;
            book.add(order, printer);
            break;
        }
        case OpKind::Market: {
            NewOrder order;
            order.sequence = cmd.sequence;
            order.id = cmd.id;
            order.side = cmd.side;
            order.quantity = cmd.quantity;
            order.type = OrderType::Market;
            order.tif = cmd.tif;
            book.add(order, printer);
            break;
        }
        case OpKind::Cancel:
            book.cancel(CancelRequest{cmd.sequence, cmd.id}, printer);
            break;
        case OpKind::Modify:
            book.modify(ModifyRequest{cmd.sequence, cmd.id, cmd.price, cmd.quantity}, printer);
            break;
        case OpKind::Replace:
            book.replace(ModifyRequest{cmd.sequence, cmd.id, cmd.price, cmd.quantity}, printer);
            break;
    }
}

bool readExact(std::istream& in, char* data, std::streamsize n) {
    return static_cast<bool>(in.read(data, n));
}

bool readU32(std::istream& in, std::uint32_t& out) {
    unsigned char b[4];
    if (!readExact(in, reinterpret_cast<char*>(b), 4)) {
        return false;
    }
    out = static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8) |
          (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
    return true;
}

bool readU64(std::istream& in, std::uint64_t& out) {
    unsigned char b[8];
    if (!readExact(in, reinterpret_cast<char*>(b), 8)) {
        return false;
    }
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out |= static_cast<std::uint64_t>(b[i]) << (8 * i);
    }
    return true;
}

std::vector<std::string> tokens(std::string_view line) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : line) {
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
            if (!cur.empty()) {
                out.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) {
        out.push_back(std::move(cur));
    }
    return out;
}

}  // namespace

ReplayResult replayFile(const std::string& path, BookConfig config, bool print) {
    ReplayResult result;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        result.error = "cannot open " + path;
        return result;
    }

    char magic[4] = {};
    in.read(magic, 4);
    const bool binary = static_cast<bool>(in) && magic[0] == 'L' && magic[1] == 'L' &&
                        magic[2] == 'O' && magic[3] == 'B';
    if (!binary) {
        in.clear();
        in.seekg(0);
    }

    OrderBook book(config);
    Sha256 sha;
    HashingSink hashing{sha, 0};
    Printer printer{&hashing, print};

    if (binary) {
        std::uint32_t version = 0;
        std::uint32_t count = 0;
        if (!readU32(in, version) || !readU32(in, count) || version != 1u) {
            result.error = "bad binary header";
            return result;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            unsigned char fields[4];
            if (!readExact(in, reinterpret_cast<char*>(fields), 4)) {
                result.error = "truncated binary record";
                return result;
            }
            Command cmd;
            std::int64_t price = 0;
            std::uint64_t priceBits = 0;
            if (!readU64(in, cmd.sequence) || !readU64(in, cmd.id) || !readU64(in, priceBits) ||
                !readU64(in, cmd.quantity)) {
                result.error = "truncated binary record";
                return result;
            }
            price = static_cast<std::int64_t>(priceBits);
            cmd.price = Price::fromRaw(price);
            cmd.side = fields[1] == 0 ? Side::Buy : Side::Ask;
            cmd.tif = fields[2] == 1   ? TimeInForce::IOC
                      : fields[2] == 2 ? TimeInForce::FOK
                                       : TimeInForce::GTC;
            switch (fields[0]) {
                case 1:
                    cmd.kind = OpKind::New;
                    break;
                case 2:
                    cmd.kind = OpKind::Cancel;
                    break;
                case 3:
                    cmd.kind = OpKind::Modify;
                    break;
                case 4:
                    cmd.kind = OpKind::Replace;
                    break;
                case 5:
                    cmd.kind = OpKind::Market;
                    break;
                default:
                    result.error = "bad binary opcode";
                    return result;
            }
            dispatch(book, cmd, printer);
            ++result.commands;
        }
    } else {
        std::string line;
        int lineNo = 0;
        while (std::getline(in, line)) {
            ++lineNo;
            const auto view = trim(line);
            if (view.empty() || view.front() == '#') {
                continue;
            }
            const auto tok = tokens(view);
            auto fail = [&](const std::string& why) {
                result.error = path + ":" + std::to_string(lineNo) + ": " + why;
            };
            auto u64at = [&](std::size_t i, std::uint64_t& out) {
                if (i >= tok.size()) {
                    fail("missing field");
                    return false;
                }
                const auto v = parseU64(tok[i]);
                if (!v) {
                    fail("bad integer '" + tok[i] + "'");
                    return false;
                }
                out = *v;
                return true;
            };
            Command cmd;
            const std::string& op = tok[0];
            if (op == "N" || op == "MKT") {
                const bool market = op == "MKT";
                if (tok.size() != (market ? 6u : 7u)) {
                    fail(market ? "expected: MKT <seq> <id> <B|S> <qty> <IOC|FOK|GTC>"
                                : "expected: N <seq> <id> <B|S> <price> <qty> <GTC|IOC|FOK>");
                    return result;
                }
                if (!u64at(1, cmd.sequence) || !u64at(2, cmd.id)) {
                    return result;
                }
                const auto side = parseSide(tok[3]);
                if (!side) {
                    fail("bad side");
                    return result;
                }
                cmd.side = *side;
                if (market) {
                    if (!u64at(4, cmd.quantity)) {
                        return result;
                    }
                    const auto tif = parseTif(tok[5]);
                    if (!tif) {
                        fail("bad tif");
                        return result;
                    }
                    cmd.tif = *tif;
                    cmd.kind = OpKind::Market;
                } else {
                    const auto price = parsePrice(tok[4]);
                    if (!price) {
                        fail("bad price");
                        return result;
                    }
                    cmd.price = *price;
                    if (!u64at(5, cmd.quantity)) {
                        return result;
                    }
                    const auto tif = parseTif(tok[6]);
                    if (!tif) {
                        fail("bad tif");
                        return result;
                    }
                    cmd.tif = *tif;
                    cmd.kind = OpKind::New;
                }
            } else if (op == "X") {
                if (tok.size() != 3 || !u64at(1, cmd.sequence) || !u64at(2, cmd.id)) {
                    if (result.error.empty()) {
                        fail("expected: X <seq> <id>");
                    }
                    return result;
                }
                cmd.kind = OpKind::Cancel;
            } else if (op == "M" || op == "R") {
                if (tok.size() != 5 || !u64at(1, cmd.sequence) || !u64at(2, cmd.id)) {
                    if (result.error.empty()) {
                        fail("expected: M|R <seq> <id> <price> <qty>");
                    }
                    return result;
                }
                const auto price = parsePrice(tok[3]);
                if (!price) {
                    fail("bad price");
                    return result;
                }
                cmd.price = *price;
                if (!u64at(4, cmd.quantity)) {
                    return result;
                }
                cmd.kind = op == "M" ? OpKind::Modify : OpKind::Replace;
            } else {
                fail("unknown op '" + op + "'");
                return result;
            }
            dispatch(book, cmd, printer);
            ++result.commands;
        }
    }

    result.events = hashing.count;
    result.sha256 = sha.hex();
    if (print) {
        std::cout << "SHA256 " << result.sha256 << '\n';
    }
    return result;
}

}  // namespace ledgerline
