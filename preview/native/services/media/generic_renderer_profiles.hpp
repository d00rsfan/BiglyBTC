// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "ffmpeg_process.hpp"

#include <QJsonArray>

namespace biglybtc::media {

enum class GenericRendererProfile { H264_480p, H264_720p, H264_1080p };
enum class Mpeg2RendererProfile { Mpeg2_720p, Mpeg2_1080p, SonyBluRay, SonyBravia };

std::expected<FfmpegJob, QString> genericRendererJob(const FfmpegProgram&, GenericRendererProfile);
std::expected<FfmpegJob, QString> mpeg2RendererJob(const FfmpegProgram&, Mpeg2RendererProfile);
QString rendererClientClassification(QByteArrayView clientInfo, QByteArrayView friendlyName, QByteArrayView userAgent);
std::expected<std::optional<FfmpegJob>, QString> rendererJobForDevice(const FfmpegJob&, QStringView classification);
std::expected<void, QString> applyRendererMediaInfo(FfmpegJob&, const QJsonArray& tracks, bool sampled);

} // namespace biglybtc::media
