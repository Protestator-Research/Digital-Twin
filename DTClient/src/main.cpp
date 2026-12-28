//
// Created by Moritz Herzog on 25.04.24.
//

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQuickStyle>

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);

    // The same names as before, so that the stored settings (QSettings) are found.
    QCoreApplication::setApplicationName("Digital Twin Client");
    QCoreApplication::setApplicationVersion("1.0");
    QCoreApplication::setOrganizationName("Working Group Cyber Physical Systems");
    QCoreApplication::setOrganizationDomain("https://cps.cs.rptu.de/");

    // The "Basic" style is the same on every platform and fully styleable: the look comes from the QML theme.
    QQuickStyle::setStyle("Basic");

    QQmlApplicationEngine engine;
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app,
                     []() { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    engine.loadFromModule("DigitalTwin.Client", "Main");

    return app.exec();
}
