#pragma once

#include "ledgerline/feed_controller.hpp"

#include <cstddef>
#include <string_view>

namespace ledgerline {

class FeedParser {
public:
    FeedParser();
    ~FeedParser();
    FeedParser(const FeedParser&) = delete;
    FeedParser& operator=(const FeedParser&) = delete;

    [[nodiscard]] ParsedEnvelope parse(const char* data, std::size_t len);

private:
    struct Impl;
    Impl* impl_;
};

}  // namespace ledgerline
