/*
 * matching_engine_api.h — the matching-engine benchmark integration contract.
 *
 * Vendored from https://github.com/flash1-dev/matching-engine-benchmark
 * (MIT License, Copyright (c) 2026 Flash One Technologies LLC).
 * Copied so this adapter builds without a sibling checkout of the harness.
 * Do not reformat: the harness depends on these widths.
 *
 * Published with "The World's Fastest Matching Engine Algorithm"
 * (Flash One Technologies, 2026).
 */

#ifndef MATCHING_ENGINE_API_H
#define MATCHING_ENGINE_API_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t order_id;
    uint64_t sequence_number;
    int64_t price_ticks;
    uint32_t quantity;
    uint8_t side;
    uint8_t ioc;
    uint8_t _reserved[2];
} new_order_t;

typedef struct {
    uint64_t order_id;
    uint64_t sequence_number;
} cancel_t;

typedef struct {
    uint64_t order_id;
    uint64_t sequence_number;
    int64_t new_price_ticks;
    uint32_t new_quantity;
    uint8_t side;
    uint8_t _reserved[3];
} modify_t;

typedef struct {
    uint8_t type;
    uint8_t _reserved[7];
    union {
        new_order_t no;
        cancel_t c;
        modify_t md;
    };
} me_msg_t;

typedef enum {
    ME_ORDER_ACK = 0,
    ME_TRADE = 1,
    ME_CANCEL_ACK = 2,
    ME_MODIFY_ACK = 3,
    ME_CANCEL_REJECT = 4,
    ME_MODIFY_REJECT = 5
} me_report_type_t;

typedef struct {
    uint8_t type;
    uint8_t side;
    uint8_t _reserved[6];
    uint64_t sequence_number;
    uint64_t order_id;
    int64_t price_ticks;
    uint32_t quantity;
    uint32_t _reserved2;
    uint64_t maker_order_id;
    uint64_t taker_order_id;
    uint64_t _reserved3;
} me_report_t;

typedef struct {
    void* (*create)(uint32_t capacity);
    int (*push)(void* handle, const me_report_t* report);
    uint32_t (*drain)(void* handle, me_report_t* out, uint32_t max);
    void (*flush)(void* handle);
    void (*destroy)(void* handle);
} me_transport_t;

void engine_init(uint64_t seed, const me_transport_t* transport, void* report_sink);
void engine_shutdown(void);
void engine_on_new_order(const new_order_t* order);
void engine_on_cancel(const cancel_t* cancel);
void engine_on_modify(const modify_t* modify);
void engine_flush(void);
int64_t engine_query_best_bid(void);
int64_t engine_query_best_ask(void);
uint64_t engine_query_depth_at(int64_t price_ticks, uint8_t side);

/* Optional. Ledgerline defines engine_prebuild (capacity only) and does not
 * define engine_on_batch or engine_get_transport. See adapters/flash1/ledgerline_adapter.cpp. */
void engine_prebuild(uint8_t msg_type, const void* msg);

#ifdef __cplusplus
}

static_assert(sizeof(me_msg_t) == 40, "me_msg_t must be 40 bytes");
static_assert(sizeof(new_order_t) == 32, "new_order_t must be 32 bytes");
static_assert(sizeof(cancel_t) == 16, "cancel_t must be 16 bytes");
static_assert(sizeof(modify_t) == 32, "modify_t must be 32 bytes");
static_assert(sizeof(me_report_t) == 64, "me_report_t must be 64 bytes");
#endif

#endif
