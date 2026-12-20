// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <charconv>
#include <exception>
#include <functional>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <fstream>
#include <chrono>
#include <mutex>
#include <optional>
#include <fmt/format.h>

#include "yuzu/debugger/data_analyst.h"
#include "yuzu/uisettings.h"
#include "yuzu/bootmanager.h"

#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/frontend/graphics_context.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "core/memory.h"
#include "core/memory/memory_sniffer.h"
#include "core/memory/brace_script/brace_script_interpreter.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/kernel/k_thread.h"
#include "core/file_sys/savedata_factory.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/drivers/mouse.h"
#include "input_common/drivers/touch_screen.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"
#include "common/hex_util.h"
#include "common/fs/path_util.h"
#include "common/fs/fs.h"
#include "main.h"

#include <QDir>
#include <QFileDialog>
#include <QHostAddress>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageBox>
#include <QMetaObject>
#include <QNetworkProxy>
#include <QPointer>
#include <QRandomGenerator>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QThread>

#include "common/logging/log.h"
#include "common/scope_exit.h"

namespace {
std::mutex log_widget_mutex;
DataAnalystWidget* log_widget = nullptr;

void DispatchLogToView(std::string message, Qt::ConnectionType connection_type) {
    std::unique_lock lock{log_widget_mutex};
    auto* widget = log_widget;
    if (!widget) {
        return;
    }
    if (connection_type == Qt::AutoConnection && QThread::currentThread() == widget->thread()) {
        lock.unlock();
        widget->AddLog(message);
        return;
    }
    QMetaObject::invokeMethod(widget, [widget, _message = std::move(message)] {
        widget->AddLog(_message);
    }, Qt::QueuedConnection);
}
} // namespace

namespace {

struct LocalDslCommandState {
    std::atomic_bool pending{false};
    std::atomic_bool stopping{false};
};

class LocalDslWorker : public QObject {
public:
    using ExecuteCommand = std::function<void(std::string)>;

    LocalDslWorker(DataAnalystWidget& widget_, ExecuteCommand execute_,
                   std::shared_ptr<LocalDslCommandState> command_state_)
        : widget(widget_), execute(std::move(execute_)), command_state(std::move(command_state_)) {
        connect(&server, &QLocalServer::newConnection, this, [this] {
            while (auto* socket = server.nextPendingConnection()) {
                AcceptConnection(*socket, false);
            }
        });
        connect(&tcp_server, &QTcpServer::newConnection, this, [this] {
            while (auto* socket = tcp_server.nextPendingConnection()) {
                AcceptConnection(*socket, true);
            }
        });
    }

    void Listen(u16 port) {
        if (command_state->stopping.load()) {
            return;
        }
        directory.emplace(QDir(QDir::tempPath()).filePath(QStringLiteral("yuzu-dsl-XXXXXX")));
        if (!directory->isValid()) {
            LOG_ERROR(Frontend, "Cannot create private DSL socket directory: {}",
                      directory->errorString().toStdString());
            return;
        }
        server.setSocketOptions(QLocalServer::UserAccessOption);
        server.setMaxPendingConnections(1);
        if (!server.listen(directory->filePath(QStringLiteral("cmd.sock")))) {
            LOG_ERROR(Frontend, "Cannot listen for local DSL commands: {}",
                      server.errorString().toStdString());
            return;
        }
        LOG_INFO(Frontend, "Local DSL socket: {}", server.fullServerName().toStdString());

        std::array<quint32, 8> random_words{};
        QRandomGenerator::system()->generate(random_words.begin(), random_words.end());
        token = QByteArray(reinterpret_cast<const char*>(random_words.data()), sizeof(random_words))
                    .toHex();
        tcp_server.setProxy(QNetworkProxy::NoProxy);
        tcp_server.setMaxPendingConnections(1);
        if (!tcp_server.listen(QHostAddress::LocalHost, port)) {
            LOG_ERROR(Frontend, "Cannot listen for local DSL commands on 127.0.0.1:{}: {}", port,
                      tcp_server.errorString().toStdString());
            return;
        }

        token_file.setFileTemplate(directory->filePath(QStringLiteral("tcp-token-XXXXXX")));
        if (!token_file.open() || !token_file.setPermissions(QFile::ReadOwner | QFile::WriteOwner) ||
            token_file.write(token) != token.size() || !token_file.flush()) {
            LOG_ERROR(Frontend, "Cannot create the private DSL token file: {}",
                      token_file.errorString().toStdString());
            tcp_server.close();
            return;
        }
        token_file.close();
        LOG_INFO(Frontend, "Local DSL TCP: 127.0.0.1:{}", tcp_server.serverPort());
        LOG_INFO(Frontend, "Local DSL token file: {}", token_file.fileName().toStdString());
    }

private:
    static constexpr qint64 MaxCommandSize = 64 * 1024;

    static void Reply(QLocalSocket& socket, const QByteArray& status) {
        socket.write(status);
        socket.disconnectFromServer();
    }

    static void Reply(QTcpSocket& socket, const QByteArray& status) {
        socket.write(status);
        socket.disconnectFromHost();
    }

    template <typename Socket>
    void AcceptConnection(Socket& socket, bool tcp) {
        connect(&socket, &Socket::disconnected, this, [this, connection = &socket] {
            if (client == connection) {
                client.clear();
            }
            connection->deleteLater();
        });
        if (command_state->stopping.load()) {
            Reply(socket, "ERR shutting down\n");
            return;
        }
        if (client || command_state->pending.load()) {
            Reply(socket, "ERR busy\n");
            return;
        }
        client = &socket;
        const qint64 limit = MaxCommandSize + (tcp ? token.size() + 1 : 0);
        socket.setReadBufferSize(limit + 1);
        connect(&socket, &QIODevice::readyRead, this,
                [this, &socket, tcp, limit] { ReadCommand(socket, tcp, limit); });
        QTimer::singleShot(5000, &socket, [&socket] {
            if (socket.state() == Socket::ConnectedState) {
                Reply(socket, "ERR timeout waiting for command\n");
            }
        });
        ReadCommand(socket, tcp, limit);
    }

    template <typename Socket>
    void ReadCommand(Socket& socket, bool tcp, qint64 limit) {
        if (socket.state() != Socket::ConnectedState) {
            return;
        }
        if (!socket.canReadLine()) {
            if (socket.bytesAvailable() > limit) {
                Reply(socket, "ERR command too long\n");
            }
            return;
        }
        auto line = socket.readLine(limit + 2);
        if (!line.endsWith('\n') || line.size() > limit + 1) {
            Reply(socket, "ERR command too long\n");
            return;
        }
        line.chop(1);
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        if (tcp) {
            const auto length = token.size();
            if (line.size() <= length || line.at(length) != ' ' || !MatchesToken(line)) {
                Reply(socket, "ERR unauthorized\n");
                return;
            }
            line.remove(0, length + 1);
        }
        if (line.trimmed().isEmpty() || line.contains('\0') || socket.bytesAvailable() != 0) {
            Reply(socket, "ERR expected one nonempty command per connection\n");
            return;
        }

        if (command_state->stopping.load()) {
            Reply(socket, "ERR shutting down\n");
            return;
        }

        // Only the worker reserves the single slot; the GUI releases it after Exec returns.
        command_state->pending.store(true);
        const bool posted = QMetaObject::invokeMethod(
            &widget,
            [state = command_state, run = execute, command = line.toStdString()]() mutable {
                SCOPE_EXIT { state->pending.store(false); };
                if (state->stopping.load()) {
                    return;
                }
                try {
                    run(std::move(command));
                } catch (const std::exception& e) {
                    LOG_ERROR(Frontend, "Local DSL command failed: {}", e.what());
                }
            },
            Qt::QueuedConnection);
        if (!posted) {
            command_state->pending.store(false);
            Reply(socket, "ERR could not dispatch command\n");
            return;
        }
        // Acknowledge enqueueing, not execution or script completion.
        Reply(socket, "OK dispatched\n");
    }

    bool MatchesToken(const QByteArray& line) const {
        unsigned int difference = 0;
        for (decltype(token.size()) i = 0; i < token.size(); ++i) {
            difference |= static_cast<unsigned char>(line.at(i) ^ token.at(i));
        }
        return difference == 0;
    }

    DataAnalystWidget& widget;
    ExecuteCommand execute;
    std::shared_ptr<LocalDslCommandState> command_state;
    std::optional<QTemporaryDir> directory;
    QTemporaryFile token_file{this};
    QByteArray token;
    QPointer<QIODevice> client;
    QLocalServer server{this};
    QTcpServer tcp_server{this};
};

} // namespace

class LocalDslServer {
public:
    LocalDslServer(DataAnalystWidget& widget, u16 port, LocalDslWorker::ExecuteCommand execute) {
        auto* worker = new LocalDslWorker(widget, std::move(execute), command_state);
        worker->moveToThread(&thread);
        thread.setObjectName(QStringLiteral("Local DSL I/O"));
        QObject::connect(&thread, &QThread::started, worker, [worker, port] { worker->Listen(port); },
                         Qt::QueuedConnection);
        QObject::connect(&thread, &QThread::finished, worker, &QObject::deleteLater);
        thread.start();
    }

    ~LocalDslServer() {
        command_state->stopping.store(true);
        // The worker never waits for GUI work, so it can be joined from the GUI thread.
        thread.quit();
        thread.wait();
    }

private:
    std::shared_ptr<LocalDslCommandState> command_state = std::make_shared<LocalDslCommandState>();
    QThread thread;
};

namespace Core {
    struct MainThreadCaller::Impl {
        /// Request a host GPU memory flush from the CPU.
        template <typename Func>
        [[nodiscard]] u64 RequestSyncOperation(Func&& action) {
            std::unique_lock lck{ sync_request_mutex };
            const u64 fence = ++last_sync_fence;
            sync_requests.emplace_back(action);
            return fence;
        }

        /// Obtains current flush request fence id.
        [[nodiscard]] u64 CurrentSyncRequestFence() const {
            return current_sync_fence.load(std::memory_order_relaxed);
        }

        void WaitForSyncOperation(const u64 fence) {
            std::unique_lock lck{ sync_request_mutex };
            sync_request_cv.wait(lck, [this, fence] { return CurrentSyncRequestFence() >= fence; });
        }

        void TickWork() {
            std::unique_lock lck{ sync_request_mutex };
            while (!sync_requests.empty()) {
                auto request = std::move(sync_requests.front());
                sync_requests.pop_front();

                sync_request_mutex.unlock();
                request();
                current_sync_fence.fetch_add(1, std::memory_order_release);
                sync_request_mutex.lock();
                sync_request_cv.notify_all();
            }
        }

        std::condition_variable sync_cv;

        std::list<std::function<void()>> sync_requests;
        std::atomic<u64> current_sync_fence{};
        u64 last_sync_fence{};
        std::mutex sync_request_mutex;
        std::condition_variable sync_request_cv;
    };

