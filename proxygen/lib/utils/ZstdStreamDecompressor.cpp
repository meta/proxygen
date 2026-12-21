/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <proxygen/lib/utils/ZstdStreamDecompressor.h>

#include <proxygen/lib/utils/DecompressionLimits.h>

#include <folly/io/Cursor.h>
#include <folly/io/IOBuf.h>

#include <limits>

namespace proxygen::decompression {

void ZstdStreamDecompressor::freeDCtx(ZSTD_DCtx* dctx) {
  ZSTD_freeDCtx(dctx);
}

ZstdStreamDecompressor::ZstdStreamDecompressor(
    bool reuseOutBuf,
    std::optional<uint64_t> maxDecompressionRatio,
    std::optional<uint64_t> maxIngressBytes)
    : status_(ZstdStatusType::NONE),
      dctx_(ZSTD_createDCtx()),
      cachedIOBuf_(nullptr),
      reuseOutBuf_(reuseOutBuf),
      maxDecompressionRatio_(maxDecompressionRatio),
      maxIngressBytes_(maxIngressBytes) {
}

std::unique_ptr<folly::IOBuf> ZstdStreamDecompressor::decompress(
    const folly::IOBuf* in) {
  if (!dctx_) {
    status_ = ZstdStatusType::ERROR;
  }
  if (hasError()) {
    return nullptr;
  }

  const size_t outBufAllocSize = ZSTD_DStreamOutSize();

  auto out = (reuseOutBuf_ && cachedIOBuf_ != nullptr)
                 ? std::move(cachedIOBuf_)
                 : folly::IOBuf::create(outBufAllocSize);
  auto appender = folly::io::Appender(out.get(), outBufAllocSize);

  for (const folly::ByteRange& range : *in) {
    if (range.data() == nullptr) {
      continue;
    }

    ZSTD_inBuffer ibuf = {range.data(), range.size(), 0};
    while (ibuf.pos < ibuf.size) {
      status_ = ZstdStatusType::CONTINUE;
      appender.ensure(outBufAllocSize);
      DCHECK_GT(appender.length(), 0);

      auto prevIbufPos = ibuf.pos;
      // Never more than appender.length(), so it fits in size_t.
      const auto outRoom = static_cast<size_t>(maxBytesForNextDecode(
          appender.length(), maxIngressBytes_, totalOutputBytes_));
      ZSTD_outBuffer obuf = {appender.writableData(), outRoom, 0};
      auto ret = ZSTD_decompressStream(dctx_.get(), &obuf, &ibuf);
      if (ZSTD_isError(ret)) {
        status_ = ZstdStatusType::ERROR;
        return nullptr;
      } else if (ret == 0) {
        status_ = ZstdStatusType::FINISHED;
      }

      // Track cumulative bytes for ratio enforcement.
      totalInputBytes_ += (ibuf.pos - prevIbufPos);
      totalOutputBytes_ += obuf.pos;

      if (exceedsMaxDecompressionRatio(
              totalInputBytes_, totalOutputBytes_, maxDecompressionRatio_)) {
        status_ = ZstdStatusType::ERROR;
        return nullptr;
      }

      appender.append(
          bytesWithinMaxIngress(obuf.pos, maxIngressBytes_, totalOutputBytes_));
      if (exceedsMaxIngressBytes(totalOutputBytes_, maxIngressBytes_)) {
        // Return the bytes up to the cap; hasError() tells the caller to abort.
        status_ = ZstdStatusType::ERROR;
        return out;
      }
    }
  }

  if (reuseOutBuf_ && out->computeChainDataLength() == 0) {
    cachedIOBuf_ = std::move(out);
    return nullptr;
  }

  return out;
}

BoundedStreamDecompressor::Result ZstdStreamDecompressor::decompress(
    InputRange input, OutputRange output) {
  if (!dctx_) {
    status_ = ZstdStatusType::ERROR;
  }
  if (hasError()) {
    return {.status = Status::ERROR};
  }
  if (finished() && input.size == 0) {
    return {.status = Status::FINISHED};
  }
  if (output.size == 0) {
    return {.status = Status::NEEDS_OUTPUT};
  }

  ZSTD_inBuffer inputBuffer = {input.data, input.size, 0};
  const auto outputSize = static_cast<size_t>(
      maxBytesForNextDecode(output.size, maxIngressBytes_, totalOutputBytes_));
  ZSTD_outBuffer outputBuffer = {output.data, outputSize, 0};
  status_ = ZstdStatusType::CONTINUE;
  const auto result =
      ZSTD_decompressStream(dctx_.get(), &outputBuffer, &inputBuffer);
  if (ZSTD_isError(result)) {
    status_ = ZstdStatusType::ERROR;
    return {.inputConsumed = inputBuffer.pos, .status = Status::ERROR};
  }

  if (inputBuffer.pos >
          std::numeric_limits<uint64_t>::max() - totalInputBytes_ ||
      outputBuffer.pos >
          std::numeric_limits<uint64_t>::max() - totalOutputBytes_) {
    status_ = ZstdStatusType::ERROR;
    return {.inputConsumed = inputBuffer.pos, .status = Status::ERROR};
  }
  totalInputBytes_ += inputBuffer.pos;
  totalOutputBytes_ += outputBuffer.pos;
  if (exceedsMaxDecompressionRatio(
          totalInputBytes_, totalOutputBytes_, maxDecompressionRatio_) ||
      exceedsMaxIngressBytes(totalOutputBytes_, maxIngressBytes_)) {
    status_ = ZstdStatusType::ERROR;
    return {.inputConsumed = inputBuffer.pos, .status = Status::ERROR};
  }

  if (result == 0) {
    status_ = ZstdStatusType::FINISHED;
    if (inputBuffer.pos == inputBuffer.size) {
      return {.inputConsumed = inputBuffer.pos,
              .outputProduced = outputBuffer.pos,
              .status = Status::FINISHED};
    }
  }
  if (outputBuffer.pos == outputBuffer.size) {
    return {.inputConsumed = inputBuffer.pos,
            .outputProduced = outputBuffer.pos,
            .status = Status::NEEDS_OUTPUT};
  }
  if (inputBuffer.pos == inputBuffer.size) {
    return {.inputConsumed = inputBuffer.pos,
            .outputProduced = outputBuffer.pos,
            .status = Status::NEEDS_INPUT};
  }
  if (inputBuffer.pos == 0 && outputBuffer.pos == 0) {
    status_ = ZstdStatusType::ERROR;
    return {.status = Status::ERROR};
  }
  return {.inputConsumed = inputBuffer.pos,
          .outputProduced = outputBuffer.pos,
          .status = Status::PROGRESS};
}

} // namespace proxygen::decompression
