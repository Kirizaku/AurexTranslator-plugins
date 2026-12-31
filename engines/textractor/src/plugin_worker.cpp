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

#include "plugin_worker.h"
#include "process_utils.h"

#ifdef Q_OS_WIN
#include <windows.h>
#include <QWinEventNotifier>
#else
#include <QSocketNotifier>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <QRegularExpression>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QDir>
#include <QStringConverter>

namespace {
constexpr int detachGraceMs = 1000;
constexpr int exitTimeoutMs = 2000;
constexpr int lookupTimeoutMs = 15000;
constexpr int flushDelayMs = 60;
constexpr qsizetype maxMessageSize = 65536;
constexpr qsizetype maxBufferSize = 1024 * 1024;
}

PluginWorker::~PluginWorker()
{
    stop();
    if (query.state() != QProcess::NotRunning) {
        query.kill();
        query.waitForFinished();
    }
    
    if (cli.state() == QProcess::NotRunning) return;

    if (detachTimeout.isActive() && !cli.waitForFinished(detachTimeout.remainingTime())
        && cli.state() == QProcess::Running)
        cli.closeWriteChannel();
        
    if (cli.state() != QProcess::NotRunning)
        cli.waitForFinished(exitTimeoutMs);
}

bool PluginWorker::watchGame(uint pid)
{
#ifdef Q_OS_LINUX
    const int fd = syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) return false;
    auto *watcher = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(watcher, &QObject::destroyed, [fd] { close(fd); });
    using Watcher = QSocketNotifier;
#else
    const HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!handle) return false;
    auto *watcher = new QWinEventNotifier(handle, this);
    connect(watcher, &QObject::destroyed, [handle] { CloseHandle(handle); });
    using Watcher = QWinEventNotifier;
#endif
    connect(watcher, &Watcher::activated, this, [this, watcher] {
        watcher->setEnabled(false);
        targetPid = 0;
        disconnectGame();
    });
    gameWatcher = watcher;
    return true;
}

QString PluginWorker::start(const QStringList &args)
{
    if (args.isEmpty() || args.first().isEmpty()) return tr("Select a game in HOOK settings");
    processName = args.first();
    runtimeConfig = args.last();
    traceOutput = qEnvironmentVariableIntValue("AT_TEXTRACTOR_TRACE") == 1;
    enabled = true;
    searchTimer.start(0);
    return {};
}

void PluginWorker::search()
{
    if (!searchTimer.interval()) {
        searchTimer.setInterval(1000);
        emit pluginMessage(name, tr("[Hook] Searching for process: %1").arg(processName));
    }
    const uint pid = ProcessUtils::findGamePid(processName);
    if (!pid) return;
    searchTimer.stop();
    game = processName;
    const QString error = attachGame(pid);
    if (!error.isEmpty()) fail(error);
}