    MainThreadCaller g_MainThreadCaller;

    MainThreadCaller::MainThreadCaller():impl(nullptr) {

    }
    void MainThreadCaller::Init(DataAnalystWidget& widget) {
        impl = std::make_unique<Impl>();
        std::scoped_lock lock{log_widget_mutex};
        log_widget = &widget;
    }
    void MainThreadCaller::TickWork() {
        if (impl)
            impl->TickWork();
    }
    void MainThreadCaller::SyncLogToView(const std::string& info)const {
        DispatchLogToView(info, Qt::AutoConnection);
    }
    void MainThreadCaller::RequestLogToView(std::string&& msg) {
        DispatchLogToView(std::move(msg), Qt::QueuedConnection);
    }
    std::vector<int64_t>* ReadThreadRegisters(const Kernel::KThread* pThread) {
        auto&& ctx = pThread->GetContext();
        auto* pRegs = new std::vector<int64_t>();
        auto&& regs = *pRegs;
        for (auto&& r : ctx.r) {
            regs.push_back(r);
        }
        regs.push_back(ctx.fp);
        regs.push_back(ctx.lr);
        regs.push_back(ctx.sp);
        regs.push_back(ctx.pc);
        u64 pstate = ctx.pstate;
        u64 padding = ctx.padding;
        uint64_t pstate_and_padding = pstate | (padding << 32);
        regs.push_back(pstate_and_padding);
        for (auto&& v : ctx.v) {
            u64 lv = v[0];
            u64 hv = v[1];
            regs.push_back(lv);
            regs.push_back(hv);
        }
        u64 fpcr = ctx.fpcr;
        u64 fpsr = ctx.fpsr;
        uint64_t fpcr_and_fpsr = fpcr | (fpsr << 32);
        regs.push_back(fpcr_and_fpsr);
        regs.push_back(ctx.tpidr);
        return pRegs;
    }
    void MainThreadCaller::RequestSyncCallback(const Kernel::KThread* pThread) {
        if (impl) {
            auto* pRegs = ReadThreadRegisters(pThread);
            u64 fence = impl->RequestSyncOperation([pThread, pRegs]() {
                uint64_t pthread = reinterpret_cast<uint64_t>(pThread);
                BraceScriptInterpreter::MessageArgs args;
                args.push_back(pthread);
                args.push_back(std::shared_ptr<void>(pRegs));
                BraceScriptInterpreter::RunCallback("breakpoint", std::move(args));
            });
            impl->WaitForSyncOperation(fence);
        }
    }
    void MainThreadCaller::RequestSyncCallback(int watchType, uint64_t addr, const Kernel::KThread* pThread) {
        if (impl) {
            auto* pRegs = ReadThreadRegisters(pThread);
            u64 fence = impl->RequestSyncOperation([watchType, addr, pThread, pRegs]() {
                uint64_t pthread = reinterpret_cast<uint64_t>(pThread);
                BraceScriptInterpreter::MessageArgs args;
                args.push_back(watchType);
                args.push_back(addr);
                args.push_back(pthread);
                args.push_back(std::shared_ptr<void>(pRegs));
                BraceScriptInterpreter::RunCallback("watchpoint", std::move(args));
            });
            impl->WaitForSyncOperation(fence);
        }
    }
    void MainThreadCaller::RequestSyncCallback(int watchType, uint64_t addr, std::size_t size, const Kernel::KThread* pThread) {
        if (impl) {
            auto* pRegs = ReadThreadRegisters(pThread);
            u64 fence = impl->RequestSyncOperation([watchType, addr, size, pThread, pRegs]() {
                uint64_t pthread = reinterpret_cast<uint64_t>(pThread);
                BraceScriptInterpreter::MessageArgs args;
                args.push_back(watchType);
                args.push_back(addr);
                args.push_back(size);
                args.push_back(pthread);
                args.push_back(std::shared_ptr<void>(pRegs));
                BraceScriptInterpreter::RunCallback("watchpoint_range", std::move(args));
            });
            impl->WaitForSyncOperation(fence);
        }
    }
}

