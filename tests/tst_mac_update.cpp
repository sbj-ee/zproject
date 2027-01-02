#include "app/MacUpdate.hpp"
#include "app/Update.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <cerrno>
#include <cstdio>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

using namespace zproject;
using namespace zproject::app;
using namespace zproject::app::macupdate;

namespace {

bool writeFile(const QString &path, const QByteArray &data) {
  if (!QDir().mkpath(QFileInfo(path).absolutePath()))
    return false;
  QFile f(path);
  if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
    return false;
  return f.write(data) == data.size();
}

QByteArray readFile(const QString &path) {
  QFile f(path);
  return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray info(const QString &version, const QString &id = QLatin1String(kBundleId),
                const QString &minimum = QStringLiteral("14.0")) {
  QJsonObject o;
  o.insert(QStringLiteral("CFBundleIdentifier"), id);
  o.insert(QStringLiteral("CFBundleShortVersionString"), version);
  o.insert(QStringLiteral("CFBundleExecutable"), QStringLiteral("zproject"));
  o.insert(QStringLiteral("LSMinimumSystemVersion"), minimum);
  return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

bool makeApp(const QString &app, const QString &version, const QString &id = QLatin1String(kBundleId)) {
  if (!writeFile(app + "/Contents/Info.plist", info(version, id)))
    return false;
  const QString exe = app + "/Contents/MacOS/zproject";
  if (!writeFile(exe, "#!/bin/sh\nexit 0\n"))
    return false;
  return ::chmod(QFile::encodeName(exe).constData(), 0755) == 0;
}

bool copyTree(const QString &from, const QString &to) {
  if (!QDir().mkpath(to))
    return false;
  const auto entries = QDir(from).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot | QDir::System);
  for (const QFileInfo &e : entries) {
    const QString dest = to + "/" + e.fileName();
    if (e.isSymLink()) {
      if (!QFile::link(e.symLinkTarget(), dest))
        return false;
    } else if (e.isDir()) {
      if (!copyTree(e.filePath(), dest))
        return false;
    } else if (!QFile::copy(e.filePath(), dest)) {
      return false;
    }
  }
  return true;
}

QString versionOf(const QString &app) {
  return QJsonDocument::fromJson(readFile(app + "/Contents/Info.plist"))
      .object()
      .value(QStringLiteral("CFBundleShortVersionString"))
      .toString();
}

int moveFile(const QString &a, const QString &b) {
  return ::rename(QFile::encodeName(a).constData(), QFile::encodeName(b).constData()) == 0 ? 0 : errno;
}

QStringList staging(const QString &apps) {
  QStringList result;
  const auto entries = QDir(apps).entryInfoList({QStringLiteral(".zproject-update-*")},
                                                QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot | QDir::System);
  for (const auto &e : entries)
    result << e.absoluteFilePath();
  return result;
}

struct Fixture {
  QTemporaryDir temp;
  QString root;
  QString apps;
  QString image;
  QString tmp;
  QString installed;
  Request request;
  QList<Command> calls;
  QString failProgram;
  bool failDetach = false;
  bool failForceDetach = false;
  bool privateMount = false;
  bool privateStaging = false;
  bool corruptCopy = false;
  std::shared_ptr<Control> control = std::make_shared<Control>();
  bool cancelOnCopy = false;

  Fixture() {
    root = QFileInfo(temp.path()).canonicalFilePath();
    apps = root + "/Applications folder";
    image = root + "/image";
    tmp = root + "/tmp";
    installed = apps + "/zproject.app";
    QDir().mkpath(tmp);
    if (!makeApp(installed, "0.10.0") || !makeApp(image + "/zproject.app", "0.10.1"))
      qFatal("couldn't create test apps");
    if (!writeFile(root + "/update $(touch unwanted).dmg", "verified disk image"))
      qFatal("couldn't create test image");
    request.dmg = root + "/update $(touch unwanted).dmg";
    request.sha256 = sha256OfFile(request.dmg);
    request.bundle = installed;
    request.releaseVersion = "0.10.1";
    request.currentVersion = "0.10.0";
    request.tempRoot = tmp;
    request.systemVersion = "14.5";
  }

  Runner runner() {
    return [this](const Command &c) {
      calls.append(c);
      Output o;
      const QString program = QFileInfo(c.program).fileName();
      if (program == failProgram) {
        o.error = QStringLiteral("synthetic failure");
        return o;
      }
      o.ok = true;
      if (program == "hdiutil" && c.arguments.value(0) == "attach") {
        const QString mnt = c.arguments.value(c.arguments.indexOf("-mountpoint") + 1);
        struct stat st {};
        privateMount = ::stat(QFile::encodeName(QFileInfo(mnt).absolutePath()).constData(), &st) == 0 &&
                       (st.st_mode & 0777) == 0700;
        o.ok = copyTree(image, mnt);
      } else if (program == "hdiutil" && c.arguments.value(0) == "detach") {
        if (c.arguments.contains("-force") ? failForceDetach : failDetach) {
          o.ok = false;
          o.error = QStringLiteral("synthetic detach failure");
        }
      } else if (program == "plutil") {
        o.out = readFile(c.arguments.last());
        o.ok = !o.out.isEmpty();
      } else if (program == "ditto") {
        const QString dest = c.arguments.value(1);
        struct stat st {};
        privateStaging = ::stat(QFile::encodeName(QFileInfo(dest).absolutePath()).constData(), &st) == 0 &&
                         (st.st_mode & 0777) == 0700;
        o.ok = copyTree(c.arguments.value(0), dest);
        if (corruptCopy)
          writeFile(dest + "/Contents/Info.plist", info("0.10.1", "com.example.other"));
        if (cancelOnCopy)
          control->canceled = true;
      } else if (program != "codesign") {
        o.ok = false;
      }
      return o;
    };
  }

  Result run(const FileOps &ops = {}) { return install(request, runner(), ops, control); }

  int count(const QString &program, const QString &first = QString()) const {
    int n = 0;
    for (const Command &c : calls) {
      if (c.program == "/usr/bin/" + program && (first.isEmpty() || c.arguments.value(0) == first))
        ++n;
    }
    return n;
  }

  bool clean() const {
    return QDir(tmp).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty() &&
           staging(apps).isEmpty();
  }
};

void sameCommand(const Command &c, const QString &program, const QStringList &args) {
  QCOMPARE(c.program, program);
  QCOMPARE(c.arguments, args);
  QVERIFY(c.timeoutMs > 0);
}

} // namespace

class TstMacUpdate : public QObject {
  Q_OBJECT
private slots:
  void commandsUseArgumentLists() {
    const QString dmg = "/tmp/private folder/z; $(echo x).dmg";
    sameCommand(attachCommand(dmg, "/tmp/private folder/mnt"), "/usr/bin/hdiutil",
                {"attach", "-nobrowse", "-readonly", "-noautoopen", "-mountpoint", "/tmp/private folder/mnt", dmg});
    sameCommand(detachCommand("/tmp/m"), "/usr/bin/hdiutil", {"detach", "/tmp/m", "-quiet"});
    sameCommand(detachCommand("/tmp/m", true), "/usr/bin/hdiutil", {"detach", "/tmp/m", "-force", "-quiet"});
    sameCommand(readInfoCommand("/tmp/a/zproject.app"), "/usr/bin/plutil",
                {"-convert", "json", "-o", "-", "/tmp/a/zproject.app/Contents/Info.plist"});
    sameCommand(copyCommand("/tmp/m/zproject.app", "/Applications/.zproject-update-x/zproject.app"), "/usr/bin/ditto",
                {"/tmp/m/zproject.app", "/Applications/.zproject-update-x/zproject.app"});
    sameCommand(verifySignatureCommand("/tmp/a/zproject.app"), "/usr/bin/codesign",
                {"--verify", "--deep", "--strict", "/tmp/a/zproject.app"});
    sameCommand(restartCommand("/Applications/zproject.app"), "/usr/bin/open", {"-n", "/Applications/zproject.app"});
    sameCommand(restartCommand("/Applications/Renamed.app", {QStringLiteral("/tmp/draft.odt")}), "/usr/bin/open",
                {"-n", "/Applications/Renamed.app", "--args", "/tmp/draft.odt"});
    QVERIFY(QDir::isAbsolutePath(copyCommand("a", "b").arguments.first()));
    QVERIFY(copyCommand("-a", "b").arguments.first().startsWith('/'));
  }

