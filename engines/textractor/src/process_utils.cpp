/******************************************************************************
    Copyright (C) 2026 by Daniil Nabiulin

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "process_utils.h"

#include <QDir>
#include <QFile>
#include <QtEndian>
#ifdef Q_OS_WIN
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace ProcessUtils {
uint findGamePid(const QString &game)
{
    uint result = 0;
    int count = 0;
    auto record = [&](uint pid) {
        ++count;
        result = pid;
    };
#ifdef Q_OS_LINUX
    const auto entries = QDir("/proc").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &entry : entries) {
        const uint pid = entry.toUInt();
        if (!pid) continue;
        QFile file("/proc/" + entry + "/comm");
        if (file.open(QIODevice::ReadOnly) && QString::fromUtf8(file.readAll()).trimmed() == game)
            record(pid);
    }
#else
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (!QString::fromWCharArray(entry.szExeFile).compare(game, Qt::CaseInsensitive))
                record(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
#endif
    return count == 1 ? result : 0;
}

QString architecture(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    const QByteArray dos = file.read(64);
    if (dos.size() != 64 || !dos.startsWith("MZ")) return {};
    if (!file.seek(qFromLittleEndian<quint32>(dos.data() + 60))) return {};
    const QByteArray pe = file.read(6);
    if (pe.size() != 6 || pe.left(4) != QByteArray("PE\0\0", 4)) return {};
    switch (qFromLittleEndian<quint16>(pe.data() + 4)) {
    case 0x014c: return "x86";
    case 0x8664: return "x64";
    default: return {};
    }
}

bool complete(const QString &path, const QString &arch)
{
    return architecture(path) == arch && architecture(QFileInfo(path).dir().filePath("texthook.dll")) == arch;
}

#ifdef Q_OS_LINUX
QProcessEnvironment wineEnvironment(const QByteArray &entries)
{
    auto environment = QProcessEnvironment::systemEnvironment();
    const QStringList keys = {
        "WINEPREFIX", "WINESERVER", "WINELOADER", "STEAM_COMPAT_DATA_PATH",
        "WINEFSYNC", "WINEESYNC", "WINENTSYNC"
    };
    for (const auto &key : keys)
        environment.remove(key);

    for (const auto &entry : entries.split('\0')) {
        const auto separator = entry.indexOf('=');
        if (separator <= 0) continue;
        const QString key = QString::fromLatin1(entry.left(separator));
        if (keys.contains(key))
            environment.insert(key, QString::fromLocal8Bit(entry.mid(separator + 1)));
    }
    
    if (environment.contains("STEAM_COMPAT_DATA_PATH") && !environment.contains("WINEPREFIX"))
        environment.insert("WINEPREFIX", environment.value("STEAM_COMPAT_DATA_PATH") + "/pfx");

    if (!environment.contains("WINEPREFIX")) {
        const QString defaultPrefix = QDir::home().filePath(".wine");
        if (QDir(defaultPrefix).exists())
            environment.insert("WINEPREFIX", defaultPrefix);
    }
    return environment;
}
#endif
}
