// SDD-016: the HmsCpap supervisor.
//
// The supervisor decides whether hms_cpap can run, BEFORE running it, by
// reading config.json itself. That is the reason this program exists rather
// than a shortcut that launches a binary:
//
//     read config.json
//       |- absent / incomplete / unusable  -> open the WIZARD, then start
//       '- good                            -> start the child, sit in the tray
//
// Readiness is never inferred by launching the child and asking it over HTTP.
// On a first run there is no config, no service and no port, so there is
// nothing to ask -- and the one case that most needs an answer is exactly the
// case with nobody to answer it. Worse, spawning a doomed child and reporting
// "hms_cpap exited with code 1" tells someone their software is broken; reading
// the file, seeing no data source, and opening a window tells them what to do.

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QMessageBox>
#include <QObject>

#include <nlohmann/json.hpp>
#include <optional>

#include "ChildProcess.h"
#include "ConfigGate.h"
#include "ConfigModel.h"
#include "ConfiguratorWindow.h"
#include "HelperSetup.h"
#include "HelperWindows.h"
#include "SingleInstance.h"
#include "TrayShell.h"

using namespace cpapdash::supervisor;

namespace {

QString dataDir() {
    const QByteArray override_dir = qgetenv("HMS_CPAP_DATA_DIR");
    if (!override_dir.isEmpty()) return QString::fromLocal8Bit(override_dir);
    return QDir::homePath() + "/.hms-cpap";
}

QString configPath() { return dataDir() + "/config.json"; }

/// Read config.json. Absent and unparseable are different answers: the second
/// means a file exists that we must not silently overwrite.
std::optional<nlohmann::json> readConfig(bool* parse_failed) {
    *parse_failed = false;
    QFile f(configPath());
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    try {
        return nlohmann::json::parse(f.readAll().toStdString());
    } catch (const std::exception&) {
        *parse_failed = true;
        return std::nullopt;
    }
}

bool writeConfig(const nlohmann::json& doc) {
    QDir().mkpath(dataDir());
    QFile f(configPath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(QByteArray::fromStdString(doc.dump(2)));
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    // The dashboard's own window uses the system's web view, which has to be
    // set up before the application object exists. A no-op in a build
    // without Qt WebView.
    DashboardWindow::initializeBeforeApp();
    QApplication app(argc, argv);
    QApplication::setApplicationName("HmsCpap");
    QApplication::setOrganizationName("HMS");
    QApplication::setWindowIcon(QIcon(":/icons/app-256.png"));

    // A status-area app has no main window, so closing the wizard or the
    // settings dialog must not take the process with it.
    QApplication::setQuitOnLastWindowClosed(false);

    // Before anything else. A second supervisor would spawn a second service,
    // both would try the same port, and one would die complaining about a port
    // its own sibling was holding.
    SingleInstance instance;
    if (!instance.tryBecomePrimary()) {
        // Someone launched us again, which is a person asking for the
        // application. Tell the running copy to show itself rather than exiting
        // silently -- clicking an app and seeing nothing happen is
        // indistinguishable from it being broken.
        SingleInstance::sendToPrimary("show");
        return 0;
    }

#ifdef Q_OS_WIN
    // The upgrade from CpapDash Desktop left a copy of this tray named
    // CpapDashDesktop.exe, for the old self-updater to start. Running under our
    // own name, that copy has done its job; while it is the one running, Windows
    // keeps the file locked and this simply fails until the next start.
    if (QFileInfo(QCoreApplication::applicationFilePath())
            .fileName()
            .compare("HmsCpapInstaller.exe", Qt::CaseInsensitive) == 0)
        QFile::remove(QCoreApplication::applicationDirPath() + "/CpapDashDesktop.exe");
#endif

    const QString service = ChildProcess::resolveServiceExecutable();
    if (service.isEmpty()) {
        QMessageBox::critical(nullptr, "HmsCpap",
            "hms_cpap was not found next to HmsCpap.\n\n"
            "This usually means the installation is incomplete. Reinstalling "
            "should fix it.");
        return 1;
    }

    ChildProcess child(service);

    // ── SDD-081: the role, asked on a first run (D1, F9) ───────────────────
    // One role per install: hms-cpap itself, or the OSCAR helper, which runs
    // `hms_cpap --oscar-helper` and has a tray of its own.
    {
        bool failed = false;
        const auto existing = readConfig(&failed);
        std::string role = roleOf(existing);
        if (role.empty() && !existing.has_value() && !failed) {
            RoleWindow choose;
            if (choose.exec() == QDialog::Accepted && choose.helperChosen()) role = kRoleHelper;
        }
        if (role == kRoleHelper) {
            nlohmann::json doc = existing.value_or(nlohmann::json::object());
            bool ready = helperReady(doc);
            if (!ready) {
                HelperSetupWindow setup(service, doc);
                if (setup.exec() == QDialog::Accepted) {
                    applyHelperInputs(doc, setup.inputs());
                    ready = writeConfig(doc);
                } else if (!existing.has_value()) {
                    // The role is kept, so the next start comes back here.
                    doc["role"] = kRoleHelper;
                    writeConfig(doc);
                }
            }
            child.setExtraArguments({"--oscar-helper"});
            HelperTray helper_tray(&child, service, dataDir());
            QObject::connect(&instance, &SingleInstance::messageReceived, &helper_tray,
                             [&helper_tray](const QString&) { helper_tray.announcePresence(); });
            if (ready) child.start();
            else helper_tray.showStatus({{"state", "no_address"}});
            return app.exec();
        }
    }

    TrayShell tray(&child, service);

    QObject::connect(&instance, &SingleInstance::messageReceived,
                     &tray, [&tray](const QString& verb) {
                         if (verb == "settings") tray.showSettings();
                         else                    tray.announcePresence();
                     });

    // ── The gate ───────────────────────────────────────────────────────────
    bool parse_failed = false;
    const auto config = readConfig(&parse_failed);
    const auto gate   = evaluateConfig(config, parse_failed);
    bool bridge_steps = false;   // SDD-073: the Sleep Bridge was chosen

    if (gate.needsSetup()) {
        ConfigModel model;
        if (config.has_value()) model.loadFromDisk(*config);

        ConfiguratorWindow wizard(model, gate, service);
        if (wizard.exec() != QDialog::Accepted) {
            // Declining setup is allowed. The supervisor stays in the tray with
            // the service stopped, and Settings or Start Over can reopen this
            // later -- quitting outright would leave someone with an installed
            // application and no way back to it.
            return app.exec();
        }

        // #94 follow-up: the wizard asks neither; written now, the service
        // never starts on the old fixed id a config without them means.
        if (!writeConfig(withInstallIdentity(wizard.model().current()))) {
            QMessageBox::critical(nullptr, "HmsCpap",
                "Could not save your settings to " + configPath());
            return app.exec();
        }
        bridge_steps = wizard.sleepBridgeChosen();
    }

    // Configured, so run it.
    child.start();

    // SDD-073: the bridge's steps need the service running (they wait on its
    // events), so they open now, beside it.
    if (bridge_steps) tray.openBridgeSetup();

    // The tray warning comes AFTER the service is running, and never blocks.
    //
    // It used to be a modal QMessageBox before the gate, which deadlocked the
    // one case it was written for: a desktop with no status area shows the
    // dialog, modal waits for a click, and the service is never started at all.
    // Headless Linux and GNOME without a StatusNotifier extension both land
    // there -- and on a headless box nobody can even see the dialog to dismiss
    // it. Supervising without an icon is degraded; refusing to supervise is
    // broken.
    if (!tray.available()) {
        qWarning("HmsCpap: this desktop has no system tray, so there is no "
                 "status icon. The service is running regardless.");
    }

    return app.exec();
}
