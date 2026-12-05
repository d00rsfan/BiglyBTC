// SPDX-License-Identifier: GPL-2.0-or-later
#include "ffmpeg_process.hpp"
#include "generic_renderer_profiles.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonObject>
#include <QThread>
#include <iostream>
#include <algorithm>
#include <stdexcept>

using namespace biglybtc::media;
using namespace std::chrono_literals;

void require(bool accepted,const char* reason) {
  if(!accepted){throw std::runtime_error(reason);}
}
bool waitFor(const auto& predicate,int limit=5000) {
  QElapsedTimer timer;
  timer.start();
  while(!predicate()&&timer.elapsed()<limit){
    QCoreApplication::processEvents();
    QThread::msleep(3);
  }
  return predicate();
}
bool terminal(FfmpegJobState value) {
  return value==FfmpegJobState::Produced||value==FfmpegJobState::Failed||
      value==FfmpegJobState::Cancelled||value==FfmpegJobState::TimedOut;
}
int fixtureChild(int argc, char** argv) {
  bool earlyExit = false;
  bool rangeInput = false;
  std::string_view protocols;
  for(int i = 1; i + 1 < argc; ++i){
    if(QByteArrayView(argv[i]) == "-protocol_whitelist"){
      protocols = argv[i+1];
    }
    if(QByteArrayView(argv[i]) == "-f"){
      earlyExit = QByteArrayView(argv[i+1]) == "mpegts";
      rangeInput = QByteArrayView(argv[i+1]) == "concat";
      break;
    }
  }
  std::string scenario;
  if(!earlyExit){std::getline(std::cin, scenario);}
  const auto option = [&](std::string_view name) -> std::string_view {
    for (int i = 1; i + 1 < argc; ++i) {
      if (std::string_view(argv[i]) == name) { return argv[i+1]; }
    }
    return {};
  };
  if (scenario == "console-h264") {
    if (argc < 5 || std::string_view(argv[argc-3]) != "mp4" || option("-c:v") != "libx264" ||
        option("-profile:v") != "high" || option("-coder:v") != "cabac" || option("-bf") != "4" ||
        option("-refs") != "4" || option("-maxrate") != "15000k" || option("-bufsize") != "8000k" ||
        option("-fpsmax") != "30" || option("-c:a") != "aac" || option("-b:a") != "160000") { return 3; }
  }
  if (scenario == "ps3-sd" || scenario == "xbox-sd") {
    const bool ps3 = scenario == "ps3-sd";
    if (argc < 5 || std::string_view(argv[argc-3]) != "mp4" || option("-c:v") != "mpeg4" ||
        option("-b:v") != (ps3 ? "1500k" : "2500k") || option("-maxrate") != (ps3 ? "2500k" : "5000k") ||
        option("-profile:v") != "0" || option("-level:v") != (ps3 ? "4" : "5") ||
        option("-bufsize") != (ps3 ? "1310720" : "1835008") || option("-fpsmax") != "30" ||
        option("-c:a") != "aac" || option("-b:a") != "160000") { return 3; }
  }
  if (scenario == "mpeg2-sony" || scenario == "mpeg2-sony-stereo") {
    const bool stereo = scenario == "mpeg2-sony-stereo";
    const auto expectedFilter = stereo ? "volume=2,aformat=sample_rates=32000:channel_layouts=stereo"
                                       : "volume=2,aformat=sample_rates=32000:channel_layouts=mono";
    if (argc < 5 || std::string_view(argv[argc-3]) != "vob" || option("-c:v") != "mpeg2video" ||
        option("-c:a") != "mp2" || option("-maxrate") != "9000k" || option("-b:v") != "8000k" ||
        option("-b:a") != (stereo ? "224000" : "32000") || option("-af") != expectedFilter) { return 3; }
  }
  if (rangeInput) {
    constexpr std::string_view token = "0123456789abcdef0123456789abcdef";
    if (protocols != "pipe,http,tcp" || scenario != "ffconcat version 1.0" ||
        std::any_of(argv, argv + argc, [&](const char* argument) { return std::string_view(argument).contains(token); })) {
      return 3;
    }
    std::string line;
    for (const auto* expected : {
        "file 'http://transcoder:0123456789abcdef0123456789abcdef@127.0.0.1:43219/Content/file.mp4'",
        "option auth_type basic", "option seekable 1", "option max_redirects 0", "option icy 0",
        "option format_whitelist mov,mp4,m4a,3gp,3g2,mj2", "option enable_drefs 0", "option use_absolute_path 0"}) {
      if (!std::getline(std::cin, line) || line != expected) { return 3; }
    }
    if (std::getline(std::cin, line) || !std::cin.eof()) { return 3; }
  }
  if (scenario == "await-input" || scenario == "encode-progress" || scenario == "encode-stalled") {
    std::string line;
    while (std::getline(std::cin, line)) {}
  }
  if (scenario == "encode-progress" || scenario == "encode-stalled") {
    for (int frame = 1; frame <= 9; ++frame) {
      std::cout << "frame=" << (scenario == "encode-progress" ? frame : 1) << "\nprogress=continue\n" << std::flush;
      QThread::msleep(500);
    }
  }
  QFile output(QString::fromLocal8Bit(argv[argc-1]));
  if(!output.open(QIODevice::WriteOnly) || output.write("media", 5) != 5){return 2;}
  output.close();
  std::cout << "frame=1\ntotal_size=" << (scenario == "wrong-size" ? 4 : 5) << '\n';
  if(scenario != "missing-end"){std::cout << "progress=end\n";}
  return scenario == "failed-exit" ? 1 : 0;
}

