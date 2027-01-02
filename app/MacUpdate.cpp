#include "app/MacUpdate.hpp"

#include "app/Update.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QVersionNumber>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/stdio.h>
#endif

namespace zproject::app::macupdate {
namespace {

const QString kApp = QStringLiteral("zproject.app");
const QString kPrefix = QStringLiteral(".zproject-update-");

QByteArray native(const QString &p) { return QFile::encodeName(p); }
QString absolute(const QString &p) { return QDir::cleanPath(QFileInfo(p).absoluteFilePath()); }
QString join(const QString &a, const QString &b) { return QDir(a).filePath(b); }
QString errorText(int code) { return QString::fromLocal8Bit(std::strerror(code)); }

bool exists(const QString &p) {
  struct stat st {};
  return ::lstat(native(p).constData(), &st) == 0;
}

bool realDir(const QString &p) {
  struct stat st {};
  return ::lstat(native(p).constData(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool privateDir(const QString &p) {
  struct stat st {};
  return ::lstat(native(p).constData(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() &&
         (st.st_mode & 077) == 0;
}

bool makePrivate(const QTemporaryDir &dir) {
  return dir.isValid() && ::chmod(native(dir.path()).constData(), 0700) == 0;
}

bool mounted(const QString &mountpoint) {
  struct stat a {};
  struct stat b {};
  const QString parent = QFileInfo(mountpoint).absolutePath();
  if (::lstat(native(mountpoint).constData(), &a) != 0 || ::lstat(native(parent).constData(), &b) != 0)
    return false;
  return a.st_dev != b.st_dev;
}

QString identity(const QString &p) {
  struct stat st {};
  if (::lstat(native(p).constData(), &st) != 0 || !S_ISDIR(st.st_mode))
    return {};
  return QString::number(static_cast<qulonglong>(st.st_dev)) + QLatin1Char(':') +
         QString::number(static_cast<qulonglong>(st.st_ino));
}

QString failure(const Command &c, const Output &o) {
  const QString detail = o.error.trimmed().isEmpty() ? QString::fromLocal8Bit(o.out).trimmed() : o.error.trimmed();
  return QStringLiteral("%1 failed: %2")
      .arg(QFileInfo(c.program).fileName(), detail.isEmpty() ? QStringLiteral("no details") : detail.right(400));
}

// Serializes updates and cleanup for applications in the same folder.
class FolderLock {
public:
  explicit FolderLock(const QString &folder) {
    m_fd = ::open(native(folder).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (m_fd < 0)
      return;
    if (::flock(m_fd, LOCK_EX | LOCK_NB) != 0) {
      const int code = errno;
      if (code == EWOULDBLOCK || code == EAGAIN) {
        m_busy = true;
      }
      // Some file systems don't support advisory locks; the update itself
      // still uses unique private directories.
    }
  }
  ~FolderLock() {
    if (m_fd >= 0) {
      ::flock(m_fd, LOCK_UN);
      ::close(m_fd);
    }
  }
  FolderLock(const FolderLock &) = delete;
  FolderLock &operator=(const FolderLock &) = delete;
  bool busy() const { return m_busy; }

private:
  int m_fd = -1;
  bool m_busy = false;
};

QFileInfoList stagingDirs(const QString &bundle) {
  const QDir parent(QFileInfo(bundle).absolutePath());
  return parent.entryInfoList({kPrefix + QLatin1Char('*')},
                              QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks);
}

QString metadataPath(const QString &staging) { return join(staging, QStringLiteral("update.json")); }

QJsonObject readMetadata(const QString &staging) {
  if (!privateDir(staging))
    return {};
  const QString path = metadataPath(staging);
  const int fd = ::open(native(path).constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return {};
  QFile f;
  if (!f.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
    ::close(fd);
    return {};
  }
  return QJsonDocument::fromJson(f.read(65536)).object();
}

bool writeMetadata(const QString &staging, const QJsonObject &o) {
  QSaveFile f(metadataPath(staging));
  if (!f.open(QIODevice::WriteOnly))
    return false;
  const QByteArray data = QJsonDocument(o).toJson(QJsonDocument::Compact);
  return f.write(data) == data.size() && f.commit();
}

FileOps resolved(const FileOps &ops) {
  FileOps out = defaultFileOps();
  if (ops.exchange)
    out.exchange = ops.exchange;
  if (ops.move)
    out.move = ops.move;
  return out;
}

QString backupPath(const QString &staging, const QJsonObject &meta) {
  const QString oldId = meta.value(QStringLiteral("oldIdentity")).toString();
  if (oldId.isEmpty())
    return {};
  for (const QString &name : {kApp, QStringLiteral("old.app")}) {
    const QString p = join(staging, name);
    if (identity(p) == oldId)
      return p;
  }
  return {};
}

BackupState stateOf(const QString &bundle, const QString &staging, const QJsonObject &meta,
                    const QString &runningVersion, bool launchFailed) {
  BackupState s;
  s.installedExists = exists(bundle);
  const QString id = identity(bundle);
  const QString oldId = meta.value(QStringLiteral("oldIdentity")).toString();
  const QString newId = meta.value(QStringLiteral("newIdentity")).toString();
  s.installedIsNew = !id.isEmpty() && id == newId;
  s.installedIsOld = !id.isEmpty() && id == oldId;
  s.backupExists = !backupPath(staging, meta).isEmpty();
  s.runningVersion = runningVersion;
  s.newVersion = meta.value(QStringLiteral("newVersion")).toString();
  s.launchFailed = launchFailed;
  return s;
}

bool restore(const QString &bundle, const QString &staging, const QJsonObject &meta, const FileOps &ops,
             QString *error) {
  const QString backup = backupPath(staging, meta);
  auto fail = [error, &backup](const QString &why) {
    if (error)
      *error = backup.isEmpty() ? why : QStringLiteral("%1 The previous copy is at %2.").arg(why, backup);
    return false;
  };
  if (backup.isEmpty())
    return fail(QStringLiteral("The previous copy of zproject couldn't be found."));
  if (!exists(bundle)) {
    const int code = ops.move(backup, bundle);
    if (code != 0)
      return fail(QStringLiteral("Couldn't restore the previous zproject: %1.").arg(errorText(code)));
  } else {
    const int code = ops.exchange(backup, bundle);
    if (code != 0) {
      if (code != ENOTSUP && code != EINVAL
#ifdef EOPNOTSUPP
          && code != EOPNOTSUPP
#endif
      )
        return fail(QStringLiteral("Couldn't restore the previous zproject: %1.").arg(errorText(code)));
      const QString failed = join(staging, QStringLiteral("failed.app"));
      if (exists(failed))
        return fail(QStringLiteral("Couldn't restore the previous zproject."));
      const int aside = ops.move(bundle, failed);
      if (aside != 0)
        return fail(QStringLiteral("Couldn't restore the previous zproject: %1.").arg(errorText(aside)));
      const int back = ops.move(backup, bundle);
      if (back != 0) {
        ops.move(failed, bundle);
        return fail(QStringLiteral("Couldn't restore the previous zproject: %1.").arg(errorText(back)));
      }
    }
  }
  QDir(staging).removeRecursively();
  return true;
}

bool unsupported(int code) {
  if (code == ENOTSUP || code == EINVAL)
    return true;
#ifdef EOPNOTSUPP
  if (code == EOPNOTSUPP)
    return true;
#endif
  return false;
}

QString executableProblem(const QString &bundle, const QByteArray &json) {
  const QJsonObject o = QJsonDocument::fromJson(json).object();
  if (o.value(QStringLiteral("CFBundleExecutable")).toString() != QLatin1String("zproject"))
    return QStringLiteral("The disk image doesn't contain zproject.");
  const QFileInfo exe(join(bundle, QStringLiteral("Contents/MacOS/zproject")));
  if (exe.isSymLink() || !exe.isFile() || !exe.isExecutable())
    return QStringLiteral("The disk image's zproject.app has no executable program.");
  return {};
}

QString readInfo(const Runner &runner, const QString &bundle, QByteArray *json) {
  const QFileInfo plist(join(bundle, QStringLiteral("Contents/Info.plist")));
  if (!realDir(bundle) || !realDir(join(bundle, QStringLiteral("Contents"))) || plist.isSymLink() ||
      !plist.isFile())
    return QStringLiteral("Couldn't read the information for %1.").arg(bundle);
  const Command c = readInfoCommand(bundle);
  const Output o = runner(c);
  if (!o.ok)
    return failure(c, o);
  *json = o.out;
  return {};
}

Recovery recoverLocked(const QString &bundle, const QString &runningVersion, bool launchFailed,
                       const FileOps &ops) {
  Recovery result;
  if (bundle.isEmpty())
    return result;
  for (const QFileInfo &entry : stagingDirs(bundle)) {
    const QString staging = entry.absoluteFilePath();
    if (!privateDir(staging))
      continue;
    const QJsonObject meta = readMetadata(staging);
    if (meta.isEmpty()) {
      // An interrupted update that never got as far as replacing the app.
      if (!exists(metadataPath(staging)) &&
          entry.lastModified().secsTo(QDateTime::currentDateTime()) > 24LL * 60 * 60) {
        if (QDir(staging).removeRecursively())
          result.removed = true;
      }
      continue;
    }
    if (meta.value(QStringLiteral("bundle")).toString() != bundle)
      continue;
    const BackupState state = stateOf(bundle, staging, meta, runningVersion, launchFailed);
    switch (decide(state)) {
    case Decision::Keep:
      result.pending = true;
      break;
    case Decision::RemoveBackup:
    case Decision::DiscardIncomplete:
      if (QDir(staging).removeRecursively()) {
        result.removed = true;
      } else {
        result.pending = true;
      }
      break;
    case Decision::Restore:
      if (restore(bundle, staging, meta, ops, &result.error)) {
        result.restored = true;
      } else {
        result.restoreFailed = true;
        result.pending = true;
      }
      break;
    }
  }
  return result;
}

} // namespace

Command attachCommand(const QString &dmg, const QString &mountpoint) {
  return {QStringLiteral("/usr/bin/hdiutil"),
          {QStringLiteral("attach"), QStringLiteral("-nobrowse"), QStringLiteral("-readonly"),
           QStringLiteral("-noautoopen"), QStringLiteral("-mountpoint"), absolute(mountpoint), absolute(dmg)},
          120000};
}

Command detachCommand(const QString &mountpoint, bool force) {
  QStringList args{QStringLiteral("detach"), absolute(mountpoint)};
  if (force)
    args << QStringLiteral("-force");
  args << QStringLiteral("-quiet");
  return {QStringLiteral("/usr/bin/hdiutil"), args, 60000};
}

Command readInfoCommand(const QString &bundle) {
  return {QStringLiteral("/usr/bin/plutil"),
          {QStringLiteral("-convert"), QStringLiteral("json"), QStringLiteral("-o"), QStringLiteral("-"),
           join(absolute(bundle), QStringLiteral("Contents/Info.plist"))},
          30000};
}

Command copyCommand(const QString &source, const QString &destination) {
  // ditto preserves symlinks, permissions, extended attributes and code signatures.
  return {QStringLiteral("/usr/bin/ditto"), {absolute(source), absolute(destination)}, 300000};
}

Command verifySignatureCommand(const QString &bundle) {
  return {QStringLiteral("/usr/bin/codesign"),
          {QStringLiteral("--verify"), QStringLiteral("--deep"), QStringLiteral("--strict"), absolute(bundle)},
          120000};
}

Command restartCommand(const QString &bundle, const QStringList &arguments) {
  QStringList args{QStringLiteral("-n"), absolute(bundle)};
  if (!arguments.isEmpty()) {
    args << QStringLiteral("--args");
    for (const QString &argument : arguments)
      args << argument;
  }
  return {QStringLiteral("/usr/bin/open"), args, 60000};
}

QString bundleOf(const QString &executable) {
  if (executable.isEmpty() || !QDir::isAbsolutePath(executable))
    return {};
  const QString dir = QFileInfo(QDir::cleanPath(executable)).path();
  const QString inside = QStringLiteral("/Contents/MacOS");
  if (!dir.endsWith(QStringLiteral(".app") + inside))
    return {};
  const QString bundle = dir.left(dir.size() - inside.size());
  if (QFileInfo(bundle).fileName() == QLatin1String(".app"))
    return {};
  return bundle;
}

QString whyNot(const QString &bundle) {
  if (bundle.isEmpty() || !QFileInfo(bundle).isDir())
    return QStringLiteral("This zproject is not running from an app bundle.");
  const QFileInfo info(bundle);
  const QString resolvedPath = info.canonicalFilePath();
  for (const QString &p : {QDir::cleanPath(bundle), resolvedPath}) {
    if (p.contains(QStringLiteral("/AppTranslocation/")) || p.startsWith(QStringLiteral("/Volumes/")))
      return QStringLiteral("zproject is running from a disk image or a temporary copy. Drag it to Applications "
                            "first.");
  }
  if (info.isSymLink())
    return QStringLiteral("%1 is a link to another place.").arg(bundle);
  const QString parent = info.absolutePath();
  if (!info.isWritable() || !QFileInfo(parent).isWritable() ||
      ::access(native(parent).constData(), W_OK | X_OK) != 0)
    return QStringLiteral("You don't have permission to change %1.").arg(bundle);
  return {};
}

QString checkInfo(const QByteArray &json, const QString &releaseVersion, const QString &currentVersion,
                  const QString &installedVersion, const QString &systemVersion) {
  QJsonParseError parse {};
  const QJsonDocument doc = QJsonDocument::fromJson(json, &parse);
  if (parse.error != QJsonParseError::NoError || !doc.isObject())
    return QStringLiteral("The disk image's app information couldn't be read.");
  const QJsonObject o = doc.object();
  if (o.value(QStringLiteral("CFBundleIdentifier")).toString() != QLatin1String(kBundleId))
    return QStringLiteral("The disk image doesn't contain zproject.");
  const QString found = o.value(QStringLiteral("CFBundleShortVersionString")).toString();
  const SemVer candidate = SemVer::parse(found);
  const SemVer release = SemVer::parse(releaseVersion);
  if (!candidate.valid || !release.valid)
    return QStringLiteral("The update's version number couldn't be read.");
  if (found != release.toString())
    return QStringLiteral("The disk image contains zproject %1, not %2.").arg(found, releaseVersion);
  if (!isNewerVersion(found, currentVersion) || !isNewerVersion(found, installedVersion))
    return QStringLiteral("zproject %1 is not newer than the installed version.").arg(found);
  const QString min = o.value(QStringLiteral("LSMinimumSystemVersion")).toString();
  if (!min.isEmpty()) {
    const QVersionNumber minimum = QVersionNumber::fromString(min);
    const QVersionNumber system = QVersionNumber::fromString(systemVersion);
    if (minimum.isNull() || system.isNull() || QVersionNumber::compare(minimum, system) > 0)
      return QStringLiteral("zproject %1 needs macOS %2 or later.").arg(found, min);
  }
  return {};
}

Output runCommand(const Command &command) {
  QProcess p;
  p.setWorkingDirectory(QDir::tempPath());
  p.start(command.program, command.arguments); // argv list, no shell
  p.closeWriteChannel();
  Output out;
  if (p.state() != QProcess::NotRunning || p.error() == QProcess::UnknownError) {
    if (!p.waitForFinished(command.timeoutMs) && p.state() != QProcess::NotRunning) {
      p.kill();
      p.waitForFinished(5000);
      out.error = QStringLiteral("%1 timed out").arg(QFileInfo(command.program).fileName());
      return out;
    }
  }
  out.out = p.readAllStandardOutput();
  out.error = QString::fromLocal8Bit(p.readAllStandardError()).trimmed();
  if (p.error() == QProcess::FailedToStart) {
    out.error = p.errorString();
    return out;
  }
  out.ok = p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
  return out;
}

FileOps defaultFileOps() {
  FileOps ops;
  ops.exchange = [](const QString &a, const QString &b) {
#ifdef __APPLE__
    if (::renamex_np(native(a).constData(), native(b).constData(), RENAME_SWAP) == 0)
      return 0;
    return errno;
#else
    Q_UNUSED(a);
    Q_UNUSED(b);
    return ENOTSUP;
#endif
  };
  ops.move = [](const QString &a, const QString &b) {
    if (exists(b))
      return EEXIST;
    if (::rename(native(a).constData(), native(b).constData()) == 0)
      return 0;
    return errno;
  };
  return ops;
}

Decision decide(const BackupState &s) {
  if (!s.installedExists)
    return s.backupExists ? Decision::Restore : Decision::Keep;
  if (s.installedIsOld)
    return Decision::DiscardIncomplete;
  if (s.installedIsNew && s.launchFailed)
    return s.backupExists ? Decision::Restore : Decision::Keep;
  const SemVer running = SemVer::parse(s.runningVersion);
  const SemVer updated = SemVer::parse(s.newVersion);
  if (!s.launchFailed && running.valid && updated.valid && SemVer::compare(running, updated) >= 0)
    return Decision::RemoveBackup;
  return Decision::Keep;
}

Result install(const Request &request, const Runner &customRunner, const FileOps &customOps,
               const std::shared_ptr<Control> &customControl) {
  Result result;
  const Runner runner = customRunner ? customRunner : Runner(runCommand);
  const FileOps ops = resolved(customOps);
  const auto control = customControl ? customControl : std::make_shared<Control>();
  auto fail = [&result](const QString &why) {
    result.error = why;
    return result;
  };

  const QString bundle = request.bundle.isEmpty() ? QString() : QDir::cleanPath(request.bundle);
  if (const QString why = whyNot(bundle); !why.isEmpty())
    return fail(why);

  FolderLock lock(QFileInfo(bundle).absolutePath());
  if (lock.busy())
    return fail(QStringLiteral("Another zproject update is in progress."));

  const Recovery previous = recoverLocked(bundle, request.currentVersion, false, ops);
  if (previous.pending || lock.busy())
    return fail(QStringLiteral("A previous zproject update hasn't finished. Restart zproject before updating again."));

  if (request.sha256.isEmpty() || sha256OfFile(request.dmg) != request.sha256) {
    result.packageChanged = true;
    return fail(QStringLiteral("The update package no longer matches its signed SHA256 checksum."));
  }

  QByteArray installedJson;
  if (const QString why = readInfo(runner, bundle, &installedJson); !why.isEmpty())
    return fail(why);
  const QJsonObject installedInfo = QJsonDocument::fromJson(installedJson).object();
  if (installedInfo.value(QStringLiteral("CFBundleIdentifier")).toString() != QLatin1String(kBundleId))
    return fail(QStringLiteral("%1 is not an installed copy of zproject.").arg(bundle));
  const QString installedVersion = installedInfo.value(QStringLiteral("CFBundleShortVersionString")).toString();
  const QString oldId = identity(bundle);

  const QString tempRoot = request.tempRoot.isEmpty() ? QDir::tempPath() : request.tempRoot;
  // Don't use the zproject-update-* name: general startup cleanup must never
  // remove a directory that still has a disk image mounted in it.
  QTemporaryDir work(join(tempRoot, QStringLiteral("zproject-mount-XXXXXX")));
  if (!makePrivate(work))
    return fail(QStringLiteral("Couldn't create a private folder for the disk image."));
  const QString mountpoint = work.filePath(QStringLiteral("mnt"));
  if (!QDir().mkdir(mountpoint))
    return fail(QStringLiteral("Couldn't create a folder to mount the disk image."));

  QTemporaryDir staging(join(QFileInfo(bundle).absolutePath(), kPrefix + QStringLiteral("XXXXXX")));
  if (!makePrivate(staging))
    return fail(QStringLiteral("Couldn't create a folder next to %1.").arg(bundle));
  const QString staged = staging.filePath(kApp);
  const QString source = join(mountpoint, kApp);

  bool attached = false;
  QString detachError;
  auto detach = [&] {
    if (!attached)
      return;
    const Command normal = detachCommand(mountpoint, false);
    if (!runner(normal).ok) {
      const Command forced = detachCommand(mountpoint, true);
      const Output o = runner(forced);
      if (!o.ok) {
        // Never recursively delete a directory while the image is still mounted.
        work.setAutoRemove(false);
        detachError = failure(forced, o);
      }
    }
    attached = false;
  };
  const auto detachGuard = qScopeGuard(detach);

  if (control->canceled.load())
    return fail(QStringLiteral("The update was canceled."));
  const Command attach = attachCommand(request.dmg, mountpoint);
  const Output attachedResult = runner(attach);
  if (!attachedResult.ok) {
    // A timed-out attach may still have mounted the image.
    attached = mounted(mountpoint);
    return fail(failure(attach, attachedResult));
  }
  attached = true;

  auto prepare = [&]() -> QString {
    if (!realDir(source))
      return QStringLiteral("The disk image doesn't contain zproject.");
    QByteArray json;
    QString why = readInfo(runner, source, &json);
    if (!why.isEmpty())
      return why;
    const QString system = request.systemVersion.isEmpty() ? QSysInfo::productVersion() : request.systemVersion;
    why = checkInfo(json, request.releaseVersion, request.currentVersion, installedVersion, system);
    if (!why.isEmpty())
      return why;
    why = executableProblem(source, json);
    if (!why.isEmpty())
      return why;
    if (control->canceled.load())
      return QStringLiteral("The update was canceled.");
    const Command copy = copyCommand(source, staged);
    const Output copied = runner(copy);
    if (!copied.ok)
      return failure(copy, copied);
    // From here on only the copy counts: it is what gets installed.
    json.clear();
    why = readInfo(runner, staged, &json);
    if (!why.isEmpty())
      return why;
    why = checkInfo(json, request.releaseVersion, request.currentVersion, installedVersion, system);
    if (!why.isEmpty())
      return why;
    why = executableProblem(staged, json);
    if (!why.isEmpty())
      return why;
    const Command verify = verifySignatureCommand(staged);
    const Output verified = runner(verify);
    if (!verified.ok)
      return failure(verify, verified);
    return {};
  };
  const QString problem = prepare();
  detach();
  if (!problem.isEmpty())
    return fail(problem);
  if (!detachError.isEmpty())
    return fail(detachError);

  std::lock_guard<std::mutex> guard(control->mutex);
  if (control->canceled.load())
    return fail(QStringLiteral("The update was canceled."));
  if (identity(bundle) != oldId || oldId.isEmpty())
    return fail(QStringLiteral("The installed zproject changed while the update was being prepared."));
  const QString newId = identity(staged);
  if (newId.isEmpty() || !privateDir(staging.path()))
    return fail(QStringLiteral("The prepared update is no longer available."));

  QJsonObject meta;
  meta.insert(QStringLiteral("bundle"), bundle);
  meta.insert(QStringLiteral("oldIdentity"), oldId);
  meta.insert(QStringLiteral("newIdentity"), newId);
  meta.insert(QStringLiteral("previousVersion"), installedVersion);
  meta.insert(QStringLiteral("newVersion"), SemVer::parse(request.releaseVersion).toString());
  if (!writeMetadata(staging.path(), meta))
    return fail(QStringLiteral("Couldn't record the previous copy of zproject for recovery."));

  const int code = ops.exchange(staged, bundle);
  if (code != 0) {
    if (!unsupported(code))
      return fail(QStringLiteral("Couldn't replace %1: %2.").arg(bundle, errorText(code)));
    const QString old = staging.filePath(QStringLiteral("old.app"));
    const int aside = ops.move(bundle, old);
    if (aside != 0)
      return fail(QStringLiteral("Couldn't replace %1: %2.").arg(bundle, errorText(aside)));
    const int into = ops.move(staged, bundle);
    if (into != 0) {
      if (ops.move(old, bundle) != 0) {
        // Never delete the only remaining copy of the installed app.
        staging.setAutoRemove(false);
        return fail(QStringLiteral("Couldn't replace %1: %2. The previous copy is at %3.")
                        .arg(bundle, errorText(into), old));
      }
      return fail(QStringLiteral("Couldn't replace %1: %2.").arg(bundle, errorText(into)));
    }
  }
  staging.setAutoRemove(false);
  result.installed = true;
  result.staging = staging.path();
  return result;
}

Recovery recover(const QString &bundle, const QString &runningVersion, bool launchFailed, const FileOps &ops) {
  if (bundle.isEmpty())
    return {};
  // A copy launched directly from a backup folder must not manage backups.
  if (QFileInfo(QFileInfo(bundle).absolutePath()).fileName().startsWith(kPrefix))
    return {};
  if (stagingDirs(bundle).isEmpty())
    return {};
  FolderLock lock(QFileInfo(bundle).absolutePath());
  if (lock.busy()) {
    Recovery r;
    r.pending = true;
    return r;
  }
  return recoverLocked(bundle, runningVersion, launchFailed, resolved(ops));
}

bool rollback(const QString &bundle, QString *error, const FileOps &ops) {
  if (bundle.isEmpty()) {
    if (error)
      *error = QStringLiteral("Couldn't find the installed zproject.");
    return false;
  }
  FolderLock lock(QFileInfo(bundle).absolutePath());
  if (lock.busy()) {
    if (error)
      *error = QStringLiteral("Another zproject update is in progress.");
    return false;
  }
  const Recovery r = recoverLocked(bundle, QString(), true, resolved(ops));
  if (error)
    *error = r.error;
  if (!r.restored && error && error->isEmpty())
    *error = QStringLiteral("The previous copy of zproject couldn't be restored.");
  return r.restored && !r.restoreFailed;
}

} // namespace zproject::app::macupdate
