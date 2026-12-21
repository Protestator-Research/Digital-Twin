//
// Pure helpers of the chart (no Qt Quick, no painting): axis ticks, the prepared numeric series and its reduction to
// one min/max group per pixel column. Kept apart from SampleChartItem so that they can be tested without a window.
//

#ifndef DIGITALTWIN_QUICK_CHARTMATH_H
#define DIGITALTWIN_QUICK_CHARTMATH_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

#include "../Models/VariableHistory.h"

namespace DigitalTwin::Client::ChartMath {
    /** The axes never get more ticks than this, whatever the input (a loop over ticks always ends). */
    constexpr size_t MaxTicks = 50;

    /** One sample of the prepared series. */
    struct Point {
        double T = 0;
        double V = 0;
        bool Ok = false;   // the value is a finite number (a String, for example, is not)
        const VariableSample* Sample = nullptr;
    };

    /** The samples of a variable as numbers, sorted by time; built once per change of the data. */
    struct Series {
        std::vector<Point> Points;
        /** Smallest / largest value of the points with `Ok`; `HasValues` is false without any. */
        bool HasValues = false;
        double Lo = 0;
        double Hi = 0;
        /** SampleTableModel::dataVersion() this series was built for. */
        int DataVersion = -1;
    };

    /** The samples (sorted by time) as a series. */
    inline Series buildSeries(const std::vector<const VariableSample*>& sorted, int dataVersion) {
        Series series;
        series.DataVersion = dataVersion;
        series.Points.reserve(sorted.size());
        double lo = std::numeric_limits<double>::infinity();
        double hi = -std::numeric_limits<double>::infinity();
        for (const VariableSample* sample : sorted) {
            Point point;
            point.T = static_cast<double>(sample->Time.toMSecsSinceEpoch());
            point.Sample = sample;
            if (const auto value = VariableHistory::numericValue(sample->Value)) {
                point.V = *value;
                point.Ok = true;
                lo = std::min(lo, point.V);
                hi = std::max(hi, point.V);
            }
            series.Points.push_back(point);
        }
        series.HasValues = lo <= hi;
        if (series.HasValues) {
            series.Lo = lo;
            series.Hi = hi;
        }
        return series;
    }

    /** Index of the first point with T >= t. */
    inline size_t lowerBound(const std::vector<Point>& points, double t) {
        return static_cast<size_t>(std::lower_bound(points.begin(), points.end(), t,
                                                    [](const Point& p, double value) { return p.T < value; }) - points.begin());
    }

    /** Index of the first point with T > t. */
    inline size_t upperBound(const std::vector<Point>& points, double t) {
        return static_cast<size_t>(std::upper_bound(points.begin(), points.end(), t,
                                                    [](double value, const Point& p) { return value < p.T; }) - points.begin());
    }

    /** 1, 2, 5 times a power of ten that is >= `rough`; 1 for input that is no positive finite number. */
    inline double niceStep(double rough) {
        if (!(rough > 0.0) || !std::isfinite(rough))
            return 1.0;
        const double magnitude = std::pow(10.0, std::floor(std::log10(rough)));
        const double fraction = rough / magnitude;
        const double nice = fraction <= 1.0 ? 1.0 : fraction <= 2.0 ? 2.0 : fraction <= 5.0 ? 5.0 : 10.0;
        return nice * magnitude;
    }

