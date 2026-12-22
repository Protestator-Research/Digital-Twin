// Tests of the classes the QML user interface binds to (src/Quick). They need no server and no display: a
// QGuiApplication on the "offscreen" platform serves the classes that need an application object.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include "../src/Models/DigitalTwinClientSettings.h"
#include "../src/Models/VariableHistory.h"
#include "../src/Quick/AppController.h"
#include "../src/Quick/ChartMath.h"
#include "../src/Quick/ExportService.h"
#include "../src/Quick/Format.h"
#include "../src/Quick/NoticeModel.h"
#include "../src/Quick/ProjectListModel.h"
#include "../src/Quick/SampleChartItem.h"
#include "../src/Quick/SampleTableModel.h"
#include "../src/Quick/SettingsController.h"
#include "../src/Quick/TimeRange.h"
#include "../src/Quick/TwinSessionModel.h"
#include "../src/Quick/VariableTreeModel.h"

using namespace DigitalTwin::Client;
using namespace DigitalTwin::Model;

namespace {
    // One application object for all tests of the runner (no display needed).
    class QtEnvironment : public ::testing::Environment {
    public:
        void SetUp() override {
            qputenv("QT_QPA_PLATFORM", "offscreen");
            // The offscreen platform has no fonts of its own.
            if (qEnvironmentVariableIsEmpty("QT_QPA_FONTDIR") && QDir("C:/Windows/Fonts").exists())
                qputenv("QT_QPA_FONTDIR", "C:/Windows/Fonts");
            QStandardPaths::setTestModeEnabled(true);
            static int argc = 1;
            static char name[] = "DigitalTwinClientTests";
            static char* argv[] = {name, nullptr};
            if (QCoreApplication::instance() == nullptr)
                App = std::make_unique<QGuiApplication>(argc, argv);
            QCoreApplication::setApplicationName("DigitalTwinClientQuickTest");
            QCoreApplication::setOrganizationName("DigitalTwinClientQuickTest");
        }
        void TearDown() override { App.reset(); }
        std::unique_ptr<QGuiApplication> App;
    };
    [[maybe_unused]] ::testing::Environment* const environment = ::testing::AddGlobalTestEnvironment(new QtEnvironment);

    QString appDataFile(const QString& name) {
        return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/" + name;
    }

    void removeSettingsFiles() {
        QFile::remove(appDataFile("config.ini"));
        QFile::remove(appDataFile("ui.ini"));
    }

    VariableValue realValue(double value) {
        VariableValue result;
        result.type = ValueType::Real;
        result.num = value;
        return result;
    }

    UpdateResult update(const std::string& path, double value, long long timeMs) {
        UpdateResult result;
        result.changes.push_back(VariableChange{path, realValue(value), false});
        result.timePoint = std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(timeMs)));
        return result;
    }

    ModelElementInfo element(const std::string& path, const std::string& parent, ElementKind kind, std::optional<ValueType> type = std::nullopt) {
        ModelElementInfo info;
        info.path = path;
        info.parentPath = parent;
        const auto slash = path.rfind('/');
        info.name = slash == std::string::npos ? path : path.substr(slash + 1);
        info.kind = kind;
        info.valueType = type;
        return info;
    }

    // Twin
    //  +- Engine (group)
    //  |   +- rpm (Real)
    //  |   +- on (Boolean)
    //  +- Tank (group)
    //      +- level (Integer)
    std::vector<ModelElementInfo> sampleTree() {
        return {
            element("Twin", "", ElementKind::Package),
            element("Twin/Tank", "Twin", ElementKind::Component),
            element("Twin/Tank/level", "Twin/Tank", ElementKind::Measurable, ValueType::Integer),
            element("Twin/Engine", "Twin", ElementKind::Component),
            element("Twin/Engine/rpm", "Twin/Engine", ElementKind::Measurable, ValueType::Real),
            element("Twin/Engine/on", "Twin/Engine", ElementKind::Controllable, ValueType::Boolean),
        };
    }

    QStringList column(QAbstractItemModel& model, int role) {
        QStringList values;
        for (int row = 0; row < model.rowCount(); ++row)
            values << model.data(model.index(row, 0), role).toString();
        return values;
    }
}

// --- TimeRange ---

TEST(TimeRange, ClampKeepsWidthAndStaysInsideTheData) {
    using namespace TimeRange;
    EXPECT_FALSE(clamp({}, 0, 100).Active);
    EXPECT_FALSE(clamp(makeWindow(0, 100), 0, 100).Active);        // covers all data
    EXPECT_FALSE(clamp(makeWindow(10, 20), 5, 5.5).Active);         // data too narrow to zoom into
    const Window moved = clamp(makeWindow(-10, 20), 0, 100);        // slides right, keeps the width
    ASSERT_TRUE(moved.Active);
    EXPECT_DOUBLE_EQ(moved.Min, 0);
    EXPECT_DOUBLE_EQ(moved.Max, 30);
    const Window right = clamp(makeWindow(90, 120), 0, 100);
    EXPECT_DOUBLE_EQ(right.Min, 70);
    EXPECT_DOUBLE_EQ(right.Max, 100);
}

TEST(TimeRange, ZoomKeepsTheAnchorAtItsRelativePosition) {
    using namespace TimeRange;
    const Window zoomed = zoomAround({}, 25, 0.5, 0, 100);
    ASSERT_TRUE(zoomed.Active);
    EXPECT_DOUBLE_EQ(zoomed.Max - zoomed.Min, 50);
    // anchor at 25 % of the range stays at 25 % of the new range: min = 25 - 0.25 * 50 = 12.5
    EXPECT_DOUBLE_EQ(zoomed.Min, 12.5);
    const Window again = zoomAround(makeWindow(20, 60), 30, 0.5, 0, 100);
    EXPECT_DOUBLE_EQ(again.Max - again.Min, 20);
    EXPECT_DOUBLE_EQ((30 - again.Min) / 20, (30.0 - 20) / 40);
    // zooming out far enough shows all
    EXPECT_FALSE(zoomAround(makeWindow(20, 60), 30, 10, 0, 100).Active);
}

TEST(TimeRange, PanAndResize) {
    using namespace TimeRange;
    const Window panned = pan(makeWindow(10, 30), 100, 0, 100);
    EXPECT_DOUBLE_EQ(panned.Min, 80);
    EXPECT_DOUBLE_EQ(panned.Max, 100);
    EXPECT_FALSE(pan({}, 5, 0, 100).Active);
    const Window resized = resize(makeWindow(10, 30), true, 20, 0, 100);
    EXPECT_DOUBLE_EQ(resized.Min, 20);
    EXPECT_DOUBLE_EQ(resized.Max, 30);
    // an edge cannot cross the other one
    const Window crossed = resize(makeWindow(10, 30), true, 50, 0, 100);
    EXPECT_LT(crossed.Min, crossed.Max);
    EXPECT_DOUBLE_EQ(crossed.Max, 30);
}

TEST(TimeRange, WindowAtTheRightEdgeFollowsNewData) {
    using namespace TimeRange;
    // touches the old edge (100): follows to the new edge (150), same width
    const Window followed = follow(makeWindow(70, 100), true, 100, 0, 150);
    EXPECT_DOUBLE_EQ(followed.Min, 120);
    EXPECT_DOUBLE_EQ(followed.Max, 150);
    // further back: stays
    const Window stays = follow(makeWindow(10, 40), true, 100, 0, 150);
    EXPECT_DOUBLE_EQ(stays.Min, 10);
    EXPECT_DOUBLE_EQ(stays.Max, 40);
}

// --- Format ---

TEST(Format, TextHelpers) {
    EXPECT_EQ(Format::formatCount(1234567), "1,234,567");
    EXPECT_EQ(Format::formatCount(12), "12");
    EXPECT_EQ(Format::isoTime(1700000000123.0), "2023-11-14T22:13:20.123Z");
    EXPECT_EQ(Format::formatTime(1700000000123.0), QDateTime::fromMSecsSinceEpoch(1700000000123LL).toString("HH:mm:ss.zzz"));
    EXPECT_EQ(Format::formatDateTime(1700000000123.0).size(), 23);
    EXPECT_EQ(Format::valueTypeLabel("rational"), "Rational");
    EXPECT_EQ(Format::twinStateLabel("no_data"), "No data");
    EXPECT_EQ(Format::linkStateLabel("tls_error"), "TLS error");
    EXPECT_EQ(Format::formatAxisNumber(0.1 + 0.2), "0.3");
    EXPECT_EQ(Format::formatAxisNumber(-0.0), "0");
    EXPECT_EQ(Format::formatAxisNumber(1500), "1500");
}

