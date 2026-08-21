#include <QApplication>
#include <QDebug>
#include <QDateTime>
#include <QMessageLogContext>
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#endif
#include "ui/main_window.h"
#include "call/call_manager.h"

static void debugHandler(QtMsgType, const QMessageLogContext&, const QString& msg)
{
    fprintf(stdout, "[%s] %s\n",
            qPrintable(QDateTime::currentDateTime().toString("HH:mm:ss.zzz")),
            qPrintable(msg));
    fflush(stdout);
}

int main(int argc, char* argv[])
{
#ifdef _WIN32
    if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole())
    {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    }
#endif
    qInstallMessageHandler(debugHandler);
    QApplication app(argc, argv);
    app.setApplicationName("MediaCall");

    MainWindow window;
    window.show();

    QString serverIp = "47.116.98.181";
    quint16 serverPort = 8889;
    if (argc >= 3) {
        serverIp = argv[1];
        serverPort = static_cast<quint16>(QString(argv[2]).toUInt());
    }

    CallManager& mgr = CallManager::instance();
    mgr.init(serverIp, serverPort);

    QObject::connect(&mgr, &CallManager::loginSuccess,
                     &window, &MainWindow::onLoginSuccess);
    QObject::connect(&mgr, &CallManager::loginFailed,
                     &window, &MainWindow::onLoginFailed);
    QObject::connect(&mgr, &CallManager::userListUpdated,
                     &window, &MainWindow::onUserListUpdated);
    QObject::connect(&mgr, &CallManager::incomingCall,
                     &window, &MainWindow::onIncomingCall);

    QObject::connect(&window, &MainWindow::loginRequested,
                     &mgr, &CallManager::login);
    QObject::connect(&window, &MainWindow::callRequested,
                     &mgr, [&mgr](const QString& target)
    {
        mgr.call(target);
    });

    QObject::connect(&mgr, &CallManager::callConnected,
                     &window, &MainWindow::onCallConnected);
    QObject::connect(&mgr, &CallManager::callDisconnected,
                     &window, &MainWindow::onCallDisconnected);

    return app.exec();
}
