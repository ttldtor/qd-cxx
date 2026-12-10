// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/encoding/utf_string.hpp"

namespace org::ttldtor::qdcxx::encoding::detail {
/** Count the canonical UTF body without allocating or writing. Null has a zero-byte body and a signed -1 prefix. */
[[nodiscard]] WriteResult utfStringBodySize(std::optional<std::u16string_view> value, UtfStringLimits limits) noexcept;
} // namespace org::ttldtor::qdcxx::encoding::detail
