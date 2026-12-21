//
// Line chart of the numeric samples of one variable, and its overview bar. Painted with QPainter (no QtCharts).
//

#ifndef DIGITALTWIN_QUICK_SAMPLECHARTITEM_H
#define DIGITALTWIN_QUICK_SAMPLECHARTITEM_H

#include <QColor>
#include <QFont>
#include <QImage>
#include <QPointer>
#include <QQuickPaintedItem>
#include <QtQml/qqmlregistration.h>

#include "SampleTableModel.h"
#include "TimeRange.h"

class QPainter;

namespace DigitalTwin::Client {
    class SampleTableModel;

    /**
     * Mode `overview == false` (default): the chart. Line (steps for Boolean and Integer), light fill, grid, time
     * axis (local time), value axis fitted to the visible part, hover cursor with `readout`. Mouse wheel zooms around
     * the cursor, dragging with the left button selects a time range (which becomes the window), a double click
     * shows everything.
     *
     * Mode `overview == true`: the whole history as a thumbnail with the visible window on it (the TimeRangeBar).
     * Drag the middle to move the window, drag the left or right edge to change its start or end, click next to the
     * window to centre it there, double click shows everything.
     *
     * The window (start, end) is stored in the SampleTableModel `samples`, so a chart and an overview that use the
     * same model stay in step without any binding. The properties windowStart / windowEnd here are proxies: reading
     * gives the shown range (the whole data range if nothing is zoomed), writing sets the window (clamped to the data).
     */
    class SampleChartItem : public QQuickPaintedItem {
        Q_OBJECT
        QML_ELEMENT
        Q_MOC_INCLUDE("SampleTableModel.h")

        Q_PROPERTY(DigitalTwin::Client::SampleTableModel* samples READ samples WRITE setSamples NOTIFY samplesChanged)
        Q_PROPERTY(bool overview READ overview WRITE setOverview NOTIFY overviewChanged)
        Q_PROPERTY(QColor lineColor READ lineColor WRITE setLineColor NOTIFY colorsChanged)
        /** Colour of the area under the line (named areaColor because QQuickPaintedItem already has a fillColor). */
        Q_PROPERTY(QColor areaColor READ areaColor WRITE setAreaColor NOTIFY colorsChanged)
        Q_PROPERTY(QColor gridColor READ gridColor WRITE setGridColor NOTIFY colorsChanged)
        /** Colour of the axis labels and of the hover cursor. */
        Q_PROPERTY(QColor axisColor READ axisColor WRITE setAxisColor NOTIFY colorsChanged)
        /** Surface colour: dims the part of the overview outside the window and is the background of exported images. */
        Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor NOTIFY colorsChanged)
        /** Colour of the window frame and handles of the overview and of the selection while dragging. */
        Q_PROPERTY(QColor accentColor READ accentColor WRITE setAccentColor NOTIFY colorsChanged)
        /** Colour of the grip lines on the overview handles (drawn on the accent colour). */
        Q_PROPERTY(QColor accentInkColor READ accentInkColor WRITE setAccentInkColor NOTIFY colorsChanged)
        Q_PROPERTY(QFont font READ font WRITE setFont NOTIFY fontChanged)
        /** Time and value under the cursor, "2026-12-09 14:03:09.250   21.5"; empty if the cursor is outside. */
        Q_PROPERTY(QString readout READ readout NOTIFY readoutChanged)
        Q_PROPERTY(bool hasData READ hasData NOTIFY windowChanged)
        Q_PROPERTY(bool windowed READ windowed NOTIFY windowChanged)
        Q_PROPERTY(double windowStart READ windowStart WRITE setWindowStart NOTIFY windowChanged)
        Q_PROPERTY(double windowEnd READ windowEnd WRITE setWindowEnd NOTIFY windowChanged)
    public:
        explicit SampleChartItem(QQuickItem* parent = nullptr);
        ~SampleChartItem() override;

        void paint(QPainter* painter) override;