class BraceApiProvider : public BraceScriptInterpreter::IBraceScriptApiProvider {
public:
    BraceApiProvider(DataAnalystWidget& widget) :m_Widget(widget) {
    }
    virtual ~BraceApiProvider() = default;
public:
    virtual void LogToView(const std::string& info)const override {
        if (QThread::currentThread() == m_Widget.thread() && m_Widget.localDslServer) {
            LOG_INFO(Frontend, "Brace DSL: {}", info);
        }
        m_Widget.AddLog(info);
    }
    virtual bool ExecCommand(std::string&& cmd, std::string&& arg)const override {
        {
            std::stringstream ss;
            ss << "command: " << cmd;
            if (arg.length() > 0) {
                ss << " " << arg;
            }
            m_Widget.AddLog(ss.str());
        }

        if (cmd == "help") {
            m_Widget.ShowHelp(arg);
            return true;
        }
        else if (cmd == "screenshot" && arg.empty()) {
            m_Widget.SaveScreenshot();
            return true;
        }
        else if (cmd == "presentdiag") {
            if (!arg.empty()) {
                LogToView("presentdiag takes no arguments");
            } else if (!m_Widget.GetSystem().IsPoweredOn()) {
                LogToView("presentdiag requires a running Vulkan game");
            } else if (!m_Widget.GetSystem().Renderer().RequestPresentDiagnostic()) {
                LogToView("presentdiag is already pending or unsupported by this renderer");
            } else {
                LogToView("presentdiag armed for the next displayed frame; see yuzu log for results");
            }
            return true;
        }
        else if (cmd == "scenediag") {
            u32 first_pass = 1;
            u64 fragment_hash = 0;
            u32 descriptor = 0;
            std::istringstream args{arg};
            std::string pass_arg, hash_arg, descriptor_arg, extra;
            const auto parse = [](std::string_view text, auto& value, int base) {
                if (base == 16 && (text.starts_with("0x") || text.starts_with("0X"))) {
                    text.remove_prefix(2);
                }
                const auto end = text.data() + text.size();
                const auto [ptr, ec] = std::from_chars(text.data(), end, value, base);
                return ec == std::errc{} && ptr == end;
            };
            if ((args >> pass_arg) &&
                (!parse(pass_arg, first_pass, 10) || first_pass == 0 || first_pass > 2048 ||
                 ((args >> hash_arg) &&
                  (!parse(hash_arg, fragment_hash, 16) || fragment_hash == 0 ||
                   !(args >> descriptor_arg) || !parse(descriptor_arg, descriptor, 10) ||
                   (args >> extra))))) {
                LogToView("scenediag [first_pass (1-2048) [fragment_hash (hex) descriptor]]");
                return true;
            }
            if (!m_Widget.GetSystem().IsPoweredOn()) {
                LogToView("scenediag requires a running Vulkan game");
            } else if (!m_Widget.GetSystem().Renderer().RequestSceneDiagnostic(
                           first_pass, fragment_hash, descriptor)) {
                LogToView("scenediag is already pending or unsupported by this renderer");
            } else {
                LogToView("scenediag armed for the next complete frame interval; see screenshots and yuzu log");
            }
            return true;
        }
        else if (cmd == "start") {
            m_Widget.StartGame();
            return true;
        }
        else if (cmd == "pause") {
            m_Widget.PauseGame();
            return true;
        }
        else if (cmd == "stop") {
            m_Widget.StopGame();
            return true;
        }
        else if (cmd == "restart") {
            m_Widget.RestartGame();
            return true;
        }
        else if (cmd == "enablesniffer") {
            m_Widget.EnableSniffer();
            return true;
        }
        else if (cmd == "disablesniffer") {
            m_Widget.DisableSniffer();
            return true;
        }
        else if (cmd == "refresh") {
            m_Widget.RefreshResultList(arg.c_str());
            return true;
        }
        else if (cmd == "showall") {
            m_Widget.RefreshResultList(arg.c_str(), true);
            return true;
        }
        else if (cmd == "clearall") {
            auto&& system = m_Widget.GetSystem();
            auto&& sniffer = system.MemorySniffer();
            sniffer.ClearAll();
            m_Widget.ClearResultList();
            return true;
        }
        else if (cmd == "setsniffingscope") {
            m_Widget.SetSniffingScope(arg);
            return true;
        }
        else if (cmd == "clearlist") {
            m_Widget.ClearResultList();
            return true;
        }
        else if (cmd == "savelist") {
            m_Widget.SaveResultList(arg);
            return true;
        }
        else if (cmd == "setmaxlist") {
            m_Widget.maxResultList = std::stoi(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "setmaxrecords") {
            m_Widget.maxRecords = std::stoi(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "setmaxhistories") {
            m_Widget.maxHistories = std::stoi(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "setmaxrollbacks") {
            m_Widget.maxRollbacks = std::stoi(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "enablecapture") {
            m_Widget.captureEnabled = true;
            return true;
        }
        else if (cmd == "disablecapture") {
            m_Widget.captureEnabled = false;
            return true;
        }
        else if (cmd == "captureinterval") {
            m_Widget.screenCaptureInterval = std::stoi(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "logcapturetime") {
            m_Widget.logCaptureTimeConsuming = true;
            return true;
        }
        else if (cmd == "dontlogcapturetime") {
            m_Widget.logCaptureTimeConsuming = false;
            return true;
        }
        else if (cmd == "showbutton") {
            m_Widget.ShowButtonParam(std::stoi(arg, nullptr, 0));
            return true;
        }
        else if (cmd == "showstick") {
            m_Widget.ShowStickParam(std::stoi(arg, nullptr, 0));
            return true;
        }
        else if (cmd == "showmotion") {
            m_Widget.ShowMotionParam(std::stoi(arg, nullptr, 0));
            return true;
        }
        else if (cmd == "showinput") {
            m_Widget.ShowInputState();
            return true;
        }
        else if (cmd == "dumpshaderinfo") {
            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestDumpShaderInfo(std::move(arg));
            return true;
        }
        else if (cmd == "setpolygonmodeline") {
            VideoCore::g_IsPolygonModeLine = arg == "true" || (std::isdigit(arg[0]) && std::stoi(arg, nullptr, 0) != 0);
            return true;
        }
        else if (cmd == "setminvertexnum") {
            VideoCore::g_LineModeMinVertexNum = std::stoul(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "setmaxvertexnum") {
            VideoCore::g_LineModeMaxVertexNum = std::stoul(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "setmindrawcount") {
            VideoCore::g_LineModeMinDrawCount = std::stoul(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "setmaxdrawcount") {
            VideoCore::g_LineModeMaxDrawCount = std::stoul(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "addvshash") {
            uint64_t hash = std::stoull(arg, nullptr, 0);

            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestAddVsHash(hash);
            return true;
        }
        else if (cmd == "removevshash") {
            uint64_t hash = std::stoull(arg, nullptr, 0);

            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestRemoveVsHash(hash);
            return true;
        }
        else if (cmd == "clearvshashes") {
            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestClearVsHashes();
            return true;
        }
        else if (cmd == "addpshash") {
            uint64_t hash = std::stoull(arg, nullptr, 0);

            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestAddPsHash(hash);
            return true;
        }
        else if (cmd == "removepshash") {
            uint64_t hash = std::stoull(arg, nullptr, 0);

            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestRemovePsHash(hash);
            return true;
        }
        else if (cmd == "clearpshashes") {
            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestClearPsHashes();
            return true;
        }
        else if (cmd == "setlinemodelogframecount") {
            VideoCore::g_LineModeLogFrameCount = std::stoi(arg, nullptr, 0);
            return true;
        }
        else if (cmd == "requestlinemodelog") {
            VideoCore::g_LineModeLogRequest = true;
            return true;
        }
        else if (cmd == "requestpipelinedebugargs") {
            auto&& system = m_Widget.GetSystem();
            if (system.ApplicationProcess() == nullptr) {
                m_Widget.AddLog("game isn't running.");
                return true;
            }
            auto& gpu = system.GPU();
            gpu.RequestPipelineDebugArgs();
            return true;
        }
        else {
            auto&& system = m_Widget.GetSystem();
            auto&& sniffer = system.MemorySniffer();
            return sniffer.Exec(cmd, arg);
        }
    }
    virtual Core::System& GetSystem(void)const override {
        auto&& system = m_Widget.GetSystem();
        return system;
    }
    virtual std::filesystem::path GetYuzuPath()const override {
        return m_Widget.GetYuzuPath();
    }
    virtual std::filesystem::path GetLogPath() const override {
        return m_Widget.GetLogPath();
    }
    virtual std::filesystem::path GetModLoadPath()const override {
        return m_Widget.GetModLoadPath();
    }
    virtual std::filesystem::path GetGameSavePath(int user_index)const override {
        return m_Widget.GetGameSavePath(user_index);
    }
    virtual void ShowUI(int index, int flags)const override {
        switch (index) {
        case 0:
            m_Widget.scriptInputLabel->hide();
            m_Widget.scriptInputEdit->hide();
            if (flags & 0x01) {
                m_Widget.scriptInputLabel->show();
            }
            if (flags & 0x02) {
                m_Widget.scriptInputEdit->show();
            }
            break;
        case 1:
            m_Widget.scriptBtn1->hide();
            m_Widget.scriptBtn2->hide();
            m_Widget.scriptBtn3->hide();
            m_Widget.scriptBtn4->hide();
            if (flags & 0x01) {
                m_Widget.scriptBtn1->show();
            }
            if (flags & 0x02) {
                m_Widget.scriptBtn2->show();
            }
            if (flags & 0x04) {
                m_Widget.scriptBtn3->show();
            }
            if (flags & 0x08) {
                m_Widget.scriptBtn4->show();
            }
            break;
        }
    }
    virtual std::string GetScriptInput(void)const override {
        std::string txt = m_Widget.scriptInputEdit->text().toStdString();
        return txt;
    }
    virtual void SetScriptInputLabel(const std::string& label)const override {
        m_Widget.scriptInputLabel->setText(m_Widget.tr(label.c_str()));
    }
    virtual void SetScriptBtnCaption(int index, const std::string& caption)const override {
        QPushButton* btns[] = { m_Widget.scriptBtn1, m_Widget.scriptBtn2, m_Widget.scriptBtn3, m_Widget.scriptBtn4 };
        if (index >= 0 && index < static_cast<int>(sizeof(btns) / sizeof(QPushButton*))) {
            btns[index]->setText(m_Widget.tr(caption.c_str()));
        }
    }
    virtual uint32_t GetPixel(int x, int y)const override {
        return m_Widget.GetPixel(x, y);
    }
    virtual bool GetCursorPos(int& x, int& y)const override {
        return m_Widget.GetCursorPos(x, y);
    }
    virtual bool GetScreenSize(int& x, int& y)const override {
        return m_Widget.GetScreenSize(x, y);
    }
    virtual std::string ReadButtonParam(int index)const override {
        return m_Widget.ReadButtonParam(index);
    }
    virtual std::string ReadStickParam(int index)const override {
        return m_Widget.ReadStickParam(index);
    }
    virtual std::string ReadMotionParam(int index)const override {
        return m_Widget.ReadMotionParam(index);
    }
    virtual void ReadParamPackage(const std::string& str)const override {
        m_Widget.ReadParamPackage(str);
    }
    virtual bool HasParam(const std::string& key)const override {
        return m_Widget.HasParam(key);
    }
    virtual int GetIntParam(const std::string& key, int def)const override {
        return m_Widget.GetIntParam(key, def);
    }
    virtual float GetFloatParam(const std::string& key, float def)const override {
        return m_Widget.GetFloatParam(key, def);
    }
    virtual std::string GetStrParam(const std::string& key, const std::string& def)const override {
        return m_Widget.GetStrParam(key, def);
    }
    virtual void KeyPress(int modifier, int key)const override {
        m_Widget.KeyPress(modifier, key);
    }
    virtual void KeyRelease(int modifier, int key)const override {
        m_Widget.KeyRelease(modifier, key);
    }
    virtual void MousePress(int x, int y, int button)const override {
        m_Widget.MousePress(x, y, button);
    }
    virtual void MouseRelease(int button)const override {
        m_Widget.MouseRelease(button);
    }
    virtual void MouseMove(int x, int y)const override {
        m_Widget.MouseMove(x, y);
    }
    virtual void MouseWheelChange(int x, int y)const override {
        m_Widget.MouseWheelChange(x, y);
    }
    virtual void TouchPress(int x, int y, int id)const override {
        m_Widget.TouchPress(x, y, id);
    }
    virtual void TouchUpdateBegin()const override {
        m_Widget.TouchUpdateBegin();
    }
    virtual void TouchMove(int x, int y, int id)const override {
        m_Widget.TouchMove(x, y, id);
    }
    virtual void TouchUpdateEnd()const override {
        m_Widget.TouchUpdateEnd();
    }
    virtual void TouchEnd()const override {
        m_Widget.TouchEnd();
    }
    virtual bool GetButtonState(int button_id)const override {
        return m_Widget.GetButtonState(button_id);
    }
    virtual void SetButtonState(std::size_t player_index, int button_id, bool value)const override {
        m_Widget.SetButtonState(player_index, button_id, value);
    }
    virtual void SetStickPosition(std::size_t player_index, int axis_id, float x_value, float y_value)const override {
        m_Widget.SetStickPosition(player_index, axis_id, x_value, y_value);
    }
    virtual void SetMotionState(std::size_t player_index, u64 delta_timestamp, float gyro_x, float gyro_y,
        float gyro_z, float accel_x, float accel_y, float accel_z)const override {
        m_Widget.SetMotionState(player_index, delta_timestamp, gyro_x, gyro_y, gyro_z, accel_x, accel_y, accel_z);
    }
    virtual void ReplaceSourceShader(uint64_t hash, int stage, std::string&& code)const override {
        auto&& system = m_Widget.GetSystem();
        if (system.ApplicationProcess() == nullptr) {
            m_Widget.AddLog("game isn't running.");
            return;
        }
        auto&& gpu = system.GPU();
        gpu.RequestReplaceSourceShader(hash, stage, std::move(code));
    }
    virtual void ReplaceSpirvShader(uint64_t hash, int stage, std::vector<uint32_t>&& code)const override {
        auto&& system = m_Widget.GetSystem();
        if (system.ApplicationProcess() == nullptr) {
            m_Widget.AddLog("game isn't running.");
            return;
        }
        auto&& gpu = system.GPU();
        gpu.RequestReplaceSpirvShader(hash, stage, std::move(code));
    }
private:
    DataAnalystWidget& m_Widget;
};

void DataAnalystWidget::InitCmdDocs() {
    //in DataAnalyst
    cmdDocs.emplace("help", "help filter, show commands and apis");
    cmdDocs.emplace("screenshot", "screenshot, save a built-in screenshot without a dialog");
    cmdDocs.emplace("presentdiag", "presentdiag, capture same-frame Vulkan display sources, composition, and two diagnostic probes");
    cmdDocs.emplace("scenediag", "scenediag [first_pass [fragment_hash descriptor]], capture Vulkan color attachments and trace bindings; optionally read texture element 0 before a matching pass");
    cmdDocs.emplace("start", "start, start or continue game, same as menu");
    cmdDocs.emplace("pause", "pause, pause game, same as menu");
    cmdDocs.emplace("stop", "stop, stop game, same as menu but no confirm");
    cmdDocs.emplace("restart", "restart, restart game, same as menu but no confirm");
    cmdDocs.emplace("enablesniffer", "enablesniffer");
    cmdDocs.emplace("disablesniffer", "disablesniffer");
    cmdDocs.emplace("refresh", "refresh tag, refresh output list");
    cmdDocs.emplace("showall", "showall tag, show all output list");
    cmdDocs.emplace("clearall", "clearall, clear all sniffer data and output list");
    cmdDocs.emplace("setsniffingscope", "setsniffingscope section_key, set sniffing scope with memory section key (id or name)");
    cmdDocs.emplace("clearlist", "clearlist, clear output list");
    cmdDocs.emplace("savelist", "savelist file, save output list");
    cmdDocs.emplace("setmaxlist", "setmaxlist ct, set max output list count");
    cmdDocs.emplace("setmaxrecords", "setmaxrecords ct, set sniffer records showed in output list, def 10");
    cmdDocs.emplace("setmaxhistories", "setmaxhistories ct, set sniffer history count showed in output list, def 10");
    cmdDocs.emplace("setmaxrollbacks", "setmaxrollbacks ct, set sniffer rollback count showed in output list, def 10");
    cmdDocs.emplace("enablecapture", "enablecapture, enable capture screen, capture current screen image to analysis");
    cmdDocs.emplace("disablecapture", "disablecapture, disable capture screen");
    cmdDocs.emplace("captureinterval", "captureinterval ms, capture screen interval time");
    cmdDocs.emplace("logcapturetime", "logcapturetime, log capture screen cost for profiling");
    cmdDocs.emplace("dontlogcapturetime", "dontlogcapturetime, close capture screen cost log");
    cmdDocs.emplace("showbutton", "showbutton index, show button param package");
    cmdDocs.emplace("showstick", "showstick index, show stick param package");
    cmdDocs.emplace("showmotion", "showmotion index, show motion param package");
    cmdDocs.emplace("showinput", "showinput, show gamepad input state");
    cmdDocs.emplace("dumpshaderinfo", "dumpshaderinfo file, request dump shader hash info");
    cmdDocs.emplace("setpolygonmodeline", "setpolygonmodeline 0_or_1, set line render mode");
    cmdDocs.emplace("setminvertexnum", "setminvertexnum num, set min vertex num for line render mode, open interval, def 6");
    cmdDocs.emplace("setmaxvertexnum", "setmaxvertexnum num, set max vertex num for line render mode, open interval, def 64");
    cmdDocs.emplace("setmindrawcount", "setmindrawcount num, set min drawcount for line render mode, for indirect draw, open interval, def 2");
    cmdDocs.emplace("setmaxdrawcount", "setmaxdrawcount num, set max drawcount for line render mode, for indirect draw, open interval, def 12");
    cmdDocs.emplace("addvshash", "addvshash hash, set vs hash for line render mode");
    cmdDocs.emplace("removevshash", "removevshash hash, remove vs hash for line render mode");
    cmdDocs.emplace("clearvshashes", "clearvshashes, clear all vs hashes for line render mode");
    cmdDocs.emplace("addpshash", "addpshash hash, set ps hash for line render mode");
    cmdDocs.emplace("removepshash", "removepshash hash, remove ps hash for line render mode");
    cmdDocs.emplace("clearpshashes", "clearpshashes, clear all ps hashes for line render mode");
    cmdDocs.emplace("setlinemodelogframecount", "setlinemodelogframecount num, def 2");
    cmdDocs.emplace("requestlinemodelog", "requestlinemodelog, log shader info in line render mode");
    cmdDocs.emplace("requestpipelinedebugargs", "requestpipelinedebugargs, log  pipeline debug command args");

    //in MemorySniffer
    cmdDocs.emplace("refreshsnapshot", "refreshsnapshot, snapshot sniffied memory data, same as UI");
    cmdDocs.emplace("keepunchanged", "keepunchanged, keep unchanged memory data, not refresh data");
    cmdDocs.emplace("keepchanged", "keepchanged, keep changed memory data, not refresh data");
    cmdDocs.emplace("keepincreased", "keepincreased, keep increased memory data, not refresh data");
    cmdDocs.emplace("keepdecreased", "keepdecreased, keep decreased memory data, not refresh data");
    cmdDocs.emplace("keepvalue", "keepvalue val, keep memory data with value, not refresh data");
    cmdDocs.emplace("addtotracewrite", "addtotracewrite, add result memory to trace write, same as UI");
    cmdDocs.emplace("setdebugsnapshot", "setdebugsnapshot 0_or_1");
    cmdDocs.emplace("clearloginsts", "clearloginsts, clear all log instructions");
    cmdDocs.emplace("addlogbl", "addlogbl, add BL/BLR/BLRxxx to log instructions");
    cmdDocs.emplace("addlogbc", "addlogbc, add B.cond/BC.cond/CBNZ/CBZ/TBNZ/TBZ to log instructions");
    cmdDocs.emplace("addlogb", "addlogb, add B/BR/BRxxx to log instructions");
    cmdDocs.emplace("addlogret", "addlogret, add RET/RETxxx to log instructions");
    cmdDocs.emplace("settracescope", "settracescope section_key");
    cmdDocs.emplace("settracescopebegin", "settracescopebegin addr");
    cmdDocs.emplace("settracescopeend", "settracescopeend addr");
    cmdDocs.emplace("settracepid", "settracepid pid");
    cmdDocs.emplace("cleartrace", "cleartrace");
    cmdDocs.emplace("starttrace", "starttrace or starttrace ix, start trace immediately");
    cmdDocs.emplace("stoptrace", "stoptrace or stoptrace ix, stop trace immediately");
    cmdDocs.emplace("setmaxstepcount", "setmaxstepcount num, max step count per break");
    cmdDocs.emplace("addtraceread", "addtraceread addr");
    cmdDocs.emplace("removetraceread", "removetraceread addr");
    cmdDocs.emplace("addtracewrite", "addtracewrite addr");
    cmdDocs.emplace("removetracewrite", "removetracewrite addr");
    cmdDocs.emplace("addtracepointer", "addtracepointer addr");
    cmdDocs.emplace("removetracepointer", "removetracepointer addr");
    cmdDocs.emplace("addtracecstring", "addtracecstring addr");
    cmdDocs.emplace("removetracecstring", "removetracecstring addr");
    cmdDocs.emplace("addbp", "addbp addr, add breakpoint");
    cmdDocs.emplace("removebp", "removebp addr, remove breakpoint");
    cmdDocs.emplace("setstarttracebp", "setstarttracebp addr, add breakpoint for start trace");
    cmdDocs.emplace("setstoptracebp", "setstoptracebp addr, add breakpoint for stop trace");
    cmdDocs.emplace("settraceswi", "settraceswi swi, trace software interrupt");
    cmdDocs.emplace("usepccountarray", "usepccountarray 0_or_1, record pc in trace");
    cmdDocs.emplace("setmaxpccount", "setmaxpccount num, max pc count for save, def 10");
    cmdDocs.emplace("startpccount", "startpccount or startpccount ix, start pc count immediately");
    cmdDocs.emplace("stoppccount", "stoppccount or stoppccount ix, stop pc count immediately");
    cmdDocs.emplace("clearpccount", "clearpccount, clear pc count info");
    cmdDocs.emplace("storepccount", "storepccount, store current snapshot as last pc count info");
    cmdDocs.emplace("keeppccount", "keeppccount, keep last and current pc count info");
    cmdDocs.emplace("keepnewpccount", "keepnewpccount, keep that not in last pc count info");
    cmdDocs.emplace("keepsamepccount", "keepsamepccount, keep that both in last and current pc count info");
    cmdDocs.emplace("savepccount", "savepccount file, save result pc count info");
    cmdDocs.emplace("cleartracebuffer", "cleartracebuffer");
    cmdDocs.emplace("savetracebuffer", "savetracebuffer file, save trace buffer data");
    cmdDocs.emplace("setsession", "setsession handle, set monitor session for software interrupt");
    cmdDocs.emplace("clearmemscope", "clearmemscope, clear memory search scope");
    cmdDocs.emplace("setmemscope", "setmemscope section_key, set memory search scope with section key (id or name)");
    cmdDocs.emplace("setmemscopebegin", "setmemscopebegin addr, set memory search scope");
    cmdDocs.emplace("setmemscopeend", "setmemscopeend addr, set memory search scope");
    cmdDocs.emplace("setmempid", "setmempid pid, set memory search process id");
    cmdDocs.emplace("setmemstep", "setmemstep num, set addr step for memory search");
    cmdDocs.emplace("setmemsize", "setmemsize num, set data size for memory search");
    cmdDocs.emplace("setmemrange", "setmemrange num, set data addr range for memory search");
    cmdDocs.emplace("setmemcount", "setmemcount num, set max count for memory search");
    cmdDocs.emplace("saveresult", "saveresult file, save result memory snapshot");
    cmdDocs.emplace("savehistory", "savehistory file, save history memory snapshot");
    cmdDocs.emplace("saverollback", "saverollback file, save rollback memory snapshot");
    cmdDocs.emplace("dumpreg", "dumpreg, dump current register value of physics cores");
    cmdDocs.emplace("dumpsession", "dumpsession, dump sessions info");
    cmdDocs.emplace("listprocess", "listprocess, list processes info");
    cmdDocs.emplace("loaddbgscp", "loaddbgscp, load debug/hook bytecode");
    cmdDocs.emplace("pausedbgscp", "pausedbgscp, pause debug/hook bytecode");
    cmdDocs.emplace("resumedbgscp", "resumedbgscp, resume debug/hook bytecode");
}

void DataAnalystWidget::ShowHelp(const std::string& filter)const {
    new QListWidgetItem(tr("=== Commands ==="), listWidget);
    for (auto&& pair : cmdDocs) {
        if (pair.first.find(filter) != std::string::npos || pair.second.find(filter) != std::string::npos) {
            std::string info = "[" + pair.first + "]:" + pair.second;
            new QListWidgetItem(tr(info.c_str()), listWidget);
        }
    }
    new QListWidgetItem(tr("=== APIs ==="), listWidget);
    auto&& apiDocs = BraceScriptInterpreter::GetApiDocs();
    for (auto&& pair : apiDocs) {
        if (pair.first.find(filter) != std::string::npos || pair.second.find(filter) != std::string::npos) {
            std::string info = "[" + pair.first + "]:" + pair.second;
            new QListWidgetItem(tr(info.c_str()), listWidget);
        }
    }
}

DataAnalystWidget::DataAnalystWidget(Core::System& system_, std::shared_ptr<InputCommon::InputSubsystem> input_subsystem_, GRenderWindow* renderWindow_, QWidget* parent)
    : QDockWidget(tr("&Data Analyst"), parent), system{system_}, inputSubSystem{input_subsystem_},
      mainWindow{static_cast<GMainWindow*>(parent)}, renderWindow{renderWindow_}, screenImage{},
      lastTime(0),
    screenCaptureInterval(1000), captureEnabled(false), logCaptureTimeConsuming(false), mouseX(0), mouseY(0), maxResultList(16384),
    maxRecords(10), maxHistories(10), maxRollbacks(10),
    paramPackage{ std::make_shared<Common::ParamPackage>() } {
    setObjectName(QStringLiteral("DataAnalystWidget"));
    setEnabled(true);

    dockWidgetContents = new QWidget();
    layout = new QVBoxLayout();
    QHBoxLayout* buttonLayout1 = new QHBoxLayout();
    QHBoxLayout* buttonLayout2 = new QHBoxLayout();
    QHBoxLayout* buttonLayout3 = new QHBoxLayout();
    QHBoxLayout* saveLayout = new QHBoxLayout();
    QHBoxLayout* scriptInputLayout = new QHBoxLayout();
    QHBoxLayout* scriptBtnLayout = new QHBoxLayout();
    QHBoxLayout* commandLayout = new QHBoxLayout();

    enableCheckBox = new QCheckBox(tr("Sniffing"));
    QPushButton* runButton = new QPushButton(tr("Run Script"));
    QPushButton* runInitButton = new QPushButton(tr("Run Init"));
    QPushButton* clearAllButton = new QPushButton(tr("ClearAll"));
    QPushButton* addSniffingButton = new QPushButton(tr("AddSniffing"));
    QPushButton* keepUnchangedButton = new QPushButton(tr("Keep Unchanged"));
    QPushButton* keepChangedButton = new QPushButton(tr("Keep Changed"));
    QPushButton* keepIncreasedButton = new QPushButton(tr("Keep Increased"));
    QPushButton* keepDecreasedButton = new QPushButton(tr("Keep Decreased"));
    QPushButton* rollbackButton = new QPushButton(tr("Rollback"));
    QPushButton* unrollbackButton = new QPushButton(tr("Unrollback"));
    QPushButton* keepValueButton = new QPushButton(tr("KeepValue"));
    QPushButton* traceWriteButton = new QPushButton(tr("TraceWrite"));
    QPushButton* saveAbsButton = new QPushButton(tr("SaveAbs"));
    QPushButton* saveRelButton = new QPushButton(tr("SaveRel"));
    QPushButton* execButton = new QPushButton(tr("Exec Command"));
    QLabel* label = new QLabel(tr("Tag:"));
    QLabel* curValueLabel = new QLabel(tr("Value:"));
    QLabel* stepAddrLabel = new QLabel(tr("Step:"));
    QLabel* pidLabel = new QLabel(tr("Process:"));
    QLabel* startAddrLabel = new QLabel(tr("Start:"));
    QLabel* sizeAddrLabel = new QLabel(tr("Size:"));

    curValueEdit = new QLineEdit();
    stepAddrEdit = new QLineEdit();
    pidEdit = new QLineEdit();
    startAddrEdit = new QLineEdit();
    sizeAddrEdit = new QLineEdit();

    commandEdit = new QLineEdit();
    tagEdit = new QLineEdit();
    scriptInputLabel = new QLabel(tr("Script Input:"));
    scriptInputEdit = new QLineEdit();
    scriptBtn1 = new QPushButton(tr("Script Btn1"));
    scriptBtn2 = new QPushButton(tr("Script Btn2"));
    scriptBtn3 = new QPushButton(tr("Script Btn3"));
    scriptBtn4 = new QPushButton(tr("Script Btn4"));
    listWidget = new QListWidget();

    stepAddrEdit->setFixedWidth(20);
    pidEdit->setFixedWidth(80);
    runButton->setFixedWidth(80);
    runInitButton->setFixedWidth(80);
    clearAllButton->setFixedWidth(80);

    buttonLayout1->addWidget(runButton);
    buttonLayout1->addWidget(runInitButton);
    buttonLayout1->addWidget(enableCheckBox);
    buttonLayout1->addWidget(curValueLabel);
    buttonLayout1->addWidget(curValueEdit);
    buttonLayout1->addWidget(stepAddrLabel);
    buttonLayout1->addWidget(stepAddrEdit);
    buttonLayout1->addWidget(pidLabel);
    buttonLayout1->addWidget(pidEdit);
    layout->addLayout(buttonLayout1);

    buttonLayout2->addWidget(clearAllButton);
    buttonLayout2->addWidget(startAddrLabel);
    buttonLayout2->addWidget(startAddrEdit);
    buttonLayout2->addWidget(sizeAddrLabel);
    buttonLayout2->addWidget(sizeAddrEdit);
    buttonLayout2->addWidget(addSniffingButton);
    layout->addLayout(buttonLayout2);

    rollbackButton->setFixedWidth(80);
    unrollbackButton->setFixedWidth(80);

    buttonLayout3->addWidget(rollbackButton);
    buttonLayout3->addWidget(keepUnchangedButton);
    buttonLayout3->addWidget(keepChangedButton);
    buttonLayout3->addWidget(keepIncreasedButton);
    buttonLayout3->addWidget(keepDecreasedButton);
    buttonLayout3->addWidget(unrollbackButton);
    layout->addLayout(buttonLayout3);

    keepValueButton->setFixedWidth(80);
    traceWriteButton->setFixedWidth(80);
    saveAbsButton->setFixedWidth(80);
    saveRelButton->setFixedWidth(80);

    saveLayout->addWidget(keepValueButton);
    saveLayout->addWidget(traceWriteButton);
    saveLayout->addWidget(label);
    saveLayout->addWidget(tagEdit);
    saveLayout->addWidget(saveAbsButton);
    saveLayout->addWidget(saveRelButton);
    layout->addLayout(saveLayout);

    scriptInputLayout->addWidget(scriptInputLabel);
    scriptInputLayout->addWidget(scriptInputEdit);
    layout->addLayout(scriptInputLayout);

    scriptBtnLayout->addWidget(scriptBtn1);
    scriptBtnLayout->addWidget(scriptBtn2);
    scriptBtnLayout->addWidget(scriptBtn3);
    scriptBtnLayout->addWidget(scriptBtn4);
    layout->addLayout(scriptBtnLayout);

    execButton->setFixedWidth(80);

    layout->addWidget(listWidget);
    commandLayout->addWidget(commandEdit);
    commandLayout->addWidget(execButton);
    layout->addLayout(commandLayout);

    dockWidgetContents->setLayout(layout);

    setWidget(dockWidgetContents);

    scriptInputLabel->hide();
    scriptInputEdit->hide();
    scriptBtn1->hide();
    scriptBtn2->hide();
    scriptBtn3->hide();
    scriptBtn4->hide();
    dockWidgetContents->show();

    using namespace std::placeholders;
    QObject::connect(enableCheckBox, &QCheckBox::stateChanged, std::bind(&DataAnalystWidget::OnEnableStateChanged, this, _1));
    QObject::connect(runButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnRunScript, this));
    QObject::connect(runInitButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnRunInit, this));
    QObject::connect(clearAllButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnClearAll, this));
    QObject::connect(addSniffingButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnAddSniffing, this));
    QObject::connect(keepUnchangedButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnKeepUnchanged, this));
    QObject::connect(keepChangedButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnKeepChanged, this));
    QObject::connect(keepIncreasedButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnKeepIncreased, this));
    QObject::connect(keepDecreasedButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnKeepDecreased, this));
    QObject::connect(rollbackButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnRollback, this));
    QObject::connect(unrollbackButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnUnrollback, this));
    QObject::connect(keepValueButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnKeepValue, this));
    QObject::connect(traceWriteButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnTraceWrite, this));
    QObject::connect(saveAbsButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnSaveAbs, this));
    QObject::connect(saveRelButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnSaveRel, this));
    QObject::connect(scriptBtn1, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnScriptBtn1, this));
    QObject::connect(scriptBtn2, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnScriptBtn2, this));
    QObject::connect(scriptBtn3, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnScriptBtn3, this));
    QObject::connect(scriptBtn4, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnScriptBtn4, this));
    QObject::connect(execButton, &QPushButton::pressed, std::bind(&DataAnalystWidget::OnExecCmd, this));
    updateTimer.setInterval(30);
    connect(&updateTimer, &QTimer::timeout, this, std::bind(&DataAnalystWidget::OnUpdate, this));

    startAddrEdit->setInputMask(tr("0xhhhhhhhhhhhhhhhh"));
    sizeAddrEdit->setInputMask(tr("0xhhhhhhhhhhhhhhhh"));
    pidEdit->setInputMask(tr("0xhhhhhhhh"));
    stepAddrEdit->setInputMask(tr("0"));
    curValueEdit->setInputMask(tr("0xhhhhhhhhhhhhhhhh"));
    pidEdit->setText(tr("0x0"));
    stepAddrEdit->setText(tr("4"));

    Core::g_MainThreadCaller.Init(*this);
    BraceScriptInterpreter::Init(new BraceApiProvider(*this));
    InitCmdDocs();

    if (UISettings::values.enable_local_dsl.GetValue()) {
        localDslServer = std::make_unique<LocalDslServer>(
            *this, UISettings::values.local_dsl_port.GetValue(), [this](std::string command) {
                if (!updateTimer.isActive()) {
                    updateTimer.start();
                }
                BraceScriptInterpreter::Exec(std::move(command));
            });
    }

    new QListWidgetItem(tr("[help command]:help filter, search commands or apis"), listWidget);
}

