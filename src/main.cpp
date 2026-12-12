#include <QApplication>
#include "FileManagerWindow.h"

#if defined(Q_OS_UNIX)
#include <QSocketNotifier>

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t signalPipeWriteDescriptor = -1;

void handleTerminationSignal(int)
{
    const int savedError = errno;
    const int descriptor = signalPipeWriteDescriptor;
    if (descriptor >= 0) {
        const char signalByte = 1;
        (void)::write(descriptor, &signalByte, sizeof(signalByte));
    }
    errno = savedError;
}
} // namespace
#endif

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("7zqt"));
    QApplication::setOrganizationName(QStringLiteral("7zqt"));

    FileManagerWindow window;
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [] {
        SevenZipBackend::clearTemporaryArchiveCache();
    });

#if defined(Q_OS_UNIX)
    int signalPipe[2];
    if (::pipe(signalPipe) != 0) {
        qCritical("Could not create the application shutdown signal pipe.");
        return 1;
    }
    const int writeFlags = ::fcntl(signalPipe[1], F_GETFL, 0);
    if (writeFlags < 0 || ::fcntl(signalPipe[1], F_SETFL, writeFlags | O_NONBLOCK) < 0) {
        ::close(signalPipe[0]);
        ::close(signalPipe[1]);
        qCritical("Could not configure the application shutdown signal pipe.");
        return 1;
    }

    struct sigaction action {};
    action.sa_handler = handleTerminationSignal;
    sigemptyset(&action.sa_mask);
    signalPipeWriteDescriptor = signalPipe[1];
    if (::sigaction(SIGINT, &action, nullptr) != 0
        || ::sigaction(SIGTERM, &action, nullptr) != 0) {
        signalPipeWriteDescriptor = -1;
        ::close(signalPipe[0]);
        ::close(signalPipe[1]);
        qCritical("Could not configure application shutdown signals.");
        return 1;
    }
    auto *signalNotifier =
        new QSocketNotifier(signalPipe[0], QSocketNotifier::Read, &app);
    QObject::connect(signalNotifier, &QSocketNotifier::activated, &app,
                     [&window, readDescriptor = signalPipe[0]](auto, auto) {
        char pendingSignals[16];
        (void)::read(readDescriptor, pendingSignals, sizeof(pendingSignals));
        window.close();
    });
#endif

    window.show();
#if defined(Q_OS_UNIX)
    const int exitCode = app.exec();
    signalPipeWriteDescriptor = -1;
    ::close(signalPipe[0]);
    ::close(signalPipe[1]);
    return exitCode;
#else
    return app.exec();
#endif
}
