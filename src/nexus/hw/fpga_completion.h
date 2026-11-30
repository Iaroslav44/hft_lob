#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "nexus/hw/fpga_event.h"

namespace nexus::hw {

inline constexpr std::size_t kFpgaCompletionBytes = 32;
using FpgaSession = std::array<std::uint8_t, 10>;

// This is a host value type, not the DMA object representation. The separate
// completion channel serializes the opaque session bytes first, then LE fields:
// message_count at 10, record_count at 12, first_sequence at 16, next_sequence at 24.
struct FpgaPacketCompletion {
    FpgaSession session{};
    std::uint16_t message_count{};
    std::uint32_t record_count{};
    std::uint64_t first_sequence{};
    std::uint64_t next_sequence{};
};

[[nodiscard]] inline bool valid_fpga_completion(const FpgaPacketCompletion& value) noexcept {
    return value.first_sequence != 0 && value.message_count != 0xffff &&
           value.record_count <= value.message_count &&
           value.first_sequence <= std::numeric_limits<std::uint64_t>::max() - value.message_count &&
           value.next_sequence == value.first_sequence + value.message_count;
}

// The driver must first establish completion ownership and DMA visibility for
// both the descriptor and all preceding payload records. A CPU acquire operation
// alone does not supply a missing device coherence/ordering contract. Neither
// the wire buffer nor its payload may be reused while the CPU consumes them.
// Failure leaves output unchanged, including malformed extents and sequence sums.
[[nodiscard]] inline bool decode_fpga_packet_completion(
    const void* data, std::size_t bytes, FpgaPacketCompletion& output) noexcept {
    if (data == nullptr || bytes != kFpgaCompletionBytes) return false;
    const auto* wire = static_cast<const std::uint8_t*>(data);
    FpgaPacketCompletion decoded{};
    for (std::size_t i = 0; i < decoded.session.size(); ++i) decoded.session[i] = wire[i];
    decoded.message_count = detail::read_event_le<std::uint16_t>(wire + 10);
    decoded.record_count = detail::read_event_le<std::uint32_t>(wire + 12);
    decoded.first_sequence = detail::read_event_le<std::uint64_t>(wire + 16);
    decoded.next_sequence = detail::read_event_le<std::uint64_t>(wire + 24);
    if (!valid_fpga_completion(decoded)) return false;
    output = decoded;
    return true;
}

// Single-owner continuity tracking, independent of DMA and the order book.
// Arm only after restoring the book and draining/invalidation of old DMA work.
// A session/sequence pair is not a reset generation: the enclosing driver must
// exclude stale descriptors before a checkpoint can be installed again.
class FpgaCompletionTracker {
    FpgaSession session_{};
    std::uint64_t next_{};
    bool ready_{};

public:
    void reset() noexcept { ready_ = false; }
    void arm(const FpgaSession& session, std::uint64_t next_sequence) noexcept {
        if (next_sequence == 0) {
            reset();
            return;
        }
        session_ = session;
        next_ = next_sequence;
        ready_ = true;
    }
    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] std::uint64_t next_sequence() const noexcept { return next_; }

    // Validate the entire completed batch before changing the book. observed_records
    // counts whole event records, including zero for skipped messages or heartbeats.
    [[nodiscard]] bool validate(const FpgaPacketCompletion& completion,
                                std::size_t observed_records) const noexcept {
        return ready_ && valid_fpga_completion(completion) && completion.session == session_ &&
               completion.first_sequence == next_ && observed_records == completion.record_count;
    }

    // Commit after successful record application. A failed commit disarms the
    // tracker and leaves the checkpoint unchanged; recovery requires explicit arm.
    [[nodiscard]] bool commit(const FpgaPacketCompletion& completion,
                              std::size_t applied_records) noexcept {
        if (!validate(completion, applied_records)) {
            ready_ = false;
            return false;
        }
        next_ = completion.next_sequence;
        return true;
    }
};

} // namespace nexus::hw
