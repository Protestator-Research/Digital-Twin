//
// Created by Moritz Herzog on 11.09.24.
//

#ifndef DIGITALTWIN_TABCONTENTWIDGET_H
#define DIGITALTWIN_TABCONTENTWIDGET_H

#include <QWidget>
#include <QChartView>
#include <QLineSeries>
#include <QString>

#include <Model/State/StateTypes.h>

class QChart;
class QDateTimeAxis;
class QValueAxis;
class QTimer;

namespace DigitalTwin::Client {
    QT_BEGIN_NAMESPACE
    namespace Ui { class TabContentWidget; }
    QT_END_NAMESPACE

    class VariableHistory;
    class VariableHistoryTableModel;

    /**
     * Shows the recorded values of one variable as a table and, for numeric variables, as a line chart over the time.
     */
    class TabContentWidget : public QWidget {
    Q_OBJECT

        // The numbers are the pages of the stacked widget.
        enum TabContentWidgetStatus {
            LineView = 0,
            TableView
        };

    public:
        TabContentWidget(VariableHistory* history, QString variablePath, Model::ValueType valueType, Model::ElementKind kind, QWidget *parent = nullptr);
        ~TabContentWidget() override;

        [[nodiscard]] const QString& variablePath() const;

    protected:
        void showEvent(QShowEvent* event) override;

    private:
        void makeConnection();
        void setupUi();
        void setupChart();
        void setupTable();

        /** The chart is out of date; it is rebuilt after a short pause, and only while it is visible. */
        void markChartDirty();
        [[nodiscard]] bool isChartShown() const;
        /** Rebuilds the series from the history and fits the axes, if the chart is visible and out of date. */
        void refreshChart();

        Ui::TabContentWidget *ui;
        VariableHistory* History;
        QString VariablePath;
        bool IsNumeric;

        VariableHistoryTableModel* TableModel = nullptr;
        // Owned by the chart view (chart) and the chart (series, axes).
        QChartView* ChartView = nullptr;
        QChart* Chart = nullptr;
        QLineSeries* LineSeries = nullptr;
        QDateTimeAxis* TimeAxis = nullptr;
        QValueAxis* ValueAxis = nullptr;
        QTimer* RefreshTimer = nullptr;
        bool ChartDirty = true;
        bool TableAtBottom = true;

        TabContentWidgetStatus InternalStatus;

    private slots:
        void toogleButtonClicked();
    };
} // DigitalTwin::Client

#endif //DIGITALTWIN_TABCONTENTWIDGET_H
