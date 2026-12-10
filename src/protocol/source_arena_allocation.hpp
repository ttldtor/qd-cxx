// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <cstddef>
#include <new>

namespace org::ttldtor::qdcxx::protocol::detail {

/** Issue the exact PMR backing request through the linked program's replaceable allocation functions. */
inline void *allocateArenaBlock(std::size_t bytes, std::size_t alignment) {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        return ::operator new(bytes, std::align_val_t{alignment});

    return ::operator new(bytes);
}

/** Match the allocation family before the owning resource releases its byte reservation. */
inline void releaseArenaBlock(void *block, std::size_t alignment) noexcept {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        ::operator delete(block, std::align_val_t{alignment});
    else
        ::operator delete(block);
}

} // namespace org::ttldtor::qdcxx::protocol::detail
