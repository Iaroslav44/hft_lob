`timescale 1ns/1ps

module tb_nexus_multi_book_top;
    reg clk = 0, rst_n = 0;
    always #5 clk = !clk;
    reg [127:0] s_axis_tdata = 0;
    reg [15:0] s_axis_tkeep = 0;
    reg [1:0] s_axis_tvalid = 0, s_axis_tlast = 0, s_axis_tuser = 0;
    wire [1:0] s_axis_tready;
    reg cfg_valid = 0, cfg_empty_baseline = 1;
    wire cfg_ready;
    reg [79:0] cfg_session = "DEMO000001";
    reg [63:0] cfg_next_sequence = 1;
    reg [31:0] cfg_stock_locate;
    reg [63:0] cfg_price_base = 0;
    reg m_bbo_ready = 0;
    wire m_bbo_valid, m_bbo_current;
    wire [79:0] m_bbo_session;
    wire [63:0] m_bbo_next_sequence;
    wire [31:0] m_bbo_stock_locate;
    wire [1:0] m_bbo_bid_valid, m_bbo_ask_valid;
    wire [63:0] m_bbo_bid_price, m_bbo_ask_price;
    wire [127:0] m_bbo_bid_qty, m_bbo_ask_qty;
    wire recovery_needed, waiting_for_copy, caught_up, idle, fault_lane;
    wire [3:0] book_fault, fault_code;
    wire [63:0] fault_sequence, next_sequence;
    nexus_multi_book_top #(.MAX_PACKET_BYTES(160), .LANES(2), .SPARSE(1),
                           .ORDER_BITS(4), .PRICE_BITS(4)) dut (.*);

    task automatic configure(input [15:0] first, second);
        @(negedge clk);
        cfg_stock_locate = {second, first};
        cfg_valid = 1;
        do @(posedge clk); while (!cfg_ready);
        @(negedge clk);
        cfg_valid = 0;
    endtask

    function automatic [303:0] add(input [15:0] locate, input [63:0] id,
                                    input buy, input [31:0] price, qty);
        add = {16'd36, "A", locate, 16'd0, 48'd0, id, buy ? 8'h42 : 8'h53,
               qty, "DEMO    ", price};
    endfunction

    task automatic send_frame(input integer port, input [63:0] seq_num,
                              input [303:0] first, second, third);
        reg [1071:0] payload;
        integer offset, lane;
        begin
            payload = {cfg_session, seq_num, 16'd3, first, second, third};
            @(negedge clk);
            for (offset = 0; offset < 134; offset = offset + 8) begin
                for (lane = 0; lane < 8; lane = lane + 1) begin
                    s_axis_tkeep[8*port+lane] = offset + lane < 134;
                    if (offset + lane < 134)
                        s_axis_tdata[64*port+8*lane +: 8] = payload[1071-8*(offset+lane) -: 8];
                end
                s_axis_tvalid[port] = 1;
                s_axis_tlast[port] = offset + 8 >= 134;
                do @(posedge clk); while (!s_axis_tready[port]);
                @(negedge clk);
            end
            s_axis_tvalid[port] = 0;
            s_axis_tlast[port] = 0;
        end
    endtask

    task automatic expect_snapshot(input [63:0] cursor, input [31:0] bid, ask,
                                   input [63:0] bid_qty, ask_qty, input fresh);
        if (m_bbo_valid !== 1 || m_bbo_current !== fresh || m_bbo_session !== cfg_session ||
            m_bbo_stock_locate !== cfg_stock_locate || m_bbo_next_sequence !== cursor ||
            next_sequence !== cursor || m_bbo_bid_valid !== 2'b01 || m_bbo_ask_valid !== 2'b10 ||
            m_bbo_bid_price !== {32'd0, bid} || m_bbo_ask_price !== {ask, 32'd0} ||
            m_bbo_bid_qty !== {64'd0, bid_qty} || m_bbo_ask_qty !== {ask_qty, 64'd0})
            $fatal(1, "Unexpected channel snapshot at cursor %0d", cursor);
    endtask

    initial begin
        repeat (3) @(negedge clk);
        rst_n = 1;
        configure(1, 1);
        if (recovery_needed !== 1 || fault_code !== 2 || next_sequence !== 0)
            $fatal(1, "Duplicate locates armed the channel");
        configure(1, 2);
        // The same reference is independent in each lane. Locate nine is ignored.
        send_frame(0, 1, add(1, 0, 1, 123, 17), add(2, 0, 0, '1, 20), add(9, 0, 1, 1, 1));
        while (!m_bbo_valid) @(negedge clk);
        expect_snapshot(4, 123, '1, 17, 20, 1);
        send_frame(1, 4, add(1, 1, 1, 999, 24), add(1, 2, 1, 999, 31), add(2, 1, 0, 11, 9));
        while (!(dut.completion_valid && dut.all_idle)) @(negedge clk);
        repeat (4) begin
            expect_snapshot(4, 123, '1, 17, 20, 0);
            if (cfg_ready !== 0) $fatal(1, "Reconfigured a held snapshot");
            @(negedge clk);
        end
        m_bbo_ready = 1;
        @(negedge clk);
        m_bbo_ready = 0;
        expect_snapshot(7, 999, 11, 55, 9, 1);

        // A duplicate on lane one poisons the entire packet, including
        // concurrent valid events on lane zero. Keep the previous quote.
        send_frame(0, 7, add(1, 3, 1, 1111, 7), add(2, 0, 0, 12, 8), add(1, 4, 1, 1112, 9));
        while (!book_fault) @(negedge clk);
        if (recovery_needed !== 1 || book_fault !== 1 || fault_lane !== 1 || fault_sequence !== 8)
            $fatal(1, "Wrong book failure location");
        expect_snapshot(7, 999, 11, 55, 9, 0);
        m_bbo_ready = 1;
        @(negedge clk);
        m_bbo_ready = 0;
        while (!idle) @(negedge clk);
        if (next_sequence !== 7 || m_bbo_valid !== 0) $fatal(1, "Partial packet escaped");

        configure(2, 1);
        send_frame(0, 1, add(1, 0, 0, 0, 5), add(2, 0, 1, '1, 6), add(9, 0, 1, 1, 1));
        while (!m_bbo_valid) @(negedge clk);
        expect_snapshot(4, '1, 0, 6, 5, 1);
        $display("RTL_TEST_PASS: tb_nexus_multi_book_top");
        $finish;
    end

    initial #100000 $fatal(1, "Multi-book packet handshake timed out");
endmodule
