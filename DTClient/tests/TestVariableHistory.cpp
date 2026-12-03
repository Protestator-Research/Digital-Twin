// Tests of the history of the variable values (recording, limit, conversion of values) and of its table model.
// No event loop is needed: the connections between the objects are direct.

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

#include <limits>

#include <QAbstractItemModel>
#include <QTimeZone>

#include "../src/Models/VariableHistory.h"
#include "../src/Models/VariableHistoryTableModel.h"

using namespace DigitalTwin::Client;
using namespace DigitalTwin::Model;

namespace {
    VariableValue realValue(double value) {
        VariableValue result;
        result.type = ValueType::Real;
        result.num = value;
        return result;
    }

    VariableValue textValue(ValueType type, const std::string& text) {
        VariableValue result;
        result.type = type;
        result.text = text;
        return result;
    }

    UpdateResult update(const std::string& path, double value, std::optional<std::chrono::system_clock::time_point> time = std::nullopt) {
        UpdateResult result;
        result.changes.push_back(VariableChange{path, realValue(value), false});
        result.timePoint = time;
        return result;
    }

    std::chrono::system_clock::time_point timePointOf(long long milliseconds) {
        return std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(milliseconds)));
    }

    // Records the first and last row of the signals of a model that insert or remove rows.
    struct RowSignals {
        std::vector<std::pair<int, int>> Rows;
        template <typename Signal>
        RowSignals(const QAbstractItemModel& model, Signal signal) {
            QObject::connect(&model, signal, [this](const QModelIndex&, int first, int last) { Rows.emplace_back(first, last); });
        }
    };

    // Records the signals of the history in the order they are sent.
    struct SignalLog {
        std::vector<std::string> Events;
        explicit SignalLog(VariableHistory& history) {
            QObject::connect(&history, &VariableHistory::sampleAboutToBeAdded, [this](const QString& p) { Events.push_back("aboutToAdd:" + p.toStdString()); });
            QObject::connect(&history, &VariableHistory::sampleAdded, [this](const QString& p) { Events.push_back("added:" + p.toStdString()); });
            QObject::connect(&history, &VariableHistory::oldestSampleAboutToBeDropped, [this](const QString& p) { Events.push_back("aboutToDrop:" + p.toStdString()); });
            QObject::connect(&history, &VariableHistory::oldestSampleDropped, [this](const QString& p) { Events.push_back("dropped:" + p.toStdString()); });
        }
    };
}

TEST(VariableHistory, AppendsOneSamplePerChangeWithTheTimeOfThePayload) {
    VariableHistory history;
    UpdateResult result;
    result.changes.push_back(VariableChange{"A/x", realValue(1.5), false});
    result.changes.push_back(VariableChange{"A/y", realValue(2.5), true});
    result.timePoint = timePointOf(1700000000123LL);
    history.append(result);

    ASSERT_EQ(history.sampleCount("A/x"), 1);
    ASSERT_EQ(history.sampleCount("A/y"), 1);
    const auto& sample = history.samples("A/x").front();
    EXPECT_EQ(sample.Time.toMSecsSinceEpoch(), 1700000000123LL);
    EXPECT_EQ(sample.Time.timeSpec(), Qt::UTC);
    EXPECT_DOUBLE_EQ(*sample.Value.num, 1.5);
    EXPECT_DOUBLE_EQ(*history.samples("A/y").front().Value.num, 2.5);
    EXPECT_EQ(history.sampleCount("A/unknown"), 0);
    EXPECT_TRUE(history.samples("A/unknown").empty());
}

TEST(VariableHistory, UsesTheCurrentTimeWithoutTimePoint) {
    VariableHistory history;
    const auto before = QDateTime::currentMSecsSinceEpoch();
    history.append(update("A/x", 1.0));
    const auto after = QDateTime::currentMSecsSinceEpoch();
    const auto time = history.samples("A/x").front().Time.toMSecsSinceEpoch();
    EXPECT_GE(time, before);
    EXPECT_LE(time, after);
}

