#include <QPointer>
#include "headless_rpc.hpp"
#include "library_window.hpp"
#include "local_media_controls.hpp"
#include "local_rpc_controls.hpp"
#include "session_bridge.hpp"
#ifndef _WIN32
#include "native_plugin_updates.hpp"
#include "plugin_trial_approval.hpp"
#endif
#include "country_provider_binding.hpp"
#ifndef BIGLYBTC_BUILTIN_DESKTOP_MODULES
#include "country_approval.hpp"
#include "scheduler_approval.hpp"
#endif
#include "scheduler_service.hpp"
#include "wayland_console.hpp"
#include "application_console.hpp"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QMessageBox>
#include <QProcess>
#include <QStandardPaths>

#include <algorithm>
#include <charconv>
#include <clocale>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>
#include "profile_preflight.hpp"
#include "profile_path.hpp"
#include "../platform/utf8_path.hpp"
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <sys/stat.h>
#endif

#ifdef BIGLYBTC_BUILTIN_DESKTOP_MODULES
extern "C" const bt_plugin_v1* biglybtc_builtin_location_entry(std::uint32_t);
extern "C" const bt_plugin_v1* biglybtc_builtin_scheduler_entry(std::uint32_t);
#endif

namespace {
std::filesystem::path nativePath(const QString& value) {
#ifdef _WIN32
  return std::filesystem::path(value.toStdWString());
#else
  return std::filesystem::path(value.toStdString());
#endif
}

void reportStartupFailure(const QString& message) {
  std::cerr << message.toUtf8().constData() << '\n';
#ifdef _WIN32
  const auto errorOutput = ::GetStdHandle(STD_ERROR_HANDLE);
  if (!errorOutput || errorOutput == INVALID_HANDLE_VALUE) {
    ::MessageBoxW(nullptr, reinterpret_cast<const wchar_t*>(message.utf16()),
        L"BiglyBTC could not start", MB_OK | MB_ICONERROR);
  }
#endif
}
} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  int argumentCount = 0;
  const auto raw = ::CommandLineToArgvW(::GetCommandLineW(), &argumentCount);
  const auto freeArguments = [](wchar_t** value) { ::LocalFree(value); };
  const std::unique_ptr<wchar_t*, decltype(freeArguments)> wideArguments(raw, freeArguments);
  if (!wideArguments || argumentCount <= 0) { return 2; }
  std::vector<std::string> argumentStorage;
  argumentStorage.reserve(argumentCount);
  for (int index = 0; index < argumentCount; ++index) {
    argumentStorage.push_back(QString::fromWCharArray(raw[index]).toUtf8().toStdString());
  }
  std::vector<char*> arguments;
  arguments.reserve(argumentStorage.size() + 1);
  for (auto& value : argumentStorage) { arguments.push_back(value.data()); }
  arguments.push_back(nullptr);
  argc = argumentCount;
  argv = arguments.data();
#endif
  if (argc == 3 && std::string_view(argv[1]) == "--check-profile") {
    return biglybtc::app::checkExistingProfile(biglybtc::platform::pathFromUtf8(argv[2]), std::cout);
  }
#ifdef BIGLYBTC_DEFAULT_PROFILE
  constexpr bool packagedDesktop = true;
#else
  constexpr bool packagedDesktop = false;
#endif
  const bool defaultProfile = packagedDesktop && argc == 1;
  const auto mode = argc >= 2 ? std::string_view(argv[1]) : std::string_view{};
  int profileIndex = 2;
  const bool uiSelector = mode == "-u" || mode == "--ui" || mode.starts_with("--ui=");
  if (uiSelector) {
    const bool inlineName = mode.starts_with("--ui=");
    const auto name = inlineName ? mode.substr(5) : argc > 2 ? std::string_view(argv[2]) : std::string_view{};
    profileIndex = inlineName ? 3 : 4;
    // Never partially honor a comma-separated Java UI list. In particular,
    // selecting a local console cannot implicitly opt into a remote listener.
    if (name != "console") {
      std::cerr << "Only the local console is available through --ui. Telnet and multiple UIs are unsupported.\n";
      return 2;
    }
    if (argc != profileIndex + 1 || std::string_view(argv[profileIndex - 1]) != "--profile") {
      std::cerr << "Usage: BiglyBTC --ui console --profile ABSOLUTE_PROFILE\n";
      return 2;
    }
  }
  using biglybtc::app::HeadlessMode;
  std::optional<HeadlessMode> headless;
  if (mode == "--headless-rpc") { headless = HeadlessMode::Xmwebui; }
  if (mode == "--headless-simple-api") { headless = HeadlessMode::SimpleApi; }
  if (mode == "--console" || uiSelector) { headless = HeadlessMode::Console; }
  const bool normal = defaultProfile || (argc >= 2 && std::string_view(argv[1]) == "--profile");
  const bool local = argc >= 2 && std::string_view(argv[1]) == "--experimental-local";
  if ((!normal && !local && !headless) || (normal && !defaultProfile && argc < 3) ||
      (local && argc < 4) || (headless && argc != profileIndex + 1)) {
    std::cerr << "Usage: BiglyBTC --profile ABSOLUTE_PROFILE [--country-db ABSOLUTE_DIRECTORY] [--media-lan INTERFACE=IPV4] [--media-ffmpeg ABSOLUTE_PATH=SHA256] [--media-info ABSOLUTE_PATH=SHA256] [--i2p-router I2CP_PORT | --private-i2p I2CP_PORT]\n"
                 "       BiglyBTC --experimental-local GENERATED_PROFILE OWNED_PEER_PORT [--country-db ABSOLUTE_DIRECTORY] [--media-lan INTERFACE=IPV4] [--media-ffmpeg ABSOLUTE_PATH=SHA256] [--media-info ABSOLUTE_PATH=SHA256] [--private-i2p I2CP_PORT]\n"
                 "       BiglyBTC --headless-rpc ABSOLUTE_PROFILE\n"
                 "       BiglyBTC --headless-simple-api ABSOLUTE_PROFILE\n"
                 "       BiglyBTC --console ABSOLUTE_PROFILE\n"
                 "       BiglyBTC --ui console --profile ABSOLUTE_PROFILE\n";
    return 2;
  }
  auto profile = [&] {
    if (!defaultProfile) { return biglybtc::platform::pathFromUtf8(argv[profileIndex]); }
    return biglybtc::platform::defaultBiglyBtProfile(nativePath(QDir::homePath()));
  }();
  std::error_code pathError;
  profile.make_preferred();
  if (defaultProfile && profile.is_absolute() && profile == profile.lexically_normal()) {
#ifndef _WIN32
    // Preserve the profile path policy before creating anything through a symlink.
    if (std::filesystem::weakly_canonical(profile, pathError) == profile && !pathError) {
      std::filesystem::create_directories(profile.parent_path(), pathError);
      if (!pathError && ::mkdir(profile.c_str(), S_IRWXU) != 0 && errno != EEXIST) {
        pathError = {errno, std::generic_category()};
      }
    }
#else
    // The roaming known folder can be redirected by Windows or group policy.
    std::filesystem::create_directories(profile, pathError);
#endif
  }
  const auto canonical = pathError ? std::filesystem::path{} :
      std::filesystem::canonical(profile, pathError).make_preferred();
