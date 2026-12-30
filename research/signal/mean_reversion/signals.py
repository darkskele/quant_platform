"""Mean reversion signals on residuals, a coin's log return minus the market's.

The market is the average return of coins trading at least $10M a day. The
reversal weights are the share of capital the backtest holds in each coin each
day, short the coins that ran furthest above the market and long the furthest below.
"""
from __future__ import annotations

from dataclasses import dataclass

import numpy as np
import pandas as pd
import polars as pl

from qp_research import data, panel
from qp_research.book import Sliced

FLOOR = 1e7

# Formation windows in days the blended reversal backtest averages over.
BLEND = (1, 2, 3, 5, 7, 10, 14)

# Trailing windows per bar size, for vol, liquidity and the bars skipped at a listing.
WINDOWS = {'1d': {'vol': '60d', 'vol_min': 30, 'liquidity': '30d', 'liquidity_min': 20, 'warmup': 30, 'per_day': 1},
           '1h': {'vol': '720h', 'vol_min': 480, 'liquidity': '720h', 'liquidity_min': 480, 'warmup': 720, 'per_day': 24}}


def bars(interval: str, start='2020-01-01', end='2026-09-01', floor=FLOOR) -> pl.LazyFrame:
    """Long-form bars of every listed crypto perp with the market, each coin's residual and both vols."""
    w = WINDOWS[interval]
    rows = data.binance.scan('klines', data.universe.perps(), start, end, interval)
    b = panel.rolling(panel.long(rows, at='open_time', warmup=w['warmup']), at='open_time', vol=w['vol'],
                      vol_min=w['vol_min'], liquidity=w['liquidity'], liquidity_min=w['liquidity_min'])
    return panel.market(b, at='open_time', floor=floor / w['per_day'], vol=w['vol'], vol_min=w['vol_min'])


@dataclass
class Daily:
    """Daily panels, days on rows and coins on columns."""
    residual: pd.DataFrame       # log return beyond the market
    residual_vol: pd.DataFrame   # spread of residuals over the prior 60 days
    vol: pd.DataFrame            # spread of log returns over the prior 60 days
    liquidity: pd.DataFrame      # median dollar volume over the prior 30 days
    held: pd.DataFrame           # log return a held position books, halt gaps included
    market: pd.Series            # the market's log return each day


def daily(start='2020-01-01', end='2026-09-01', floor=FLOOR) -> Daily:
    """The daily panels of every listed crypto perp, from cached klines."""
    cols = ['residual', 'residual_vol', 'vol', 'liquidity', 'held']
    lf = bars('1d', start, end, floor).select('symbol', 'open_time', 'market', *cols).collect()
    wide = {c: lf.pivot(on='symbol', index='open_time', values=c).sort('open_time').to_pandas().set_index('open_time')
            for c in cols}
    coins = wide['residual'].columns
    market = lf.group_by('open_time').agg(pl.col('market').first()).sort('open_time').to_pandas().set_index('open_time')
    return Daily(**{c: wide[c].reindex(columns=coins) for c in cols}, market=market['market'])


def eligible(d: Daily, floor=FLOOR) -> pd.DataFrame:
    """Coins at or above floor with both volatilities known."""
    return (d.liquidity >= floor) & (d.vol > 0) & d.residual_vol.notna()


def z(d: Daily, L: int, skip=1) -> pd.DataFrame:
    """Residual summed over the L days ending skip days before each day, in standard deviations.

    The standard deviation is the coin's daily residual's over the prior 60
    days, times the square root of L for the window's length.
    """
    s = d.residual.rolling(L, min_periods=L).sum().shift(skip)
    return s / (d.residual_vol.shift(skip) * np.sqrt(L))


def reversal(d: Daily, L: int, skip=1, floor=FLOOR) -> pd.DataFrame:
    """Weights against the rank of z over eligible coins, each divided by the coin's volatility.

    Longs are scaled to half the capital and shorts to the other half.
    """
    zz = z(d, L, skip)
    r = zz.where(eligible(d, floor) & zz.notna()).rank(axis=1)
    raw = -r.sub(r.mean(axis=1), axis=0) / d.vol
    longs, shorts = raw.clip(lower=0), raw.clip(upper=0)
    return (0.5 * longs.div(longs.sum(axis=1), axis=0) - 0.5 * shorts.div(shorts.sum(axis=1), axis=0)).fillna(0.0)


