#include "matching_engine_api.h"

#include <cstdint>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

namespace {

struct Box {
    std::vector<me_report_t> reports;
};

int push(void* handle, const me_report_t* report) {
    static_cast<Box*>(handle)->reports.push_back(*report);
    return 1;
}

me_transport_t transport() {
    me_transport_t out{};
    out.push = push;
    return out;
}

}  // namespace

TEST(Flash1Adapter, ReportsPriorityAndRejects) {
    Box box;
    const me_transport_t t = transport();
    engine_init(23, &t, &box);

    new_order_t bid{};
    bid.order_id = 1;
    bid.sequence_number = 10;
    bid.price_ticks = 100;
    bid.quantity = 8;
    bid.side = 0;
    engine_on_new_order(&bid);

    new_order_t ioc{};
    ioc.order_id = 2;
    ioc.sequence_number = 11;
    ioc.price_ticks = 100;
    ioc.quantity = 3;
    ioc.side = 1;
    ioc.ioc = 1;
    engine_on_new_order(&ioc);

    ASSERT_EQ(box.reports.size(), 3u);
    EXPECT_EQ(box.reports[0].type, ME_ORDER_ACK);
    EXPECT_EQ(box.reports[1].type, ME_ORDER_ACK);
    EXPECT_EQ(box.reports[2].type, ME_TRADE);
    EXPECT_EQ(box.reports[2].price_ticks, 100);
    EXPECT_EQ(box.reports[2].quantity, 3u);
    EXPECT_EQ(box.reports[2].maker_order_id, 1u);
    EXPECT_EQ(box.reports[2].taker_order_id, 2u);
    EXPECT_EQ(box.reports[2].sequence_number, 11u);
    EXPECT_EQ(engine_query_best_bid(), 100);
    EXPECT_EQ(engine_query_depth_at(100, 0), 5u);
    EXPECT_EQ(engine_query_best_ask(), std::numeric_limits<std::int64_t>::max());

    cancel_t cancel{1, 12};
    engine_on_cancel(&cancel);
    EXPECT_EQ(box.reports.back().type, ME_CANCEL_ACK);
    EXPECT_EQ(box.reports.back().price_ticks, 100);
    engine_on_cancel(&cancel);
    EXPECT_EQ(box.reports.back().type, ME_CANCEL_REJECT);

    new_order_t first{};
    first.order_id = 3;
    first.sequence_number = 20;
    first.price_ticks = 50;
    first.quantity = 10;
    first.side = 0;
    new_order_t second = first;
    second.order_id = 4;
    second.sequence_number = 21;
    engine_on_new_order(&first);
    engine_on_new_order(&second);

    modify_t amend{};
    amend.order_id = 3;
    amend.sequence_number = 22;
    amend.new_price_ticks = 50;
    amend.new_quantity = 11;
    amend.side = 0;
    engine_on_modify(&amend);

    new_order_t sell{};
    sell.order_id = 5;
    sell.sequence_number = 23;
    sell.price_ticks = 50;
    sell.quantity = 10;
    sell.side = 1;
    engine_on_new_order(&sell);

    const me_report_t* trade = nullptr;
    for (auto it = box.reports.rbegin(); it != box.reports.rend(); ++it) {
        if (it->type == ME_TRADE && it->sequence_number == 23) {
            trade = &*it;
            break;
        }
    }
    ASSERT_NE(trade, nullptr);
    EXPECT_EQ(trade->maker_order_id, 4u);
    EXPECT_EQ(trade->quantity, 10u);
    EXPECT_EQ(engine_query_depth_at(50, 0), 11u);

    modify_t missing{};
    missing.order_id = 99;
    missing.sequence_number = 24;
    missing.new_price_ticks = 50;
    missing.new_quantity = 1;
    engine_on_modify(&missing);
    EXPECT_EQ(box.reports.back().type, ME_MODIFY_REJECT);

    engine_shutdown();
}
