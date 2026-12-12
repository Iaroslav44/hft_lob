`timescale 1ns/1ps

// Latch the complete snapshot before serialising it into one AXI frame.
// The shell supplies a new nonzero generation when it resets the stream.
module nexus_bbo_axis #(
    parameter integer LANES = 2
) (
    input wire clk, rst_n,
    input wire [63:0] generation,
    input wire s_bbo_valid, s_bbo_current,
    output wire s_bbo_ready,
    input wire [79:0] s_bbo_session,
    input wire [63:0] s_bbo_next_sequence,
    input wire [16*LANES-1:0] s_bbo_stock_locate,
    input wire [LANES-1:0] s_bbo_bid_valid, s_bbo_ask_valid,
    input wire [32*LANES-1:0] s_bbo_bid_price, s_bbo_ask_price,
    input wire [64*LANES-1:0] s_bbo_bid_qty, s_bbo_ask_qty,
    output wire [511:0] m_axis_tdata,
    output wire [63:0] m_axis_tkeep,
    output wire m_axis_tvalid, m_axis_tlast,
    input wire m_axis_tready
);
    if (LANES < 1 || LANES > 255) initial $fatal(1, "Expected 1 to 255 quote lanes");
    localparam integer COUNT_BITS = $clog2(LANES + 1);
    reg [COUNT_BITS-1:0] remaining;
    reg [63:0] ordinal;
    reg [512*LANES-1:0] records;
    wire [512*LANES-1:0] image;
    wire [79:0] session;
    for (genvar b = 0; b < 10; b = b + 1)
        assign session[8*b +: 8] = s_bbo_session[79-8*b -: 8];
    for (genvar i = 0; i < LANES; i = i + 1) begin : encode
        wire [7:0] flags = {5'b0, s_bbo_current, s_bbo_ask_valid[i], s_bbo_bid_valid[i]};
        assign image[512*i +: 512] = {
            ordinal, s_bbo_ask_valid[i] ? s_bbo_ask_qty[64*i +: 64] : 64'd0,
            s_bbo_bid_valid[i] ? s_bbo_bid_qty[64*i +: 64] : 64'd0,
            s_bbo_ask_valid[i] ? s_bbo_ask_price[32*i +: 32] : 32'd0,
            s_bbo_bid_valid[i] ? s_bbo_bid_price[32*i +: 32] : 32'd0,
            generation, s_bbo_next_sequence, 8'(LANES), 8'(i),
            s_bbo_stock_locate[16*i +: 16], flags, 8'd1, session
        };
    end
    assign m_axis_tdata = records[511:0];
    assign m_axis_tkeep = '1;
    assign m_axis_tvalid = remaining != 0;
    assign m_axis_tlast = remaining == 1;
    assign s_bbo_ready = rst_n && generation != 0 && ordinal != 0 &&
                         (!m_axis_tvalid || (m_axis_tlast && m_axis_tready));
    wire accept = s_bbo_valid && s_bbo_ready;
    wire send_beat = m_axis_tvalid && m_axis_tready;

    always @(posedge clk) begin
        if (accept) records <= image;
        else if (send_beat && !m_axis_tlast) records <= records >> 512;
    end
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            remaining <= 0;
            ordinal <= 1;
        end else if (accept) begin
            remaining <= COUNT_BITS'(LANES);
            ordinal <= ordinal + 1'b1;
        end else if (send_beat) remaining <= remaining - 1'b1;
    end
endmodule
