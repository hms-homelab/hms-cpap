#pragma once

#include <QUrl>
#include <QWidget>

#include <functional>

class QAction;
class QLabel;

#ifdef HMS_DESKTOP_WEBVIEW
class QWebView;
#endif

/// The dashboard in a window of the app's own, instead of the browser.
///
/// The page is the same one hms_cpap serves: this window only shows it, with
/// the system's own web view (WKWebView on macOS, Edge WebView2 on Windows)
/// through Qt WebView. Nothing is bundled to render it.
///
/// A build without Qt WebView (Qt older than 6.11, or the module not
/// installed), and a machine where the view cannot load the page (Windows
/// without the WebView2 runtime), fall back to the browser: `available()` is
/// false in the first case, and `onUnusable` is called in the second.
class DashboardWindow : public QWidget {
    Q_OBJECT

public:
    explicit DashboardWindow(QWidget* parent = nullptr);
    ~DashboardWindow() override;

    /// True when this build can show the dashboard in its own window.
    static bool available();

    /// Call once, before the QApplication is made (Qt WebView asks for it).
    static void initializeBeforeApp();

    /// Show `url`, and bring the window forward. Loading the page it already
    /// shows does not reload it: the dashboard keeps its place.
    void open(const QUrl& url);

    /// Called when the first page could not be loaded at all, with the page's
    /// address: the caller opens it in the browser instead.
    std::function<void(const QUrl&)> onUnusable;

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void restoreGeometryOnce();

#ifdef HMS_DESKTOP_WEBVIEW
    QWebView* view_ = nullptr;
#endif
    QAction* back_ = nullptr;
    QAction* forward_ = nullptr;
    QLabel*  status_ = nullptr;
    QUrl     home_;
    bool     ever_loaded_ = false;
    bool     heard_from_view_ = false;   ///< the view reported a load, of any outcome
    bool     geometry_restored_ = false;
};
