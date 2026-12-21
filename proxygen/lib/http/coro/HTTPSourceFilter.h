/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "proxygen/lib/http/coro/HTTPSource.h"
#include <folly/logging/xlog.h>
#include <string_view>

namespace proxygen::coro {

/**
 * A source that reads from another source.
 */
class HTTPSourceFilter : public HTTPSource {
 public:
  HTTPSourceFilter() = default;
  ~HTTPSourceFilter() override;

  /* implicit */ HTTPSourceFilter(HTTPSource* source) : source_(source) {
  }

  // Delete implicit move/copy constructors and assignment operator overloads.
  HTTPSourceFilter(HTTPSourceFilter&&) = delete;
  HTTPSourceFilter& operator=(HTTPSourceFilter&&) = delete;
  HTTPSourceFilter(const HTTPSourceFilter&) = delete;
  HTTPSourceFilter& operator=(const HTTPSourceFilter&) = delete;

  operator bool() const {
    return readable();
  }

  [[nodiscard]] bool readable() const {
    return source_;
  }

  // Don't call this while awaiting!
  HTTPSource* release() {
    auto* source = std::exchange(source_, nullptr);
    onSourceChanged();
    return source;
  }

  void setSource(HTTPSource* source) {
    auto* prevSource = std::exchange(source_, source);
    onSourceChanged();
    if (prevSource) {
      prevSource->stopReading();
    }
  }

  [[nodiscard]] virtual std::string_view getFilterName() const noexcept = 0;

  // HTTPSource overrides
  folly::coro::Task<HTTPHeaderEvent> readHeaderEvent() override {
    return readHeaderEventImpl(/*deleteOnDone=*/true);
  }

  folly::coro::Task<HTTPBodyEvent> readBodyEvent(
      uint32_t max = std::numeric_limits<uint32_t>::max()) override {
    return readBodyEventImpl(max, /*deleteOnDone=*/true);
  }

  void stopReading(folly::Optional<const HTTPErrorCode> error =
                       folly::none) noexcept override;

  [[nodiscard]] folly::Optional<uint64_t> getStreamID()
      const noexcept override {
    return source_ ? source_->getStreamID() : folly::none;
  }

  void setReadTimeout(std::chrono::milliseconds timeout) noexcept override {
    if (source_) {
      source_->setReadTimeout(timeout);
    }
  }

 protected:
  virtual void onSourceChanged() noexcept {
  }

  folly::coro::Task<HTTPHeaderEvent> readHeaderEventImpl(
      bool deleteOnDone = false);

  folly::coro::Task<HTTPBodyEvent> readBodyEventImpl(
      uint32_t max = std::numeric_limits<uint32_t>::max(),
      bool deleteOnDone = false);

 private:
  HTTPSource* source_{nullptr};
};

// For filters that retain output after the upstream source completes.
class HTTPSourceFilterWithCachedStreamID : public HTTPSourceFilter {
 public:
  using HTTPSourceFilter::HTTPSourceFilter;

  [[nodiscard]] folly::Optional<uint64_t> getStreamID()
      const noexcept override {
    return readable() ? HTTPSourceFilter::getStreamID() : streamID_;
  }

 protected:
  // Call before a read that can consume the source while retaining output.
  void captureStreamID() noexcept {
    streamID_ = HTTPSourceFilter::getStreamID();
  }

  void onSourceChanged() noexcept override {
    streamID_.reset();
  }

 private:
  folly::Optional<uint64_t> streamID_;
};
} // namespace proxygen::coro
