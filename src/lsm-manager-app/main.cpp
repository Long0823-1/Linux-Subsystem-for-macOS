// Linux Subsystem for macOS Manager — a single Linux desktop app.
// No external browser: the Manager/setup UI served by lsmd on loopback is
// shown inside this window (Qt WebEngine). Closing the app does not stop
// lsmd or a background installation; reopening returns to the current
// stage via /api/setup/progress.
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPixmap>
#include <QProcess>
#include <QScreen>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QWebEnginePage>
#include <QWebEngineUrlScheme>
#include <QWebEngineProfile>
#include <QWebEngineUrlRequestJob>
#include <QWebEngineUrlSchemeHandler>
#include <QBuffer>
#include <functional>
#include <QWebEngineView>
#include <cstdio>
#include <memory>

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
// Plain --setup (the installer's first launch) must not show the setup
// wizard when a VM already exists and no setup is running: after a
// reinstall/update the existing VM/settings are still there, and the
// normal Manager screen is the right first screen. Explicit setup
// sub-pages (--setup-account/-review/-import) are not gated by this.
bool setup_not_needed(int port) {
    QNetworkAccessManager net;
    QNetworkReply* r = net.get(QNetworkRequest(
        QUrl(QString("http://127.0.0.1:%1/api/setup/progress").arg(port))));
    QEventLoop loop;
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    QObject::connect(r, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    bool not_needed = false;
    if (r->error() == QNetworkReply::NoError) {
        QJsonObject o = QJsonDocument::fromJson(r->readAll()).object();
        const QString state = o.value("state").toString();
        // A failed additional-VM import/install (mode=import) does
        // not make setup needed again when a VM already exists; a
        // failed fresh install still resumes through the wizard.
        not_needed = o.value("vm_exists").toBool() &&
                     !o.value("busy").toBool() &&
                     (state != "failed" || o.value("mode").toString() == "import");
    }
    r->deleteLater();
    return not_needed;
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

// Native file/folder picker bridge. The daemon has no GUI environment, so
// shelling out to zenity/kdialog from lsmd looks like no response at all;
// the picker must open here, in the Manager process. Contract with the
// page JS: it navigates to
//   lsm-dialog://pick?kind=directory|file&token=<token>&title=<enc>
//                     &filter=<enc>&start=<enc>
// and receives the outcome (including cancellation) as
//   window.dispatchEvent(new CustomEvent('lsm-dialog-result',
//       {detail:{token,kind,path,cancelled,error}}))
class LsmWebEnginePage : public QWebEnginePage {
public:
    explicit LsmWebEnginePage(QObject* parent = nullptr)
        : QWebEnginePage(parent) {}

    // Verification only (--picker-test-select=<path>): after the native
    // dialog maps, select that path and accept it, exercising the exact
    // selectedFiles()-after-exec() path a user selection takes.
    void set_picker_test_select(const QString& path) {
        picker_test_select_ = path;
    }

    void pick_path(const QString& kind, const QString& token,
                   const QString& title, const QString& filter,
                   const QString& start) {
        if (kind != "directory" && kind != "file") {
            dispatch_result(token, kind, QString(), false,
                            QString("unsupported kind: ") + kind);
            return;
        }
        if (dialog_) {
            dispatch_result(token, kind, QString(), false,
                            "a file dialog is already open");
            return;
        }
        QString start_dir = QDir::homePath();
        if (!start.isEmpty()) {
            QFileInfo info(start);
            if (info.isDir()) start_dir = info.absoluteFilePath();
            else if (info.exists()) start_dir = info.absolutePath();
            else {
                QDir dir = info.absoluteDir();
                while (!dir.exists() && dir.cdUp()) {}
                if (dir.exists()) start_dir = dir.absolutePath();
            }
        }
        auto* host = qobject_cast<QWidget*>(parent());
        QWidget* parent = host ? host->window() : nullptr;
        if (parent) {
            parent->show();
            parent->raise();
            parent->activateWindow();
        }
        dispatch_ack(token);
        auto* dialog = new QFileDialog(
            parent, title.isEmpty()
                        ? (kind == "directory" ? QString("Choose folder")
                                               : QString("Choose file"))
                        : title,
            start_dir, filter);
        dialog_ = dialog;
        dialog_token_ = token;
        dialog_kind_ = kind;
        // Do not set WA_DeleteOnClose: exec() returns after the dialog
        // closes, and selectedFiles() below would then read a deleted
        // dialog (the folder-selection crash). We deleteLater() ourselves
        // once the result has been captured.
        dialog->resize(1000, 700);
        dialog->setWindowModality(Qt::WindowModal);
        dialog->setFileMode(kind == "directory" ? QFileDialog::Directory
                                                 : QFileDialog::ExistingFile);
        if (kind == "directory")
            dialog->setOption(QFileDialog::ShowDirsOnly, true);
        // A non-blocking show() of the native KDE/Wayland file dialog can
        // silently never map when triggered from a WebEngine navigation;
        // exec() is the path the platform dialog is designed for. The ack
        // above is queued before the nested event loop starts.
        dialog->show();
        dialog->raise();
        dialog->activateWindow();
        if (!picker_test_select_.isEmpty()) {
            QString select = picker_test_select_;
            QTimer::singleShot(1500, dialog, [dialog, select] {
                if (QFileInfo(select).isDir()) dialog->setDirectory(select);
                else dialog->selectFile(select);
                // QFileDialog::accept() is protected; invoke it through
                // the meta-object so its validation still runs.
                QMetaObject::invokeMethod(dialog, "accept",
                                          Qt::DirectConnection);
            });
        }
        int result = dialog->exec();
        QString path;
        if (result == QDialog::Accepted && !dialog->selectedFiles().isEmpty())
            path = dialog->selectedFiles().first();
        dialog_ = nullptr;
        dialog_token_.clear();
        dialog_kind_.clear();
        dispatch_result(token, kind, path, path.isEmpty(), QString());
        dialog->deleteLater();
    }

    void cancel_pick(const QString& token) {
        if (dialog_ && dialog_token_ == token) dialog_->reject();
    }

protected:
    bool acceptNavigationRequest(const QUrl& url, NavigationType type,
                                 bool isMainFrame) override {
        if (url.scheme() != "lsm-dialog")
            return QWebEnginePage::acceptNavigationRequest(url, type,
                                                           isMainFrame);
        QUrlQuery query(url);
        QString kind = query_value(query, "kind");
        QString token = query_value(query, "token");
        if (url.host() == "cancel") {
            QTimer::singleShot(0, this, [this, token] { cancel_pick(token); });
            return false;
        }
        if (url.host() != "pick") {
            dispatch_result(token, kind, QString(), false,
                            "unsupported lsm-dialog request");
            return false;
        }
        QString title = query_value(query, "title");
        QString filter = query_value(query, "filter");
        QString start = query_value(query, "start");
        // Defer out of the navigation callback: opening a modal dialog
        // from inside it would re-enter WebEngine mid-navigation.
        QTimer::singleShot(0, this, [this, kind, token, title, filter, start] {
            pick_path(kind, token, title, filter, start);
        });
        return false;
    }

private:
    // Values arrive percent-encoded (encodeURIComponent) or form-encoded
    // (URLSearchParams, space as '+'); accept both without corrupting a
    // literal '+' in a path, which percent-encoding carries as %2B.
    static QString query_value(const QUrlQuery& query, const QString& key) {
        for (const auto& item : query.queryItems(QUrl::FullyEncoded)) {
            if (item.first == key)
                return QUrl::fromPercentEncoding(
                    item.second.toUtf8().replace('+', ' '));
        }
        return QString();
    }
    void dispatch_result(const QString& token, const QString& kind,
                         const QString& path, bool cancelled,
                         const QString& error) {
        QJsonObject detail{{"token", token},
                           {"kind", kind},
                           {"path", path},
                           {"cancelled", cancelled},
                           {"error", error}};
        QString json = QString::fromUtf8(
            QJsonDocument(detail).toJson(QJsonDocument::Compact));
        runJavaScript(QString("window.dispatchEvent(new CustomEvent("
                              "'lsm-dialog-result',{detail:") +
                      json + "}));");
    }
    void dispatch_ack(const QString& token) {
        QJsonObject detail{{"token", token}};
        QString json = QString::fromUtf8(
            QJsonDocument(detail).toJson(QJsonDocument::Compact));
        runJavaScript(QString("window.dispatchEvent(new CustomEvent("
                              "'lsm-dialog-ack',{detail:") +
                      json + "}));");
    }
    QFileDialog* dialog_ = nullptr;
    QString dialog_token_;
    QString dialog_kind_;
    QString picker_test_select_;
};

class LsmDialogSchemeHandler : public QWebEngineUrlSchemeHandler {
public:
    explicit LsmDialogSchemeHandler(LsmWebEnginePage* page, QObject* parent = nullptr)
        : QWebEngineUrlSchemeHandler(parent), page_(page) {}
    void requestStarted(QWebEngineUrlRequestJob* job) override {
        QUrl url = job->requestUrl();
        QUrlQuery query(url);
        auto value = [&query](const QString& key) {
            for (const auto& item : query.queryItems(QUrl::FullyEncoded)) {
                if (item.first == key)
                    return QUrl::fromPercentEncoding(
                        item.second.toUtf8().replace('+', ' '));
            }
            return QString();
        };
        QString token = value("token");
        if (url.host() == "pick") {
            QString kind = value("kind"), title = value("title");
            QString filter = value("filter"), start = value("start");
            QTimer::singleShot(0, page_, [this, kind, token, title, filter, start] {
                page_->pick_path(kind, token, title, filter, start);
            });
        } else if (url.host() == "cancel") {
            QTimer::singleShot(0, page_, [this, token] { page_->cancel_pick(token); });
        }
        auto* body = new QBuffer(job);
        body->setData("<!doctype html><title>picker</title>");
        body->open(QIODevice::ReadOnly);
        job->reply("text/html", body);
    }
private:
    LsmWebEnginePage* page_;
};
}  // namespace

int main(int argc, char** argv) {
    bool smoke = false, setup = false, setup_account = false, vm_settings = false, vm_settings_sip = false;
    bool setup_review = false, setup_import = false;
    QString screenshot_path, dialog_test, picker_test, picker_test_select;
    for (int i = 1; i < argc; ++i) {
        QString a = argv[i];
        if (a == "--smoke") smoke = true;
        else if (a == "--setup") setup = true;
        else if (a == "--setup-account") { setup = true; setup_account = true; }
        else if (a == "--setup-review") { setup = true; setup_review = true; }
        else if (a == "--setup-import") { setup = true; setup_import = true; }
        else if (a == "--vm-settings") vm_settings = true;
        else if (a == "--vm-settings-sip") vm_settings_sip = true;
        else if (a.startsWith("--screenshot=")) screenshot_path = a.mid(13);
        else if (a.startsWith("--dialog-test=")) dialog_test = a.mid(14);
        else if (a.startsWith("--picker-test=")) picker_test = a.mid(14);
        else if (a.startsWith("--picker-test-select=")) picker_test_select = a.mid(21);
    }
    if (!dialog_test.isEmpty() && dialog_test != "directory" &&
        dialog_test != "file") {
        std::fprintf(stderr, "--dialog-test must be directory or file\n");
        return 2;
    }
    if (!picker_test.isEmpty() && picker_test != "directory" &&
        picker_test != "file" && picker_test != "storage") {
        std::fprintf(stderr, "--picker-test must be directory, file or storage\n");
        return 2;
    }
    // QtWebEngine only routes custom-scheme navigations to
    // acceptNavigationRequest when the scheme is registered before the
    // application object exists. Without this the page's picker request
    // is silently dropped and the button waits forever.
    QWebEngineUrlScheme dialog_scheme("lsm-dialog");
    dialog_scheme.setSyntax(QWebEngineUrlScheme::Syntax::HostAndPort);
    dialog_scheme.setFlags(QWebEngineUrlScheme::LocalAccessAllowed |
                           QWebEngineUrlScheme::SecureScheme |
                           QWebEngineUrlScheme::ContentSecurityPolicyIgnored);
    QWebEngineUrlScheme::registerScheme(dialog_scheme);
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
    auto* page = new LsmWebEnginePage(view);
    if (!picker_test.isEmpty()) page->set_picker_test_select(picker_test_select);
    view->setPage(page);
    page->profile()->installUrlSchemeHandler(
        "lsm-dialog", new LsmDialogSchemeHandler(page, &window));
    window.setCentralWidget(view);
    QString path = setup_account ? "/setup#account"
                   : setup_review ? "/setup#review"
                   : (setup_import || !picker_test.isEmpty()) ? "/setup#import"
                   : setup ? "/setup"
                   : (vm_settings_sip ? "/#vm-settings-sip"
                   : vm_settings ? "/#vm-settings" : "/");
    if (setup && !setup_account && !setup_review && !setup_import &&
        picker_test.isEmpty() && setup_not_needed(port))
        path = "/";
    // If setup is running or no VM exists, the setup page resumes progress.
    view->load(QUrl(QString("http://127.0.0.1:%1%2").arg(port).arg(path)));
    window.show();
    if (!screenshot_path.isEmpty()) {
        QObject::connect(view, &QWebEngineView::loadFinished, &window,
                         [&window, screenshot_path, dialog_test, picker_test,
                          picker_test_select](bool ok) {
            QTimer::singleShot(picker_test.isEmpty() ? 2500
                               : picker_test_select.isEmpty() ? 5000 : 9000,
                               &window,
                               [&window, screenshot_path, dialog_test, picker_test, ok] {
                QPixmap shot;
                // The picker is a separate top-level window, so a plain
                // window grab would miss it; capture the screen instead
                // (falling back to the window where that is unavailable).
                if ((!dialog_test.isEmpty() || !picker_test.isEmpty()) && QGuiApplication::primaryScreen())
                    shot = QGuiApplication::primaryScreen()->grabWindow(0);
                if (shot.isNull()) shot = window.grab();
                bool saved = ok && shot.save(screenshot_path, "PNG");
                std::printf("LsmManager screenshot: %s %s\n",
                            saved ? "saved" : "failed",
                            qPrintable(screenshot_path));
                QCoreApplication::exit(saved ? 0 : 1);
            });
        });
    }
    if (!picker_test.isEmpty()) {
        // Verification only: drive the real page button so the whole
        // JS -> custom-scheme -> native-dialog bridge is exercised.
        auto fired = std::make_shared<bool>(false);
        QObject::connect(view, &QWebEngineView::loadFinished, &window,
                         [page, picker_test, fired](bool ok) {
            if (!ok || *fired) return;
            *fired = true;
            QString script =
                picker_test == "directory"
                    ? "document.querySelector('[data-kind=vm]').click();"
                      "setTimeout(()=>document.getElementById('choose-image').click(),300);"
                : picker_test == "file"
                    ? "setTimeout(()=>document.getElementById('choose-image').click(),300);"
                    : "setTimeout(()=>document.getElementById('choose-storage').click(),300);";
            QTimer::singleShot(700, page, [page, script] {
                page->runJavaScript(script);
            });
        });
    }
    if (!dialog_test.isEmpty()) {
        // Verification only: open the same native picker once the page is
        // up, so a screenshot can show it without driving the setup UI.
        // Connected after the screenshot handler so its timer is armed
        // before this modal dialog blocks the loadFinished emission.
        auto fired = std::make_shared<bool>(false);
        QObject::connect(view, &QWebEngineView::loadFinished, &window,
                         [page, dialog_test, fired](bool ok) {
            if (!ok || *fired) return;
            *fired = true;
            page->pick_path(dialog_test, "dialog-test",
                            dialog_test == "directory"
                                ? "Choose storage location"
                                : "Choose file",
                            QString(), QDir::homePath());
        });
    }
    return app.exec();
}
