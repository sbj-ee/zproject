#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

namespace zproject::app::macupdate {

inline constexpr const char *kBundleId = "ee.sbj.zproject";

struct Command {
  QString program;
  QStringList arguments;
  int timeoutMs = 60000;
};

struct Output {
  bool ok = false;
  QByteArray out;
  QString error;
};

Command attachCommand(const QString &dmg, const QString &mountpoint);
Command detachCommand(const QString &mountpoint, bool force = false);
Command readInfoCommand(const QString &bundle);
Command copyCommand(const QString &source, const QString &destination);
Command verifySignatureCommand(const QString &bundle);
Command restartCommand(const QString &bundle, const QStringList &arguments = {});

// The enclosing .app, or empty when the executable isn't in an app bundle.
QString bundleOf(const QString &executable);
// Why this bundle can't be replaced in place; empty when it can.
QString whyNot(const QString &bundle);
// Checks Info.plist (converted to JSON). Returns an empty string when valid.
QString checkInfo(const QByteArray &json, const QString &releaseVersion, const QString &currentVersion,
                  const QString &installedVersion, const QString &systemVersion);

struct Control {
  std::mutex mutex;
  std::atomic<bool> canceled{false};
};

// File-system operations return 0 on success or an errno value.
struct FileOps {
  std::function<int(const QString &, const QString &)> exchange;
  std::function<int(const QString &, const QString &)> move;
};

using Runner = std::function<Output(const Command &)>;
Output runCommand(const Command &command);
FileOps defaultFileOps();

struct Request {
  QString dmg; // Private copy of the verified disk image.
  QString sha256;
  QString bundle;
  QString releaseVersion;
  QString currentVersion;
  QString tempRoot;
  QString systemVersion;
};

struct Result {
  bool installed = false;
  bool packageChanged = false; // The package no longer matches its signed checksum.
  QString error;
  QString staging;
};

// Installs a verified disk image and keeps the previous bundle beside the app.
Result install(const Request &request, const Runner &runner = {}, const FileOps &ops = {},
               const std::shared_ptr<Control> &control = {});

enum class Decision { Keep, RemoveBackup, DiscardIncomplete, Restore };

struct BackupState {
  bool installedExists = false;
  bool installedIsNew = false;
  bool installedIsOld = false;
  bool backupExists = false;
  QString runningVersion;
  QString newVersion;
  bool launchFailed = false;
};

Decision decide(const BackupState &state);

struct Recovery {
  bool removed = false;
  bool restored = false;
  bool restoreFailed = false;
  bool pending = false;
  QString error;
};

// Called when zproject starts. A successful launch removes the old copy; a failed
// launch restores it.
Recovery recover(const QString &bundle, const QString &runningVersion, bool launchFailed = false,
                 const FileOps &ops = {});

// Restores the previous bundle if restarting the updated app fails.
bool rollback(const QString &bundle, QString *error = nullptr, const FileOps &ops = {});

} // namespace zproject::app::macupdate
