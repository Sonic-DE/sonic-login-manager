/*
 * SPDX-FileCopyrightText: 2026 SonicDE Community
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "Constants.h"
#include "config.h"

#include "SelfProvisioner.h"

#include <Sonic/Logging/Logging>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SONICLOGIN
{

SelfProvisioner::SelfProvisioner()
{
}

SelfProvisioner::~SelfProvisioner() = default;

bool SelfProvisioner::provision()
{
    if (!createGreeterUser()) {
        sonicCritical() << "SelfProvisioner: Failed to create soniclogin user";
        return false;
    }

    installLogging();

    sonicDebug() << "SelfProvisioner: Starting system provisioning...";

    if (!createStateDirectory()) {
        sonicCritical() << "SelfProvisioner: Failed to create state directory";
        return false;
    }

    if (!createDbusDirectory()) {
        sonicCritical() << "SelfProvisioner: Failed to create dbus directory";
        return false;
    }

    if (!createRuntimeDirectory()) {
        sonicCritical() << "SelfProvisioner: Failed to create runtime directory";
        return false;
    }

    if (!cleanupAuthSockets()) {
        sonicCritical() << "SelfProvisioner: Failed to clean up auth sockets";
        return false;
    }

    importLegacyPlasmaLoginConfigs();

    sonicDebug() << "SelfProvisioner: System provisioning complete.";
    return true;
}

bool SelfProvisioner::runCommand(const QString &program, const QStringList &args)
{
    QProcess proc;
    proc.setProgram(program);
    proc.setArguments(args);
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();

    if (!proc.waitForStarted()) {
        sonicCritical() << "SelfProvisioner: Failed to start command:" << program << args << "error:" << proc.errorString();
        return false;
    }

    if (!proc.waitForFinished(-1)) {
        sonicCritical() << "SelfProvisioner: Command timed out:" << program << args;
        return false;
    }

    if (proc.exitCode() != 0) {
        sonicCritical() << "SelfProvisioner: Command failed:" << program << args << "exit code:" << proc.exitCode() << "output:" << proc.readAll();
        return false;
    }

    return true;
}

bool SelfProvisioner::runCommandIgnorableFailure(const QString &program, const QStringList &args)
{
    QProcess proc;
    proc.setProgram(program);
    proc.setArguments(args);
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();

    if (!proc.waitForStarted()) {
        sonicWarning() << "SelfProvisioner: Failed to start command (ignored):" << program << args << "error:" << proc.errorString();
        return false;
    }

    if (!proc.waitForFinished(-1)) {
        sonicWarning() << "SelfProvisioner: Command timed out (ignored):" << program << args;
        return false;
    }

    if (proc.exitCode() != 0) {
        sonicWarning() << "SelfProvisioner: Command failed (ignored):" << program << args << "exit code:" << proc.exitCode();
        return false;
    }

    return true;
}

bool SelfProvisioner::userExists(const QString &user, QString *passwdLine)
{
    sonicDebug() << "SelfProvisioner: Checking if user exists:" << user;

#ifdef Q_OS_FREEBSD
    // On FreeBSD, prefer pw usershow as it's more reliable
    QProcess proc;
    proc.setProgram(QStringLiteral("pw"));
    proc.setArguments({QStringLiteral("usershow"), user});
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();
    proc.waitForFinished();

    if (proc.exitCode() == 0) {
        if (passwdLine) {
            *passwdLine = QString::fromLocal8Bit(proc.readAll()).trimmed();
        }
        return true;
    }
#else
    // On Linux, use getent passwd
    QProcess proc;
    proc.setProgram(QStringLiteral("getent"));
    proc.setArguments({QStringLiteral("passwd"), user});
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();
    proc.waitForFinished();

    if (proc.exitCode() == 0) {
        if (passwdLine) {
            *passwdLine = QString::fromLocal8Bit(proc.readAll()).trimmed();
        }
        return true;
    }
#endif

    return false;
}

bool SelfProvisioner::groupExists(const QString &group)
{
    sonicDebug() << "SelfProvisioner: Checking if group exists:" << group;

#ifdef Q_OS_FREEBSD
    // On FreeBSD, prefer pw groupshow as it's more reliable
    QProcess proc;
    proc.setProgram(QStringLiteral("pw"));
    proc.setArguments({QStringLiteral("groupshow"), group});
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();
    proc.waitForFinished();

    return proc.exitCode() == 0;
#else
    // On Linux, use getent group
    QProcess proc;
    proc.setProgram(QStringLiteral("getent"));
    proc.setArguments({QStringLiteral("group"), group});
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();
    proc.waitForFinished();

    return proc.exitCode() == 0;
#endif
}

QString SelfProvisioner::nologinShell() const
{
    // Check for /usr/sbin/nologin first (preferred)
    if (QFile::exists(QStringLiteral("/usr/sbin/nologin"))) {
        return QStringLiteral("/usr/sbin/nologin");
    }
    // Fall back to /sbin/nologin
    if (QFile::exists(QStringLiteral("/sbin/nologin"))) {
        return QStringLiteral("/sbin/nologin");
    }
    // Last resort /bin/false
    return QStringLiteral("/bin/false");
}

bool SelfProvisioner::getUserIds(uid_t *uid, gid_t *gid)
{
    // Get UID for soniclogin user
    QProcess idProc;
    idProc.setProgram(QStringLiteral("id"));
    idProc.setArguments({QStringLiteral("-u"), QStringLiteral("soniclogin")});
    idProc.setProcessChannelMode(QProcess::MergedChannels);
    idProc.start();
    idProc.waitForFinished();
    bool ok1 = false;
    *uid = QString::fromLocal8Bit(idProc.readAll()).trimmed().toUInt(&ok1);

    // Get GID for soniclogin group
    idProc.setProgram(QStringLiteral("id"));
    idProc.setArguments({QStringLiteral("-g"), QStringLiteral("soniclogin")});
    idProc.start();
    idProc.waitForFinished();
    bool ok2 = false;
    *gid = QString::fromLocal8Bit(idProc.readAll()).trimmed().toUInt(&ok2);

    return ok1 && ok2;
}

bool SelfProvisioner::setOwnership(const QString &path, uid_t uid, gid_t gid)
{
    if (::chown(path.toLocal8Bit().constData(), uid, gid) != 0) {
        sonicCritical() << "SelfProvisioner: Failed to set ownership for" << path << ":" << strerror(errno);
        return false;
    }
    return true;
}

bool SelfProvisioner::setPermissions(const QString &path, mode_t mode)
{
    if (::chmod(path.toLocal8Bit().constData(), mode) != 0) {
        sonicCritical() << "SelfProvisioner: Failed to set permissions for" << path << ":" << strerror(errno);
        return false;
    }
    return true;
}

bool SelfProvisioner::createGreeterUser()
{
    sonicDebug() << "SelfProvisioner: Checking for soniclogin user...";

    // Check if user exists
    QString passwdLine;
    if (userExists(QStringLiteral("soniclogin"), &passwdLine)) {
        sonicDebug() << "SelfProvisioner: soniclogin user already exists.";

        // Always ensure home directory points to state dir
        QString currentHome = passwdLine.section(QLatin1Char(':'), 5, 5);
        if (currentHome != QStringLiteral(STATE_DIR)) {
            sonicDebug() << "SelfProvisioner: Updating soniclogin home directory to" << QStringLiteral(STATE_DIR);
#ifdef Q_OS_FREEBSD
            // BSD uses different syntax
            if (!runCommand(QStringLiteral("pw"), {QStringLiteral("usermod"), QStringLiteral("soniclogin"), QStringLiteral("-d"), QStringLiteral(STATE_DIR)})) {
                sonicCritical() << "SelfProvisioner: Failed to update soniclogin home directory";
                return false;
            }
#else
            // Linux uses usermod -d
            if (!runCommand(QStringLiteral("usermod"), {QStringLiteral("-d"), QStringLiteral(STATE_DIR), QStringLiteral("soniclogin")})) {
                sonicCritical() << "SelfProvisioner: Failed to update soniclogin home directory";
                return false;
            }
#endif
        }
    } else {
        // User doesn't exist, check if we're running as root
        if (geteuid() != 0) {
            sonicCritical() << "SelfProvisioner: soniclogin user does not exist and we're not running as root. Cannot create user.";
            return false;
        }

        // First ensure the group exists
        if (!groupExists(QStringLiteral("soniclogin"))) {
            sonicDebug() << "SelfProvisioner: Creating soniclogin group...";
#ifdef Q_OS_FREEBSD
            // BSD uses pw groupadd
            if (!runCommand(QStringLiteral("pw"), {QStringLiteral("groupadd"), QStringLiteral("soniclogin")})) {
                sonicCritical() << "SelfProvisioner: Failed to create soniclogin group";
                return false;
            }
#else
            // Linux uses groupadd --system
            if (!runCommand(QStringLiteral("groupadd"), {QStringLiteral("--system"), QStringLiteral("soniclogin")})) {
                sonicCritical() << "SelfProvisioner: Failed to create soniclogin group";
                return false;
            }
#endif
        }

        // Now create the user
        sonicDebug() << "SelfProvisioner: Creating soniclogin user...";
        QString shell = nologinShell();
#ifdef Q_OS_FREEBSD
        // BSD uses pw useradd
        if (!runCommand(QStringLiteral("pw"),
                        {QStringLiteral("useradd"),
                         QStringLiteral("soniclogin"),
                         QStringLiteral("-g"),
                         QStringLiteral("soniclogin"),
                         QStringLiteral("-d"),
                         QStringLiteral(STATE_DIR),
                         QStringLiteral("-s"),
                         shell})) {
            sonicCritical() << "SelfProvisioner: Failed to create soniclogin user";
            return false;
        }
#else
        // Linux uses useradd --system
        if (!runCommand(QStringLiteral("useradd"),
                        {QStringLiteral("--system"),
                         QStringLiteral("--gid"),
                         QStringLiteral("soniclogin"),
                         QStringLiteral("--home-dir"),
                         QStringLiteral(STATE_DIR),
                         QStringLiteral("--shell"),
                         shell,
                         QStringLiteral("--no-create-home"),
                         QStringLiteral("soniclogin")})) {
            sonicCritical() << "SelfProvisioner: Failed to create soniclogin user";
            return false;
        }
#endif

        // Verify the user was created
        if (!userExists(QStringLiteral("soniclogin"))) {
            sonicCritical() << "SelfProvisioner: User creation command succeeded but user still doesn't exist";
            return false;
        }

        sonicDebug() << "SelfProvisioner: Successfully created soniclogin user";
    }

    // Add soniclogin user to required groups (video, input, render)
#ifndef Q_OS_FREEBSD
    const QStringList groups = {QStringLiteral("video"), QStringLiteral("input"), QStringLiteral("render")};
#else
    // On FreeBSD, operator group is needed for console/device access
    const QStringList groups = {QStringLiteral("video"), QStringLiteral("input"), QStringLiteral("render"), QStringLiteral("operator")};
#endif
    for (const QString &grp : groups) {
        // Check if group exists
        if (!groupExists(grp)) {
            continue; // Group doesn't exist, skip
        }

        sonicDebug() << "SelfProvisioner: Adding soniclogin to group" << grp;
#ifdef Q_OS_FREEBSD
        // BSD uses pw groupmod
        runCommandIgnorableFailure(QStringLiteral("pw"), {QStringLiteral("groupmod"), grp, QStringLiteral("-m"), QStringLiteral("soniclogin")});
#else
        // Linux uses usermod -aG
        runCommandIgnorableFailure(QStringLiteral("usermod"), {QStringLiteral("-aG"), grp, QStringLiteral("soniclogin")});
#endif
    }

    return true;
}

bool SelfProvisioner::createStateDirectory()
{
    sonicDebug() << "SelfProvisioner: Setting up state directory:" << QStringLiteral(STATE_DIR);

    const QStringList subdirs = {
        QStringLiteral(STATE_DIR),
        QStringLiteral(STATE_DIR) + QStringLiteral("/.config"),
        QStringLiteral(STATE_DIR) + QStringLiteral("/.config/fontconfig"),
        QStringLiteral(STATE_DIR) + QStringLiteral("/.cache"),
        QStringLiteral(STATE_DIR) + QStringLiteral("/.local"),
        QStringLiteral(STATE_DIR) + QStringLiteral("/.local/share"),
        QStringLiteral(STATE_DIR) + QStringLiteral("/.local/state"),
        QStringLiteral(STATE_DIR) + QStringLiteral("/wallpapers"),
    };

    for (const QString &path : subdirs) {
        QDir dir;
        if (!dir.exists(path)) {
            if (!dir.mkpath(path)) {
                sonicCritical() << "SelfProvisioner: Failed to create directory:" << path;
                return false;
            }
            sonicDebug() << "SelfProvisioner: Created directory:" << path;
        }
    }

    // Set ownership and permissions for state directories
    uid_t uid;
    gid_t gid;
    if (!getUserIds(&uid, &gid)) {
        sonicCritical() << "SelfProvisioner: Failed to get soniclogin user/group IDs";
        return false;
    }

    for (const QString &path : subdirs) {
        if (!setOwnership(path, uid, gid)) {
            sonicCritical() << "SelfProvisioner: Failed to set ownership for directory:" << path;
            return false;
        }
        if (!setPermissions(path, 0755)) {
            sonicCritical() << "SelfProvisioner: Failed to set permissions for directory:" << path;
            return false;
        }
    }

    return true;
}

bool SelfProvisioner::createRuntimeDirectory()
{
    sonicDebug() << "SelfProvisioner: Setting up runtime directory:" << QStringLiteral(RUNTIME_DIR);

    QDir dir;
    if (dir.exists(QStringLiteral(RUNTIME_DIR))) {
        sonicDebug() << "SelfProvisioner: Runtime directory already exists.";
    } else {
        if (!dir.mkpath(QStringLiteral(RUNTIME_DIR))) {
            sonicCritical() << "SelfProvisioner: Failed to create runtime directory:" << QStringLiteral(RUNTIME_DIR);
            return false;
        }
        sonicDebug() << "SelfProvisioner: Created runtime directory.";
    }

    // Runtime dir must be owned by the greeter user so it can create its home subdirectories.
    // Keep it world-readable/traversable since this is a system account.
    if (!setPermissions(QStringLiteral(RUNTIME_DIR), 0755)) {
        sonicCritical() << "SelfProvisioner: Failed to set permissions for runtime directory";
        return false;
    }

    // Set ownership for runtime directory
    uid_t uid;
    gid_t gid;
    if (!getUserIds(&uid, &gid)) {
        sonicCritical() << "SelfProvisioner: Failed to get soniclogin user/group IDs";
        return false;
    }

    if (!setOwnership(QStringLiteral(RUNTIME_DIR), uid, gid)) {
        sonicCritical() << "SelfProvisioner: Failed to set ownership for runtime directory";
        return false;
    }

    return true;
}

bool SelfProvisioner::createDbusDirectory()
{
    sonicDebug() << "SelfProvisioner: Setting up dbus directory...";

    const QString dbusDir = QStringLiteral(STATE_DIR) + QStringLiteral("/.dbus");
    const QString sessionBusDir = dbusDir + QStringLiteral("/session-bus");

    QDir dir;
    if (!dir.exists(sessionBusDir)) {
        if (!dir.mkpath(sessionBusDir)) {
            sonicCritical() << "SelfProvisioner: Failed to create dbus session-bus directory:" << sessionBusDir;
            return false;
        }
        sonicDebug() << "SelfProvisioner: Created dbus session-bus directory:" << sessionBusDir;
    }

    // Set ownership (soniclogin:soniclogin) and permissions (700) for dbus directories.
    // Both .dbus and .dbus/session-bus must be private to the greeter user because the
    // session bus socket lives there and must not be accessible to other users.
    uid_t uid;
    gid_t gid;
    if (!getUserIds(&uid, &gid)) {
        sonicCritical() << "SelfProvisioner: Failed to get soniclogin user/group IDs";
        return false;
    }

    const QStringList dbusPaths = {dbusDir, sessionBusDir};
    for (const QString &path : dbusPaths) {
        if (!setOwnership(path, uid, gid)) {
            sonicCritical() << "SelfProvisioner: Failed to set ownership for dbus directory:" << path;
            return false;
        }
        if (!setPermissions(path, 0700)) {
            sonicCritical() << "SelfProvisioner: Failed to set permissions for dbus directory:" << path;
            return false;
        }
    }

    return true;
}

void SelfProvisioner::installLogging()
{
    // Rotates /var/log/sonic/soniclogin.log on every run, or writes to the
    // service manager's capture; an insecure old /var/log/sonic is moved aside.
    Sonic::Logging::install({.rotateOnStartup = true});
    const QString logFile = Sonic::Logging::logFilePath();
    sonicInfo() << "SelfProvisioner: logging to" << (logFile.isEmpty() ? QStringLiteral("the service manager's output") : logFile) << "as uid" << geteuid();
    removeOldLogFiles();
}

void SelfProvisioner::removeOldLogFiles()
{
    // Nothing writes these names any more, so this only removes anything on the first start.
    struct stat out{};
    struct stat err{};
    const bool haveOut = fstat(STDOUT_FILENO, &out) == 0;
    const bool haveErr = fstat(STDERR_FILENO, &err) == 0;
    for (const QString &path : {QStringLiteral("/var/log/sonic-login-manager.log"), QStringLiteral("/var/log/sonic-login-manager.log.last")}) {
        struct stat st{};
        if (lstat(QFile::encodeName(path).constData(), &st) != 0) {
            continue;
        }
        // An old service file may still point this daemon's own output here.
        if ((haveOut && st.st_dev == out.st_dev && st.st_ino == out.st_ino) || (haveErr && st.st_dev == err.st_dev && st.st_ino == err.st_ino)) {
            sonicInfo() << "SelfProvisioner: keeping" << path << "because it is this daemon's output";
            continue;
        }
        if (QFile::remove(path)) {
            sonicInfo() << "SelfProvisioner: removed the old log file" << path;
        } else {
            sonicWarning() << "SelfProvisioner: cannot remove the old log file" << path;
        }
    }
}

bool SelfProvisioner::cleanupAuthSockets()
{
    sonicDebug() << "SelfProvisioner: Cleaning up stale auth sockets...";

    // Each pattern is an absolute path glob. Split into directory and
    // name filter so QDir can resolve absolute paths correctly.
    const QStringList patterns = {QStringLiteral("/tmp/soniclogin-auth*"), QStringLiteral("/tmp/xauth_*"), QStringLiteral("/run/soniclogin/kcm-ipc-*")};

    for (const QString &pattern : patterns) {
        const int slashIdx = pattern.lastIndexOf(QLatin1Char('/'));
        const QString dirPath = (slashIdx > 0) ? pattern.left(slashIdx) : QStringLiteral(".");
        const QString nameFilter = (slashIdx >= 0) ? pattern.mid(slashIdx + 1) : pattern;
        QDir dir(dirPath);
        const QStringList entries = dir.entryList(QStringList(nameFilter), QDir::Files);
        for (const QString &entry : entries) {
            const QString fullPath = dirPath + QLatin1Char('/') + entry;
            sonicDebug() << "SelfProvisioner: Removing stale socket:" << fullPath;
            if (!QFile::remove(fullPath)) {
                sonicWarning() << "SelfProvisioner: Failed to remove:" << fullPath;
            }
        }
    }

    return true;
}

bool SelfProvisioner::copyDirRecursive(const QString &srcDir, const QString &dstDir)
{
    if (!QDir().mkpath(dstDir)) {
        sonicWarning() << "copyDirRecursive: failed to create destination" << dstDir;
        return false;
    }

    QDir src(srcDir);
    const QFileInfoList entries = src.entryInfoList(QDir::NoDotAndDotDot | QDir::AllEntries);
    for (const QFileInfo &entry : entries) {
        const QString dstPath = dstDir + QLatin1Char('/') + entry.fileName();
        if (entry.isDir()) {
            if (!copyDirRecursive(entry.absoluteFilePath(), dstPath)) {
                return false;
            }
        } else if (entry.isFile()) {
            if (!QFile::copy(entry.absoluteFilePath(), dstPath)) {
                sonicWarning() << "copyDirRecursive: failed to copy" << entry.absoluteFilePath() << "->" << dstPath;
                return false;
            }
            QFile::setPermissions(dstPath, QFile::permissions(entry.absoluteFilePath()));
        }
    }
    return true;
}

bool SelfProvisioner::importLegacyPlasmaLoginConfigs()
{
    QDir runtimeDir(RUNTIME_DIR);
    if (!runtimeDir.exists()) {
        QDir().mkpath(RUNTIME_DIR);
    }
    const QString sentinelPath = QStringLiteral(RUNTIME_DIR "/imported-plasmalogin-to-soniclogin");
    if (QFile::exists(sentinelPath)) {
        sonicDebug() << "import: sentinel exists; skipping scan this boot";
        return true;
    }

    struct ImportPair {
        QString legacy;
        QString target;
    };
    QList<ImportPair> pairs;
    pairs.append({QStringLiteral("/etc/plasmalogin.conf"), QStringLiteral(CONFIG_FILE)});
    pairs.append({QStringLiteral("/etc/plasmalogin.conf.d"), QStringLiteral(CONFIG_DIR)});

    int copied = 0;
    int skipped = 0;
    int failed = 0;

    for (const ImportPair &pair : pairs) {
        if (QFileInfo::exists(pair.target)) {
            sonicInfo() << "import: skipping" << pair.legacy << "because" << pair.target << "already exists";
            ++skipped;
            continue;
        }
        if (!QFileInfo::exists(pair.legacy)) {
            sonicDebug() << "import: no source" << pair.legacy << ", nothing to do";
            continue;
        }
        const QFileInfo legacyInfo(pair.legacy);
        bool ok = false;
        if (legacyInfo.isDir()) {
            ok = copyDirRecursive(pair.legacy, pair.target);
        } else if (legacyInfo.isFile()) {
            ok = QFile::copy(pair.legacy, pair.target);
            if (ok) {
                QFile::setPermissions(pair.target, QFile::permissions(pair.legacy));
            }
        } else {
            sonicWarning() << "import:" << pair.legacy << "is neither file nor directory, skipping";
            continue;
        }
        if (ok) {
            sonicInfo() << "import: copied" << pair.legacy << "->" << pair.target;
            ++copied;
        } else {
            sonicWarning() << "import: failed to copy" << pair.legacy << "->" << pair.target;
            ++failed;
        }
    }

    const QString sysDefaultsRoot = QFileInfo(QStringLiteral(SYSTEM_CONFIG_DIR)).absolutePath();
    if (QFileInfo(sysDefaultsRoot).isDir()) {
        sonicInfo() << "import: skipping /usr/lib/plasmalogin because" << sysDefaultsRoot << "already exists";
        ++skipped;
    } else if (!QFileInfo(QStringLiteral("/usr/lib/plasmalogin")).isDir()) {
        sonicDebug() << "import: no source /usr/lib/plasmalogin, nothing to do";
    } else if (copyDirRecursive(QStringLiteral("/usr/lib/plasmalogin"), sysDefaultsRoot)) {
        sonicInfo() << "import: copied /usr/lib/plasmalogin to" << sysDefaultsRoot;
        ++copied;
    } else {
        sonicWarning() << "import: failed to copy /usr/lib/plasmalogin to" << sysDefaultsRoot;
        ++failed;
    }

    QFile sentinel(sentinelPath);
    if (sentinel.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        sentinel.write("ok\n");
        sentinel.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
        sentinel.close();
    } else {
        sonicWarning() << "import: failed to create sentinel" << sentinelPath;
    }

    sonicInfo() << "import: copied" << copied << "files, skipped" << skipped << "existing targets," << failed << "failed";
    return failed == 0;
}

} // namespace SONICLOGIN
