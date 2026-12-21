/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/io/Cursor.h>
#include <folly/io/IOBuf.h>
#include <folly/portability/GTest.h>
#include <glog/logging.h>
#include <optional>
#include <proxygen/lib/utils/ZlibStreamCompressor.h>
#include <proxygen/lib/utils/ZlibStreamDecompressor.h>
#include <string>
#include <vector>

using namespace folly;
using namespace proxygen;
using namespace std;

namespace {

class ZlibTests : public testing::Test {};

std::unique_ptr<folly::IOBuf> makeBuf(uint32_t size) {
  auto out = folly::IOBuf::create(size);
  out->append(size);
  // fill with random junk
  folly::io::RWPrivateCursor cursor(out.get());
  while (cursor.length() >= 8) {
    cursor.write<uint64_t>(folly::Random::rand64());
  }
  while (cursor.length()) {
    cursor.write<uint8_t>((uint8_t)folly::Random::rand32());
  }
  return out;
}

void verify(CompressionType type,
            std::unique_ptr<IOBuf> original,
            std::unique_ptr<IOBuf> compressed) {
  auto zd =
      std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(type);

  auto decompressed = zd->decompress(compressed.get());
  ASSERT_FALSE(zd->hasError()) << "Decompression error. r=" << zd->getStatus();

  IOBufEqualTo eq;
  ASSERT_TRUE(eq(original, decompressed));
}

void compressThenDecompress(CompressionType type,
                            int level,
                            unique_ptr<IOBuf> buf) {

  unique_ptr<IOBuf> compressed;
  unique_ptr<IOBuf> decompressed;

  unique_ptr<ZlibStreamCompressor> zc(new ZlibStreamCompressor(type, level));

  compressed = zc->compress(buf.get(), true);
  ASSERT_FALSE(zc->hasError()) << "Compression error. r=" << zc->getStatus();

  verify(type, std::move(buf), std::move(compressed));
}
} // anonymous namespace

// Try many different sizes because we've hit truncation problems before
TEST_F(ZlibTests, CompressDecompressGzip5000) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::GZIP, 6, makeBuf(5000)); });
}

TEST_F(ZlibTests, CompressDecompressGzip2000) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::GZIP, 6, makeBuf(2000)); });
}

TEST_F(ZlibTests, CompressDecompressGzip1024) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::GZIP, 6, makeBuf(1024)); });
}

TEST_F(ZlibTests, CompressDecompressGzip500) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::GZIP, 6, makeBuf(500)); });
}

TEST_F(ZlibTests, CompressDecompressGzip50) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::GZIP, 6, makeBuf(50)); });
}

TEST_F(ZlibTests, CompressDecompressDeflate) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::DEFLATE, 6, makeBuf(500)); });
}

TEST_F(ZlibTests, CompressDecompressEmpty) {
  ASSERT_NO_FATAL_FAILURE(
      { compressThenDecompress(CompressionType::GZIP, 4, makeBuf(0)); });
}

TEST_F(ZlibTests, CompressDecompressChain) {
  ASSERT_NO_FATAL_FAILURE({
    auto buf = makeBuf(4);
    buf->appendChain(makeBuf(38));
    buf->appendChain(makeBuf(12));
    buf->appendChain(makeBuf(0));
    compressThenDecompress(CompressionType::GZIP, 6, std::move(buf));
  });
}

TEST_F(ZlibTests, CompressDecompressStreaming) {
  ASSERT_NO_FATAL_FAILURE({
    auto compressor =
        std::make_unique<ZlibStreamCompressor>(CompressionType::GZIP, 6);

    auto first = makeBuf(38);
    auto out = compressor->compress(first.get(), false);

    auto second = makeBuf(12);
    out->prev()->appendChain(compressor->compress(second.get(), false));
    first->prev()->appendChain(std::move(second));

    auto third = makeBuf(4096); // Larger than buffer size
    out->prev()->appendChain(compressor->compress(third.get(), false));
    first->prev()->appendChain(std::move(third));

    auto empty = IOBuf::create(0);
    out->prev()->appendChain(compressor->compress(empty.get(), true));

    verify(CompressionType::GZIP, std::move(first), std::move(out));
  });
}