def blended(d: Daily, windows=BLEND, skip=1) -> pd.DataFrame:
    """The reversal weights averaged over formation windows, so no one window is picked."""
    return sum(reversal(d, L, skip) for L in windows) / len(windows)


def slices(cost, start='2020-01-01', end='2026-09-01', ledger=None) -> Sliced:
    """Seven slices of equal capital over daily bars and funding, one rebalancing on each day of the week."""
    coins = data.universe.perps()
    b = panel.bars(data.daily_bars(coins, start, end), data.funding(coins, start, end))
    return Sliced(b, cost, report='D', ledger=ledger)


def backtest(w: pd.DataFrame, s: Sliced, cost_mult=1.0, name=None, kind='exploratory', params=None) -> pd.DataFrame:
    """Gross, funding, cost, turnover and net per day of daily weights each held 7 days.

    Each slice rebalances to the weights of its own day. Funding is paid on
    every held bar and cost charged on every change of weight.
    """
    # A row of weights earns its own period, so each slice holds the weights set at the close before it.
    held = lambda p: w.reindex(p.returns.index).shift(1).fillna(0.0)
    return s.run(held, cost_mult, name=name, kind=kind, params=params)


def sliced(w: pd.DataFrame, H: int) -> pd.DataFrame:
    """The whole backtest's weights when each day's weights are held H days by one of H slices."""
    return w.rolling(H, min_periods=1).mean()


def hourly(start='2020-01-01', end='2026-09-01', floor=FLOOR, windows=(1, 4, 24), since='2021-01-01') -> pl.DataFrame:
    """Hourly residuals of counted coins, with z over each window of k hours, long form.

    z is the residual summed over the k hours, in standard deviations of the
    coin's hourly residual over the prior 30 days times the square root of k.
    """
    b = counted(bars('1h', start, end, floor), '1h', floor, since)
    for k in windows:
        summed = pl.col('residual').rolling_sum_by('open_time', window_size=f'{k}h', min_samples=k).over('symbol')
        b = b.with_columns((summed / (pl.col('residual_vol') * np.sqrt(k))).alias(f'z{k}'))
    return b.select('symbol', 'open_time', 'liquidity', 'residual_vol', *(f'z{k}' for k in windows)).collect()


def fresh(h: pl.DataFrame, k: int, cut: float, quiet='24h') -> pl.DataFrame:
    """Bars where a coin's |z over k hours| reaches cut for the first time in 24 hours, with z."""
    return (h.filter(pl.col(f'z{k}').abs() >= cut).sort('symbol', 'open_time')
            .select('symbol', 'open_time', pl.col(f'z{k}').alias('z'))
            .filter(pl.col('open_time').diff().over('symbol').fill_null(pd.Timedelta(quiet) * 2) > pd.Timedelta(quiet)))


def counted(b: pl.LazyFrame, interval: str, floor=FLOOR, since='2021-01-01') -> pl.LazyFrame:
    """Bars from since of coins with a residual, its vol, and liquidity at least the floor.

    Hourly, liquidity is median hourly dollar volume and the floor a 24th of the daily one.
    """
    return b.filter((pl.col('liquidity') >= floor / WINDOWS[interval]['per_day']) & (pl.col('residual_vol') > 0)
                    & pl.col('residual').is_not_null() & (pl.col('open_time') >= pd.Timestamp(since, tz='UTC')))


def gaps(interval: str, start='2020-01-01', end='2026-09-01', floor=FLOOR, since='2021-01-01') -> pl.DataFrame:
    """Counted bars with the gap, log of the last trade's close over the mark price's close, and its change since the bar before."""
    mark = (data.binance.scan('mark_klines', data.universe.perps(), start, end, interval)
            .select('symbol', pl.col('open_time').cast(pl.Datetime('ns', 'UTC')), pl.col('close').alias('mark')))
    b = (bars(interval, start, end, floor).with_columns(pl.col('open_time').cast(pl.Datetime('ns', 'UTC')))
         .join(mark, on=['symbol', 'open_time'], how='left').sort('symbol', 'open_time')
         .with_columns(gap=pl.col('close').log() - pl.col('mark').log())
         .with_columns(gap_change=pl.col('gap') - pl.col('gap').shift(1).over('symbol')))
    return (counted(b, interval, floor, since)
            .select('symbol', 'open_time', 'liquidity', 'residual', 'residual_vol', 'mark', 'gap', 'gap_change').collect())