void genericRendererCases() {
  using Profile = GenericRendererProfile;
  const auto sd = genericRendererJob({}, Profile::H264_480p);
  const auto hd = genericRendererJob({}, Profile::H264_720p);
  const auto fullHd = genericRendererJob({}, Profile::H264_1080p);
  require(sd && hd && fullHd && sd->videoBounds && hd->videoBounds && fullHd->videoBounds,
      "Load the three pinned renderer profiles");
  require(sd->videoBounds->width == 704 && sd->videoBounds->height == 480 &&
      hd->videoBounds->width == 1280 && hd->videoBounds->height == 720 &&
      fullHd->videoBounds->width == 1920 && fullHd->videoBounds->height == 1080 &&
      fullHd->videoBounds->pixelMod == 8 && fullHd->requireAudio && fullHd->h264Profile == FfmpegH264Profile::Baseline,
      "Derive the renderer caps from the Java definitions");

  auto requested = *hd;
  requested.input = FfmpegContainer::Mp4;
  requested.deadline = 12s;
  for (const auto classification : {u"sony.PS3", u"microsoft.XBox"}) {
    const auto console = rendererJobForDevice(*fullHd, classification);
    require(console && *console && (*console)->h264Profile == FfmpegH264Profile::High &&
        (*console)->audioBounds && (*console)->audioBounds->bitrate == 160000,
        "Use the original High profile and AAC limit for console HD playback");
    const auto small = rendererJobForDevice(*sd, classification);
    require(small && *small && (*small)->mpeg4Profile && !(*small)->h264Profile &&
        (*small)->videoBounds && (*small)->videoBounds->width == 640 && (*small)->videoBounds->height == 480,
        "Use the original console MPEG-4 preset at explicit SD resolution");
    const auto fallback = rendererJobForDevice(requested, classification);
    require(fallback && !*fallback, "Preserve the explicit 720p limits for a console");
  }
  require(rendererClientClassification("PLAYSTATION 3", {}, {}) == u"sony.PS3" &&
      rendererClientClassification({}, {}, "Mozilla PLAYSTATION 3") == u"sony.PS3" &&
      rendererClientClassification({}, {}, "Xbox 360") == u"microsoft.XBox",
      "Recognize both original console client headers");
  for (const auto classification : {u"boxee.v1", u"lg.dmp", u"sony.intv"}) {
    const auto device = rendererJobForDevice(requested, classification);
    require(device && *device && (*device)->videoBounds && (*device)->videoBounds->width == 1280 &&
        (*device)->videoBounds->height == 720 && (*device)->audioBounds && (*device)->audioBounds->sampleRate == 48000 &&
        (*device)->input == FfmpegContainer::Mp4 && (*device)->deadline == 12s,
        "Compile the matching original device profile and preserve the source and deadline");
  }
  const auto unmatched = rendererJobForDevice(requested, u"unclassified");
  const auto bluRay = rendererJobForDevice(requested, u"sony.brdp");
  const auto explicitFullHd = rendererJobForDevice(*fullHd, u"lg.dmp");
  require(unmatched && !*unmatched && bluRay && !*bluRay && explicitFullHd && !*explicitFullHd,
      "Keep generic output for unknown clients and other explicitly chosen resolutions");
  auto dvd = mpeg2RendererJob({}, Mpeg2RendererProfile::Mpeg2_720p);
  const auto dvdFullHd = mpeg2RendererJob({}, Mpeg2RendererProfile::Mpeg2_1080p);
  require(dvd && dvd->mpeg2 && dvd->output == FfmpegContainer::MpegProgramStream && dvd->videoBounds &&
      dvd->videoBounds->width == 1280 && dvd->audioBounds && dvd->audioBounds->bitrate == 192000 &&
      dvdFullHd && dvdFullHd->videoBounds && dvdFullHd->videoBounds->width == 1920,
      "Read the original MPEG-2 renderer profiles");
  const QJsonObject programStream{{"@type", "General"}, {"Format", "MPEG-PS"}};
  const QJsonObject mpegVideo{{"@type", "Video"}, {"Format", "MPEG Video"}};
  const QJsonObject mpegAudio{{"@type", "Audio"}, {"Channels", "1"}, {"SamplingRate", "44000"}, {"BitRate", "197000"}};
  require(bool(applyRendererMediaInfo(*dvd, {programStream, mpegVideo, mpegAudio}, false)) &&
      dvd->input == FfmpegContainer::MpegProgramStream && dvd->audioBounds->sampleRate == 44100 &&
      dvd->audioBounds->bitrate == 192000 && dvd->audioBounds->channels == 1,
      "Choose the nearest allowed MPEG-2 profile audio parameters");
  require(rendererClientClassification("Sony Internet TV Box", "LG DLNA DMP DEVICE", "Platinum/1.0") == u"sony.intv" &&
      rendererClientClassification({}, "LG DLNA DMP DEVICE", "Platinum/1.0") == u"lg.dmp" &&
      rendererClientClassification({}, {}, "Platinum/1.0") == u"boxee.v1" &&
      rendererClientClassification("Sony Blu-ray", "LG DLNA DMP DEVICE", "Platinum/1.0") == u"sony.brdp",
      "Preserve the Java media-client header order across distinct device classes");

  QJsonObject general{{"@type", "General"}, {"Format", "MPEG-4"}, {"IsStreamable", "Yes"}};
  const QJsonObject video{{"@type", "Video"}, {"Format", "AVC"}};
  const QJsonObject audio{{"@type", "Audio"}, {"Channels", "1"}, {"SamplingRate", "32000"}, {"BitRate", "64000"}};
  auto complete = *hd;
  require(bool(applyRendererMediaInfo(complete, QJsonArray{general, video, audio}, false)) &&
      complete.input == FfmpegContainer::Mp4 && complete.audioBounds->channels == 1 &&
      complete.audioBounds->sampleRate == 32000 && complete.audioBounds->bitrate == 64000,
      "Use the verified input container and complete audio values");
  auto sampled = *hd;
  require(bool(applyRendererMediaInfo(sampled, QJsonArray{general, video, audio}, true)) &&
      sampled.audioBounds->sampleRate == 32000 && sampled.audioBounds->bitrate == 160000,
      "Keep the profile bitrate cap for sample estimates");
  require(!applyRendererMediaInfo(sampled, QJsonArray{general, video}, false) &&
      bool(applyRendererMediaInfo(sampled, QJsonArray{general, video}, true)),
      "Distinguish an absent required audio track from a partial report");
  require(!applyRendererMediaInfo(sampled, QJsonArray{general, audio}, false) &&
      bool(applyRendererMediaInfo(sampled, QJsonArray{general, audio}, true)),
      "Distinguish an absent required video track from a partial report");
  general.insert("IsStreamable", "No");
  require(bool(applyRendererMediaInfo(sampled, QJsonArray{general, video, audio}, true)) &&
      sampled.input == FfmpegContainer::Mp4, "Select MP4 when the index requires seekable input");
  general.insert("Format", "BDAV");
  require(bool(applyRendererMediaInfo(sampled, QJsonArray{general, video, audio}, true)) &&
      sampled.input == FfmpegContainer::MpegTs, "Blu-ray transport streams use the MPEG-TS demuxer");
  std::cout << "PASS Java renderer presets and verified media constraints\n";
}