QString PluginWorker::attachGame(uint pid)
{
#ifdef Q_OS_LINUX
    QFile comm(QString("/proc/%1/comm").arg(pid));
    QFile env(QString("/proc/%1/environ").arg(pid));
    if (!comm.open(QIODevice::ReadOnly) || QString::fromUtf8(comm.readAll()).trimmed() != game
        || !env.open(QIODevice::ReadOnly))
        return tr("Select the running game again");

    // Linux comm holds at most 15 bytes
    if (game.toUtf8().size() == 15) {
        QFile cmdline(QString("/proc/%1/cmdline").arg(pid));
        if (cmdline.open(QIODevice::ReadOnly)) {
            const auto arguments = cmdline.readAll().split('\0');
            for (const auto &argument : arguments) {
                const QString name = QString::fromLocal8Bit(argument).section('\\', -1).section('/', -1);
                if (name.startsWith(game, Qt::CaseInsensitive) && name.endsWith(".exe", Qt::CaseInsensitive)) {
                    game = name;
                    break;
                }
            }
        }
    }

    QFile maps(QString("/proc/%1/maps").arg(pid));
    QString executable;
    if (maps.open(QIODevice::ReadOnly)) {
        while (true) {
            const QByteArray line = maps.readLine();
            if (line.isEmpty()) break;
            const int slash = line.indexOf('/');
            if (slash < 0) continue;
            const QString file = QFile::decodeName(line.mid(slash).trimmed());
            if (QFileInfo(file).fileName().compare(game, Qt::CaseInsensitive) == 0) {
                executable = file;
                break;
            }
        }
    }
    if (executable.isEmpty())
        executable = QString("/proc/%1/cwd/%2").arg(pid).arg(game);
#else
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return tr("Select the running game again");
    wchar_t fileName[32768];
    DWORD length = 32768;
    const bool found = QueryFullProcessImageNameW(process, 0, fileName, &length);
    CloseHandle(process);
    if (!found) return tr("Cannot locate the selected executable");
    const QString executable = QString::fromWCharArray(fileName, length);
    if (QFileInfo(executable).fileName().compare(game, Qt::CaseInsensitive))
        return tr("Select the running game again");
#endif
    const QString arch = ProcessUtils::architecture(executable);
    if (arch.isEmpty()) return tr("Cannot determine game architecture for %1").arg(game);

    const auto runtimeDirs = QJsonDocument::fromJson(runtimeConfig.toUtf8()).object();
    const QDir directory(runtimeDirs.value(arch).toString());
    if (!directory.isAbsolute()) return tr("Textractor runtime unavailable for %1").arg(arch);
    const QString path = directory.filePath("TextractorCLI.exe");
    if (!ProcessUtils::complete(path, arch))
        return tr("Install TextractorCLI.exe and texthook.dll in %1").arg(directory.path());

    cli.setWorkingDirectory(QFileInfo(path).absolutePath());
#ifdef Q_OS_LINUX
    auto environment = ProcessUtils::wineEnvironment(env.readAll());
    if (!environment.contains("WINEPREFIX"))
        return tr("Wine prefix unavailable for %1").arg(game);

    QString wine = environment.value("WINELOADER");
    const QString loader = QFileInfo(QString("/proc/%1/exe").arg(pid)).symLinkTarget();
    const QString sibling = QFileInfo(loader).absolutePath() + "/wine";
    if (!QFileInfo(wine).isExecutable()) {
        wine.clear();
        if (QFileInfo(sibling).isExecutable()) wine = sibling;
    }
    if (wine.isEmpty()) wine = QStandardPaths::findExecutable("wine");
    if (wine.isEmpty()) return tr("Wine unavailable");
    if (!watchGame(pid)) return tr("Cannot monitor %1").arg(game);

    // Keep winedbg on the game loader and run the CLI with its matching Wine loader
    QString cliWine = wine;
    if (arch == "x86" && QFileInfo(wine).fileName() == "wine64") {
        const QString wine32 = QFileInfo(wine).dir().filePath("wine");
        if (QFileInfo(wine32).isExecutable()) cliWine = wine32;
    }
    query.setProcessEnvironment(environment);
    if (traceOutput)
        std::fprintf(stderr, "[Textractor] Linux PID=%u comm=%s exe=%s loader=%s prefix=%s WINEFSYNC=%s WINEESYNC=%s WINENTSYNC=%s\n",
                     pid, qUtf8Printable(processName), qUtf8Printable(game), qUtf8Printable(wine),
                     qUtf8Printable(environment.value("WINEPREFIX")),
                     qUtf8Printable(environment.value("WINEFSYNC", "unset")),
                     qUtf8Printable(environment.value("WINEESYNC", "unset")),
                     qUtf8Printable(environment.value("WINENTSYNC", "unset")));
    environment.insert("WINELOADER", cliWine);
    cli.setProcessEnvironment(environment);
    connect(&query, &QProcess::finished, this, [this, cliWine](int code) {
        const QByteArray output = query.readAllStandardOutput();
        if (traceOutput) {
            std::fprintf(stderr, "[Textractor] winedbg exit=%d\n", code);
            std::fwrite(output.constData(), 1, output.size(), stderr);
        }
        if (code) {
            fail(tr("Wine process lookup failed for %1 (exit %2)").arg(game).arg(code));
            return;
        }

        // Wine prints hexadecimal PIDs and may indent child processes
        static const QRegularExpression row(
            R"(^[ \t]*[>=]?([\da-fA-F]+)[ \t]+\d+[ \t]+[^'\r\n]*'([^'\r\n]+)'[ \t]*\r?$)",
            QRegularExpression::MultilineOption);
        const QString list = QString::fromLocal8Bit(output);
        auto rows = row.globalMatch(list);
        uint target = 0;
        while (rows.hasNext()) {
            const auto match = rows.next();
            const QString exe = match.captured(2).section('\\', -1).section('/', -1);
            if (exe.compare(game, Qt::CaseInsensitive) && exe.compare(processName, Qt::CaseInsensitive))
                continue;

            const uint candidate = match.captured(1).toUInt(nullptr, 16);
            if (!candidate) continue;
            if (target && target != candidate) {
                fail(tr("Multiple Wine games named %1").arg(game));
                return;
            }
            target = candidate;
        }
        if (!target) {
            fail(tr("Wine could not find %1").arg(game));
            return;
        }
        if (traceOutput) std::fprintf(stderr, "[Textractor] Wine PID=%u\n", target);
        // A Windows relative path uses the CLI working directory and preserves stdin
        launch(cliWine, {QStringLiteral(".\\TextractorCLI.exe")}, target);
    });
    connect(&query, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail(query.errorString());
    });
    query.setProcessChannelMode(QProcess::MergedChannels);
    query.start(wine, {"winedbg.exe", "--command", "info proc"});
    timeout.start(lookupTimeoutMs);