TEST_F(ZlibTests, CompressDecompressSmallBuffer) {
  ASSERT_NO_FATAL_FAILURE({
    auto oldFlag = FLAGS_zlib_compressor_buffer_growth;
    auto guard = folly::makeGuard(
        [&] { FLAGS_zlib_compressor_buffer_growth = oldFlag; });
    // NB: This is picked intentionally so we don't generate multiple
    // zlib flush markers as ZlibStreamDecompressor fatals on them.
    FLAGS_zlib_compressor_buffer_growth = 10;
    compressThenDecompress(CompressionType::GZIP, 4, makeBuf(127));
  });
}

// ---- maxDecompressionRatio tests ----

namespace {

// Helper: create a highly compressible buffer (all zeros).
std::unique_ptr<folly::IOBuf> makeCompressibleBuf(size_t size) {
  auto buf = folly::IOBuf::create(size);
  buf->append(size);
  ::memset(buf->writableData(), 0, size);
  return buf;
}

std::unique_ptr<folly::IOBuf> compressBuf(CompressionType type,
                                          std::unique_ptr<folly::IOBuf>& buf) {
  auto zc = std::make_unique<ZlibStreamCompressor>(type, /*level=*/6);
  auto compressed = zc->compress(buf.get(), /*trailer=*/true);
  return compressed;
}

} // namespace

TEST_F(ZlibTests, MaxDecompressionRatio_FailsWhenRatioTooSmall) {
  // 1 MB of zeros compresses extremely well; a ratio of 10 should be exceeded.
  constexpr size_t kOrigSize =
      static_cast<const size_t>(static_cast<long>(1024) * 1024);
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);

  auto zd = std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
      CompressionType::GZIP,
      proxygen::decompression::kZlibDecompressorBufferGrowthDefault,
      proxygen::decompression::kZlibDecompressorBufferMinsizeDefault,
      /*maxDecompressionRatio=*/10);

  auto decompressed = zd->decompress(compressed.get());
  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed, nullptr);
}

TEST_F(ZlibTests, MaxDecompressionRatio_PassesWhenRatioLargeEnough) {
  constexpr size_t kOrigSize =
      static_cast<const size_t>(static_cast<long>(1024) * 1024);
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);

  // Use a very large ratio so decompression succeeds.
  auto zd = std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
      CompressionType::GZIP,
      proxygen::decompression::kZlibDecompressorBufferGrowthDefault,
      proxygen::decompression::kZlibDecompressorBufferMinsizeDefault,
      /*maxDecompressionRatio=*/1000000);

  auto decompressed = zd->decompress(compressed.get());
  EXPECT_FALSE(zd->hasError());
  EXPECT_NE(decompressed, nullptr);
  EXPECT_EQ(decompressed->computeChainDataLength(), kOrigSize);
}

TEST_F(ZlibTests, MaxDecompressionRatio_PassesWhenUnspecified) {
  constexpr auto kOrigSize =
      static_cast<const size_t>(static_cast<long>(1024) * 1024);
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);

  // Default: no ratio limit.
  auto zd = std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
      CompressionType::GZIP);

  auto decompressed = zd->decompress(compressed.get());
  EXPECT_FALSE(zd->hasError());
  EXPECT_NE(decompressed, nullptr);
  EXPECT_EQ(decompressed->computeChainDataLength(), kOrigSize);
}

TEST_F(ZlibTests, MaxDecompressionRatio_StreamingChunksFailure) {
  // Feed compressed data in small pieces; cumulative ratio should still
  // trigger.
  constexpr auto kOrigSize =
      static_cast<const size_t>(static_cast<long>(1024) * 1024);
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);

  auto zd = std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
      CompressionType::GZIP,
      proxygen::decompression::kZlibDecompressorBufferGrowthDefault,
      proxygen::decompression::kZlibDecompressorBufferMinsizeDefault,
      /*maxDecompressionRatio=*/10);

  // Split compressed data into small chunks.
  auto coalesced = compressed->coalesce();
  auto totalLen = compressed->computeChainDataLength();
  constexpr size_t kChunkSize = 128;

  bool errorDetected = false;
  for (size_t offset = 0; offset < totalLen; offset += kChunkSize) {
    auto chunkLen = std::min(kChunkSize, totalLen - offset);
    auto chunk = folly::IOBuf::wrapBuffer(coalesced.data() + offset, chunkLen);
    zd->decompress(chunk.get());
    if (zd->hasError()) {
      errorDetected = true;
      break;
    }
  }
  EXPECT_TRUE(errorDetected);
}