// --- NoticeModel ---

TEST(NoticeModel, KeepsTheNewestFourAndIgnoresRepeats) {
    NoticeModel notices;
    const int first = notices.pushError("network", "down");
    EXPECT_EQ(notices.pushError("network", "down"), first);   // the same twice in a row adds nothing
    EXPECT_EQ(notices.count(), 1);
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::TitleRole).toString(), "Server not reachable");
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::LevelRole).toString(), "error");
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::HintRole).toString(), "Check the address in Settings and your network.");
    for (int i = 0; i < 5; ++i)
        notices.pushError("server", QString("problem %1").arg(i));
    EXPECT_EQ(notices.count(), NoticeModel::MaxNotices);
    EXPECT_EQ(notices.data(notices.index(3), NoticeModel::DetailRole).toString(), "problem 4");
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::DetailRole).toString(), "problem 1");
}

TEST(NoticeModel, InfoDismissAndUnknownKind) {
    NoticeModel notices;
    const int id = notices.info("Saved", "to somewhere");
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::LevelRole).toString(), "info");
    notices.dismiss(id);
    EXPECT_EQ(notices.count(), 0);
    notices.pushError("no such kind", "x");
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::KindRole).toString(), "internal");
    notices.clear();
    EXPECT_EQ(notices.count(), 0);
}