TEST(VariableHistory, KeepsTheNewestSamplesAndReportsTheDrop) {
    VariableHistory history(3);
    EXPECT_EQ(history.maxSamplesPerVariable(), 3);
    for (int i = 1; i <= 3; ++i)
        history.append(update("A/x", i));
    SignalLog log(history);
    history.append(update("A/x", 4));

    ASSERT_EQ(history.sampleCount("A/x"), 3);
    EXPECT_DOUBLE_EQ(*history.samples("A/x").front().Value.num, 2.0);
    EXPECT_DOUBLE_EQ(*history.samples("A/x").back().Value.num, 4.0);
    const std::vector<std::string> expected{"aboutToDrop:A/x", "dropped:A/x", "aboutToAdd:A/x", "added:A/x"};
    EXPECT_EQ(log.Events, expected);
}

TEST(VariableHistory, TheLimitIsPerVariable) {
    VariableHistory history(2);
    history.append(update("A/x", 1));
    history.append(update("A/x", 2));
    history.append(update("A/y", 3));
    EXPECT_EQ(history.sampleCount("A/x"), 2);
    EXPECT_EQ(history.sampleCount("A/y"), 1);
}

TEST(VariableHistory, NumericValue) {
    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(realValue(2.5)), 2.5);

    VariableValue integer;
    integer.type = ValueType::Integer;
    integer.num = 42.0;
    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(integer), 42.0);

    // An Integer beyond 2^53 is stored as decimal digits.
    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(textValue(ValueType::Integer, "9007199254740993")), 9007199254740992.0);
    EXPECT_FALSE(VariableHistory::numericValue(textValue(ValueType::Integer, "12x")).has_value());

    VariableValue boolean;
    boolean.type = ValueType::Boolean;
    boolean.num = 1.0;
    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(boolean), 1.0);
    boolean.num = 0.0;
    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(boolean), 0.0);

    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(textValue(ValueType::Rational, "1/4")), 0.25);
    EXPECT_DOUBLE_EQ(*VariableHistory::numericValue(textValue(ValueType::Rational, "-3/2")), -1.5);
    EXPECT_FALSE(VariableHistory::numericValue(textValue(ValueType::Rational, "1/0")).has_value());
    EXPECT_FALSE(VariableHistory::numericValue(textValue(ValueType::Rational, "1/2/3")).has_value());
    EXPECT_FALSE(VariableHistory::numericValue(textValue(ValueType::Rational, "abc")).has_value());
    EXPECT_FALSE(VariableHistory::numericValue(textValue(ValueType::Rational, "5")).has_value());

    EXPECT_FALSE(VariableHistory::numericValue(textValue(ValueType::String, "12")).has_value());
    VariableValue complex;
    complex.type = ValueType::Complex;
    complex.json = R"({"imaginaryValue": 1, "realValue": 2})";
    EXPECT_FALSE(VariableHistory::numericValue(complex).has_value());
    EXPECT_FALSE(VariableHistory::numericValue(realValue(std::numeric_limits<double>::infinity())).has_value());
}

TEST(VariableHistory, DisplayText) {
    EXPECT_EQ(VariableHistory::displayText(realValue(2.5)), "2.5");
    EXPECT_EQ(VariableHistory::displayText(realValue(3.0)), "3");

    VariableValue boolean;
    boolean.type = ValueType::Boolean;
    boolean.num = 1.0;
    EXPECT_EQ(VariableHistory::displayText(boolean), "true");
    boolean.num = 0.0;
    EXPECT_EQ(VariableHistory::displayText(boolean), "false");

    EXPECT_EQ(VariableHistory::displayText(textValue(ValueType::Rational, "1/4")), "1/4");
    EXPECT_EQ(VariableHistory::displayText(textValue(ValueType::String, "hello")), "hello");
    EXPECT_EQ(VariableHistory::displayText(textValue(ValueType::Integer, "9007199254740993")), "9007199254740993");

    VariableValue complex;
    complex.type = ValueType::Complex;
    complex.json = R"({"imaginaryValue": 4, "realValue": 3})";
    EXPECT_EQ(VariableHistory::displayText(complex), "3 + 4i");
    complex.json = R"({"imaginaryValue": -4.5, "realValue": -3})";
    EXPECT_EQ(VariableHistory::displayText(complex), "-3 - 4.5i");
    complex.json = "not json";
    EXPECT_EQ(VariableHistory::displayText(complex), "not json");
}