  void commandRunnerDoesNotUseShell() {
    const Output o = runCommand({"/bin/echo", {"$(echo expanded); echo second"}, 5000});
    QVERIFY2(o.ok, qPrintable(o.error));
    QCOMPARE(o.out, QByteArray("$(echo expanded); echo second\n"));
    QVERIFY(!runCommand({"/bin/false", {}, 5000}).ok);
    QVERIFY(!runCommand({"/nonexistent/zproject-command", {}, 5000}).ok);
    const Output timeout = runCommand({"/bin/sleep", {"5"}, 100});
    QVERIFY(!timeout.ok);
    QVERIFY(timeout.error.contains("timed out"));
  }

  void bundlePathsAndLocations() {
    QCOMPARE(bundleOf("/Applications/zproject.app/Contents/MacOS/zproject"), QString("/Applications/zproject.app"));
    QCOMPARE(bundleOf("/Applications/My Ledger.app/Contents/MacOS/zproject"), QString("/Applications/My Ledger.app"));
    QVERIFY(bundleOf("/usr/bin/zproject").isEmpty());
    QVERIFY(bundleOf("/x/build/app/zproject").isEmpty());
    QVERIFY(bundleOf("zproject.app/Contents/MacOS/zproject").isEmpty());

    Fixture f;
    QVERIFY(!whyNot(QString()).isEmpty());
    QVERIFY(!whyNot(f.root + "/missing.app").isEmpty());
    QVERIFY2(whyNot(f.installed).isEmpty(), qPrintable(whyNot(f.installed)));

    const QString translocated = f.root + "/AppTranslocation/1234/d/zproject.app";
    QVERIFY(makeApp(translocated, "0.10.0"));
    QVERIFY(whyNot(translocated).contains("temporary copy"));
    f.request.bundle = translocated;
    QVERIFY(!f.run().installed);
    QVERIFY(f.calls.isEmpty());

    QVERIFY(QFile::link(f.installed, f.apps + "/Link.app"));
    QVERIFY(whyNot(f.apps + "/Link.app").contains("link"));
  }