TEST(NoticeModel, InfoGoesAwayByItself) {
    NoticeModel notices;
    notices.info("Saved", "x", 20);
    ASSERT_EQ(notices.count(), 1);
    QEventLoop loop;
    QTimer::singleShot(300, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_EQ(notices.count(), 0);
}

// --- ProjectListModel ---

namespace {
    ProjectEntry project(const QString& id, const QString& name) {
        ProjectEntry entry;
        entry.Id = id;
        entry.Name = name;
        return entry;
    }
    TwinEntry twin(const QString& id, const QString& projectId, const QString& name, const QString& problem = {}) {
        TwinEntry entry;
        entry.Id = id;
        entry.ProjectId = projectId;
        entry.Name = name;
        entry.Problem = problem;
        return entry;
    }
}

TEST(ProjectListModel, ProjectsExpandAndCollapse) {
    ProjectListModel model;
    model.setProjects({project("p1", "Plant"), project("p2", "Lab")});
    EXPECT_EQ(model.count(), 2);
    EXPECT_FALSE(model.data(model.index(0), ProjectListModel::ExpandableRole).toBool());   // no twins yet

    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
    model.setTwins("p1", {twin("t1", "p1", "Boiler"), twin("t2", "p1", "Pump", "the name is empty")}, {});
    EXPECT_EQ(inserted.count(), 1);
    EXPECT_EQ(model.count(), 4);
    EXPECT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Plant", "Boiler", "Pump", "Lab"}));
    EXPECT_EQ(column(model, ProjectListModel::KindRole), QStringList({"project", "twin", "twin", "project"}));
    EXPECT_EQ(column(model, ProjectListModel::LevelRole), QStringList({"1", "2", "2", "1"}));
    EXPECT_TRUE(model.data(model.index(0), ProjectListModel::ExpandableRole).toBool());
    EXPECT_TRUE(model.data(model.index(0), ProjectListModel::ExpandedRole).toBool());
    EXPECT_EQ(model.data(model.index(2), ProjectListModel::NoteRole).toString(), "the name is empty");
    EXPECT_EQ(model.data(model.index(2), ProjectListModel::NoteKindRole).toString(), "problem");
    EXPECT_EQ(model.data(model.index(1), ProjectListModel::TwinIdRole).toString(), "t1");
    EXPECT_EQ(model.parentRow(2), 0);
    EXPECT_EQ(model.parentRow(0), -1);
    EXPECT_TRUE(model.expandableAt(0));
    EXPECT_TRUE(model.expandedAt(0));
    EXPECT_FALSE(model.expandableAt(1));   // a twin
    EXPECT_FALSE(model.expandableAt(3));   // a project without twins
    EXPECT_FALSE(model.expandedAt(-1));

    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    model.toggleAt(0);
    EXPECT_EQ(removed.count(), 1);
    EXPECT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Plant", "Lab"}));
    EXPECT_FALSE(model.data(model.index(0), ProjectListModel::ExpandedRole).toBool());
    model.setExpandedAt(0, true);
    EXPECT_EQ(model.count(), 4);
    model.toggleAt(1);   // a twin row: nothing happens
    EXPECT_EQ(model.count(), 4);
}

TEST(ProjectListModel, ErrorOpenFlagsAndLookup) {
    ProjectListModel model;
    model.setProjects({project("p1", "Plant")});
    model.setTwins("p1", {}, "not reachable");
    EXPECT_EQ(model.data(model.index(0), ProjectListModel::NoteRole).toString(), "not reachable");
    EXPECT_EQ(model.data(model.index(0), ProjectListModel::NoteKindRole).toString(), "error");
    EXPECT_FALSE(model.data(model.index(0), ProjectListModel::ExpandableRole).toBool());

    model.setTwins("p1", {twin("t1", "p1", "Boiler")}, {});
    ASSERT_NE(model.findTwin("t1"), nullptr);
    EXPECT_EQ(model.findTwin("zzz"), nullptr);
    model.setOpening("t1", true);
    EXPECT_TRUE(model.isOpening("t1"));
    EXPECT_TRUE(model.data(model.index(1), ProjectListModel::OpeningRole).toBool());
    model.setOpening("t1", false);
    model.setOpen("t1", true);
    model.setActiveTwin("t1");
    EXPECT_TRUE(model.data(model.index(1), ProjectListModel::IsOpenRole).toBool());
    EXPECT_TRUE(model.data(model.index(1), ProjectListModel::ActiveRole).toBool());
    EXPECT_EQ(model.twinIdAt(1), "t1");
    EXPECT_EQ(model.twinIdAt(0), "");
    model.clear();
    EXPECT_EQ(model.count(), 0);
}

// --- VariableTreeModel ---

TEST(ProjectListModel, ARefreshKeepsTheCollapsedStateAndThePreviousTwins) {
    ProjectListModel model;
    model.setProjects({project("p1", "Plant"), project("p2", "Lab")});
    model.setTwins("p1", {twin("t1", "p1", "Boiler")}, {});
    model.setTwins("p2", {twin("t2", "p2", "Pump")}, {});
    model.toggleAt(0);   // collapse Plant
    ASSERT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Plant", "Lab", "Pump"}));

    // The refresh: new project list, the twins follow later.
    model.setProjects({project("p1", "Plant"), project("p2", "Lab"), project("p3", "New")});
    EXPECT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Plant", "Lab", "Pump", "New"}));   // no empty tree
    EXPECT_FALSE(model.expandedAt(0));   // still collapsed
    EXPECT_TRUE(model.expandedAt(1));
    ASSERT_NE(model.findTwin("t1"), nullptr);   // the old twins can still be found until the new ones arrive

    model.setTwins("p1", {twin("t1", "p1", "Boiler 2"), twin("t3", "p1", "Valve")}, {});
    EXPECT_FALSE(model.expandedAt(0));
    EXPECT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Plant", "Lab", "Pump", "New"}));
    model.setExpandedAt(0, true);
    EXPECT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Plant", "Boiler 2", "Valve", "Lab", "Pump", "New"}));

    // A project that is gone takes its state and its twins with it; collapsed state of a gone project is forgotten.
    model.toggleAt(0);
    model.setProjects({project("p2", "Lab")});
    EXPECT_EQ(column(model, ProjectListModel::LabelRole), QStringList({"Lab", "Pump"}));
    model.setProjects({project("p1", "Plant"), project("p2", "Lab")});
    model.setTwins("p1", {twin("t1", "p1", "Boiler")}, {});
    EXPECT_TRUE(model.expandedAt(0));   // Plant was gone for one refresh: expanded again
    EXPECT_EQ(model.findTwin("t3"), nullptr);

    // clear() (disconnect) forgets everything.
    model.clear();
    EXPECT_EQ(model.count(), 0);
    EXPECT_EQ(model.findTwin("t2"), nullptr);
}

TEST(VariableTreeModel, ShowsTheTreeInOrderWithRoles) {
    VariableHistory history;
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    // Children are sorted by name: Engine before Tank, on before rpm.
    EXPECT_EQ(column(tree, VariableTreeModel::NameRole), QStringList({"Twin", "Engine", "on", "rpm", "Tank", "level"}));
    EXPECT_EQ(column(tree, VariableTreeModel::LevelRole), QStringList({"1", "2", "3", "3", "2", "3"}));
    EXPECT_EQ(column(tree, VariableTreeModel::KindRole), QStringList({"group", "group", "variable", "variable", "group", "variable"}));
    EXPECT_EQ(column(tree, VariableTreeModel::ValueTypeRole), QStringList({"", "", "boolean", "real", "", "integer"}));
    EXPECT_EQ(column(tree, VariableTreeModel::TypeTextRole), QStringList({"", "", "Boolean", "Real", "", "Integer"}));
    EXPECT_EQ(column(tree, VariableTreeModel::ValueTextRole), QStringList({"", "", "", "", "", ""}));
    EXPECT_TRUE(tree.data(tree.index(0), VariableTreeModel::ExpandableRole).toBool());
    EXPECT_TRUE(tree.data(tree.index(0), VariableTreeModel::ExpandedRole).toBool());
    EXPECT_FALSE(tree.data(tree.index(2), VariableTreeModel::ExpandableRole).toBool());
    EXPECT_EQ(tree.parentRow(2), 1);
    EXPECT_EQ(tree.parentRow(0), -1);
    EXPECT_EQ(tree.rowOfPath("Twin/Tank/level"), 5);
    EXPECT_EQ(tree.descendantCount("Twin"), 5);
    EXPECT_EQ(tree.pathAt(5), "Twin/Tank/level");
    EXPECT_EQ(tree.pathAt(6), "");
    EXPECT_TRUE(tree.expandableAt(1));
    EXPECT_TRUE(tree.expandedAt(1));
    EXPECT_FALSE(tree.expandableAt(2));
    EXPECT_FALSE(tree.expandedAt(99));
    tree.toggleAt(1);
    EXPECT_TRUE(tree.expandableAt(1));
    EXPECT_FALSE(tree.expandedAt(1));
}

TEST(VariableTreeModel, NumbersInNamesAreSortedAsNumbers) {
    VariableHistory history;
    std::vector<ModelElementInfo> list{
        element("T", "", ElementKind::Package),
        element("T/v10", "T", ElementKind::Measurable, ValueType::Real),
        element("T/v2", "T", ElementKind::Measurable, ValueType::Real),
        element("T/V1", "T", ElementKind::Measurable, ValueType::Real)};
    VariableTreeModel tree("id", "T", list, &history);
    EXPECT_EQ(column(tree, VariableTreeModel::NameRole), QStringList({"T", "V1", "v2", "v10"}));
}

TEST(VariableTreeModel, CollapseAndExpandInsertAndRemoveTheRowsBelow) {
    VariableHistory history;
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    QSignalSpy removed(&tree, &QAbstractItemModel::rowsRemoved);
    QSignalSpy inserted(&tree, &QAbstractItemModel::rowsInserted);

    tree.toggleAt(1);   // Engine
    EXPECT_EQ(removed.count(), 1);
    EXPECT_EQ(removed.at(0).at(1).toInt(), 2);
    EXPECT_EQ(removed.at(0).at(2).toInt(), 3);
    EXPECT_EQ(column(tree, VariableTreeModel::NameRole), QStringList({"Twin", "Engine", "Tank", "level"}));
    EXPECT_FALSE(tree.data(tree.index(1), VariableTreeModel::ExpandedRole).toBool());
    EXPECT_EQ(tree.rowOfPath("Twin/Engine/rpm"), -1);
    EXPECT_EQ(tree.rowOfPath("Twin/Tank/level"), 3);

    tree.toggleAt(0);   // the root: hides everything below
    EXPECT_EQ(column(tree, VariableTreeModel::NameRole), QStringList({"Twin"}));
    tree.setExpandedAt(0, true);
    // Engine stays collapsed, Tank is expanded as before.
    EXPECT_EQ(column(tree, VariableTreeModel::NameRole), QStringList({"Twin", "Engine", "Tank", "level"}));
    EXPECT_EQ(inserted.count(), 1);
    tree.setExpandedAt(1, true);
    EXPECT_EQ(tree.count(), 6);
    // A variable is not expandable.
    tree.toggleAt(2);
    EXPECT_EQ(tree.count(), 6);
}

TEST(VariableTreeModel, UpdatesFollowTheHistory) {
    VariableHistory history;
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    QSignalSpy changed(&tree, &QAbstractItemModel::dataChanged);

    history.append(update("Twin/Engine/rpm", 1500.0, 1700000000000LL));
    ASSERT_GE(changed.count(), 1);
    const int row = tree.rowOfPath("Twin/Engine/rpm");
    EXPECT_EQ(changed.at(0).at(0).value<QModelIndex>().row(), row);
    EXPECT_EQ(tree.data(tree.index(row), VariableTreeModel::ValueTextRole).toString(), "1500");
    EXPECT_EQ(tree.data(tree.index(row), VariableTreeModel::SampleCountRole).toInt(), 1);
    EXPECT_EQ(tree.data(tree.index(row), VariableTreeModel::IsoTimeRole).toString(), "2023-11-14T22:13:20.000Z");
    EXPECT_FALSE(tree.data(tree.index(row), VariableTreeModel::TimeTextRole).toString().isEmpty());
    history.append(update("Twin/Engine/rpm", 1600.0, 1700000001000LL));
    EXPECT_EQ(tree.data(tree.index(row), VariableTreeModel::ValueTextRole).toString(), "1600");
    EXPECT_EQ(tree.data(tree.index(row), VariableTreeModel::SampleCountRole).toInt(), 2);

    // A path the model tree does not know is ignored.
    const int before = tree.count();
    history.append(update("Twin/unknown", 1.0, 1700000002000LL));
    EXPECT_EQ(tree.count(), before);
}

TEST(VariableTreeModel, ValuesRecordedBeforeAreShownAtOnce) {
    VariableHistory history;
    history.append(update("Twin/Tank/level", 7.0, 1700000000000LL));
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    EXPECT_EQ(tree.data(tree.index(tree.rowOfPath("Twin/Tank/level")), VariableTreeModel::ValueTextRole).toString(), "7");
}

TEST(VariableTreeModel, FunctionNodesAppearWhenCallsAreRecorded) {
    VariableHistory history;
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    QSignalSpy inserted(&tree, &QAbstractItemModel::rowsInserted);
    const int rpm = tree.rowOfPath("Twin/Engine/rpm");
    EXPECT_FALSE(tree.data(tree.index(rpm), VariableTreeModel::ExpandableRole).toBool());

    UpdateResult result = update("Twin/Engine/rpm", 10.0, 1700000000000LL);
    result.functionCalls.emplace_back("Twin/Engine/rpm/scale", R"({"parameters":[{"name":"k","value":2.5}]})");
    history.append(result);

    EXPECT_EQ(inserted.count(), 1);
    EXPECT_EQ(tree.count(), 7);
    const int fn = tree.rowOfPath("Twin/Engine/rpm/scale");
    ASSERT_EQ(fn, rpm + 1);
    EXPECT_EQ(tree.data(tree.index(fn), VariableTreeModel::KindRole).toString(), "function");
    EXPECT_EQ(tree.data(tree.index(fn), VariableTreeModel::LevelRole).toInt(), 4);
    EXPECT_EQ(tree.data(tree.index(fn), VariableTreeModel::TypeTextRole).toString(), "Function");
    EXPECT_EQ(tree.data(tree.index(fn), VariableTreeModel::ValueTextRole).toString(), "1 call");
    EXPECT_TRUE(tree.data(tree.index(rpm), VariableTreeModel::ExpandableRole).toBool());

    history.append(result);
    EXPECT_EQ(tree.count(), 7);
    EXPECT_EQ(tree.data(tree.index(fn), VariableTreeModel::ValueTextRole).toString(), "2 calls");

    // A tree built later shows the function from the history.
    VariableTreeModel later("id", "Twin", sampleTree(), &history);
    EXPECT_EQ(later.count(), 7);
    EXPECT_EQ(later.data(later.index(later.rowOfPath("Twin/Engine/rpm/scale")), VariableTreeModel::KindRole).toString(), "function");
}

TEST(VariableTreeModel, ElementKindTellsMeasurablesControllablesAndAttributesApart) {
    VariableHistory history;
    std::vector<ModelElementInfo> list = sampleTree();
    list.push_back(element("Twin/Tank/volume", "Twin/Tank", ElementKind::Attribute, ValueType::Real));
    UpdateResult result = update("Twin/Engine/rpm", 10.0, 1700000000000LL);
    result.functionCalls.emplace_back("Twin/Engine/rpm/scale", R"({"parameters":[{"name":"k","value":2.5}]})");
    history.append(result);
    VariableTreeModel tree("id", "Twin", list, &history);

    EXPECT_EQ(tree.roleNames().value(VariableTreeModel::ElementKindRole), "elementKind");
    const auto text = [&tree](const QString& path, int role) {
        return tree.data(tree.index(tree.rowOfPath(path)), role).toString();
    };
    EXPECT_EQ(text("Twin/Engine/rpm", VariableTreeModel::ElementKindRole), "measurable");
    EXPECT_EQ(text("Twin/Engine/on", VariableTreeModel::ElementKindRole), "controllable");
    EXPECT_EQ(text("Twin/Tank/volume", VariableTreeModel::ElementKindRole), "attribute");
    for (const char* path : {"Twin/Engine/rpm", "Twin/Engine/on", "Twin/Tank/volume"})
        EXPECT_EQ(text(path, VariableTreeModel::KindRole), "variable") << path;
    // Groups and functions have none.
    for (const char* path : {"Twin", "Twin/Engine", "Twin/Engine/rpm/scale"}) {
        ASSERT_GE(tree.rowOfPath(path), 0) << path;
        EXPECT_EQ(text(path, VariableTreeModel::ElementKindRole), "") << path;
    }
}

TEST(VariableTreeModel, SelectionProvidesTheSampleModel) {
    VariableHistory history;
    history.append(update("Twin/Engine/rpm", 1500.0, 1700000000000LL));
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    EXPECT_FALSE(tree.selected().value("hasSelection").toBool());
    EXPECT_EQ(tree.samples(), nullptr);

    QSignalSpy selectedSpy(&tree, &VariableTreeModel::selectedChanged);
    tree.select("Twin/Engine/rpm");
    EXPECT_EQ(selectedSpy.count(), 1);
    const QVariantMap selected = tree.selected();
    EXPECT_TRUE(selected.value("hasSelection").toBool());
    EXPECT_EQ(selected.value("kind").toString(), "variable");
    EXPECT_EQ(selected.value("typeLabel").toString(), "Real variable");
    EXPECT_EQ(selected.value("latestText").toString(), "1500");
    EXPECT_EQ(selected.value("sampleCount").toInt(), 1);
    EXPECT_TRUE(selected.value("chartable").toBool());
    EXPECT_FALSE(selected.value("stepped").toBool());
    EXPECT_EQ(selected.value("parts").toStringList(), QStringList({"Twin", "Engine", "rpm"}));
    ASSERT_NE(tree.samples(), nullptr);
    EXPECT_EQ(tree.samples()->count(), 1);
    EXPECT_TRUE(tree.data(tree.index(tree.rowOfPath("Twin/Engine/rpm")), VariableTreeModel::SelectedRole).toBool());

    // A new sample of the selected node updates the selection.
    history.append(update("Twin/Engine/rpm", 1600.0, 1700000001000LL));
    EXPECT_EQ(selectedSpy.count(), 2);
    EXPECT_EQ(tree.selected().value("latestText").toString(), "1600");
    EXPECT_EQ(tree.samples()->count(), 2);

    // A group has no samples; a Boolean is stepped.
    tree.select("Twin/Engine");
    EXPECT_EQ(tree.samples(), nullptr);
    EXPECT_EQ(tree.selected().value("kind").toString(), "group");
    EXPECT_EQ(tree.selected().value("descendantCount").toInt(), 2);
    tree.select("Twin/Engine/on");
    EXPECT_TRUE(tree.selected().value("stepped").toBool());
    tree.select("no/such/path");   // unknown: ignored
    EXPECT_EQ(tree.selectedPath(), "Twin/Engine/on");
    tree.clearSelection();
    EXPECT_FALSE(tree.selected().value("hasSelection").toBool());
}

TEST(VariableTreeModel, SelectedChangedComesAfterTheSampleModelFinishedItsInsert) {
    VariableHistory history;
    history.append(update("Twin/Engine/rpm", 1500.0, 1700000000000LL));
    VariableTreeModel tree("id", "Twin", sampleTree(), &history);
    tree.select("Twin/Engine/rpm");
    ASSERT_NE(tree.samples(), nullptr);
    QStringList order;
    QObject::connect(tree.samples(), &QAbstractItemModel::rowsAboutToBeInserted, [&]() { order << "about"; });
    QObject::connect(tree.samples(), &QAbstractItemModel::rowsInserted, [&]() { order << "inserted"; });
    QObject::connect(&tree, &VariableTreeModel::selectedChanged, [&]() {
        order << "selected";
        // A reader of the selection sees a consistent sample model.
        EXPECT_EQ(tree.samples()->rowCount(), tree.selected().value("sampleCount").toInt());
    });
    history.append(update("Twin/Engine/rpm", 1600.0, 1700000001000LL));
    EXPECT_EQ(order, QStringList({"about", "inserted", "selected"}));
}

// --- TwinSessionModel ---

TEST(TwinSessionModel, OpenActivateAndCloseTabs) {
    VariableHistory history;
    TwinSessionModel sessions;
    QSignalSpy activeChanged(&sessions, &TwinSessionModel::activeChanged);
    QSignalSpy closed(&sessions, &TwinSessionModel::sessionClosed);

    VariableTreeModel* first = sessions.openSession("a", "p", "Alpha", sampleTree(), &history);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(sessions.activeId(), "a");
    EXPECT_EQ(sessions.activeTree(), first);
    sessions.openSession("b", "p", "Beta", sampleTree(), &history);
    EXPECT_EQ(sessions.activeId(), "b");
    EXPECT_EQ(sessions.count(), 2);
    EXPECT_EQ(sessions.openSession("a", "p", "Alpha", sampleTree(), &history), first);   // already open: its tab is shown
    EXPECT_EQ(sessions.activeId(), "a");
    EXPECT_EQ(sessions.count(), 2);
    EXPECT_EQ(column(sessions, TwinSessionModel::NameRole), QStringList({"Alpha", "Beta"}));
    EXPECT_TRUE(sessions.data(sessions.index(0), TwinSessionModel::ActiveRole).toBool());
    EXPECT_EQ(sessions.activeName(), "Alpha");

    sessions.activateAt(1);
    EXPECT_EQ(sessions.activeId(), "b");
    sessions.close("b");   // the active tab: its neighbour becomes active
    EXPECT_EQ(sessions.activeId(), "a");
    EXPECT_EQ(closed.count(), 1);
    EXPECT_FALSE(sessions.isOpen("b"));
    sessions.close("a");
    EXPECT_EQ(sessions.activeId(), "");
    EXPECT_EQ(sessions.activeTree(), nullptr);
    EXPECT_EQ(sessions.count(), 0);
    EXPECT_GE(activeChanged.count(), 4);
    sessions.close("nothing");   // ignored
}

TEST(TwinSessionModel, StateFollowsTheMqttLink) {
    VariableHistory history;
    TwinSessionModel sessions;
    sessions.setMqttState("connecting", "");
    sessions.openSession("a", "p", "Alpha", sampleTree(), &history);
    EXPECT_EQ(sessions.activeState(), "subscribing");
    sessions.setMqttState("connected", "");
    EXPECT_EQ(sessions.activeState(), "live");
    sessions.setMqttState("error", "connection lost");
    EXPECT_EQ(sessions.activeState(), "offline");
    EXPECT_EQ(sessions.activeMessage(), "connection lost");
    sessions.setMqttState("disconnected", "");
    EXPECT_EQ(sessions.activeState(), "offline");
    EXPECT_EQ(TwinSessionModel::twinStateFor("refused"), "offline");
    EXPECT_EQ(TwinSessionModel::twinStateFor("tls_error"), "offline");
}

// --- SampleTableModel: window ---

TEST(SampleTableModel, WindowFollowsTheNewestValueWhileItTouchesTheRightEdge) {
    VariableHistory history;
    SampleTableModel model(&history, "A/x", false, "real");
    for (int i = 0; i <= 10; ++i)
        history.append(update("A/x", i, 1000000 + i * 1000));
    EXPECT_FALSE(model.windowed());
    EXPECT_DOUBLE_EQ(model.dataMin(), 1000000);
    EXPECT_DOUBLE_EQ(model.dataMax(), 1010000);
    EXPECT_DOUBLE_EQ(model.windowStart(), 1000000);

    model.setWindow(1007000, 1010000);
    EXPECT_TRUE(model.windowed());
    history.append(update("A/x", 11, 1011000));   // the window touched the edge: it moves along
    EXPECT_DOUBLE_EQ(model.windowStart(), 1008000);
    EXPECT_DOUBLE_EQ(model.windowEnd(), 1011000);

    model.setWindow(1002000, 1004000);              // further back: stays
    history.append(update("A/x", 12, 1012000));
    EXPECT_DOUBLE_EQ(model.windowStart(), 1002000);
    EXPECT_DOUBLE_EQ(model.windowEnd(), 1004000);

    const auto visible = model.visibleSamples();
    ASSERT_EQ(visible.size(), 3u);   // 2000, 3000, 4000 (both edges inclusive)
    EXPECT_EQ(visible.front()->Time.toMSecsSinceEpoch(), 1002000);
    EXPECT_EQ(visible.back()->Time.toMSecsSinceEpoch(), 1004000);

    model.showAll();
    EXPECT_FALSE(model.windowed());
    EXPECT_DOUBLE_EQ(model.windowEnd(), 1012000);
    model.zoomAround(1006000, 0.5);
    EXPECT_TRUE(model.windowed());
    model.panBy(-1e9);
    EXPECT_DOUBLE_EQ(model.windowStart(), 1000000);
    EXPECT_TRUE(model.visibleRangeText().contains(QChar(0x2013)));
}

TEST(SampleTableModel, ChartableAndSteppedFollowTheType) {
    VariableHistory history;
    EXPECT_TRUE(SampleTableModel(&history, "p", false, "real").chartable());
    EXPECT_TRUE(SampleTableModel(&history, "p", false, "rational").chartable());
    EXPECT_FALSE(SampleTableModel(&history, "p", false, "string").chartable());
    EXPECT_FALSE(SampleTableModel(&history, "p", false, "complex").chartable());
    EXPECT_FALSE(SampleTableModel(&history, "p", true, "").chartable());
    EXPECT_TRUE(SampleTableModel(&history, "p", false, "boolean").stepped());
    EXPECT_TRUE(SampleTableModel(&history, "p", false, "integer").stepped());
    EXPECT_FALSE(SampleTableModel(&history, "p", false, "real").stepped());
}

// --- SampleChartItem ---

TEST(SampleChartItem, PaintsTheSamplesIntoAnImage) {
    VariableHistory history;
    for (int i = 0; i < 50; ++i)
        history.append(update("A/x", i % 7, 1700000000000LL + i * 1000));
    SampleTableModel samples(&history, "A/x", false, "real");
    SampleChartItem chart;
    chart.setWidth(400);
    chart.setHeight(200);
    chart.setSamples(&samples);
    EXPECT_TRUE(chart.hasData());

    const QImage image = chart.renderImage(1.0);

    EXPECT_EQ(image.size(), QSize(400, 200));
    bool drawn = false;
    for (int y = 0; y < image.height() && !drawn; ++y)
        for (int x = 0; x < image.width() && !drawn; ++x)
            drawn = qAlpha(image.pixel(x, y)) != 0;
    EXPECT_TRUE(drawn);
    EXPECT_EQ(chart.renderImage(2.0).size(), QSize(800, 400));

    // The window is shared and visible through the proxy properties.
    QSignalSpy windowSpy(&chart, &SampleChartItem::windowChanged);
    chart.setWindowStart(1700000010000.0);
    chart.setWindowEnd(1700000020000.0);
    EXPECT_TRUE(chart.windowed());
    EXPECT_DOUBLE_EQ(chart.windowStart(), 1700000010000.0);
    EXPECT_DOUBLE_EQ(chart.windowEnd(), 1700000020000.0);
    EXPECT_GE(windowSpy.count(), 1);
    EXPECT_FALSE(chart.renderImage().isNull());
    chart.showAll();
    EXPECT_FALSE(chart.windowed());

    // The overview mode paints too.
    chart.setOverview(true);
    chart.setHeight(40);
    EXPECT_FALSE(chart.renderImage().isNull());
    // Without samples nothing is painted and nothing fails.
    chart.setSamples(nullptr);
    EXPECT_FALSE(chart.hasData());
    EXPECT_FALSE(chart.renderImage().isNull());
}

// --- ChartMath ---

TEST(ChartMath, ValueTicksOfNormalRanges) {
    const auto ticks = ChartMath::valueTicks(-1.0, 11.0, 6.0);
    ASSERT_GE(ticks.size(), 3u);
    EXPECT_LE(ticks.size(), ChartMath::MaxTicks);
    for (size_t i = 1; i < ticks.size(); ++i)
        EXPECT_GT(ticks[i], ticks[i - 1]);
    EXPECT_GE(ticks.front(), -1.0);
    EXPECT_LE(ticks.back(), 11.0);
    EXPECT_NE(std::find(ticks.begin(), ticks.end(), 0.0), ticks.end());   // a tick at zero is exactly zero
    EXPECT_NE(std::find(ticks.begin(), ticks.end(), 10.0), ticks.end());

    const auto small = ChartMath::valueTicks(0.0, 0.3, 6.0);
    ASSERT_GE(small.size(), 3u);
    EXPECT_NEAR(small[1] - small[0], 0.05, 1e-12);   // 1, 2, 5 times a power of ten
    EXPECT_TRUE(ChartMath::valueTicks(5.0, 4.0, 6.0).empty());
    EXPECT_EQ(ChartMath::valueTicks(3.0, 3.0, 6.0), std::vector<double>({3.0}));
    EXPECT_TRUE(ChartMath::valueTicks(0.0, std::nan(""), 6.0).empty());
    EXPECT_TRUE(ChartMath::valueTicks(0.0, std::numeric_limits<double>::infinity(), 6.0).empty());
}

TEST(ChartMath, ValueTicksDoNotHangWhereTheStepIsBelowTheResolution) {
    // Around 1e16 one unit in the last place is 2: a step of 0.5 added to the value would never change it.
    const auto ticks = ChartMath::valueTicks(1e16 - 0.16, 1e16 + 2.16, 6.0);
    EXPECT_EQ(ticks, std::vector<double>({1e16 - 0.16, 1e16 + 2.16}));
    const auto huge = ChartMath::valueTicks(1e300, 1e300 * 1.0000000000000002, 6.0);
    EXPECT_LE(huge.size(), 2u);
    // A range wider than the resolution still gets its ticks.
    const auto wide = ChartMath::valueTicks(1e16, 1e16 + 1000.0, 6.0);
    EXPECT_GE(wide.size(), 3u);
    EXPECT_LE(wide.size(), ChartMath::MaxTicks);
}

TEST(ChartMath, TimeTicksAreBoundedAndOnTheStep) {
    const auto ticks = ChartMath::timeTicks(1700000000500.0, 1700000010500.0, 2000.0, 3600000.0);
    ASSERT_GE(ticks.size(), 4u);
    for (const double t : ticks) {
        EXPECT_GE(t, 1700000000500.0);
        EXPECT_LE(t, 1700000010500.0);
        EXPECT_DOUBLE_EQ(std::fmod(t + 3600000.0, 2000.0), 0.0);   // multiples of the step in local time
    }
    // A step that is far too small for the range is made larger instead of producing thousands of ticks.
    EXPECT_LE(ChartMath::timeTicks(0.0, 1e12, 1.0, 0.0).size(), ChartMath::MaxTicks);
    EXPECT_TRUE(ChartMath::timeTicks(0.0, 10.0, 0.0, 0.0).empty());
    EXPECT_TRUE(ChartMath::timeTicks(0.0, std::nan(""), 1.0, 0.0).empty());
}

TEST(ChartMath, DecimationKeepsFirstLowestHighestAndLastPerColumn) {
    std::vector<ChartMath::Point> points;
    for (int i = 0; i < 1000; ++i) {
        ChartMath::Point p;
        p.T = i;                       // 1 ms apart
        p.V = (i % 10 == 3) ? 100.0 : (i % 10 == 7 ? -100.0 : 0.0);
        p.Ok = true;
        points.push_back(p);
    }
    points[500].Ok = false;           // a gap
    // 10 points per pixel column.
    const auto reduced = ChartMath::decimateColumns(points, 0, points.size(), 0.0, 0.1);
    EXPECT_LT(reduced.size(), points.size() / 2);
    EXPECT_LE(reduced.size(), 100u * 4u + 1u);
    double lo = 0, hi = 0;
    bool gap = false;
    for (size_t i = 0; i < reduced.size(); ++i) {
        if (i > 0)
            EXPECT_GE(reduced[i].T, reduced[i - 1].T);   // still in time order
        if (!reduced[i].Ok) {
            gap = true;
            continue;
        }
        lo = std::min(lo, reduced[i].V);
        hi = std::max(hi, reduced[i].V);
    }
    EXPECT_DOUBLE_EQ(lo, -100.0);     // the extremes survive
    EXPECT_DOUBLE_EQ(hi, 100.0);
    EXPECT_TRUE(gap);
    EXPECT_DOUBLE_EQ(reduced.front().T, 0.0);
    EXPECT_DOUBLE_EQ(reduced.back().T, 999.0);
    // Nothing to reduce: one point per column stays as it is.
    const auto same = ChartMath::decimateColumns(points, 0, 20, 0.0, 1.0);
    EXPECT_EQ(same.size(), 20u);
    EXPECT_TRUE(ChartMath::decimateColumns(points, 5, 5, 0.0, 1.0).empty());
}

TEST(SampleTableModel, TheNumericSeriesIsBuiltOncePerChangeOfTheSamples) {
    VariableHistory history;
    SampleTableModel model(&history, "A/x", false, "real");
    for (int i = 0; i < 20; ++i)
        history.append(update("A/x", i, 1000000 + i * 1000));
    const ChartMath::Series& first = model.numericSeries();
    EXPECT_EQ(first.Points.size(), 20u);
    EXPECT_TRUE(first.HasValues);
    EXPECT_DOUBLE_EQ(first.Lo, 0.0);
    EXPECT_DOUBLE_EQ(first.Hi, 19.0);
    EXPECT_EQ(model.seriesBuildCount(), 1);
    for (int i = 0; i < 5; ++i)
        static_cast<void>(model.numericSeries());
    model.setWindow(1005000, 1010000);   // the window is no change of the samples
    model.zoomAround(1007000, 0.5);
    static_cast<void>(model.numericSeries());
    EXPECT_EQ(model.seriesBuildCount(), 1);

    history.append(update("A/x", 50, 1020000));
    EXPECT_EQ(model.numericSeries().Points.size(), 21u);
    EXPECT_DOUBLE_EQ(model.numericSeries().Hi, 50.0);
    EXPECT_EQ(model.seriesBuildCount(), 2);
}

TEST(SampleTableModel, OutOfOrderSamplesAreSortedInOrderSamplesAreNot) {
    VariableHistory history;
    SampleTableModel model(&history, "A/x", false, "real");
    history.append(update("A/x", 1, 5000));
    history.append(update("A/x", 2, 6000));
    EXPECT_TRUE(model.inTimeOrder());
    history.append(update("A/x", 3, 6000));   // the same time is no problem
    EXPECT_TRUE(model.inTimeOrder());
    history.append(update("A/x", 4, 5500));   // the clock went backwards
    EXPECT_FALSE(model.inTimeOrder());
    const auto sorted = model.sortedSamples();
    ASSERT_EQ(sorted.size(), 4u);
    for (size_t i = 1; i < sorted.size(); ++i)
        EXPECT_LE(sorted[i - 1]->Time, sorted[i]->Time);
    EXPECT_EQ(sorted[2]->Time.toMSecsSinceEpoch(), 6000);
    EXPECT_EQ(sorted[2]->Seq, 2);   // stable by seq
    EXPECT_EQ(sorted[1]->Seq, 4);
    const auto& points = model.numericSeries().Points;
    ASSERT_EQ(points.size(), 4u);
    EXPECT_DOUBLE_EQ(points[1].T, 5500.0);
    EXPECT_DOUBLE_EQ(model.dataMin(), 5000.0);
    EXPECT_DOUBLE_EQ(model.dataMax(), 6000.0);
}

TEST(SampleTableModel, TheExtentFollowsDroppedSamplesWithoutRescanning) {
    VariableHistory history(5);   // at most five samples per variable
    SampleTableModel model(&history, "A/x", false, "real");
    for (int i = 0; i < 12; ++i)
        history.append(update("A/x", i, 1000 + i * 100));
    EXPECT_EQ(model.count(), 5);
    EXPECT_TRUE(model.inTimeOrder());
    EXPECT_DOUBLE_EQ(model.dataMin(), 1700.0);
    EXPECT_DOUBLE_EQ(model.dataMax(), 2100.0);
    EXPECT_EQ(model.droppedTotal(), 7);

    // Out of order: the oldest sample (by position) is not the oldest in time; the extent stays right when it is
    // dropped, and when the dropped sample held the minimum.
    VariableHistory other(3);
    SampleTableModel unordered(&other, "A/x", false, "real");
    other.append(update("A/x", 1, 5000));
    other.append(update("A/x", 2, 1000));   // the minimum, second
    other.append(update("A/x", 3, 4000));
    EXPECT_DOUBLE_EQ(unordered.dataMin(), 1000.0);
    other.append(update("A/x", 4, 6000));   // drops 5000 (not an extreme in time except as ... it is not the minimum)
    EXPECT_DOUBLE_EQ(unordered.dataMin(), 1000.0);
    EXPECT_DOUBLE_EQ(unordered.dataMax(), 6000.0);
    other.append(update("A/x", 5, 4500));   // drops 1000, the minimum
    EXPECT_DOUBLE_EQ(unordered.dataMin(), 4000.0);
    EXPECT_DOUBLE_EQ(unordered.dataMax(), 6000.0);
    other.append(update("A/x", 6, 3000));   // drops 4000
    other.append(update("A/x", 7, 3500));   // drops 6000, the maximum
    EXPECT_DOUBLE_EQ(unordered.dataMin(), 3000.0);
    EXPECT_DOUBLE_EQ(unordered.dataMax(), 4500.0);
}

TEST(SampleChartItem, ManyPointsAndHugeValuesPaintAndEnd) {
    VariableHistory history;
    for (int i = 0; i < 6000; ++i)
        history.append(update("A/x", std::sin(i / 50.0) * 100.0, 1700000000000LL + i * 10));
    SampleTableModel samples(&history, "A/x", false, "real");
    SampleChartItem chart;
    chart.setWidth(300);
    chart.setHeight(160);
    chart.setSamples(&samples);
    EXPECT_FALSE(chart.renderImage().isNull());   // reduced to one group per pixel column
    chart.setWindowStart(1700000010000.0);
    chart.setWindowEnd(1700000012000.0);
    EXPECT_FALSE(chart.renderImage().isNull());

    // Values around 1e16 that differ by 2: the value axis must not loop forever.
    VariableHistory big;
    big.append(update("A/y", 1e16, 1700000000000LL));
    big.append(update("A/y", 1e16 + 2.0, 1700000001000LL));
    SampleTableModel bigSamples(&big, "A/y", false, "real");
    SampleChartItem bigChart;
    bigChart.setWidth(300);
    bigChart.setHeight(160);
    bigChart.setSamples(&bigSamples);
    EXPECT_FALSE(bigChart.renderImage().isNull());
}

TEST(SampleChartItem, OverviewHandlesAreNineWideFullHeightAndHaveAGrip) {
    VariableHistory history;
    for (int i = 0; i <= 40; ++i)
        history.append(update("A/x", i % 5, 1700000000000LL + i * 1000));
    SampleTableModel samples(&history, "A/x", false, "real");
    SampleChartItem overview;
    overview.setOverview(true);
    overview.setWidth(400);
    overview.setHeight(40);
    overview.setSamples(&samples);
    overview.setAccentColor(QColor(255, 0, 0));
    overview.setAccentInkColor(QColor(0, 255, 0));
    overview.setLineColor(QColor(0, 0, 255));
    samples.setWindow(1700000010000.0, 1700000020000.0);   // 25 % .. 50 % of 400 px: the box is 100..200
    const QImage image = overview.renderImage(1.0);
    ASSERT_EQ(image.size(), QSize(400, 40));
    auto isRed = [&](int x, int y) {
        const QColor c = image.pixelColor(x, y);
        return c.alpha() == 255 && c.red() == 255 && c.green() == 0 && c.blue() == 0;
    };
    // The min handle covers x = 99 .. 107, the max handle x = 192 .. 200, from the top to the bottom.
    for (const int y : {1, 10, 30, 38}) {
        EXPECT_TRUE(isRed(102, y)) << y;
        EXPECT_TRUE(isRed(104, y)) << y;
        EXPECT_TRUE(isRed(193, y)) << y;
        EXPECT_TRUE(isRed(195, y)) << y;
    }
    EXPECT_FALSE(isRed(109, 20));   // inside the window, next to the handle
    EXPECT_FALSE(isRed(190, 20));
    // The grip: three lines at x = 101, 103, 105 in the middle, in the ink colour (80 % over the accent colour).
    for (const int x : {101, 103, 105}) {
        const QColor c = image.pixelColor(x, 20);
        EXPECT_GT(c.green(), 150) << x;
        EXPECT_LT(c.red(), 100) << x;
    }
    EXPECT_TRUE(isRed(102, 20));
    EXPECT_TRUE(isRed(104, 20));
    EXPECT_TRUE(isRed(103, 5));     // the grip is 12 px tall only
}

// --- ExportService ---

TEST(ExportService, CsvFormat) {
    const QByteArray csv = ExportService::buildCsv({{1700000000123LL, "1.5"}, {1700000001000LL, "say \"hi\", ok"}, {1700000002000LL, ""}}, "my,var");
    const QByteArray expected = QByteArray("\xEF\xBB\xBF") +
        "time_utc,time_ms,\"my,var\"\r\n"
        "2023-11-14T22:13:20.123Z,1700000000123,1.5\r\n"
        "2023-11-14T22:13:21.000Z,1700000001000,\"say \"\"hi\"\", ok\"\r\n"
        "2023-11-14T22:13:22.000Z,1700000002000,\r\n";
    EXPECT_EQ(csv, expected);
    EXPECT_EQ(ExportService::buildCsv({}, "v"), QByteArray("\xEF\xBB\xBF") + "time_utc,time_ms,v\r\n");
}

TEST(ExportService, FileNames) {
    const QDateTime now(QDate(2026, 12, 9), QTime(14, 3, 9));
    EXPECT_EQ(ExportService::fileName("Twin", "a/b/c", "png", now), "Twin_a-b-c_2026-12-09_140309.png");
    EXPECT_EQ(ExportService::fileName("My Twin!", "", "csv", now), "My-Twin_2026-12-09_140309.csv");
    EXPECT_EQ(ExportService::fileName("", "", "csv", now), "export_2026-12-09_140309.csv");
    EXPECT_EQ(ExportService::fileName("T", "x", "", now), "T_x_2026-12-09_140309.bin");
    EXPECT_EQ(ExportService::fileName(QString(100, 'a'), "", "png", now), QString(60, 'a') + "_2026-12-09_140309.png");
}

TEST(ExportService, SavesTheVisibleRangeAsCsvAndTheChartAsPng) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    NoticeModel notices;
    ExportService exporter(&notices);

    VariableHistory history;
    for (int i = 0; i < 5; ++i)
        history.append(update("A/x", i, 1700000000000LL + i * 1000));
    SampleTableModel samples(&history, "A/x", false, "real");
    samples.setWindow(1700000001000.0, 1700000003000.0);

    const QString csvPath = directory.filePath("out.csv");
    EXPECT_TRUE(exporter.saveCsv(&samples, QUrl::fromLocalFile(csvPath), "x"));
    QFile csvFile(csvPath);
    ASSERT_TRUE(csvFile.open(QIODevice::ReadOnly));
    const QByteArray content = csvFile.readAll();
    EXPECT_TRUE(content.startsWith(QByteArray("\xEF\xBB\xBF") + "time_utc,time_ms,x\r\n"));
    EXPECT_EQ(content.count("\r\n"), 4);   // header and three rows
    EXPECT_TRUE(content.contains("1700000001000,1"));
    EXPECT_FALSE(content.contains("1700000000000"));
    ASSERT_EQ(notices.count(), 1);
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::LevelRole).toString(), "info");

    SampleChartItem chart;
    chart.setWidth(300);
    chart.setHeight(150);
    chart.setSamples(&samples);
    const QString pngPath = directory.filePath("out.png");
    EXPECT_TRUE(exporter.savePng(&chart, QUrl::fromLocalFile(pngPath), "x", "Twin", Qt::white, Qt::black, Qt::gray, 1.0));
    QImage png(pngPath);
    ASSERT_FALSE(png.isNull());
    EXPECT_EQ(png.width(), 300);
    EXPECT_EQ(png.height(), 150 + 40);

    // A path that cannot be written is an error notice, not a crash.
    notices.clear();
    EXPECT_FALSE(exporter.saveCsv(&samples, QUrl::fromLocalFile(directory.filePath("no/such/dir/out.csv")), "x"));
    ASSERT_EQ(notices.count(), 1);
    EXPECT_EQ(notices.data(notices.index(0), NoticeModel::KindRole).toString(), "storage");
    EXPECT_FALSE(exporter.saveCsv(nullptr, QUrl::fromLocalFile(csvPath), "x"));
}

