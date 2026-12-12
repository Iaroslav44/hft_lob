#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "nexus/hw/fpga_bbo.h"
#include "nexus/hw/xdma_bridge.h"

namespace nexus::hls {
extern "C" void hls4ml_predictor(const float input_features[16],
                                 float output_predictions[2]);
}

namespace {

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "%s:%d: check failed: %s\n",                    \
                         __FILE__, __LINE__, #condition);                        \
            std::abort();                                                       \
        }                                                                       \
    } while (false)

// Descriptor ownership cannot be duplicated: destruction of a copied bridge
// used to close the original's descriptors, potentially closing reused FDs too.
static_assert(!std::is_copy_constructible_v<nexus::hw::XdmaBridge>);
static_assert(!std::is_copy_assignable_v<nexus::hw::XdmaBridge>);

void test_reference_kernel() {
    std::array<float, 16> inputs{};
    std::array<float, 4> outputs{17.0F, 0.0F, 0.0F, 19.0F};
    inputs[7] = 1.0F;
    const auto original = inputs;
    nexus::hls::hls4ml_predictor(inputs.data(), outputs.data() + 1);
    CHECK(inputs == original);
    CHECK(outputs[0] == 17.0F && outputs[3] == 19.0F);
    CHECK(outputs[1] == 0.1F && outputs[2] == -0.1F);

    for (std::size_t i = 0; i < inputs.size(); ++i)
        inputs[i] = (i & 1) == 0 ? 1.0F : -1.0F;
    nexus::hls::hls4ml_predictor(inputs.data(), outputs.data() + 1);
    CHECK(outputs[1] == 0.0F && outputs[2] == 0.0F);
}

void test_bbo_image() {
    using namespace nexus::hw;
    constexpr FpgaSession session{'S','E','S','S','I','O','N','0','0','1'};
    constexpr std::array<std::uint16_t, 2> locates{7, 9};
    std::array<std::uint8_t, kFpgaBboBytes * 2> wire{};
    for (std::size_t lane = 0; lane < locates.size(); ++lane) {
        auto* p = wire.data() + lane * kFpgaBboBytes;
        std::memcpy(p, session.data(), session.size());
        p[10] = 1;
        p[11] = lane ? 6 : 5;
        p[12] = locates[lane];
        p[14] = lane;
        p[15] = 2;
        p[16] = 25;
        p[24] = 3;
        p[56] = 1;
    }
    wire[40] = 11;
    wire[64 + 36] = 99;
    wire[64 + 52] = 1;
    FpgaBboImage<2> image;
    CHECK(decode_fpga_bbo(wire, session, locates, 3, 1, 24, image));
    CHECK(image.next_sequence == 25 && image.current_at_capture);
    CHECK(image.quotes[0].bid_price == 0 && image.quotes[0].bid_qty == 11);
    CHECK(image.quotes[1].ask_price == 99 && image.quotes[1].ask_qty == (1ULL << 32));
    CHECK(!decode_fpga_bbo(std::span(wire).first<64>(), session, locates, 3, 1, 24, image));
    CHECK(!decode_fpga_bbo(wire, session, locates, 3, 1, 26, image));
    wire[40] = 7;
    for (const auto field : {0, 10, 11, 12, 14, 15, 16, 24, 32, 40, 56}) {
        wire[64 + field] ^= 8;
        CHECK(!decode_fpga_bbo(wire, session, locates, 3, 1, 24, image));
        CHECK(image.quotes[0].bid_qty == 11);
        wire[64 + field] ^= 8;
    }
}

void test_descriptor_owner() {
    // Host-only descriptor smoke; /dev/null supplies no XDMA or DMA semantics.
    nexus::hw::XdmaBridge bridge("/dev/null", "/dev/null");
    char byte{};
    CHECK(bridge.read_fpga(0, &byte, 1) == 0);
    CHECK(bridge.write_fpga(0, &byte, 1) == 1);
    errno = 0;
    CHECK(bridge.read_fpga(0, nullptr, 1) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(bridge.write_fpga(0, nullptr, 1) == -1 && errno == EINVAL);

    nexus::hw::XdmaBridge missing("", "");
    errno = 0;
    CHECK(missing.read_fpga(0, &byte, 1) == -1 && errno == EBADF);
    errno = 0;
    CHECK(missing.write_fpga(0, &byte, 1) == -1 && errno == EBADF);
}

}  // namespace

int main() {
    test_reference_kernel();
    test_descriptor_owner();
    test_bbo_image();
    std::puts("FPGA host reference tests passed; no board or DMA transaction exercised");
}
