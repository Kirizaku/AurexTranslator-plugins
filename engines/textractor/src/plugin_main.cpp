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

#include "plugin_main.h"
#include "plugin_worker.h"

At_textractor::At_textractor() : m_worker(new PluginWorker(this))
{
    connect(m_worker, &PluginWorker::pluginMessage, this, &PluginInterface::pluginMessage);
    connect(m_worker, &PluginWorker::currentOutput, this, &PluginInterface::currentOutput);
    connect(m_worker, &PluginWorker::processLost, this, &PluginInterface::processLost);
    connect(m_worker, &PluginWorker::stopped, this, &At_textractor::onWorkerStopped);
}

At_textractor::~At_textractor()
{
    disconnect(m_worker, nullptr, this, nullptr);
    m_hasPendingStart = false;
    if (m_running && !m_stopping) {
        m_stopping = true;
        m_worker->stop();
    }
}

QString At_textractor::execute(const QString &command, const QStringList &args)
{
    if (command == QLatin1String("start")) {
        if (m_stopping || m_running) {
            m_pendingStart = args;
            m_hasPendingStart = true;
            if (m_running && !m_stopping) {
                m_stopping = true;
                m_worker->stop();
            }
            return {};
        }

        const QString error = m_worker->start(args);
        if (error.isEmpty())
            m_running = true;
        
        return error;
    }

    if (command == QLatin1String("stop")) {
        m_pendingStart.clear();
        m_hasPendingStart = false;
        if (m_running && !m_stopping) {
            m_stopping = true;
            m_worker->stop();
        }
        return {};
    }

    return QStringLiteral("Unknown command");
}

void At_textractor::startPending()
{
    if (!m_hasPendingStart)
        return;

    const QStringList args = m_pendingStart;
    m_pendingStart.clear();
    m_hasPendingStart = false;

    const QString error = m_worker->start(args);
    if (error.isEmpty()) {
        m_running = true;
        return;
    }

    emit pluginMessage(QStringLiteral("libat-textractor"), error);
    emit processLost(QStringLiteral("libat-textractor"), args.value(0));
}

void At_textractor::onWorkerStopped()
{
    m_running = false;
    m_stopping = false;
    startPending();
}