// --- SettingsController ---

class SettingsControllerTest : public ::testing::Test {
protected:
    void SetUp() override { removeSettingsFiles(); }
    void TearDown() override { removeSettingsFiles(); }
};

TEST_F(SettingsControllerTest, DefaultsAreValidAndEditsAreBuffered) {
    SettingsController settings;
    EXPECT_EQ(settings.validateStored(), "");
    EXPECT_EQ(settings.restServer(), "localhost");
    EXPECT_EQ(settings.restPort(), "8080");
    EXPECT_EQ(settings.mqttPort(), "1883");
    EXPECT_EQ(settings.mqttProtocolVersion(), "3.1.1");
    EXPECT_TRUE(settings.mqttUseRestLogin());
    EXPECT_FALSE(settings.mqttUseTls());
    EXPECT_FALSE(settings.dirty());

    settings.setRestServer("example.org");
    EXPECT_TRUE(settings.dirty());
    EXPECT_EQ(settings.clientSettings()->getRESTServer(), "localhost");   // nothing written yet
    EXPECT_TRUE(settings.save());
    EXPECT_FALSE(settings.dirty());
    EXPECT_EQ(settings.clientSettings()->getRESTServer(), "example.org");

    settings.setRestServer("other");
    settings.load();   // discards the edit
    EXPECT_EQ(settings.restServer(), "example.org");
}

