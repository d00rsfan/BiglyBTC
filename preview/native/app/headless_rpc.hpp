// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>

namespace biglybtc::app {
enum class HeadlessMode { Xmwebui, SimpleApi, Console };
int runHeadless(int& argc, char** argv, const std::filesystem::path& profile, HeadlessMode);
}
