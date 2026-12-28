//
// Created by Moritz Herzog on 11.09.24.
//

// You may need to build the project (run Qt uic code generator) to get "ui_TabContentWidget.h" resolved

#include "TabContentWidget.h"
#include "ui_TabContentWidget.h"
#include "../../Models/VariableHistory.h"
#include "../../Models/VariableHistoryTableModel.h"

#include <algorithm>
#include <cmath>

#include <QChart>
#include <QDateTime>
#include <QDateTimeAxis>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QScrollBar>
#include <QTimer>
#include <QValueAxis>

namespace DigitalTwin::Client {
    namespace {
        bool isNumericType(Model::ValueType type) {
            switch (type) {
            case Model::ValueType::Real:
            case Model::ValueType::Integer:
            case Model::ValueType::Boolean:
            case Model::ValueType::Rational:
                return true;
            case Model::ValueType::Complex:
            case Model::ValueType::String:
                break;
            }
            return false;
        }
    }

    TabContentWidget::TabContentWidget(VariableHistory* history, QString variablePath, Model::ValueType valueType, Model::ElementKind kind, QWidget *parent) :
            QWidget(parent),
            ui(new Ui::TabContentWidget),
            History(history),
            VariablePath(std::move(variablePath)),
            IsNumeric(isNumericType(valueType)),
            InternalStatus(TabContentWidgetStatus::TableView){
        ui->setupUi(this);

        setupUi();
        if (kind == Model::ElementKind::Attribute) {
            // Attributes have no MQTT topic of their own, see DigitalTwinManager.
            auto hint = new QLabel(tr("Attribute: no live MQTT values, only changes derived from other variables are shown."), this);
            hint->setWordWrap(true);
            ui->verticalLayout->insertWidget(1, hint);
        }
        setupTable();
        if (IsNumeric)
            setupChart();
        makeConnection();
    }

    TabContentWidget::~TabContentWidget() {
        // The table model, the chart view and everything below are children of this widget.
        delete ui;
    }

    const QString& TabContentWidget::variablePath() const {
        return VariablePath;
    }

    void TabContentWidget::setupUi() {
        ui->VariableLabel->setText(VariablePath);
        ui->stackedWidget->setCurrentIndex(InternalStatus);
        ui->ToggleViewButton->setText(tr("Toggle to Diagram"));
        if (!IsNumeric) {
            ui->ToggleViewButton->setEnabled(false);
            ui->ToggleViewButton->setToolTip(tr("Only variables with a numeric value can be shown as a diagram."));
        }
    }

    void TabContentWidget::setupTable() {
        TableModel = new VariableHistoryTableModel(History, VariablePath, this);
        ui->tableView->setModel(TableModel);
        ui->tableView->horizontalHeader()->setStretchLastSection(true);
        ui->tableView->resizeColumnToContents(VariableHistoryTableModel::TimeColumn);
        ui->tableView->scrollToBottom();

        // Follow new rows, unless the user scrolled up to read older ones.
        connect(TableModel, &QAbstractItemModel::rowsAboutToBeInserted, this, [this]() {
            const auto bar = ui->tableView->verticalScrollBar();
            TableAtBottom = bar->value() >= bar->maximum();
        });
        connect(TableModel, &QAbstractItemModel::rowsInserted, this, [this]() {
            if (TableAtBottom)
                ui->tableView->scrollToBottom();
        });
    }

    void TabContentWidget::setupChart() {
        ChartView = new QChartView(this);
        Chart = new QChart();
        ChartView->setChart(Chart);   // the view owns the chart
        LineSeries = new QLineSeries();
        Chart->addSeries(LineSeries);   // the chart owns the series
        Chart->legend()->hide();

        TimeAxis = new QDateTimeAxis();
        TimeAxis->setFormat("HH:mm:ss");
        TimeAxis->setTitleText(tr("Time"));
        Chart->addAxis(TimeAxis, Qt::AlignBottom);
        LineSeries->attachAxis(TimeAxis);

        ValueAxis = new QValueAxis();
        ValueAxis->setTitleText(tr("Value"));
        Chart->addAxis(ValueAxis, Qt::AlignLeft);
        LineSeries->attachAxis(ValueAxis);

        auto layout = new QHBoxLayout(ui->page);
        layout->addWidget(ChartView);

        // Coalesces the samples that arrive in a burst into one rebuild.
        RefreshTimer = new QTimer(this);
        RefreshTimer->setSingleShot(true);
        RefreshTimer->setInterval(100);
        connect(RefreshTimer, &QTimer::timeout, this, &TabContentWidget::refreshChart);
    }