void inactivityCases(FfmpegJob job) {
  job.timeout = FfmpegTimeout::Inactivity;
  job.deadline = 3000ms;
  {
    FfmpegProcess process;
    require(bool(process.start(job)) && waitFor([&] { return process.state() == FfmpegJobState::Running; }),
        "Start a fixture that reads verified input over multiple watchdog intervals");
    require(process.push("await-input\n") == 12, "Send the input fixture command");
    for (int chunk = 0; chunk != 5; ++chunk) {
      QElapsedTimer spacing;
      spacing.start();
      require(waitFor([&] { return terminal(process.state()) || spacing.elapsed() >= 700; }) &&
          process.state() == FfmpegJobState::Running && process.push("data\n") == 5,
          "Delivery of advancing input keeps the process alive");
    }
    require(process.finishInput() && waitFor([&] { return terminal(process.state()); }) &&
        process.state() == FfmpegJobState::Produced, "Join input spanning a longer time than the inactivity limit");
  }
  for (const QByteArray scenario : {"encode-progress\n", "encode-stalled\n"}) {
    FfmpegProcess process;
    require(bool(process.start(job)) && waitFor([&] { return process.state() == FfmpegJobState::Running; }),
        "Start a fixture for the encoding watchdog");
    require(process.push(scenario) == scenario.size() && process.finishInput(), "Close input for the encoding fixture");
    require(waitFor([&] { return terminal(process.state()); }, 10000), "Join the encoding fixture");
    const auto expected = scenario == "encode-progress\n" ? FfmpegJobState::Produced : FfmpegJobState::TimedOut;
    require(process.state() == expected && process.childPid() == 0,
        "Only advancing encoding progress extends the inactivity deadline");
  }
  std::cout << "PASS input and encoding activity watchdog\n";
}

