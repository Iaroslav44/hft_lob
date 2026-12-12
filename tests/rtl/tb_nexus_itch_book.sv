`timescale 1ns/1ps

module tb_nexus_itch_book;
    wire dense_done, sparse_done;
    book_fixture #(.SPARSE(0)) dense(.done(dense_done));
    book_fixture #(.SPARSE(1)) sparse(.done(sparse_done));

    initial begin
        wait (dense_done && sparse_done);
        $display("RTL_TEST_PASS: tb_nexus_itch_book");
        $finish;
    end

    initial #100000 $fatal(1, "Book handshake timed out");
endmodule

module book_fixture #(parameter bit SPARSE = 0) (output reg done);
    reg clk = 0;
    always #5 clk = !clk;
    reg rst_n = 0, clear = 0, s_valid = 0;
    reg [15:0] cfg_locate = 42;
    reg [31:0] cfg_base_price = 0;
    reg [319:0] s_record = 0;
    wire idle, s_ready, bid_valid, ask_valid;
    wire [3:0] fault;
    wire [31:0] bid_price, ask_price;
    wire [63:0] bid_qty, ask_qty;

    nexus_itch_book #(.ORDER_BITS(3), .PRICE_BITS(6), .SPARSE(SPARSE)) dut (.*);

    task automatic configure(input [31:0] base_price);
        @(negedge clk);
        cfg_base_price = base_price;
        clear = 1;
        @(negedge clk);
        clear = 0;
        while (!idle) @(negedge clk);
        if ({fault, bid_valid, ask_valid} !== 0) $fatal(1, "Book did not clear");
    endtask

    task automatic apply_event(input [7:0] kind, input [63:0] id,
                               input [31:0] price, shares, input buy,
                               input [63:0] replacement, input [15:0] locate);
        @(negedge clk);
        s_record = 0;
        s_record[63:0] = id;
        s_record[119:112] = kind;
        s_record[127:120] = 2;
        s_record[159:128] = price;
        s_record[191:160] = shares;
        s_record[255:192] = replacement;
        s_record[271:256] = locate;
        s_record[272] = buy;
        s_valid = 1;
        do @(posedge clk); while (!s_ready);
        @(negedge clk);
        s_valid = 0;
        while (!idle) @(negedge clk);
    endtask

    task automatic expect_bbo(input bid, input [31:0] bp, input [63:0] bq,
                              input ask, input [31:0] ap, input [63:0] aq);
        if (fault !== 0 || {bid_valid, bid_price, bid_qty, ask_valid, ask_price, ask_qty}
                           !== {bid, bp, bq, ask, ap, aq})
            $fatal(1, "Unexpected BBO: bid=%b/%h/%h ask=%b/%h/%h fault=%h",
                   bid_valid, bid_price, bid_qty, ask_valid, ask_price, ask_qty, fault);
    endtask

    localparam [3:0] BAD_ORDER = 1, SET_FULL = 2, OUTSIDE_WINDOW = 3;
    task automatic expect_fault(input [3:0] expected);
        if (fault !== expected) $fatal(1, "Expected book fault %0d, got %h", expected, fault);
    endtask

    initial begin
        done = 0;
        repeat (3) @(negedge clk);
        rst_n = 1;
        configure(0);
        // At this depth, 0, 5 and 10 fold into the same two-way set.
        apply_event("A", 0, 0, 32'hffffffff, 1, 0, 42);
        apply_event("F", 5, 0, 32'hffffffff, 1, "ABCD", 42);
        expect_bbo(1, 0, 64'h1fffffffe, 0, 0, 0);
        apply_event("D", 5, 0, 0, 0, 0, 43);
        expect_bbo(1, 0, 64'h1fffffffe, 0, 0, 0);
        // Both signed replacement deltas exceed INT32_MAX in magnitude.
        apply_event("U", 5, 0, 1, 0, 10, 42);
        expect_bbo(1, 0, 64'h100000000, 0, 0, 0);
        apply_event("U", 10, 0, 32'hffffffff, 0, 5, 42);
        expect_bbo(1, 0, 64'h1fffffffe, 0, 0, 0);
        apply_event("U", 5, 0, 32'hffffffff, 0, 15, 42);
        expect_bbo(1, 0, 64'h1fffffffe, 0, 0, 0);
        // Replace into a full set by reclaiming the source way, preserving side.
        apply_event("U", 15, 63, 2, 0, 10, 42);
        expect_bbo(1, 63, 2, 0, 0, 0);
        apply_event("C", 10, 700, 2, 0, 0, 42);
        expect_bbo(1, 0, 32'hffffffff, 0, 0, 0);
        apply_event("A", 5, 63, 3, 0, 0, 42);
        apply_event("A", 10, 2, 1, 0, 0, 42);
        if (SPARSE) expect_bbo(1, 63, 3, 0, 0, 0);
        else expect_fault(SET_FULL);
        apply_event("D", 5, 0, 0, 0, 0, 42);
        if (SPARSE) expect_bbo(1, 2, 1, 0, 0, 0);
        else expect_fault(SET_FULL);

        configure(32'hffffffe0);
        apply_event("A", 64'h8000000000000000, 32'hffffffff, 3, 0, 0, 42);
        apply_event("A", 1, 32'hffffffe0, 4, 0, 0, 42);
        apply_event("D", 1, 0, 0, 0, 0, 42);
        expect_bbo(0, 0, 0, 1, 32'hffffffff, 3);
        apply_event("A", 2, 0, 1, 0, 0, 42);
        expect_fault(OUTSIDE_WINDOW);

        configure(1000);
        apply_event("A", 1, 1064, 1, 1, 0, 42);
        if (SPARSE) begin
            expect_bbo(1, 1064, 1, 0, 0, 0);
            apply_event("A", 2, 999, 1, 1, 0, 42);
        end
        expect_fault(OUTSIDE_WINDOW);
        configure(1000);
        apply_event("X", 5, 0, 1, 0, 0, 42);
        expect_fault(BAD_ORDER);
        configure(1000);
        apply_event("A", 1, 1000, 2, 1, 0, 42);
        apply_event("E", 1, 0, 3, 0, 0, 42);
        expect_fault(BAD_ORDER);
        configure(1000);
        apply_event("A", 1, 1000, 2, 1, 0, 42);
        apply_event("A", 2, 1003, 3, 0, 0, 42);
        apply_event("U", 1, 1010, 1, 0, 2, 42);
        expect_fault(BAD_ORDER);
        configure(1000);
        apply_event("A", 1, 1000, 2, 1, 0, 42);
        apply_event("A", 2, 1003, 3, 0, 0, 42);
        // A reference-only replacement must still reject a live destination ID.
        apply_event("U", 1, 1000, 2, 0, 2, 42);
        expect_fault(BAD_ORDER);
        configure(1000);
        apply_event("A", 0, 1000, 1, 0, 0, 42);
        apply_event("A", 0, 1005, 4, 1, 0, 42);
        expect_fault(BAD_ORDER);
        if (SPARSE) begin
            // Fill the last row. Price 70 wraps to row zero and must still
            // aggregate after deletion opens a hole in its home row.
            configure(0);
            for (integer i = 0; i < 8; i = i + 1)
                apply_event("A", i, (i * 9) ^ 7, 1, 0, 0, 42);
            apply_event("A", 8, 70, 3, 0, 0, 42);
            apply_event("D", 0, 0, 0, 0, 0, 42);
            apply_event("A", 9, 70, 8, 0, 0, 42);
            for (integer i = 1; i < 8; i = i + 1)
                apply_event("D", i, 0, 0, 0, 0, 42);
            expect_bbo(0, 0, 0, 1, 70, 11);
            apply_event("U", 9, 0, 5, 0, 10, 42);
            expect_bbo(0, 0, 0, 1, 0, 5);
            apply_event("D", 10, 0, 0, 0, 0, 42);
            expect_bbo(0, 0, 0, 1, 70, 3);
            apply_event("D", 8, 0, 0, 0, 0, 42);
            expect_bbo(0, 0, 0, 0, 0, 0);
        end
        done = 1;
    end
endmodule