TEST_F(SettingsControllerTest, SavedValuesSurviveANewController) {
    {
        SettingsController settings;
        settings.setRestUser("alice");
        settings.setRestPassword("secret");
        settings.setMqttServer("mqtt.example.org");
        settings.setMqttPort("8883");
        settings.setMqttProtocolVersion("5");
        settings.setMqttUseRestLogin(false);
        settings.setMqttUser("bob");
        settings.setMqttPassword("mqtt-secret");
        settings.setMqttUseTls(true);
        settings.setRestFolder("/other/");
        ASSERT_TRUE(settings.save());
    }
    SettingsController again;
    EXPECT_EQ(again.restUser(), "alice");
    EXPECT_EQ(again.restPassword(), "secret");
    EXPECT_EQ(again.mqttServer(), "mqtt.example.org");
    EXPECT_EQ(again.mqttPort(), "8883");
    EXPECT_EQ(again.mqttProtocolVersion(), "5");
    EXPECT_FALSE(again.mqttUseRestLogin());
    EXPECT_EQ(again.mqttUser(), "bob");
    EXPECT_EQ(again.mqttPassword(), "mqtt-secret");
    EXPECT_TRUE(again.mqttUseTls());
    EXPECT_EQ(again.restFolder(), "/other/");
    EXPECT_EQ(again.clientSettings()->getMQTTLoginUserAsString(), "bob");
}