  void readOnlyLocationIsRefused() {
    if (::geteuid() == 0)
      QSKIP("Root can write to read-only directories.");
    Fixture f;
    QCOMPARE(::chmod(QFile::encodeName(f.apps).constData(), 0555), 0);
    const QString why = whyNot(f.installed);
    const Result r = f.run();
    ::chmod(QFile::encodeName(f.apps).constData(), 0755);
    QVERIFY(why.contains("permission"));
    QVERIFY(!r.installed);
    QVERIFY(f.calls.isEmpty());
    QCOMPARE(versionOf(f.installed), QString("0.10.0"));
  }

  void bundleIdentityAndVersionChecks() {
    const QByteArray good = info("0.10.1");
    QVERIFY(checkInfo(good, "0.10.1", "0.10.0", "0.10.0", "14.0").isEmpty());
    QVERIFY(checkInfo(good, "v0.10.1", "0.9.5", "0.10.0", "15.0").isEmpty());
    QVERIFY(!checkInfo(info("0.10.1", "com.example.other"), "0.10.1", "0.10.0", "0.10.0", "14.0").isEmpty());
    QVERIFY(!checkInfo(info("0.10.1", ""), "0.10.1", "0.10.0", "0.10.0", "14.0").isEmpty());
    QVERIFY(checkInfo(info("0.11.0"), "0.10.1", "0.10.0", "0.10.0", "14.0").contains("0.11.0"));
    QVERIFY(!checkInfo(info("0.10.0"), "0.10.0", "0.10.0", "0.10.0", "14.0").isEmpty());
    QVERIFY(!checkInfo(info("0.9.9"), "0.9.9", "0.10.0", "0.9.8", "14.0").isEmpty());
    QVERIFY(!checkInfo(good, "0.10.1", "0.10.0", "0.11.0", "14.0").isEmpty());
    QVERIFY(!checkInfo(good, "0.10.1", "invalid", "0.10.0", "14.0").isEmpty());
    QVERIFY(!checkInfo(good, "0.10.1", "0.10.0", "invalid", "14.0").isEmpty());
    QVERIFY(!checkInfo(info("garbage"), "0.10.1", "0.10.0", "0.10.0", "14.0").isEmpty());
    QVERIFY(!checkInfo(info("0.10.1-rc.1"), "0.10.1-rc.1", "0.10.1", "0.10.1", "14.0").isEmpty());
    QVERIFY(checkInfo(good, "0.10.1", "0.10.0", "0.10.0", "13.6").contains("macOS 14.0"));
    QVERIFY(!checkInfo("garbage", "0.10.1", "0.10.0", "0.10.0", "14.0").isEmpty());
    QVERIFY(!checkInfo("[]", "0.10.1", "0.10.0", "0.10.0", "14.0").isEmpty());
  }