#else
    if (!watchGame(pid)) return tr("Cannot monitor %1").arg(game);
    launch(path, {}, pid);
#endif
    return {};
}

PluginWorker::PluginWorker(QObject *parent) : QObject(parent)
{
    connect(&searchTimer, &QTimer::timeout, this, &PluginWorker::search);
    flushTimer.setSingleShot(true);
    connect(&flushTimer, &QTimer::timeout, this, &PluginWorker::flushMessage);
    timeout.setSingleShot(true);
    detachTimeout.setSingleShot(true);
    exitTimeout.setSingleShot(true);
    connect(&exitTimeout, &QTimer::timeout, &cli, &QProcess::kill);
    connect(&detachTimeout, &QTimer::timeout, this, [this] {
        cli.closeWriteChannel();
        exitTimeout.start(exitTimeoutMs);
    });
    connect(&timeout, &QTimer::timeout, this, [this] { fail(tr("Wine process lookup timed out")); });
}

void PluginWorker::flushMessage()
{
    flushTimer.stop();
    const QString output = message.trimmed();
    message.clear();
    if (!source.isEmpty() && !output.isEmpty())
        emit currentOutput(source, output);
}

void PluginWorker::command(const QString &verb)
{
    QStringEncoder encode(QStringConverter::Utf16LE);
    const QByteArray data = encode(QStringLiteral("%1 -P%2\r\n").arg(verb).arg(targetPid));
    if (traceOutput) std::fprintf(stderr, "[Textractor] stdin: %s -P%u\n", qUtf8Printable(verb), targetPid);
    if (cli.write(data) != data.size())
        emit pluginMessage(name, tr("Failed to send %1 to Textractor CLI").arg(verb));
}

void PluginWorker::launch(const QString &program, const QStringList &args, uint pid)
{
    timeout.stop();
    targetPid = pid;
    connect(&cli, &QProcess::started, this, [this] {
        command("attach");
        emit pluginMessage(name, tr("[Hook] Waiting for game text from %1").arg(processName));
    });
    connect(&cli, &QProcess::readyReadStandardOutput, this, &PluginWorker::readOutput);
    connect(&cli, &QProcess::readyReadStandardError, this, [this] {
        const auto error = cli.readAllStandardError();
        if (traceOutput) std::fwrite(error.constData(), 1, error.size(), stderr);
    });
    connect(&cli, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (traceOutput)
            std::fprintf(stderr, "[Textractor] CLI exit=%d crash=%d\n", code, status == QProcess::CrashExit);

        // Keep watching the game instead of restarting a failing CLI for the same process
        if (gameWatcher && (code != 0 || status == QProcess::CrashExit)) {
            flushTimer.stop();
            emit pluginMessage(name, tr("Textractor CLI exited (%1). Restart HOOK to retry.").arg(code));
            return;
        }
        fail(tr("Textractor CLI exited (%1)").arg(code));
    });
    connect(&cli, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail(cli.errorString());
    });
    if (traceOutput)
        std::fprintf(stderr, "[Textractor] CLI loader=%s cwd=%s\n", qUtf8Printable(program), qUtf8Printable(cli.workingDirectory()));

    cli.start(program, args);
}

