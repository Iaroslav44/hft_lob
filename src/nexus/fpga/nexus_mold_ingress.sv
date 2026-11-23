`timescale 1ns/1ps

// Integration boundary: one complete, integrity-checked UDP payload per frame.
// MAC/IP/UDP checks, clock crossing and lossless input buffering belong to the
// enclosing NIC. All streams here share clk and support ready/valid backpressure.
module nexus_mold_ingress_with_completion #(
    parameter integer MAX_PACKET_BYTES = 2048
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [63:0] s_axis_tdata,
    input  wire [7:0]  s_axis_tkeep,
    input  wire        s_axis_tvalid,
    input  wire        s_axis_tlast,
    input  wire        s_axis_tuser,
    output wire        s_axis_tready,

    input  wire        cfg_valid,
    output wire        cfg_ready,
    input  wire [79:0] cfg_session,
    input  wire [63:0] cfg_next_sequence,

    output wire [63:0] m_axis_tdata,
    output wire [7:0]  m_axis_tkeep,
    output wire        m_axis_tvalid,
    output wire        m_axis_tlast,
    input  wire        m_axis_tready,
    output wire [79:0] m_order_session,
    output wire [63:0] m_order_sequence,
    output wire        m_order_packet_last,

    // A packet retires only after all its order records have been accepted.
    // The enclosing DMA engine publishes this descriptor after payload writes.
    output wire        m_completion_valid,
    input  wire        m_completion_ready,
    output reg  [79:0] m_completion_session,
    output reg  [63:0] m_completion_first_sequence,
    output reg  [63:0] m_completion_next_sequence,
    output reg  [15:0] m_completion_message_count,
    output reg  [31:0] m_completion_record_count,

    output wire        recovery_needed,
    output wire [3:0]  fault_code,
    output wire [63:0] fault_sequence,
    output wire [63:0] expected_sequence,
    output wire        duplicate_pulse,
    output wire        accepted_pulse,
    output wire        decoder_reject,
    output wire        idle
);
    wire buffer_idle, decoder_idle, buffer_ready;
    wire packet_valid, packet_ready, packet_accept;
    wire [79:0] packet_session;
    wire [63:0] packet_sequence;
    wire [15:0] packet_count, packet_bytes;
    wire [3:0] packet_error;
    wire [63:0] message_data, message_sequence;
    wire [7:0] message_keep;
    wire message_valid, message_last, message_ready, message_packet_last;
    wire [79:0] message_session;
    wire [15:0] message_length;
    wire configure = cfg_valid && cfg_ready;

    reg completion_pending;
    reg completion_failed;
    wire gate_recovery_needed;
    wire [3:0] gate_fault_code;
    wire [63:0] gate_fault_sequence;
    wire accept_input = !configure && !completion_pending;
    localparam [3:0] FAULT_DECODER = 4'd8;

    assign recovery_needed = gate_recovery_needed || completion_failed;
    assign fault_code = completion_failed ? FAULT_DECODER : gate_fault_code;
    assign fault_sequence = completion_failed ? m_completion_first_sequence : gate_fault_sequence;

    // A held completion owns the packet slot. Neither a following packet nor a
    // new checkpoint may overtake its records or reuse its sequence metadata.
    assign idle = buffer_idle && decoder_idle && !completion_pending;
    assign s_axis_tready = buffer_ready && accept_input;
    assign m_completion_valid = rst_n && completion_pending && !completion_failed && !decoder_reject &&
                                buffer_idle && decoder_idle;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            completion_pending <= 1'b0;
            completion_failed <= 1'b0;
            m_completion_session <= 0;
            m_completion_first_sequence <= 0;
            m_completion_next_sequence <= 0;
            m_completion_message_count <= 0;
            m_completion_record_count <= 0;
        end else begin
            if (packet_valid && packet_ready && packet_accept) begin
                completion_pending <= 1'b1;
                completion_failed <= 1'b0;
                m_completion_session <= packet_session;
                m_completion_first_sequence <= packet_sequence;
                m_completion_next_sequence <= packet_sequence + {48'd0, packet_count};
                m_completion_message_count <= packet_count;
                m_completion_record_count <= 0;
            end
            if (m_axis_tvalid && m_axis_tready && m_axis_tlast)
                m_completion_record_count <= m_completion_record_count + 32'd1;
            // The packet validator makes this unreachable for legal input. A
            // violated internal contract must not publish a successful commit;
            // keep the fault visible to the driver until coordinated reset.
            if (completion_pending && decoder_reject)
                completion_failed <= 1'b1;
            if (m_completion_valid && m_completion_ready)
                completion_pending <= 1'b0;
        end
    end

    moldudp64_packet_buffer #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES)) packet_buffer (
        .clk(clk), .rst_n(rst_n), .idle(buffer_idle),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid && accept_input), .s_axis_tlast(s_axis_tlast),
        .s_axis_tuser(s_axis_tuser),
        .s_axis_tready(buffer_ready),
        .packet_valid(packet_valid), .packet_ready(packet_ready),
        .packet_accept(packet_accept), .packet_session(packet_session),
        .packet_sequence(packet_sequence), .packet_count(packet_count),
        .packet_bytes(packet_bytes), .packet_error(packet_error),
        .m_axis_tdata(message_data), .m_axis_tkeep(message_keep),
        .m_axis_tvalid(message_valid), .m_axis_tlast(message_last),
        .m_axis_tready(message_ready), .m_msg_session(message_session),
        .m_msg_sequence(message_sequence), .m_msg_length(message_length),
        .m_msg_packet_last(message_packet_last)
    );

    mold_session_gate session_gate (
        .clk(clk), .rst_n(rst_n), .quiescent(idle),
        .cfg_valid(cfg_valid), .cfg_ready(cfg_ready),
        .cfg_session(cfg_session), .cfg_next_sequence(cfg_next_sequence),
        .packet_valid(packet_valid), .packet_ready(packet_ready),
        .packet_accept(packet_accept), .packet_session(packet_session),
        .packet_sequence(packet_sequence), .packet_count(packet_count),
        .packet_error(packet_error), .recovery_needed(gate_recovery_needed),
        .fault_code(gate_fault_code), .fault_sequence(gate_fault_sequence),
        .expected_sequence(expected_sequence), .duplicate_pulse(duplicate_pulse),
        .accepted_pulse(accepted_pulse)
    );

    itch_a_normalizer normalizer (
        .clk(clk), .rst_n(rst_n), .idle(decoder_idle),
        .s_axis_tdata(message_data), .s_axis_tkeep(message_keep),
        .s_axis_tvalid(message_valid), .s_axis_tlast(message_last),
        .s_axis_tready(message_ready), .s_msg_session(message_session),
        .s_msg_sequence(message_sequence), .s_msg_length(message_length),
        .s_msg_packet_last(message_packet_last),
        .m_axis_tdata(m_axis_tdata), .m_axis_tkeep(m_axis_tkeep),
        .m_axis_tvalid(m_axis_tvalid), .m_axis_tlast(m_axis_tlast),
        .m_axis_tready(m_axis_tready), .m_order_session(m_order_session),
        .m_order_sequence(m_order_sequence),
        .m_order_packet_last(m_order_packet_last), .reject_valid(decoder_reject)
    );
endmodule

// Original stream-only interface, including positional port order. Existing
// enclosing NICs deliberately discard packet completions by draining them here.
// Select nexus_mold_ingress_with_completion for host checkpoint publication.
module nexus_mold_ingress #(
    parameter integer MAX_PACKET_BYTES = 2048
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [63:0] s_axis_tdata,
    input  wire [7:0]  s_axis_tkeep,
    input  wire        s_axis_tvalid,
    input  wire        s_axis_tlast,
    input  wire        s_axis_tuser,
    output wire        s_axis_tready,
    input  wire        cfg_valid,
    output wire        cfg_ready,
    input  wire [79:0] cfg_session,
    input  wire [63:0] cfg_next_sequence,
    output wire [63:0] m_axis_tdata,
    output wire [7:0]  m_axis_tkeep,
    output wire        m_axis_tvalid,
    output wire        m_axis_tlast,
    input  wire        m_axis_tready,
    output wire [79:0] m_order_session,
    output wire [63:0] m_order_sequence,
    output wire        m_order_packet_last,
    output wire        recovery_needed,
    output wire [3:0]  fault_code,
    output wire [63:0] fault_sequence,
    output wire [63:0] expected_sequence,
    output wire        duplicate_pulse,
    output wire        accepted_pulse,
    output wire        decoder_reject,
    output wire        idle
);
    nexus_mold_ingress_with_completion #(.MAX_PACKET_BYTES(MAX_PACKET_BYTES)) ingress (
        .clk(clk), .rst_n(rst_n),
        .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid), .s_axis_tlast(s_axis_tlast), .s_axis_tuser(s_axis_tuser),
        .s_axis_tready(s_axis_tready),
        .cfg_valid(cfg_valid), .cfg_ready(cfg_ready),
        .cfg_session(cfg_session), .cfg_next_sequence(cfg_next_sequence),
        .m_axis_tdata(m_axis_tdata), .m_axis_tkeep(m_axis_tkeep),
        .m_axis_tvalid(m_axis_tvalid), .m_axis_tlast(m_axis_tlast), .m_axis_tready(m_axis_tready),
        .m_order_session(m_order_session), .m_order_sequence(m_order_sequence),
        .m_order_packet_last(m_order_packet_last),
        .m_completion_valid(), .m_completion_ready(1'b1), .m_completion_session(),
        .m_completion_first_sequence(), .m_completion_next_sequence(),
        .m_completion_message_count(), .m_completion_record_count(),
        .recovery_needed(recovery_needed), .fault_code(fault_code), .fault_sequence(fault_sequence),
        .expected_sequence(expected_sequence), .duplicate_pulse(duplicate_pulse),
        .accepted_pulse(accepted_pulse), .decoder_reject(decoder_reject), .idle(idle)
    );
endmodule