TEST(VariableHistoryTableModel, ShowsTheSamplesOldestFirst) {
    VariableHistory history;
    history.append(update("A/x", 1.5, timePointOf(1700000000000LL)));
    history.append(update("A/y", 9.0));
    history.append(update("A/x", 2.5, timePointOf(1700000001000LL)));

    VariableHistoryTableModel model(&history, "A/x");
    EXPECT_EQ(model.rowCount(), 2);
    EXPECT_EQ(model.columnCount(), 2);
    EXPECT_EQ(model.rowCount(model.index(0, 0)), 0);
    EXPECT_EQ(model.headerData(0, Qt::Horizontal).toString(), "Time");
    EXPECT_EQ(model.headerData(1, Qt::Horizontal).toString(), "Value");
    EXPECT_EQ(model.data(model.index(0, 1)).toString(), "1.5");
    EXPECT_EQ(model.data(model.index(1, 1)).toString(), "2.5");
    const QString expectedTime = QDateTime::fromMSecsSinceEpoch(1700000000000LL, QTimeZone::UTC).toLocalTime().toString("yyyy-MM-dd HH:mm:ss.zzz");
    EXPECT_EQ(model.data(model.index(0, 0)).toString(), expectedTime);
    EXPECT_FALSE(model.data(model.index(2, 0)).isValid());
}

TEST(VariableHistoryTableModel, InsertsRowsAtTheEndForItsVariableOnly) {
    VariableHistory history;
    VariableHistoryTableModel model(&history, "A/x");
    RowSignals aboutToInsert(model, &QAbstractItemModel::rowsAboutToBeInserted);
    RowSignals inserted(model, &QAbstractItemModel::rowsInserted);

    history.append(update("A/y", 1.0));
    EXPECT_TRUE(inserted.Rows.empty());
    EXPECT_EQ(model.rowCount(), 0);

    history.append(update("A/x", 1.0));
    history.append(update("A/x", 2.0));
    const std::vector<std::pair<int, int>> expected{{0, 0}, {1, 1}};
    EXPECT_EQ(aboutToInsert.Rows, expected);
    EXPECT_EQ(inserted.Rows, expected);
    EXPECT_EQ(model.rowCount(), 2);
}

TEST(VariableHistoryTableModel, RemovesTheFirstRowWhenTheOldestSampleIsDropped) {
    VariableHistory history(2);
    VariableHistoryTableModel model(&history, "A/x");
    history.append(update("A/x", 1.0));
    history.append(update("A/x", 2.0));

    RowSignals aboutToRemove(model, &QAbstractItemModel::rowsAboutToBeRemoved);
    RowSignals removed(model, &QAbstractItemModel::rowsRemoved);
    RowSignals inserted(model, &QAbstractItemModel::rowsInserted);
    history.append(update("A/x", 3.0));

    const std::vector<std::pair<int, int>> first{{0, 0}};
    const std::vector<std::pair<int, int>> last{{1, 1}};   // appended behind the remaining row
    EXPECT_EQ(aboutToRemove.Rows, first);
    EXPECT_EQ(removed.Rows, first);
    EXPECT_EQ(inserted.Rows, last);
    EXPECT_EQ(model.rowCount(), 2);
    EXPECT_EQ(model.data(model.index(0, 1)).toString(), "2");
    EXPECT_EQ(model.data(model.index(1, 1)).toString(), "3");
}