TEST_F(SettingsControllerTest, ValidationFindsTheFirstProblem) {
    SettingsController settings;
    QSignalSpy errorSpy(&settings, &SettingsController::validationErrorChanged);

    settings.setRestServer("  ");
    EXPECT_FALSE(settings.save());
    EXPECT_FALSE(settings.validationError().isEmpty());
    EXPECT_EQ(errorSpy.count(), 1);
    EXPECT_EQ(settings.clientSettings()->getRESTServer(), "localhost");   // nothing written
    settings.setRestServer("host");

    for (const QString& port : {QString(""), QString("0"), QString("65536"), QString("abc"), QString("-1")}) {
        settings.setRestPort(port);
        EXPECT_FALSE(settings.validate()) << port.toStdString();
    }
    settings.setRestPort("8080");
    settings.setMqttServer("");
    EXPECT_FALSE(settings.validate());
    settings.setMqttServer("host");
    settings.setMqttPort("70000");
    EXPECT_FALSE(settings.validate());
    settings.setMqttPort("1883");
    EXPECT_TRUE(settings.validate());
    EXPECT_EQ(settings.validationError(), "");

    // An unknown protocol version becomes 3.1.1.
    settings.setMqttProtocolVersion("7");
    EXPECT_EQ(settings.mqttProtocolVersion(), "3.1.1");

    // The CA file has to exist (only checked with TLS).
    settings.setMqttCaFile("Z:/does/not/exist.pem");
    EXPECT_TRUE(settings.validate());
    settings.setMqttUseTls(true);
    EXPECT_FALSE(settings.validate());
    QTemporaryDir directory;
    QFile ca(directory.filePath("ca.pem"));
    ASSERT_TRUE(ca.open(QIODevice::WriteOnly));
    ca.close();
    settings.setMqttCaFileFromUrl(QUrl::fromLocalFile(directory.filePath("ca.pem")));
    EXPECT_EQ(QDir::fromNativeSeparators(settings.mqttCaFile()), QDir::fromNativeSeparators(directory.filePath("ca.pem")));
    EXPECT_TRUE(settings.save());
}

