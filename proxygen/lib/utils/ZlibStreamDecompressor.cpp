/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <proxygen/lib/utils/ZlibStreamDecompressor.h>

#include <proxygen/lib/utils/DecompressionLimits.h>

#include <folly/io/Cursor.h>

#include <algorithm>
#include <limits>

using folly::IOBuf;

namespace proxygen::decompression {

void ZlibStreamDecompressor::init(CompressionType type) {
  DCHECK(type_ == CompressionType::NONE) << "Must be uninitialized";
  type_ = type;
  status_ = Z_OK;
  zlibStream_.zalloc = Z_NULL;
  zlibStream_.zfree = Z_NULL;
  zlibStream_.opaque = Z_NULL;
  zlibStream_.total_in = 0;
  zlibStream_.next_in = Z_NULL;
  zlibStream_.avail_in = 0;
  zlibStream_.avail_out = 0;
  zlibStream_.next_out = Z_NULL;

  DCHECK(type == CompressionType::DEFLATE || type == CompressionType::GZIP);
  auto windowBits =
      type_ == CompressionType::GZIP ? GZIP_WINDOW_BITS : DEFLATE_WINDOW_BITS;
  status_ = inflateInit2(&zlibStream_, windowBits);
}

ZlibStreamDecompressor::ZlibStreamDecompressor(
    CompressionType type,
    uint64_t zlib_decompressor_buffer_growth,
    uint64_t zlib_decompressor_buffer_minsize,
    std::optional<uint64_t> maxDecompressionRatio,
    std::optional<uint64_t> maxIngressBytes)
    : type_(CompressionType::NONE),
      decompressor_buffer_growth_(zlib_decompressor_buffer_growth),
      decompressor_buffer_minsize_(zlib_decompressor_buffer_minsize),
      status_(Z_OK),
      maxDecompressionRatio_(maxDecompressionRatio),
      maxIngressBytes_(maxIngressBytes) {
  init(type);
}

ZlibStreamDecompressor::~ZlibStreamDecompressor() {
  if (type_ != CompressionType::NONE) {
    status_ = inflateEnd(&zlibStream_);
  }
}

std::unique_ptr<IOBuf> ZlibStreamDecompressor::decompress(const IOBuf* in) {
  auto out = IOBuf::create(decompressor_buffer_growth_);
  auto appender = folly::io::Appender(out.get(), decompressor_buffer_growth_);

  const IOBuf* crtBuf = in;
  size_t offset = 0;
  while (true) {
    // Advance past any empty IOBufs to the next buffer with unread bytes
    DCHECK_GE(crtBuf->length(), offset);
    while (crtBuf->length() == offset) {
      crtBuf = crtBuf->next();
      offset = 0;
      if (crtBuf == in) {
        // We hit the end of the IOBuf chain, and are done.
        return out;
      }
    }

    if (status_ == Z_STREAM_END) {
      // we convert this into a stream error
      status_ = Z_STREAM_ERROR;
      // we should probably bump up a counter here
      LOG(ERROR) << "error uncompressing buffer: reached end of zlib data "
                    "before the end of the buffer";
      return nullptr;
    }

    // Ensure there is space in the output IOBuf
    appender.ensure(decompressor_buffer_minsize_);
    DCHECK_GT(appender.length(), 0);

    const size_t origAvailIn = crtBuf->length() - offset;
    zlibStream_.next_in = const_cast<uint8_t*>(crtBuf->data() + offset);
    zlibStream_.avail_in = static_cast<uInt>(origAvailIn);
    zlibStream_.next_out = appender.writableData();
    zlibStream_.avail_out = static_cast<uInt>(maxBytesForNextDecode(
        appender.length(), maxIngressBytes_, totalOutputBytes_));
    status_ = inflate(&zlibStream_, Z_PARTIAL_FLUSH);
    if (status_ != Z_OK && status_ != Z_STREAM_END) {
      LOG(INFO) << "error uncompressing buffer: r=" << status_;
      return nullptr;
    }

    // Adjust the input offset ahead
    auto inConsumed = origAvailIn - zlibStream_.avail_in;
    offset += inConsumed;
    // inflate() advances next_out past every byte it wrote.
    const size_t outMove = zlibStream_.next_out - appender.writableData();

    // Track cumulative bytes for ratio enforcement.
    totalInputBytes_ += inConsumed;
    totalOutputBytes_ += outMove;

    if (exceedsMaxDecompressionRatio(
            totalInputBytes_, totalOutputBytes_, maxDecompressionRatio_)) {
      status_ = Z_STREAM_ERROR;
      return nullptr;
    }

    appender.append(
        bytesWithinMaxIngress(outMove, maxIngressBytes_, totalOutputBytes_));
    if (exceedsMaxIngressBytes(totalOutputBytes_, maxIngressBytes_)) {
      // Return the bytes up to the cap; hasError() tells the caller to abort.
      status_ = Z_STREAM_ERROR;
      return out;
    }
  }
}

BoundedStreamDecompressor::Result ZlibStreamDecompressor::decompress(
    InputRange input, OutputRange output) {
  if (hasError()) {
    return {.status = Status::ERROR};
  }
  if (finished()) {
    if (input.size == 0) {
      return {.status = Status::FINISHED};
    }
    status_ = Z_STREAM_ERROR;
    return {.status = Status::ERROR};
  }
  if (output.size == 0) {
    return {.status = Status::NEEDS_OUTPUT};
  }

  const auto inputSize =
      std::min(input.size, size_t{std::numeric_limits<uInt>::max()});
  const auto outputSize = static_cast<size_t>(maxBytesForNextDecode(
      std::min(output.size, size_t{std::numeric_limits<uInt>::max()}),
      maxIngressBytes_,
      totalOutputBytes_));
  zlibStream_.next_in = const_cast<uint8_t*>(input.data);
  zlibStream_.avail_in = static_cast<uInt>(inputSize);
  zlibStream_.next_out = output.data;
  zlibStream_.avail_out = static_cast<uInt>(outputSize);
  status_ = inflate(&zlibStream_, Z_PARTIAL_FLUSH);

  const size_t inputConsumed = inputSize - zlibStream_.avail_in;
  const size_t outputProduced = outputSize - zlibStream_.avail_out;
  if (inputConsumed > std::numeric_limits<uint64_t>::max() - totalInputBytes_ ||
      outputProduced >
          std::numeric_limits<uint64_t>::max() - totalOutputBytes_) {
    status_ = Z_STREAM_ERROR;
    return {.inputConsumed = inputConsumed, .status = Status::ERROR};
  }
  totalInputBytes_ += inputConsumed;
  totalOutputBytes_ += outputProduced;
  if (exceedsMaxDecompressionRatio(
          totalInputBytes_, totalOutputBytes_, maxDecompressionRatio_) ||
      exceedsMaxIngressBytes(totalOutputBytes_, maxIngressBytes_)) {
    status_ = Z_STREAM_ERROR;
    return {.inputConsumed = inputConsumed, .status = Status::ERROR};
  }

  if (status_ == Z_STREAM_END) {
    if (inputConsumed != input.size) {
      status_ = Z_STREAM_ERROR;
      return {.inputConsumed = inputConsumed, .status = Status::ERROR};
    }
    return {.inputConsumed = inputConsumed,
            .outputProduced = outputProduced,
            .status = Status::FINISHED};
  }
  if (status_ == Z_BUF_ERROR) {
    status_ = Z_OK;
  } else if (status_ != Z_OK) {
    return {.inputConsumed = inputConsumed, .status = Status::ERROR};
  }
  if (outputProduced == outputSize) {
    return {.inputConsumed = inputConsumed,
            .outputProduced = outputProduced,
            .status = Status::NEEDS_OUTPUT};
  }
  if (inputConsumed == input.size) {
    return {.inputConsumed = inputConsumed,
            .outputProduced = outputProduced,
            .status = Status::NEEDS_INPUT};
  }
  if (inputConsumed == 0 && outputProduced == 0) {
    status_ = Z_STREAM_ERROR;
    return {.status = Status::ERROR};
  }
  return {.inputConsumed = inputConsumed,
          .outputProduced = outputProduced,
          .status = Status::PROGRESS};
}

} // namespace proxygen::decompression
