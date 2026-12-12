`timescale 1ns/1ps

// Single clock domain from validated A/B Mold payloads through book retirement.
module nexus_ab_book_top #(
    parameter integer MAX_PACKET_BYTES = 2048,
    parameter integer GAP_WAIT_CYCLES = 256,
    parameter bit TRUST_ABORT_HEADER = 0,
    parameter integer ORDER_BITS = 8,
    parameter integer PRICE_BITS = 8,
    parameter bit SPARSE = 0
) (
    input  wire clk, rst_n,
    input  wire [127:0] s_axis_tdata,
    input  wire [15:0] s_axis_tkeep,
    input  wire [1:0] s_axis_tvalid, s_axis_tlast, s_axis_tuser,
    output wire [1:0] s_axis_tready,

    input  wire cfg_valid, cfg_empty_baseline,
    output wire cfg_ready,
    input  wire [79:0] cfg_session,
    input  wire [63:0] cfg_next_sequence,
    input  wire [15:0] cfg_stock_locate,
    input  wire [31:0] cfg_price_base,

    output reg  m_bbo_valid,
    input  wire m_bbo_ready,
    output wire [79:0] m_bbo_session,
    output wire [63:0] m_bbo_next_sequence,
    output wire [15:0] m_bbo_stock_locate,
    output reg  m_bbo_bid_valid, m_bbo_ask_valid,
    output reg  [31:0] m_bbo_bid_price, m_bbo_ask_price,
    output reg  [63:0] m_bbo_bid_qty, m_bbo_ask_qty,
    output wire m_bbo_current,

    output wire recovery_needed, waiting_for_copy, caught_up, idle,
    output wire [3:0] book_fault, fault_code,
    output wire [63:0] fault_sequence,
    output reg  [63:0] next_sequence
);
    wire [319:0] record;
    wire record_valid, record_ready, completion_valid, completion_ready;
    wire [79:0] completion_session;
    wire [63:0] record_sequence, completion_next, ingress_fault_sequence;
    wire ingress_cfg_ready, ingress_recovery, ingress_caught_up, ingress_idle;
    wire book_idle, bid_valid, ask_valid;
    wire [31:0] bid_price, ask_price;
    wire [63:0] bid_qty, ask_qty;
    reg [15:0] stock_locate;
    reg [63:0] applying_sequence;

    wire cfg_permitted = book_idle && !m_bbo_valid;
    assign cfg_ready = ingress_cfg_ready && cfg_permitted;
    wire configure = cfg_ready && cfg_valid;
    assign idle = ingress_idle && cfg_permitted;
    assign m_bbo_stock_locate = stock_locate;
    assign m_bbo_session = completion_session;
    assign m_bbo_next_sequence = next_sequence;

    nexus_ab_mold_ingress #(
        .MAX_PACKET_BYTES(MAX_PACKET_BYTES), .GAP_WAIT_CYCLES(GAP_WAIT_CYCLES),
        .TRUST_ABORT_HEADER(TRUST_ABORT_HEADER), .EVENT_VERSION(2), .PARALLEL_RECORD(1)
    ) ingress (
        .clk(clk), .rst_n(rst_n), .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid), .s_axis_tlast(s_axis_tlast), .s_axis_tuser(s_axis_tuser),
        .s_axis_tready(s_axis_tready), .cfg_valid(cfg_valid && cfg_permitted),
        .cfg_ready(ingress_cfg_ready), .cfg_session(cfg_session),
        .cfg_next_sequence(cfg_empty_baseline ? cfg_next_sequence : 64'd0),
        .m_axis_tdata(record), .m_axis_tkeep(), .m_axis_tvalid(record_valid),
        .m_axis_tlast(), .m_axis_tready(record_ready), .m_order_session(),
        .m_order_sequence(record_sequence), .m_order_packet_last(),
        .m_completion_valid(completion_valid), .m_completion_ready(completion_ready),
        .m_completion_session(completion_session), .m_completion_next_sequence(completion_next),
        .m_completion_first_sequence(), .m_completion_message_count(), .m_completion_record_count(),
        .recovery_needed(ingress_recovery), .waiting_for_copy(waiting_for_copy),
        .caught_up(ingress_caught_up), .idle(ingress_idle), .fault_code(fault_code),
        .fault_sequence(ingress_fault_sequence), .next_sequence()
    );

    nexus_itch_book #(.ORDER_BITS(ORDER_BITS), .PRICE_BITS(PRICE_BITS), .SPARSE(SPARSE)) book (
        .clk(clk), .rst_n(rst_n), .clear(configure),
        .cfg_locate(cfg_stock_locate), .cfg_base_price(cfg_price_base),
        .s_record(record), .s_valid(record_valid), .s_ready(record_ready),
        .idle(book_idle), .fault(book_fault), .bid_valid(bid_valid), .ask_valid(ask_valid),
        .bid_price(bid_price), .ask_price(ask_price), .bid_qty(bid_qty), .ask_qty(ask_qty)
    );

    // A semantic failure can follow good events in the same packet. Drain the
    // ingress for reconfiguration, but preserve the last committed book cursor.
    assign recovery_needed = ingress_recovery || book_fault != 0;
    assign caught_up = ingress_caught_up && book_fault == 0;
    assign fault_sequence = book_fault != 0 ? applying_sequence : ingress_fault_sequence;
    assign completion_ready = book_idle && (recovery_needed || !m_bbo_valid || m_bbo_ready);
    wire commit_packet = completion_valid && completion_ready && !recovery_needed;

    // The snapshot is a historical prefix. Its live qualification can change
    // while a stalled consumer holds that prefix across a new gap or fault.
    assign m_bbo_current = m_bbo_valid && caught_up;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            stock_locate <= 0;
            applying_sequence <= 0;
            next_sequence <= 0;
            m_bbo_valid <= 0;
            m_bbo_bid_valid <= 0;
            m_bbo_ask_valid <= 0;
            m_bbo_bid_price <= 0;
            m_bbo_ask_price <= 0;
            m_bbo_bid_qty <= 0;
            m_bbo_ask_qty <= 0;
        end else if (configure) begin
            stock_locate <= cfg_stock_locate;
            applying_sequence <= 0;
            next_sequence <= cfg_empty_baseline ? cfg_next_sequence : 64'd0;
        end else begin
            if (record_valid && record_ready && book_fault == 0)
                applying_sequence <= record_sequence;
            if (commit_packet) begin
                next_sequence <= completion_next;
                m_bbo_valid <= 1;
                m_bbo_bid_valid <= bid_valid;
                m_bbo_ask_valid <= ask_valid;
                m_bbo_bid_price <= bid_price;
                m_bbo_ask_price <= ask_price;
                m_bbo_bid_qty <= bid_qty;
                m_bbo_ask_qty <= ask_qty;
            end else if (m_bbo_ready)
                m_bbo_valid <= 0;
        end
    end
endmodule
