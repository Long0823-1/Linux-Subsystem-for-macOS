// Linux Subsystem for macOS Manager — a single Linux desktop app.
// No external browser: the Manager/setup UI served by lsmd on loopback is
// shown inside this window (Qt WebEngine). Closing the app does not stop
// lsmd or a background installation; reopening returns to the current
// stage via /api/setup/progress.
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QIcon>
#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QTimer>
#include <QUrl>
#include <QWebEngineView>
#include <cstdio>

namespace {
int manager_port() {
    const char* v = qgetenv("LSM_MANAGER_PORT");
    if (!v || !*v) v = qgetenv("WSM_MANAGER_PORT");  // compat alias
    int p = v ? atoi(v) : 0;
    return (p >= 1024 && p <= 65535) ? p : 17421;
}
QString exe_dir() { return QCoreApplication::applicationDirPath(); }
bool daemon_up(QNetworkAccessManager& net, int port) {
    QNetworkReply* r = net.get(QNetworkRequest(
        QUrl(QString("http://127.0.0.1:%1/api/health").arg(port))));
    QEventLoop loop;
    QTimer::singleShot(1500, &loop, &QEventLoop::quit);
    QObject::connect(r, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    bool ok = r->error() == QNetworkReply::NoError;
    r->deleteLater();
    return ok;
}
bool ensure_daemon(int port) {
    QNetworkAccessManager net;
    if (daemon_up(net, port)) return true;
    QString lsmd = exe_dir() + "/lsmd";
    if (!QFileInfo::exists(lsmd)) lsmd = exe_dir() + "/wsmd";  // compat
    if (!QProcess::startDetached(lsmd, {})) return false;
    for (int i = 0; i < 50; ++i) {
        if (daemon_up(net, port)) return true;
        QTimer timer; QEventLoop loop;
        QTimer::singleShot(200, &loop, &QEventLoop::quit); loop.exec();
    }
    return false;
}
}  // namespace

int main(int argc, char** argv) {
    bool smoke = false, setup = false, setup_account = false, vm_settings = false;
    QString screenshot_path;
    for (int i = 1; i < argc; ++i) {
        QString a = argv[i];
        if (a == "--smoke") smoke = true;
        else if (a == "--setup") setup = true;
        else if (a == "--setup-account") { setup = true; setup_account = true; }
        else if (a == "--vm-settings") vm_settings = true;
        else if (a.startsWith("--screenshot=")) screenshot_path = a.mid(13);
    }
    QCoreApplication::setOrganizationName("Linux Subsystem for macOS");
    QCoreApplication::setApplicationName("LsmManager");
    int port = manager_port();
    if (smoke) {
        QCoreApplication app(argc, argv);
        if (!ensure_daemon(port)) { std::printf("lsmd failed to start\n"); return 1; }
        QNetworkAccessManager net;
        QNetworkReply* r = net.get(QNetworkRequest(
            QUrl(QString("http://127.0.0.1:%1/setup").arg(port))));
        QEventLoop loop;
        QObject::connect(r, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        loop.exec();
        int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        std::printf("LsmManager smoke: daemon ok, setup page HTTP %d (in-app, no browser)\n", code);
        return code == 200 ? 0 : 1;
    }
    QApplication app(argc, argv);
    app.setApplicationDisplayName("Linux Subsystem for macOS");
    QString icon = exe_dir() + "/../share/lsm/manager/lsm.png";
    if (QFileInfo::exists(icon)) app.setWindowIcon(QIcon(icon));
    if (!ensure_daemon(port)) {
        std::fprintf(stderr, "lsmd could not be started\n");
        return 1;
    }
    QMainWindow window;
    window.setWindowTitle("Linux Subsystem for macOS");
    int win_w = qEnvironmentVariableIntValue("LSM_MANAGER_WIDTH");
    int win_h = qEnvironmentVariableIntValue("LSM_MANAGER_HEIGHT");
    window.resize(win_w >= 420 ? win_w : 1180, win_h >= 480 ? win_h : 800);
    auto* view = new QWebEngineView(&window);
    window.setCentralWidget(view);
    QString path = setup_account ? "/setup#account" : setup ? "/setup" : (vm_settings ? "/#vm-settings" : "/");
    // If setup is running or no VM exists, the setup page resumes progress.
    view->load(QUrl(QString("http://127.0.0.1:%1%2").arg(port).arg(path)));
    window.show();
    if (!screenshot_path.isEmpty()) {
        QObject::connect(view, &QWebEngineView::loadFinished, &window,
                         [&window, screenshot_path](bool ok) {
            QTimer::singleShot(2500, &window, [&window, screenshot_path, ok] {
                bool saved = ok && window.grab().save(screenshot_path, "PNG");
                std::printf("LsmManager screenshot: %s %s\n",
                            saved ? "saved" : "failed",
                            qPrintable(screenshot_path));
                QCoreApplication::exit(saved ? 0 : 1);
            });
        });
    }
    return app.exec();
}
