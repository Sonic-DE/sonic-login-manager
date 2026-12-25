/*
 *  SPDX-FileCopyrightText: 2025 Oliver Beard <olib141@outlook.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <QDir>
#include <QFileSystemWatcher>
#include <QStandardPaths>

#include <KDesktopFile>
#include <KLocalizedString>

#include <Sonic/Logging/Log>

#include "sessionmodel.h"

SessionModel::SessionModel(QObject *parent)
    : QAbstractListModel(parent)
{
    // NOTE: /usr/local/share is listed first, then /usr/share, so sessions in the former take precedence
    const QStringList xSessionsDirs =
        QStandardPaths::locateAll(QStandardPaths::GenericDataLocation, QStringLiteral("xsessions"), QStandardPaths::LocateDirectory);
    const QStringList waylandSessionsDirs =
        QStandardPaths::locateAll(QStandardPaths::GenericDataLocation, QStringLiteral("wayland-sessions"), QStandardPaths::LocateDirectory);

    // NOTE: SDDM checks for the existence of /dev/dri before including wayland sessions
    // This is not duplicated here — if wayland isn't going to work, then neither is the greeter

    populate(xSessionsDirs, waylandSessionsDirs);

    QFileSystemWatcher *watcher = new QFileSystemWatcher(this);
    watcher->addPaths(xSessionsDirs + waylandSessionsDirs);
    connect(watcher, &QFileSystemWatcher::directoryChanged, [this, xSessionsDirs, waylandSessionsDirs]() {
        populate(xSessionsDirs, waylandSessionsDirs);
    });
}

int SessionModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_sessions.count();
}

QVariant SessionModel::data(const QModelIndex &index, int role) const
{
    if (index.row() < 0 || index.row() >= m_sessions.count()) {
        return {};
    }

    Session session = m_sessions[index.row()];

    auto getDisplay = [this, session]() {
        // Here we want to handle gracefully any sessions with the same display name by disambiguating using
        // the session type and if not enough, an index (which will be as consistent as the installed files)

        const bool shouldAppendType = std::any_of(m_sessions.cbegin(), m_sessions.cend(), [session](const Session &other) {
            return session.path != other.path // Don't compare to ourselves
                && session.displayName == other.displayName // Display names are the same...
                && session.type != other.type; // ...but the type is different
        });

        int index = 1;
        const bool shouldAppendIndex = std::any_of(m_sessions.cbegin(), m_sessions.cend(), [session, &index](const Session &other) {
            const bool match = session.path != other.path // Don't compare to ourselves
                && session.displayName == other.displayName // Display names are the same...
                && session.type == other.type; // ..and so is the type

            if (match && other.path < session.path) {
                ++index;
            }

            return match;
        });

        if (shouldAppendType && shouldAppendIndex) {
            switch (session.type) {
            case Session::Type::X11:
                return i18nc("@item:inmenu %1 is the localised name of a desktop session, %2 is the index of the session",
                             "%1 (X11) (%2)",
                             session.displayName,
                             index);
            case Session::Type::Wayland:
                return i18nc("@item:inmenu %1 is the localised name of a desktop session, %2 is the index of the session",
                             "%1 (Wayland) (%2)",
                             session.displayName,
                             index);
            }
        } else if (shouldAppendType) {
            switch (session.type) {
            case Session::Type::X11:
                return i18nc("@item:inmenu %1 is the localised name of a desktop session", "%1 (X11)", session.displayName);
            case Session::Type::Wayland:
                return i18nc("@item:inmenu %1 is the localised name of a desktop session", "%1 (Wayland)", session.displayName);
            }
        } else if (shouldAppendIndex) {
            return i18nc("@item:inmenu %1 is the localised name of a desktop session, %2 is the index of the session", "%1 (%2)", session.displayName, index);
        }

        return session.displayName;
    };

    switch (role) {
    case Qt::DisplayRole:
        return getDisplay();
    case SessionModel::DisplayNameRole:
        return session.displayName;
    case SessionModel::TypeRole:
        return session.type;
    case SessionModel::FileNameRole:
        return QFileInfo(session.path).fileName();
    case SessionModel::CommentRole:
        return session.comment;
    default:
        break;
    }

    return {};
}

QHash<int, QByteArray> SessionModel::roleNames() const
{
    QHash<int, QByteArray> roles = QAbstractItemModel::roleNames();
    roles[TypeRole] = "type";
    roles[DisplayNameRole] = "displayName";
    roles[CommentRole] = "comment";
    roles[FileNameRole] = "fileName";
    return roles;
}

int SessionModel::indexOfData(const QVariant &data, int role) const
{
    if (data.isNull() || data.toString().isEmpty()) {
        return -1;
    }

    for (int i = 0; i < m_sessions.count(); ++i) {
        if (SessionModel::data(index(i, 0), role) == data) {
            return i;
        }
    }

    return -1;
}

void SessionModel::populate(const QStringList &xSessionsPaths, const QStringList &waylandSessionsPaths)
{
    beginResetModel();

    m_sessions.clear();

    for (const auto &xSession : getSessionsPaths(xSessionsPaths)) {
        m_sessions << getSession(xSession, Session::Type::X11);
    }

    for (const auto &waylandSession : getSessionsPaths(waylandSessionsPaths)) {
        m_sessions << getSession(waylandSession, Session::Type::Wayland);
    }

    std::sort(m_sessions.begin(), m_sessions.end(), [](const Session &a, const Session &b) {
        // SonicDE X11, Plasma Wayland, other X11, then other Wayland.
        const auto priority = [](const Session &session) {
            const QString fileName = QFileInfo(session.path).fileName();
            const bool isSonicDE = fileName.startsWith(QStringLiteral("sonicde"), Qt::CaseInsensitive)
                || session.displayName.startsWith(QStringLiteral("SonicDE"), Qt::CaseInsensitive);
            const bool isPlasma = fileName.startsWith(QStringLiteral("plasma"), Qt::CaseInsensitive)
                || session.displayName.startsWith(QStringLiteral("Plasma"), Qt::CaseInsensitive);
            if (isSonicDE && session.type == Session::Type::X11) {
                return 0;
            }
            if (isPlasma && session.type == Session::Type::Wayland) {
                return 1;
            }
            return session.type == Session::Type::X11 ? 2 : 3;
        };
        const int aPriority = priority(a);
        const int bPriority = priority(b);
        if (aPriority != bPriority) {
            return aPriority < bPriority;
        }

        // then alphabetical
        const int compare = QString::localeAwareCompare(a.displayName, b.displayName);
        if (compare < 0) {
            return true;
        } else if (compare > 0) {
            return false;
        }

        // Keep equal display names stable across reloads.
        return a.path < b.path;
    });

    endResetModel();
}

QStringList SessionModel::getSessionsPaths(const QStringList &sessionsDirs) const
{
    QStringList sessionsPaths;

    for (QDir sessionsDir : sessionsDirs) {
        sessionsDir.setNameFilters({QStringLiteral("*.desktop")});
        sessionsDir.setFilter(QDir::Files);

        for (const auto &sessionPath : sessionsDir.entryList()) {
            const QString sessionFileName = QFileInfo(sessionPath).fileName();

            // Ignore duplicate sessions, already added ones take precedence
            bool isDuplicate = std::any_of(sessionsPaths.begin(), sessionsPaths.end(), [&](const auto &existingSessionPath) {
                return QFileInfo(existingSessionPath).fileName() == sessionFileName;
            });

            if (!isDuplicate) {
                sessionsPaths.append(sessionsDir.absoluteFilePath(sessionFileName));
            }
        }
    }

    return sessionsPaths;
}

Session SessionModel::getSession(const QString path, const Session::Type type) const
{
    sonicDebug().nospace() << "Reading session (" << type << ") from " << path;

    KDesktopFile desktop(path);
    return Session(type, path, desktop.readName(), desktop.readComment());
}

#include "moc_sessionmodel.cpp"
