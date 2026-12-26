// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <biglybtc/library.hpp>
#include <memory>

namespace biglybtc::app::detail {

// One worker, one immutable inventory. Callers still load the file and
// check recovery on every turn. Never use this as a publication preimage.
class ConstraintInventory {
public:
  std::shared_ptr<const core::LibrarySnapshot> read(const core::Document& document) {
    if (source_ && &source_->root() == &document.root()) { return library_; }
    clear();
    auto decoded = core::readLibrary(document);
    if (!decoded || !decoded->issues.empty()) { return {}; }
    auto library = std::make_shared<const core::LibrarySnapshot>(std::move(*decoded));
    // Avoid pinning large trees after eviction from the parsed file cache.
    if (document.storageBytes() <= 32 * 1024 * 1024 &&
        library->downloads.size() <= 10000 && library->paused.size() <= 10000) {
      source_ = document;
      library_ = library;
    }
    return library;
  }

  void clear() noexcept {
    source_.reset();
    library_.reset();
  }

private:
  std::optional<core::Document> source_;
  std::shared_ptr<const core::LibrarySnapshot> library_;
};

} // namespace biglybtc::app::detail