namespace {

constexpr uint64_t kMaxIngressBytes = 40000;

std::unique_ptr<proxygen::decompression::ZlibStreamDecompressor>
makeDecompressorWithMaxIngressBytes(CompressionType type,
                                    uint64_t maxIngressBytes) {
  const std::optional<uint64_t> unlimitedRatio;
  return std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
      type,
      proxygen::decompression::kZlibDecompressorBufferGrowthDefault,
      proxygen::decompression::kZlibDecompressorBufferMinsizeDefault,
      unlimitedRatio,
      maxIngressBytes);
}

} // namespace

TEST_F(ZlibTests, MaxIngressBytes_FailsPastLimitWithBytesUpToLimit) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeBuf(64 * 1024);
    auto compressed = compressBuf(type, original);
    auto zd = makeDecompressorWithMaxIngressBytes(type, kMaxIngressBytes);

    auto decompressed = zd->decompress(compressed.get());

    EXPECT_TRUE(zd->hasError());
    EXPECT_EQ(decompressed->to<std::string>(),
              original->to<std::string>().substr(0, kMaxIngressBytes));
  }
}

TEST_F(ZlibTests, MaxIngressBytes_ExactFitSucceeds) {
  constexpr uint32_t kSize = 5000;
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeBuf(kSize);
    auto compressed = compressBuf(type, original);
    auto zd = makeDecompressorWithMaxIngressBytes(type, kSize);

    auto decompressed = zd->decompress(compressed.get());

    EXPECT_FALSE(zd->hasError());
    EXPECT_TRUE(zd->finished());
    EXPECT_EQ(decompressed->to<std::string>(), original->to<std::string>());
  }
}

TEST_F(ZlibTests, MaxIngressBytes_StopsReadingInputAtLimit) {
  auto original = makeBuf(64 * 1024);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  compressed->appendToChain(IOBuf::copyBuffer("trailing bytes"));
  proxygen::decompression::ZlibStreamDecompressor unlimited(
      CompressionType::GZIP);
  unlimited.decompress(compressed.get());
  ASSERT_TRUE(unlimited.hasError());
  auto zd = makeDecompressorWithMaxIngressBytes(CompressionType::GZIP,
                                                kMaxIngressBytes);

  auto decompressed = zd->decompress(compressed.get());

  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed->to<std::string>(),
            original->to<std::string>().substr(0, kMaxIngressBytes));
}

TEST_F(ZlibTests, MaxIngressBytes_LimitsTotalAcrossStreamingCalls) {
  auto original = makeBuf(64 * 1024);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  auto zd = makeDecompressorWithMaxIngressBytes(CompressionType::GZIP,
                                                kMaxIngressBytes);
  auto coalesced = compressed->coalesce();
  constexpr size_t kChunkSize = 128;
  auto decompressed = IOBuf::create(0);

  for (size_t offset = 0; offset < coalesced.size() && !zd->hasError();
       offset += kChunkSize) {
    auto chunk =
        IOBuf::wrapBuffer(coalesced.data() + offset,
                          std::min(kChunkSize, coalesced.size() - offset));
    decompressed->appendToChain(zd->decompress(chunk.get()));
  }

  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed->to<std::string>(),
            original->to<std::string>().substr(0, kMaxIngressBytes));
}

TEST_F(ZlibTests, MaxIngressBytes_CorruptInputStillFails) {
  auto garbage = IOBuf::copyBuffer("this is not gzip data at all");
  auto zd = makeDecompressorWithMaxIngressBytes(CompressionType::GZIP,
                                                kMaxIngressBytes);

  auto decompressed = zd->decompress(garbage.get());

  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed, nullptr);
}

