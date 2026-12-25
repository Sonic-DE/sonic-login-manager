/*
 * Main authentication application class
 * SPDX-FileCopyrightText: 2013 Martin Bříza <mbriza@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 */

#include "HelperApp.h"
#include "Configuration.h"
#include "Messages.h"
#include "UserSession.h"
#include "backend/PamBackend.h"

#include <Sonic/Ipc/Connection>

#include "SignalHandler.h"
#include "VirtualTerminal.h"

#include <Sonic/Logging/Logging>

#include <QtCore/QFile>
#include <QtCore/QTimer>
#include <QtNetwork/QLocalSocket>

#include <iostream>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <QByteArray>
#include <signal.h>

#if defined(Q_OS_LINUX)
#include <utmp.h>
#endif
#include <utmpx.h>

SONIC_LOGGING_COMPONENT("org.sonicde.loginmanager.helper")

namespace SONICLOGIN
{

HelperApp::HelperApp(int &argc, char **argv)
    : QCoreApplication(argc, argv)
    , m_backend(new PamBackend(this))
    , m_session(new UserSession(this))
    , m_socket(new QLocalSocket(this))
{
    Sonic::Logging::install({.rotateOnStartup = true});
    sonicInfo() << "HelperApp: logging to" << Sonic::Logging::logFilePath() << "as uid" << geteuid();
    SignalHandler *s = new SignalHandler(this);

    QObject::connect(s, &SignalHandler::sigtermReceived, this, [this] {
        pid_t ppid = getppid();
        QString parentName = getProcessNameByPid(ppid);
        sonicWarning() << "HelperApp: Received SIGTERM - diagnostic information:"
                       << "parentProcess(PPID)=" << ppid << "=" << parentName << "m_user=" << m_user << "m_id=" << m_id << "m_backend=" << (void *)m_backend
                       << "m_session=" << (void *)m_session << "socket_state=" << (m_socket ? m_socket->state() : -1)
                       << "socket_error=" << (m_socket ? m_socket->errorString() : QStringLiteral("<null>")) << "session_path=" << m_session->path()
                       << "session_processEnvironment=" << m_session->processEnvironment().toStringList()
                       << "pamResult=" << (m_backend ? m_backend->pamResult() : -1)
                       << "pamErrorString=" << (m_backend ? m_backend->pamErrorString() : QStringLiteral("<null>"))
                       << "isPamOpen=" << (m_backend ? m_backend->isPamOpen() : false);
        QCoreApplication::instance()->exit(Auth::HELPER_SUCCESS);
    });

    // systemd follows SIGTERM with SIGHUP when it stops the session scope
    s->addCustomSignal(SIGHUP);
    s->addCustomSignal(SIGQUIT);
    QObject::connect(s, &SignalHandler::customSignalReceived, this, [this](int signal) {
        if (signal == SIGHUP) {
            QCoreApplication::instance()->exit(Auth::HELPER_SUCCESS);
        } else if (signal == SIGQUIT) {
            pid_t ppid = getppid();
            QString parentName = getProcessNameByPid(ppid);
            sonicWarning() << "HelperApp: Received SIGQUIT (signal 3) - diagnostic information:"
                           << "parentProcess(PPID)=" << ppid << "=" << parentName << "m_user=" << m_user << "m_id=" << m_id << "m_backend=" << (void *)m_backend
                           << "m_session=" << (void *)m_session << "socket_state=" << (m_socket ? m_socket->state() : -1)
                           << "socket_error=" << (m_socket ? m_socket->errorString() : QStringLiteral("<null>")) << "session_path=" << m_session->path()
                           << "pamResult=" << (m_backend ? m_backend->pamResult() : -1)
                           << "pamErrorString=" << (m_backend ? m_backend->pamErrorString() : QStringLiteral("<null>"))
                           << "isPamOpen=" << (m_backend ? m_backend->isPamOpen() : false);
            QCoreApplication::instance()->exit(Auth::HELPER_SUCCESS);
        }
    });

    QTimer::singleShot(0, this, SLOT(setUp()));
}

void HelperApp::setUp()
{
    const QStringList args = QCoreApplication::arguments();
    QString server;
    int pos;

    if ((pos = args.indexOf(QStringLiteral("--socket"))) >= 0) {
        if (pos >= args.length() - 1) {
            sonicCritical() << "This application is not supposed to be executed manually";
            exit(Auth::HELPER_OTHER_ERROR);
            return;
        }
        server = args[pos + 1];
    }

    if ((pos = args.indexOf(QStringLiteral("--id"))) >= 0) {
        if (pos >= args.length() - 1) {
            sonicCritical() << "This application is not supposed to be executed manually";
            exit(Auth::HELPER_OTHER_ERROR);
            return;
        }
        m_id = QString(args[pos + 1]).toLongLong();
    }

    if ((pos = args.indexOf(QStringLiteral("--start"))) >= 0) {
        if (pos >= args.length() - 1) {
            sonicCritical() << "This application is not supposed to be executed manually";
            exit(Auth::HELPER_OTHER_ERROR);
            return;
        }
        m_session->setPath(args[pos + 1]);
    }

    if ((pos = args.indexOf(QStringLiteral("--user"))) >= 0) {
        if (pos >= args.length() - 1) {
            sonicCritical() << "This application is not supposed to be executed manually";
            exit(Auth::HELPER_OTHER_ERROR);
            return;
        }
        m_user = args[pos + 1];
    }

    if ((pos = args.indexOf(QStringLiteral("--display-server"))) >= 0) {
        if (pos >= args.length() - 1) {
            sonicCritical() << "This application is not supposed to be executed manually";
            exit(Auth::HELPER_OTHER_ERROR);
            return;
        }
        m_session->setDisplayServerCommand(args[pos + 1]);
        m_backend->setDisplayServer(true);
    }

    if ((pos = args.indexOf(QStringLiteral("--autologin"))) >= 0) {
        m_backend->setAutologin(true);
    }

    if ((pos = args.indexOf(QStringLiteral("--greeter"))) >= 0) {
        m_backend->setGreeter(true);
    }

    if (server.isEmpty() || m_id <= 0) {
        sonicCritical() << "This application is not supposed to be executed manually";
        exit(Auth::HELPER_OTHER_ERROR);
        return;
    }

    connect(m_socket, &QLocalSocket::connected, this, &HelperApp::doAuth);
    connect(m_session, &UserSession::finished, this, &HelperApp::sessionFinished);
    m_socket->connectToServer(server, QIODevice::ReadWrite | QIODevice::Unbuffered);
}

template<typename... Fields>
void HelperApp::sendMessage(Msg message, const Fields &...fields)
{
    // The payload keeps the old stream bytes; the frame type is the message.
    QByteArray payload;
    QDataStream output(&payload, QIODevice::WriteOnly);
    output << message;
    ((output << fields), ...);
    if (!m_connection || !m_connection->sendBlocking(quint32(message), payload, -1)) {
        sonicCritical() << "Couldn't send message" << message << "to the daemon";
    }
}

QByteArray HelperApp::receivePayload()
{
    if (!m_pendingPayloads.isEmpty()) {
        return m_pendingPayloads.takeFirst();
    }
    if (!m_connection) {
        return {};
    }
    const std::optional<Sonic::Ipc::Frame> frame = m_connection->waitForFrame(-1);
    if (!frame) {
        sonicCritical() << "No reply from the daemon";
        return {};
    }
    return frame->payload;
}

void HelperApp::doAuth()
{
    m_connection = new Sonic::Ipc::Connection(m_socket, helperProtocolVersion, Sonic::Ipc::defaultMaxPayload, this);
    connect(m_connection, &Sonic::Ipc::Connection::frameReceived, this, [this](quint32, const QByteArray &payload) {
        m_pendingPayloads.append(payload);
    });
    sendMessage(Msg::HELLO, m_id);

    if (!m_backend->start(m_user)) {
        sonicCritical() << "doAuth: PAM backend start failed, exiting with HELPER_AUTH_ERROR";
        authenticated(QString());
        exit(Auth::HELPER_AUTH_ERROR);
        return;
    }

    Q_ASSERT(getuid() == 0);
    if (!m_backend->authenticate()) {
        sonicCritical() << "doAuth: PAM authentication failed, exiting with HELPER_AUTH_ERROR";
        authenticated(QString());
        exit(Auth::HELPER_AUTH_ERROR);
        return;
    }

    m_user = m_backend->userName();
    QProcessEnvironment env = authenticated(m_user);

    // write failed login to btmp
    const QString displayId = env.value(QStringLiteral("DISPLAY"));
    const QString vt = env.value(QStringLiteral("XDG_VTNR"));
    utmpLogin(vt, displayId, m_user, 0, false);

    if (!m_session->path().isEmpty()) {
        env.insert(m_session->processEnvironment());
        m_session->setProcessEnvironment(env);

        if (!m_backend->openSession()) {
            sonicCritical() << "doAuth: backend openSession failed, exiting with HELPER_SESSION_ERROR";
            sessionOpened(false);
            exit(Auth::HELPER_SESSION_ERROR);
            return;
        }
        sessionOpened(true);
    } else {
        exit(Auth::HELPER_SUCCESS);
    }
    return;
}

void HelperApp::sessionFinished(int status)
{
    if (status != Auth::HELPER_SUCCESS) {
        sonicWarning() << "HelperApp::sessionFinished() CALLED - TRACE:"
                       << "status=" << status << "m_user=" << m_user << "m_id=" << m_id << "session_pid=" << m_session->processId()
                       << "session_state=" << m_session->state() << "session_program=" << m_session->program()
                       << "isPamOpen=" << (m_backend ? m_backend->isPamOpen() : false);
    }
    exit(status);
}

void HelperApp::info(const QString &message, Auth::Info type)
{
    sendMessage(Msg::INFO, message, type);
}

void HelperApp::error(const QString &message, Auth::Error type)
{
    sendMessage(Msg::ERROR, message, type);
}

Request HelperApp::request(const Request &request)
{
    Msg m = Msg::MSG_UNKNOWN;
    Request response;
    sendMessage(Msg::REQUEST, request);
    QDataStream str(receivePayload());
    str >> m >> response;
    if (m != REQUEST) {
        response = Request();
        sonicCritical() << "Received a wrong opcode instead of REQUEST:" << m;
    }
    return response;
}

QProcessEnvironment HelperApp::authenticated(const QString &user)
{
    Msg m = Msg::MSG_UNKNOWN;
    QProcessEnvironment env;
    sendMessage(Msg::AUTHENTICATED, user);
    if (user.isEmpty()) {
        return env;
    }
    QDataStream str(receivePayload());
    str >> m >> env;
    if (m != AUTHENTICATED) {
        env = QProcessEnvironment();
        sonicCritical() << "Received a wrong opcode instead of AUTHENTICATED:" << m;
    }
    return env;
}

void HelperApp::sessionOpened(bool success)
{
    Msg m = Msg::MSG_UNKNOWN;
    sendMessage(Msg::SESSION_STATUS, success);
    QDataStream str(receivePayload());
    str >> m;
    if (m != SESSION_STATUS) {
        sonicCritical() << "Received a wrong opcode instead of SESSION_STATUS:" << m;
    }

    // write successful login to utmp/wtmp for non-systemd session tracking
    if (success) {
        QProcessEnvironment env = m_session->processEnvironment();
        const QString displayId = env.value(QStringLiteral("DISPLAY"));
        const QString vt = env.value(QStringLiteral("XDG_VTNR"));
        if (env.value(QStringLiteral("XDG_SESSION_CLASS")) != QLatin1String("greeter")) {
            // cache pid for session end
            utmpLogin(vt, displayId, m_user, m_session->processId(), true);
        }
    }
}

void HelperApp::displayServerStarted(const QString &displayName)
{
    Msg m = Msg::MSG_UNKNOWN;
    sendMessage(Msg::DISPLAY_SERVER_STARTED, displayName);
    QDataStream str(receivePayload());
    str >> m;
    if (m != DISPLAY_SERVER_STARTED) {
        sonicCritical() << "Received a wrong opcode instead of DISPLAY_SERVER_STARTED:" << m;
    }
}

UserSession *HelperApp::session()
{
    return m_session;
}

const QString &HelperApp::user() const
{
    return m_user;
}

HelperApp::~HelperApp()
{
    Q_ASSERT(getuid() == 0);

    m_session->stop();
    m_backend->closeSession();

    // write logout to utmp/wtmp for non-systemd session tracking
    qint64 pid = m_session->processId();
    if (pid > 0) {
        QProcessEnvironment env = m_session->processEnvironment();
        if (env.value(QStringLiteral("XDG_SESSION_CLASS")) != QLatin1String("greeter")) {
            QString vt = env.value(QStringLiteral("XDG_VTNR"));
            QString displayId = env.value(QStringLiteral("DISPLAY"));
            utmpLogout(vt, displayId, pid);
        }
    }
}

void HelperApp::utmpLogin(const QString &vt, const QString &displayName, const QString &user, qint64 pid, bool authSuccessful)
{
    struct utmpx entry{};
    struct timeval tv;

    entry.ut_type = USER_PROCESS;
    entry.ut_pid = pid;

    // ut_line: vt
    if (!vt.isEmpty()) {
        QString tty = QStringLiteral("tty");
        tty.append(vt);
        QByteArray ttyBa = tty.toLocal8Bit();
        const char *ttyChar = ttyBa.constData();
        strncpy(entry.ut_line, ttyChar, sizeof(entry.ut_line) - 1);
    }

    // ut_host: displayName
    QByteArray displayBa = displayName.toLocal8Bit();
    const char *displayChar = displayBa.constData();
    strncpy(entry.ut_host, displayChar, sizeof(entry.ut_host) - 1);

    // ut_user: user
    QByteArray userBa = user.toLocal8Bit();
    const char *userChar = userBa.constData();
    strncpy(entry.ut_user, userChar, sizeof(entry.ut_user) - 1);

    gettimeofday(&tv, NULL);
    entry.ut_tv.tv_sec = tv.tv_sec;
    entry.ut_tv.tv_usec = tv.tv_usec;

    // write to utmp
    setutxent();
    if (!pututxline(&entry))
        sonicWarning() << "Failed to write utmpx: " << strerror(errno);
    endutxent();

#if defined(Q_OS_LINUX)
    updwtmpx(authSuccessful ? "/var/log/wtmp" : "/var/log/btmp", &entry);
#else
    Q_UNUSED(authSuccessful);
#endif
}

void HelperApp::utmpLogout(const QString &vt, const QString &displayName, qint64 pid)
{
    struct utmpx entry{};
    struct timeval tv;

    entry.ut_type = DEAD_PROCESS;
    entry.ut_pid = pid;

    // ut_line: vt
    if (!vt.isEmpty()) {
        QString tty = QStringLiteral("tty");
        tty.append(vt);
        QByteArray ttyBa = tty.toLocal8Bit();
        const char *ttyChar = ttyBa.constData();
        strncpy(entry.ut_line, ttyChar, sizeof(entry.ut_line) - 1);
    }

    // ut_host: displayName
    QByteArray displayBa = displayName.toLocal8Bit();
    const char *displayChar = displayBa.constData();
    strncpy(entry.ut_host, displayChar, sizeof(entry.ut_host) - 1);

    gettimeofday(&tv, NULL);
    entry.ut_tv.tv_sec = tv.tv_sec;
    entry.ut_tv.tv_usec = tv.tv_usec;

    // write to utmp
    setutxent();
    if (!pututxline(&entry))
        sonicWarning() << "Failed to write utmpx: " << strerror(errno);
    endutxent();

#if defined(Q_OS_LINUX)
    // append to wtmp
    updwtmpx("/var/log/wtmp", &entry);
#elif defined(Q_OS_FREEBSD)
    pututxline(&entry);
#endif
}
}

int main(int argc, char **argv)
{
    SONICLOGIN::HelperApp app(argc, argv);
    return app.exec();
}

#include "moc_HelperApp.cpp"
