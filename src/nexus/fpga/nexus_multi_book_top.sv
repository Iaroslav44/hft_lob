`timescale 1ns/1ps

// One channel cursor and packet fence across independently busy ITCH books.
// Lane zero occupies the least significant slice of each packed port.
module nexus_multi_book_top #(
    parameter integer MAX_PACKET_BYTES = 2048,
    parameter integer GAP_WAIT_CYCLES = 256,
    parameter bit TRUST_ABORT_HEADER = 0,
    parameter integer LANES = 2,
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
    input  wire [16*LANES-1:0] cfg_stock_locate,
    input  wire [32*LANES-1:0] cfg_price_base,

    output reg  m_bbo_valid,
    input  wire m_bbo_ready,
    output wire [79:0] m_bbo_session,
    output wire [63:0] m_bbo_next_sequence,
    output reg  [16*LANES-1:0] m_bbo_stock_locate,
    output reg  [LANES-1:0] m_bbo_bid_valid, m_bbo_ask_valid,
    output reg  [32*LANES-1:0] m_bbo_bid_price, m_bbo_ask_price,
    output reg  [64*LANES-1:0] m_bbo_bid_qty, m_bbo_ask_qty,
    output wire m_bbo_current,

    output wire recovery_needed, waiting_for_copy, caught_up, idle,
    output reg  [3:0] book_fault,
    output wire [3:0] fault_code,
    output reg  [(LANES > 1 ? $clog2(LANES) : 1)-1:0] fault_lane,
    output reg  [63:0] fault_sequence, next_sequence
);
    localparam integer LANE_BITS = LANES > 1 ? $clog2(LANES) : 1;
    if (LANES < 1) initial $fatal(1, "At least one book lane is required");

    wire [LANES-1:0] repeated;
    assign repeated[0] = 1'b0;
    for (genvar i = 1; i < LANES; i = i + 1) begin : check_locates
        wire [i-1:0] equal;
        for (genvar j = 0; j < i; j = j + 1)
            assign equal[j] = cfg_stock_locate[16*i +: 16] == cfg_stock_locate[16*j +: 16];
        assign repeated[i] = |equal;
    end
    wire duplicate = |repeated;

    wire [319:0] record;
    wire record_valid, record_ready, completion_valid, completion_ready;
    wire [63:0] record_sequence, completion_next, ingress_fault_sequence;
    wire ingress_cfg_ready, ingress_recovery, ingress_caught_up, ingress_idle;
    wire [LANES-1:0] book_idle, book_ready, selected, bid_valid, ask_valid;
    wire [32*LANES-1:0] bid_price, ask_price;
    wire [64*LANES-1:0] bid_qty, ask_qty;
    wire [4*LANES-1:0] faults;
    reg [63:0] applying_sequence [0:LANES-1];
    wire all_idle = &book_idle;
    wire cfg_permitted = all_idle && !m_bbo_valid;
    wire [63:0] baseline = cfg_empty_baseline && !duplicate ? cfg_next_sequence : 64'd0;
    assign cfg_ready = ingress_cfg_ready && cfg_permitted;
    wire configure = cfg_ready && cfg_valid;
    assign idle = ingress_idle && cfg_permitted;
    assign m_bbo_next_sequence = next_sequence;

    nexus_ab_mold_ingress #(
        .MAX_PACKET_BYTES(MAX_PACKET_BYTES), .GAP_WAIT_CYCLES(GAP_WAIT_CYCLES),
        .TRUST_ABORT_HEADER(TRUST_ABORT_HEADER), .EVENT_VERSION(2), .PARALLEL_RECORD(1)
    ) ingress (
        .clk(clk), .rst_n(rst_n), .s_axis_tdata(s_axis_tdata), .s_axis_tkeep(s_axis_tkeep),
        .s_axis_tvalid(s_axis_tvalid), .s_axis_tlast(s_axis_tlast), .s_axis_tuser(s_axis_tuser),
        .s_axis_tready(s_axis_tready), .cfg_valid(cfg_valid && cfg_permitted),
        .cfg_ready(ingress_cfg_ready), .cfg_session(cfg_session), .cfg_next_sequence(baseline),
        .m_axis_tdata(record), .m_axis_tkeep(), .m_axis_tvalid(record_valid),
        .m_axis_tlast(), .m_axis_tready(record_ready), .m_order_session(),
        .m_order_sequence(record_sequence), .m_order_packet_last(),
        .m_completion_valid(completion_valid), .m_completion_ready(completion_ready),
        .m_completion_session(m_bbo_session), .m_completion_next_sequence(completion_next),
        .m_completion_first_sequence(), .m_completion_message_count(), .m_completion_record_count(),
        .recovery_needed(ingress_recovery), .waiting_for_copy(waiting_for_copy),
        .caught_up(ingress_caught_up), .idle(ingress_idle), .fault_code(fault_code),
        .fault_sequence(ingress_fault_sequence), .next_sequence()
    );

    // Unique configured locates give one-hot-or-zero selection. Unsubscribed
    // records pass without waiting for unrelated outstanding RAM operations.
    assign recovery_needed = ingress_recovery || (|faults);
    assign record_ready = recovery_needed || (&(~selected | book_ready));
    for (genvar lane = 0; lane < LANES; lane = lane + 1) begin : books
        assign selected[lane] = record[271:256] == m_bbo_stock_locate[16*lane +: 16];
        wire send_record = record_valid && selected[lane] && !recovery_needed;
        always @(posedge clk) begin
            if (configure) applying_sequence[lane] <= 0;
            else if (send_record && book_ready[lane]) applying_sequence[lane] <= record_sequence;
        end
        nexus_itch_book #(.ORDER_BITS(ORDER_BITS), .PRICE_BITS(PRICE_BITS), .SPARSE(SPARSE)) book (
            .clk(clk), .rst_n(rst_n), .clear(configure),
            .cfg_locate(cfg_stock_locate[16*lane +: 16]), .cfg_base_price(cfg_price_base[32*lane +: 32]),
            .s_record(record), .s_valid(send_record), .s_ready(book_ready[lane]),
            .idle(book_idle[lane]), .fault(faults[4*lane +: 4]),
            .bid_valid(bid_valid[lane]), .ask_valid(ask_valid[lane]),
            .bid_price(bid_price[32*lane +: 32]), .ask_price(ask_price[32*lane +: 32]),
            .bid_qty(bid_qty[64*lane +: 64]), .ask_qty(ask_qty[64*lane +: 64])
        );
    end

    // Stop publication on the first fault. Report the earliest failing
    // sequence once every in-flight lane has finished, regardless of latency.
    always @* begin
        book_fault = 0;
        fault_lane = 0;
        fault_sequence = ingress_fault_sequence;
        for (integer i = 0; i < LANES; i = i + 1)
            if (all_idle && faults[4*i +: 4] != 0 &&
                (book_fault == 0 || applying_sequence[i] < fault_sequence)) begin
                book_fault = faults[4*i +: 4];
                fault_lane = LANE_BITS'(i);
                fault_sequence = applying_sequence[i];
            end
    end

    assign caught_up = ingress_caught_up && !(|faults);
    assign m_bbo_current = m_bbo_valid && caught_up;
    assign completion_ready = all_idle && (recovery_needed || !m_bbo_valid || m_bbo_ready);
    wire commit_packet = completion_valid && completion_ready && !recovery_needed;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            next_sequence <= 0;
            m_bbo_valid <= 0;
            m_bbo_stock_locate <= 0;
            m_bbo_bid_valid <= 0;
            m_bbo_ask_valid <= 0;
            m_bbo_bid_price <= 0;
            m_bbo_ask_price <= 0;
            m_bbo_bid_qty <= 0;
            m_bbo_ask_qty <= 0;
        end else if (configure) begin
            next_sequence <= baseline;
            m_bbo_stock_locate <= cfg_stock_locate;
        end else if (commit_packet) begin
            next_sequence <= completion_next;
            m_bbo_valid <= 1;
            m_bbo_bid_valid <= bid_valid;
            m_bbo_ask_valid <= ask_valid;
            m_bbo_bid_price <= bid_price;
            m_bbo_ask_price <= ask_price;
            m_bbo_bid_qty <= bid_qty;
            m_bbo_ask_qty <= ask_qty;
        end else if (m_bbo_ready) m_bbo_valid <= 0;
    end
endmodule