TEST_F(ZlibTests, DecompressChainWithTrailingEmptyIOBufMidStream) {
  auto original = makeBuf(4096);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);
  auto coalesced = compressed->coalesce();
  const size_t split = coalesced.size() / 2;

  auto firstChunk = IOBuf::copyBuffer(coalesced.data(), split);
  firstChunk->appendToChain(IOBuf::create(0));
  auto secondChunk =
      IOBuf::copyBuffer(coalesced.data() + split, coalesced.size() - split);

  proxygen::decompression::ZlibStreamDecompressor zd(CompressionType::GZIP);
  auto out1 = zd.decompress(firstChunk.get());
  ASSERT_FALSE(zd.hasError()) << "Decompression error. r=" << zd.getStatus();
  ASSERT_NE(out1, nullptr);

  auto out2 = zd.decompress(secondChunk.get());
  ASSERT_FALSE(zd.hasError()) << "Decompression error. r=" << zd.getStatus();
  ASSERT_NE(out2, nullptr);
  EXPECT_TRUE(zd.finished());

  out1->appendToChain(std::move(out2));
  EXPECT_EQ(out1->to<std::string>(), original->to<std::string>());
}

TEST_F(ZlibTests, DecompressChainWithMiddleAndLeadingEmptyIOBufs) {
  auto original = makeBuf(4096);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);
  auto coalesced = compressed->coalesce();
  const size_t split = coalesced.size() / 2;

  auto chain = IOBuf::create(0);
  chain->appendToChain(IOBuf::create(0));
  chain->appendToChain(IOBuf::copyBuffer(coalesced.data(), split));
  chain->appendToChain(IOBuf::create(0));
  chain->appendToChain(IOBuf::create(0));
  chain->appendToChain(
      IOBuf::copyBuffer(coalesced.data() + split, coalesced.size() - split));

  proxygen::decompression::ZlibStreamDecompressor zd(CompressionType::GZIP);
  auto out = zd.decompress(chain.get());
  ASSERT_FALSE(zd.hasError()) << "Decompression error. r=" << zd.getStatus();
  ASSERT_NE(out, nullptr);
  EXPECT_TRUE(zd.finished());
  EXPECT_EQ(out->to<std::string>(), original->to<std::string>());
}

TEST_F(ZlibTests, DecompressChainWithTrailingEmptyIOBufAfterStreamEnd) {
  auto original = makeBuf(2048);
  auto compressed = compressBuf(CompressionType::GZIP, original);
  ASSERT_NE(compressed, nullptr);
  compressed->appendToChain(IOBuf::create(0));

  proxygen::decompression::ZlibStreamDecompressor zd(CompressionType::GZIP);
  auto out = zd.decompress(compressed.get());
  ASSERT_FALSE(zd.hasError()) << "Decompression error. r=" << zd.getStatus();
  ASSERT_NE(out, nullptr);
  EXPECT_TRUE(zd.finished());
  EXPECT_EQ(out->to<std::string>(), original->to<std::string>());

  // Non-empty trailing bytes after stream end still fail.
  auto withTrailingData = compressBuf(CompressionType::GZIP, original);
  withTrailingData->appendToChain(IOBuf::create(0));
  withTrailingData->appendToChain(IOBuf::copyBuffer("extra"));
  proxygen::decompression::ZlibStreamDecompressor zdTrailing(
      CompressionType::GZIP);
  auto outTrailing = zdTrailing.decompress(withTrailingData.get());
  EXPECT_TRUE(zdTrailing.hasError());
  EXPECT_EQ(outTrailing, nullptr);
}

TEST_F(ZlibTests, DecompressChainOfOnlyEmptyIOBufs) {
  auto emptyChain = IOBuf::create(0);
  emptyChain->appendToChain(IOBuf::create(0));

  proxygen::decompression::ZlibStreamDecompressor zd(CompressionType::GZIP);
  auto out = zd.decompress(emptyChain.get());
  ASSERT_FALSE(zd.hasError()) << "Decompression error. r=" << zd.getStatus();
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out->computeChainDataLength(), 0);
}

