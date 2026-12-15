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
    See AgentIPC.h for the threading model and ipc_ctl.py for a client.
*/

#include "AgentIPC.h"

#include <QByteArray>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QString>
#include <QtGlobal>

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "EmuInstance.h"
#include "EmuThread.h"
#include "NDS.h"
#include "GPU.h"
#include "ARM.h"
#include "ARMJIT.h"
#include "ARMJIT_Memory.h"

using namespace melonDS;

namespace
{

constexpr const char* kDefaultSocketPath = "/tmp/sim_ipc.sock";
constexpr size_t kMaxLineBytes = 1 << 20;   // 1 MB per request line
constexpr uint32_t kMaxMemBytes = 65536;
constexpr int kMaxStepFrames = 100000;

QJsonObject errorReply(const QString& msg)
{
    return QJsonObject{{"ok", false}, {"error", msg}};
}

// Accept a JSON number or a "0x..."/decimal string. Returns false if the
// value is missing, negative, fractional or above 0xFFFFFFFF.
bool parseU32(const QJsonValue& v, uint32_t& out)
{
    if (v.isDouble())
    {
        double d = v.toDouble();
        if (d < 0 || d > 4294967295.0 || d != static_cast<double>(static_cast<uint64_t>(d)))
            return false;
        out = static_cast<uint32_t>(d);
        return true;
    }
    if (v.isString())
    {
        bool ok = false;
        qulonglong n = v.toString().trimmed().toULongLong(&ok, 0);
        if (!ok || n > 0xFFFFFFFFull) return false;
        out = static_cast<uint32_t>(n);
        return true;
    }
    return false;
}

bool parseCpu(const QJsonObject& req, bool& arm9)
{
    QString cpu = req.value("cpu").toString("arm9");
    if (cpu == "arm9") { arm9 = true; return true; }
    if (cpu == "arm7") { arm9 = false; return true; }
    return false;
}

bool isHexString(const QString& s)
{
    if (s.size() % 2 != 0) return false;
    for (QChar c : s)
    {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

// Debug-view reads/writes on the ARM9 bus, including the TCMs (which the
// NDS bus functions do not see). No timing side effects on the CPU.
u8 arm9DebugRead8(NDS& nds, u32 addr)
{
    ARMv5& cpu = nds.ARM9;
    if (addr < cpu.ITCMSize)
        return cpu.ITCM[addr & (ITCMPhysicalSize - 1)];
    if ((addr & cpu.DTCMMask) == cpu.DTCMBase)
        return cpu.DTCM[addr & (DTCMPhysicalSize - 1)];
    return nds.ARM9Read8(addr);
}

void arm9DebugWrite8(NDS& nds, u32 addr, u8 val)
{
    ARMv5& cpu = nds.ARM9;
    if (addr < cpu.ITCMSize)
    {
        cpu.ITCM[addr & (ITCMPhysicalSize - 1)] = val;
        nds.JIT.CheckAndInvalidate<0, ARMJIT_Memory::memregion_ITCM>(addr);
        return;
    }
    if ((addr & cpu.DTCMMask) == cpu.DTCMBase)
    {
        cpu.DTCM[addr & (DTCMPhysicalSize - 1)] = val;
        return;
    }
    nds.ARM9Write8(addr, val);
}

void setCloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

bool sendAll(int fd, const char* data, size_t len)
{
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0; // SO_NOSIGPIPE is set on the socket instead
#endif
    while (len > 0)
    {
        ssize_t n = ::send(fd, data, len, flags);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            return false;
        }
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

} // namespace

AgentIPC::AgentIPC(EmuInstance* inst) : emuInstance(inst)
{
    const char* env = std::getenv("SIM_IPC_SOCKET");
    socketPath = (env && *env) ? env : kDefaultSocketPath;
}

AgentIPC::~AgentIPC()
{
    stop();
}

bool AgentIPC::start()
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socketPath.size() >= sizeof(addr.sun_path))
    {
        qWarning("AgentIPC: socket path too long: %s", socketPath.c_str());
        return false;
    }
    std::memcpy(addr.sun_path, socketPath.c_str(), socketPath.size() + 1);

    // Only ever remove a stale *socket* at the path, never another file type,
    // and never a socket that another process is still serving.
    struct stat st{};
    if (lstat(socketPath.c_str(), &st) == 0)
    {
        if (!S_ISSOCK(st.st_mode))
        {
            qWarning("AgentIPC: %s exists and is not a socket, not starting", socketPath.c_str());
            return false;
        }
        int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0)
        {
            bool live = ::connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
            ::close(probe);
            if (live)
            {
                qWarning("AgentIPC: %s is in use by another process, not starting", socketPath.c_str());
                return false;
            }
        }
        ::unlink(socketPath.c_str());
    }

    listenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listenFd < 0)
    {
        qWarning("AgentIPC: socket() failed: %s", std::strerror(errno));
        return false;
    }
    setCloexec(listenFd);

    if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        qWarning("AgentIPC: bind(%s) failed: %s", socketPath.c_str(), std::strerror(errno));
        ::close(listenFd);
        listenFd = -1;
        return false;
    }

    // Owner-only access. Done before listen(), so no client can connect
    // while the socket still has the default permissions.
    ::chmod(socketPath.c_str(), S_IRUSR | S_IWUSR);

    if (::listen(listenFd, 4) != 0 || ::pipe(wakePipe) != 0)
    {
        qWarning("AgentIPC: listen/pipe failed: %s", std::strerror(errno));
        ::close(listenFd);
        listenFd = -1;
        ::unlink(socketPath.c_str());
        return false;
    }
    setCloexec(wakePipe[0]);
    setCloexec(wakePipe[1]);

    stopping = false;
    listener = std::thread(&AgentIPC::listenLoop, this);
    qInfo("AgentIPC: listening on %s", socketPath.c_str());
    return true;
}

void AgentIPC::stop()
{
    if (!listener.joinable() && listenFd < 0) return;

    stopping = true;
    if (wakePipe[1] >= 0)
    {
        char c = 'x';
        ssize_t r = ::write(wakePipe[1], &c, 1);
        (void)r;
    }
    queueCond.notify_all();

    if (listener.joinable())
        listener.join();

    if (listenFd >= 0)
    {
        ::close(listenFd);
        listenFd = -1;
        ::unlink(socketPath.c_str());
    }
    for (int& fd : wakePipe)
    {
        if (fd >= 0) { ::close(fd); fd = -1; }
    }

    // Anything still queued will never run: answer it.
    std::lock_guard<std::mutex> lock(queueMutex);
    for (Request& r : queue)
        r.resp.set_value(errorReply("shutting down"));
    queue.clear();
}

// ---------------------------------------------------------------------------
// listener thread

void AgentIPC::listenLoop()
{
    while (!stopping)
    {
        pollfd fds[2] = {
            {listenFd, POLLIN, 0},
            {wakePipe[0], POLLIN, 0},
        };
        int n = ::poll(fds, 2, -1);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents) break;
        if (!(fds[0].revents & POLLIN)) continue;

        int client = ::accept(listenFd, nullptr, nullptr);
        if (client < 0) continue;
        setCloexec(client);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        // One client at a time keeps request ordering trivial.
        std::string buf;
        while (!stopping && serveClient(client, buf)) {}
        ::close(client);
    }
}

// Read from the client, answer every complete line. Returns false when the
// connection should be closed.
bool AgentIPC::serveClient(int fd, std::string& buf)
{
    pollfd fds[2] = {
        {fd, POLLIN, 0},
        {wakePipe[0], POLLIN, 0},
    };
    int n = ::poll(fds, 2, -1);
    if (n < 0) return errno == EINTR;
    if (fds[1].revents) return false;
    if (!(fds[0].revents & (POLLIN | POLLHUP | POLLERR))) return true;

    char chunk[8192];
    ssize_t got = ::recv(fd, chunk, sizeof(chunk), 0);
    if (got < 0) return errno == EINTR;
    if (got == 0) return false;
    buf.append(chunk, static_cast<size_t>(got));

    size_t pos;
    while ((pos = buf.find('\n')) != std::string::npos)
    {
        std::string line = buf.substr(0, pos);
        buf.erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;

        QJsonParseError perr{};
        QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(line), &perr);
        QJsonObject resp;
        if (perr.error != QJsonParseError::NoError || !doc.isObject())
            resp = errorReply("request must be a single-line JSON object");
        else
            resp = submit(doc.object());

        QByteArray out = QJsonDocument(resp).toJson(QJsonDocument::Compact);
        out.append('\n');
        if (!sendAll(fd, out.constData(), static_cast<size_t>(out.size())))
            return false;
    }

    if (buf.size() > kMaxLineBytes)
    {
        QByteArray out = QJsonDocument(errorReply("request line too long")).toJson(QJsonDocument::Compact);
        out.append('\n');
        sendAll(fd, out.constData(), static_cast<size_t>(out.size()));
        return false;
    }
    return true;
}

