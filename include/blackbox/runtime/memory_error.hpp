#pragma once

// Error codes of the bb-runtime memory system. The memory manager's hot path reports failures
// as std::error_code (never exceptions: throwing allocates the exception object).

#include <system_error>

namespace blackbox::runtime {

enum class MemoryErrc {
    budget_exhausted = 1,  ///< The tier is full of pinned (leased) or non-evictable tensors.
    tensor_too_large,      ///< The tensor is larger than the tier's whole budget.
    table_full,            ///< max_tensors are already registered.
    invalid_tensor,        ///< Unknown or stale TensorId.
    invalid_tier,          ///< The tier does not exist (no device) or cannot hold this tensor.
    read_only,             ///< Write access to a file-backed weight.
    busy,                  ///< The operation needs a tensor copy that is currently leased.
    no_valid_copy,         ///< Eviction would destroy the only valid copy of a scratch tensor.
    device_out_of_memory,
    device_failure,        ///< A transfer or device call failed.
    unpinned_transfer,     ///< A DMA transfer from host memory that is not registered/pinned.
};

[[nodiscard]] const std::error_category& memory_category() noexcept;
[[nodiscard]] std::error_code make_error_code(MemoryErrc errc) noexcept;

}  // namespace blackbox::runtime

template <>
struct std::is_error_code_enum<blackbox::runtime::MemoryErrc> : std::true_type {};