TEST_F(SettingsControllerTest, ResetToDefaults) {
    SettingsController settings;
    settings.setRestServer("example.org");
    ASSERT_TRUE(settings.save());
    settings.resetToDefaults();
    EXPECT_EQ(settings.restServer(), "localhost");
    EXPECT_EQ(settings.clientSettings()->getRESTServer(), "localhost");
}

TEST_F(SettingsControllerTest, ThemeIsStoredAndResolved) {
    {
        SettingsController settings;
        EXPECT_EQ(settings.themeMode(), "system");
        settings.setThemeMode("dark");
        EXPECT_TRUE(settings.dark());
        settings.setThemeMode("light");
        EXPECT_FALSE(settings.dark());
        settings.setThemeMode("nonsense");
        EXPECT_EQ(settings.themeMode(), "system");
        settings.setThemeMode("light");
        QSignalSpy themeSpy(&settings, &SettingsController::themeChanged);
        settings.toggleTheme();   // the opposite of what is shown
        EXPECT_EQ(settings.themeMode(), "dark");
        EXPECT_TRUE(settings.dark());
        EXPECT_EQ(themeSpy.count(), 1);
        settings.toggleTheme();
        EXPECT_EQ(settings.themeMode(), "light");
    }
    SettingsController again;
    EXPECT_EQ(again.themeMode(), "light");
    EXPECT_FALSE(again.dark());
}