void PluginWorker::readOutput()
{
    buffer += cli.readAllStandardOutput();
    static const QRegularExpression header(R"(^\[([\da-fA-F]+):([\da-fA-F]+):[^:]+:[^:]+:[^:]+:([^\]]+?):[HR][^\]]*\](?: (.*))?$)");
    qsizetype start = 0;
    for (qsizetype i = scanOffset; i + 1 < buffer.size(); i += 2) {
        if (buffer[i] != '\n' || buffer[i + 1]) continue;
        QStringDecoder decode(QStringConverter::Utf16LE);
        const QString line = decode(QByteArrayView(buffer).sliced(start, i - start));
        start = i + 2;
        if (traceOutput) {
            const QByteArray output = line.toUtf8() + '\n';
            std::fwrite(output.constData(), 1, output.size(), stderr);
        }
        const auto match = header.match(line.trimmed());
        if (match.hasMatch()) {
            flushMessage();
            source.clear();
            if (match.captured(2).toUInt(nullptr, 16) != targetPid) continue;
            source = QStringLiteral("Hook:%1 #%2").arg(match.captured(3), match.captured(1));
            message = match.captured(4);
        } else if (!source.isEmpty()) {
            message += '\n';
            message += line.chopped(line.endsWith('\r') ? 1 : 0);
        }
        if (!source.isEmpty()) {
            if (message.size() >= maxMessageSize) flushMessage();
            else flushTimer.start(flushDelayMs);
        }
    }
    buffer.remove(0, start);
    if (buffer.size() > maxBufferSize) buffer.clear();
    scanOffset = buffer.size() & ~qsizetype(1);
}

void PluginWorker::fail(const QString &message)
{
    emit pluginMessage(name, message);
    disconnectGame();
}

void PluginWorker::finishStop(bool success)
{
    detachTimeout.stop();
    exitTimeout.stop();
    cli.disconnect(this);
    cli.readAllStandardOutput();
    cli.readAllStandardError();

    if (!success)
        emit pluginMessage(name, tr("Textractor CLI exited with an error while disconnecting from PID %1").arg(targetPid));

    detachPending = false;
    disconnected();
}

void PluginWorker::disconnected()
{
    targetPid = 0;
    if (!enabled) {
        emit stopped();
        return;
    }
    emit processLost(name, processName);
    if (enabled) {
        searchTimer.start(1000);
        emit pluginMessage(name, tr("[Hook] Searching for process: %1").arg(processName));
    }
}

void PluginWorker::stop()
{
    enabled = false;
    disconnectGame();
}

void PluginWorker::disconnectGame()
{
    if (detachPending) return;

    searchTimer.stop();

    if (gameWatcher) {
        gameWatcher->disconnect(this);
        gameWatcher->deleteLater();
        gameWatcher = nullptr;
    }
    
    timeout.stop();
    flushTimer.stop();
    source.clear();
    message.clear();
    buffer.clear();
    scanOffset = 0;
    query.disconnect(this);
    cli.disconnect(this);

    if (query.state() != QProcess::NotRunning) {
        detachPending = true;
        connect(&query, &QProcess::finished, this, [this] { finishStop(true); });
        connect(&query, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) finishStop(true);
        });
        query.kill();
        return;
    }
    if (cli.state() == QProcess::NotRunning) {
        disconnected();
        return;
    }

    detachPending = true;
    connect(&cli, &QProcess::readyReadStandardOutput, this, [this] { cli.readAllStandardOutput(); });
    connect(&cli, &QProcess::readyReadStandardError, this, [this] { cli.readAllStandardError(); });
    connect(&cli, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        finishStop(status == QProcess::NormalExit && code == 0);
    });

    connect(&cli, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finishStop(false);
    });
    
    if (!targetPid || cli.state() != QProcess::Running) {
        cli.closeWriteChannel();
        exitTimeout.start(exitTimeoutMs);
        return;
    }

    command("detach");
    detachTimeout.start(detachGraceMs);
}
