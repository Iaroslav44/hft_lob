#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <limits>

#include "nexus/hw/fpga_completion.h"

namespace {
#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
    std::abort(); } } while (false)
using namespace nexus::hw;

void put_le(std::uint8_t* output, std::uint64_t value, std::size_t bytes) {
    for (std::size_t i = 0; i < bytes; ++i) output[i] = static_cast<std::uint8_t>(value >> (i * 8));
}

void test_wire_decoder() {
    std::array<std::uint8_t, 34> storage{};
    auto* wire = storage.data() + 1; // DMA records need not have C++ object alignment.
    const FpgaSession session{0, 0xff, 2, 3, 4, 5, 6, 7, 8, 9};
    for (std::size_t i = 0; i < session.size(); ++i) wire[i] = session[i];
    put_le(wire + 10, 0x1234, 2);
    put_le(wire + 12, 0x102, 4);
    put_le(wire + 16, 0x1020304050607080ULL, 8);
    put_le(wire + 24, 0x10203040506082b4ULL, 8);
    FpgaPacketCompletion decoded{};
    CHECK(decode_fpga_packet_completion(wire, 32, decoded));
    CHECK(decoded.session == session);
    CHECK(decoded.message_count == 0x1234 && decoded.record_count == 0x102);
    CHECK(decoded.first_sequence == 0x1020304050607080ULL);
    CHECK(decoded.next_sequence == 0x10203040506082b4ULL);
    const auto original = decoded;
    const auto unchanged = [&] {
        CHECK(decoded.session == original.session);
        CHECK(decoded.message_count == original.message_count && decoded.record_count == original.record_count);
        CHECK(decoded.first_sequence == original.first_sequence && decoded.next_sequence == original.next_sequence);
    };
    for (std::size_t length : {std::size_t{0}, std::size_t{31}, std::size_t{33},
                               std::numeric_limits<std::size_t>::max()}) {
        CHECK(!decode_fpga_packet_completion(wire, length, decoded));
        unchanged();
    }
    CHECK(!decode_fpga_packet_completion(nullptr, 32, decoded));
    unchanged();
    put_le(wire + 12, 0x1235, 4);
    CHECK(!decode_fpga_packet_completion(wire, 32, decoded));
    unchanged();
    put_le(wire + 12, 0, 4);
    put_le(wire + 10, 0xffff, 2); // End-of-session is a fault, never a completion.
    CHECK(!decode_fpga_packet_completion(wire, 32, decoded));
    unchanged();
    put_le(wire + 10, 1, 2);
    put_le(wire + 16, std::numeric_limits<std::uint64_t>::max(), 8);
    put_le(wire + 24, 0, 8);
    CHECK(!decode_fpga_packet_completion(wire, 32, decoded));
    unchanged();
    put_le(wire + 10, 0, 2);
    put_le(wire + 24, std::numeric_limits<std::uint64_t>::max(), 8);
    CHECK(decode_fpga_packet_completion(wire, 32, decoded));
    CHECK(decoded.message_count == 0 && decoded.record_count == 0);
    put_le(wire + 12, 1, 4);
    CHECK(!decode_fpga_packet_completion(wire, 32, decoded));
    put_le(wire + 12, 0, 4);
    put_le(wire + 16, 0, 8);
    put_le(wire + 24, 0, 8);
    CHECK(!decode_fpga_packet_completion(wire, 32, decoded));
    put_le(wire + 10, 1, 2);
    put_le(wire + 24, 1, 8);
    CHECK(!decode_fpga_packet_completion(wire, 32, decoded));
}

void test_continuity_and_retirement() {
    const FpgaSession session{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    FpgaCompletionTracker tracker;
    FpgaPacketCompletion packet{session, 4, 2, 100, 104};
    CHECK(!tracker.validate(packet, 2));
    tracker.arm(session, 100);
    CHECK(tracker.ready() && tracker.next_sequence() == 100);
    // Admission is insufficient. One of two completed records is not a batch.
    CHECK(!tracker.validate(packet, 1));
    CHECK(tracker.next_sequence() == 100);
    CHECK(tracker.validate(packet, 2));
    CHECK(tracker.commit(packet, 2));
    CHECK(tracker.next_sequence() == 104);
    FpgaPacketCompletion administrative{session, 3, 0, 104, 107};
    CHECK(tracker.commit(administrative, 0));
    FpgaPacketCompletion heartbeat{session, 0, 0, 107, 107};
    CHECK(tracker.commit(heartbeat, 0));
    CHECK(tracker.next_sequence() == 107);
    tracker.arm(session, 0);
    CHECK(!tracker.ready() && tracker.next_sequence() == 107);
    tracker.arm(session, 107);
    CHECK(!tracker.commit(packet, 2)); // A replayed descriptor is not silently applied twice.
    CHECK(!tracker.ready() && tracker.next_sequence() == 107);
    CHECK(!tracker.commit(heartbeat, 0));
    tracker.arm(session, 100);
    auto wrong_session = packet;
    wrong_session.session[0] ^= 0x80;
    CHECK(!tracker.commit(wrong_session, 2));
    CHECK(!tracker.ready() && tracker.next_sequence() == 100);
    tracker.arm(session, 99);
    CHECK(!tracker.commit(packet, 2)); // Gap.
    CHECK(tracker.next_sequence() == 99);
    tracker.arm(session, 101);
    CHECK(!tracker.commit(packet, 2)); // Partial overlap.
    tracker.arm(session, 100);
    auto invalid = packet;
    invalid.next_sequence = 103;
    CHECK(!tracker.validate(invalid, 2)); // Directly constructed values are checked too.
    CHECK(!tracker.commit(packet, 1)); // Failed application must not advance recovery.
    CHECK(!tracker.ready() && tracker.next_sequence() == 100);
    tracker.arm(session, 100);
    tracker.reset();
    CHECK(!tracker.ready() && !tracker.validate(packet, 2));
    tracker.arm(session, std::numeric_limits<std::uint64_t>::max());
    heartbeat.first_sequence = heartbeat.next_sequence = std::numeric_limits<std::uint64_t>::max();
    CHECK(tracker.commit(heartbeat, 0));
}
} // namespace

int main() {
    test_wire_decoder();
    test_continuity_and_retirement();
    std::puts("FPGA completion ABI and continuity tests passed");
}