void fixtureCases() {
  genericRendererCases();
  const QString executable = QCoreApplication::applicationFilePath();
  QFile source(executable);
  require(source.open(QIODevice::ReadOnly), "self fixture path");
  QCryptographicHash digest(QCryptographicHash::Sha256);
  require(digest.addData(&source), "self fixture digest");
  FfmpegJob job;
  job.program = {executable, digest.result()};
  inactivityCases(job);
  {
    const auto generic = genericRendererJob(job.program, GenericRendererProfile::H264_1080p);
    require(bool(generic), "Compile the base 1080p renderer profile");
    const auto console = rendererJobForDevice(*generic, u"sony.PS3");
    require(console && *console, "Compile the pinned PS3 HD preset");
    FfmpegProcess process;
    require(bool(process.start(**console)) && waitFor([&] { return process.state() == FfmpegJobState::Running; }),
        "Start the console codec fixture");
    const QByteArray scenario = "console-h264\n";
    require(process.push(scenario) == scenario.size() && process.finishInput() &&
        waitFor([&] { return terminal(process.state()); }) && process.state() == FfmpegJobState::Produced,
        "Pass the typed High profile encoder and AAC options to the child");
  }
  {
    const auto generic = genericRendererJob(job.program, GenericRendererProfile::H264_480p);
    require(bool(generic), "Compile the base 480p renderer profile");
    for (const auto& [classification, scenario] : {
        std::pair{u"sony.PS3", QByteArray("ps3-sd\n")}, std::pair{u"microsoft.XBox", QByteArray("xbox-sd\n")}}) {
      const auto console = rendererJobForDevice(*generic, classification);
      require(console && *console, "Compile the pinned console SD preset");
      FfmpegProcess process;
      require(bool(process.start(**console)) && waitFor([&] { return process.state() == FfmpegJobState::Running; }),
          "Start the console SD codec fixture");
      require(process.push(scenario) == scenario.size() && process.finishInput() &&
          waitFor([&] { return terminal(process.state()); }) && process.state() == FfmpegJobState::Produced,
          "Pass the original console SD rate control and frame limit to the child");
    }
  }
  {
    const auto generic = mpeg2RendererJob(job.program, Mpeg2RendererProfile::Mpeg2_720p);
    require(bool(generic), "Compile the generic MPEG-2 fixture job");
    const auto sony = rendererJobForDevice(*generic, u"sony.brdp");
    require(sony && *sony && (*sony)->mpeg2 && (*sony)->mpeg2->doubleVolume,
        "Choose the Blu-ray profile for an explicit MPEG-2 request");
    const QJsonObject general{{"@type", "General"}, {"Format", "Matroska"}};
    const QJsonObject video{{"@type", "Video"}, {"Format", "AVC"}};
    for (const auto* bitrate : {"16000", "6000"}) {
      auto selected = **sony;
      const QJsonObject audio{{"@type", "Audio"}, {"Channels", "1"}, {"SamplingRate", "6000"},
          {"BitRate", QString::fromLatin1(bitrate)}};
      require(bool(applyRendererMediaInfo(selected, {general, video, audio}, false)) &&
          selected.audioBounds->bitrate == 32000 && selected.audioBounds->sampleRate == 32000,
          "Apply the lowest permitted MPEG-2 sample rate and bitrate to low-rate input");
      FfmpegProcess process;
      require(bool(process.start(selected)) && waitFor([&] { return process.state() == FfmpegJobState::Running; }),
          "Start the Sony Blu-ray codec fixture");
      const QByteArray scenario = "mpeg2-sony\n";
      require(process.push(scenario) == scenario.size() && process.finishInput() &&
          waitFor([&] { return terminal(process.state()); }) && process.state() == FfmpegJobState::Produced,
          "Apply the typed encoder, muxer and volume from the Blu-ray profile");
    }
    const auto selectAudio = [&](const char* channels, const char* bitrate) {
      auto selected = **sony;
      const QJsonObject audio{{"@type", "Audio"}, {"Channels", QString::fromLatin1(channels)},
          {"BitRate", QString::fromLatin1(bitrate)}, {"SamplingRate", "32000"}};
      require(bool(applyRendererMediaInfo(selected, {general, video, audio}, false)),
          "Select the MP2 rate using the reported channel count");
      return selected;
    };
    require(selectAudio("2", "32000").audioBounds->bitrate == 64000 &&
        selectAudio("1", "224000").audioBounds->bitrate == 192000,
        "Round to a rate allowed by the selected MPEG-1 Layer II channel mode");
    {
      const auto selected = selectAudio("2", "224000");
      FfmpegProcess process;
      require(bool(process.start(selected)) && waitFor([&] { return process.state() == FfmpegJobState::Running; }),
          "Start the stereo-only MP2 bitrate fixture");
      const QByteArray scenario = "mpeg2-sony-stereo\n";
      require(process.push(scenario) == scenario.size() && process.finishInput() &&
          waitFor([&] { return terminal(process.state()); }) && process.state() == FfmpegJobState::Produced,
          "Force stereo output at an MP2 rate reserved for two-channel modes");
    }
    FfmpegProcess process;
    for (const auto& [bitrate, channels] : {std::pair{33000, 2}, std::pair{32000, 2}, std::pair{224000, 1}}) {
      auto invalid = **sony;
      invalid.mpeg2->audioBitrates = {bitrate};
      invalid.audioBounds->bitrate = bitrate;
      invalid.audioBounds->channels = channels;
      require(!process.start(invalid) && process.childPid() == 0,
          "Reject an unsupported MP2 rate or channel mode before launching FFmpeg");
    }
  }
  {
    FfmpegProcess process;
    auto malformed = job;
    malformed.audioBounds = FfmpegAudioBounds{8000, 6};
    require(!process.start(malformed) && process.childPid() == 0, "invalid channel bounds started a child");
    malformed.audioBounds = FfmpegAudioBounds{0, 2};
    require(!process.start(malformed) && process.childPid() == 0, "invalid sample rate bounds started a child");
  }
  {
    const QByteArray password = "0123456789abcdef0123456789abcdef";
    auto mp4 = job;
    mp4.input = FfmpegContainer::Mp4;
    for (const auto* url : {"http://localhost:43219/Content/file.mp4",
                           "http://127.0.0.1:43219/Content/file.mp4?other",
                           "http://user@127.0.0.1:43219/Content/file.mp4"}) {
      FfmpegProcess process;
      const FfmpegRangeSource source{QUrl(QString::fromLatin1(url)), password};
      require(!process.start(mp4, &source) && process.childPid() == 0,
          "Reject unowned range endpoints before creating an FFmpeg child");
    }
    FfmpegProcess process;
    const FfmpegRangeSource source{QUrl(QStringLiteral("http://127.0.0.1:43219/Content/file.mp4")), password};
    require(bool(process.start(mp4, &source)) && waitFor([&] { return terminal(process.state()); }) &&
        process.state() == FfmpegJobState::Produced, "Send and close the single source descriptor on stdin");
  }
  for(const QByteArray scenario : {"produced", "wrong-size", "missing-end", "failed-exit"}){
    FfmpegProcess process;
    require(bool(process.start(job)), "fixture launch");
    require(waitFor([&]{return process.state() == FfmpegJobState::Running;}), "fixture running");
    require(process.push(scenario) == scenario.size() && process.finishInput(), "fixture input");
    require(waitFor([&]{return terminal(process.state());}) && process.childPid() == 0, "fixture child joined");
    const auto expected = scenario == "produced" ? FfmpegJobState::Produced : FfmpegJobState::Failed;
    require(process.state() == expected && process.resultFile().isEmpty() == (expected != FfmpegJobState::Produced),
        "fixture publication did not match exit, progress and file size");
  }
  FfmpegProcess early;
  job.input = FfmpegContainer::MpegTs;
  require(bool(early.start(job)), "early fixture launch");
  require(waitFor([&]{return terminal(early.state());}) && early.state() == FfmpegJobState::Failed &&
      early.childPid() == 0 && early.resultFile().isEmpty(), "early exit published an unfinished input");
  std::cout << "PASS joined output, byte count, final progress, child exit and input closure controls\n";
}

