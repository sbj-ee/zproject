// zproject: the desktop client (SPEC.md §8).
#include <QApplication>
#include <QIcon>
#include <QMessageBox>
#include <QProcess>
#include <QStyleFactory>
#include <QTextStream>
#include <QTimer>

#include <cstring>

#include "app/MainWindow.hpp"
#include "app/SignInDialog.hpp"
#include "app/SingleInstance.hpp"
#include "app/SmokeTest.hpp"
#include "app/UpdateManager.hpp"
#if defined(Q_OS_MACOS)
#include "app/MacUpdate.hpp"
#endif
#include "core/Version.hpp"

int main(int argc, char* argv[]) {
  // --version works without a display (CI, packaging smoke tests).
  bool smoke = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--version") == 0) {
      QTextStream(stdout) << zproject::versionLine(QStringLiteral("zproject")) << '\n';
      return 0;
    }
    if (std::strcmp(argv[i], "--smoke-test") == 0) smoke = true;
  }

  Q_INIT_RESOURCE(zproject_app);
#ifndef Q_OS_MACOS
  // Menus stay in the window on Linux. A global-menu service on the session
  // bus (com.canonical.AppMenu.Registrar, e.g. Fildem or an appmenu applet)
  // otherwise makes Qt export them over D-Bus and hide the in-window bar,
  // and if that service shows nothing the menus are gone (SPEC.md §8.1).
  QApplication::setAttribute(Qt::AA_DontUseNativeMenuBar);
#endif
  QApplication app(argc, argv);
  QApplication::setApplicationName(QStringLiteral("zproject"));
  QApplication::setApplicationVersion(zproject::appVersion());
  QApplication::setOrganizationDomain(QStringLiteral("sbj.ee"));
  // Must match packaging/zproject.desktop. On Wayland, Qt 6.4 uses this as
  // the app_id the shell matches to the .desktop file (dash, overview, task
  // switcher). If it is left empty, Qt builds app_id as the reversed
  // organization domain plus the binary name (ee.sbj.zproject), which does
  // not match, and GNOME shows no icon for the running app.
  QGuiApplication::setDesktopFileName(QStringLiteral("zproject"));
  QApplication::setWindowIcon(QIcon(QStringLiteral(":/icons/zproject-256.png")));

  // The platform palette decides "System" on Qt 6.4; read it before Fusion
  // and our palette replace it.
  zproject::app::MainWindow::Options options = zproject::app::MainWindow::defaultOptions();
  QApplication::setStyle(QStyleFactory::create(QStringLiteral("Fusion")));

  // --smoke-test: the window in a throwaway home, then exit (packaging CI).
  // No single-instance lock: it touches nothing a running app uses.
  if (smoke) {
    QString report;
    const int rc = zproject::app::runSmokeTest(&report);
    QTextStream(rc == 0 ? stdout : stderr) << report << '\n';
    return rc;
  }

  zproject::app::SingleInstance instance(options.paths.cacheDir + QStringLiteral("/zproject.lock"));
  qint64 pid = 0;
  if (!instance.acquire(&pid)) {
    QMessageBox::information(nullptr, QStringLiteral("zproject"),
                             QObject::tr("zproject is already running (process %1).").arg(pid));
    return 1;
  }

#if defined(Q_OS_MACOS)
  // Remove the previous copy kept by an in-place update once the event loop runs.
  QTimer::singleShot(0, &app, [] {
    zproject::app::macupdate::recover(
        zproject::app::macupdate::bundleOf(QCoreApplication::applicationFilePath()), zproject::appVersion());
  });
#endif

  zproject::app::MainWindow window(std::move(options));
  window.show();
  if (window.needsSignIn()) {
    QTimer::singleShot(0, &window, [&window] { window.showSignIn(); });
  }
  const int rc = QApplication::exec();
  // Update → Restart Now: start the newly installed binary once our lock is
  // free (SPEC.md §21). Only the .deb's own path; never a $PATH lookup.
  if (rc == 0 && window.updater()->restartRequested() &&
      QCoreApplication::applicationFilePath() == QLatin1String("/usr/bin/zproject")) {
    instance.release();
    QProcess::startDetached(QStringLiteral("/usr/bin/zproject"), {});
  }
#if defined(Q_OS_MACOS)
  // The updated bundle is started only after this process releases its lock.
  if (rc == 0 && window.updater()->restartRequested() && !window.updater()->macUpdatedBundle().isEmpty()) {
    instance.release();
    QString error;
    if (!window.updater()->relaunchMacUpdate(&error)) {
      QTextStream(stderr) << error << '\n';
    }
  }
#endif
  return rc;
}
