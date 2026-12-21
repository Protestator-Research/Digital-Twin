#include "SampleChartItem.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <limits>

#include <QDateTime>
#include <QCursor>
#include <QHoverEvent>
#include <QPolygonF>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QWheelEvent>

#include "../Models/VariableHistory.h"
#include "Format.h"
#include "SampleTableModel.h"

namespace DigitalTwin::Client {
    namespace {
        /** Wheel zoom: factor per 100 px of the wheel (a notch is 100), like the Rust UI. */
        const double WheelZoom = std::exp(0.15);
        constexpr double MinBoxPx = 22.0;
        /** Width of an overview handle (TimeRangeBar.svelte .handle); the min handle starts 1 px left of the box, the max handle ends 1 px right of it. */
        constexpr double HandleW = 9.0;
        constexpr double HandleOverhang = 1.0;

        using ChartMath::Point;
        using ChartMath::lowerBound;

        double timeStepFor(double spanMs, double maxTicks) {
            static const double steps[] = {
                1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 15000, 30000,
                60000, 120000, 300000, 600000, 900000, 1800000, 3600000, 7200000, 10800000,
                21600000, 43200000, 86400000, 2 * 86400000.0, 7 * 86400000.0, 30 * 86400000.0, 90 * 86400000.0,
                365 * 86400000.0};
            for (const double step : steps)
                if (spanMs / step <= maxTicks)
                    return step;
            return steps[std::size(steps) - 1];
        }

        QString timeLabel(double ms, double spanMs) {
            if (spanMs <= 10000.0)
                return Format::formatTime(ms);
            if (spanMs <= 86400000.0)
                return Format::formatTime(ms).left(8);
            return Format::formatDateTime(ms).left(16);
        }
    }

    SampleChartItem::SampleChartItem(QQuickItem* parent) : QQuickPaintedItem(parent) {
        setAcceptedMouseButtons(Qt::LeftButton);
        setAcceptHoverEvents(true);
        setAntialiasing(true);
        Font.setPixelSize(11);
        Font.setFamilies({QStringLiteral("Consolas"), QStringLiteral("Menlo"), QStringLiteral("monospace")});
    }

    SampleChartItem::~SampleChartItem() = default;

    void SampleChartItem::changed() {
        update();
        emit windowChanged();
    }

    void SampleChartItem::disconnectSamples() {
        if (VersionConnection)
            QObject::disconnect(VersionConnection);
        VersionConnection = {};
    }

    void SampleChartItem::setSamples(SampleTableModel* samples) {
        if (Samples.data() == samples)
            return;
        disconnectSamples();
        Samples = samples;
        Selecting = false;
        Drag = Part::None;
        setReadout({});
        if (samples)
            VersionConnection = connect(samples, &SampleTableModel::versionChanged, this, &SampleChartItem::changed);
        emit samplesChanged();
        changed();
    }

    void SampleChartItem::setOverview(bool overview) {
        if (Overview == overview)
            return;
        Overview = overview;
        emit overviewChanged();
        update();
    }

#define DT_COLOR_SETTER(Name, Member)                                  \
    void SampleChartItem::set##Name(const QColor& color) {             \
        if (Member == color)                                           \
            return;                                                    \
        Member = color;                                                \
        emit colorsChanged();                                          \
        update();                                                      \
    }
    DT_COLOR_SETTER(LineColor, LineColor)
    DT_COLOR_SETTER(AreaColor, FillColor)
    DT_COLOR_SETTER(GridColor, GridColor)
    DT_COLOR_SETTER(AxisColor, AxisColor)
    DT_COLOR_SETTER(BackgroundColor, BackgroundColor)
    DT_COLOR_SETTER(AccentColor, AccentColor)
    DT_COLOR_SETTER(AccentInkColor, AccentInkColor)
