#include "ledgerline/feed_parse.hpp"

#include "ledgerline/scaled_decimal.hpp"

#include <string>
#include <string_view>

#include <simdjson/dom.h>

namespace ledgerline {

struct FeedParser::Impl {
    simdjson::dom::parser parser;
};

FeedParser::FeedParser() : impl_(new Impl) {}

FeedParser::~FeedParser() {
    delete impl_;
}

namespace {

FeedChannel channelOf(std::string_view name) {
    if (name == "l2_data") {
        return FeedChannel::Level2;
    }
    if (name == "heartbeats") {
        return FeedChannel::Heartbeats;
    }
    if (name == "subscriptions") {
        return FeedChannel::Subscriptions;
    }
    return FeedChannel::Unknown;
}

bool sideOf(std::string_view side, bool& bid) {
    if (side == "bid") {
        bid = true;
        return true;
    }
    // Level2 uses "offer" for the ask. "ask" is accepted as the same side.
    if (side == "offer" || side == "ask") {
        bid = false;
        return true;
    }
    return false;
}

}  // namespace

ParsedEnvelope FeedParser::parse(const char* data, std::size_t len) {
    ParsedEnvelope out;
    if (data == nullptr) {
        return out;
    }
    // parse(const char*, size) reads SIMDJSON_PADDING bytes past the buffer.
    // Coinbase frames and log records are exact sizes, so copy into a padded string.
    const simdjson::padded_string padded(std::string_view(data, len));
    simdjson::dom::element doc;
    if (impl_->parser.parse(padded).get(doc)) {
        return out;
    }
    out.jsonOk = true;

    std::string_view channel;
    if (doc["channel"].get_string().get(channel)) {
        out.jsonOk = false;
        return out;
    }
    out.channel = channelOf(channel);

    std::int64_t sequence = 0;
    if (doc["sequence_num"].get_int64().get(sequence) || sequence < 0) {
        out.jsonOk = false;
        return out;
    }
    out.hasSequence = true;
    out.sequence = static_cast<std::uint64_t>(sequence);

    if (out.channel != FeedChannel::Level2) {
        return out;
    }

    simdjson::dom::array events;
    if (doc["events"].get_array().get(events)) {
        out.eventsOk = false;
        return out;
    }
    for (simdjson::dom::element event : events) {
        FeedEvent parsed;
        std::string_view type;
        if (event["type"].get_string().get(type)) {
            out.eventsOk = false;
            return out;
        }
        parsed.snapshot = type == "snapshot";
        if (!parsed.snapshot && type != "update") {
            out.eventsOk = false;
            return out;
        }
        std::string_view product;
        if (event["product_id"].get_string().get(product)) {
            out.eventsOk = false;
            return out;
        }
        parsed.product.assign(product.data(), product.size());

        simdjson::dom::array updates;
        if (event["updates"].get_array().get(updates)) {
            out.eventsOk = false;
            return out;
        }
        for (simdjson::dom::element update : updates) {
            LevelChange change;
            std::string_view side;
            std::string_view price;
            std::string_view qty;
            if (update["side"].get_string().get(side) ||
                update["price_level"].get_string().get(price) ||
                update["new_quantity"].get_string().get(qty) || !sideOf(side, change.bid) ||
                !parseScaled(price, change.price) || !parseScaled(qty, change.qty)) {
                out.eventsOk = false;
                return out;
            }
            parsed.updates.push_back(change);
        }
        out.events.push_back(std::move(parsed));
    }
    return out;
}

}  // namespace ledgerline
