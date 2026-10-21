#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "endpoints.hpp"
#include "fetch_pool.hpp"
#include "listing.hpp"
#include "parsers/csv_field.hpp"
#include "parsers/parser.hpp"
#include "subscription.hpp"
#include "types.hpp"

namespace qp::data_source::source::exchange::binance {

/// What a sweep of one stream did and did not manage to read.
struct GapStats {
    std::size_t  files_planned{};
    std::size_t  files_read{};
    std::size_t  files_failed{};
    std::size_t  header_rows{};
    std::size_t  blank_rows{};
    std::int64_t rows_expected{};
    std::size_t  rows_parsed{};
    std::size_t  rows_rejected{};
    std::size_t  backwards_stamps{};

    /// Rows repeating the stamp before them. The early metrics files carry
    /// every row twice, so this is real data and not a parser fault.
    std::size_t repeated_stamps{};

    /// Breaks in a sequenced dataset's ids, each one missing tape. Only a parser
    /// that exposes a sequence is checked, since nothing else can say what is
    /// missing without an interval to count against.
    std::size_t sequence_gaps{};
};

/// One (market, symbol, kind, interval) and the events read out of it. Plans its
/// own files, keeps its own queue fed off the pool, and parses on the calling
/// thread.
///
/// @tparam P the parser, which fixes the dataset and the payload type.
/// @tparam Pool the fetch pool the stream schedules against.
template <parsers::Parser P, FetchPool Pool>
class BinanceHistoricalStream {
   public:
    BinanceHistoricalStream(Pool& pool, BinanceMarket market_path, Cadence cadence,
                            std::string symbol, std::string interval,
                            Subscription::Instrument instrument,
                            std::size_t              prefetch_depth = kDefaultPrefetchDepth)
        : pool_(&pool),
          endpoint_(endpoint(market_path, P::endpoint_kind)),
          cadence_(cadence),
          symbol_(std::move(symbol)),
          interval_(std::move(interval)),
          instrument_(instrument),
          depth_(std::clamp<std::size_t>(prefetch_depth, 1, FileSlots::capacity())) {}

    /// Fetches this stream keeps outstanding, after clamping.
    std::size_t prefetch_depth() const noexcept { return depth_; }

    /// Bucket prefix holding every file for this stream.
    std::string prefix() const { return binance::prefix(endpoint_, symbol_, interval_, cadence_); }

    /// Discovers the files for this stream and keeps those inside the span.
    void plan(Timestamp from, Timestamp to) {
        const auto [after, through] = listing_span(from, to);
        plan(list_keys(prefix(), after, through), from, to);
    }

    /// Keys a listing of the span starts after and stops past. File names sort
    /// by date, so the first is the name of the file holding from less its
    /// extension, and the second the name of the file holding to.
    std::pair<std::string, std::string> listing_span(Timestamp from, Timestamp to) const {
        auto after = prefix() + file_name(endpoint_, symbol_, interval_, stamp_at(from));
        after.resize(after.size() - 4);
        return {std::move(after),
                prefix() + file_name(endpoint_, symbol_, interval_, stamp_at(to))};
    }

    /// Same, against a key list already in hand.
    void plan(std::vector<std::string> keys, Timestamp from, Timestamp to) {
        for (auto& key : keys) {
            const auto stamp = stamp_of(key);
            if (stamp.empty()) continue;
            const auto start = stamp_start_nanos(stamp);
            if (start < from || start > to) continue;
            paths_.push_back(std::move(key));
        }
        stats_.files_planned = paths_.size();
    }

    /// Tops the queue up and pops one event. False means nothing is buffered
    /// right now, which is not the same as finished.
    bool next(MarketEvent& out) {
        // Starved always pumps, otherwise a stream would sit idle until the
        // tick came round. While rows are flowing it amortises, so the per
        // event cost is a local increment rather than the queue's atomics.
        if (rows_.empty() || (++pump_tick_ & kPumpMask) == 0) pump();
        for (;;) {
            if (rows_.empty() && !load_next_file()) return false;

            while (!rows_.empty()) {
                auto row = take_row();
                if (row.empty()) {
                    ++stats_.blank_rows;
                    continue;
                }
                if (parsers::is_header_row(row)) {
                    ++stats_.header_rows;
                    continue;
                }

                Timestamp         ts{};
                typename P::Event payload{};
                std::size_t       used = 1;
                if constexpr (requires { requires P::grouped; }) row = extend_run(row, used);
                if (!P::parse(endpoint_, row, ts, payload)) {
                    stats_.rows_rejected += used;
                    continue;
                }
                if (ts < last_ts_) ++stats_.backwards_stamps;
                if (ts == last_ts_ && stats_.rows_parsed > 0) ++stats_.repeated_stamps;
                last_ts_ = ts;
                stats_.rows_parsed += used;
                if constexpr (requires { P::sequence(payload); })
                    check_sequence(P::sequence(payload));

                out.base    = EventBase{.kind     = P::event_kind,
                                        .exchange = instrument_.exchange,
                                        .market   = instrument_.market,
                                        .symbol   = instrument_.symbol,
                                        .ts       = ts};
                out.payload = std::move(payload);
                return true;
            }
        }
    }

