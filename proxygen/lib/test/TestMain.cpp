/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

// Use this main function in gtest unit tests to initialize logging.
#include <folly/init/Init.h>
#include <folly/portability/GTest.h>
#include <proxygen/lib/utils/LogShim.h>

int main(int argc, char* argv[]) {
  testing::InitGoogleTest(&argc, argv);
  const folly::Init init(&argc, &argv);
  PRX_LOG(INFO) << "Running tests from TestMain.cpp";
  return RUN_ALL_TESTS();
}