    void TabContentWidget::makeConnection() {
        connect(ui->ToggleViewButton, &QPushButton::clicked, this, &TabContentWidget::toogleButtonClicked);
        if (!IsNumeric)
            return;
        connect(History, &VariableHistory::sampleAdded, this, [this](const QString& path) {
            if (path == VariablePath)
                markChartDirty();
        });
        connect(History, &VariableHistory::oldestSampleDropped, this, [this](const QString& path) {
            if (path == VariablePath)
                markChartDirty();
        });
    }

    void TabContentWidget::markChartDirty() {
        ChartDirty = true;
        if (isChartShown() && !RefreshTimer->isActive())
            RefreshTimer->start();
    }

    bool TabContentWidget::isChartShown() const {
        return IsNumeric && InternalStatus == LineView && isVisible();
    }

    void TabContentWidget::showEvent(QShowEvent* event) {
        QWidget::showEvent(event);
        refreshChart();
    }

    void TabContentWidget::refreshChart() {
        if (!ChartDirty || !isChartShown())
            return;
        ChartDirty = false;
        RefreshTimer->stop();

        QList<QPointF> points;
        const auto& samples = History->samples(VariablePath);
        points.reserve(static_cast<qsizetype>(samples.size()));
        for (const auto& sample : samples) {
            const auto number = VariableHistory::numericValue(sample.Value);
            if (number.has_value())
                points.append(QPointF(static_cast<qreal>(sample.Time.toMSecsSinceEpoch()), *number));
        }
        LineSeries->replace(points);

        constexpr qreal padMilliseconds = 1000.0;
        if (points.isEmpty()) {
            const auto now = QDateTime::currentDateTime();
            TimeAxis->setFormat("HH:mm:ss");
            TimeAxis->setRange(now.addSecs(-30), now);
            ValueAxis->setRange(0.0, 1.0);
            return;
        }

        qreal minX = points.first().x();
        qreal maxX = minX;
        qreal minY = points.first().y();
        qreal maxY = minY;
        for (const QPointF& point : std::as_const(points)) {
            minX = std::min(minX, point.x());
            maxX = std::max(maxX, point.x());
            minY = std::min(minY, point.y());
            maxY = std::max(maxY, point.y());
        }

        if (minX == maxX) {
            minX -= padMilliseconds;
            maxX += padMilliseconds;
        }
        // The date is shown when the span is longer than a day.
        TimeAxis->setFormat((maxX - minX) > 24.0 * 3600.0 * 1000.0 ? "yyyy-MM-dd HH:mm" : "HH:mm:ss");
        TimeAxis->setRange(QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(minX)),
                           QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(maxX)));

        // The padding is relative to the span and to the magnitude of the values, so that it works for tiny and
        // huge values; where the range cannot be widened without overflow the data range is used as it is.
        const qreal magnitude = std::max(std::fabs(minY), std::fabs(maxY));
        const qreal span = maxY - minY;
        qreal pad = 0.0;
        if (span == 0.0)
            pad = std::max(1.0, 0.05 * magnitude);
        else if (std::isfinite(span))
            pad = std::max(0.05 * span, 1e-6 * magnitude);
        const qreal low = minY - pad;
        const qreal high = maxY + pad;
        if (std::isfinite(low) && std::isfinite(high))
            ValueAxis->setRange(low, high);
        else
            ValueAxis->setRange(minY, maxY);
    }

    void TabContentWidget::toogleButtonClicked() {
        if(InternalStatus==TableView) {
            InternalStatus = LineView;
            ui->ToggleViewButton->setText(tr("Toggle to Table"));
        }
        else {
            InternalStatus = TableView;
            ui->ToggleViewButton->setText(tr("Toggle to Diagram"));
        }
        ui->stackedWidget->setCurrentIndex(InternalStatus);
        refreshChart();
    }
} // DigitalTwin::Client
