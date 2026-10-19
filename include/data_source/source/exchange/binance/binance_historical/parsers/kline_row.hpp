#pragma once
#include <string_view>

#include "csv_field.hpp"
#include "endpoints.hpp"
#include "types.hpp"

namespace qp::data_source::source::exchange::binance::parsers {

/// The first ten columns of the twelve column kline layout, shared by klines,
/// markPriceKlines and premiumIndexKlines.
struct KlineRow {
    Timestamp open_time{};
    Timestamp close_time{};
    double    open{};
    double    high{};
    double    low{};
    double    close{};
    double    volume{};
    double    taker_buy_volume{};
};

/// Reads the columns the events need and ignores the trailing ones. Volume and
/// taker buy volume come from whichever columns the endpoint says hold base
/// asset units, so they mean the same thing on every market. False leaves out
/// untouched.
inline bool read_kline_row(const Endpoint& entry, std::string_view row, KlineRow& out) noexcept {
    KlineRow fields{};

    if (!take_stamp(row, fields.open_time)) return false;
    if (!take_decimal(row, fields.open)) return false;
    if (!take_decimal(row, fields.high)) return false;
    if (!take_decimal(row, fields.low)) return false;
    if (!take_decimal(row, fields.close)) return false;
    if (!take_decimal(row, fields.volume)) return false;
    if (!take_stamp(row, fields.close_time)) return false;

    // Columns 7 and 10 repeat columns 5 and 9 in the other unit. Column 8 is
    // the trade count.
    const bool base_in_7 = entry.volume_column == 7;
    double     other_volume{};
    double     trades{};
    if (!take_decimal(row, base_in_7 ? fields.volume : other_volume)) return false;
    if (!take_decimal(row, trades)) return false;
    if (!take_decimal(row, fields.taker_buy_volume)) return false;
    if (base_in_7 && !take_decimal(row, fields.taker_buy_volume)) return false;

    out = fields;
    return true;
}

}  // namespace qp::data_source::source::exchange::binance::parsers
