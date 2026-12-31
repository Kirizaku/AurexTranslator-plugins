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

#ifndef PLUGIN_WORKER_H
#define PLUGIN_WORKER_H

#include <QObject>
#include <QStringList>
#include <QProcess>
#include <QTimer>

class PluginWorker final : public QObject
{
    Q_OBJECT

public:
    explicit PluginWorker(QObject *parent = nullptr);
    ~PluginWorker() override;

    QString start(const QStringList &args);
    void stop();

signals:
    void pluginMessage(const QString &pluginName, const QString &message);
    void currentOutput(const QString &source, const QString &text);
    void processLost(const QString &pluginName, const QString &processName);
    void stopped();

private:
    void search();
    void disconnectGame();
    void disconnected();
    bool enabled = false;
    QString processName;
    QTimer searchTimer;
    QString runtimeConfig;
    bool traceOutput = false;

    QString attachGame(uint pid);
    bool watchGame(uint pid);
    void flushMessage();
    void command(const QString &verb);
    void launch(const QString &program, const QStringList &args, uint pid);
    void readOutput();
    void fail(const QString &message);
    void finishStop(bool success);

    const QString name = QStringLiteral("libat-textractor");
    QObject *gameWatcher = nullptr;
    QProcess query;
    QProcess cli;
    bool detachPending = false;
    QTimer timeout;
    QTimer detachTimeout;
    QTimer exitTimeout;
    QString game;
    QByteArray buffer;
    qsizetype scanOffset = 0;
    QString source;
    QString message;
    QTimer flushTimer;
    uint targetPid = 0;
};

#endif // PLUGIN_WORKER_H