namespace {

using BoundedDecoder = proxygen::decompression::BoundedStreamDecompressor;
using DecodeStatus = BoundedDecoder::Status;

struct BoundedDecodeResult {
  std::string output;
  size_t inputConsumed{0};
  size_t emptyInputCalls{0};
  DecodeStatus status{DecodeStatus::NEEDS_INPUT};
};

void decodeBounded(BoundedDecoder& decoder,
                   const std::string& compressed,
                   size_t inputSize,
                   size_t outputSize,
                   BoundedDecodeResult& decoded) {
  size_t inputEnd = 0;
  for (size_t calls = 0; calls < 100000; ++calls) {
    if (decoded.inputConsumed == inputEnd &&
        decoded.status != DecodeStatus::NEEDS_OUTPUT) {
      inputEnd = std::min(compressed.size(), inputEnd + inputSize);
    }
    auto input = compressed.substr(decoded.inputConsumed,
                                   inputEnd - decoded.inputConsumed);
    std::vector<uint8_t> output(outputSize + 2, 0xa5);
    if (input.empty()) {
      ++decoded.emptyInputCalls;
    }
    const auto result = decoder.decompress(
        {.data = reinterpret_cast<const uint8_t*>(input.data()),
         .size = input.size()},
        {.data = output.data() + 1, .size = outputSize});
    ASSERT_LE(result.inputConsumed, input.size());
    ASSERT_LE(result.outputProduced, outputSize);
    EXPECT_EQ(output.front(), 0xa5);
    EXPECT_EQ(output.back(), 0xa5);
    for (auto& byte : input) {
      byte = '\x5a';
    }
    decoded.inputConsumed += result.inputConsumed;
    decoded.status = result.status;
    if (result.status == DecodeStatus::ERROR) {
      EXPECT_EQ(result.outputProduced, 0);
      EXPECT_TRUE(decoder.hasError());
      return;
    }
    decoded.output.append(reinterpret_cast<const char*>(output.data() + 1),
                          result.outputProduced);
    if (result.status == DecodeStatus::PROGRESS) {
      ASSERT_TRUE(result.inputConsumed > 0 || result.outputProduced > 0);
    }
    if (decoded.inputConsumed == compressed.size() &&
        (result.status == DecodeStatus::FINISHED ||
         result.status == DecodeStatus::NEEDS_INPUT)) {
      return;
    }
  }
  FAIL() << "Bounded decompression did not finish";
}

void expectFinishedWithoutInput(BoundedDecoder& decoder) {
  uint8_t output = 0xa5;
  const auto result = decoder.decompress({}, {.data = &output, .size = 1});
  EXPECT_EQ(result.status, DecodeStatus::FINISHED);
  EXPECT_EQ(result.inputConsumed, 0);
  EXPECT_EQ(result.outputProduced, 0);
  EXPECT_EQ(output, 0xa5);
}

} // namespace

TEST_F(ZlibTests, BoundedStreamingRespectsBuffers) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeCompressibleBuf(16384);
    const auto compressed = compressBuf(type, original)->to<std::string>();
    for (size_t outputSize : {1, 128, 129}) {
      for (size_t inputSize : {size_t{1}, compressed.size()}) {
        SCOPED_TRACE(testing::Message()
                     << "type=" << static_cast<int>(type)
                     << " input=" << inputSize << " output=" << outputSize);
        proxygen::decompression::ZlibStreamDecompressor decoder(type);
        BoundedDecodeResult result;
        ASSERT_NO_FATAL_FAILURE(
            decodeBounded(decoder, compressed, inputSize, outputSize, result));
        EXPECT_EQ(result.status, DecodeStatus::FINISHED);
        EXPECT_EQ(result.output, original->to<std::string>());
        EXPECT_EQ(result.inputConsumed, compressed.size());
        EXPECT_FALSE(decoder.hasError());
        if (inputSize == 1 && outputSize == 1) {
          EXPECT_GT(result.emptyInputCalls, 0);
        }
        expectFinishedWithoutInput(decoder);
      }
    }
  }
}

TEST_F(ZlibTests, BoundedZeroOutputDoesNotConsumeInput) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeCompressibleBuf(129);
    const auto compressed = compressBuf(type, original)->to<std::string>();
    proxygen::decompression::ZlibStreamDecompressor decoder(type);
    const auto blocked = decoder.decompress(
        {.data = reinterpret_cast<const uint8_t*>(compressed.data()),
         .size = compressed.size()},
        {});
    EXPECT_EQ(blocked.status, DecodeStatus::NEEDS_OUTPUT);
    EXPECT_EQ(blocked.inputConsumed, 0);
    EXPECT_EQ(blocked.outputProduced, 0);
    BoundedDecodeResult result;
    ASSERT_NO_FATAL_FAILURE(
        decodeBounded(decoder, compressed, compressed.size(), 129, result));
    EXPECT_EQ(result.status, DecodeStatus::FINISHED);
    EXPECT_EQ(result.output, original->to<std::string>());
    expectFinishedWithoutInput(decoder);
  }
}