    /// Every planned file fetched, read and drained.
    bool finished() const noexcept {
        return fetch_cursor_ >= paths_.size() && read_cursor_ >= fetch_cursor_ && rows_.empty();
    }

    std::size_t planned_files() const noexcept { return paths_.size(); }

    const GapStats& stats() const noexcept { return stats_; }

    std::string_view symbol() const noexcept { return symbol_; }

    std::string_view interval() const noexcept { return interval_; }

   private:
    /// Files asked for that have not been read yet, whether in flight or
    /// already landed.
    std::size_t outstanding() const noexcept { return fetch_cursor_ - read_cursor_; }

    /// Fills the window rather than asking for one file at a time.
    void pump() {
        while (fetch_cursor_ < paths_.size() && outstanding() < depth_) {
            if (!pool_->submit(file_url(fetch_cursor_), &slots_, fetch_cursor_)) return;
            ++fetch_cursor_;
        }
    }

    std::string file_url(std::size_t index) const {
        std::string url;
        url.reserve(160);
        url += kDataHost;
        url += '/';
        url += paths_[index];
        return url;
    }

    /// Pops until a readable file turns up. A failed fetch still counts its
    /// expected rows, so the shortfall shows against rows_parsed rather than
    /// vanishing.
    bool load_next_file() {
        for (;;) {
            auto file = slots_.take(read_cursor_);
            if (!file) return false;

            stats_.rows_expected += expected_rows(stamp_of(paths_[read_cursor_]));
            ++read_cursor_;
            pump();

            if (is_failure(file->status)) {
                ++stats_.files_failed;
                continue;
            }

            current_ = std::move(file->body);
            rows_ =
                std::string_view(reinterpret_cast<const char*>(current_.data()), current_.size());
            ++stats_.files_read;
            return true;
        }
    }

    /// Widens first over the rows after it that share its leading field, so an
    /// event spanning several rows reaches the parser as one block. used counts
    /// the rows taken. The run ends with the file, so it never spans two.
    std::string_view extend_run(std::string_view first, std::size_t& used) noexcept {
        const auto  key = parsers::leading_field(first);
        const char* end = first.data() + first.size();
        while (!rows_.empty() && parsers::leading_field(peek_row()) == key) {
            const auto row = take_row();
            end            = row.data() + row.size();
            ++used;
        }
        return {first.data(), static_cast<std::size_t>(end - first.data())};
    }

    /// A gap is any id other than the one after the last, including a repeat or
    /// a step back. The first id of the stream has nothing to follow.
    void check_sequence(std::uint64_t id) noexcept {
        if (have_sequence_ && id != last_sequence_ + 1) ++stats_.sequence_gaps;
        last_sequence_ = id;
        have_sequence_ = true;
    }

    /// The row take_row would return, left in place.
    std::string_view peek_row() const noexcept {
        const auto newline = rows_.find('\n');
        auto       row     = newline == std::string_view::npos ? rows_ : rows_.substr(0, newline);
        if (!row.empty() && row.back() == '\r') row.remove_suffix(1);
        return row;
    }

    std::string_view take_row() noexcept {
        const auto       newline = rows_.find('\n');
        std::string_view row;
        if (newline == std::string_view::npos) {
            row   = rows_;
            rows_ = {};
        } else {
            row = rows_.substr(0, newline);
            rows_.remove_prefix(newline + 1);
        }
        if (!row.empty() && row.back() == '\r') row.remove_suffix(1);
        return row;
    }

    static bool digits_at(std::string_view s, std::size_t pos, std::size_t count) noexcept {
        for (std::size_t i = 0; i < count; ++i)
            if (!parsers::is_digit(s[pos + i])) return false;
        return true;
    }