void DataAnalystWidget::StopLocalDslServer() {
    localDslServer.reset();
}

DataAnalystWidget::~DataAnalystWidget() {
    StopLocalDslServer();
    {
        std::scoped_lock lock{log_widget_mutex};
        if (log_widget == this) {
            log_widget = nullptr;
        }
    }
    if(updateTimer.isActive()){
        updateTimer.stop();
    }
    BraceScriptInterpreter::Release();
}

void DataAnalystWidget::showEvent(QShowEvent* ev) {
    updateTimer.start();
}

void DataAnalystWidget::hideEvent(QHideEvent* ev) {
    if (!localDslServer) {
        updateTimer.stop();
    }
}

void DataAnalystWidget::closeEvent(QCloseEvent* event) {
    QDockWidget::closeEvent(event);
}

void DataAnalystWidget::OnUpdate() {
    Core::g_MainThreadCaller.TickWork();
    BraceScriptInterpreter::Tick();

    uint64_t curTime = BraceScriptInterpreter::GetTimeUs();
    if (lastTime == 0) {
        lastTime = curTime;
    }
    else if (curTime - lastTime >= screenCaptureInterval * 1000) {
        CaptureScreen();
        lastTime = curTime;
    }
}

void DataAnalystWidget::OnRunScript() {
    auto&& fileName = QFileDialog::getOpenFileName(this, tr("choose script file"), tr("."), tr("script files (*.scp *.txt)"));
    if (fileName.isEmpty())
        return;
    if(!updateTimer.isActive()){
        updateTimer.start();
    }
    auto&& strFileName = fileName.toStdString();
    BraceScriptInterpreter::Exec(("load " + strFileName).c_str());
    FocusRenderWindow();
}

