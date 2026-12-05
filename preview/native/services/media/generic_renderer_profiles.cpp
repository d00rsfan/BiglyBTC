// SPDX-License-Identifier: GPL-2.0-or-later
#include "generic_renderer_profiles.hpp"

#include <QFile>
#include <QJsonObject>
#include <algorithm>
#include <cstdlib>
#include <variant>

namespace biglybtc::media {
namespace {
QString resource(GenericRendererProfile profile) {
  switch (profile) {
    case GenericRendererProfile::H264_480p: return QStringLiteral("Generic_h264_480p.properties");
    case GenericRendererProfile::H264_720p: return QStringLiteral("Generic_h264_720p.properties");
    case GenericRendererProfile::H264_1080p: return QStringLiteral("Generic_h264_1080p.properties");
  }
  return {};
}

QJsonObject firstTrack(const QJsonArray& tracks, QLatin1StringView type) {
  for (const auto& value : tracks) {
    auto track = value.toObject();
    if (track.value(QStringLiteral("@type")).toString() == type) { return track; }
  }
  return {};
}

int positiveProperty(const QJsonObject& track, QLatin1StringView key) {
  bool valid = false;
  const auto value = track.value(key).toString().toInt(&valid);
  return valid && value > 0 ? value : 0;
}

int nearestAllowed(int value, const std::vector<int>& allowed, int mpegChannels = 0) {
  int closest = 0;
  for (const auto candidate : allowed) {
    if (mpegChannels && !mpeg2AudioBitrateSupported(candidate, mpegChannels)) { continue; }
    if (!closest || std::abs(value - candidate) < std::abs(value - closest)) { closest = candidate; }
  }
  return closest;
}

using Mp4RendererProfile = std::variant<FfmpegH264Profile, FfmpegMpeg4Profile>;

std::expected<FfmpegJob, QString> mp4RendererJob(const FfmpegProgram& program, const QString& name, QStringView device,
    Mp4RendererProfile profile = FfmpegH264Profile::Baseline) {
  QFile source(QStringLiteral(":/biglybtc/transcode/") + name);
  if (name.isEmpty() || !source.open(QIODevice::ReadOnly)) {
    return std::unexpected(QObject::tr("Could not open the selected renderer profile."));
  }
  const auto parsed = readTranscodeProfile(source.readAll(), false);
  // This legacy argument string has an explicit native translation. Profiles
  // never add their arguments or preset paths directly to QProcess.
  QString legacyVideo;
  if (const auto* h264 = std::get_if<FfmpegH264Profile>(&profile)) {
    legacyVideo = *h264 == FfmpegH264Profile::High
        ? QStringLiteral("-fpre libx264-default.ffpreset -vcodec libx264 -bf 4 -coder 1 -refs 4 -g 50 "
            "-maxrate 15000kbps -bufsize 8000kbit -crf 20 -me_method umh")
        : QStringLiteral("-fpre libx264-default.ffpreset -fpre libx264-ipad.ffpreset "
            "-vcodec libx264 -bf 0 -coder 0 -refs 2 -g 50 -maxrate 12000kbps -bufsize 10000kbit -crf 20 -me_method umh");
  } else {
    legacyVideo = std::get<FfmpegMpeg4Profile>(profile) == FfmpegMpeg4Profile::PlayStation3Sd
        ? QStringLiteral("-vcodec mpeg4 -b 1500kbps -maxrate 2500kbps -bufsize 2000kbit")
        : QStringLiteral("-vcodec mpeg4 -b 2500kbps -maxrate 5000kbps -bufsize 8000kbit");
  }
  if (!parsed || parsed->device != device || parsed->container != QStringLiteral("mp4") ||
      !parsed->videoOptions || parsed->videoOptions->trimmed() != legacyVideo ||
      parsed->audioOptions != QStringLiteral("-acodec libfaac") ||
      !parsed->rawOptions.empty() || parsed->maxWidth <= 0 || parsed->maxHeight <= 0 ||
      parsed->audioMaxSampleRate <= 0 || parsed->audioMaxChannels <= 0 || parsed->audioMaxBitrate <= 0) {
    return std::unexpected(QObject::tr("The selected renderer profile is invalid."));
  }
  FfmpegJob job;
  job.program = program;
  job.output = FfmpegContainer::Mp4;
  job.videoBounds = FfmpegVideoBounds{parsed->maxWidth, parsed->maxHeight, parsed->pixelMod};
  job.audioBounds = FfmpegAudioBounds{parsed->audioMaxSampleRate, parsed->audioMaxChannels, parsed->audioMaxBitrate};
  job.requireAudio = true;
  if (const auto* h264 = std::get_if<FfmpegH264Profile>(&profile)) { job.h264Profile = *h264; }
  else { job.mpeg4Profile = std::get<FfmpegMpeg4Profile>(profile); }
  job.timeout = FfmpegTimeout::Inactivity;
  return job;
}
} // namespace

std::expected<FfmpegJob, QString> genericRendererJob(const FfmpegProgram& program, GenericRendererProfile quality) {
  return mp4RendererJob(program, resource(quality), u"generic");
}

std::expected<FfmpegJob, QString> mpeg2RendererJob(const FfmpegProgram& program, Mpeg2RendererProfile profile) {
  QString name;
  QStringView device = u"generic";
  switch (profile) {
    case Mpeg2RendererProfile::Mpeg2_720p: name = QStringLiteral("Generic_mpg_720p.properties"); break;
    case Mpeg2RendererProfile::Mpeg2_1080p: name = QStringLiteral("Generic_mpg_1080p.properties"); break;
    case Mpeg2RendererProfile::SonyBluRay:
      name = QStringLiteral("Sony_BluRay_Player.properties");
      device = u"sony.brdp";
      break;
    case Mpeg2RendererProfile::SonyBravia:
      name = QStringLiteral("Sony_Bravia.properties");
      device = u"sony.bravia";
      break;
  }
  QFile source(QStringLiteral(":/biglybtc/transcode/") + name);
  if (name.isEmpty() || !source.open(QIODevice::ReadOnly)) {
    return std::unexpected(QObject::tr("Could not open the selected renderer profile."));
  }
  const auto parsed = readTranscodeProfile(source.readAll(), false);
  const bool sony = device.startsWith(u"sony.");
  const auto audioOptions = sony ? QStringLiteral("-vol 512") : QString{};
  if (!parsed || parsed->device != device ||
      parsed->container != QStringLiteral("vob") ||
      parsed->videoOptions != QStringLiteral("-vcodec mpeg2video -b 8000k -maxrate 9000k -bufsize 4096k") ||
      parsed->audioOptions != audioOptions || !parsed->rawOptions.empty() ||
      parsed->maxWidth <= 0 || parsed->maxHeight <= 0 || parsed->audioMaxChannels <= 0 ||
      !parsed->audioAllowedSampleRates || parsed->audioAllowedSampleRates->empty() ||
      !parsed->audioAllowedBitrates || parsed->audioAllowedBitrates->empty()) {
    return std::unexpected(QObject::tr("The selected renderer profile is invalid."));
  }
  FfmpegJob job;
  job.program = program;
  job.output = FfmpegContainer::MpegProgramStream;
  job.videoBounds = FfmpegVideoBounds{parsed->maxWidth, parsed->maxHeight, parsed->pixelMod};
  job.audioBounds = FfmpegAudioBounds{*std::ranges::max_element(*parsed->audioAllowedSampleRates),
      parsed->audioMaxChannels, nearestAllowed(192000, *parsed->audioAllowedBitrates, parsed->audioMaxChannels)};
  job.requireAudio = true;
  job.timeout = FfmpegTimeout::Inactivity;
  job.mpeg2 = FfmpegMpeg2Options{8000, 9000, 4096, *parsed->audioAllowedSampleRates, *parsed->audioAllowedBitrates, sony};
  return job;
}

QString rendererClientClassification(QByteArrayView clientInfo, QByteArrayView friendlyName, QByteArrayView userAgent) {
  const auto client = clientInfo.toByteArray().toLower();
  const auto agent = userAgent.toByteArray().toLower();
  if (client.contains("playstation 3") || agent.contains("playstation 3")) { return QStringLiteral("sony.PS3"); }
  if (agent.contains("xbox")) { return QStringLiteral("microsoft.XBox"); }
  if (client.contains("sony")) {
    if (client.contains("blu-ray")) { return QStringLiteral("sony.brdp"); }
    if (client.contains("internet tv box")) { return QStringLiteral("sony.intv"); }
  }
  if (friendlyName.toByteArray().toLower().startsWith("lg dlna dmp")) { return QStringLiteral("lg.dmp"); }
  if (agent.startsWith("platinum/")) { return QStringLiteral("boxee.v1"); }
  return {};
}

std::expected<std::optional<FfmpegJob>, QString> rendererJobForDevice(const FfmpegJob& selected, QStringView classification) {
  if (!selected.videoBounds) { return std::nullopt; }
  const auto& bounds = *selected.videoBounds;
  const bool hd720 = bounds.width == 1280 && bounds.height == 720;
  const bool hd1080 = bounds.width == 1920 && bounds.height == 1080;
  std::optional<Mpeg2RendererProfile> mpeg2;
  QString name;
  Mp4RendererProfile profile = FfmpegH264Profile::Baseline;
  if (selected.mpeg2 && hd720) {
    if (classification == u"sony.brdp") { mpeg2 = Mpeg2RendererProfile::SonyBluRay; }
    else if (classification == u"sony.bravia") { mpeg2 = Mpeg2RendererProfile::SonyBravia; }
  } else if (selected.h264Profile && hd720) {
    if (classification == u"boxee.v1") { name = QStringLiteral("Boxee_h264_720p.properties"); }
    else if (classification == u"lg.dmp") { name = QStringLiteral("LG_DMP_h264_720p.properties"); }
    else if (classification == u"sony.intv") { name = QStringLiteral("Sony_InternetTV_h264_720p.properties"); }
  } else if (selected.h264Profile && hd1080) {
    if (classification == u"sony.PS3") { name = QStringLiteral("PS3_HD.properties"); }
    else if (classification == u"microsoft.XBox") { name = QStringLiteral("XBox_HD.properties"); }
    profile = FfmpegH264Profile::High;
  } else if (selected.h264Profile && bounds.width == 704 && bounds.height == 480) {
    if (classification == u"sony.PS3") {
      name = QStringLiteral("PS3_SD.properties");
      profile = FfmpegMpeg4Profile::PlayStation3Sd;
    } else if (classification == u"microsoft.XBox") {
      name = QStringLiteral("XBox_SD.properties");
      profile = FfmpegMpeg4Profile::Xbox360Sd;
    }
  }
  if (!mpeg2 && name.isEmpty()) { return std::nullopt; }
  auto job = mpeg2 ? mpeg2RendererJob(selected.program, *mpeg2)
                  : mp4RendererJob(selected.program, name, classification, profile);
  if (!job) { return std::unexpected(job.error()); }
  job->input = selected.input;
  job->deadline = selected.deadline;
  job->timeout = selected.timeout;
  return std::move(*job);
}

std::expected<void, QString> applyRendererMediaInfo(FfmpegJob& job, const QJsonArray& tracks, bool sampled) {
  const auto container = firstTrack(tracks, QLatin1StringView("General"));
  const auto name = container.value(QStringLiteral("Format")).toString();
  FfmpegContainer input;
  if (name == QStringLiteral("Matroska") || name == QStringLiteral("WebM")) {
    input = FfmpegContainer::Matroska;
  } else if (name == QStringLiteral("MPEG-TS") || name == QStringLiteral("BDAV")) {
    input = FfmpegContainer::MpegTs;
  } else if (name == QStringLiteral("MPEG-4")) {
    input = FfmpegContainer::Mp4;
  } else if (name == QStringLiteral("MPEG-PS")) {
    input = FfmpegContainer::MpegProgramStream;
  } else {
    return std::unexpected(QObject::tr("The selected renderer profile cannot open this media container."));
  }
  if (!sampled && firstTrack(tracks, QLatin1StringView("Video")).isEmpty()) {
    return std::unexpected(QObject::tr("The renderer profile requires a video track."));
  }
  const auto audio = firstTrack(tracks, QLatin1StringView("Audio"));
  if (audio.isEmpty() && !sampled) {
    return std::unexpected(QObject::tr("The renderer profile requires an audio track."));
  }
  job.input = input;
  if (job.audioBounds) {
    auto& bounds = *job.audioBounds;
    if (const auto channels = positiveProperty(audio, QLatin1StringView("Channels")); channels > 0) {
      bounds.channels = std::min(bounds.channels, channels);
    }
    const auto rate = positiveProperty(audio, QLatin1StringView("SamplingRate"));
    if (job.mpeg2 && rate > 0) {
      bounds.sampleRate = nearestAllowed(rate, job.mpeg2->audioSampleRates);
    } else if (rate >= 7350) {
      bounds.sampleRate = std::min(bounds.sampleRate, rate);
    }
    const auto bitrate = sampled ? 0 : positiveProperty(audio, QLatin1StringView("BitRate"));
    if (job.mpeg2) {
      bounds.bitrate = nearestAllowed(bitrate > 0 ? bitrate : bounds.bitrate, job.mpeg2->audioBitrates, bounds.channels);
    } else if (bitrate >= 8000) {
      bounds.bitrate = std::min(bounds.bitrate, bitrate);
    }
  }
  return {};
}

} // namespace biglybtc::media