    /// Trailing YYYY-MM-DD or YYYY-MM of the file name. Daily and monthly
    /// cadences differ only in whether the day is there.
    static std::string_view stamp_of(std::string_view key) noexcept {
        auto name = detail::last_segment(key);
        if (!name.ends_with(".zip")) return {};
        name.remove_suffix(4);

        if (name.size() >= 10) {
            const auto tail = name.substr(name.size() - 10);
            if (digits_at(tail, 0, 4) && tail[4] == '-' && digits_at(tail, 5, 2) &&
                tail[7] == '-' && digits_at(tail, 8, 2))
                return tail;
        }
        if (name.size() >= 7) {
            const auto tail = name.substr(name.size() - 7);
            if (digits_at(tail, 0, 4) && tail[4] == '-' && digits_at(tail, 5, 2)) return tail;
        }
        return {};
    }

    /// YYYY-MM-DD, or YYYY-MM on the monthly cadence, of the file holding t.
    std::string stamp_at(Timestamp t) const {
        const std::chrono::year_month_day day{std::chrono::floor<std::chrono::days>(
            std::chrono::sys_time<std::chrono::nanoseconds>{std::chrono::nanoseconds{t}})};
        auto                              out =
            std::format("{:04}-{:02}-{:02}", static_cast<int>(day.year()),
                        static_cast<unsigned>(day.month()), static_cast<unsigned>(day.day()));
        if (cadence_ != Cadence::Daily) out.resize(7);
        return out;
    }

    static Timestamp stamp_start_nanos(std::string_view stamp) noexcept {
        if (stamp.size() < 7) return 0;
        const int year = (stamp[0] - '0') * 1000 + (stamp[1] - '0') * 100 + (stamp[2] - '0') * 10 +
                         (stamp[3] - '0');
        const int month = (stamp[5] - '0') * 10 + (stamp[6] - '0');
        const int day   = stamp.size() >= 10 ? (stamp[8] - '0') * 10 + (stamp[9] - '0') : 1;
        return parsers::days_from_civil(year, month, day) * 86'400LL * 1'000'000'000LL;
    }

    /// Bar width of a Binance interval token. Zero when the token is unknown or
    /// the dataset carries no interval.
    static constexpr std::int64_t interval_nanos(std::string_view interval) noexcept {
        if (interval.empty()) return 0;

        std::int64_t count = 0;
        std::size_t  i     = 0;
        for (; i < interval.size() && parsers::is_digit(interval[i]); ++i)
            count = count * 10 + (interval[i] - '0');
        if (count == 0) return 0;

        constexpr std::int64_t kSecond = 1'000'000'000LL;
        const auto             unit    = interval.substr(i);
        if (unit == "s") return count * kSecond;
        if (unit == "m") return count * 60 * kSecond;
        if (unit == "h") return count * 3'600 * kSecond;
        if (unit == "d") return count * 86'400 * kSecond;
        if (unit == "w") return count * 7 * 86'400 * kSecond;
        return 0;
    }

    /// Bars a file of this stamp should hold. Zero when it cannot be known,
    /// which is every dataset whose interval is not in the path.
    std::int64_t expected_rows(std::string_view stamp) const noexcept {
        const auto width = interval_nanos(interval_);
        if (width == 0 || stamp.size() < 7) return 0;

        constexpr std::int64_t kDay = 86'400LL * 1'000'000'000LL;
        std::int64_t           span = kDay;
        if (stamp.size() < 10) {
            const int year = (stamp[0] - '0') * 1000 + (stamp[1] - '0') * 100 +
                             (stamp[2] - '0') * 10 + (stamp[3] - '0');
            const int month = (stamp[5] - '0') * 10 + (stamp[6] - '0');
            span            = parsers::days_in_month(year, month) * kDay;
        }
        return span / width;
    }

    Pool*                    pool_;
    const Endpoint&          endpoint_;
    Cadence                  cadence_;
    std::string              symbol_;
    std::string              interval_;
    Subscription::Instrument instrument_;
    std::size_t              depth_;

    std::vector<std::string> paths_;

    /// Next plan position to ask for, and the next to read. Both index paths_
    /// and both address the slot ring directly.
    std::size_t fetch_cursor_{};
    std::size_t read_cursor_{};

    static constexpr std::size_t kPumpMask = 0xFF;

    FileSlots              slots_;
    std::size_t            pump_tick_{};
    std::vector<std::byte> current_;
    std::string_view       rows_;
    Timestamp              last_ts_{};
    std::uint64_t          last_sequence_{};
    bool                   have_sequence_{false};
    GapStats               stats_;
};

}  // namespace qp::data_source::source::exchange::binance