void DataAnalystWidget::OnRunInit() {
    if (!system.ApplicationProcess())
        return;


    const auto path = GetModLoadPath();

    const auto scp_file_path =
        Common::FS::ConcatPathSafe(path, std::filesystem::path("scripts/init.txt"));
    if (Common::FS::Exists(scp_file_path)) {
        if (!updateTimer.isActive()) {
            updateTimer.start();
        }
        BraceScriptInterpreter::Exec(
            ("load " + Common::FS::PathToUTF8String(scp_file_path)).c_str());
    }
    FocusRenderWindow();
}

void DataAnalystWidget::OnExecCmd() {
    if(!updateTimer.isActive()){
        updateTimer.start();
    }
    BraceScriptInterpreter::Exec(commandEdit->text().toStdString().c_str());
    FocusRenderWindow();
}

void DataAnalystWidget::OnEnableStateChanged(int state) {
    auto&& sniffer = system.MemorySniffer();
    sniffer.SetEnable(state != 0);

    if (state) {
        RefreshMemoryArgs();
    }
    FocusRenderWindow();
}

void DataAnalystWidget::OnClearAll() {
    int ret = QMessageBox::question(this, tr("Question"), tr("Are you sure?"), QMessageBox::Yes | QMessageBox::No);
    if (ret == QMessageBox::Yes) {
        auto&& sniffer = system.MemorySniffer();
        sniffer.ClearAll();

        ClearResultList();
        BraceScriptInterpreter::Send("OnClearAll");
    }
    FocusRenderWindow();
}

