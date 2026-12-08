#include "DashboardWindow.h"

#include <QAction>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QKeySequence>
#include <QLabel>
#include <QScreen>
#include <QSettings>
#include <QTimer>
#include <QToolBar>
#include <QVBoxLayout>

#ifdef HMS_DESKTOP_WEBVIEW
#include <QtWebView/QWebView>
#include <QtWebView/QWebViewLoadingInfo>
#include <QtWebView/QtWebView>
#endif

namespace {
const char* kGeometryKey = "dashboard/geometry";
}

bool DashboardWindow::available() {
#ifdef HMS_DESKTOP_WEBVIEW
    return true;
#else
    return false;
#endif
}

void DashboardWindow::initializeBeforeApp() {
#ifdef HMS_DESKTOP_WEBVIEW
    QtWebView::initialize();
#endif
}

DashboardWindow::DashboardWindow(QWidget* parent) : QWidget(parent) {
    setWindowTitle("HmsCpap");
    setAttribute(Qt::WA_DeleteOnClose, false);   // closed, not destroyed: it keeps its page

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto* bar = new QToolBar(this);
    bar->setMovable(false);
    bar->setToolButtonStyle(Qt::ToolButtonTextOnly);
    back_    = bar->addAction("Back");
    forward_ = bar->addAction("Forward");
    auto* reload = bar->addAction("Reload");
    reload->setShortcut(QKeySequence::Refresh);
    auto* home = bar->addAction("Dashboard");
    auto* spacer = new QWidget(bar);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    bar->addWidget(spacer);
    status_ = new QLabel(bar);
    bar->addWidget(status_);
    auto* in_browser = bar->addAction("Open in browser");
    layout->addWidget(bar);

#ifdef HMS_DESKTOP_WEBVIEW
    view_ = new QWebView();
    // The view is a window of the system's own; the container is the widget
    // that places it in this one.
    auto* container = QWidget::createWindowContainer(view_, this);
    container->setFocusPolicy(Qt::StrongFocus);
    layout->addWidget(container, 1);

    connect(back_, &QAction::triggered, this, [this] { view_->goBack(); });
    connect(forward_, &QAction::triggered, this, [this] { view_->goForward(); });
    connect(reload, &QAction::triggered, this, [this] { view_->reload(); });
    connect(home, &QAction::triggered, this, [this] {
        if (home_.isValid()) view_->setUrl(home_);
    });
    connect(in_browser, &QAction::triggered, this, [this] {
        const QUrl u = view_->url().isValid() ? view_->url() : home_;
        if (u.isValid()) QDesktopServices::openUrl(u);
    });
    connect(view_, &QWebView::titleChanged, this, [this](const QString& title) {
        setWindowTitle(title.isEmpty() ? QStringLiteral("HmsCpap") : title);
    });
    const auto arrows = [this] {
        back_->setEnabled(view_->canGoBack());
        forward_->setEnabled(view_->canGoForward());
    };
    connect(view_, &QWebView::urlChanged, this, arrows);
    connect(view_, &QWebView::loadingChanged, this, [this, arrows](const QWebViewLoadingInfo& info) {
        arrows();
        heard_from_view_ = true;
        using S = QWebViewLoadingInfo::LoadStatus;
        if (info.status() == S::Started) {
            status_->setText("Loading...  ");
        } else if (info.status() == S::Succeeded) {
            status_->clear();
            ever_loaded_ = true;
        } else if (info.status() == S::Failed) {
            status_->setText("Could not load the page  ");
            // The very first page never came up: the system's web view is not
            // usable here (Windows without the WebView2 runtime). The browser
            // shows the same page, so the dashboard is still one click away.
            if (!ever_loaded_ && onUnusable) {
                const QUrl u = home_;
                hide();
                onUnusable(u);
            }
        }
    });
    arrows();
#else
    back_->setEnabled(false);
    forward_->setEnabled(false);
    reload->setEnabled(false);
    home->setEnabled(false);
    connect(in_browser, &QAction::triggered, this, [this] {
        if (home_.isValid()) QDesktopServices::openUrl(home_);
    });
    layout->addWidget(new QLabel("This build opens the dashboard in the browser.", this), 1);
#endif
}

DashboardWindow::~DashboardWindow() = default;

void DashboardWindow::restoreGeometryOnce() {
    if (geometry_restored_) return;
    geometry_restored_ = true;
    QSettings s;
    if (restoreGeometry(s.value(kGeometryKey).toByteArray())) return;
    // First time: most of the screen, never larger than it.
    const QRect area = QGuiApplication::primaryScreen()
                           ? QGuiApplication::primaryScreen()->availableGeometry()
                           : QRect(0, 0, 1280, 800);
    const QSize want(qMin(1280, area.width() - 80), qMin(860, area.height() - 80));
    resize(want);
    move(area.center() - QPoint(want.width() / 2, want.height() / 2));
}

void DashboardWindow::open(const QUrl& url) {
    home_ = url;
    restoreGeometryOnce();
#ifdef HMS_DESKTOP_WEBVIEW
    // The page it already shows keeps its place; anything else is loaded.
    const QUrl now = view_->url();
    const bool same_site = now.isValid() && now.host() == url.host() && now.port() == url.port();
    if (!same_site) {
        view_->setUrl(url);
        // A view with no backend behind it (its plugin missing from the
        // install) never says anything: not started, not failed. If nothing
        // at all is heard for the first page, the browser gets it.
        if (!ever_loaded_ && !heard_from_view_) {
            QTimer::singleShot(5000, this, [this, url] {
                if (heard_from_view_ || ever_loaded_ || !onUnusable) return;
                hide();
                onUnusable(url);
            });
        }
    }
#endif
    show();
    if (isMinimized()) showNormal();
    raise();
    activateWindow();
}

void DashboardWindow::closeEvent(QCloseEvent* event) {
    QSettings().setValue(kGeometryKey, saveGeometry());
    // Hidden, not quit: this is a status-area app and the service keeps running.
    event->accept();
}
