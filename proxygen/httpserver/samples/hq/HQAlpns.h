/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <initializer_list>
#include <string>
#include <vector>

namespace quic::samples {

inline const std::vector<std::string> kDefaultSupportedAlpns = {"h3",
                                                                "hq-interop",
                                                                "h3-fb-05",
                                                                "h3-alias-01",
                                                                "h3-alias-02",
                                                                "h3-29",
                                                                "hq-29"};

} // namespace quic::samples