void DataAnalystWidget::OnAddSniffing() {
    const uint64_t c_max_data_count = 1000000;
    auto&& sniffer = system.MemorySniffer();

    std::string startStr = startAddrEdit->text().toStdString();
    std::string sizeStr = sizeAddrEdit->text().toStdString();
    std::string stepStr = stepAddrEdit->text().toStdString();
    std::string valueStr = curValueEdit->text().toStdString();
    std::string pidStr = pidEdit->text().toStdString();

    uint64_t start = std::strtoull(startStr.c_str(), nullptr, 0);
    uint64_t size = std::strtoull(sizeStr.c_str(), nullptr, 0);
    uint64_t step = std::strtoull(stepStr.c_str(), nullptr, 0);
    uint64_t val = std::strtoull(valueStr.c_str(), nullptr, 0);
    uint64_t pid = std::strtoull(pidStr.c_str(), nullptr, 0);

    if (step <= 0) {
        QMessageBox::warning(this, tr("Warning"), tr("step must be 1|2|4|8"), QMessageBox::Ok);
        return;
    }
    if (size / step > c_max_data_count && val == 0) {
        int ret = QMessageBox::question(this, tr("Question"), tr("So many datas, are you sure?"),
                                        QMessageBox::Yes | QMessageBox::No);
        if (ret != QMessageBox::Yes) {
            return;
        }
    }

    sniffer.AddSniffing(pid, start, size, step, val);

    RefreshResultList("Sniffing");
    BraceScriptInterpreter::Send("OnAddSniffing");
    FocusRenderWindow();
}

void DataAnalystWidget::OnKeepUnchanged() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.RefreshSnapshot();
    sniffer.KeepUnchanged();

    RefreshResultList("KeepUnchanged");
    BraceScriptInterpreter::Send("OnKeepUnchanged");
    FocusRenderWindow();
}

void DataAnalystWidget::OnKeepChanged() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.RefreshSnapshot();
    sniffer.KeepChanged();

    RefreshResultList("KeepChanged");
    BraceScriptInterpreter::Send("OnKeepChanged");
    FocusRenderWindow();
}

void DataAnalystWidget::OnKeepIncreased() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.RefreshSnapshot();
    sniffer.KeepIncreased();

    RefreshResultList("KeepIncreased");
    BraceScriptInterpreter::Send("OnKeepIncreased");
    FocusRenderWindow();
}

void DataAnalystWidget::OnKeepDecreased() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.RefreshSnapshot();
    sniffer.KeepDecreased();

    RefreshResultList("KeepDecreased");
    BraceScriptInterpreter::Send("OnKeepDecreased");
    FocusRenderWindow();
}

void DataAnalystWidget::OnRollback() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.Rollback();

    RefreshResultList("Rollback");
    BraceScriptInterpreter::Send("OnRollback");
    FocusRenderWindow();
}

void DataAnalystWidget::OnUnrollback() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.Unrollback();

    RefreshResultList("Unrollback");
    BraceScriptInterpreter::Send("OnUnrollback");
    FocusRenderWindow();
}

void DataAnalystWidget::OnKeepValue() {
    std::string curVal = curValueEdit->text().toStdString();
    uint64_t val = std::strtoull(curVal.c_str(), nullptr, 0);

    auto&& sniffer = system.MemorySniffer();
    sniffer.RefreshSnapshot();
    sniffer.KeepValue(val);

    RefreshResultList("KeepValue");
    BraceScriptInterpreter::MessageArgs args;
    args.push_back(val);
    BraceScriptInterpreter::Send("OnKeepValue", std::move(args));
    FocusRenderWindow();
}

void DataAnalystWidget::OnTraceWrite() {
    auto&& sniffer = system.MemorySniffer();
    sniffer.AddToTraceWrite();

    RefreshResultList("TraceWrite");
    BraceScriptInterpreter::Send("OnTraceWrite");
    FocusRenderWindow();
}

void DataAnalystWidget::OnSaveAbs() {
    auto&& fileName = QFileDialog::getSaveFileName(this, tr("choose save file"), tr("."), tr("text files (*.txt)"));
    if (fileName.isEmpty())
        return;
    auto&& strFileName = fileName.toStdString();
    auto&& tagName = tagEdit->text().toStdString();

    auto&& sniffer = system.MemorySniffer();
    sniffer.SaveAbsAsCheatVM(strFileName.c_str(), tagName.c_str());
    FocusRenderWindow();
}

void DataAnalystWidget::OnSaveRel() {
    auto&& fileName = QFileDialog::getSaveFileName(this, tr("choose save file"), tr("."), tr("text files (*.txt)"));
    if (fileName.isEmpty())
        return;
    auto&& strFileName = fileName.toStdString();
    auto&& tagName = tagEdit->text().toStdString();

    auto&& sniffer = system.MemorySniffer();
    sniffer.SaveRelAsCheatVM(strFileName.c_str(), tagName.c_str());
    FocusRenderWindow();
}

void DataAnalystWidget::OnScriptBtn1() {
    BraceScriptInterpreter::Send("onscriptbtn1");
    FocusRenderWindow();
}

void DataAnalystWidget::OnScriptBtn2() {
    BraceScriptInterpreter::Send("onscriptbtn2");
    FocusRenderWindow();
}

void DataAnalystWidget::OnScriptBtn3() {
    BraceScriptInterpreter::Send("onscriptbtn3");
    FocusRenderWindow();
}

void DataAnalystWidget::OnScriptBtn4() {
    BraceScriptInterpreter::Send("onscriptbtn4");
    FocusRenderWindow();
}

void DataAnalystWidget::OnKeyPress(int modifier, int key) {
    BraceScriptInterpreter::MessageArgs args;
    args.push_back(modifier);
    args.push_back(key);
    BraceScriptInterpreter::Send("onkeypress", std::move(args));
}

void DataAnalystWidget::OnKeyRelease(int modifier, int key) {
    BraceScriptInterpreter::MessageArgs args;
    args.push_back(modifier);
    args.push_back(key);
    BraceScriptInterpreter::Send("onkeyrelease", std::move(args));
}

void DataAnalystWidget::OnMousePress(int x, int y, int button) {
    mouseX = x;
    mouseY = y;
    BraceScriptInterpreter::MessageArgs args;
    args.push_back(x);
    args.push_back(y);
    args.push_back(button);
    BraceScriptInterpreter::Send("onmousepress", std::move(args));
}

void DataAnalystWidget::OnMouseRelease(int button) {
    BraceScriptInterpreter::MessageArgs args;
    args.push_back(button);
    BraceScriptInterpreter::Send("onmouserelease", std::move(args));
}

void DataAnalystWidget::OnMouseMove(int x, int y) {
    mouseX = x;
    mouseY = y;
}

void DataAnalystWidget::OnMouseWheel(int x, int y) {

}

void DataAnalystWidget::OnTouchPress(int x, int y, int id) {

}

void DataAnalystWidget::OnTouchUpdateBegin() {

}

void DataAnalystWidget::OnTouchMove(int x, int y, int id) {

}

void DataAnalystWidget::OnTouchUpdateEnd() {

}

void DataAnalystWidget::OnTouchEnd() {

}

void DataAnalystWidget::OnGameStart() {
    system.MemorySniffer().InitAppPath(GetYuzuPath().string(), GetLogPath().string(),
                                       GetModLoadPath().string());
}

void DataAnalystWidget::ClearResultList() {
    listWidget->clear();
}

void DataAnalystWidget::SetSniffingScope(const std::string& sectionId) {
    const uint64_t c_max_size = 0x200000000ull;

    auto&& sniffer = system.MemorySniffer();
    if (system.ApplicationProcess()) {
        sniffer.VisitMemoryArgs(
            [=](auto name, auto id, u64 base, u64 addr, u64 size, u64 progId, u64 pid) {
            std::stringstream ss;
            if (name == sectionId || id == sectionId) {
                ss.str("");
                ss << "0x" << std::hex << addr;
                startAddrEdit->setText(tr(ss.str().c_str()));

                ss.str("");
                ss << "0x" << std::hex << (size < c_max_size ? size : c_max_size);
                sizeAddrEdit->setText(tr(ss.str().c_str()));

                ss.str("");
                ss << "0x" << std::hex << pid;
                pidEdit->setText(tr(ss.str().c_str()));
            }
        });
    }
}

void DataAnalystWidget::RefreshMemoryArgs() {
    static std::string s_SearchSection("alias");
    const uint64_t c_max_size = 0x200000000ull;

    auto&& sniffer = system.MemorySniffer();
    if (system.ApplicationProcess()) {
        u64 title_id = system.GetApplicationProcessProgramID();
        Core::System::CurrentBuildProcessID build_id = system.GetApplicationProcessBuildID();
        const auto build_id_raw = Common::HexToString(build_id, true);
        auto build_id_str = build_id_raw.substr(0, sizeof(u64) * 2);
        QString qstr =
            QString::fromStdString("title_id:") + QString::asprintf("%16.16llx", title_id);
        new QListWidgetItem(qstr, listWidget);
        QString qstr2 =
            QString::fromStdString("build_id:") + QString::fromStdString(build_id_str);
        new QListWidgetItem(qstr2, listWidget);
        sniffer.VisitMemoryArgs(
            [=](auto name, auto id, u64 base, u64 addr, u64 size, u64 progId, u64 pid) {
            std::stringstream ss;
            ss << "name:";
            ss << name;
            ss << " id:";
            ss << id;
            ss << ", base:";
            ss << std::hex << base;
            ss << ", addr:";
            ss << std::hex << addr;
            ss << ", size:";
            ss << std::hex << size;
            ss << ", program id:";
            ss << std::hex << progId;
            ss << ", pid:";
            ss << std::hex << pid;
            new QListWidgetItem(tr(ss.str().c_str()), listWidget);

            if (id == s_SearchSection) {
                auto txt1 = startAddrEdit->text();
                auto txt2 = sizeAddrEdit->text();
                auto txt3 = pidEdit->text();
                if (txt1.isEmpty()) {
                    ss.str("");
                    ss << "0x" << std::hex << base;
                    startAddrEdit->setText(tr(ss.str().c_str()));
                }
                if (txt2.isEmpty()) {
                    ss.str("");
                    ss << "0x" << std::hex << (size < c_max_size ? size : c_max_size);
                    sizeAddrEdit->setText(tr(ss.str().c_str()));
                }
                if (txt3.isEmpty()) {
                    ss.str("");
                    ss << "0x" << std::hex << pid;
                    pidEdit->setText(tr(ss.str().c_str()));
                }
            }
        });
    }
    new QListWidgetItem(tr("[set sniffing scope]:setsniffingscope section_id_or_name"), listWidget);
    new QListWidgetItem(tr("use find_mem([val1,val2,...]) command to get a smaller memory range"), listWidget);
    new QListWidgetItem(tr("or"), listWidget);
    new QListWidgetItem(tr("use search_mem([val1,val2,...]) command to get a smaller memory range"), listWidget);
    new QListWidgetItem(tr("[mem search scope commands]:clearmemscope, setmemscope main, setmemscopebegin 0x80004000, setmemscopeend 0x87000000, setmempid 0x51"), listWidget);
    new QListWidgetItem(tr("[mem search arg commands]:setmemstep 4, setmemsize 4, setmemrange 256, setmemcount 10, show_mem(0x21593f0000, 200)"), listWidget);
    new QListWidgetItem(tr("[mem read/write commands]:echo(read_memory(0x21593f0000, 4)), write_memory(0x21593f0000, 127[, 1|2|4|8])"), listWidget);
    new QListWidgetItem(tr("[help command]:help filter, search commands or apis"), listWidget);
}

