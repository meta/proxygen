/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <algorithm>
#include <array>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/compression/Compression.h>
#include <folly/io/Cursor.h>
#include <folly/io/IOBuf.h>
#include <folly/portability/GTest.h>
#include <glog/logging.h>
#include <optional>
#include <proxygen/lib/utils/ZstdStreamCompressor.h>
#include <proxygen/lib/utils/ZstdStreamDecompressor.h>
#include <string>
#include <vector>

using namespace folly;
using namespace proxygen;
using namespace std;
using namespace testing;

namespace {

class ZstdTests : public Test {};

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

void verify(std::unique_ptr<IOBuf> original,
            std::unique_ptr<IOBuf> compressed,
            bool reuseBuf) {
  auto zd = std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      reuseBuf);

  auto decompressed = zd->decompress(compressed.get());
  ASSERT_FALSE(zd->hasError()) << "Decompression error.";
  ASSERT_TRUE(zd->finished());

  IOBufEqualTo eq;
  ASSERT_TRUE(eq(original, decompressed) ||
              (original->empty() && decompressed == nullptr));
}

void verifyPieces(std::unique_ptr<IOBuf> original,
                  std::vector<std::unique_ptr<IOBuf>> compressed,
                  bool reuseBuf) {
  auto zd = std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      reuseBuf);

  auto decompressed = folly::IOBuf::create(0);

  for (const auto& piece : compressed) {
    auto dpiece = zd->decompress(piece.get());
    ASSERT_FALSE(zd->hasError()) << "Decompression error.";
    if (dpiece != nullptr) {
      decompressed->prev()->appendChain(std::move(dpiece));
    }
  }

  ASSERT_TRUE(zd->finished());

  IOBufEqualTo eq;
  ASSERT_TRUE(eq(original, decompressed));
}

std::unique_ptr<folly::IOBuf> compress(
    const std::unique_ptr<folly::IOBuf>& in) {
  auto codec = std::make_unique<ZstdStreamCompressor>(
      folly::compression::COMPRESSION_LEVEL_DEFAULT);
  auto out = codec->compress(in.get());
  return out;
}

void compressThenDecompress(unique_ptr<IOBuf> buf, bool reuseBuf) {
  auto compressed = compress(buf);
  verify(std::move(buf), std::move(compressed), reuseBuf);
}

void compressThenDecompressPieces(
    std::vector<std::unique_ptr<folly::IOBuf>> input_pieces, bool reuseBuf) {
  auto codec =
      folly::compression::getStreamCodec(folly::compression::CodecType::ZSTD);

  std::vector<std::unique_ptr<folly::IOBuf>> compressed_pieces;

  size_t i = 0;
  for (const auto& piece : input_pieces) {
    const auto end = ++i == input_pieces.size();
    const auto op = end ? folly::compression::StreamCodec::FlushOp::END
                        : folly::compression::StreamCodec::FlushOp::FLUSH;
    auto irange = piece->coalesce();
    if (!end && irange.size() == 0) {
      continue;
    }
    bool done;
    do {
      auto cpiece = folly::IOBuf::create(ZSTD_compressBound(irange.size()));
      folly::MutableByteRange crange(cpiece->writableData(),
                                     cpiece->tailroom());
      done = codec->compressStream(irange, crange, op);
      cpiece->append(crange.begin() - cpiece->tail());
      compressed_pieces.push_back(std::move(cpiece));
    } while (irange.size() || !done);
  }

  // assembles from back to front
  auto input = folly::IOBuf::create(0);
  while (!input_pieces.empty()) {
    input->appendChain(std::move(input_pieces.back()));
    input_pieces.pop_back();
  }

  verifyPieces(std::move(input), std::move(compressed_pieces), reuseBuf);
}