  void rollbackDecisions() {
    BackupState s;
    s.installedExists = true;
    s.installedIsNew = true;
    s.backupExists = true;
    s.runningVersion = "0.10.0";
    s.newVersion = "0.10.1";
    QCOMPARE(decide(s), Decision::Keep);
    s.launchFailed = true;
    QCOMPARE(decide(s), Decision::Restore);
    s.launchFailed = false;
    s.runningVersion = "0.10.1";
    QCOMPARE(decide(s), Decision::RemoveBackup);
    s.runningVersion = "0.10.2";
    QCOMPARE(decide(s), Decision::RemoveBackup);
    s.runningVersion = "invalid";
    QCOMPARE(decide(s), Decision::Keep);

    BackupState incomplete;
    incomplete.installedExists = true;
    incomplete.installedIsOld = true;
    incomplete.runningVersion = "0.10.0";
    incomplete.newVersion = "0.10.1";
    QCOMPARE(decide(incomplete), Decision::DiscardIncomplete);
    incomplete.launchFailed = true;
    QCOMPARE(decide(incomplete), Decision::DiscardIncomplete);

    BackupState missing;
    missing.backupExists = true;
    QCOMPARE(decide(missing), Decision::Restore);
    missing.backupExists = false;
    QCOMPARE(decide(missing), Decision::Keep);

    // A copy the user installed manually is never replaced by a rollback.
    BackupState manual;
    manual.installedExists = true;
    manual.backupExists = true;
    manual.launchFailed = true;
    manual.runningVersion = "0.10.1";
    manual.newVersion = "0.10.1";
    QCOMPARE(decide(manual), Decision::Keep);
  }

  void installsAndKeepsBackupUntilLaunch_data() {
    QTest::addColumn<bool>("atomic");
    QTest::newRow("atomic exchange") << true;
    QTest::newRow("two renames") << false;
  }

  void installsAndKeepsBackupUntilLaunch() {
    QFETCH(bool, atomic);
    Fixture f;
    FileOps ops;
    ops.exchange = [atomic](const QString &a, const QString &b) {
      if (!atomic)
        return ENOTSUP;
      const QString tmp = a + ".exchange";
      int code = moveFile(a, tmp);
      if (code == 0)
        code = moveFile(b, a);
      if (code == 0)
        code = moveFile(tmp, b);
      return code;
    };
    const QString link = f.image + "/zproject.app/Contents/link";
    QVERIFY(QFile::link(f.image + "/zproject.app/Contents/Info.plist", link));
    const Result r = f.run(ops);
    QVERIFY2(r.installed, qPrintable(r.error));
    QCOMPARE(versionOf(f.installed), QString("0.10.1"));
    QVERIFY(f.privateMount);
    QVERIFY(f.privateStaging);
    QCOMPARE(QFileInfo(r.staging).absolutePath(), f.apps);
    QCOMPARE(f.count("hdiutil", "detach"), 1);
    QCOMPARE(f.count("codesign"), 1);
    QVERIFY(QFileInfo(f.installed + "/Contents/link").isSymLink());
    QVERIFY(QDir(f.tmp).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());

    const QString backup = r.staging + (atomic ? "/zproject.app" : "/old.app");
    QCOMPARE(versionOf(backup), QString("0.10.0"));

    const Recovery old = recover(f.installed, "0.10.0");
    QVERIFY(old.pending);
    QVERIFY(QFileInfo::exists(backup));

    // Don't replace an app again while its previous update is unconfirmed.
    f.request.currentVersion = "0.10.0";
    QVERIFY(!f.run(ops).installed);
    QVERIFY(QFileInfo::exists(backup));

    // Another app in the same folder doesn't remove this app's backup.
    const QString other = f.apps + "/Other.app";
    QVERIFY(makeApp(other, "0.10.1"));
    QVERIFY(!recover(other, "0.10.1").removed);
    QVERIFY(QFileInfo::exists(backup));

    const Recovery launched = recover(f.installed, "0.10.1");
    QVERIFY(launched.removed);
    QVERIFY(f.clean());
    QCOMPARE(versionOf(f.installed), QString("0.10.1"));
  }