// --- AppController ---

class AppControllerTest : public ::testing::Test {
protected:
    void SetUp() override { removeSettingsFiles(); }
    void TearDown() override { removeSettingsFiles(); }

    static void waitUntilIdle(AppController& app, int timeoutMs = 30000) {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        timeout.start(timeoutMs);
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, &loop, [&]() { if (!app.busy()) loop.quit(); });
        poll.start(20);
        loop.exec();
    }
};

TEST_F(AppControllerTest, StartsDisconnectedWithEmptyModels) {
    AppController app;
    EXPECT_EQ(app.restState(), "disconnected");
    EXPECT_EQ(app.mqttState(), "disconnected");
    EXPECT_EQ(app.projectsState(), "idle");
    EXPECT_FALSE(app.busy());
    EXPECT_FALSE(app.linked());
    EXPECT_FALSE(app.mqttRetryable());
    EXPECT_EQ(app.projects()->count(), 0);
    EXPECT_EQ(app.twins()->count(), 0);
    EXPECT_EQ(app.notices()->count(), 0);
    ASSERT_NE(app.settings(), nullptr);
    ASSERT_NE(app.exporter(), nullptr);
}

TEST_F(AppControllerTest, RefreshOpenAndDisconnectNeedAConnection) {
    AppController app;
    app.refreshProjects();
    ASSERT_EQ(app.notices()->count(), 1);
    EXPECT_EQ(app.notices()->data(app.notices()->index(0), NoticeModel::KindRole).toString(), "not_connected");
    app.openTwin("unknown");   // not a known twin: ignored
    app.closeTwin("unknown");
    app.activateProjectRow(5);
    EXPECT_EQ(app.twins()->count(), 0);

    // Disconnect without a connection resets and finishes.
    app.disconnectFromServer();
    waitUntilIdle(app);
    EXPECT_FALSE(app.busy());
    EXPECT_FALSE(app.disconnecting());
    EXPECT_EQ(app.restState(), "disconnected");
}

TEST_F(AppControllerTest, InvalidSettingsAreReportedWithoutConnecting) {
    AppController app;
    // A broken value in the stored settings, as an older version or an edit of the file could leave it.
    app.settings()->clientSettings()->setRESTPort("not a port");
    app.connectToServer();
    EXPECT_EQ(app.restState(), "error");
    EXPECT_FALSE(app.busy());
    ASSERT_EQ(app.notices()->count(), 1);
    EXPECT_EQ(app.notices()->data(app.notices()->index(0), NoticeModel::KindRole).toString(), "config");
}

TEST_F(AppControllerTest, ConnectingToANotReachableServerEndsWithAnError) {
    AppController app;
    // Nothing listens on port 1: the login fails at once, MQTT keeps retrying in the background.
    app.settings()->clientSettings()->setRESTServer("127.0.0.1");
    app.settings()->clientSettings()->setRESTPort("1");
    app.settings()->clientSettings()->setMQTTServer("127.0.0.1");
    app.settings()->clientSettings()->setMQTTPort("1");
    QSignalSpy busySpy(&app, &AppController::busyChanged);
    app.connectToServer();
    EXPECT_TRUE(app.busy());
    EXPECT_EQ(app.restState(), "connecting");
    EXPECT_EQ(app.mqttState(), "connecting");
    app.connectToServer();   // already running: ignored
    waitUntilIdle(app);

    EXPECT_FALSE(app.busy());
    EXPECT_EQ(app.restState(), "error");
    EXPECT_FALSE(app.restMessage().isEmpty());
    EXPECT_EQ(app.projectsState(), "idle");
    EXPECT_GE(app.notices()->count(), 1);
    EXPECT_GE(busySpy.count(), 2);

    // The user disconnects: the MQTT connection is stopped and the states are reset.
    app.disconnectFromServer();
    EXPECT_EQ(app.restState(), "disconnected");
    EXPECT_EQ(app.mqttState(), "disconnected");
    waitUntilIdle(app);
    EXPECT_FALSE(app.busy());
}
