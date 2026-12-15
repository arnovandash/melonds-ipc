/*
    Copyright 2026 melonds-ipc contributors

    This file is part of melonds-ipc, a patch for melonDS.

    melonds-ipc is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonds-ipc is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonds-ipc. If not, see http://www.gnu.org/licenses/.
*/

/*
    Local IPC control & observability interface for automated testing.

    A background listener thread accepts clients on a Unix domain socket
    (default /tmp/sim_ipc.sock, override with SIM_IPC_SOCKET) and reads
    newline-delimited JSON requests. Each request is queued together with a
    std::promise. The emulator thread drains the queue at a safe point
    between frames (and while paused), so every access to emulator state
    happens on the emulator thread. The listener writes back one JSON
    response line per request.

    POSIX only: compiled when MELONDS_AGENT_IPC is defined (see CMakeLists).
*/

#ifndef AGENTIPC_H
#define AGENTIPC_H

#include <QJsonObject>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <mutex>
#include <string>
#include <thread>

class EmuInstance;
class EmuThread;

namespace melonDS { class NDS; }

class AgentIPC
{
public:
    explicit AgentIPC(EmuInstance* inst);
    ~AgentIPC();

    AgentIPC(const AgentIPC&) = delete;
    AgentIPC& operator=(const AgentIPC&) = delete;

    // Create the socket and start the listener thread. Returns false (and
    // logs why) if the socket cannot be set up. Call from the UI thread.
    bool start();

    // Stop the listener, fail pending requests, unlink the socket.
    // Safe to call more than once.
    void stop();

    // --- emulator thread only ---

    // Execute every queued request. Called once per loop iteration.
    void drain(EmuThread* thread);

    // Sleep up to timeoutMs, waking early when a request arrives.
    // Replaces the fixed delay in the paused branch of the emu loop.
    void waitForRequests(int timeoutMs);

    // Apply the input override (if active) after the frontend's own input.
    void applyInputOverride(melonDS::NDS& nds);

private:
    struct Request
    {
        QJsonObject req;
        std::promise<QJsonObject> resp;
    };

    void listenLoop();
    bool serveClient(int fd, std::string& buf);
    QJsonObject submit(const QJsonObject& req);

    QJsonObject execute(EmuThread* thread, const QJsonObject& req);
    QJsonObject cmdPing(EmuThread* thread);
    QJsonObject cmdScreenshot(const QJsonObject& req);
    QJsonObject cmdPause(EmuThread* thread);
    QJsonObject cmdResume(EmuThread* thread);
    QJsonObject cmdStep(EmuThread* thread, const QJsonObject& req);
    QJsonObject cmdInput(const QJsonObject& req);
    QJsonObject cmdReadMem(const QJsonObject& req);
    QJsonObject cmdWriteMem(const QJsonObject& req);
    QJsonObject cmdRegs(const QJsonObject& req);
    QJsonObject cmdSavestate(EmuThread* thread, const QJsonObject& req);
    QJsonObject cmdReset(EmuThread* thread);

    EmuInstance* emuInstance;

    std::string socketPath;
    int listenFd = -1;
    int wakePipe[2] = {-1, -1};
    std::thread listener;
    std::atomic<bool> stopping{false};

    std::mutex queueMutex;
    std::condition_variable queueCond;
    std::deque<Request> queue;

    // input override state, emulator thread only
    bool overrideActive = false;
    uint32_t overrideMask = 0xFFF; // active-low, same layout as EmuInstance::inputMask
    bool overrideTouch = false;
    uint16_t overrideTouchX = 0, overrideTouchY = 0;
};

#endif // AGENTIPC_H