QJsonObject AgentIPC::submit(const QJsonObject& req)
{
    std::future<QJsonObject> fut;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping) return errorReply("shutting down");
        queue.push_back(Request{req, {}});
        fut = queue.back().resp.get_future();
    }
    queueCond.notify_all();

    while (fut.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready)
    {
        if (stopping) return errorReply("shutting down");
    }
    return fut.get();
}

// ---------------------------------------------------------------------------
// emulator thread

void AgentIPC::waitForRequests(int timeoutMs)
{
    std::unique_lock<std::mutex> lock(queueMutex);
    queueCond.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                       [this] { return !queue.empty() || stopping.load(); });
}

void AgentIPC::drain(EmuThread* thread)
{
    std::deque<Request> work;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (queue.empty()) return;
        work.swap(queue);
    }

    for (Request& r : work)
    {
        QJsonObject resp;
        try
        {
            resp = execute(thread, r.req);
        }
        catch (const std::exception& e)
        {
            qWarning("AgentIPC: command failed: %s", e.what());
            resp = errorReply("internal error");
        }
        if (r.req.contains("id"))
            resp.insert("id", r.req.value("id"));
        r.resp.set_value(resp);
    }
}

void AgentIPC::applyInputOverride(NDS& nds)
{
    if (!overrideActive) return;
    nds.SetKeyMask(overrideMask);
    if (overrideTouch)
        nds.TouchScreen(overrideTouchX, overrideTouchY);
    else
        nds.ReleaseScreen();
}

QJsonObject AgentIPC::execute(EmuThread* thread, const QJsonObject& req)
{
    const QString cmd = req.value("cmd").toString();

    if (cmd == "ping")   return cmdPing(thread);
    if (cmd == "pause")  return cmdPause(thread);
    if (cmd == "input")  return cmdInput(req);

    if (cmd != "screenshot" && cmd != "resume" && cmd != "step" && cmd != "read_mem" &&
        cmd != "write_mem" && cmd != "regs" && cmd != "savestate" && cmd != "reset")
        return errorReply("unknown command");

    // Everything below needs a running console.
    if (!thread->emuActive || !emuInstance->nds)
        return errorReply("no emulation active");

    if (cmd == "screenshot") return cmdScreenshot(req);
    if (cmd == "resume")     return cmdResume(thread);
    if (cmd == "step")       return cmdStep(thread, req);
    if (cmd == "read_mem")   return cmdReadMem(req);
    if (cmd == "write_mem")  return cmdWriteMem(req);
    if (cmd == "regs")       return cmdRegs(req);
    if (cmd == "savestate")  return cmdSavestate(thread, req);
    return cmdReset(thread);
}

QJsonObject AgentIPC::cmdPing(EmuThread* thread)
{
    const bool paused = thread->emuStatus == EmuThread::emuStatus_Paused;
    const bool running = thread->emuActive && !paused;
    const qint64 cycle = emuInstance->nds ? static_cast<qint64>(emuInstance->nds->NumFrames) : 0;
    return QJsonObject{
        {"ok", true},
        {"running", running},
        {"paused", paused},
        {"cycle", cycle},
    };
}

QJsonObject AgentIPC::cmdScreenshot(const QJsonObject& req)
{
    const QString path = req.value("path").toString();
    if (path.isEmpty())
        return errorReply("missing 'path'");

    void* top = nullptr;
    void* bottom = nullptr;
    if (!emuInstance->nds->GPU.GetFramebuffers(&top, &bottom) || !top || !bottom)
        return errorReply("screenshot needs the software renderer");

    // Framebuffers are 256x192, 32-bit 0xFFRRGGBB, as used by ScreenPanelNative.
    QImage img(256, 384, QImage::Format_RGB32);
    for (int y = 0; y < 192; y++)
    {
        std::memcpy(img.scanLine(y), static_cast<const u32*>(top) + y * 256, 256 * 4);
        std::memcpy(img.scanLine(192 + y), static_cast<const u32*>(bottom) + y * 256, 256 * 4);
    }

    if (!img.save(path, "PNG"))
    {
        qWarning("AgentIPC: could not write screenshot to %s", qPrintable(path));
        return errorReply("could not write PNG");
    }
    return QJsonObject{{"ok", true}, {"path", path}, {"width", 256}, {"height", 384}};
}