        [[nodiscard]] SampleTableModel* samples() const { return Samples.data(); }
        void setSamples(SampleTableModel* samples);
        [[nodiscard]] bool overview() const { return Overview; }
        void setOverview(bool overview);
        [[nodiscard]] QColor lineColor() const { return LineColor; }
        void setLineColor(const QColor& color);
        [[nodiscard]] QColor areaColor() const { return FillColor; }
        void setAreaColor(const QColor& color);
        [[nodiscard]] QColor gridColor() const { return GridColor; }
        void setGridColor(const QColor& color);
        [[nodiscard]] QColor axisColor() const { return AxisColor; }
        void setAxisColor(const QColor& color);
        [[nodiscard]] QColor backgroundColor() const { return BackgroundColor; }
        void setBackgroundColor(const QColor& color);
        [[nodiscard]] QColor accentColor() const { return AccentColor; }
        void setAccentColor(const QColor& color);
        [[nodiscard]] QColor accentInkColor() const { return AccentInkColor; }
        void setAccentInkColor(const QColor& color);
        [[nodiscard]] QFont font() const { return Font; }
        void setFont(const QFont& font);
        [[nodiscard]] QString readout() const { return Readout; }
        [[nodiscard]] bool hasData() const;
        [[nodiscard]] bool windowed() const;
        [[nodiscard]] double windowStart() const;
        [[nodiscard]] double windowEnd() const;
        void setWindowStart(double ms);
        void setWindowEnd(double ms);

        Q_INVOKABLE void showAll();

        /**
         * The chart as an image of size()*scale pixels with a transparent background (what ExportService puts a title
         * on). Does not need a window or a running scene graph.
         */
        [[nodiscard]] QImage renderImage(double scale = 1.0) const;

    signals:
        void samplesChanged();
        void overviewChanged();
        void colorsChanged();
        void fontChanged();
        void readoutChanged();
        void windowChanged();

    protected:
        void mousePressEvent(QMouseEvent* event) override;
        void mouseMoveEvent(QMouseEvent* event) override;
        void mouseReleaseEvent(QMouseEvent* event) override;
        void mouseDoubleClickEvent(QMouseEvent* event) override;
        void wheelEvent(QWheelEvent* event) override;
        void hoverMoveEvent(QHoverEvent* event) override;
        void hoverLeaveEvent(QHoverEvent* event) override;

    private:
        struct Plot {
            double Left = 0, Top = 0, Width = 0, Height = 0;
        };
        void paintContents(QPainter& painter, const QSizeF& size) const;
        void paintChart(QPainter& painter, const QSizeF& size) const;
        void paintOverview(QPainter& painter, const QSizeF& size) const;
        [[nodiscard]] Plot plotFor(const QSizeF& size) const;
        /** The shown time range; a range without width is widened to one second around the time. */
        [[nodiscard]] TimeRange::Extent shownRange() const;
        [[nodiscard]] double timeAtX(double x, const Plot& plot) const;
        void setReadout(const QString& text);
        void updateReadout(double x);
        void changed();
        void disconnectSamples();
        /** Overview: the pixel range of the window box (at least MinBoxPx wide). */
        void boxPixels(double width, double& left, double& right) const;

        enum class Part { None, Start, End, Middle };
        /** Overview: what is at x, given the pixel range of the window box; the handles are as wide as they are drawn. */
        [[nodiscard]] static Part overviewPartAt(double x, double left, double right);

        QPointer<SampleTableModel> Samples;
        bool Overview = false;
        QColor LineColor{0x0a, 0x6c, 0x7e};
        QColor FillColor{10, 108, 126, 31};
        QColor GridColor{27, 35, 40, 26};
        QColor AxisColor{0x56, 0x62, 0x6b};
        QColor BackgroundColor{0xfb, 0xfb, 0xfa};
        QColor AccentColor{0x0a, 0x6c, 0x7e};
        QColor AccentInkColor{0xff, 0xff, 0xff};
        QFont Font;
        QString Readout;
        double CursorX = -1;
        QMetaObject::Connection VersionConnection;

        // Chart: drag selection.
        bool Selecting = false;
        double SelectStartX = 0;
        double SelectX = 0;
        // Overview: drag of the window.
        Part Drag = Part::None;
        double DragOffset = 0;
        double DragStartMs = 0;
        TimeRange::Window DragStartWindow;
    };
}

#endif //DIGITALTWIN_QUICK_SAMPLECHARTITEM_H
