// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace biglybtc::engine {
struct RpcTrackerAnnounce {
  std::int64_t completedNanos = 0;
  std::int64_t completedSeconds = 0;
  std::int64_t nextSeconds = 0;
  int peers = -1;
  int seeders = -1, leechers = -1, downloaded = -1;
  std::optional<bool> succeeded{};
  std::optional<std::string> result{};
  std::string localAddress{};
  unsigned short localPort = 0;
  unsigned protocol = 0;
};

using RpcTrackerAnnounces = std::map<std::string, RpcTrackerAnnounce, std::less<>>;

struct RpcTrackerScrape {
  std::int64_t completedSeconds = 0, nextSeconds = 0;
  int seeders = -1, leechers = -1, downloaded = -1;
  bool failed = false;
};

using RpcTrackerScrapes = std::map<std::string, RpcTrackerScrape, std::less<>>;

struct RpcWebSeeds {
  std::vector<std::string> urls;
  bool running = false;
};

struct RpcMainlineScrape {
  int seeders, leechers;
  std::int64_t completedSeconds;
  bool running;
  int peers = -1;
  std::int64_t nextSeconds = 0;
  std::int64_t completedMillis = 0;
};

inline RpcMainlineScrape combineMainlineObservations(RpcMainlineScrape announced,
    std::int64_t swarmCompletedMillis, bool announceDeadlinePending,
    const std::optional<RpcMainlineScrape>& passive) {
  if (!announceDeadlinePending) { announced.nextSeconds = 0; }
  if (passive) {
    if (passive->completedMillis >= swarmCompletedMillis) {
      announced.seeders = passive->seeders;
      announced.leechers = passive->leechers;
      if (passive->completedMillis > announced.completedMillis) {
        announced.completedMillis = passive->completedMillis;
        announced.completedSeconds = passive->completedSeconds;
        // The Java mlDHT scrape replaces the schedule for the stopped or
        // scrape-only source. A live announcer owns its current schedule.
        if (!announced.running) { announced.nextSeconds = passive->nextSeconds; }
      }
    }
    announced.running = announced.running || passive->running;
  }
  return announced;
}

struct RpcAzureusDht {
  int seeders, leechers, peers;
  std::int64_t completedSeconds, nextSeconds;
  bool running=false;
};

struct RpcTrackerPeerCache {
  std::int64_t used;
  int size;
  bool enabled;
};

struct RpcLanTracker {
  int instances;
  bool running;
  int seeders = -1, leechers = -1, peers = -1;
  std::int64_t nextSeconds = 0;
};

struct RpcPexCounts {
  int connected, pending, other;
  std::int64_t selected;
};

struct RpcPex {
  bool running = false;
  bool enabled = false;
  std::optional<RpcPexCounts> counts{};
};

struct RpcIncomingConnections {
  bool enabled = false;
  bool running = false;
  bool awaitingActivation = false;
  std::optional<std::int64_t> total;
  std::optional<int> tcp;
  std::optional<int> utp;
};
}