QJsonObject AgentIPC::cmdPause(EmuThread* thread)
{
    if (thread->emuStatus != EmuThread::emuStatus_Paused)
    {
        thread->prevEmuStatus = thread->emuStatus;
        thread->emuStatus = EmuThread::emuStatus_Paused;
        thread->emuPauseStack = EmuThread::emuPauseStackPauseThreshold;
        emuInstance->audioDisable();
        emit thread->windowEmuPause(true);
        emuInstance->osdAddMessage(0, "Paused (IPC)");
    }
    return QJsonObject{{"ok", true}, {"paused", true}};
}

QJsonObject AgentIPC::cmdResume(EmuThread* thread)
{
    if (thread->emuStatus != EmuThread::emuStatus_Running)
    {
        thread->emuStatus = EmuThread::emuStatus_Running;
        thread->emuPauseStack = EmuThread::emuPauseStackRunning;
        emuInstance->audioEnable();
        emit thread->windowEmuPause(false);
        emuInstance->osdAddMessage(0, "Resumed (IPC)");
    }
    return QJsonObject{{"ok", true}, {"paused", false}};
}

QJsonObject AgentIPC::cmdStep(EmuThread* thread, const QJsonObject& req)
{
    const int frames = req.value("frames").toInt(1);
    if (frames < 1 || frames > kMaxStepFrames)
        return errorReply(QString("'frames' must be 1..%1").arg(kMaxStepFrames));

    cmdPause(thread);

    NDS* nds = emuInstance->nds;
    if (nds->GPU.GetRenderer().NeedsShaderCompile())
    {
        thread->compileShaders();
        if (nds->GPU.GetRenderer().NeedsShaderCompile())
            return errorReply("renderer is still compiling shaders, retry");
    }

    for (int i = 0; i < frames; i++)
    {
        // Same input application as the main loop, then the override.
        nds->SetKeyMask(emuInstance->inputMask);
        if (emuInstance->isTouching)
            nds->TouchScreen(emuInstance->touchX, emuInstance->touchY);
        else
            nds->ReleaseScreen();
        applyInputOverride(*nds);

        nds->RunFrame();
    }

    if (emuInstance->ndsSave) emuInstance->ndsSave->CheckFlush();
    if (emuInstance->gbaSave) emuInstance->gbaSave->CheckFlush();
    if (emuInstance->firmwareSave) emuInstance->firmwareSave->CheckFlush();

    emuInstance->drawScreen();
    emit thread->windowUpdate();

    return QJsonObject{
        {"ok", true},
        {"frames", frames},
        {"cycle", static_cast<qint64>(nds->NumFrames)},
        {"paused", true},
    };
}

QJsonObject AgentIPC::cmdInput(const QJsonObject& req)
{
    if (req.value("clear").toBool(false))
    {
        overrideActive = false;
        overrideTouch = false;
        overrideMask = 0xFFF;
        return QJsonObject{{"ok", true}, {"override", false}};
    }

    // Bit layout of EmuInstance::inputMask / NDS::SetKeyMask (active-low).
    static const struct { const char* name; int bit; } kButtons[] = {
        {"a", 0}, {"b", 1}, {"select", 2}, {"start", 3},
        {"right", 4}, {"left", 5}, {"up", 6}, {"down", 7},
        {"r", 8}, {"l", 9}, {"x", 10}, {"y", 11},
    };

    uint32_t pressed = 0;
    for (const QJsonValue& v : req.value("buttons").toArray())
    {
        const QString name = v.toString().toLower();
        bool found = false;
        for (const auto& b : kButtons)
        {
            if (name == b.name) { pressed |= 1u << b.bit; found = true; break; }
        }
        if (!found)
            return errorReply("unknown button: " + v.toString());
    }

    bool touch = false;
    uint16_t tx = 0, ty = 0;
    const QJsonValue t = req.value("touch");
    if (t.isArray())
    {
        const QJsonArray a = t.toArray();
        if (a.size() != 2 || !a[0].isDouble() || !a[1].isDouble())
            return errorReply("'touch' must be [x, y] or null");
        const int x = a[0].toInt(-1), y = a[1].toInt(-1);
        if (x < 0 || x > 255 || y < 0 || y > 191)
            return errorReply("'touch' out of range (x 0..255, y 0..191)");
        touch = true;
        tx = static_cast<uint16_t>(x);
        ty = static_cast<uint16_t>(y);
    }
    else if (!t.isNull() && !t.isUndefined())
    {
        return errorReply("'touch' must be [x, y] or null");
    }

    overrideActive = true;
    overrideMask = 0xFFF & ~pressed;
    overrideTouch = touch;
    overrideTouchX = tx;
    overrideTouchY = ty;

    QJsonObject resp{{"ok", true}, {"override", true}, {"mask", static_cast<int>(overrideMask)}};
    resp.insert("touch", touch ? QJsonValue(QJsonArray{int(tx), int(ty)}) : QJsonValue(QJsonValue::Null));
    return resp;
}