int progressiveCase(char** argv) {
  QFile input(QString::fromLocal8Bit(argv[4]));
  require(input.open(QIODevice::ReadOnly) && input.size() > 32768 && input.size() < 16 * 1024 * 1024,
      "Own bounded generated media input for fragmented output");
  const QByteArray contents = input.readAll();
  FfmpegJob job;
  job.program = {QString::fromLocal8Bit(argv[2]), QByteArray::fromHex(argv[3])};
  job.output = FfmpegContainer::Mp4;
  job.geometry = TranscodeVideoGeometry{96, 64, 0, 0, std::nullopt};
  job.fragmentMp4 = true;
  job.deadline = 12s;
  FfmpegProcess process;
  require(bool(process.start(job)), "Start the pinned fragmented MP4 worker");
  require(waitFor([&] { return process.state() == FfmpegJobState::Running; }), "Fragmented media worker is running");
  qsizetype sent = 0;
  const auto sendThrough = [&](qsizetype end) {
    return waitFor([&] {
      if (sent == end || terminal(process.state())) { return true; }
      const auto next = std::min<qsizetype>(32768, end - sent);
      const auto accepted = process.push(QByteArrayView(contents).sliced(sent, next));
      require(accepted >= 0, "The worker accepts bounded verified input");
      sent += accepted;
      return sent == end;
    }) && sent == end;
  };
  require(sendThrough(contents.size() * 3 / 4), "Supply the first verified input prefix");
  std::shared_ptr<QFile> first;
  QByteArray prefix;
  require(waitFor([&] {
    first = process.progressiveHandle();
    if (!first || !first->seek(0)) { return false; }
    prefix = first->read(256 * 1024);
    return prefix.mid(4, 4) == "ftyp" && prefix.contains("moov") &&
        prefix.contains("moof") && prefix.contains("mdat");
  }, 5000), "Read the initialization and first media fragment before sending the remaining input");
  require(process.state() == FfmpegJobState::Running && process.childPid() > 0 && !process.resultHandle(),
      "Distinguish a growing fragment from a joined complete file");
  require(sendThrough(contents.size()) && process.finishInput(), "Finish sending the generated media");
  require(waitFor([&] { return terminal(process.state()); }) && process.state() == FfmpegJobState::Produced &&
      process.childPid() == 0, "Join and retain the complete fragmented MP4");
  const auto joined = process.resultHandle();
  require(joined && joined->size() > prefix.size() && joined->seek(0) && joined->read(prefix.size()) == prefix,
      "Keep the already published prefix unchanged through final output");
  require(QFile::copy(process.resultFile(), QString::fromLocal8Bit(argv[5])), "Export the joined fixture for FFprobe");
  std::cout << "PASS real fragmented MP4 prefix before EOF and unchanged prefix after process join\n";
  return 0;
}

