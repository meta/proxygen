/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace folly {
class IOBuf;
}

namespace proxygen {

enum class CompressionType : uint8_t { NONE, DEFLATE, GZIP, ZSTD };

namespace decompression {

/**
 * Abstract base class for stream decompressor implementations.
 */
class StreamDecompressor {
 public:
  virtual ~StreamDecompressor() = default;
  virtual std::unique_ptr<folly::IOBuf> decompress(const folly::IOBuf* in) = 0;
  virtual bool hasError() = 0;
  virtual bool finished() = 0;
};

class BoundedStreamDecompressor : public StreamDecompressor {
 public:
  using StreamDecompressor::decompress;

  enum class Status : uint8_t {
    PROGRESS,
    NEEDS_INPUT,
    NEEDS_OUTPUT,
    FINISHED,
    ERROR,
  };

  struct Result {
    size_t inputConsumed{0};
    size_t outputProduced{0};
    Status status{Status::PROGRESS};
  };

  struct InputRange {
    const uint8_t* data{nullptr};
    size_t size{0};
  };

  struct OutputRange {
    uint8_t* data{nullptr};
    size_t size{0};
  };

  /**
   * Decompresses into caller-owned memory, which need only remain valid during
   * this call. Neither range is retained. Advance the input by inputConsumed
   * and expose only outputProduced bytes. ERROR may modify the output buffer,
   * but reports zero output; those bytes must be discarded.
   *
   * NEEDS_OUTPUT requires another call with output space, even if all input
   * was consumed. NEEDS_INPUT means all supplied input was consumed. PROGRESS
   * always consumes input or produces output. FINISHED is a stream boundary
   * (a frame boundary for zstd), not an assertion that the HTTP message ended.
   * An unfinished decoder given no output space returns NEEDS_OUTPUT without
   * making progress.
   */
  virtual Result decompress(InputRange input, OutputRange output) = 0;
};
} // namespace decompression
} // namespace proxygen
