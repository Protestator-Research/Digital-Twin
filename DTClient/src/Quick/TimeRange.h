//
// Visible time range of a chart: pure functions, a port of DTClientUI/src/lib/util/timeRange.ts.
// All times are milliseconds since the epoch (double, like a JavaScript number).
//

#ifndef DIGITALTWIN_TIMERANGE_H
#define DIGITALTWIN_TIMERANGE_H

#include <algorithm>
#include <cmath>
#include <utility>

namespace DigitalTwin::Client::TimeRange {
    /** The window never gets narrower than this (data times are whole milliseconds). */
    constexpr double MinSpanMs = 1.0;

    /** A visible window; `Active == false` means "show everything" (the `null` of the Svelte code). */
    struct Window {
        bool Active = false;
        double Min = 0.0;
        double Max = 0.0;

        bool operator==(const Window& other) const {
            return Active == other.Active && (!Active || (Min == other.Min && Max == other.Max));
        }
        bool operator!=(const Window& other) const { return !(*this == other); }
    };

    struct Extent {
        double Min = 0.0;
        double Max = 0.0;
    };

    inline Window makeWindow(double min, double max) { return Window{true, min, max}; }

    /** The shown range: the window, or the whole data range for "show all". */
    inline Extent resolve(const Window& win, double dataMin, double dataMax) {
        return win.Active ? Extent{win.Min, win.Max} : Extent{dataMin, dataMax};
    }

    /**
     * Keeps the window inside the data and at least `minSpan` wide. The width is kept when the window has to move.
     * A window that covers all data (or data too narrow to zoom into) becomes "show all".
     */
    inline Window clamp(const Window& win, double dataMin, double dataMax, double minSpan = MinSpanMs) {
        if (!win.Active)
            return {};
        if (!std::isfinite(win.Min) || !std::isfinite(win.Max) || !std::isfinite(dataMin) || !std::isfinite(dataMax))
            return {};
        const double dataSpan = dataMax - dataMin;
        if (dataSpan <= minSpan)
            return {};
        const double lo = std::min(win.Min, win.Max);
        const double hi = std::max(win.Min, win.Max);
        const double span = std::max(hi - lo, minSpan);
        if (span >= dataSpan)
            return {};
        double min = lo;
        if (min < dataMin)
            min = dataMin;
        if (min + span > dataMax)
            min = dataMax - span;
        return makeWindow(min, min + span);
    }

    /** Moves the window by `delta` (same width), stopped by the data edges. "Show all" stays "show all". */
    inline Window pan(const Window& win, double delta, double dataMin, double dataMax, double minSpan = MinSpanMs) {
        if (!win.Active || !std::isfinite(delta))
            return win;
        return clamp(makeWindow(win.Min + delta, win.Max + delta), dataMin, dataMax, minSpan);
    }

    /** Moves one edge to `to`. The edge cannot cross the other one (minimum width) or leave the data. */
    inline Window resize(const Window& win, bool minEdge, double to, double dataMin, double dataMax, double minSpan = MinSpanMs) {
        if (!std::isfinite(to) || !std::isfinite(dataMin) || !std::isfinite(dataMax) || dataMax - dataMin <= minSpan)
            return {};
        const Extent cur = resolve(win, dataMin, dataMax);
        if (minEdge) {
            const double min = std::min(std::max(to, dataMin), cur.Max - minSpan);
            return clamp(makeWindow(min, cur.Max), dataMin, dataMax, minSpan);
        }
        const double max = std::max(std::min(to, dataMax), cur.Min + minSpan);
        return clamp(makeWindow(cur.Min, max), dataMin, dataMax, minSpan);
    }

    /**
     * Adapts the window to changed data. A window that touched the old right edge (`oldDataMax`) follows the
     * newest value with the same width. Any other window keeps its position in time; if old samples were dropped and
     * its left edge is no longer in the data it keeps its width and slides right. Data not wider than the window gives
     * "show all".
     */
    inline Window follow(const Window& win, bool hasOldMax, double oldDataMax, double dataMin, double dataMax,
                         double minSpan = MinSpanMs) {
        if (!win.Active)
            return {};
        if (hasOldMax && win.Max >= oldDataMax) {
            const double shift = dataMax - oldDataMax;
            return clamp(makeWindow(win.Min + shift, win.Max + shift), dataMin, dataMax, minSpan);
        }
        return clamp(win, dataMin, dataMax, minSpan);
    }

    /** Zooms around `anchor` by `factor` (<1 zooms in, >1 out); the anchor keeps its relative position. */
    inline Window zoomAround(const Window& win, double anchor, double factor, double dataMin, double dataMax,
                             double minSpan = MinSpanMs) {
        if (!std::isfinite(anchor) || !std::isfinite(factor) || factor <= 0.0 || dataMax - dataMin <= minSpan)
            return win.Active ? clamp(win, dataMin, dataMax, minSpan) : Window{};
        const Extent cur = resolve(win, dataMin, dataMax);
        const double span = cur.Max - cur.Min;
        const double next = std::min(std::max(span * factor, minSpan), dataMax - dataMin);
        const double rel = span > 0.0 ? std::min(std::max((anchor - cur.Min) / span, 0.0), 1.0) : 0.5;
        const double min = anchor - rel * next;
        return clamp(makeWindow(min, min + next), dataMin, dataMax, minSpan);
    }

    /** Position of `ms` in [min, max] as 0..1 (clamped). 0 for an empty range. */
    inline double fractionOf(double ms, double min, double max) {
        if (!(max > min))
            return 0.0;
        return std::min(std::max((ms - min) / (max - min), 0.0), 1.0);
    }

    /** Time at `fraction` (clamped to 0..1) of [min, max]. */
    inline double msAt(double fraction, double min, double max) {
        return min + std::min(std::max(fraction, 0.0), 1.0) * (max - min);
    }
}

#endif //DIGITALTWIN_TIMERANGE_H