#undef DT_COLOR_SETTER

    void SampleChartItem::setFont(const QFont& font) {
        if (Font == font)
            return;
        Font = font;
        emit fontChanged();
        update();
    }

    bool SampleChartItem::hasData() const {
        return Samples && Samples->hasData();
    }

    bool SampleChartItem::windowed() const {
        return Samples && Samples->windowed();
    }

    double SampleChartItem::windowStart() const {
        return Samples ? Samples->windowStart() : 0.0;
    }

    double SampleChartItem::windowEnd() const {
        return Samples ? Samples->windowEnd() : 0.0;
    }

    void SampleChartItem::setWindowStart(double ms) {
        if (Samples)
            Samples->setWindow(ms, Samples->windowEnd());
    }

    void SampleChartItem::setWindowEnd(double ms) {
        if (Samples)
            Samples->setWindow(Samples->windowStart(), ms);
    }

    void SampleChartItem::showAll() {
        if (Samples)
            Samples->showAll();
    }

    void SampleChartItem::setReadout(const QString& text) {
        if (Readout == text)
            return;
        Readout = text;
        emit readoutChanged();
    }

    SampleChartItem::Plot SampleChartItem::plotFor(const QSizeF& size) const {
        Plot plot;
        if (Overview) {
            plot.Width = size.width();
            plot.Height = size.height();
            return plot;
        }
        const bool isBool = Samples && Samples->valueType() == QLatin1String("boolean");
        plot.Left = isBool ? 52.0 : 64.0;
        plot.Top = 8.0;
        plot.Width = std::max(1.0, size.width() - plot.Left - 14.0);
        plot.Height = std::max(1.0, size.height() - plot.Top - 28.0);
        return plot;
    }

    TimeRange::Extent SampleChartItem::shownRange() const {
        TimeRange::Extent range{0.0, 1.0};
        if (!Samples || !Samples->hasData())
            return range;
        range = {Samples->windowStart(), Samples->windowEnd()};
        // One sample (or several at the same time) has no width: show a second around it.
        if (!(range.Max > range.Min))
            range = {range.Min - 500.0, range.Max + 500.0};
        return range;
    }

    double SampleChartItem::timeAtX(double x, const Plot& plot) const {
        const TimeRange::Extent range = shownRange();
        return TimeRange::msAt(plot.Width > 0 ? (x - plot.Left) / plot.Width : 0.0, range.Min, range.Max);
    }

    void SampleChartItem::paint(QPainter* painter) {
        paintContents(*painter, size());
    }

    void SampleChartItem::paintContents(QPainter& painter, const QSizeF& size) const {
        if (size.width() < 2 || size.height() < 2 || !Samples)
            return;
        painter.setRenderHint(QPainter::Antialiasing, true);
        if (Overview)
            paintOverview(painter, size);
        else
            paintChart(painter, size);
    }

    QImage SampleChartItem::renderImage(double scale) const {
        if (!(scale > 0.0))
            scale = 1.0;
        const QSizeF logical = size();
        QImage image(QSize(std::max(1, static_cast<int>(std::ceil(logical.width() * scale))),
                           std::max(1, static_cast<int>(std::ceil(logical.height() * scale)))),
                     QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        painter.scale(scale, scale);
        paintContents(painter, logical);
        painter.end();
        return image;
    }

    void SampleChartItem::paintChart(QPainter& painter, const QSizeF& size) const {
        if (!Samples->hasData())
            return;
        const Plot plot = plotFor(size);
        const TimeRange::Extent range = shownRange();
        const bool isBool = Samples->valueType() == QLatin1String("boolean");
        const bool stepped = Samples->stepped();
        const ChartMath::Series& prepared = Samples->numericSeries();   // kept until the samples change
        const std::vector<Point>& series = prepared.Points;

        // The value axis fits the visible part (all data if nothing is visible).
        double lo = std::numeric_limits<double>::infinity();
        double hi = -std::numeric_limits<double>::infinity();
        const size_t visibleFrom = lowerBound(series, range.Min);
        const size_t visibleTo = ChartMath::upperBound(series, range.Max);
        for (size_t i = visibleFrom; i < visibleTo; ++i)
            if (series[i].Ok) {
                lo = std::min(lo, series[i].V);
                hi = std::max(hi, series[i].V);
            }
        if (lo > hi && prepared.HasValues) {
            lo = prepared.Lo;
            hi = prepared.Hi;
        }
        if (isBool) {
            lo = -0.15;
            hi = 1.15;
        } else if (lo > hi) {
            lo = 0.0;
            hi = 1.0;
        } else if (lo == hi) {
            const double delta = std::fabs(lo) * 0.05 > 0.0 ? std::fabs(lo) * 0.05 : 1.0;
            lo -= delta;
            hi += delta;
        } else {
            const double pad = (hi - lo) * 0.08;
            lo -= pad;
            hi += pad;
        }
        const double spanMs = range.Max - range.Min;
        auto X = [&](double t) { return plot.Left + (t - range.Min) / spanMs * plot.Width; };
        auto Y = [&](double v) { return plot.Top + plot.Height - (v - lo) / (hi - lo) * plot.Height; };

        painter.setFont(Font);
        const QFontMetricsF metrics(Font);
        QPen gridPen(GridColor, 1.0);
        gridPen.setCosmetic(true);

        // Value axis.
        std::vector<double> yTicks;
        if (isBool) {
            yTicks = {0.0, 1.0};
        } else {
            yTicks = ChartMath::valueTicks(lo, hi, plot.Height / 38.0);
        }
        for (const double v : yTicks) {
            const double y = Y(v);
            painter.setPen(gridPen);
            painter.drawLine(QPointF(plot.Left, y), QPointF(plot.Left + plot.Width, y));
            const QString label = isBool ? (v == 0.0 ? QStringLiteral("false") : QStringLiteral("true")) : Format::formatAxisNumber(v);
            painter.setPen(AxisColor);
            painter.drawText(QRectF(0, y - metrics.height() / 2, plot.Left - 6, metrics.height()),
                             Qt::AlignRight | Qt::AlignVCenter, label);
        }

        // Time axis (ticks at multiples of the step in local time).
        const double step = timeStepFor(spanMs, std::max(2.0, plot.Width / 100.0));
        const double offset = static_cast<double>(QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(range.Min)).offsetFromUtc()) * 1000.0;
        for (const double t : ChartMath::timeTicks(range.Min, range.Max, step, offset)) {
            const double x = X(t);
            painter.setPen(gridPen);
            painter.drawLine(QPointF(x, plot.Top), QPointF(x, plot.Top + plot.Height));
            painter.setPen(AxisColor);
            const QString label = timeLabel(t, spanMs);
            const double w = metrics.horizontalAdvance(label);
            const double left = std::clamp(x - w / 2, 0.0, std::max(0.0, size.width() - w));
            painter.drawText(QPointF(left, plot.Top + plot.Height + 4 + metrics.ascent()), label);
        }

        // The series, clipped to the plot.
        painter.save();
        painter.setClipRect(QRectF(plot.Left, plot.Top, plot.Width, plot.Height));
        const size_t first = [&]() { const size_t i = lowerBound(series, range.Min); return i > 0 ? i - 1 : i; }();
        size_t last = lowerBound(series, range.Max);
        last = std::min(series.size(), last + 1);
        const double bottom = plot.Top + plot.Height;
        std::vector<QPointF> segment;
        size_t visibleCount = 0;
        // More points than pixels: one group (first, lowest, highest, last) per pixel column, as the overview does.
        std::vector<Point> reduced;
        const std::vector<Point>* drawn = &series;
        size_t drawFirst = first;
        size_t drawLast = last;
        if (static_cast<double>(last - first) > plot.Width) {
            reduced = ChartMath::decimateColumns(series, first, last, range.Min, plot.Width / spanMs);
            drawn = &reduced;
            drawFirst = 0;
            drawLast = reduced.size();
        }
        auto flush = [&]() {
            if (segment.empty())
                return;
            QPolygonF area;
            for (const QPointF& p : segment)
                area << p;
            area << QPointF(segment.back().x(), bottom) << QPointF(segment.front().x(), bottom);
            painter.setPen(Qt::NoPen);
            painter.setBrush(FillColor);
            painter.drawPolygon(area);
            QPen linePen(LineColor, 1.5);
            linePen.setCosmetic(true);
            linePen.setJoinStyle(Qt::RoundJoin);
            painter.setPen(linePen);
            painter.setBrush(Qt::NoBrush);
            painter.drawPolyline(segment.data(), static_cast<int>(segment.size()));
            segment.clear();
        };
        for (size_t i = first; i < last; ++i)
            if (series[i].Ok && series[i].T >= range.Min && series[i].T <= range.Max)
                ++visibleCount;
        for (size_t i = drawFirst; i < drawLast; ++i) {
            const Point& p = (*drawn)[i];
            if (!p.Ok) {
                flush();
                continue;
            }
            const QPointF pos(X(p.T), Y(p.V));
            if (!segment.empty() && stepped)
                segment.emplace_back(pos.x(), segment.back().y());
            segment.push_back(pos);
        }
        flush();
        if (visibleCount < 60) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(LineColor);
            for (size_t i = first; i < last; ++i)
                if (series[i].Ok)
                    painter.drawEllipse(QPointF(X(series[i].T), Y(series[i].V)), 2.0, 2.0);
        }
        painter.restore();

        // Hover cursor.
        if (CursorX >= plot.Left && CursorX <= plot.Left + plot.Width && !series.empty()) {
            const double t = timeAtX(CursorX, plot);
            size_t i = lowerBound(series, t);
            if (i >= series.size() || (i > 0 && std::fabs(series[i - 1].T - t) <= std::fabs(series[i].T - t)))
                i = i > 0 ? i - 1 : 0;
            const Point& p = series[i];
            if (p.Ok && p.T >= range.Min && p.T <= range.Max) {
                QColor cursor = AxisColor;
                cursor.setAlpha(110);
                QPen cursorPen(cursor, 1.0, Qt::DashLine);
                cursorPen.setCosmetic(true);
                painter.setPen(cursorPen);
                painter.drawLine(QPointF(X(p.T), plot.Top), QPointF(X(p.T), bottom));
                painter.setPen(QPen(BackgroundColor, 1.5));
                painter.setBrush(LineColor);
                painter.drawEllipse(QPointF(X(p.T), Y(p.V)), 3.5, 3.5);
            }
        }

        // Selection while dragging.
        if (Selecting) {
            QColor selection = AccentColor;
            selection.setAlpha(40);
            const double a = std::clamp(std::min(SelectStartX, SelectX), plot.Left, plot.Left + plot.Width);
            const double b = std::clamp(std::max(SelectStartX, SelectX), plot.Left, plot.Left + plot.Width);
            painter.setPen(Qt::NoPen);
            painter.setBrush(selection);
            painter.drawRect(QRectF(a, plot.Top, b - a, plot.Height));
        }
    }

    void SampleChartItem::boxPixels(double width, double& left, double& right) const {
        const double dataMin = Samples->dataMin();
        const double dataMax = Samples->dataMax();
        left = TimeRange::fractionOf(Samples->windowStart(), dataMin, dataMax) * width;
        right = TimeRange::fractionOf(Samples->windowEnd(), dataMin, dataMax) * width;
        // At least MinBoxPx wide so that both handles can be grabbed; only the drawing is padded.
        if (width > MinBoxPx && right - left < MinBoxPx) {
            const double centre = (left + right) / 2;
            const double lo = std::clamp(centre - MinBoxPx / 2, 0.0, width - MinBoxPx);
            left = lo;
            right = lo + MinBoxPx;
        }
    }

    void SampleChartItem::paintOverview(QPainter& painter, const QSizeF& size) const {
        if (!Samples->hasData())
            return;
        const double w = size.width();
        const double h = size.height();
        const double dataMin = Samples->dataMin();
        const double dataMax = Samples->dataMax();
        const double span = dataMax - dataMin;
        const ChartMath::Series& prepared = Samples->numericSeries();
        const std::vector<Point>& series = prepared.Points;
        const double lo = prepared.Lo;
        const double hi = prepared.Hi;
        if (prepared.HasValues) {
            const double padY = 3.0;
            auto Y = [&](double v) { return hi == lo ? h / 2 : h - padY - (v - lo) / (hi - lo) * (h - 2 * padY); };
            auto X = [&](double t) { return span > 0 ? (t - dataMin) / span * (w - 1) : w / 2; };
            QPen linePen(LineColor, 1.0);
            linePen.setCosmetic(true);
            painter.setPen(linePen);
            painter.setBrush(Qt::NoBrush);
            if (static_cast<double>(series.size()) <= w) {
                const bool stepped = Samples->stepped();
                std::vector<QPointF> segment;
                auto flush = [&]() {
                    if (segment.size() > 1)
                        painter.drawPolyline(segment.data(), static_cast<int>(segment.size()));
                    else if (segment.size() == 1)
                        painter.drawPoint(segment.front());
                    segment.clear();
                };
                for (const Point& p : series) {
                    if (!p.Ok) {
                        flush();
                        continue;
                    }
                    const QPointF pos(X(p.T), Y(p.V));
                    if (!segment.empty() && stepped)
                        segment.emplace_back(pos.x(), segment.back().y());
                    segment.push_back(pos);
                }
                flush();
            } else {
                // Many samples: one min/max column per pixel; each column also reaches the previous value.
                const int columns = std::max(1, static_cast<int>(w));
                std::vector<double> colMin(static_cast<size_t>(columns), std::numeric_limits<double>::infinity());
                std::vector<double> colMax(static_cast<size_t>(columns), -std::numeric_limits<double>::infinity());
                std::vector<double> colLast(static_cast<size_t>(columns), std::nan(""));
                for (const Point& p : series) {
                    if (!p.Ok)
                        continue;
                    const int c = std::clamp(static_cast<int>(std::lround(X(p.T))), 0, columns - 1);
                    const auto ci = static_cast<size_t>(c);
                    colMin[ci] = std::min(colMin[ci], p.V);
                    colMax[ci] = std::max(colMax[ci], p.V);
                    colLast[ci] = p.V;
                }
                double prev = std::nan("");
                painter.setPen(Qt::NoPen);
                painter.setBrush(LineColor);
                for (int c = 0; c < columns; ++c) {
                    const auto ci = static_cast<size_t>(c);
                    if (colMin[ci] == std::numeric_limits<double>::infinity())
                        continue;
                    double a = colMin[ci];
                    double b = colMax[ci];
                    if (!std::isnan(prev)) {
                        a = std::min(a, prev);
                        b = std::max(b, prev);
                    }
                    const double top = Y(b);
                    painter.drawRect(QRectF(c, top, 1.0, std::max(1.0, Y(a) - top)));
                    prev = colLast[ci];
                }
            }
        }

        // The window: the rest is dimmed, the window gets a frame and two handles.
        if (!(span > 0))
            return;
        double left = 0;
        double right = 0;
        boxPixels(w, left, right);
        QColor dim = BackgroundColor;
        dim.setAlpha(150);
        painter.setPen(Qt::NoPen);
        painter.setBrush(dim);
        if (left > 0)
            painter.drawRect(QRectF(0, 0, left, h));
        if (right < w)
            painter.drawRect(QRectF(right, 0, w - right, h));
        QPen frame(AccentColor, 1.0);
        frame.setCosmetic(true);
        painter.setPen(frame);
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(QRectF(left + 0.5, 0.5, std::max(0.0, right - left - 1.0), h - 1.0));
        // The handles (TimeRangeBar.svelte .handle): 9 px wide, full height, accent colour, rounded on the outer side,
        // with a grip of three 1 px lines in the accent ink colour. The min handle starts 1 px left of the box, the
        // max handle ends 1 px right of it.
        QColor grip = AccentInkColor;
        grip.setAlphaF(grip.alphaF() * 0.8);
        auto drawHandle = [&](double x, bool outerLeft) {
            painter.save();
            painter.setClipRect(QRectF(x, 0, HandleW, h));
            painter.setPen(Qt::NoPen);
            painter.setBrush(AccentColor);
            // A rounded rectangle that is wider than the handle: the corners on the inner side are cut off.
            painter.drawRoundedRect(outerLeft ? QRectF(x, 0, HandleW + 3.0, h) : QRectF(x - 3.0, 0, HandleW + 3.0, h), 3.0, 3.0);
            painter.setBrush(grip);
            const double centre = std::floor(x + HandleW / 2.0);
            const double gripHeight = std::min(12.0, h);
            const double top = std::round((h - gripHeight) / 2.0);
            for (const double dx : {-2.0, 0.0, 2.0})
                painter.drawRect(QRectF(centre + dx, top, 1.0, gripHeight));
            painter.restore();
        };
        drawHandle(left - HandleOverhang, true);
        drawHandle(right + HandleOverhang - HandleW, false);
    }

    SampleChartItem::Part SampleChartItem::overviewPartAt(double x, double left, double right) {
        const double minHandleLeft = left - HandleOverhang;
        const double maxHandleLeft = right + HandleOverhang - HandleW;
        const bool inMin = x >= minHandleLeft && x <= minHandleLeft + HandleW;
        const bool inMax = x >= maxHandleLeft && x <= maxHandleLeft + HandleW;
        if (inMin && inMax)
            return std::fabs(x - (minHandleLeft + HandleW / 2)) <= std::fabs(x - (maxHandleLeft + HandleW / 2)) ? Part::Start : Part::End;
        if (inMin)
            return Part::Start;
        if (inMax)
            return Part::End;
        if (x > left && x < right)
            return Part::Middle;
        return Part::None;
    }

    // --- mouse ------------------------------------------------------------------------------------------------

    void SampleChartItem::updateReadout(double x) {
        CursorX = x;
        QString text;
        if (!Overview && Samples && Samples->hasData()) {
            const Plot plot = plotFor(size());
            if (x >= plot.Left && x <= plot.Left + plot.Width) {
                const std::vector<Point>& series = Samples->numericSeries().Points;
                const double t = timeAtX(x, plot);
                size_t i = lowerBound(series, t);
                if (i >= series.size() || (i > 0 && std::fabs(series[i - 1].T - t) <= std::fabs(series[i].T - t)))
                    i = i > 0 ? i - 1 : 0;
                if (!series.empty())
                    text = Format::formatDateTime(series[i].T) + QStringLiteral("   ") +
                           VariableHistory::displayText(series[i].Sample->Value);
            } else {
                CursorX = -1;
            }
        }
        setReadout(text);
        update();
    }

    void SampleChartItem::hoverMoveEvent(QHoverEvent* event) {
        if (!Overview) {
            updateReadout(event->position().x());
            return;
        }
        if (!Samples || !(Samples->dataMax() > Samples->dataMin()))
            return;
        double left = 0, right = 0;
        boxPixels(width(), left, right);
        const double x = event->position().x();
        const Part part = overviewPartAt(x, left, right);
        if (part == Part::Start || part == Part::End)
            setCursor(QCursor(Qt::SizeHorCursor));
        else if (part == Part::Middle)
            setCursor(Samples->windowed() ? Qt::OpenHandCursor : Qt::ArrowCursor);
        else
            setCursor(QCursor(Qt::ArrowCursor));
    }

    void SampleChartItem::hoverLeaveEvent(QHoverEvent*) {
        if (!Overview) {
            CursorX = -1;
            setReadout({});
            update();
        }
    }

    void SampleChartItem::mousePressEvent(QMouseEvent* event) {
        if (!Samples || !Samples->hasData() || event->button() != Qt::LeftButton) {
            event->ignore();
            return;
        }
        const double x = event->position().x();
        if (!Overview) {
            const Plot plot = plotFor(size());
            if (x < plot.Left || x > plot.Left + plot.Width) {
                event->ignore();
                return;
            }
            Selecting = true;
            SelectStartX = SelectX = x;
            event->accept();
            return;
        }
        const double dataMin = Samples->dataMin();
        const double dataMax = Samples->dataMax();
        if (!(dataMax > dataMin)) {
            event->ignore();
            return;
        }
        const double ms = TimeRange::msAt(width() > 0 ? x / width() : 0.0, dataMin, dataMax);
        double left = 0, right = 0;
        boxPixels(width(), left, right);
        Part part = overviewPartAt(x, left, right);
        TimeRange::Window startWindow = Samples->window();
        if (part == Part::None) {
            // A click next to the window centres it there; dragging on goes on moving it.
            if (!startWindow.Active) {
                event->ignore();
                return;
            }
            const double centre = (startWindow.Min + startWindow.Max) / 2;
            startWindow = TimeRange::pan(startWindow, ms - centre, dataMin, dataMax);
            Samples->applyWindow(startWindow);
            part = Part::Middle;
        }
        const TimeRange::Extent current = TimeRange::resolve(startWindow, dataMin, dataMax);
        Drag = part;
        DragOffset = part == Part::Start ? ms - current.Min : part == Part::End ? ms - current.Max : 0.0;
        DragStartMs = ms;
        DragStartWindow = startWindow;
        if (part == Part::Middle && startWindow.Active)
            setCursor(QCursor(Qt::ClosedHandCursor));
        event->accept();
    }

    void SampleChartItem::mouseMoveEvent(QMouseEvent* event) {
        const double x = event->position().x();
        if (!Overview) {
            if (Selecting) {
                SelectX = x;
                update();
            }
            updateReadout(x);
            return;
        }
        if (Drag == Part::None || !Samples || !Samples->hasData())
            return;
        const double dataMin = Samples->dataMin();
        const double dataMax = Samples->dataMax();
        const double ms = TimeRange::msAt(width() > 0 ? x / width() : 0.0, dataMin, dataMax);
        if (Drag == Part::Middle)
            Samples->applyWindow(TimeRange::pan(DragStartWindow, ms - DragStartMs, dataMin, dataMax));
        else
            Samples->applyWindow(TimeRange::resize(DragStartWindow, Drag == Part::Start, ms - DragOffset, dataMin, dataMax));
    }

    void SampleChartItem::mouseReleaseEvent(QMouseEvent* event) {
        if (!Overview) {
            if (Selecting) {
                Selecting = false;
                if (Samples && std::fabs(SelectX - SelectStartX) >= 4.0) {
                    const Plot plot = plotFor(size());
                    const double a = timeAtX(std::min(SelectStartX, SelectX), plot);
                    const double b = timeAtX(std::max(SelectStartX, SelectX), plot);
                    Samples->setWindow(a, b);
                }
                update();
            }
            event->accept();
            return;
        }
        Drag = Part::None;
        unsetCursor();
        event->accept();
    }

    void SampleChartItem::mouseDoubleClickEvent(QMouseEvent* event) {
        Selecting = false;
        Drag = Part::None;
        showAll();
        update();
        event->accept();
    }

    void SampleChartItem::wheelEvent(QWheelEvent* event) {
        if (Overview || !Samples || !Samples->hasData()) {
            event->ignore();
            return;
        }
        // Browser deltaY is about +100 per notch scrolled down (= zoom out); Qt gives -120 per notch scrolled down.
        const double dy = -static_cast<double>(event->angleDelta().y()) * 100.0 / 120.0;
        if (dy == 0.0) {
            event->ignore();
            return;
        }
        const Plot plot = plotFor(size());
        const double anchor = timeAtX(event->position().x(), plot);
        Samples->zoomAround(anchor, std::pow(WheelZoom, dy / 100.0));
        event->accept();
    }
}
