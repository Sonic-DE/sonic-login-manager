/***************************************************************************
 * SPDX-FileCopyrightText: 2013 Abdurrahman AVCI <abdurrahmanavci@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 ***************************************************************************/

#include "Greeter.h"

#include "Configuration.h"
#include "Constants.h"
#include "DaemonApp.h"
#include "Display.h"
#include "DisplayManager.h"
#include "Seat.h"
#include "XorgUserDisplayServer.h"

#include <KConfig>
#include <KConfigGroup>

#include <QStandardPaths>
#include <QtCore/QProcess>
#include <QtCore/QTimer>
#include <Sonic/Logging/Log>
#include <VirtualTerminal.h>

namespace SONICLOGIN
{
Greeter::Greeter(Display *parent)
    : QObject(parent)
    , m_display(parent)
{
}

Greeter::~Greeter()
{
    stop();
}

void Greeter::setSocket(const QString &socket)
{
    m_socket = socket;
}

QString Greeter::displayServerCommand() const
{
    return m_displayServerCmd;
}

void Greeter::setDisplayServerCommand(const QString &cmd)
{
    m_displayServerCmd = cmd;
}

static void loadCursorEnv(QProcessEnvironment &env)
{
    const QString kcminputrcPath = QStringLiteral(STATE_DIR "/.config/kcminputrc");
    const QString syncedIcons = QStringLiteral(STATE_DIR "/.local/share/icons");

    const KConfig cfg(kcminputrcPath);
    const KConfigGroup inputCfg = cfg.group(QStringLiteral("Mouse"));

    const QString cursorTheme = inputCfg.readEntry(QStringLiteral("cursorTheme"), QStringLiteral("silver_cursors_dark"));
    const int cursorSize = inputCfg.readEntry(QStringLiteral("cursorSize"), 24);

    QStringList cursorPath;
    cursorPath << syncedIcons;
    cursorPath << QStringLiteral("/usr/local/share/icons");
    cursorPath << QStringLiteral("/usr/share/icons");
    cursorPath << QStringLiteral("/var/lib/flatpak/exports/share/icons");
    const QString existingCursorPath = env.value(QStringLiteral("XCURSOR_PATH"));
    if (!existingCursorPath.isEmpty()) {
        cursorPath << existingCursorPath;
    }

    QStringList uniquePath;
    for (const QString &entry : std::as_const(cursorPath)) {
        if (!entry.isEmpty() && !uniquePath.contains(entry)) {
            uniquePath.append(entry);
        }
    }

    env.insert(QStringLiteral("XCURSOR_THEME"), cursorTheme);
    env.insert(QStringLiteral("XCURSOR_SIZE"), QString::number(cursorSize));
    env.insert(QStringLiteral("XCURSOR_PATH"), uniquePath.join(QLatin1Char(':')));
}

bool Greeter::start()
{
    // check flag
    if (m_started) {
        sonicWarning() << "Greeter::start() returning false - already started!";
        return false;
    }

    QString greeterCommand = QStringLiteral(BIN_INSTALL_DIR "/start-soniclogin-x11");

    if (greeterCommand.isEmpty()) {
        sonicCritical().noquote() << QString::asprintf("Could not find greeter: %s", qPrintable(greeterCommand));
        return false;
    }

    Q_ASSERT(m_display);
    {
        // authentication
        m_auth = new Auth(this);
        m_auth->setVerbose(true);
        connect(m_auth, &Auth::requestChanged, this, &Greeter::onRequestChanged);
        connect(m_auth, &Auth::sessionStarted, this, &Greeter::onSessionStarted);
        connect(m_auth, &Auth::finished, this, &Greeter::onHelperFinished);
        connect(m_auth, &Auth::info, this, &Greeter::authInfo);
        connect(m_auth, &Auth::error, this, &Greeter::authError);

        // greeter environment
        QProcessEnvironment env;
        QProcessEnvironment sysenv = QProcessEnvironment::systemEnvironment();

        insertEnvironmentList({QStringLiteral("LANG"),
                               QStringLiteral("LANGUAGE"),
                               QStringLiteral("LC_CTYPE"),
                               QStringLiteral("LC_NUMERIC"),
                               QStringLiteral("LC_TIME"),
                               QStringLiteral("LC_COLLATE"),
                               QStringLiteral("LC_MONETARY"),
                               QStringLiteral("LC_MESSAGES"),
                               QStringLiteral("LC_PAPER"),
                               QStringLiteral("LC_NAME"),
                               QStringLiteral("LC_ADDRESS"),
                               QStringLiteral("LC_TELEPHONE"),
                               QStringLiteral("LC_MEASUREMENT"),
                               QStringLiteral("LC_IDENTIFICATION"),
                               QStringLiteral("LD_LIBRARY_PATH"),
                               QStringLiteral("QML2_IMPORT_PATH"),
                               QStringLiteral("QT_PLUGIN_PATH"),
                               QStringLiteral("XDG_DATA_DIRS")},
                              sysenv,
                              env);

        // Load cursor settings from the synced soniclogin config and push them
        // into the greeter environment.
        loadCursorEnv(env);

        env.insert(QStringLiteral("PATH"), mainConfig.Users.DefaultPath.get());
        env.insert(QStringLiteral("XDG_SEAT"), m_display->seat()->name());
        env.insert(QStringLiteral("XDG_SEAT_PATH"), daemonApp->displayManager()->seatPath(m_display->seat()->name()));
        env.insert(QStringLiteral("XDG_SESSION_PATH"), daemonApp->displayManager()->sessionPath(QStringLiteral("Session%1").arg(daemonApp->newSessionId())));
        if (m_display->seat()->name() == QLatin1String("seat0") && m_display->terminalId() > 0) {
            env.insert(QStringLiteral("XDG_VTNR"), QString::number(m_display->terminalId()));
        }
        env.insert(QStringLiteral("XDG_SESSION_CLASS"), QStringLiteral("greeter"));
        env.insert(QStringLiteral("XDG_SESSION_TYPE"), m_display->sessionType());
        env.insert(QStringLiteral("SONICLOGIN_SOCKET"), m_socket);

        m_auth->insertEnvironment(env);

        m_env = env;

        // log message
        sonicDebug() << "Greeter attempting to start...";

        // start greeter
        m_auth->setUser(QStringLiteral("soniclogin"));
        m_auth->setDisplayServerCommand(m_displayServerCmd);
        m_auth->setGreeter(true);
        m_auth->setSession(greeterCommand);
        m_auth->start();
    }

    // return success
    return true;
}

void Greeter::insertEnvironmentList(QStringList names, QProcessEnvironment sourceEnv, QProcessEnvironment &targetEnv)
{
    for (QStringList::const_iterator it = names.constBegin(); it != names.constEnd(); ++it) {
        if (sourceEnv.contains(*it)) {
            targetEnv.insert(*it, sourceEnv.value(*it));
        } else {
            sonicDebug() << "Greeter env:" << *it << "not set in system environment, skipping";
        }
    }
}

void Greeter::stop()
{
    // check flag
    if (!m_started) {
        sonicWarning() << "Greeter::stop() called but m_started=false, returning";
        return;
    }

    // log message
    sonicWarning() << "Greeter::stop() CALLED - TRACE: auth_user=" << m_auth->user() << "auth_isGreeter=" << m_auth->isGreeter();
    m_auth->stop();
}

void Greeter::finished()
{
    // check flag
    if (!m_started) {
        return;
    }

    // reset flag
    m_started = false;

    // log message
    sonicDebug() << "Greeter stopped.";

    // clean up
    if (m_process) {
        m_process->deleteLater();
        m_process = nullptr;
    }
}

void Greeter::onRequestChanged()
{
    m_auth->request()->setFinishAutomatically(true);

    // FreeBSD greeter PAM can produce a prompt during bootstrap and then block
    // waiting for a response. Complete it explicitly there to avoid deadlock.
#ifdef Q_OS_FREEBSD
    m_auth->request()->done();
#endif
}

void Greeter::onSessionStarted(bool success)
{
    // set flag
    m_started = success;

    // log message
    if (!success) {
        sonicCritical() << "Greeter session failed to start!";
    }
}

void Greeter::onHelperFinished(Auth::HelperExitStatus status)
{
    // reset flag
    m_started = false;

    // log message
    sonicDebug() << "Greeter stopped." << status;

    // clean up
    m_auth->deleteLater();
    m_auth = nullptr;

    if (status == Auth::HELPER_DISPLAYSERVER_ERROR) {
        Q_EMIT displayServerFailed();
    } else if (status == Auth::HELPER_TTY_ERROR) {
        Q_EMIT ttyFailed();
    } else if (status == Auth::HELPER_SESSION_ERROR) {
        Q_EMIT failed();
    }
}

bool Greeter::isRunning() const
{
    return (m_process && m_process->state() == QProcess::Running) || (m_auth && m_auth->isActive());
}

void Greeter::onReadyReadStandardError()
{
    if (m_process) {
        sonicDebug() << "Greeter errors:" << m_process->readAllStandardError().constData();
    }
}

void Greeter::onReadyReadStandardOutput()
{
    if (m_process) {
        sonicDebug() << "Greeter output:" << m_process->readAllStandardOutput().constData();
    }
}

void Greeter::authInfo(const QString &message, Auth::Info info)
{
    Q_UNUSED(info);
    sonicDebug() << "Information from greeter session:" << message;
}

void Greeter::authError(const QString &message, Auth::Error error)
{
    Q_UNUSED(error);
    sonicWarning() << "Greeter::authError: Error from greeter session:" << message << "error type:" << error;
}
}

#include "moc_Greeter.cpp"
