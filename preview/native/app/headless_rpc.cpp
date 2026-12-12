// SPDX-License-Identifier: GPL-2.0-or-later
#include "headless_rpc.hpp"

#include "headless_console.hpp"
#include "session_bridge.hpp"

#include <QCoreApplication>
#include <QProcess>
#include <QTimer>

#include <atomic>
#include <clocale>
#include <csignal>
#include <exception>
#include <iostream>
#include <memory>

namespace biglybtc::app {
namespace {
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stopRequested{false};

void requestStop(int) {
  stopRequested.store(true, std::memory_order_relaxed);
}
} // namespace

int runHeadless(int& argc, char** argv, const std::filesystem::path& profile, HeadlessMode mode) {
  if (mode == HeadlessMode::Console && !HeadlessConsole::supported) {
    std::cerr << "The interactive console is unavailable on this platform\n";
    return 2;
  }
  if (!std::setlocale(LC_CTYPE, "")) {
    std::cerr << "Unable to initialize the filesystem character locale\n";
    return 2;
  }
  QCoreApplication application(argc, argv);
  QCoreApplication::setApplicationName(QStringLiteral("BiglyBTC"));
  QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));

  if (std::signal(SIGINT, requestStop) == SIG_ERR || std::signal(SIGTERM, requestStop) == SIG_ERR) {
    std::cerr << "Could not register shutdown signal handlers\n";
    return 1;
  }
  try {
    SessionBridge bridge;
    using Bridge = SessionBridge;
    enum class Phase { OpeningProfile, OpeningRpc, ActiveProfile, Closing };
    auto phase = Phase::OpeningProfile;
    quint64 session = 0;
    bool restartRequested = false;
    int exitCode = 0;

    const auto beginClose = [&](bool restart) {
      if (phase == Phase::Closing || bridge.busy()) { return false; }
      const auto previous = phase;
      phase = Phase::Closing;
      restartRequested = restart;
      if (bridge.closeSession()) { return true; }
      phase = previous;
      restartRequested = false;
      return false;
    };
    std::unique_ptr<HeadlessConsole> console;
    if (mode == HeadlessMode::Console) {
      console = std::make_unique<HeadlessConsole>(bridge, [&] { return beginClose(false); });
    }
    QObject::connect(&bridge, &Bridge::messageReady, &application, [](const QString& message) {
      std::cerr << message.toUtf8().constData() << '\n';
    });
    QObject::connect(&bridge, &Bridge::columnLayoutSessionReady, &application, [&](quint64 opened) {
      session = opened;
    });
    QObject::connect(&bridge, &Bridge::localRpcReady, &application, [&](quint64 owner, quint16 port) {
      if (owner != session || phase != Phase::OpeningRpc || !port) { return; }
      phase = Phase::ActiveProfile;
      const auto path = mode == HeadlessMode::SimpleApi ? "/" : "/transmission/rpc";
      std::cout << "RPC listening on http://127.0.0.1:" << port << path << std::endl;
    });
    QObject::connect(&bridge, &Bridge::busyChanged, &application, [&](bool busy) {
      if (busy || (phase != Phase::OpeningProfile && phase != Phase::OpeningRpc)) { return; }
      // A successful RPC open emits localRpcReady after clearing busy.
      QTimer::singleShot(0, &application, [&, completed = phase] {
        if (phase != completed || bridge.busy()) { return; }
        if (!session) {
          application.exit(1);
          return;
        }
        const bool interrupted = stopRequested.exchange(false, std::memory_order_relaxed);
        if (completed == Phase::OpeningProfile && !interrupted) {
          if (console) {
            phase = Phase::ActiveProfile;
            console->start();
            return;
          }
          phase = Phase::OpeningRpc;
          if (mode == HeadlessMode::SimpleApi ? bridge.startSavedSimpleApi() : bridge.startSavedLocalRpc("xmwebui")) { return; }
        }
        exitCode = completed == Phase::OpeningRpc || !interrupted ? 1 : 0;
        phase = Phase::ActiveProfile;
        if (!beginClose(false)) { std::cerr << "Could not start profile shutdown. Send SIGTERM to retry.\n"; }
      });
    });
    QObject::connect(&bridge, &Bridge::localRpcLifecycleRequested, &application, [&](quint64 owner, bool restart) {
      if (owner != session || phase != Phase::ActiveProfile || !beginClose(restart)) {
        bridge.rejectLocalRpcLifecycle(owner);
      }
    });
    QObject::connect(&bridge, &Bridge::sessionCloseFailed, &application, [&] {
      phase = Phase::ActiveProfile;
      restartRequested = false;
      bridge.rejectLocalRpcLifecycle(session);
      std::cerr << "Profile checkpoint did not complete. Send SIGTERM to retry.\n";
    });
    QObject::connect(&bridge, &Bridge::sessionCloseWarning, &application, [&](const QString&) { exitCode = 1; });
    QObject::connect(&bridge, &Bridge::sessionClosed, &application, [&](quint64 owner, bool joined, bool released) {
      if (owner != session || !joined || !released) { exitCode = 1; }
      application.exit(exitCode);
    });

    QTimer stopSignal;
    QObject::connect(&stopSignal, &QTimer::timeout, &application, [&] {
      if (phase != Phase::ActiveProfile || bridge.busy() ||
          !stopRequested.exchange(false, std::memory_order_relaxed)) { return; }
      if (!beginClose(false)) { std::cerr << "Could not start profile shutdown. Send SIGTERM to retry.\n"; }
    });
    auto startup = Bridge::StartupListener::None;
    if (mode == HeadlessMode::Xmwebui) { startup = Bridge::StartupListener::Xmwebui; }
    if (mode == HeadlessMode::SimpleApi) { startup = Bridge::StartupListener::SimpleApi; }
    if (!bridge.openNormal(profile, startup)) { return 1; }
    stopSignal.start(100);
    const auto result = application.exec();
    if (result || !restartRequested) { return result; }
    if (QProcess::startDetached(QCoreApplication::applicationFilePath(), QCoreApplication::arguments().mid(1))) { return 0; }
    std::cerr << "Could not restart BiglyBTC\n";
    return 1;
  } catch (const std::exception& failure) {
    std::cerr << failure.what() << '\n';
    return 1;
  }
}
} // namespace biglybtc::app