QJsonObject AgentIPC::cmdReadMem(const QJsonObject& req)
{
    uint32_t addr, size;
    bool arm9;
    if (!parseU32(req.value("addr"), addr)) return errorReply("invalid 'addr'");
    if (!parseU32(req.value("size"), size) || size == 0 || size > kMaxMemBytes)
        return errorReply("'size' must be 1..65536");
    if (!parseCpu(req, arm9)) return errorReply("'cpu' must be arm9 or arm7");

    NDS& nds = *emuInstance->nds;
    QByteArray bytes(static_cast<qsizetype>(size), '\0');
    for (uint32_t i = 0; i < size; i++)
    {
        const u32 a = addr + i; // wraps at 4 GB like the bus does
        bytes[i] = static_cast<char>(arm9 ? arm9DebugRead8(nds, a) : nds.ARM7Read8(a));
    }
    return QJsonObject{
        {"ok", true},
        {"addr", static_cast<qint64>(addr)},
        {"size", static_cast<qint64>(size)},
        {"hex", QString::fromLatin1(bytes.toHex())},
    };
}

QJsonObject AgentIPC::cmdWriteMem(const QJsonObject& req)
{
    uint32_t addr;
    bool arm9;
    if (!parseU32(req.value("addr"), addr)) return errorReply("invalid 'addr'");
    if (!parseCpu(req, arm9)) return errorReply("'cpu' must be arm9 or arm7");

    const QString hex = req.value("hex").toString();
    if (hex.isEmpty() || !isHexString(hex))
        return errorReply("'hex' must be a non-empty even-length hex string");
    const QByteArray bytes = QByteArray::fromHex(hex.toLatin1());
    if (bytes.size() > static_cast<qsizetype>(kMaxMemBytes))
        return errorReply("write is limited to 65536 bytes");

    NDS& nds = *emuInstance->nds;
    for (qsizetype i = 0; i < bytes.size(); i++)
    {
        const u32 a = addr + static_cast<u32>(i);
        const u8 v = static_cast<u8>(bytes[i]);
        if (arm9) arm9DebugWrite8(nds, a, v);
        else nds.ARM7Write8(a, v);
    }
    return QJsonObject{{"ok", true}, {"written", static_cast<qint64>(bytes.size())}};
}

QJsonObject AgentIPC::cmdRegs(const QJsonObject& req)
{
    bool arm9;
    if (!parseCpu(req, arm9)) return errorReply("'cpu' must be arm9 or arm7");

    NDS& nds = *emuInstance->nds;
    const ARM& cpu = arm9 ? static_cast<const ARM&>(nds.ARM9) : static_cast<const ARM&>(nds.ARM7);

    QJsonObject resp{{"ok", true}, {"cpu", arm9 ? "arm9" : "arm7"}};
    for (int i = 0; i < 16; i++)
        resp.insert(QString("r%1").arg(i), static_cast<qint64>(cpu.R[i]));
    resp.insert("cpsr", static_cast<qint64>(cpu.CPSR));
    return resp;
}

QJsonObject AgentIPC::cmdSavestate(EmuThread* thread, const QJsonObject& req)
{
    const QString action = req.value("action").toString();
    const QString path = req.value("path").toString();
    if (path.isEmpty()) return errorReply("missing 'path'");

    bool ok;
    if (action == "save")
        ok = emuInstance->saveState(path.toStdString());
    else if (action == "load")
        ok = emuInstance->loadState(path.toStdString());
    else
        return errorReply("'action' must be save or load");

    if (!ok)
    {
        qWarning("AgentIPC: savestate %s failed for %s", qPrintable(action), qPrintable(path));
        return errorReply(action == "save" ? "could not save state" : "could not load state");
    }

    if (action == "load")
    {
        emuInstance->drawScreen();
        emit thread->windowUpdate();
    }
    return QJsonObject{{"ok", true}, {"action", action}, {"path", path}};
}

QJsonObject AgentIPC::cmdReset(EmuThread* thread)
{
    // Unlike the UI reset, keep the current paused/running state so a
    // test can reset and then step deterministically.
    emuInstance->reset();
    emuInstance->drawScreen();
    emit thread->windowEmuReset();
    emuInstance->osdAddMessage(0, "Reset (IPC)");

    const bool paused = thread->emuStatus == EmuThread::emuStatus_Paused;
    return QJsonObject{{"ok", true}, {"paused", paused}};
}
