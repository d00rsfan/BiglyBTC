// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "rpc_contract.hpp"

#include <memory>

namespace biglybtc::app {

class LocalRpcLifecycle final {
public:
  using Request = std::function<void(bool restart)>;
  explicit LocalRpcLifecycle(Request request) : request_(std::move(request)) {}
  explicit operator bool() const noexcept { return static_cast<bool>(request_); }
  int state() const noexcept { return state_; }
  void reject() noexcept { state_ = 1; }

  plugins::rpc::ReplyCommit prepare(bool restart) {
    if (!request_ || state_ != 1 || !pending_.expired()) { return {}; }
    auto pending = std::make_shared<char>();
    pending_ = pending;
    return [this, restart, pending = std::move(pending)]() mutable noexcept {
      state_ = restart ? 3 : 2;
      pending.reset();
      try { request_(restart); }
      catch (...) { reject(); }
    };
  }
private:
  Request request_;
  int state_ = 1;
  std::weak_ptr<char> pending_;
};

} // namespace biglybtc::app