int main(int argc,char** argv){
  QCoreApplication application(argc,argv);
  if(argc > 1 && QByteArrayView(argv[1]) == "-nostdin"){return fixtureChild(argc, argv);}
  if(argc != 1 && argc != 5 && !(argc == 6 && QByteArrayView(argv[1]) == "--fragments")){return 2;}
  try{
    if(argc == 6){return progressiveCase(argv);}
    if(argc == 1){fixtureCases();return 0;}
    FfmpegJob job;
    job.program={QString::fromLocal8Bit(argv[1]),QByteArray::fromHex(argv[2])};
    job.geometry=TranscodeVideoGeometry{80,48,0,0,std::nullopt};
    job.output=FfmpegContainer::Mp4;
    job.deadline=8s;
    auto wrong=job;
    wrong.program.sha256[0]^=1;
    QFile input(QString::fromLocal8Bit(argv[3]));
    require(input.open(QIODevice::ReadOnly)&&input.size()<64*1024,"generated input");
    const auto all=input.readAll();
    QString internalPath;
    {
      FfmpegProcess process;
      require(!process.start(wrong)&&process.childPid()==0,"foreign program was started");
      require(bool(process.start(job)),"actual FFmpeg start request");
      require(waitFor([&]{return process.state()==FfmpegJobState::Running||terminal(process.state());})&&
          process.state()==FfmpegJobState::Running&&process.childPid()>0,"actual FFmpeg child");
      require(process.push(QByteArray(65537,'x'))<0,"input chunk bound");
      require(process.push(all)==all.size()&&process.finishInput(),"valid media input");
      require(waitFor([&]{return terminal(process.state());},10000),"actual transcode terminal timeout");
      if(process.state()!=FfmpegJobState::Produced){
        std::cerr<<process.diagnostics().toStdString()<<'\n';
        throw std::runtime_error("actual process failed to produce typed output");
      }
      require(process.childPid()==0&&process.progress()&&process.progress()->frames==24,"joined media output values");
      internalPath=process.resultFile();
      require(!internalPath.isEmpty()&&QFile::copy(internalPath,QString::fromLocal8Bit(argv[4])),"generated output export");
    }
    require(!QFile::exists(internalPath),"private job output directory survived ownership");
    {
      FfmpegProcess process;
      require(bool(process.start(job)),"cancellable child start request");
      require(waitFor([&]{return process.state()==FfmpegJobState::Running;})&&process.childPid()>0,"live child absent");
      require(process.cancel(),"actual cancellation rejected");
      require(waitFor([&]{return terminal(process.state());})&&process.state()==FfmpegJobState::Cancelled&&
          process.childPid()==0&&process.resultFile().isEmpty(),"unjoined or published cancellation");
    }
    {
      FfmpegProcess process;
      auto shortJob=job;shortJob.deadline=1000ms;
      require(bool(process.start(shortJob)),"timeout child start request");
      require(waitFor([&]{return process.state()==FfmpegJobState::Running;})&&process.childPid()>0,"live timed child absent");
      require(waitFor([&]{return terminal(process.state());})&&process.state()==FfmpegJobState::TimedOut&&
          process.childPid()==0&&process.resultFile().isEmpty(),"live timed child survived");
    }
    {
      FfmpegProcess process;
      require(bool(process.start(job)),"invalid input child start request");
      require(waitFor([&]{return process.state()==FfmpegJobState::Running;})&&process.childPid()>0,"invalid input child");
      require(process.push("not media")==9&&process.finishInput(),"invalid input fixture");
      require(waitFor([&]{return terminal(process.state());})&&process.state()==FfmpegJobState::Failed&&
          process.childPid()==0&&process.resultFile().isEmpty()&&!process.diagnostics().isEmpty(),"invalid input accepted");
    }
    std::cout<<"PASS digest-pinned actual FFmpeg process, media progress, output cleanup, failure, cancellation and timeout\n";
    return 0;
  }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