void DataAnalystWidget::RefreshResultList(const char* tag, bool full) {
    auto&& sniffer = system.MemorySniffer();
    auto&& result = sniffer.GetResultMemoryModifyInfo();
    int ct = static_cast<int>(result.size());
    int hct = sniffer.GetHistoryMemoryModifyInfoCount();
    int rct = sniffer.GetRollbackMemoryModifyInfoCount();

    int maxCount = maxRecords;
    if (full)
        maxCount = maxResultList;

    std::stringstream ss;
    ss << "===[" << tag << "]===";
    new QListWidgetItem(tr(ss.str().c_str()), listWidget);

    ss.str("");
    ss << std::dec;
    ss << "history count:";
    ss << hct;
    ss << " [";
    int st = hct - maxHistories;
    if (st < 0)
        st = 0;
    for (int i = st; i < hct; ++i) {
        if (i > st)
            ss << ",";
        auto&& history = sniffer.GetHistoryMemoryModifyInfo(i);
        ss << i << ":" << history.size();
    }
    ss << "]";
    new QListWidgetItem(tr(ss.str().c_str()), listWidget);

    ss.str("");
    ss << "rollback count:";
    ss << rct;
    ss << " [";
    for (int i = 0; i < rct && i < maxRollbacks; ++i) {
        if (i > 0)
            ss << ",";
        auto&& rollback = sniffer.GetRollbackMemoryModifyInfo(i);
        ss << i << ":" << rollback.size();
    }
    ss << "]";
    new QListWidgetItem(tr(ss.str().c_str()), listWidget);

    ss.str("");
    ss << "result count:";
    ss << std::to_string(ct);
    new QListWidgetItem(tr(ss.str().c_str()), listWidget);

    auto&& it = result.begin();
    for (int i = 0; i < maxCount && i < ct; ++i, ++it) {
        ss.str("no:");
        ss << std::to_string(i);
        ss << " vaddr:";
        ss << std::hex << it->second->addr.GetValue();
        ss << " type:" << std::dec << it->second->type;
        ss << " val:";
        ss << std::hex;
        switch (it->second->type) {
        case Core::Memory::MemoryModifyInfo::type_u8:
            ss << static_cast<u16>(it->second->u8Val);
            break;
        case Core::Memory::MemoryModifyInfo::type_u16:
            ss << it->second->u16Val;
            break;
        case Core::Memory::MemoryModifyInfo::type_u32:
            ss << it->second->u32Val;
            break;
        case Core::Memory::MemoryModifyInfo::type_u64:
            ss << it->second->u64Val;
            break;
        }
        ss << " old val:";
        switch (it->second->type) {
        case Core::Memory::MemoryModifyInfo::type_u8:
            ss << static_cast<u16>(it->second->u8OldVal);
            break;
        case Core::Memory::MemoryModifyInfo::type_u16:
            ss << it->second->u16OldVal;
            break;
        case Core::Memory::MemoryModifyInfo::type_u32:
            ss << it->second->u32OldVal;
            break;
        case Core::Memory::MemoryModifyInfo::type_u64:
            ss << it->second->u64OldVal;
            break;
        }
        ss << std::dec;
        ss << " size:" << it->second->size;
        new QListWidgetItem(tr(ss.str().c_str()), listWidget);
    }

    RemoveExcessResults();
}

void DataAnalystWidget::RemoveExcessResults() {
    while (listWidget->count() > maxResultList) {
        auto* pItem = listWidget->takeItem(0);
        if (nullptr != pItem) {
            delete pItem;
        }
        else {
            break;
        }
    }
}

void DataAnalystWidget::CaptureScreen() {
    if (!captureEnabled)
        return;
    auto& renderer = system.Renderer();
    const f32 res_scale = Settings::values.resolution_info.up_factor;

    if (renderer.IsScreenshotPending()) {
        return;
    }

    uint64_t stTime = BraceScriptInterpreter::GetTimeUs();
    const Layout::FramebufferLayout slayout{Layout::FrameLayoutFromResolutionScale(res_scale)};
    if (screenImage.width() != static_cast<int>(slayout.width) || screenImage.height() != static_cast<int>(slayout.height)) {
        screenImage = QImage(slayout.width, slayout.height, QImage::Format_RGB32);
    }
    renderer.RequestScreenshot(
        screenImage.bits(),
        [stTime, this](bool invert_y) {
        screenImage = std::move(screenImage).mirrored(false, invert_y);
        uint64_t edTime = BraceScriptInterpreter::GetTimeUs();
        if (logCaptureTimeConsuming) {
            AddLog("capture: " + std::to_string(edTime - stTime) + "us");
        }
    }, slayout);
}


void DataAnalystWidget::FocusRenderWindow() {
    if (!renderWindow->hasFocus())
        renderWindow->setFocus();
}

void DataAnalystWidget::ShowButtonParam(int index) {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    auto&& params = controller->GetButtonParam(index);
    AddLog("[button " + std::to_string(index) + "]: " + params.Serialize());
    FocusRenderWindow();
}

void DataAnalystWidget::ShowStickParam(int index) {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    auto&& params = controller->GetStickParam(index);
    AddLog("[stick " + std::to_string(index) + "]: " + params.Serialize());
    FocusRenderWindow();
}

void DataAnalystWidget::ShowMotionParam(int index) {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    auto&& params = controller->GetMotionParam(index);
    AddLog("[motion " + std::to_string(index) + "]: " + params.Serialize());
    FocusRenderWindow();
}

void DataAnalystWidget::ShowInputState() {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    auto&& npadButton = controller->GetNpadButtons();
    auto&& homeButton = controller->GetHomeButtons();
    auto&& capButton = controller->GetCaptureButtons();
    auto&& sticks = controller->GetSticks();
    auto&& motions = controller->GetMotions();

    std::stringstream ss;
    ss << "[input state]:" << std::endl;

    if (npadButton.a)
        ss << " a";
    if (npadButton.b)
        ss << " b";
    if (npadButton.x)
        ss << " x";
    if (npadButton.y)
        ss << " y";
    if (npadButton.stick_l)
        ss << " stick_l";
    if (npadButton.stick_r)
        ss << " stick_r";
    if (npadButton.l)
        ss << " l";
    if (npadButton.r)
        ss << " r";
    if (npadButton.zl)
        ss << " zl";
    if (npadButton.zr)
        ss << " zr";
    if (npadButton.plus)
        ss << " plus";
    if (npadButton.minus)
        ss << " minus";
    if (npadButton.left)
        ss << " left";
    if (npadButton.up)
        ss << " up";
    if (npadButton.right)
        ss << " right";
    if (npadButton.down)
        ss << " down";
    if (npadButton.stick_l_left)
        ss << " stick_l_left";
    if (npadButton.stick_l_up)
        ss << " stick_l_up";
    if (npadButton.stick_l_right)
        ss << " stick_l_right";
    if (npadButton.stick_l_down)
        ss << " stick_l_down";
    if (npadButton.stick_r_left)
        ss << " stick_r_left";
    if (npadButton.stick_r_up)
        ss << " stick_r_up";
    if (npadButton.stick_r_right)
        ss << " stick_r_right";
    if (npadButton.stick_r_down)
        ss << " stick_r_down";
    if (npadButton.left_sl)
        ss << " left_sl";
    if (npadButton.left_sr)
        ss << " left_sr";
    if (npadButton.right_sl)
        ss << " right_sl";
    if (npadButton.right_sr)
        ss << " right_sr";
    if (npadButton.palma)
        ss << " palma";
    if (npadButton.verification)
        ss << " verification";
    if (npadButton.handheld_left_b)
        ss << " handheld_left_b";
    if (npadButton.lagon_c_left)
        ss << " lagon_c_left";
    if (npadButton.lagon_c_up)
        ss << " lagon_c_up";
    if (npadButton.lagon_c_right)
        ss << " lagon_c_right";
    if (npadButton.lagon_c_down)
        ss << " lagon_c_down";
    if (homeButton.home)
        ss << " home";
    if (capButton.capture)
        ss << " capture";

    ss << std::endl;

    ss << " stick left:" << sticks.left.x << ", " << sticks.left.y << std::endl;
    ss << " stick right:" << sticks.right.x << ", " << sticks.right.y << std::endl;

    auto&& mo_left = motions[0];
    auto&& mo_right = motions[1];
    ss << "motion left: gyro(" << mo_left.gyro.x << ", " << mo_left.gyro.y << ", " << mo_left.gyro.z << ") accel(" << mo_left.accel.x << ", " << mo_left.accel.y << ", " << mo_left.accel.z << ") " << mo_left.is_at_rest << std::endl;
    ss << "motion right: gyro(" << mo_right.gyro.x << ", " << mo_right.gyro.y << ", " << mo_right.gyro.z << ") accel(" << mo_right.accel.x << ", " << mo_right.accel.y << ", " << mo_right.accel.z << ") " << mo_right.is_at_rest << std::endl;

    AddLog(ss.str());
    FocusRenderWindow();
}

void DataAnalystWidget::SaveResultList(const std::string& file_path) const {
    std::ofstream of(BraceScriptInterpreter::get_absolutely_path(file_path), std::ios::out);
    if (of.fail())
        return;
    int ct = listWidget->count();
    for (int ix = 0; ix < ct; ++ix) {
        auto* pItem = listWidget->item(ix);
        if (nullptr != pItem) {
            of << pItem->text().toStdString() << std::endl;
        }
    }
}

void DataAnalystWidget::SaveScreenshot() {
    mainWindow->CaptureScreenshot(false);
}

void DataAnalystWidget::StartGame() {
    mainWindow->OnStartGame();
}

void DataAnalystWidget::PauseGame() {
    mainWindow->OnPauseGame();
}

void DataAnalystWidget::StopGame() {
    UISettings::values.confirm_before_stopping.SetValue(ConfirmStop::Ask_Never);
    mainWindow->OnStopGame();
}

void DataAnalystWidget::RestartGame() {
    UISettings::values.confirm_before_stopping.SetValue(ConfirmStop::Ask_Never);
    mainWindow->OnRestartGame();
}

void DataAnalystWidget::AddLog(const std::string& info) {
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this, info] { AddLog(info); }, Qt::QueuedConnection);
        return;
    }
    new QListWidgetItem(tr(info.c_str()), listWidget);

    RemoveExcessResults();
}

