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