  void failedLaunchRestoresPreviousApp_data() { installsAndKeepsBackupUntilLaunch_data(); }

  void failedLaunchRestoresPreviousApp() {
    QFETCH(bool, atomic);
    Fixture f;
    FileOps ops;
    if (atomic) {
      ops.exchange = [](const QString &a, const QString &b) {
        const QString tmp = a + ".exchange";
        int code = moveFile(a, tmp);
        if (code == 0)
          code = moveFile(b, a);
        if (code == 0)
          code = moveFile(tmp, b);
        return code;
      };
    }
    if (!atomic)
      ops.exchange = [](const QString &, const QString &) { return ENOTSUP; };
    const Result r = f.run(ops);
    QVERIFY2(r.installed, qPrintable(r.error));
    QString error;
    QVERIFY2(rollback(f.installed, &error, ops), qPrintable(error));
    QCOMPARE(versionOf(f.installed), QString("0.10.0"));
    QVERIFY(f.clean());

    const Result again = f.run(ops);
    QVERIFY2(again.installed, qPrintable(again.error));
    const Recovery recovery = recover(f.installed, "0.10.1", true, ops);
    QVERIFY(recovery.restored);
    QCOMPARE(versionOf(f.installed), QString("0.10.0"));
    QVERIFY(f.clean());
  }

  void errorsKeepInstalledApp_data() {
    QTest::addColumn<QString>("failure");
    for (const char *name : {"attach", "missing", "symlink", "identifier", "older", "same", "different",
                             "executable", "copy", "corrupt-copy", "codesign", "detach", "swap", "move-aside",
                             "move-into", "cancel", "installed-identifier"})
      QTest::newRow(name) << QString::fromLatin1(name);
  }