void DataAnalystWidget::Reset() {
    startAddrEdit->setText(tr(""));
    sizeAddrEdit->setText(tr(""));
    curValueEdit->setText(tr(""));
    stepAddrEdit->setText(tr("4"));
    pidEdit->setText(tr("0x0"));
}

void DataAnalystWidget::EnableSniffer() {
    enableCheckBox->setChecked(true);
}

void DataAnalystWidget::DisableSniffer() {
    enableCheckBox->setChecked(false);
}

uint32_t DataAnalystWidget::GetPixel(int x, int y)const {
    return screenImage.pixel(x, y);
}

bool DataAnalystWidget::GetCursorPos(int& x, int& y)const {
    x = mouseX;
    y = mouseY;
    return true;
}

bool DataAnalystWidget::GetScreenSize(int& x, int& y)const {
    const f32 res_scale = Settings::values.resolution_info.up_factor;
    const Layout::FramebufferLayout slayout{Layout::FrameLayoutFromResolutionScale(res_scale)};
    x = static_cast<int>(slayout.width);
    y = static_cast<int>(slayout.height);
    return true;
}

std::string DataAnalystWidget::ReadButtonParam(int index)const {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    *paramPackage = controller->GetButtonParam(index);
    return paramPackage->Serialize();
}

std::string DataAnalystWidget::ReadStickParam(int index)const {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    *paramPackage = controller->GetStickParam(index);
    return paramPackage->Serialize();
}

std::string DataAnalystWidget::ReadMotionParam(int index)const {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;

    *paramPackage = controller->GetMotionParam(index);
    return paramPackage->Serialize();
}

void DataAnalystWidget::ReadParamPackage(const std::string& str)const {
    *paramPackage = Common::ParamPackage(str);
}

bool DataAnalystWidget::HasParam(const std::string& key)const {
    return paramPackage->Has(key);
}

int DataAnalystWidget::GetIntParam(const std::string& key, int def)const {
    return paramPackage->Get(key, def);
}

float DataAnalystWidget::GetFloatParam(const std::string& key, float def)const {
    return paramPackage->Get(key, def);
}

std::string DataAnalystWidget::GetStrParam(const std::string& key, const std::string& def)const {
    return paramPackage->Get(key, def);
}

void DataAnalystWidget::KeyPress(int m, int k) {
    FocusRenderWindow();
    const auto modifier = renderWindow->QtModifierToSwitchModifier(static_cast<Qt::KeyboardModifier>(m));
    const auto key = renderWindow->QtKeyToSwitchKey(static_cast<Qt::Key>(k));
    inputSubSystem->GetKeyboard()->SetKeyboardModifiers(modifier);
    inputSubSystem->GetKeyboard()->PressKeyboardKey(key);
    // This is used for gamepads that can have any key mapped
    inputSubSystem->GetKeyboard()->PressKey(k);
}

void DataAnalystWidget::KeyRelease(int m, int k) {
    FocusRenderWindow();
    const auto modifier = renderWindow->QtModifierToSwitchModifier(static_cast<Qt::KeyboardModifier>(m));
    const auto key = renderWindow->QtKeyToSwitchKey(static_cast<Qt::Key>(k));
    inputSubSystem->GetKeyboard()->SetKeyboardModifiers(modifier);
    inputSubSystem->GetKeyboard()->ReleaseKeyboardKey(key);
    // This is used for gamepads that can have any key mapped
    inputSubSystem->GetKeyboard()->ReleaseKey(k);
}

void DataAnalystWidget::MousePress(int px, int py, int btn) {
    FocusRenderWindow();
    const auto [x, y] = renderWindow->ScaleTouch(QPointF(px, py));
    const auto [touch_x, touch_y] = renderWindow->MapToTouchScreen(x, y);
    const auto button = renderWindow->QtButtonToMouseButton(static_cast<Qt::MouseButton>(btn));

    inputSubSystem->GetMouse()->PressMouseButton(button);
    inputSubSystem->GetMouse()->PressButton(px, py, button);
    inputSubSystem->GetMouse()->PressTouchButton(touch_x, touch_y, button);
}

void DataAnalystWidget::MouseRelease(int btn) {
    FocusRenderWindow();
    const auto button = renderWindow->QtButtonToMouseButton(static_cast<Qt::MouseButton>(btn));
    inputSubSystem->GetMouse()->ReleaseButton(button);
}

void DataAnalystWidget::MouseMove(int px, int py) {
    FocusRenderWindow();
    const auto [x, y] = renderWindow->ScaleTouch(QPointF(px, py));
    const auto [touch_x, touch_y] = renderWindow->MapToTouchScreen(x, y);
    const int center_x = width() / 2;
    const int center_y = height() / 2;

    inputSubSystem->GetMouse()->MouseMove(touch_x, touch_y);
    inputSubSystem->GetMouse()->TouchMove(touch_x, touch_y);
    inputSubSystem->GetMouse()->Move(px, py, center_x, center_y);
}

void DataAnalystWidget::MouseWheelChange(int x, int y) {
    FocusRenderWindow();
    inputSubSystem->GetMouse()->MouseWheelChange(x, y);
}

void DataAnalystWidget::TouchPress(int px, int py, int id) {
    FocusRenderWindow();
    const auto [x, y] = renderWindow->ScaleTouch(QPointF(px, py));
    const auto [touch_x, touch_y] = renderWindow->MapToTouchScreen(x, y);
    inputSubSystem->GetTouchScreen()->TouchPressed(touch_x, touch_y, id);
}

void DataAnalystWidget::TouchUpdateBegin() {
    FocusRenderWindow();
    inputSubSystem->GetTouchScreen()->ClearActiveFlag();
}

void DataAnalystWidget::TouchMove(int px, int py, int id) {
    FocusRenderWindow();
    const auto [x, y] = renderWindow->ScaleTouch(QPointF(px, py));
    const auto [touch_x, touch_y] = renderWindow->MapToTouchScreen(x, y);
    inputSubSystem->GetTouchScreen()->TouchMoved(touch_x, touch_y, id);
}

void DataAnalystWidget::TouchUpdateEnd() {
    FocusRenderWindow();
    inputSubSystem->GetTouchScreen()->ReleaseInactiveTouch();
}

void DataAnalystWidget::TouchEnd() {
    FocusRenderWindow();
    inputSubSystem->GetTouchScreen()->ReleaseAllTouch();
}

bool DataAnalystWidget::GetButtonState(int button_id) {
    auto&& hidCore = system.HIDCore();
    auto* player_1 = hidCore.GetEmulatedController(Core::HID::NpadIdType::Player1);
    auto* handheld = hidCore.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    auto* controller = handheld->IsConnected() ? handheld : player_1;
    auto&& npadButton = controller->GetNpadButtons();
    auto&& homeButton = controller->GetHomeButtons();
    auto&& capButton = controller->GetCaptureButtons();

    auto&& id = static_cast<InputCommon::VirtualGamepad::VirtualButton>(button_id);
    switch (id) {
    case InputCommon::VirtualGamepad::VirtualButton::ButtonA:
        if (npadButton.a)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonB:
        if (npadButton.b)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonX:
        if (npadButton.x)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonY:
        if (npadButton.y)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::StickL:
        if (npadButton.stick_l)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::StickR:
        if (npadButton.stick_r)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::TriggerL:
        if (npadButton.l)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::TriggerR:
        if (npadButton.r)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::TriggerZL:
        if (npadButton.zl)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::TriggerZR:
        if (npadButton.zr)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonPlus:
        if (npadButton.plus)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonMinus:
        if (npadButton.minus)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonLeft:
        if (npadButton.left)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonUp:
        if (npadButton.up)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonRight:
        if (npadButton.right)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonDown:
        if (npadButton.down)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonSL:
        if (npadButton.left_sl || npadButton.right_sl)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonSR:
        if (npadButton.left_sr || npadButton.right_sr)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonHome:
        if (homeButton.home)
            return true;
        break;
    case InputCommon::VirtualGamepad::VirtualButton::ButtonCapture:
        if (capButton.capture)
            return true;
        break;
    }
    return false;
}
void DataAnalystWidget::SetButtonState(std::size_t player_index, int button_id, bool value) {
    FocusRenderWindow();
    inputSubSystem->GetVirtualGamepad()->SetButtonState(player_index, button_id, value);
}
void DataAnalystWidget::SetStickPosition(std::size_t player_index, int axis_id, float x_value, float y_value) {
    FocusRenderWindow();
    inputSubSystem->GetVirtualGamepad()->SetStickPosition(player_index, axis_id, x_value, y_value);
}
void DataAnalystWidget::SetMotionState(std::size_t player_index, u64 delta_timestamp, float gyro_x, float gyro_y,
    float gyro_z, float accel_x, float accel_y, float accel_z) {
    FocusRenderWindow();
    inputSubSystem->GetVirtualGamepad()->SetMotionState(player_index, delta_timestamp, gyro_x, gyro_y, gyro_z, accel_x, accel_y, accel_z);
}

std::filesystem::path DataAnalystWidget::GetYuzuPath()const {
    std::filesystem::path path = Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir);

    return path;
}
std::filesystem::path DataAnalystWidget::GetLogPath() const {
    std::filesystem::path path = Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir);

    return path;
}
std::filesystem::path DataAnalystWidget::GetModLoadPath()const {
    u64 program_id = system.GetApplicationProcessProgramID();
    std::filesystem::path path = Common::FS::GetYuzuPath(Common::FS::YuzuPath::LoadDir) / fmt::format("{:016X}", program_id);

    return path;
}
std::filesystem::path DataAnalystWidget::GetGameSavePath(int user_index)const {
    auto vfs = system.GetFilesystem();
    u64 program_id = system.GetApplicationProcessProgramID();
    const auto nand_dir = Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir);
    auto vfs_nand_dir = vfs->OpenDirectory(Common::FS::PathToUTF8String(nand_dir), FileSys::OpenMode::Read);

    const auto user_id = system.GetProfileManager().GetUser(static_cast<std::size_t>(user_index));

    std::filesystem::path path;
    if (user_id->IsValid()) {
        const auto user_save_data_path = FileSys::SaveDataFactory::GetFullPath(
            {}, vfs_nand_dir, FileSys::SaveDataSpaceId::User, FileSys::SaveDataType::Account,
            program_id, user_id->AsU128(), 0);
        path = Common::FS::ConcatPathSafe(nand_dir, user_save_data_path);
    }
    else {
        const auto device_save_data_path = FileSys::SaveDataFactory::GetFullPath(
            {}, vfs_nand_dir, FileSys::SaveDataSpaceId::User, FileSys::SaveDataType::Account,
            program_id, {}, 0);
        path = Common::FS::ConcatPathSafe(nand_dir, device_save_data_path);
    }

    return path;
}