void compressDecompressPiecesProxygenCodec(
    std::vector<std::unique_ptr<folly::IOBuf>> input_pieces,
    bool independent,
    bool reuseBuf) {
  auto codec = std::make_unique<ZstdStreamCompressor>(
      folly::compression::COMPRESSION_LEVEL_DEFAULT, independent);

  std::vector<std::unique_ptr<folly::IOBuf>> compressed_pieces;

  size_t i = 0;
  for (const auto& piece : input_pieces) {
    const auto end = ++i == input_pieces.size();
    compressed_pieces.push_back(codec->compress(piece.get(), end));
  }

  // assembles from back to front
  auto input = folly::IOBuf::create(0);
  while (!input_pieces.empty()) {
    input->appendChain(std::move(input_pieces.back()));
    input_pieces.pop_back();
  }

  verifyPieces(std::move(input), std::move(compressed_pieces), reuseBuf);
}

} // anonymous namespace

// Try many different sizes because we've hit truncation problems before
TEST_F(ZstdTests, CompressDecompress1M) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE(
        { compressThenDecompress(makeBuf(8 * 128 * 1024), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompress2000) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE(
        { compressThenDecompress(makeBuf(2000), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompress1024) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE(
        { compressThenDecompress(makeBuf(1024), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompress500) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE(
        { compressThenDecompress(makeBuf(500), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompress50) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE({ compressThenDecompress(makeBuf(50), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompressEmpty) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE({ compressThenDecompress(makeBuf(0), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompressChain) {
  for (bool reuseBuf : {false, true}) {
    ASSERT_NO_FATAL_FAILURE({
      auto buf = makeBuf(4);
      buf->prependChain(makeBuf(38));
      buf->prependChain(makeBuf(12));
      buf->prependChain(makeBuf(0));
      compressThenDecompress(std::move(buf), reuseBuf);
    });
  }
}

TEST_F(ZstdTests, CompressDecompressStreaming) {
  for (bool reuseBuf : {false, true}) {
    std::vector<std::unique_ptr<folly::IOBuf>> input_pieces;
    input_pieces.push_back(makeBuf(38));
    input_pieces.push_back(makeBuf(12));
    input_pieces.push_back(makeBuf(4096));
    input_pieces.push_back(makeBuf(0));

    ASSERT_NO_FATAL_FAILURE(
        { compressThenDecompressPieces(std::move(input_pieces), reuseBuf); });
  }
}

TEST_F(ZstdTests, CompressDecompressStreamingProxygen) {
  for (bool reuseBuf : {false, true}) {
    std::vector<std::unique_ptr<folly::IOBuf>> input_pieces;
    input_pieces.push_back(makeBuf(38));
    input_pieces.push_back(makeBuf(12));
    input_pieces.push_back(makeBuf(4096));
    input_pieces.push_back(makeBuf(0));

    compressDecompressPiecesProxygenCodec(
        std::move(input_pieces), false, reuseBuf);
  }
}

TEST_F(ZstdTests, CompressDecompressStreamingProxygenIndependent) {
  for (bool reuseBuf : {false, true}) {
    std::vector<std::unique_ptr<folly::IOBuf>> input_pieces;
    input_pieces.push_back(makeBuf(38));
    input_pieces.push_back(makeBuf(12));
    input_pieces.push_back(makeBuf(4096));
    input_pieces.push_back(makeBuf(0));

    compressDecompressPiecesProxygenCodec(
        std::move(input_pieces), true, reuseBuf);
  }
}

// ---- maxDecompressionRatio tests ----

// Helper: create a highly compressible buffer (all zeros).
static std::unique_ptr<folly::IOBuf> makeCompressibleBuf(size_t size) {
  auto buf = folly::IOBuf::create(size);
  buf->append(size);
  ::memset(buf->writableData(), 0, size);
  return buf;
}

TEST_F(ZstdTests, MaxDecompressionRatio_FailsWhenRatioTooSmall) {
  // 1 MB of zeros compresses extremely well; a ratio of 10 should be exceeded.
  constexpr size_t kOrigSize = size_t{1024} * 1024;
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compress(original);
  ASSERT_NE(compressed, nullptr);

  auto zd = std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      /*reuseOutBuf=*/false, /*maxDecompressionRatio=*/10);

  auto decompressed = zd->decompress(compressed.get());
  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed, nullptr);
}

TEST_F(ZstdTests, MaxDecompressionRatio_PassesWhenRatioLargeEnough) {
  constexpr size_t kOrigSize = size_t{1024} * 1024;
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compress(original);
  ASSERT_NE(compressed, nullptr);

  // Use a very large ratio so decompression succeeds.
  auto zd = std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      /*reuseOutBuf=*/false, /*maxDecompressionRatio=*/1000000);

  auto decompressed = zd->decompress(compressed.get());
  EXPECT_FALSE(zd->hasError());
  EXPECT_NE(decompressed, nullptr);
  EXPECT_EQ(decompressed->computeChainDataLength(), kOrigSize);
}

TEST_F(ZstdTests, MaxDecompressionRatio_PassesWhenExplicitlyUnlimited) {
  constexpr size_t kOrigSize = size_t{1024} * 1024;
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compress(original);
  ASSERT_NE(compressed, nullptr);

  // Explicitly opt out of ratio limit.
  auto zd = std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      /*reuseOutBuf=*/false, /*maxDecompressionRatio=*/std::nullopt);

  auto decompressed = zd->decompress(compressed.get());
  EXPECT_FALSE(zd->hasError());
  EXPECT_NE(decompressed, nullptr);
  EXPECT_EQ(decompressed->computeChainDataLength(), kOrigSize);
}

TEST_F(ZstdTests, MaxDecompressionRatio_StreamingChunksFailure) {
  // Feed compressed data in small pieces; cumulative ratio should still
  // trigger.
  constexpr size_t kOrigSize = size_t{1024} * 1024;
  auto original = makeCompressibleBuf(kOrigSize);
  auto compressed = compress(original);
  ASSERT_NE(compressed, nullptr);

  auto zd = std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      /*reuseOutBuf=*/false, /*maxDecompressionRatio=*/10);

  // Split compressed data into small chunks.
  auto coalesced = compressed->coalesce();
  auto totalLen = compressed->computeChainDataLength();
  constexpr size_t kChunkSize = 128;

  bool errorDetected = false;
  for (size_t offset = 0; offset < totalLen; offset += kChunkSize) {
    auto chunkLen = std::min(kChunkSize, totalLen - offset);
    auto chunk = folly::IOBuf::wrapBuffer(coalesced.data() + offset, chunkLen);
    auto piece = zd->decompress(chunk.get());
    if (zd->hasError()) {
      errorDetected = true;
      break;
    }
  }
  EXPECT_TRUE(errorDetected);
}

namespace {

constexpr uint64_t kMaxIngressBytes = 40000;

std::unique_ptr<proxygen::decompression::ZstdStreamDecompressor>
makeDecompressorWithMaxIngressBytes(bool reuseOutBuf,
                                    uint64_t maxIngressBytes) {
  const std::optional<uint64_t> unlimitedRatio;
  return std::make_unique<proxygen::decompression::ZstdStreamDecompressor>(
      reuseOutBuf, unlimitedRatio, maxIngressBytes);
}

} // namespace

TEST_F(ZstdTests, MaxIngressBytes_FailsPastLimitWithBytesUpToLimit) {
  for (bool reuseBuf : {false, true}) {
    auto original = makeBuf(64 * 1024);
    auto compressed = compress(original);
    auto zd = makeDecompressorWithMaxIngressBytes(reuseBuf, kMaxIngressBytes);

    auto decompressed = zd->decompress(compressed.get());

    EXPECT_TRUE(zd->hasError());
    EXPECT_EQ(decompressed->to<std::string>(),
              original->to<std::string>().substr(0, kMaxIngressBytes));
  }
}

TEST_F(ZstdTests, MaxIngressBytes_ExactFitSucceeds) {
  constexpr uint32_t kSize = 5000;
  for (bool reuseBuf : {false, true}) {
    auto original = makeBuf(kSize);
    auto compressed = compress(original);
    auto zd = makeDecompressorWithMaxIngressBytes(reuseBuf, kSize);

    auto decompressed = zd->decompress(compressed.get());

    EXPECT_FALSE(zd->hasError());
    EXPECT_TRUE(zd->finished());
    EXPECT_EQ(decompressed->to<std::string>(), original->to<std::string>());
  }
}

TEST_F(ZstdTests, MaxIngressBytes_StopsReadingInputAtLimit) {
  auto original = makeBuf(64 * 1024);
  auto compressed = compress(original);
  compressed->appendToChain(IOBuf::copyBuffer("trailing bytes"));
  proxygen::decompression::ZstdStreamDecompressor unlimited;
  unlimited.decompress(compressed.get());
  ASSERT_TRUE(unlimited.hasError());
  auto zd = makeDecompressorWithMaxIngressBytes(false, kMaxIngressBytes);

  auto decompressed = zd->decompress(compressed.get());

  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed->to<std::string>(),
            original->to<std::string>().substr(0, kMaxIngressBytes));
}

TEST_F(ZstdTests, MaxIngressBytes_LimitsTotalAcrossStreamingCalls) {
  for (bool reuseBuf : {false, true}) {
    auto original = makeBuf(64 * 1024);
    auto compressed = compress(original);
    auto zd = makeDecompressorWithMaxIngressBytes(reuseBuf, kMaxIngressBytes);
    auto coalesced = compressed->coalesce();
    constexpr size_t kChunkSize = 128;
    auto decompressed = IOBuf::create(0);

    for (size_t offset = 0; offset < coalesced.size() && !zd->hasError();
         offset += kChunkSize) {
      auto chunk =
          IOBuf::wrapBuffer(coalesced.data() + offset,
                            std::min(kChunkSize, coalesced.size() - offset));
      auto piece = zd->decompress(chunk.get());
      if (piece != nullptr) {
        decompressed->appendToChain(std::move(piece));
      }
    }

    EXPECT_TRUE(zd->hasError());
    EXPECT_EQ(decompressed->to<std::string>(),
              original->to<std::string>().substr(0, kMaxIngressBytes));
  }
}

TEST_F(ZstdTests, MaxIngressBytes_CorruptInputStillFails) {
  auto garbage = IOBuf::copyBuffer("this is not zstd data at all");
  auto zd = makeDecompressorWithMaxIngressBytes(false, kMaxIngressBytes);

  auto decompressed = zd->decompress(garbage.get());

  EXPECT_TRUE(zd->hasError());
  EXPECT_EQ(decompressed, nullptr);
}

namespace {

using BoundedDecoder = proxygen::decompression::BoundedStreamDecompressor;
using DecodeStatus = BoundedDecoder::Status;

struct BoundedDecodeResult {
  std::string output;
  size_t inputConsumed{0};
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

TEST_F(ZstdTests, BoundedStreamingRespectsBuffers) {
  auto original = makeCompressibleBuf(16384);
  const auto compressed = compress(original)->to<std::string>();
  for (size_t outputSize : {1, 128, 129}) {
    for (size_t inputSize : {size_t{1}, compressed.size()}) {
      SCOPED_TRACE(testing::Message()
                   << "input=" << inputSize << " output=" << outputSize);
      proxygen::decompression::ZstdStreamDecompressor decoder(false,
                                                              std::nullopt);
      BoundedDecodeResult result;
      ASSERT_NO_FATAL_FAILURE(
          decodeBounded(decoder, compressed, inputSize, outputSize, result));
      EXPECT_EQ(result.status, DecodeStatus::FINISHED);
      EXPECT_EQ(result.output, original->to<std::string>());
      EXPECT_EQ(result.inputConsumed, compressed.size());
      EXPECT_FALSE(decoder.hasError());
      expectFinishedWithoutInput(decoder);
    }
  }
}

TEST_F(ZstdTests, BoundedEmptyInputProbePreservesContinuation) {
  auto original = makeCompressibleBuf(16384);
  const auto compressed = compress(original)->to<std::string>();
  proxygen::decompression::ZstdStreamDecompressor decoder(false, std::nullopt);
  std::array<uint8_t, 3> output{0xa5, 0xa5, 0xa5};
  const auto first = decoder.decompress(
      {.data = reinterpret_cast<const uint8_t*>(compressed.data()),
       .size = compressed.size()},
      {.data = output.data() + 1, .size = 1});
  ASSERT_EQ(first.status, DecodeStatus::NEEDS_OUTPUT);
  ASSERT_LE(first.inputConsumed, compressed.size());
  ASSERT_EQ(first.outputProduced, 1);
  EXPECT_EQ(output[0], 0xa5);
  EXPECT_EQ(output[2], 0xa5);
  BoundedDecodeResult result;
  result.output.push_back(static_cast<char>(output[1]));
  const auto remaining = compressed.substr(first.inputConsumed);

  const auto probe =
      decoder.decompress({}, {.data = output.data() + 1, .size = 1});
  ASSERT_NE(probe.status, DecodeStatus::ERROR);
  EXPECT_EQ(probe.inputConsumed, 0);
  ASSERT_LE(probe.outputProduced, 1);
  EXPECT_EQ(output[0], 0xa5);
  EXPECT_EQ(output[2], 0xa5);
  result.output.append(reinterpret_cast<const char*>(output.data() + 1),
                       probe.outputProduced);
  ASSERT_NO_FATAL_FAILURE(
      decodeBounded(decoder, remaining, remaining.size(), 129, result));
  EXPECT_EQ(result.status, DecodeStatus::FINISHED);
  EXPECT_EQ(result.inputConsumed, remaining.size());
  EXPECT_EQ(result.output, original->to<std::string>());
  expectFinishedWithoutInput(decoder);
}

TEST_F(ZstdTests, BoundedZeroOutputDoesNotConsumeInput) {
  auto original = makeCompressibleBuf(129);
  const auto compressed = compress(original)->to<std::string>();
  proxygen::decompression::ZstdStreamDecompressor decoder;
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

TEST_F(ZstdTests, BoundedAbsoluteLimitAcrossCalls) {
  auto original = makeCompressibleBuf(4096);
  const auto compressed = compress(original)->to<std::string>();
  for (uint64_t limit : {0, 4095, 4096}) {
    SCOPED_TRACE(limit);
    auto decoder = makeDecompressorWithMaxIngressBytes(false, limit);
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

TEST_F(ZstdTests, BoundedZeroLimitAcceptsEmptyStream) {
  auto original = makeCompressibleBuf(0);
  const auto compressed = compress(original)->to<std::string>();
  auto decoder = makeDecompressorWithMaxIngressBytes(false, 0);
  BoundedDecodeResult result;
  ASSERT_NO_FATAL_FAILURE(decodeBounded(*decoder, compressed, 1, 1, result));
  EXPECT_EQ(result.status, DecodeStatus::FINISHED);
  EXPECT_TRUE(result.output.empty());
  EXPECT_FALSE(decoder->hasError());
}

TEST_F(ZstdTests, BoundedRatioErrorDiscardsFailingOutput) {
  auto original = makeCompressibleBuf(16384);
  const auto compressed = compress(original)->to<std::string>();
  proxygen::decompression::ZstdStreamDecompressor decoder(false, 10);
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

TEST_F(ZstdTests, BoundedConcatenatedFrames) {
  const std::string first(4096, 'a');
  const std::string last(4096, 'b');
  const auto compressed =
      compress(IOBuf::copyBuffer(first))->to<std::string>() +
      compress(IOBuf::create(0))->to<std::string>() +
      compress(IOBuf::copyBuffer(last))->to<std::string>();
  for (size_t inputSize : {size_t{1}, compressed.size()}) {
    proxygen::decompression::ZstdStreamDecompressor decoder(false,
                                                            std::nullopt);
    BoundedDecodeResult result;
    ASSERT_NO_FATAL_FAILURE(
        decodeBounded(decoder, compressed, inputSize, 129, result));
    EXPECT_EQ(result.status, DecodeStatus::FINISHED);
    EXPECT_EQ(result.output, first + last);
    EXPECT_EQ(result.inputConsumed, compressed.size());
    expectFinishedWithoutInput(decoder);
  }
}