  void errorsKeepInstalledApp() {
    QFETCH(QString, failure);
    Fixture f;
    FileOps ops;
    const QString source = f.image + "/zproject.app";
    if (failure == "attach")
      f.failProgram = "hdiutil";
    else if (failure == "missing")
      QVERIFY(QDir(source).removeRecursively());
    else if (failure == "symlink") {
      QVERIFY(QDir().rename(source, f.root + "/real.app"));
      QVERIFY(QFile::link(f.root + "/real.app", source));
    } else if (failure == "identifier")
      QVERIFY(writeFile(source + "/Contents/Info.plist", info("0.10.1", "com.example.other")));
    else if (failure == "older")
      QVERIFY(writeFile(source + "/Contents/Info.plist", info("0.9.0")));
    else if (failure == "same")
      QVERIFY(writeFile(source + "/Contents/Info.plist", info("0.10.0")));
    else if (failure == "different")
      QVERIFY(writeFile(source + "/Contents/Info.plist", info("0.12.0")));
    else if (failure == "executable")
      QVERIFY(QFile::remove(source + "/Contents/MacOS/zproject"));
    else if (failure == "copy")
      f.failProgram = "ditto";
    else if (failure == "corrupt-copy")
      f.corruptCopy = true;
    else if (failure == "codesign")
      f.failProgram = "codesign";
    else if (failure == "detach") {
      f.failDetach = true;
      f.failForceDetach = true;
    } else if (failure == "swap") {
      ops.exchange = [](const QString &, const QString &) { return EACCES; };
    } else if (failure == "move-aside") {
      ops.move = [&f](const QString &a, const QString &b) { return a == f.installed ? EACCES : moveFile(a, b); };
    } else if (failure == "move-into") {
      ops.move = [&f](const QString &a, const QString &b) {
        return b == f.installed && a.endsWith("/zproject.app") && !a.endsWith("/old.app") ? EACCES : moveFile(a, b);
      };
    } else if (failure == "cancel")
      f.cancelOnCopy = true;
    else if (failure == "installed-identifier")
      QVERIFY(writeFile(f.installed + "/Contents/Info.plist", info("0.10.0", "com.example.other")));

    if (failure == "move-aside" || failure == "move-into") {
      // Exercise the fallback used by file systems without atomic exchange.
      ops.exchange = [](const QString &, const QString &) { return ENOTSUP; };
    }
    const Result r = f.run(ops);
    QVERIFY(!r.installed);
    QVERIFY(!r.error.isEmpty());
    QCOMPARE(versionOf(f.installed), QString("0.10.0"));
    if (failure == "detach") {
      QCOMPARE(f.count("hdiutil", "detach"), 2);
      QVERIFY(staging(f.apps).isEmpty());
      // Keep the mount folder when the image couldn't be detached.
      QCOMPARE(QDir(f.tmp).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
    } else {
      QVERIFY(f.clean());
      QCOMPARE(f.count("hdiutil", "detach"), f.count("hdiutil", "attach") - (failure == "attach" ? 1 : 0));
    }
  }

  void failedRollbackOfSwapPreservesPreviousApp() {
    Fixture f;
    FileOps ops;
    // Force the two-rename fallback on every platform.
    ops.exchange = [](const QString &, const QString &) { return ENOTSUP; };
    ops.move = [&f](const QString &a, const QString &b) { return b == f.installed ? EACCES : moveFile(a, b); };
    const Result r = f.run(ops);
    QVERIFY(!r.installed);
    const QStringList left = staging(f.apps);
    QCOMPARE(left.size(), 1);
    QCOMPARE(versionOf(left.first() + "/old.app"), QString("0.10.0"));
    QVERIFY(r.error.contains(left.first() + "/old.app"));
    const Recovery recovery = recover(f.installed, "0.10.0");
    QVERIFY(recovery.restored);
    QCOMPARE(versionOf(f.installed), QString("0.10.0"));
    QVERIFY(f.clean());
  }

  void detachRetriesWithForce() {
    Fixture f;
    f.failDetach = true;
    const Result r = f.run();
    QVERIFY2(r.installed, qPrintable(r.error));
    QCOMPARE(f.count("hdiutil", "detach"), 2);
    QVERIFY(QDir(f.tmp).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
  }

  void changedPackageIsNeverMounted() {
    Fixture f;
    QVERIFY(writeFile(f.request.dmg, "changed"));
    const Result r = f.run();
    QVERIFY(!r.installed);
    QVERIFY(r.packageChanged);
    QCOMPARE(f.count("hdiutil"), 0);
    QVERIFY(f.clean());
  }

  void recoveryDoesNotFollowSymlinks() {
    Fixture f;
    const QString outside = f.root + "/outside";
    QVERIFY(makeApp(outside + "/zproject.app", "0.1.0"));
    QVERIFY(QFile::link(outside, f.apps + "/.zproject-update-link"));
    recover(f.installed, "0.10.1");
    QVERIFY(QFileInfo::exists(outside + "/zproject.app"));
    QVERIFY(QFileInfo(f.apps + "/.zproject-update-link").isSymLink());
  }

#ifdef Q_OS_MACOS
  void realDiskImageOnMacOS() {
    Fixture f;
    auto sign = [](const QString &app) {
      QProcess p;
      p.start("/usr/bin/plutil", {"-convert", "xml1", app + "/Contents/Info.plist"});
      if (!p.waitForFinished(30000) || p.exitCode() != 0)
        return false;
      p.start("/usr/bin/codesign", {"--force", "--sign", "-", app});
      return p.waitForFinished(30000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
    };
    QVERIFY(sign(f.installed));
    QVERIFY(sign(f.image + "/zproject.app"));
    const QString dmg = f.root + "/real.dmg";
    QCOMPARE(QProcess::execute("/usr/bin/hdiutil",
                               {"create", "-quiet", "-ov", "-fs", "HFS+", "-srcfolder", f.image, dmg}),
             0);
    f.request.dmg = dmg;
    f.request.sha256 = sha256OfFile(dmg);
    f.request.systemVersion.clear();
    const Result r = install(f.request);
    QVERIFY2(r.installed, qPrintable(r.error));
    QVERIFY(readFile(f.installed + "/Contents/Info.plist").contains("0.10.1"));
    QCOMPARE(staging(f.apps).size(), 1);
    QVERIFY(QDir(f.tmp).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
    QVERIFY(rollback(f.installed));
    QVERIFY(readFile(f.installed + "/Contents/Info.plist").contains("0.10.0"));
    QVERIFY(f.clean());
    const Result again = install(f.request);
    QVERIFY2(again.installed, qPrintable(again.error));
    QVERIFY(recover(f.installed, "0.10.1").removed);
    QVERIFY(f.clean());
  }
#endif
};

QTEST_GUILESS_MAIN(TstMacUpdate)
#include "tst_mac_update.moc"
