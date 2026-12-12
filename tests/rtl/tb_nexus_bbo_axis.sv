`timescale 1ns/1ps

module tb_nexus_bbo_axis;
    reg clk = 0, rst_n = 0;
    always #5 clk = !clk;
    reg valid = 0, current = 1, ready = 0;
    wire accept_ready, beat_valid, last;
    wire [511:0] beat;
    wire [63:0] keep;
    reg [511:0] held;

    nexus_bbo_axis #(.LANES(2)) dut (
        .clk(clk), .rst_n(rst_n), .generation(64'd3),
        .s_bbo_valid(valid), .s_bbo_current(current), .s_bbo_ready(accept_ready),
        .s_bbo_session("SESSION001"), .s_bbo_next_sequence(64'd25),
        .s_bbo_stock_locate({16'd9, 16'd7}),
        .s_bbo_bid_valid(2'b01), .s_bbo_ask_valid(2'b10),
        .s_bbo_bid_price({32'd1, 32'd0}), .s_bbo_ask_price({32'd99, 32'd1}),
        .s_bbo_bid_qty({64'd1, 64'd11}), .s_bbo_ask_qty({64'h100000000, 64'd1}),
        .m_axis_tdata(beat), .m_axis_tkeep(keep), .m_axis_tvalid(beat_valid),
        .m_axis_tlast(last), .m_axis_tready(ready)
    );

    initial begin
        repeat (2) @(negedge clk);
        rst_n = 1;
        valid = 1;
        @(negedge clk);
        current = 0;
        if ({beat_valid, last, accept_ready} !== 3'b100 || keep !== {64{1'b1}} ||
            beat !== {64'd1, 64'd0, 64'd11, 32'd0, 32'd0, 64'd3, 64'd25,
                      8'd2, 8'd0, 16'd7, 8'd5, 8'd1, "100NOISSES"})
            $fatal(1, "First quote lane encoding");
        held = beat;
        repeat (3) begin
            @(negedge clk);
            if (beat !== held || accept_ready) $fatal(1, "Stalled lane changed");
        end
        ready = 1;
        @(negedge clk);
        if ({beat_valid, last, accept_ready} !== 3'b111 ||
            beat !== {64'd1, 64'h100000000, 64'd0, 32'd99, 32'd0, 64'd3, 64'd25,
                      8'd2, 8'd1, 16'd9, 8'd6, 8'd1, "100NOISSES"})
            $fatal(1, "Last quote lane encoding");
        @(negedge clk);
        valid = 0;
        if (!beat_valid || last || beat[511:448] !== 64'd2 || beat[95:88] !== 8'd1)
            $fatal(1, "Next image lost at frame boundary");
        repeat (2) @(negedge clk);
        if (beat_valid) $fatal(1, "Unexpected extra beat");
        $display("RTL_TEST_PASS: tb_nexus_bbo_axis");
        $finish;
    end
endmodule