TEST_F(ZlibTests, BoundedAbsoluteLimitAcrossCalls) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeCompressibleBuf(4096);
    const auto compressed = compressBuf(type, original)->to<std::string>();
    for (uint64_t limit : {0, 4095, 4096}) {
      SCOPED_TRACE(testing::Message()
                   << "type=" << static_cast<int>(type) << " limit=" << limit);
      auto decoder = makeDecompressorWithMaxIngressBytes(type, limit);
      BoundedDecodeResult result;
      ASSERT_NO_FATAL_FAILURE(
          decodeBounded(*decoder, compressed, 1, 129, result));
      EXPECT_EQ(result.status,
                limit == 4096 ? DecodeStatus::FINISHED : DecodeStatus::ERROR);
      EXPECT_LE(result.output.size(), limit);
      EXPECT_EQ(result.output,
                original->to<std::string>().substr(0, result.output.size()));
      if (limit == 4096) {
        EXPECT_EQ(result.output.size(), 4096);
        expectFinishedWithoutInput(*decoder);
      }
    }
  }
}

TEST_F(ZlibTests, BoundedZeroLimitAcceptsEmptyStream) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeCompressibleBuf(0);
    const auto compressed = compressBuf(type, original)->to<std::string>();
    auto decoder = makeDecompressorWithMaxIngressBytes(type, 0);
    BoundedDecodeResult result;
    ASSERT_NO_FATAL_FAILURE(decodeBounded(*decoder, compressed, 1, 1, result));
    EXPECT_EQ(result.status, DecodeStatus::FINISHED);
    EXPECT_TRUE(result.output.empty());
    EXPECT_FALSE(decoder->hasError());
  }
}

TEST_F(ZlibTests, BoundedRatioErrorDiscardsFailingOutput) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeCompressibleBuf(16384);
    const auto compressed = compressBuf(type, original)->to<std::string>();
    proxygen::decompression::ZlibStreamDecompressor decoder(
        type,
        proxygen::decompression::kZlibDecompressorBufferGrowthDefault,
        proxygen::decompression::kZlibDecompressorBufferMinsizeDefault,
        /*maxDecompressionRatio=*/10);
    BoundedDecodeResult result;
    ASSERT_NO_FATAL_FAILURE(decodeBounded(decoder, compressed, 3, 128, result));
    EXPECT_EQ(result.status, DecodeStatus::ERROR);
    EXPECT_LT(result.output.size(), 16384);
    uint8_t output = 0xa5;
    const auto retry = decoder.decompress({}, {.data = &output, .size = 1});
    EXPECT_EQ(retry.status, DecodeStatus::ERROR);
    EXPECT_EQ(retry.outputProduced, 0);
    EXPECT_EQ(output, 0xa5);
  }
}

TEST_F(ZlibTests, BoundedTrailingDataFails) {
  for (auto type : {CompressionType::GZIP, CompressionType::DEFLATE}) {
    auto original = makeCompressibleBuf(4096);
    auto compressed = compressBuf(type, original)->to<std::string>();
    for (bool sameInput : {false, true}) {
      proxygen::decompression::ZlibStreamDecompressor decoder(type);
      const auto input = compressed + (sameInput ? "garbage" : "");
      BoundedDecodeResult result;
      ASSERT_NO_FATAL_FAILURE(
          decodeBounded(decoder, input, input.size(), 128, result));
      if (sameInput) {
        EXPECT_EQ(result.status, DecodeStatus::ERROR);
      } else {
        ASSERT_EQ(result.status, DecodeStatus::FINISHED);
        uint8_t output = 0xa5;
        const uint8_t trailing = 0;
        const auto extra = decoder.decompress({.data = &trailing, .size = 1},
                                              {.data = &output, .size = 1});
        EXPECT_EQ(extra.status, DecodeStatus::ERROR);
        EXPECT_EQ(extra.outputProduced, 0);
        EXPECT_EQ(output, 0xa5);
      }
      EXPECT_TRUE(decoder.hasError());
    }
  }
}