#ifdef _WIN32
  // The roaming known folder can be redirected by Windows or group policy.
  if (defaultProfile && !pathError && profile.is_absolute()) { profile = canonical; }
#endif
  const auto normalized = profile.lexically_normal();
  if (pathError || !profile.is_absolute() || canonical != profile || normalized != profile
      || !std::filesystem::is_directory(profile, pathError)) {
    if (defaultProfile) {
      reportStartupFailure(QObject::tr("BiglyBT's default profile directory is unavailable: %1")
#ifdef _WIN32
          .arg(QString::fromStdWString(profile.native())));
#else
          .arg(QFile::decodeName(profile.c_str())));
#endif
    } else {
      const auto message = QObject::tr("Use an existing absolute profile directory without symbolic links");
      if (headless) { std::cerr << message.toUtf8().constData() << '\n'; }
      else { reportStartupFailure(message); }
    }
    return 2;
  }
  if (headless) {
    return biglybtc::app::runHeadless(argc, argv, normalized, *headless);
  }
  unsigned int port = 0;
  if (local) {
    const bool generated = biglybtc::platform::isGeneratedTransferProfile(normalized);
    const std::string_view portText(argv[3]);
    const auto parsed = std::from_chars(portText.data(), portText.data() + portText.size(), port);
    if (!generated || parsed.ec != std::errc{} || parsed.ptr != portText.data() + portText.size() || port > 65535) {
      std::cerr << "Use a generated biglybtc-* profile in the temporary directory and an owned endpoint (0 for an offline preview)\n";
      return 2;
    }
  }
  std::filesystem::path countryDatabase;
  const int countryOption = normal ? 3 : 4;
  std::optional<biglybtc::app::I2pServiceOptions> i2pOptions;
  std::optional<biglybtc::app::LocalMediaInterface> mediaInterface;
  std::optional<biglybtc::app::LocalMediaFfmpeg> mediaFfmpeg;
  std::optional<biglybtc::app::LocalMediaProgram> mediaInfo;
  for(int option=countryOption;option<argc;option+=2){
    if(option+1>=argc){std::cerr<<"Missing option value\n";return 2;}
    if(std::string_view(argv[option])=="--country-db"&&countryDatabase.empty()){
      countryDatabase=biglybtc::platform::pathFromUtf8(argv[option+1]);if(!countryDatabase.is_absolute()){std::cerr<<"Country database needs an absolute directory\n";return 2;}
    } else if (std::string_view(argv[option]) == "--media-lan" && !mediaInterface) {
      const std::string_view value(argv[option + 1]);
      const auto separator = value.find('=');
      if (separator == std::string_view::npos || separator == 0 || separator > 128 ||
          value.size() - separator - 1 < 7 || value.size() - separator - 1 > 15) {
        std::cerr << "Use --media-lan INTERFACE=IPV4\n";
        return 2;
      }
      mediaInterface.emplace(biglybtc::app::LocalMediaInterface{
          QString::fromUtf8(value.substr(0, separator)), QString::fromLatin1(value.substr(separator + 1))});
    } else if (std::string_view(argv[option]) == "--media-ffmpeg" || std::string_view(argv[option]) == "--media-info") {
      const bool analysis = std::string_view(argv[option]) == "--media-info";
      if (analysis && !biglybtc::app::mediaAnalysisSupported) {
        std::cerr << "MediaInfo isolation is unavailable on this platform\n";
        return 2;
      }
      auto& program = analysis ? mediaInfo : mediaFfmpeg;
      if (program) { std::cerr << "Repeated media executable option\n"; return 2; }
      const std::string_view value(argv[option + 1]);
      const auto separator = value.rfind('=');
      const auto executable = value.substr(0, separator);
      if (separator == std::string_view::npos ||
          !biglybtc::platform::pathFromUtf8(executable).is_absolute() || value.size() - separator - 1 != 64 ||
          !std::ranges::all_of(value.substr(separator + 1), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
          })) {
        std::cerr << "Use " << argv[option] << " ABSOLUTE_PATH=SHA256\n";
        return 2;
      }
      program.emplace(biglybtc::app::LocalMediaProgram{
#ifdef _WIN32
          QString::fromUtf8(executable.data(), static_cast<qsizetype>(executable.size())),
#else
          QString::fromLocal8Bit(executable.data(), static_cast<qsizetype>(executable.size())),
#endif
          QByteArray::fromHex(QByteArray(value.data() + separator + 1, 64))});
    }else if((std::string_view(argv[option])=="--private-i2p"||std::string_view(argv[option])=="--i2p-router")&&!i2pOptions){
#if BIGLYBTC_HOST_I2P_OWNER
      unsigned int routerPort=0;const std::string_view value(argv[option+1]);
      const auto parsed=std::from_chars(value.data(),value.data()+value.size(),routerPort);
      if(parsed.ec!=std::errc{}||parsed.ptr!=value.data()+value.size()||!routerPort||routerPort>65535){std::cerr<<"Use a numeric owned loopback I2CP port\n";return 2;}
      i2pOptions.emplace();i2pOptions->routerPort=static_cast<unsigned short>(routerPort);i2pOptions->publicCoexistence=std::string_view(argv[option])=="--i2p-router";
#else
      std::cerr<<"This build has no privately approved I2P provider\n";return 2;
#endif
    }else{std::cerr<<"Unknown or repeated option\n";return 2;}
  }

  if (mediaFfmpeg && !mediaInterface) { std::cerr << "Select --media-lan when configuring renderer conversion\n"; return 2; }
  if(local&&i2pOptions&&i2pOptions->publicCoexistence){std::cerr<<"Use --profile for shared Public and I2P startup\n";return 2;}
  try {
    if (!std::setlocale(LC_CTYPE, "")) { throw std::runtime_error("Unable to initialize the filesystem character locale"); }
    biglybtc::app::detail::installApplicationConsole();
    biglybtc::app::detail::installWaylandConsoleFilter();
    QApplication application(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("BiglyBTC"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    QGuiApplication::setDesktopFileName(packagedDesktop && normal
        ? QStringLiteral("BiglyBTC") : QStringLiteral("BiglyBTC-preview"));
    QIcon icon;
    for (const int size : {16, 32, 48, 64, 128, 256}) {
      icon.addFile(QStringLiteral(":/biglybtc/icons/%1/biglybtc.png").arg(size), QSize(size, size));
    }
    QApplication::setWindowIcon(icon);
    biglybtc::ui::LibraryWindow window;
    window.setOfflinePreview(!normal && port == 0);
    if (!normal && port == 0) {
      window.setWindowTitle(QStringLiteral("BiglyBTC — Offline preview"));
    }
    const auto executable = std::filesystem::canonical(nativePath(QCoreApplication::applicationFilePath()));
    const auto root = executable.parent_path().parent_path();
#ifndef BIGLYBTC_BUILTIN_DESKTOP_MODULES
    const auto modulePath = [&](const char* name) {
      for (const auto& directory : {root / "lib", root / "lib/biglybtc/lib", executable.parent_path()}) {
        const auto module = directory / name;
        if (std::filesystem::exists(module)) {
          return module;
        }
      }
      return executable.parent_path() / name;
    };
#endif
    bool packagedCountryDatabase = false;
    if (normal && countryDatabase.empty()) {
      const auto data = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
      std::error_code error;
      if (!data.isEmpty()) {
        const auto candidate = nativePath(data) / "geoip";
        if (std::filesystem::is_directory(candidate, error)) { countryDatabase = candidate; }
      }
      if (packagedDesktop && countryDatabase.empty()) {
#ifdef __APPLE__
        const auto candidate = root / "Resources/geoip";
#else
        const auto prefix = root == "/usr/lib/biglybtc" ? std::filesystem::path("/usr") : root;
        const auto candidate = prefix / "share/BiglyBTC/geoip";
#endif
        if (std::filesystem::is_directory(candidate, error)) {
          countryDatabase = candidate;
          packagedCountryDatabase = true;
        }
      }
    }
    biglybtc::app::SessionBridge::CountryProviderFactory countryFactory;
    if (!countryDatabase.empty()) {
#ifdef BIGLYBTC_BUILTIN_DESKTOP_MODULES
      countryFactory = [countryDatabase, packagedCountryDatabase](const biglybtc::storage::ProfileLease& lease) {
        auto provider = biglybtc::storage::loadBuiltinCountryProvider(lease, biglybtc_builtin_location_entry,
            countryDatabase, packagedCountryDatabase);
#else
#ifdef _WIN32
      const auto module = modulePath("BiglyBTC-plugin-azlocprov.dll");
#else
      const auto module = modulePath("BiglyBTC-plugin-azlocprov.so");
#endif
      const biglybtc::storage::CountryModuleApproval approval{biglybtc::app::country_bundle::Sha256,
          biglybtc::app::country_bundle::Bytes, biglybtc::app::country_bundle::Version};
      countryFactory = [module, approval, countryDatabase, packagedCountryDatabase](const biglybtc::storage::ProfileLease& lease) {
        auto provider = biglybtc::storage::loadApprovedCountryProvider(lease, module, approval, countryDatabase, packagedCountryDatabase);
#endif
        if (!provider) { std::cerr << "Country provider unavailable: " << provider.error().message << '\n'; return std::unique_ptr<biglybtc::storage::CountryProvider>{}; }
        return std::move(*provider);
      };
    }
#ifdef BIGLYBTC_BUILTIN_DESKTOP_MODULES
    biglybtc::app::SessionBridge::SchedulerFactory schedulerFactory=[](const biglybtc::storage::ProfileLease& lease){
      auto loaded=biglybtc::storage::loadBuiltinSchedulerService(lease, biglybtc_builtin_scheduler_entry);
#else
#ifdef _WIN32
    const auto schedulerModule = modulePath("BiglyBTC-plugin-SpeedScheduler.dll");
#else
    const auto schedulerModule = modulePath("BiglyBTC-plugin-SpeedScheduler.so");
#endif
    const biglybtc::storage::SchedulerModuleApproval schedulerApproval{
        biglybtc::app::scheduler_bundle::Sha256,biglybtc::app::scheduler_bundle::Bytes,biglybtc::app::scheduler_bundle::Version};
    biglybtc::app::SessionBridge::SchedulerFactory schedulerFactory=[schedulerModule,schedulerApproval](const biglybtc::storage::ProfileLease& lease){
      auto loaded=biglybtc::storage::loadApprovedSchedulerService(lease,schedulerModule,schedulerApproval);
#endif
      if(!loaded){throw std::runtime_error(loaded.error().message);}return std::move(*loaded);
    };
    biglybtc::app::SessionBridge bridge(nullptr, std::move(countryFactory), {}, std::move(schedulerFactory),std::move(i2pOptions));
    biglybtc::app::bindLocalMediaControls(window, bridge, std::move(mediaInterface), std::move(mediaFfmpeg),
        std::move(mediaInfo));
    biglybtc::app::bindLocalRpcControls(window, bridge);
#ifndef _WIN32
    biglybtc::app::bindNativePluginUpdateControls(window, bridge);
    if (biglybtc::app::NativePluginPublicKey[0] != '\0') {
      auto helper = root / "libexec/biglybtc-plugin-release-trial";
      if (!std::filesystem::exists(helper)) {
        helper = root / "lib/biglybtc/libexec/biglybtc-plugin-release-trial";
      }
      if (!std::filesystem::exists(helper)) {
        helper = root / "services/biglybtc-plugin-release-trial";
      }
      auto channel = std::make_shared<biglybtc::app::NativePluginUpdateChannel>();
      channel->publicKey = QByteArray::fromHex(biglybtc::app::NativePluginPublicKey);
      channel->trial = {QString::fromStdString(helper.string()),
          QByteArray::fromHex(biglybtc::app::PluginTrialHelperDigest)};
      channel->download.deliveryHosts = {QStringLiteral("release-assets.githubusercontent.com")};
      channel->countryDatabase = countryDatabase;
      if (!bridge.configureNativePluginUpdates(std::move(channel))) {
        throw std::runtime_error("Could not initialize the native plugin update channel");
      }
    }
#endif
    using Window = biglybtc::ui::LibraryWindow;
    using Bridge = biglybtc::app::SessionBridge;
    bridge.connectChats(&window);
    QObject::connect(&bridge,&Bridge::subscriptionDiscoveryReady,&window,&Window::setSubscriptionDiscovery);
    QObject::connect(&window,&Window::subscriptionDiscoveryRequested,&bridge,
        [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::SubscriptionDiscoveryCommand command) {
          const auto key=command.key;
          if (owner&&view&&!owner->findSubscriptions(std::move(command))&&view) { view->refuseSubscriptionDiscovery(key); }
        });
    QObject::connect(&window,&Window::subscribeToDiscoveryRequested,&bridge,
        [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::SubscriptionDiscoveryKey key,QByteArray sid) {
          if (owner&&view&&!owner->subscribeToDiscovery(key,std::move(sid))&&view) { view->refuseSubscriptionDiscovery(key); }
        });
    QObject::connect(&bridge,&Bridge::subscriptionCatalogReady,&window,&Window::setSubscriptionCatalog);
    QObject::connect(&bridge,&Bridge::subscriptionReady,&window,&Window::setSubscriptionResult);
    QObject::connect(&bridge,&Bridge::subscriptionHistoryChanged,&window,&Window::subscriptionHistoryChanged);
    QObject::connect(&bridge,&Bridge::subscriptionUpgradeAvailable,&window,
        [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](quint64 session,quint64 request,const QString& name,quint32 version) {
          if (!owner||!view) { return; }
          auto* prompt=new QMessageBox(QMessageBox::Question,QObject::tr("Update subscription"),
              QObject::tr("Install version %1 of “%2” over I2P?").arg(version).arg(name),
              QMessageBox::Yes|QMessageBox::No,view);
          prompt->setTextFormat(Qt::PlainText);
          prompt->setDefaultButton(QMessageBox::No);
          prompt->setAttribute(Qt::WA_DeleteOnClose);
          QObject::connect(prompt,&QMessageBox::finished,view,[owner,session,request](int answer) {
            if (owner) { owner->answerSubscriptionUpgrade(session,request,answer==QMessageBox::Yes); }
          });
          prompt->open();
        });
    QObject::connect(&window,&Window::subscriptionCatalogRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::SubscriptionCatalogKey key){if(owner&&view&&!owner->subscriptionCatalog(key)&&view){view->rejectSubscriptionCatalog(key);}});
    QObject::connect(&window,&Window::subscriptionCommandRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::SubscriptionCommand command){if(owner&&view&&!owner->subscriptionCommand(command)&&view){view->rejectSubscriptionCommand(command);}});
    QObject::connect(&window,&Window::subscriptionCancelRequested,&bridge,&Bridge::cancelSubscription);
    QObject::connect(&bridge,&Bridge::metasearchCatalogReady,&window,&Window::setMetasearchCatalog);
    QObject::connect(&bridge,&Bridge::metasearchReady,&window,&Window::setMetasearchResult);
    QObject::connect(&bridge,&Bridge::metasearchDownloadReady,&window,&Window::setMetasearchDownloadResult);
    QObject::connect(&window,&Window::metasearchCatalogRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::MetasearchCatalogKey key){if(owner&&view&&!owner->metasearchCatalog(key)&&view){view->rejectMetasearchCatalog(key);}});
    QObject::connect(&window,&Window::metasearchRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::MetasearchQueryCommand command){if(owner&&view&&!owner->metasearchQuery(command)&&view){view->rejectMetasearchSearch(command);}});
    QObject::connect(&window,&Window::metasearchCancelRequested,&bridge,&Bridge::cancelMetasearch);
    QObject::connect(&window,&Window::metasearchDownloadRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::MetasearchDownloadCommand command){if(owner&&view&&!owner->metasearchDownload(command)&&view){view->rejectMetasearchDownload(command);}});
    QObject::connect(&window,&Window::metasearchDownloadCancelRequested,&bridge,&Bridge::cancelMetasearchDownload);
    QObject::connect(&window,&Window::metasearchMagnetConfirmed,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::MetasearchMagnetSubmission command){if(owner&&view&&!owner->confirmMetasearchMagnet(command)&&view){view->rejectMetasearchMagnet(command);}});
    QObject::connect(&bridge,&Bridge::rssCatalogReady,&window,&Window::setRssCatalog);
    QObject::connect(&bridge,&Bridge::rssFetchReady,&window,&Window::setRssFetchResult);
    QObject::connect(&window,&Window::rssCatalogRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::RssCatalogRequest request){if(owner&&view&&!owner->rssCatalog(request)&&view){view->rejectRssCatalog(request);}});
    QObject::connect(&window,&Window::rssFetchRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::RssFetchCommand command){if(owner&&view&&!owner->rssFetch(command)&&view){view->rejectRssFetch(command);}});
    QObject::connect(&window,&Window::rssCancelRequested,&bridge,&Bridge::cancelRssFetch);
    QObject::connect(&bridge,&Bridge::tagChipAssignmentFinished,&window,&Window::setTagChipAssignmentResult);
    QObject::connect(&window,&Window::tagChipAssignmentRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::TagChipAssignmentCommand command){if(owner&&view&&!owner->assignTagChip(command)&&view){view->rejectTagChipAssignment(command);}});
    QObject::connect(&bridge,&Bridge::tagStripSettingsSaved,&window,&Window::setTagStripSettingsResult);
    QObject::connect(&window,&Window::tagStripSettingsRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::TagStripSettingsCommand command){if(owner&&view&&!owner->saveTagStripSettings(command)&&view){view->rejectTagStripSettings(command);}});
    QObject::connect(&bridge,&Bridge::categoryCommandFinished,&window,&Window::setCategoryCommandFinished);
    QObject::connect(&window,&Window::downloadHistoryCommandRequested,&bridge,[&](biglybtc::ui::DownloadHistoryCommand request){
      if(!bridge.downloadHistoryCommand(request)){window.rejectDownloadHistoryCommand(request);}
    });
    QObject::connect(&bridge,&Bridge::downloadHistoryCommandFinished,&window,&Window::setDownloadHistoryCommandFinished);
    QObject::connect(&window, &Window::downloadArchiveRequested, &bridge, &Bridge::loadDownloadArchive);
    QObject::connect(&window, &Window::archiveDownloadRequested, &bridge, &Bridge::archiveStoppedDownload);
    QObject::connect(&window, &Window::archiveRestoreRequested, &bridge, &Bridge::restoreArchivedDownloads);
    QObject::connect(&window, &Window::archiveRemoveRequested, &bridge, &Bridge::removeArchivedDownloads);
    QObject::connect(&window, &Window::backupSavedProfileRequested, &bridge, &Bridge::backupSavedProfile);
    QObject::connect(&window, &Window::automaticProfileBackupRequested, &bridge, &Bridge::runAutomaticProfileBackup);
    QObject::connect(&window, &Window::restoreProfileBackupRequested, &bridge, &Bridge::restoreProfileBackup);
    QObject::connect(&window, &Window::stageProfileRestoreRequested, &bridge, &Bridge::stageProfileRestore);
    QObject::connect(&bridge, &Bridge::downloadArchiveLoaded, &window, &Window::showDownloadArchive);
    QObject::connect(&window,&Window::categoryCommandRequested,&bridge,
      [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::CategoryCommand command){
        if(owner&&view&&!owner->categoryCommand(command)&&view){view->rejectCategoryCommand(command);}
      });
    QObject::connect(&bridge,&Bridge::allTrackersReady,&window,&Window::setAllTrackers);
    QObject::connect(&window,&Window::allTrackersRequested,&bridge,
      [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](
          quint64 session,quint64 request,bool apply,QStringList origins){
        if(!owner||!view){return;}
        if(!owner->allTrackers(session,request,apply,std::move(origins))&&view){
          auto rejected=std::make_shared<biglybtc::ui::AllTrackersViewResult>();
          rejected->session=session;rejected->request=request;
          rejected->failure=Window::tr("The tracker request is unavailable during the current profile operation.");
          view->setAllTrackers(std::move(rejected));
        }
      });
    QObject::connect(&bridge,&Bridge::manualTagCommandFinished,&window,&Window::setManualTagCommandFinished);
    QObject::connect(&window,&Window::manualTagCommandRequested,&bridge,
      [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::ManualTagCommand command){
        if(owner&&view&&!owner->manualTagCommand(command)&&view){view->rejectManualTagCommand(command);}
      });
    QObject::connect(&bridge,&Bridge::ratingSortSaved,&window,&Window::setRatingSortSaved);
    QObject::connect(&window,&Window::ratingSortRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](quint64 session,bool personal){if(owner&&view&&!owner->setRatingPersonalSort(session,personal)&&view){view->setRatingSortSaved(session,personal,Window::tr("Wait for the current operation before changing rating sorting"));}});
    QObject::connect(&bridge,&Bridge::quickRatingSaved,&window,&Window::setQuickRatingSaved);
    QObject::connect(&window,&Window::quickRatingRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::QuickRatingSubmission value){if(owner&&view&&!owner->quickLocalRating(value)&&view){auto failed=std::make_shared<biglybtc::ui::LocalRatingSavePacket>();failed->identity=value.identity;failed->failure=Window::tr("Wait for the current operation before rating");view->setQuickRatingSaved(std::move(failed));}});
    QObject::connect(&bridge,&Bridge::localRatingReady,&window,&Window::setLocalRating);
    QObject::connect(&bridge,&Bridge::localRatingSaved,&window,&Window::setLocalRatingSaved);
    QObject::connect(&window,&Window::localRatingRequested,&bridge,
      [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::LocalRatingRequest request){
        if(owner&&view&&!owner->loadLocalRating(request)&&view){view->rejectLocalRatingRequest(request);}
      });
    QObject::connect(&window,&Window::localRatingSaveRequested,&bridge,
      [owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::LocalRatingSubmission value){
        if(owner&&view&&!owner->saveLocalRating(value)&&view){view->rejectLocalRatingSave(value);}
      });
    QObject::connect(&bridge,&Bridge::schedulerReady,&window,&Window::setScheduler);
    QObject::connect(&bridge,&Bridge::schedulerSaved,&window,&Window::setSchedulerSaved);
    QObject::connect(&window,&Window::schedulerRequested,&bridge,[&](biglybtc::ui::SchedulerRequest request){
      if(!bridge.loadScheduler(request)){window.rejectSchedulerRequest(request);}
    });
    QObject::connect(&window,&Window::schedulerSaveRequested,&bridge,[&](biglybtc::ui::SchedulerSubmission submission){
      if(!bridge.saveScheduler(submission)){window.rejectSchedulerSave(submission);}
    });
    QObject::connect(&bridge, &Bridge::optionsReady, &window, &Window::setOptions);
    QObject::connect(&bridge, &Bridge::optionsSaved, &window, &Window::setOptionsSaved);
    QObject::connect(&bridge, &Bridge::intakeDefaultsReady, &window, &Window::setIntakeDefaults);
    QObject::connect(&window, &Window::javaPluginInventoryRequested, &bridge, [&](quint64 session) {
      if (!bridge.loadJavaPluginInventory(session)) {
        window.setJavaPluginInventory({session, {}, application.translate("LibraryWindow", "Plugin inventory is unavailable.")});
      }
    });
    QObject::connect(&bridge, &Bridge::javaPluginInventoryReady, &window, &Window::setJavaPluginInventory);
    QObject::connect(&window, &Window::optionsRequested, &bridge, [&](biglybtc::ui::OptionsRequest request) {
      if (!bridge.loadOptions(request)) { window.rejectOptionsRequest(request); }
    });
    QObject::connect(&window, &Window::optionsSaveRequested, &bridge, [&](biglybtc::ui::OptionsSubmission submission) {
      if (!bridge.saveOptions(submission)) { window.rejectOptionsSave(submission); }
    });
    QObject::connect(&bridge, &Bridge::snapshotReady, &window, &Window::setPresentation);
    QObject::connect(&bridge, &Bridge::i2pReady, &window, &Window::setI2p);
    QObject::connect(&bridge, &Bridge::progressBatchReady, &window, &Window::setTelemetryBatch);
    QObject::connect(&bridge, &Bridge::detailsReady, &window, &Window::setDetails);
    QObject::connect(&bridge,&Bridge::publicationCatalogReady,&window,&Window::setPublicationCatalog);
    QObject::connect(&bridge,&Bridge::publicationReady,&window,&Window::setPublicationResult);
    QObject::connect(&bridge,&Bridge::recheckReady,&window,&Window::setRecheckProgress);
    QObject::connect(&window,&Window::recheckRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::RecheckRequest request){if(owner&&view&&!owner->forceRecheck(request)&&view){view->rejectRecheck(request.key);}});
    QObject::connect(&window,&Window::recheckCancelRequested,&bridge,&Bridge::cancelRecheck);
    QObject::connect(&window,&Window::publicationCatalogRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::PublicationCatalogKey key){if(owner&&view&&!owner->publicationCatalog(key)&&view){view->rejectPublicationCatalog(key);}});
    QObject::connect(&window,&Window::publicationRequested,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::PublicationCommand command){if(owner&&view&&!owner->publicationCommand(command)&&view){view->rejectPublication(command);}});
    QObject::connect(&window,&Window::publicationConfirmed,&bridge,[owner=QPointer<Bridge>(&bridge),view=QPointer<Window>(&window)](biglybtc::ui::PublicationConfirmation command){if(owner&&view&&!owner->confirmPublication(command)&&view){view->rejectPublicationConfirmation(command);}});
    QObject::connect(&window,&Window::publicationCancelRequested,&bridge,&Bridge::cancelPublication);
    QObject::connect(&bridge, &Bridge::savedServicesReady, &window, &Window::setSavedServices);
    QObject::connect(&bridge, &Bridge::statisticsReady, &window, &Window::setStatistics);
    QObject::connect(&bridge, &Bridge::historyChanged, &window, &Window::setHistoryRevision);
    QObject::connect(&bridge, &Bridge::historyReady, &window, &Window::setHistory);
    QObject::connect(&bridge, &Bridge::historyWeekReady, &window, &Window::setHistoryWeek);
    QObject::connect(&bridge, &Bridge::historyMonthReady, &window, &Window::setHistoryMonth);
    QObject::connect(&bridge, &Bridge::historyRangeReady, &window, &Window::setHistoryRange);
    QObject::connect(&bridge, &Bridge::engineStatisticsReady, &window, &Window::setEngineStatistics);
    QObject::connect(&bridge, &Bridge::columnLayoutSessionReady, &window, &Window::beginColumnLayoutSession);
    QObject::connect(&bridge, &Bridge::columnLayoutsReady, &window, &Window::setColumnLayouts);
    QObject::connect(&bridge, &Bridge::initialColumnLayoutsReady, &window, &Window::setInitialColumnLayouts);
    QObject::connect(&bridge, &Bridge::columnLayoutSaved, &window, &Window::setColumnLayoutSaved);
    QObject::connect(&bridge, &Bridge::busyChanged, &window, &Window::setBusy);
    QObject::connect(&bridge, &Bridge::messageReady, &window, &Window::setMessage);
    QObject::connect(&window, &Window::refreshRequested, &bridge, &Bridge::refresh);
    QObject::connect(&window, &Window::downloadActionRequested, &bridge, &Bridge::downloadAction);
    QObject::connect(&window, &Window::timedPauseRequested, &bridge, &Bridge::pauseFor);
    QObject::connect(&window, &Window::torrentDiscoveryRequested, &bridge, &Bridge::setTorrentDiscovery);
    QObject::connect(&window, &Window::hybridCompanionRequested, &bridge, &Bridge::createHybridCompanion);
    QObject::connect(&window, &Window::filePolicyRequested, &bridge, &Bridge::filePolicy);
    QObject::connect(&window, &Window::fileCompactionRequested, &bridge, &Bridge::compactFile);
    QObject::connect(&window,&Window::fileOperationPlanRequested,&bridge,[&](biglybtc::ui::FileOperationRequest r){if(!bridge.prepareFileOperation(r)){window.rejectFileOperationRequest(r);}});
    QObject::connect(&window,&Window::fileOperationExecuteRequested,&bridge,[&](biglybtc::ui::FileOperationSubmission r){if(!bridge.executeFileOperation(r)){window.rejectFileOperationSubmission(r);}});
    QObject::connect(&window,&Window::fileOperationCancelRequested,&bridge,&Bridge::cancelFileOperation);
    QObject::connect(&window,&Window::torrentCreateRequested,&bridge,[&](biglybtc::ui::TorrentCreationRequest r){if(!bridge.createTorrent(r)){window.rejectTorrentCreationRequest(r);}});
    QObject::connect(&window,&Window::torrentCreateCancelRequested,&bridge,&Bridge::cancelTorrentCreation);
    QObject::connect(&bridge,&Bridge::fileOperationPrepared,&window,&Window::setFileOperationPlan);
    QObject::connect(&bridge,&Bridge::fileOperationFinished,&window,&Window::setFileOperationResult);
    QObject::connect(&bridge,&Bridge::torrentCreationProgress,&window,&Window::setTorrentCreationProgress);
    QObject::connect(&bridge,&Bridge::torrentCreated,&window,&Window::setTorrentCreationResult);
    QObject::connect(&window, &Window::torrentImportRequested, &bridge, &Bridge::torrentImport);
    QObject::connect(&window,&Window::torrentIntakeRequested,&bridge,[&](biglybtc::ui::TorrentIntakeRequest r){if(!bridge.previewTorrentIntake(r)){window.rejectTorrentIntake(r);}});
    QObject::connect(&window,&Window::torrentIntakeSubmitted,&bridge,[&](biglybtc::ui::TorrentIntakeSubmission r){if(!bridge.importTorrentFiles(r)){window.rejectTorrentIntakeSubmission(r);}});
    QObject::connect(&bridge,&Bridge::torrentIntakeReady,&window,&Window::setTorrentIntake);
    QObject::connect(&bridge,&Bridge::torrentIntakeFinished,&window,&Window::setTorrentIntakeFinished);
    QObject::connect(&bridge, &Bridge::donationReminderReady, &window, &Window::showDonationReminder);
    QObject::connect(&window, &Window::donationDialogVisibilityChanged, &bridge, &Bridge::setDonationDialogOpen);
    QObject::connect(&window, &Window::donationPreferenceRequested, &bridge, [&](quint64 session, bool donated) {
      if (!bridge.updateDonationPreference(session, donated)) {
        window.setMessage(QObject::tr("The donation reminder choice could not be saved. Please try again."));
      }
    });
    QObject::connect(&window, &Window::magnetImportRequested, &bridge, &Bridge::magnetImport);
    QObject::connect(&window, &Window::continueRequested, &bridge, &Bridge::continueDownload);
    QObject::connect(&window,&Window::torrentTrackerRequested,&bridge,[&](biglybtc::ui::TorrentTrackerCommand command){if(!bridge.torrentTracker(command)){window.setTorrentTrackerFinished(command.session,command.request,QObject::tr("The operation was not accepted; wait and retry"));}});
    QObject::connect(&bridge,&Bridge::torrentTrackerFinished,&window,&Window::setTorrentTrackerFinished);
    QObject::connect(&window,&Window::torrentOptionsRequested,&bridge,[&](biglybtc::ui::TorrentOptionsCommand command){if(!bridge.torrentOptions(command)){window.setTorrentOptionsFinished(command.session,command.request,QObject::tr("The operation was not accepted; wait and retry"));}});
    QObject::connect(&bridge,&Bridge::torrentOptionsFinished,&window,&Window::setTorrentOptionsFinished);
    QObject::connect(&window,&Window::torrentDetailObservationChanged,&bridge,&Bridge::setTorrentDetailInterest);
    QObject::connect(&bridge,&Bridge::torrentDetailReady,&window,&Window::setTorrentDetailSnapshot);
    QObject::connect(&window,&Window::peersObservationChanged,&bridge,&Bridge::setPeersActive);
    QObject::connect(&bridge,&Bridge::peersReady,&window,&Window::setPeersSnapshot);
    QObject::connect(&window, &Window::detailsRequested, &bridge, &Bridge::details);
    QObject::connect(&window, &Window::savedServicesRequested, &bridge, &Bridge::savedServices);
    QObject::connect(&window, &Window::statisticsRequested, &bridge, &Bridge::statistics);
    QObject::connect(&window, &Window::historyRequested, &bridge, &Bridge::history);
    QObject::connect(&window, &Window::historyWeekRequested, &bridge, &Bridge::historyWeek);
    QObject::connect(&window, &Window::historyMonthRequested, &bridge, &Bridge::historyMonth);
    QObject::connect(&window, &Window::historyRangeRequested, &bridge, &Bridge::historyRange);
    QObject::connect(&window, &Window::columnLayoutsRequested, &bridge, &Bridge::columnLayouts);
    QObject::connect(&window, &Window::columnLayoutSaveRequested, &bridge, &Bridge::saveColumnLayout);
    QObject::connect(&window, &Window::cancelRequested, &bridge, &Bridge::cancel);
    QObject::connect(&window, &Window::manualTagStatisticsRequested, &bridge, &Bridge::manualTagStatistics);
    QObject::connect(&bridge, &Bridge::manualTagStatisticsReady, &window, &Window::setManualTagStatistics);
    QObject::connect(&window, &Window::countryStatisticsRequested, &bridge, &Bridge::countryStatistics);
    QObject::connect(&bridge, &Bridge::countryStatisticsReady, &window, &Window::setCountryStatistics);
    if (normal) { bridge.openNormal(profile); }
    else { bridge.open(profile, static_cast<unsigned short>(port)); }
    window.enableSessionCloseHandshake();
    QObject::connect(&bridge, &Bridge::nativeSessionReady, &window, &Window::setNativeSession);
    QObject::connect(&bridge, &Bridge::overallReady, &window, &Window::setOverall);
    QObject::connect(&bridge, &Bridge::fileMergeReady, &window, &Window::setFileMerge);
    QObject::connect(&bridge, &Bridge::runtimeMetricsReady, &window, &Window::setRuntimeMetrics);
    QObject::connect(&bridge, &Bridge::azureusStatisticsReady, &window, &Window::setAzureusStatistics);
    QObject::connect(&bridge, &Bridge::liveSpeedManagerReady, &window, &Window::setLiveSpeedManager);
    QObject::connect(&window, &Window::markRequested, &bridge, &Bridge::markStatistics);
    quint64 rpcLifecycleSession = 0;
    bool rpcRestartRequested = false;
    bool restartAfterClose = false;
    QObject::connect(&bridge, &Bridge::localRpcLifecycleRequested, &window, [&](quint64 session, bool restart) {
      if (window.requestLocalRpcClose(session)) { rpcLifecycleSession = session; rpcRestartRequested = restart; }
      else { bridge.rejectLocalRpcLifecycle(session); }
    });
    QObject::connect(&window, &Window::sessionCloseRequested, &bridge, [&] {
      if (!bridge.closeSession()) {
        window.retrySessionClose();
        window.setMessage(QStringLiteral("Cannot close the native session yet; retry closing the window"));
      }
    });
    QObject::connect(&bridge,&Bridge::sessionCloseWarning,&window,[&](QString failure){QMessageBox::warning(&window,QObject::tr("Some torrent progress was not saved"),failure);});
    QObject::connect(&bridge, &Bridge::sessionClosed, &window, [&](quint64 session, bool joined, bool released) {
      restartAfterClose = rpcRestartRequested && rpcLifecycleSession == session && joined && released;
      window.completeSessionClose();
    });
    QObject::connect(&bridge, &Bridge::sessionCloseFailed, &window, [&] {
      if (rpcLifecycleSession) { bridge.rejectLocalRpcLifecycle(rpcLifecycleSession); }
      rpcLifecycleSession = 0;
      rpcRestartRequested = false;
      window.retrySessionClose();
    });
    QObject::connect(&bridge,&Bridge::recoveryCloseOffered,&window,&Window::offerRecoveryClose);
    QObject::connect(&window,&Window::sessionCloseWithoutCheckpointRequested,&bridge,[&](quint64 session){
      if(!bridge.closeSessionWithoutCheckpoint(session)){window.retrySessionClose();}
    });
    QObject::connect(&bridge,&Bridge::sessionClosedWithoutCheckpoint,&window,[&](quint64,bool,bool){window.completeSessionClose();});
    window.show();
    const auto exitCode = application.exec();
    if (exitCode || !restartAfterClose) { return exitCode; }
    if (QProcess::startDetached(QCoreApplication::applicationFilePath(), QCoreApplication::arguments().mid(1))) { return 0; }
    reportStartupFailure(QObject::tr("Could not restart BiglyBTC."));
    return 1;
  } catch (const std::exception& error) {
    reportStartupFailure(QString::fromLocal8Bit(error.what()));
    return 1;
  }
}