    /**
     * Ticks of the value axis for [lo, hi], about `target` of them, at multiples of 1, 2 or 5 times a power of ten.
     * The ticks are computed from an integer index, never by adding the step to a running value: for values around
     * 1e16 (where one unit in the last place is 2) a step of 0.5 would not change the value and a loop on it would
     * never end. If the step is not resolvable at the size of the values (it is below a few ulp of max(|lo|, |hi|)),
     * only `lo` and `hi` are returned. At most MaxTicks values; empty for a range that is not finite.
     */
    inline std::vector<double> valueTicks(double lo, double hi, double target) {
        if (!std::isfinite(lo) || !std::isfinite(hi) || hi < lo)
            return {};
        if (hi == lo)
            return {lo};
        const double step = niceStep((hi - lo) / std::max(2.0, std::isfinite(target) ? target : 2.0));
        const double magnitude = std::max(std::fabs(lo), std::fabs(hi));
        const double ulp = std::nextafter(magnitude, std::numeric_limits<double>::infinity()) - magnitude;
        if (!(step > 8.0 * ulp) || !std::isfinite(step))
            return {lo, hi};
        const double first = std::ceil(lo / step);
        const double last = std::floor(hi / step + 1e-9);
        std::vector<double> ticks;
        if (!(last >= first))
            return ticks;
        const double wanted = last - first + 1.0;
        const size_t count = wanted > static_cast<double>(MaxTicks) ? MaxTicks : static_cast<size_t>(wanted);
        for (size_t i = 0; i < count; ++i) {
            const double v = (first + static_cast<double>(i)) * step;
            ticks.push_back(std::fabs(v) < step * 1e-9 ? 0.0 : v);
        }
        return ticks;
    }

    /**
     * Ticks of the time axis in [min, max] (milliseconds) at multiples of `step` in local time (`offsetMs` = the
     * offset of the local time from UTC). Computed from an integer index like valueTicks; if more than MaxTicks
     * would result the step is multiplied up to fit. Empty for input that is not finite or a step that is not positive.
     */
    inline std::vector<double> timeTicks(double min, double max, double step, double offsetMs) {
        std::vector<double> ticks;
        if (!std::isfinite(min) || !std::isfinite(max) || !std::isfinite(offsetMs) || !(step > 0.0) ||
            !std::isfinite(step) || max < min)
            return ticks;
        const double expected = (max - min) / step + 1.0;
        if (expected > static_cast<double>(MaxTicks))
            step *= std::ceil(expected / static_cast<double>(MaxTicks));
        const double first = std::ceil((min + offsetMs) / step);
        const double last = std::floor((max + offsetMs) / step + 1e-9);
        if (!(last >= first))
            return ticks;
        const double wanted = last - first + 1.0;
        const size_t count = wanted > static_cast<double>(MaxTicks) ? MaxTicks : static_cast<size_t>(wanted);
        for (size_t i = 0; i < count; ++i)
            ticks.push_back((first + static_cast<double>(i)) * step - offsetMs);
        return ticks;
    }

    /**
     * Reduces the points [first, last) of a series that has more points than the plot has pixels: per pixel column
     * (x = (T - t0) * pxPerMs, rounded down) the first, the lowest, the highest and the last point are kept, in time
     * order. A point without a value (`Ok` false) is kept as it is and ends the column, so gaps stay gaps. The
     * drawn lines are the same as with all points up to the resolution of a pixel.
     */
    inline std::vector<Point> decimateColumns(const std::vector<Point>& points, size_t first, size_t last, double t0, double pxPerMs) {
        std::vector<Point> out;
        last = std::min(last, points.size());
        if (first >= last)
            return out;
        bool open = false;
        double column = 0;
        size_t iFirst = 0, iMin = 0, iMax = 0, iLast = 0;
        auto flush = [&]() {
            if (!open)
                return;
            size_t picks[4] = {iFirst, iMin, iMax, iLast};
            std::sort(std::begin(picks), std::end(picks));
            size_t previous = static_cast<size_t>(-1);
            for (const size_t index : picks)
                if (index != previous) {
                    out.push_back(points[index]);
                    previous = index;
                }
            open = false;
        };
        for (size_t i = first; i < last; ++i) {
            const Point& p = points[i];
            if (!p.Ok) {
                flush();
                out.push_back(p);
                continue;
            }
            const double x = std::floor((p.T - t0) * pxPerMs);
            if (open && x != column)
                flush();
            if (!open) {
                open = true;
                column = x;
                iFirst = iMin = iMax = iLast = i;
            } else {
                if (p.V < points[iMin].V)
                    iMin = i;
                if (p.V > points[iMax].V)
                    iMax = i;
                iLast = i;
            }
        }
        flush();
        return out;
    }
}

#endif //DIGITALTWIN_QUICK_CHARTMATH_H
